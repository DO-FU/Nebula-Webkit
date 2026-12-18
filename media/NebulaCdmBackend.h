#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace Nebula::Cdm {

enum class KeyStatus : uint8_t {
    Usable = 0,
    Expired = 1,
    Released = 2,
    OutputRestricted = 3,
    OutputDownscaled = 4,
    StatusPending = 5,
    InternalError = 6,
};

enum class MessageType : uint8_t {
    LicenseRequest = 0,
    LicenseRenewal = 1,
    LicenseRelease = 2,
    IndividualizationRequest = 3,
};

enum class SessionType : uint8_t {
    Temporary = 0,
    PersistentUsageRecord = 1,
    PersistentLicense = 2,
};

struct KeyStatusEntry {
    std::vector<uint8_t> keyId;
    KeyStatus status = KeyStatus::StatusPending;
};

struct SessionCallbacks {
    std::function<void(MessageType, std::vector<uint8_t>)> onMessage;
    std::function<void(std::vector<KeyStatusEntry>)> onKeysChanged;
    std::function<void(std::string)> onSessionIdChanged;
};

struct RequestResult {
    bool ok = false;
    std::string sessionId;
    MessageType messageType = MessageType::LicenseRequest;
    std::vector<uint8_t> message;
    bool needsIndividualization = false;
};

struct UpdateResult {
    bool ok = false;
    bool sessionClosed = false;
    bool hasChangedKeys = false;
    std::vector<KeyStatusEntry> keys;
    bool hasMessage = false;
    MessageType messageType = MessageType::LicenseRequest;
    std::vector<uint8_t> message;
};

class CdmSession {
public:
    virtual ~CdmSession() = default;
    virtual void setCallbacks(SessionCallbacks callbacks) noexcept = 0;
    virtual RequestResult requestLicense(SessionType sessionType, const char* initDataType, std::span<const uint8_t> initData) noexcept = 0;
    virtual UpdateResult updateLicense(const char* sessionId, SessionType sessionType, std::span<const uint8_t> response) noexcept = 0;
    virtual bool loadSession(SessionType sessionType, const char* sessionId, std::vector<KeyStatusEntry>& outKeys) noexcept = 0;
    virtual void closeSession(const char* sessionId) noexcept = 0;
    virtual UpdateResult removeSessionData(const char* sessionId, SessionType sessionType) noexcept = 0;
};

class CdmInstance {
public:
    virtual ~CdmInstance() = default;
    virtual bool initialize(bool allowDistinctiveIdentifier, bool allowPersistentState, const char* storageDir) noexcept = 0;
    virtual bool setServerCertificate(std::span<const uint8_t> certificate) noexcept = 0;
    virtual std::unique_ptr<CdmSession> createSession() noexcept = 0;
};

bool isPlayReadyAvailable() noexcept;
bool isWidevineAvailable() noexcept;
std::string widevineCdmPath() noexcept;
bool supportsKeySystem(const char* keySystem) noexcept;
std::unique_ptr<CdmInstance> createInstance(const char* keySystem) noexcept;

} // namespace Nebula::Cdm
