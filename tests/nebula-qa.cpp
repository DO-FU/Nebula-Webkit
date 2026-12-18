#include <windows.h>
#include <WebKit/WebKit2_C.h>
#include <WebKit/WKView.h>
#include <WebKit/WKContextConfigurationRef.h>
#include <WebKit/WKContextPrivate.h>
#include <WebKit/WKPageConfigurationRef.h>
#include <WebKit/WKMutableDictionary.h>
#include <WebKit/WKPreferencesRefPrivate.h>
#include <WebKit/WKURLSchemeHandlerRef.h>
#include <WebKit/WKWebsiteDataStoreRef.h>
#include <WebKit/WKUserContentControllerRef.h>
#include <WebKit/WKUserContentExtensionStoreRef.h>
#include <cstdio>
#include <cstring>
#include <string>

extern "C" __declspec(dllimport) const char* NebulaEngineVersion();

static bool s_compiled = false;
static WKUserContentFilterRef s_rule = nullptr;

static void onCompiled(WKUserContentFilterRef filter, WKUserContentExtensionStoreResult result, void*)
{
    if (result == kWKUserContentExtensionStoreSuccess)
        s_rule = filter;
    s_compiled = true;
}

static void onSchemeStart(WKPageConfigurationRef, WKURLSchemeTaskRef task, const void*)
{
    auto urlRef = WKURLSchemeTaskCopyRequestURL(task);
    auto strRef = urlRef ? WKURLCopyString(urlRef) : nullptr;
    size_t len = strRef ? WKStringGetMaximumUTF8CStringSize(strRef) : 0;
    std::string url(len, '\0');
    if (strRef && len) {
        size_t actual = WKStringGetUTF8CString(strRef, url.data(), len);
        if (actual) url.resize(actual - 1);
    }
    if (strRef) WKRelease(strRef);
    if (urlRef) WKRelease(urlRef);

    const char* html = "<!doctype html><title>EXT_OK</title><body>Nebula Extension OK</body>";
    auto headers = WKMutableDictionaryCreate();
    auto k = WKStringCreateWithUTF8CString("Access-Control-Allow-Origin");
    auto v = WKStringCreateWithUTF8CString("*");
    WKDictionarySetItem(headers, k, v);
    auto reason = WKStringCreateWithUTF8CString("OK");
    auto mime = WKStringCreateWithUTF8CString("text/html");
    WKURLSchemeTaskDidReceiveResponseWithHeaders(task, 200, reason, mime, std::strlen(html), headers);
    WKURLSchemeTaskDidReceiveData(task, html, std::strlen(html));
    WKURLSchemeTaskDidFinish(task);
    WKRelease(mime);
    WKRelease(reason);
    WKRelease(v);
    WKRelease(k);
    WKRelease(headers);
    std::printf("SCHEME_HIT %s\n", url.c_str());
}

template<class Predicate>
static bool until(Predicate condition, DWORD timeoutMs = 20000)
{
    ULONGLONG start = GetTickCount64();
    while (GetTickCount64() - start < timeoutMs) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (condition())
            return true;
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 15, QS_ALLINPUT);
    }
    return false;
}

static std::string wkToUtf8(WKStringRef s)
{
    if (!s) return {};
    size_t maxLen = WKStringGetMaximumUTF8CStringSize(s);
    std::string out(maxLen, '\0');
    size_t actual = WKStringGetUTF8CString(s, out.data(), maxLen);
    if (actual) out.resize(actual - 1);
    else out.clear();
    return out;
}

static WKStringRef str(const char* value) { return WKStringCreateWithUTF8CString(value); }

int main(int argc, char** argv)
{
    setbuf(stdout, nullptr);
    if (argc != 2 || std::strcmp(NebulaEngineVersion(), argv[1])) {
        std::printf("FAIL version mismatch (%s)\n", NebulaEngineVersion());
        return 1;
    }
    std::printf("PASS EngineVersion=%s\n", NebulaEngineVersion());
    if (FAILED(OleInitialize(nullptr))) return 2;

    HWND parent = CreateWindowExW(0, L"STATIC", L"Nebula QA", WS_OVERLAPPEDWINDOW,
        0, 0, 800, 600, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!parent) return 3;

    auto ctx = WKContextCreateWithConfiguration(WKContextConfigurationCreate());
    auto moz = str("moz-extension");
    auto chr = str("chrome-extension");
    WKContextRegisterURLSchemeAsSecure(ctx, moz);
    WKContextRegisterURLSchemeAsSecure(ctx, chr);
    WKContextRegisterURLSchemeAsCORSEnabled(ctx, moz);
    WKContextRegisterURLSchemeAsCORSEnabled(ctx, chr);

    auto prefs = WKPreferencesCreate();
    auto mseKey = str("MediaSourceEnabled");
    WKPreferencesSetBoolValueForKeyForTesting(prefs, true, mseKey);

    auto cfg = WKPageConfigurationCreate();
    WKPageConfigurationSetContext(cfg, ctx);
    WKPageConfigurationSetPreferences(cfg, prefs);
    WKPageConfigurationSetWebsiteDataStore(cfg, WKWebsiteDataStoreCreateNonPersistentDataStore());
    WKPageConfigurationSetURLSchemeHandlerForURLScheme(cfg, moz, onSchemeStart, nullptr, nullptr);
    WKPageConfigurationSetURLSchemeHandlerForURLScheme(cfg, chr, onSchemeStart, nullptr, nullptr);

    auto ctrl = WKUserContentControllerCreate();
    WKPageConfigurationSetUserContentController(cfg, ctrl);

    auto store = WKUserContentExtensionStoreCreate(str("qa-rules"));
    WKUserContentExtensionStoreCompile(store, str("qa-block"), str(R"JSON(
        [{"trigger":{"url-filter":"^https?://ads\\.qa\\.test/"},"action":{"type":"block"}}]
    )JSON"), nullptr, onCompiled);
    if (!until([] { return s_compiled; }) || !s_rule) {
        std::printf("FAIL ContentRule compile\n");
        return 4;
    }
    WKUserContentControllerAddUserContentFilter(ctrl, s_rule);
    std::printf("PASS ContentRuleCompile\n");

    auto view = WKViewCreate({0, 0, 800, 600}, cfg, parent);
    WKViewSetIsInWindow(view, true);
    ShowWindow(parent, SW_SHOWNOACTIVATE);
    ShowWindow(WKViewGetWindow(view), SW_SHOWNOACTIVATE);
    WKPageRef page = WKViewGetPage(view);

    // 1. Verify moz-extension:// URL scheme handler
    WKPageLoadURL(page, WKURLCreateWithUTF8CString("moz-extension://qa-ext/options.html"));
    bool extOk = until([page] {
        auto t = WKPageCopyTitle(page);
        std::string s = wkToUtf8(t);
        if (t) WKRelease(t);
        return s == "EXT_OK";
    });
    if (!extOk) {
        std::printf("FAIL moz-extension scheme did not load EXT_OK\n");
        DestroyWindow(parent);
        return 5;
    }
    std::printf("PASS MozExtensionScheme\n");

    // 2. Verify Content Blocker blocks ^https?://ads.qa.test/ + MSE codec matrix + EME V3 CDM checks
    const char* qaHtml = R"HTML(<!doctype html><title>PENDING</title>
        <script src="https://ads.qa.test/ad.js" onerror="window.__adBlocked=true" onload="window.__adBlocked=false"></script>
        <script>
            async function probeKeySystem(ks, extra) {
                let stage = 'init';
                try {
                    if (typeof navigator.requestMediaKeySystemAccess !== 'function') return 'no-api';
                    const cfg = [{
                        initDataTypes: ['cenc', 'keyids'],
                        videoCapabilities: [{ contentType: 'video/mp4; codecs="avc1.42E01E"', robustness: extra || '' }]
                    }];
                    stage = 'req';
                    const access = await navigator.requestMediaKeySystemAccess(ks, cfg);
                    stage = 'createKeys';
                    const keys = await access.createMediaKeys();
                    stage = 'createSess';
                    const session = keys.createSession();
                    return !!session ? 'true' : 'no-sess';
                } catch (e) {
                    return stage + ':' + (e && e.name ? e.name : '?') + ':' + (e && e.message ? e.message : String(e));
                }
            }
            setTimeout(async () => {
                const ms = window.MediaSource;
                const h264 = ms && ms.isTypeSupported('video/mp4; codecs="avc1.42E01E"');
                const hevc = ms && ms.isTypeSupported('video/mp4; codecs="hvc1.1.6.L93.B0"');
                const vp9  = ms && ms.isTypeSupported('video/webm; codecs="vp09.00.10.08"');
                const av1  = ms && ms.isTypeSupported('video/mp4; codecs="av01.0.04M.08"');
                const aac  = ms && ms.isTypeSupported('audio/mp4; codecs="mp4a.40.2"');
                const heaac = ms && ms.isTypeSupported('audio/mp4; codecs="mp4a.40.5"');
                const muxed = ms && ms.isTypeSupported('video/mp4; codecs="avc1.64001f, mp4a.40.2"');
                const opus = ms && ms.isTypeSupported('audio/webm; codecs="opus"');
                const hls = document.createElement('video').canPlayType('application/vnd.apple.mpegurl') !== '';
                const emeApi = typeof navigator.requestMediaKeySystemAccess === 'function';
                const emeCk = await probeKeySystem('org.w3.clearkey', '');
                const emePr = await probeKeySystem('com.microsoft.playready.recommendation', '');
                const emeWv = await probeKeySystem('com.widevine.alpha', 'SW_SECURE_CRYPTO');
                document.title = `QA|blk=${!!window.__adBlocked}|h264=${h264}|hevc=${hevc}|vp9=${vp9}|av1=${av1}|aac=${aac}|heaac=${heaac}|muxed=${muxed}|opus=${opus}|hls=${hls}|eme_api=${emeApi}|eme_ck=${emeCk}|eme_pr=${emePr}|eme_wv=${emeWv}`;
            }, 250);
        </script>)HTML";
    WKPageLoadHTMLString(page, str(qaHtml), WKURLCreateWithUTF8CString("https://qa.local/check"));

    std::string resultTitle;
    bool qaDone = until([&] {
        auto t = WKPageCopyTitle(page);
        resultTitle = wkToUtf8(t);
        if (t) WKRelease(t);
        return resultTitle.rfind("QA|", 0) == 0;
    });
    DestroyWindow(parent);

    if (!qaDone) {
        std::printf("FAIL timeout waiting for QA HTML (title=%s)\n", resultTitle.c_str());
        return 6;
    }
    std::printf("RESULT %s\n", resultTitle.c_str());
    bool corePass = resultTitle.find("blk=true") != std::string::npos
        && resultTitle.find("h264=true") != std::string::npos
        && resultTitle.find("hevc=true") != std::string::npos
        && resultTitle.find("vp9=true") != std::string::npos
        && resultTitle.find("av1=true") != std::string::npos
        && resultTitle.find("|aac=true|") != std::string::npos
        && resultTitle.find("heaac=true") != std::string::npos
        && resultTitle.find("muxed=true") != std::string::npos
        && resultTitle.find("hls=true") != std::string::npos
        && resultTitle.find("eme_api=true") != std::string::npos
        && resultTitle.find("eme_ck=true") != std::string::npos
        && resultTitle.find("eme_pr=true") != std::string::npos;
    if (!corePass) {
        std::printf("FAIL core QA matrix assertion failed\n");
        return 7;
    }
    std::printf("PASS AllCoreEngineQA\n");
    return 0;
}
