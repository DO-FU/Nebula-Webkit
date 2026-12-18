#include <windows.h>
#include <WebKit/WebKit2_C.h>
#include <WebKit/WKView.h>
#include <WebKit/WKContextConfigurationRef.h>
#include <WebKit/WKWebsiteDataStoreRef.h>
#include <WebKit/WKUserScriptRef.h>
#include <WebKit/WKUserContentControllerRef.h>
#include <WebKit/WKUserContentExtensionStoreRef.h>
#include <cstdio>
#include <cstring>
extern "C" __declspec(dllimport) const char* NebulaEngineVersion();

static bool compiled;
static WKUserContentFilterRef rule;
static void onCompiled(WKUserContentFilterRef filter, WKUserContentExtensionStoreResult result, void*)
{
    if (result == kWKUserContentExtensionStoreSuccess)
        rule = filter;
    compiled = true;
}

template<class Predicate> static bool until(Predicate condition)
{
    ULONGLONG start = GetTickCount64();
    while (GetTickCount64() - start < 20000) {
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

static WKStringRef str(const char* value) { return WKStringCreateWithUTF8CString(value); }

int main(int argc, char** argv)
{
    setbuf(stdout, nullptr);
    if (argc != 2 || std::strcmp(NebulaEngineVersion(), argv[1])) return 8;
    std::printf("Nebula Engine %s / WebKit + JavaScriptCore\n", NebulaEngineVersion());
    if (FAILED(OleInitialize(nullptr))) return 1;
    auto parent = CreateWindowExW(0, L"STATIC", L"Engine test", WS_OVERLAPPEDWINDOW,
        0, 0, 640, 480, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!parent) return 2;
    auto config = WKPageConfigurationCreate();
    auto context = WKContextCreateWithConfiguration(WKContextConfigurationCreate());
    WKPageConfigurationSetContext(config, context);
    WKPageConfigurationSetWebsiteDataStore(config, WKWebsiteDataStoreCreateNonPersistentDataStore());
    auto controller = WKUserContentControllerCreate();
    WKPageConfigurationSetUserContentController(config, controller);
    auto store = WKUserContentExtensionStoreCreate(str("ce-test-rules"));
    if (!store) return 3;
    WKUserContentExtensionStoreCompile(store, str("ce-test"), str(R"JSON(
        [{"trigger":{"url-filter":".*"},"action":{"type":"css-display-none","selector":"#ad"}}]
    )JSON"), nullptr, onCompiled);
    if (!until([] { return compiled; }) || !rule) return 4;
    WKUserContentControllerAddUserContentFilter(controller, rule);
    auto world = str("org.example.ce.isolation");
    auto code = str("globalThis.cePrivate = true; document.body.dataset.injected = 'yes';");
    auto makeScript = [=](WKArrayRef allow, WKArrayRef deny) {
        return WKUserScriptCreateWithSourceAndMatchPatterns(code, kWKInjectAtDocumentEnd, true, allow, deny, world);
    };
    WKTypeRef allow[] = { str("https://orion.test/*") };
    WKTypeRef deny[] = { str("https://orion.test/deny/*") };
    auto denied = WKArrayCreate(deny, 1);
    if (makeScript(WKArrayCreate(nullptr, 0), denied)) return 5;
    auto script = makeScript(WKArrayCreate(allow, 1), denied);
    if (!script) return 6;
    WKUserContentControllerAddUserScript(controller, script);
    auto view = WKViewCreate({0, 0, 640, 480}, config, parent);
    WKViewSetIsInWindow(view, true);
    ShowWindow(parent, SW_SHOWNOACTIVATE);
    ShowWindow(WKViewGetWindow(view), SW_SHOWNOACTIVATE);
    auto page = WKViewGetPage(view);
    auto test = [page](const char* origin, const char* expected) {
        auto html = str(R"HTML(<!doctype html><title>pending</title><div id="ad">ad</div>
          <script>addEventListener('load',()=>setTimeout(()=>{
            const hidden=getComputedStyle(document.getElementById('ad')).display==='none';
            document.title=location.pathname+'|'+(document.body.dataset.injected||'no')+'|'+
              typeof globalThis.cePrivate+'|'+hidden;
          },100));</script>)HTML");
        WKPageLoadHTMLString(page, html, WKURLCreateWithUTF8CString(origin));
        bool ok = until([&] {
            auto title = WKPageCopyTitle(page);
            bool matches = title && WKStringIsEqualToUTF8CString(title, expected);
            if (title) WKRelease(title);
            return matches;
        });
        std::printf("%s %s\n", ok ? "PASS" : "FAIL", origin);
        return ok;
    };
    bool ok = test("https://orion.test/allow/", "/allow/|yes|undefined|true")
        && test("https://orion.test/deny/", "/deny/|no|undefined|true")
        && test("https://unrelated.test/other/", "/other/|no|undefined|true");
    // WM_DESTROY and focus notifications still dispatch through WebView.
    DestroyWindow(parent);
    WKPageClose(page);
    WKRelease(view);
    OleUninitialize();
    return ok ? 0 : 7;
}
