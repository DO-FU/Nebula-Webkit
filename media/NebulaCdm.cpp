// COM, Media Foundation, and std::mutex/std::condition_variable require C++ exceptions inside this TU.
// WebCore only sees exception-free Nebula::Cdm interfaces via NebulaCdm.h.
#ifdef _HAS_EXCEPTIONS
#undef _HAS_EXCEPTIONS
#endif
#define _HAS_EXCEPTIONS 1

#include "NebulaCdmBackend.h"
#include "content_decryption_module.h"

#include <windows.h>
#include <objbase.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfmediaengine.h>
#include <mfcontentdecryptionmodule.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string_view>
#include <thread>
#include <unordered_map>

using Microsoft::WRL::ComPtr;

namespace Nebula::Cdm {
namespace {

static std::string toLowerAscii(std::string_view sv)
{
    std::string out(sv);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

static std::wstring utf8ToWide(std::string_view utf8)
{
    if (utf8.empty())
        return {};
    int needed = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0)
        return {};
    std::wstring wide(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), wide.data(), needed);
    return wide;
}

static std::string wideToUtf8(std::wstring_view wide)
{
    if (wide.empty())
        return {};
    int needed = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0)
        return {};
    std::string utf8(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), utf8.data(), needed, nullptr, nullptr);
    return utf8;
}

static bool isPlayReadyKeySystem(std::string_view ks)
{
    std::string lower = toLowerAscii(ks);
    return lower == "com.microsoft.playready"
        || lower == "com.microsoft.playready.recommendation"
        || lower == "com.microsoft.playready.recommendation.3000"
        || lower == "com.microsoft.playready.hardware";
}

static bool isWidevineKeySystem(std::string_view ks)
{
    std::string lower = toLowerAscii(ks);
    return lower == "com.widevine.alpha";
}

static void ensureComAndMf()
{
    static std::once_flag mfOnce;
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    (void)hr;
    std::call_once(mfOnce, [] {
        MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
    });
}

// ---------------------------------------------------------------------------
// Minimal COM IPropertyStore for Media Foundation ContentDecryptionModule
// ---------------------------------------------------------------------------
class SimplePropertyStore final : public IPropertyStore {
public:
    SimplePropertyStore(std::wstring privatePath, std::wstring storePath)
        : m_privatePath(std::move(privatePath))
        , m_storePath(std::move(storePath))
    {
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override
    {
        if (!ppvObject)
            return E_POINTER;
        if (riid == IID_IUnknown || riid == __uuidof(IPropertyStore)) {
            *ppvObject = static_cast<IPropertyStore*>(this);
            AddRef();
            return S_OK;
        }
        *ppvObject = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override
    {
        return ++m_refs;
    }

    ULONG STDMETHODCALLTYPE Release() override
    {
        ULONG c = --m_refs;
        if (c == 0)
            delete this;
        return c;
    }

    HRESULT STDMETHODCALLTYPE GetCount(DWORD* cProps) override
    {
        if (!cProps)
            return E_POINTER;
        *cProps = 0;
        if (!m_privatePath.empty())
            (*cProps)++;
        if (!m_storePath.empty())
            (*cProps)++;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetAt(DWORD iProp, PROPERTYKEY* pkey) override
    {
        if (!pkey)
            return E_POINTER;
        std::vector<PROPERTYKEY> keys;
        if (!m_privatePath.empty())
            keys.push_back(MF_CONTENTDECRYPTIONMODULE_INPRIVATESTOREPATH);
        if (!m_storePath.empty())
            keys.push_back(MF_CONTENTDECRYPTIONMODULE_STOREPATH);
        if (iProp >= keys.size())
            return E_INVALIDARG;
        *pkey = keys[iProp];
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetValue(REFPROPERTYKEY key, PROPVARIANT* pv) override
    {
        if (!pv)
            return E_POINTER;
        std::memset(pv, 0, sizeof(*pv));
        auto eqKey = [](REFPROPERTYKEY a, REFPROPERTYKEY b) {
            return a.pid == b.pid && IsEqualGUID(a.fmtid, b.fmtid);
        };
        const std::wstring* val = nullptr;
        if (eqKey(key, MF_CONTENTDECRYPTIONMODULE_INPRIVATESTOREPATH) && !m_privatePath.empty())
            val = &m_privatePath;
        else if (eqKey(key, MF_CONTENTDECRYPTIONMODULE_STOREPATH) && !m_storePath.empty())
            val = &m_storePath;
        if (!val)
            return S_OK;

        size_t bytes = (val->size() + 1) * sizeof(wchar_t);
        wchar_t* copy = static_cast<wchar_t*>(CoTaskMemAlloc(bytes));
        if (!copy)
            return E_OUTOFMEMORY;
        std::memcpy(copy, val->c_str(), bytes);
        pv->vt = VT_LPWSTR;
        pv->pwszVal = copy;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE SetValue(REFPROPERTYKEY, REFPROPVARIANT) override
    {
        return STG_E_ACCESSDENIED;
    }

    HRESULT STDMETHODCALLTYPE Commit() override
    {
        return S_OK;
    }

private:
    std::atomic<ULONG> m_refs { 1 };
    std::wstring m_privatePath;
    std::wstring m_storePath;
};

static KeyStatus mapMfKeyStatus(MF_MEDIAKEY_STATUS st)
{
    switch (st) {
    case MF_MEDIAKEY_STATUS_USABLE: return KeyStatus::Usable;
    case MF_MEDIAKEY_STATUS_EXPIRED: return KeyStatus::Expired;
    case MF_MEDIAKEY_STATUS_RELEASED: return KeyStatus::Released;
    case MF_MEDIAKEY_STATUS_OUTPUT_NOT_ALLOWED:
    case MF_MEDIAKEY_STATUS_OUTPUT_RESTRICTED: return KeyStatus::OutputRestricted;
    case MF_MEDIAKEY_STATUS_OUTPUT_DOWNSCALED: return KeyStatus::OutputDownscaled;
    case MF_MEDIAKEY_STATUS_STATUS_PENDING: return KeyStatus::StatusPending;
    case MF_MEDIAKEY_STATUS_INTERNAL_ERROR:
    default: return KeyStatus::InternalError;
    }
}

static MessageType mapMfMessageType(MF_MEDIAKEYSESSION_MESSAGETYPE mt)
{
    switch (mt) {
    case MF_MEDIAKEYSESSION_MESSAGETYPE_LICENSE_REQUEST: return MessageType::LicenseRequest;
    case MF_MEDIAKEYSESSION_MESSAGETYPE_LICENSE_RENEWAL: return MessageType::LicenseRenewal;
    case MF_MEDIAKEYSESSION_MESSAGETYPE_LICENSE_RELEASE: return MessageType::LicenseRelease;
    case MF_MEDIAKEYSESSION_MESSAGETYPE_INDIVIDUALIZATION_REQUEST: return MessageType::IndividualizationRequest;
    default: return MessageType::LicenseRequest;
    }
}

static MF_MEDIAKEYSESSION_TYPE mapToMfSessionType(SessionType st)
{
    switch (st) {
    case SessionType::Temporary: return MF_MEDIAKEYSESSION_TYPE_TEMPORARY;
    case SessionType::PersistentUsageRecord: return MF_MEDIAKEYSESSION_TYPE_PERSISTENT_USAGE_RECORD;
    case SessionType::PersistentLicense: return MF_MEDIAKEYSESSION_TYPE_PERSISTENT_LICENSE;
    default: return MF_MEDIAKEYSESSION_TYPE_TEMPORARY;
    }
}

// ---------------------------------------------------------------------------
// PlayReady Media Foundation Backend
// ---------------------------------------------------------------------------
class PlayReadySession final : public CdmSession {
    struct SharedState {
        std::mutex mutex;
        std::condition_variable cv;
        SessionCallbacks callbacks;
        bool hasInitialMessage = false;
        MessageType initialMsgType = MessageType::LicenseRequest;
        std::vector<uint8_t> initialMsg;
        bool keysUpdated = false;
        bool alive = true;
    };

    class CallbacksCom final : public IMFContentDecryptionModuleSessionCallbacks {
    public:
        explicit CallbacksCom(std::shared_ptr<SharedState> state)
            : m_state(std::move(state))
        {
        }

        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override
        {
            if (!ppvObject)
                return E_POINTER;
            if (riid == IID_IUnknown || riid == __uuidof(IMFContentDecryptionModuleSessionCallbacks)) {
                *ppvObject = static_cast<IMFContentDecryptionModuleSessionCallbacks*>(this);
                AddRef();
                return S_OK;
            }
            *ppvObject = nullptr;
            return E_NOINTERFACE;
        }

        ULONG STDMETHODCALLTYPE AddRef() override { return ++m_refs; }

        ULONG STDMETHODCALLTYPE Release() override
        {
            ULONG c = --m_refs;
            if (c == 0)
                delete this;
            return c;
        }

        HRESULT STDMETHODCALLTYPE KeyMessage(
            MF_MEDIAKEYSESSION_MESSAGETYPE messageType,
            const BYTE* message,
            DWORD messageSize,
            LPCWSTR) override
        {
            std::function<void(MessageType, std::vector<uint8_t>)> cb;
            std::vector<uint8_t> payload;
            if (message && messageSize > 0)
                payload.assign(message, message + messageSize);
            MessageType mapped = mapMfMessageType(messageType);
            {
                std::lock_guard<std::mutex> lock(m_state->mutex);
                if (!m_state->alive)
                    return S_OK;
                if (!m_state->hasInitialMessage) {
                    m_state->hasInitialMessage = true;
                    m_state->initialMsgType = mapped;
                    m_state->initialMsg = payload;
                } else {
                    cb = m_state->callbacks.onMessage;
                }
            }
            m_state->cv.notify_all();
            if (cb)
                cb(mapped, std::move(payload));
            return S_OK;
        }

        HRESULT STDMETHODCALLTYPE KeyStatusChanged() override
        {
            {
                std::lock_guard<std::mutex> lock(m_state->mutex);
                if (!m_state->alive)
                    return S_OK;
                m_state->keysUpdated = true;
            }
            m_state->cv.notify_all();
            return S_OK;
        }

    private:
        std::atomic<ULONG> m_refs { 1 };
        std::shared_ptr<SharedState> m_state;
    };

public:
    PlayReadySession(ComPtr<IMFContentDecryptionModule> cdm)
        : m_cdm(std::move(cdm))
        , m_state(std::make_shared<SharedState>())
    {
    }

    ~PlayReadySession() override
    {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        m_state->alive = false;
        m_state->callbacks = {};
    }

    void setCallbacks(SessionCallbacks callbacks) noexcept override
    {
        try {
            std::lock_guard<std::mutex> lock(m_state->mutex);
            m_state->callbacks = std::move(callbacks);
        } catch (...) {
        }
    }

    RequestResult requestLicense(SessionType sessionType, const char* initDataType, std::span<const uint8_t> initData) noexcept override
    {
        RequestResult res;
        try {
            ensureComAndMf();
            if (!m_cdm)
                return res;

            ComPtr<IMFContentDecryptionModuleSessionCallbacks> cbCom;
            cbCom.Attach(new CallbacksCom(m_state));

            ComPtr<IMFContentDecryptionModuleSession> session;
            HRESULT hr = m_cdm->CreateSession(mapToMfSessionType(sessionType), cbCom.Get(), &session);
            if (FAILED(hr) || !session)
                return res;

            std::wstring wideType = utf8ToWide(initDataType ? initDataType : "cenc");
            {
                std::lock_guard<std::mutex> lock(m_state->mutex);
                m_state->hasInitialMessage = false;
                m_state->initialMsg.clear();
            }

            hr = session->GenerateRequest(wideType.c_str(), initData.data(), static_cast<DWORD>(initData.size()));
            if (FAILED(hr))
                return res;

            {
                std::unique_lock<std::mutex> lock(m_state->mutex);
                m_state->cv.wait_for(lock, std::chrono::milliseconds(1500), [&] {
                    return m_state->hasInitialMessage || !m_state->alive;
                });
                if (m_state->hasInitialMessage) {
                    res.messageType = m_state->initialMsgType;
                    res.message = m_state->initialMsg;
                    res.needsIndividualization = (m_state->initialMsgType == MessageType::IndividualizationRequest);
                }
            }

            LPWSTR wszSid = nullptr;
            if (SUCCEEDED(session->GetSessionId(&wszSid)) && wszSid) {
                res.sessionId = wideToUtf8(wszSid);
                CoTaskMemFree(wszSid);
            }
            if (res.sessionId.empty())
                res.sessionId = "pr-session-1";

            m_session = std::move(session);
            res.ok = true;
            return res;
        } catch (...) {
            return res;
        }
    }

    UpdateResult updateLicense(const char*, SessionType, std::span<const uint8_t> response) noexcept override
    {
        UpdateResult res;
        try {
            if (!m_session)
                return res;

            {
                std::lock_guard<std::mutex> lock(m_state->mutex);
                m_state->keysUpdated = false;
            }
            HRESULT hr = m_session->Update(response.data(), static_cast<DWORD>(response.size()));
            if (FAILED(hr))
                return res;

            {
                std::unique_lock<std::mutex> lock(m_state->mutex);
                m_state->cv.wait_for(lock, std::chrono::milliseconds(300), [&] {
                    return m_state->keysUpdated || !m_state->alive;
                });
            }

            readKeyStatuses(res.keys);
            res.hasChangedKeys = !res.keys.empty();
            res.ok = true;
            return res;
        } catch (...) {
            return res;
        }
    }

    bool loadSession(SessionType sessionType, const char* sessionId, std::vector<KeyStatusEntry>& outKeys) noexcept override
    {
        try {
            ensureComAndMf();
            if (!m_cdm || !sessionId)
                return false;

            ComPtr<IMFContentDecryptionModuleSessionCallbacks> cbCom;
            cbCom.Attach(new CallbacksCom(m_state));

            ComPtr<IMFContentDecryptionModuleSession> session;
            HRESULT hr = m_cdm->CreateSession(mapToMfSessionType(sessionType), cbCom.Get(), &session);
            if (FAILED(hr) || !session)
                return false;

            std::wstring wideSid = utf8ToWide(sessionId);
            BOOL loaded = FALSE;
            hr = session->Load(wideSid.c_str(), &loaded);
            if (FAILED(hr) || !loaded)
                return false;

            m_session = std::move(session);
            readKeyStatuses(outKeys);
            return true;
        } catch (...) {
            return false;
        }
    }

    void closeSession(const char*) noexcept override
    {
        try {
            if (m_session)
                m_session->Close();
        } catch (...) {
        }
    }

    UpdateResult removeSessionData(const char*, SessionType) noexcept override
    {
        UpdateResult res;
        try {
            if (!m_session)
                return res;
            HRESULT hr = m_session->Remove();
            res.ok = SUCCEEDED(hr);
            if (res.ok)
                readKeyStatuses(res.keys);
            return res;
        } catch (...) {
            return res;
        }
    }

private:
    void readKeyStatuses(std::vector<KeyStatusEntry>& outKeys)
    {
        if (!m_session)
            return;
        MFMediaKeyStatus* mfKeys = nullptr;
        UINT count = 0;
        if (FAILED(m_session->GetKeyStatuses(&mfKeys, &count)) || !mfKeys)
            return;
        for (UINT i = 0; i < count; ++i) {
            KeyStatusEntry entry;
            if (mfKeys[i].pbKeyId && mfKeys[i].cbKeyId > 0)
                entry.keyId.assign(mfKeys[i].pbKeyId, mfKeys[i].pbKeyId + mfKeys[i].cbKeyId);
            entry.status = mapMfKeyStatus(mfKeys[i].eMediaKeyStatus);
            outKeys.push_back(std::move(entry));
        }
        CoTaskMemFree(mfKeys);
    }

    ComPtr<IMFContentDecryptionModule> m_cdm;
    ComPtr<IMFContentDecryptionModuleSession> m_session;
    std::shared_ptr<SharedState> m_state;
};

static HRESULT createPlayReadyFactory(const wchar_t* wKeySystem, ComPtr<IMFContentDecryptionModuleFactory>& outFactory)
{
    ensureComAndMf();
    ComPtr<IUnknown> unk;
    HRESULT hr = CoCreateInstance(CLSID_MFMediaEngineClassFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&unk));
    if (FAILED(hr) || !unk)
        return FAILED(hr) ? hr : E_FAIL;

    ComPtr<IMFMediaEngineClassFactory4> factory4;
    hr = unk.As(&factory4);
    if (FAILED(hr) || !factory4)
        return FAILED(hr) ? hr : E_NOINTERFACE;

    return factory4->CreateContentDecryptionModuleFactory(wKeySystem, IID_PPV_ARGS(&outFactory));
}

class PlayReadyInstance final : public CdmInstance {
public:
    explicit PlayReadyInstance(std::string ks)
        : m_keySystem(std::move(ks))
    {
    }

    bool initialize(bool, bool allowPersistent, const char* storageDir) noexcept override
    {
        try {
            std::wstring wKs = utf8ToWide(m_keySystem);
            ComPtr<IMFContentDecryptionModuleFactory> factory;
            HRESULT hr = createPlayReadyFactory(wKs.c_str(), factory);
            if (FAILED(hr) || !factory)
                return false;

            std::wstring baseW;
            if (allowPersistent && storageDir && *storageDir) {
                baseW = utf8ToWide(storageDir);
            } else {
                wchar_t modBuf[MAX_PATH * 2] {};
                if (GetModuleFileNameW(nullptr, modBuf, MAX_PATH * 2)) {
                    std::wstring exeDir(modBuf);
                    size_t sl = exeDir.find_last_of(L"\\/");
                    if (sl != std::wstring::npos) {
                        exeDir.resize(sl);
                        std::wstring candData[] = { exeDir + L"\\Data", exeDir + L"\\..\\..\\Data" };
                        for (const auto& dataDir : candData) {
                            DWORD attr = GetFileAttributesW(dataDir.c_str());
                            if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) {
                                CreateDirectoryW((dataDir + L"\\CDM").c_str(), nullptr);
                                baseW = dataDir + L"\\CDM\\PlayReady";
                                break;
                            }
                        }
                    }
                }
                if (baseW.empty()) {
                    wchar_t tmpBuf[MAX_PATH * 2] {};
                    DWORD tmpLen = GetTempPathW(MAX_PATH * 2, tmpBuf);
                    baseW = (tmpLen > 0 && tmpLen < MAX_PATH * 2) ? std::wstring(tmpBuf) + L"NebulaPlayReady" : L"C:\\Windows\\Temp\\NebulaPlayReady";
                }
            }
            auto ensureDirTree = [](const std::wstring& dir) {
                for (size_t pos = 0; (pos = dir.find_first_of(L"\\/", pos + 1)) != std::wstring::npos;) {
                    if (pos > 2)
                        CreateDirectoryW(dir.substr(0, pos).c_str(), nullptr);
                }
                CreateDirectoryW(dir.c_str(), nullptr);
            };
            std::wstring privW = baseW + L"\\priv";
            std::wstring storeW = baseW + L"\\store";
            ensureDirTree(privW);
            ensureDirTree(storeW);

            ComPtr<IPropertyStore> cfg;
            cfg.Attach(new SimplePropertyStore(privW, storeW));
            IPropertyStore* configs[1] = { cfg.Get() };

            ComPtr<IMFContentDecryptionModuleAccess> access;
            hr = factory->CreateContentDecryptionModuleAccess(wKs.c_str(), configs, 1, &access);
            if (FAILED(hr) || !access)
                return false;

            ComPtr<IMFContentDecryptionModule> cdm;
            hr = access->CreateContentDecryptionModule(cfg.Get(), &cdm);
            if (FAILED(hr) || !cdm)
                return false;

            m_cdm = std::move(cdm);
            return true;
        } catch (...) {
            return false;
        }
    }

    bool setServerCertificate(std::span<const uint8_t> certificate) noexcept override
    {
        try {
            if (!m_cdm)
                return false;
            return SUCCEEDED(m_cdm->SetServerCertificate(certificate.data(), static_cast<DWORD>(certificate.size())));
        } catch (...) {
            return false;
        }
    }

    std::unique_ptr<CdmSession> createSession() noexcept override
    {
        try {
            if (!m_cdm)
                return nullptr;
            return std::make_unique<PlayReadySession>(m_cdm);
        } catch (...) {
            return nullptr;
        }
    }

private:
    std::string m_keySystem;
    ComPtr<IMFContentDecryptionModule> m_cdm;
};

// ---------------------------------------------------------------------------
// Open Chromium CDM ABI v10/v11 Host (loads user-supplied/licensed widevinecdm.dll)
// ---------------------------------------------------------------------------
static std::string probeWidevineDllPath()
{
    wchar_t envBuf[MAX_PATH * 2] {};
    DWORD envLen = GetEnvironmentVariableW(L"NEBULA_WIDEVINE_CDM_PATH", envBuf, MAX_PATH * 2);
    if (envLen > 0 && envLen < MAX_PATH * 2) {
        if (GetFileAttributesW(envBuf) != INVALID_FILE_ATTRIBUTES)
            return wideToUtf8(envBuf);
    }

    auto checkBase = [](HMODULE hm, const wchar_t* rel) -> std::string {
        wchar_t modBuf[MAX_PATH * 2] {};
        if (!GetModuleFileNameW(hm, modBuf, MAX_PATH * 2))
            return {};
        std::wstring dir(modBuf);
        size_t slash = dir.find_last_of(L"\\/");
        if (slash == std::wstring::npos)
            return {};
        dir.resize(slash + 1);
        std::wstring cand = dir + rel;
        if (GetFileAttributesW(cand.c_str()) != INVALID_FILE_ATTRIBUTES)
            return wideToUtf8(cand);
        return {};
    };

    HMODULE selfMod = nullptr;
    GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&probeWidevineDllPath),
        &selfMod);

    const wchar_t* relPaths[] = {
        L"Data\\CDM\\widevinecdm.dll",
        L"..\\..\\Data\\CDM\\widevinecdm.dll",
        L"widevinecdm.dll",
    };

    for (const wchar_t* rel : relPaths) {
        if (auto p = checkBase(nullptr, rel); !p.empty())
            return p;
        if (selfMod) {
            if (auto p = checkBase(selfMod, rel); !p.empty())
                return p;
        }
    }
    return {};
}

class AbiBuffer final : public cdm::Buffer {
public:
    explicit AbiBuffer(uint32_t capacity)
        : m_data(capacity)
    {
    }
    void Destroy() override { delete this; }
    uint32_t Capacity() const override { return static_cast<uint32_t>(m_data.capacity()); }
    uint8_t* Data() override { return m_data.empty() ? nullptr : m_data.data(); }
    void SetSize(uint32_t size) override
    {
        if (size <= m_data.capacity())
            m_size = size;
    }
    uint32_t Size() const override { return m_size; }

private:
    std::vector<uint8_t> m_data;
    uint32_t m_size = 0;
};

static KeyStatus mapCdmKeyStatus(cdm::KeyStatus st)
{
    switch (st) {
    case cdm::kUsable: return KeyStatus::Usable;
    case cdm::kExpired: return KeyStatus::Expired;
    case cdm::kOutputRestricted: return KeyStatus::OutputRestricted;
    case cdm::kOutputDownscaled: return KeyStatus::OutputDownscaled;
    case cdm::kStatusPending: return KeyStatus::StatusPending;
    case cdm::kReleased: return KeyStatus::Released;
    case cdm::kInternalError:
    default: return KeyStatus::InternalError;
    }
}

static MessageType mapCdmMessageType(cdm::MessageType mt)
{
    switch (mt) {
    case cdm::kLicenseRequest: return MessageType::LicenseRequest;
    case cdm::kLicenseRenewal: return MessageType::LicenseRenewal;
    case cdm::kLicenseRelease: return MessageType::LicenseRelease;
    case cdm::kIndividualizationRequest: return MessageType::IndividualizationRequest;
    default: return MessageType::LicenseRequest;
    }
}

static cdm::SessionType mapToCdmSessionType(SessionType st)
{
    switch (st) {
    case SessionType::Temporary: return cdm::kTemporary;
    case SessionType::PersistentLicense:
    case SessionType::PersistentUsageRecord:
        return cdm::kPersistentLicense;
    default: return cdm::kTemporary;
    }
}

struct WidevineHostState {
    struct PromiseResult {
        bool done = false;
        bool ok = false;
        std::string sessionId;
    };

    struct SessionBuffer {
        SessionCallbacks callbacks;
        bool hasInitialMsg = false;
        MessageType initialMsgType = MessageType::LicenseRequest;
        std::vector<uint8_t> initialMsg;
        std::vector<KeyStatusEntry> lastKeys;
        bool keysChanged = false;
        bool closed = false;
    };

    std::mutex mutex;
    std::condition_variable cv;
    bool alive = true;
    bool initDone = false;
    bool initOk = false;
    uint32_t nextPromise = 1;
    std::unordered_map<uint32_t, PromiseResult> promises;
    std::unordered_map<std::string, SessionBuffer> sessions;
};

class WidevineHost10 final : public cdm::Host_10 {
public:
    explicit WidevineHost10(std::shared_ptr<WidevineHostState> state) : m_state(std::move(state)) { }

    cdm::Buffer* Allocate(uint32_t capacity) override { return new AbiBuffer(capacity); }
    void SetTimer(int64_t, void*) override { }
    cdm::Time GetCurrentWallTime() override { return static_cast<cdm::Time>(std::time(nullptr)); }

    void OnInitialized(bool success) override
    {
        {
            std::lock_guard<std::mutex> lock(m_state->mutex);
            m_state->initDone = true;
            m_state->initOk = success;
        }
        m_state->cv.notify_all();
    }

    void OnResolveKeyStatusPromise(uint32_t promiseId, cdm::KeyStatus) override
    {
        OnResolvePromise(promiseId);
    }

    void OnResolveNewSessionPromise(uint32_t promiseId, const char* sessionId, uint32_t sessionIdSize) override
    {
        {
            std::lock_guard<std::mutex> lock(m_state->mutex);
            auto& p = m_state->promises[promiseId];
            p.done = true;
            p.ok = (sessionId && sessionIdSize > 0);
            if (p.ok)
                p.sessionId.assign(sessionId, sessionId + sessionIdSize);
        }
        m_state->cv.notify_all();
    }

    void OnResolvePromise(uint32_t promiseId) override
    {
        {
            std::lock_guard<std::mutex> lock(m_state->mutex);
            auto& p = m_state->promises[promiseId];
            p.done = true;
            p.ok = true;
        }
        m_state->cv.notify_all();
    }

    void OnRejectPromise(uint32_t promiseId, cdm::Exception, uint32_t, const char*, uint32_t) override
    {
        {
            std::lock_guard<std::mutex> lock(m_state->mutex);
            auto& p = m_state->promises[promiseId];
            p.done = true;
            p.ok = false;
        }
        m_state->cv.notify_all();
    }

    void OnSessionMessage(const char* sessionId, uint32_t sessionIdSize, cdm::MessageType msgType, const char* msg, uint32_t msgSize) override
    {
        std::string sid = (sessionId && sessionIdSize) ? std::string(sessionId, sessionIdSize) : std::string();
        std::vector<uint8_t> payload;
        if (msg && msgSize > 0) {
            const uint8_t* ptr = reinterpret_cast<const uint8_t*>(msg);
            payload.assign(ptr, ptr + msgSize);
        }
        MessageType mapped = mapCdmMessageType(msgType);
        std::function<void(MessageType, std::vector<uint8_t>)> cb;
        {
            std::lock_guard<std::mutex> lock(m_state->mutex);
            auto& s = m_state->sessions[sid];
            if (!s.hasInitialMsg) {
                s.hasInitialMsg = true;
                s.initialMsgType = mapped;
                s.initialMsg = payload;
            } else {
                cb = s.callbacks.onMessage;
            }
        }
        m_state->cv.notify_all();
        if (cb)
            cb(mapped, std::move(payload));
    }

    void OnSessionKeysChange(const char* sessionId, uint32_t sessionIdSize, bool, const cdm::KeyInformation* keysInfo, uint32_t keysCount) override
    {
        std::string sid = (sessionId && sessionIdSize) ? std::string(sessionId, sessionIdSize) : std::string();
        std::vector<KeyStatusEntry> entries;
        if (keysInfo && keysCount > 0) {
            entries.reserve(keysCount);
            for (uint32_t i = 0; i < keysCount; ++i) {
                KeyStatusEntry e;
                if (keysInfo[i].key_id && keysInfo[i].key_id_size > 0)
                    e.keyId.assign(keysInfo[i].key_id, keysInfo[i].key_id + keysInfo[i].key_id_size);
                e.status = mapCdmKeyStatus(keysInfo[i].status);
                entries.push_back(std::move(e));
            }
        }
        std::function<void(std::vector<KeyStatusEntry>)> cb;
        {
            std::lock_guard<std::mutex> lock(m_state->mutex);
            auto& s = m_state->sessions[sid];
            s.keysChanged = true;
            s.lastKeys = entries;
            cb = s.callbacks.onKeysChanged;
        }
        m_state->cv.notify_all();
        if (cb)
            cb(std::move(entries));
    }

    void OnExpirationChange(const char*, uint32_t, cdm::Time) override { }

    void OnSessionClosed(const char* sessionId, uint32_t sessionIdSize) override
    {
        std::string sid = (sessionId && sessionIdSize) ? std::string(sessionId, sessionIdSize) : std::string();
        {
            std::lock_guard<std::mutex> lock(m_state->mutex);
            m_state->sessions[sid].closed = true;
        }
        m_state->cv.notify_all();
    }

    void SendPlatformChallenge(const char*, uint32_t, const char*, uint32_t) override { }
    void EnableOutputProtection(uint32_t) override { }
    void QueryOutputProtectionStatus() override { }
    void OnDeferredInitializationDone(cdm::StreamType, cdm::Status) override { }
    cdm::FileIO* CreateFileIO(cdm::FileIOClient*) override { return nullptr; }
    void RequestStorageId(uint32_t) override { }

private:
    std::shared_ptr<WidevineHostState> m_state;
};

class WidevineHost11 final : public cdm::Host_11 {
public:
    explicit WidevineHost11(std::shared_ptr<WidevineHostState> state)
        : m_state(state)
        , m_h10(std::move(state))
    {
    }

    cdm::Buffer* Allocate(uint32_t capacity) override { return m_h10.Allocate(capacity); }
    void SetTimer(int64_t delayMs, void* ctx) override { m_h10.SetTimer(delayMs, ctx); }
    cdm::Time GetCurrentWallTime() override { return m_h10.GetCurrentWallTime(); }
    void OnInitialized(bool success) override { m_h10.OnInitialized(success); }
    void OnResolveKeyStatusPromise(uint32_t id, cdm::KeyStatus st) override { m_h10.OnResolveKeyStatusPromise(id, st); }
    void OnResolveNewSessionPromise(uint32_t id, const char* sid, uint32_t len) override { m_h10.OnResolveNewSessionPromise(id, sid, len); }
    void OnResolvePromise(uint32_t id) override { m_h10.OnResolvePromise(id); }
    void OnRejectPromise(uint32_t id, cdm::Exception ex, uint32_t sc, const char* msg, uint32_t len) override { m_h10.OnRejectPromise(id, ex, sc, msg, len); }
    void OnSessionMessage(const char* sid, uint32_t slen, cdm::MessageType mt, const char* msg, uint32_t mlen) override { m_h10.OnSessionMessage(sid, slen, mt, msg, mlen); }
    void OnSessionKeysChange(const char* sid, uint32_t slen, bool usable, const cdm::KeyInformation* ki, uint32_t kc) override { m_h10.OnSessionKeysChange(sid, slen, usable, ki, kc); }
    void OnExpirationChange(const char* sid, uint32_t slen, cdm::Time t) override { m_h10.OnExpirationChange(sid, slen, t); }
    void OnSessionClosed(const char* sid, uint32_t slen) override { m_h10.OnSessionClosed(sid, slen); }
    void SendPlatformChallenge(const char* a, uint32_t b, const char* c, uint32_t d) override { m_h10.SendPlatformChallenge(a, b, c, d); }
    void EnableOutputProtection(uint32_t m) override { m_h10.EnableOutputProtection(m); }
    void QueryOutputProtectionStatus() override { m_h10.QueryOutputProtectionStatus(); }
    void OnDeferredInitializationDone(cdm::StreamType s, cdm::Status st) override { m_h10.OnDeferredInitializationDone(s, st); }
    cdm::FileIO* CreateFileIO(cdm::FileIOClient* c) override { return m_h10.CreateFileIO(c); }
    void RequestStorageId(uint32_t v) override { m_h10.RequestStorageId(v); }
    void ReportMetrics(cdm::MetricName, uint64_t) override { }

private:
    std::shared_ptr<WidevineHostState> m_state;
    WidevineHost10 m_h10;
};

struct LoadedWidevineModule {
    HMODULE dll = nullptr;
    void* (*createCdmInstance)(int, const char*, uint32_t, ::GetCdmHostFunc, void*) = nullptr;
    bool ok = false;
};

static LoadedWidevineModule& getWidevineModule()
{
    static std::mutex modMutex;
    static LoadedWidevineModule mod;
    static std::string loadedPath;

    std::lock_guard<std::mutex> lock(modMutex);
    std::string path = probeWidevineDllPath();
    if (path.empty()) {
        mod.ok = false;
        return mod;
    }
    if (mod.dll && loadedPath == path)
        return mod;

    std::wstring wpath = utf8ToWide(path);
    HMODULE h = LoadLibraryW(wpath.c_str());
    if (!h)
        return mod;

    using InitFn = void (*)();
    if (auto initFn = reinterpret_cast<InitFn>(GetProcAddress(h, "InitializeCdmModule_4")))
        initFn();

    auto createFn = reinterpret_cast<decltype(mod.createCdmInstance)>(GetProcAddress(h, "CreateCdmInstance"));
    if (!createFn) {
        FreeLibrary(h);
        return mod;
    }

    mod.dll = h;
    mod.createCdmInstance = createFn;
    mod.ok = true;
    loadedPath = std::move(path);
    return mod;
}

class WidevineSession final : public CdmSession {
public:
    WidevineSession(cdm::ContentDecryptionModule_10* cdm10, cdm::ContentDecryptionModule_11* cdm11, std::shared_ptr<WidevineHostState> state)
        : m_cdm10(cdm10)
        , m_cdm11(cdm11)
        , m_state(std::move(state))
    {
    }

    void setCallbacks(SessionCallbacks callbacks) noexcept override
    {
        try {
            std::lock_guard<std::mutex> lock(m_state->mutex);
            m_pendingCallbacks = std::move(callbacks);
            if (!m_sessionId.empty())
                m_state->sessions[m_sessionId].callbacks = m_pendingCallbacks;
        } catch (...) {
        }
    }

    RequestResult requestLicense(SessionType sessionType, const char* initDataType, std::span<const uint8_t> initData) noexcept override
    {
        RequestResult res;
        try {
            uint32_t pid = allocPromise();
            cdm::InitDataType idt = cdm::kCenc;
            if (initDataType) {
                std::string low = toLowerAscii(initDataType);
                if (low == "keyids")
                    idt = cdm::kKeyIds;
                else if (low == "webm")
                    idt = cdm::kWebM;
            }
            cdm::SessionType st = mapToCdmSessionType(sessionType);
            if (m_cdm11)
                m_cdm11->CreateSessionAndGenerateRequest(pid, st, idt, initData.data(), static_cast<uint32_t>(initData.size()));
            else if (m_cdm10)
                m_cdm10->CreateSessionAndGenerateRequest(pid, st, idt, initData.data(), static_cast<uint32_t>(initData.size()));
            else
                return res;

            std::unique_lock<std::mutex> lock(m_state->mutex);
            m_state->cv.wait_for(lock, std::chrono::milliseconds(1500), [&] {
                auto it = m_state->promises.find(pid);
                if (it == m_state->promises.end() || !it->second.done)
                    return !m_state->alive;
                if (!it->second.ok)
                    return true;
                return m_state->sessions[it->second.sessionId].hasInitialMsg;
            });

            auto pit = m_state->promises.find(pid);
            if (pit == m_state->promises.end() || !pit->second.ok || pit->second.sessionId.empty())
                return res;

            m_sessionId = pit->second.sessionId;
            auto& sb = m_state->sessions[m_sessionId];
            sb.callbacks = m_pendingCallbacks;
            res.ok = true;
            res.sessionId = m_sessionId;
            res.messageType = sb.initialMsgType;
            res.message = sb.initialMsg;
            res.needsIndividualization = (sb.initialMsgType == MessageType::IndividualizationRequest);
            return res;
        } catch (...) {
            return res;
        }
    }

    UpdateResult updateLicense(const char* sessionId, SessionType, std::span<const uint8_t> response) noexcept override
    {
        UpdateResult res;
        try {
            std::string sid = (sessionId && *sessionId) ? sessionId : m_sessionId;
            if (sid.empty())
                return res;

            uint32_t pid = allocPromise();
            if (m_cdm11)
                m_cdm11->UpdateSession(pid, sid.c_str(), static_cast<uint32_t>(sid.size()), response.data(), static_cast<uint32_t>(response.size()));
            else if (m_cdm10)
                m_cdm10->UpdateSession(pid, sid.c_str(), static_cast<uint32_t>(sid.size()), response.data(), static_cast<uint32_t>(response.size()));
            else
                return res;

            std::unique_lock<std::mutex> lock(m_state->mutex);
            m_state->cv.wait_for(lock, std::chrono::milliseconds(1500), [&] {
                auto it = m_state->promises.find(pid);
                return !m_state->alive || (it != m_state->promises.end() && it->second.done);
            });

            auto pit = m_state->promises.find(pid);
            if (pit == m_state->promises.end() || !pit->second.ok)
                return res;

            auto& sb = m_state->sessions[sid];
            res.ok = true;
            res.sessionClosed = sb.closed;
            res.hasChangedKeys = sb.keysChanged;
            res.keys = sb.lastKeys;
            return res;
        } catch (...) {
            return res;
        }
    }

    bool loadSession(SessionType sessionType, const char* sessionId, std::vector<KeyStatusEntry>& outKeys) noexcept override
    {
        try {
            if (!sessionId || !*sessionId)
                return false;
            uint32_t pid = allocPromise();
            std::string sid(sessionId);
            if (m_cdm11)
                m_cdm11->LoadSession(pid, mapToCdmSessionType(sessionType), sid.c_str(), static_cast<uint32_t>(sid.size()));
            else if (m_cdm10)
                m_cdm10->LoadSession(pid, mapToCdmSessionType(sessionType), sid.c_str(), static_cast<uint32_t>(sid.size()));
            else
                return false;

            std::unique_lock<std::mutex> lock(m_state->mutex);
            m_state->cv.wait_for(lock, std::chrono::milliseconds(1500), [&] {
                auto it = m_state->promises.find(pid);
                return !m_state->alive || (it != m_state->promises.end() && it->second.done);
            });

            auto pit = m_state->promises.find(pid);
            if (pit == m_state->promises.end() || !pit->second.ok || pit->second.sessionId.empty())
                return false;
            m_sessionId = pit->second.sessionId;
            outKeys = m_state->sessions[m_sessionId].lastKeys;
            return true;
        } catch (...) {
            return false;
        }
    }

    void closeSession(const char* sessionId) noexcept override
    {
        try {
            std::string sid = (sessionId && *sessionId) ? sessionId : m_sessionId;
            if (sid.empty())
                return;
            uint32_t pid = allocPromise();
            if (m_cdm11)
                m_cdm11->CloseSession(pid, sid.c_str(), static_cast<uint32_t>(sid.size()));
            else if (m_cdm10)
                m_cdm10->CloseSession(pid, sid.c_str(), static_cast<uint32_t>(sid.size()));
        } catch (...) {
        }
    }

    UpdateResult removeSessionData(const char* sessionId, SessionType) noexcept override
    {
        UpdateResult res;
        try {
            std::string sid = (sessionId && *sessionId) ? sessionId : m_sessionId;
            if (sid.empty())
                return res;
            uint32_t pid = allocPromise();
            if (m_cdm11)
                m_cdm11->RemoveSession(pid, sid.c_str(), static_cast<uint32_t>(sid.size()));
            else if (m_cdm10)
                m_cdm10->RemoveSession(pid, sid.c_str(), static_cast<uint32_t>(sid.size()));
            else
                return res;

            std::unique_lock<std::mutex> lock(m_state->mutex);
            m_state->cv.wait_for(lock, std::chrono::milliseconds(1500), [&] {
                auto it = m_state->promises.find(pid);
                return !m_state->alive || (it != m_state->promises.end() && it->second.done);
            });
            auto pit = m_state->promises.find(pid);
            res.ok = (pit != m_state->promises.end() && pit->second.ok);
            return res;
        } catch (...) {
            return res;
        }
    }

private:
    uint32_t allocPromise()
    {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        return m_state->nextPromise++;
    }

    cdm::ContentDecryptionModule_10* m_cdm10 = nullptr;
    cdm::ContentDecryptionModule_11* m_cdm11 = nullptr;
    std::shared_ptr<WidevineHostState> m_state;
    std::string m_sessionId;
    SessionCallbacks m_pendingCallbacks;
};

class WidevineInstance final : public CdmInstance {
public:
    WidevineInstance()
        : m_state(std::make_shared<WidevineHostState>())
        , m_host10(m_state)
        , m_host11(m_state)
    {
    }

    ~WidevineInstance() override
    {
        {
            std::lock_guard<std::mutex> lock(m_state->mutex);
            m_state->alive = false;
        }
        m_state->cv.notify_all();
        if (m_cdm11)
            m_cdm11->Destroy();
        else if (m_cdm10)
            m_cdm10->Destroy();
    }

    static void* getCdmHostCallback(int hostVersion, void* userData)
    {
        auto* self = static_cast<WidevineInstance*>(userData);
        if (!self)
            return nullptr;
        if (hostVersion == cdm::Host_11::kVersion)
            return &self->m_host11;
        if (hostVersion == cdm::Host_10::kVersion)
            return &self->m_host10;
        return nullptr;
    }

    bool initialize(bool allowDistinctive, bool allowPersistent, const char*) noexcept override
    {
        try {
            auto& mod = getWidevineModule();
            if (!mod.ok || !mod.createCdmInstance)
                return false;

            static constexpr const char kWidevine[] = "com.widevine.alpha";
            void* raw11 = mod.createCdmInstance(cdm::ContentDecryptionModule_11::kVersion, kWidevine, sizeof(kWidevine) - 1, &getCdmHostCallback, this);
            if (raw11) {
                m_cdm11 = static_cast<cdm::ContentDecryptionModule_11*>(raw11);
                m_cdm11->Initialize(allowDistinctive, allowPersistent, false);
            } else {
                void* raw10 = mod.createCdmInstance(cdm::ContentDecryptionModule_10::kVersion, kWidevine, sizeof(kWidevine) - 1, &getCdmHostCallback, this);
                if (!raw10)
                    return false;
                m_cdm10 = static_cast<cdm::ContentDecryptionModule_10*>(raw10);
                m_cdm10->Initialize(allowDistinctive, allowPersistent, false);
            }

            std::unique_lock<std::mutex> lock(m_state->mutex);
            m_state->cv.wait_for(lock, std::chrono::milliseconds(1000), [&] {
                return m_state->initDone || !m_state->alive;
            });
            return !m_state->initDone || m_state->initOk;
        } catch (...) {
            return false;
        }
    }

    bool setServerCertificate(std::span<const uint8_t> cert) noexcept override
    {
        try {
            uint32_t pid = 0;
            {
                std::lock_guard<std::mutex> lock(m_state->mutex);
                pid = m_state->nextPromise++;
            }
            if (m_cdm11)
                m_cdm11->SetServerCertificate(pid, cert.data(), static_cast<uint32_t>(cert.size()));
            else if (m_cdm10)
                m_cdm10->SetServerCertificate(pid, cert.data(), static_cast<uint32_t>(cert.size()));
            else
                return false;

            std::unique_lock<std::mutex> lock(m_state->mutex);
            m_state->cv.wait_for(lock, std::chrono::milliseconds(500), [&] {
                auto it = m_state->promises.find(pid);
                return !m_state->alive || (it != m_state->promises.end() && it->second.done);
            });
            auto it = m_state->promises.find(pid);
            return it != m_state->promises.end() && it->second.ok;
        } catch (...) {
            return false;
        }
    }

    std::unique_ptr<CdmSession> createSession() noexcept override
    {
        try {
            if (!m_cdm11 && !m_cdm10)
                return nullptr;
            return std::make_unique<WidevineSession>(m_cdm10, m_cdm11, m_state);
        } catch (...) {
            return nullptr;
        }
    }

private:
    std::shared_ptr<WidevineHostState> m_state;
    WidevineHost10 m_host10;
    WidevineHost11 m_host11;
    cdm::ContentDecryptionModule_10* m_cdm10 = nullptr;
    cdm::ContentDecryptionModule_11* m_cdm11 = nullptr;
};

} // namespace

bool isPlayReadyAvailable() noexcept
{
    try {
        static std::atomic<int> cached { -1 };
        int val = cached.load(std::memory_order_relaxed);
        if (val >= 0)
            return val == 1;

        ComPtr<IMFContentDecryptionModuleFactory> factory;
        HRESULT hr = createPlayReadyFactory(L"com.microsoft.playready.recommendation", factory);
        bool ok = SUCCEEDED(hr) && factory && factory->IsTypeSupported(L"com.microsoft.playready.recommendation", nullptr);
        cached.store(ok ? 1 : 0, std::memory_order_relaxed);
        return ok;
    } catch (...) {
        return false;
    }
}

bool isWidevineAvailable() noexcept
{
    try {
        return getWidevineModule().ok;
    } catch (...) {
        return false;
    }
}

std::string widevineCdmPath() noexcept
{
    try {
        return probeWidevineDllPath();
    } catch (...) {
        return {};
    }
}

bool supportsKeySystem(const char* keySystem) noexcept
{
    try {
        if (!keySystem)
            return false;
        if (isPlayReadyKeySystem(keySystem))
            return isPlayReadyAvailable();
        if (isWidevineKeySystem(keySystem))
            return isWidevineAvailable();
        return false;
    } catch (...) {
        return false;
    }
}

std::unique_ptr<CdmInstance> createInstance(const char* keySystem) noexcept
{
    try {
        if (!keySystem)
            return nullptr;
        if (isPlayReadyKeySystem(keySystem) && isPlayReadyAvailable())
            return std::make_unique<PlayReadyInstance>(keySystem);
        if (isWidevineKeySystem(keySystem) && isWidevineAvailable())
            return std::make_unique<WidevineInstance>();
        return nullptr;
    } catch (...) {
        return nullptr;
    }
}

} // namespace Nebula::Cdm
