// WebView2 宿主：承载现代 Web UI，并提供与 C 后端的消息桥
#include <windows.h>
#include <windowsx.h>
#include <wrl.h>
#include <wrl/implements.h>
#include <string>
#include <cstdio>
#include <dwmapi.h>
#include <shellapi.h>
#include "WebView2.h"
#include "WebView2EnvironmentOptions.h"

using namespace Microsoft::WRL;

extern "C" int XzHandleCommand(const char* cmd, const char* a1, const char* a2, char* out, int cap);
extern "C" int XzGetSyncToken(char* out, int cap);

static HWND g_hwnd = nullptr;
static ComPtr<ICoreWebView2Controller> g_controller;
static ComPtr<ICoreWebView2> g_webview;
static int g_ready = 0;

static std::wstring ExePath() {
    wchar_t p[MAX_PATH] = {0};
    GetModuleFileNameW(nullptr, p, MAX_PATH);
    return p;
}

static std::wstring ExeDir() {
    std::wstring s = ExePath();
    size_t i = s.find_last_of(L"\\/");
    return i == std::wstring::npos ? L"." : s.substr(0, i);
}

static std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}

static std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

static int IsAppLocal(const std::wstring& url) {
    const wchar_t* prefix = L"https://app.local/";
    const wchar_t* exact = L"https://app.local";
    if (_wcsnicmp(url.c_str(), prefix, wcslen(prefix)) == 0) return 1;
    if (_wcsicmp(url.c_str(), exact) == 0) return 1;
    return 0;
}

static bool DebugEnabled() {
    wchar_t v[16] = {0};
    DWORD n = GetEnvironmentVariableW(L"XIZHAO_DEBUG", v, 16);
    return n > 0 && v[0] == L'1' && (v[1] == 0 || v[1] == L' ' || v[1] == L'\t');
}

static std::wstring JsEscape(const std::wstring& s) {
    std::wstring o;
    o.reserve(s.size() + 16);
    for (wchar_t c : s) {
        switch (c) {
        case L'\\': o += L"\\\\"; break;
        case L'"': o += L"\\\""; break;
        case L'\n': o += L"\\n"; break;
        case L'\r': break;
        case L'\t': o += L"\\t"; break;
        default:
            if (c < 0x20) { wchar_t b[8]; swprintf(b, 8, L"\\u%04x", (unsigned)c); o += b; }
            else o += c;
        }
    }
    return o;
}

class MsgHandler : public RuntimeClass<RuntimeClassFlags<ClassicCom>, ICoreWebView2WebMessageReceivedEventHandler> {
public:
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2* sender, ICoreWebView2WebMessageReceivedEventArgs* args) override {
        LPWSTR src = nullptr;
        if (FAILED(args->get_Source(&src)) || !src) return S_OK;
        std::wstring source = src;
        CoTaskMemFree(src);
        if (!IsAppLocal(source)) return S_OK;
        LPWSTR raw = nullptr;
        if (FAILED(args->TryGetWebMessageAsString(&raw)) || !raw) return S_OK;
        std::string msg = WideToUtf8(raw);
        CoTaskMemFree(raw);

        size_t t1 = msg.find('\t');
        if (t1 == std::string::npos) return S_OK;
        std::string id = msg.substr(0, t1);
        size_t t2 = msg.find('\t', t1 + 1);
        std::string cmd = t2 == std::string::npos ? msg.substr(t1 + 1) : msg.substr(t1 + 1, t2 - t1 - 1);
        std::string a1, a2;
        if (t2 != std::string::npos) {
            size_t t3 = msg.find('\t', t2 + 1);
            if (t3 == std::string::npos) a1 = msg.substr(t2 + 1);
            else { a1 = msg.substr(t2 + 1, t3 - t2 - 1); a2 = msg.substr(t3 + 1); }
        }

        if (cmd == "openurl") {
            if (a1.rfind("https://console.volcengine.com/speech/", 0) == 0 ||
                a1.rfind("https://www.volcengine.com/docs/", 0) == 0) {
                std::wstring w = Utf8ToWide(a1);
                ShellExecuteW(g_hwnd, L"open", w.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
            return S_OK;
        }
        if (cmd == "window") {
            if (a1 == "drag") { ReleaseCapture(); SendMessageW(g_hwnd, WM_NCLBUTTONDOWN, HTCAPTION, 0); }
            else if (a1 == "min") ShowWindow(g_hwnd, SW_MINIMIZE);
            else if (a1 == "max") ShowWindow(g_hwnd, IsZoomed(g_hwnd) ? SW_RESTORE : SW_MAXIMIZE);
            else if (a1 == "maximize") ShowWindow(g_hwnd, SW_MAXIMIZE);
            else if (a1 == "restore") ShowWindow(g_hwnd, SW_RESTORE);
            else if (a1 == "toggle") ShowWindow(g_hwnd, IsZoomed(g_hwnd) ? SW_RESTORE : SW_MAXIMIZE);
            else if (a1 == "close") PostMessageW(g_hwnd, WM_CLOSE, 0, 0);
            return S_OK;
        }

        static char out[4 * 1024 * 1024];
        out[0] = 0;
        if (!XzHandleCommand(cmd.c_str(), a1.c_str(), a2.c_str(), out, (int)sizeof(out))) out[0] = 0;

        std::wstring script = L"window.__xzResolve(" + Utf8ToWide(id) + L",\"" + JsEscape(Utf8ToWide(out)) + L"\");";
        if (g_webview) g_webview->ExecuteScript(script.c_str(), nullptr);
        return S_OK;
    }
};

/* 摄像头/麦克风权限：仅对本地 app.local 页面放行（手势控制需要摄像头） */
/* 为本机后端请求（127.0.0.1/localhost:8765-8768）自动附加 X-Sync-Token，
 * 桌面 UI 的 fetch 调用无需自行处理令牌，同时保持回环接口必须带令牌的安全策略。 */
class TokenHeaderHandler : public RuntimeClass<RuntimeClassFlags<ClassicCom>, ICoreWebView2WebResourceRequestedEventHandler> {
public:
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2* sender, ICoreWebView2WebResourceRequestedEventArgs* args) override {
        (void)sender;
        if (!args) return S_OK;
        ComPtr<ICoreWebView2WebResourceRequest> req;
        if (FAILED(args->get_Request(&req)) || !req) return S_OK;
        LPWSTR uri = nullptr;
        if (FAILED(req->get_Uri(&uri)) || !uri) return S_OK;
        std::wstring u = uri;
        CoTaskMemFree(uri);
        if (u.find(L"http://127.0.0.1:876") != 0 && u.find(L"http://localhost:876") != 0) return S_OK;
        char tok[256];
        if (!XzGetSyncToken(tok, (int)sizeof(tok)) || !tok[0]) return S_OK;
        ComPtr<ICoreWebView2HttpRequestHeaders> hdrs;
        if (FAILED(req->get_Headers(&hdrs)) || !hdrs) return S_OK;
        LPWSTR existing = nullptr;
        if (SUCCEEDED(hdrs->GetHeader(L"X-Sync-Token", &existing)) && existing) {
            CoTaskMemFree(existing);
            return S_OK;
        }
        std::wstring wt = Utf8ToWide(tok);
        hdrs->SetHeader(L"X-Sync-Token", wt.c_str());
        return S_OK;
    }
};

class PermHandler : public RuntimeClass<RuntimeClassFlags<ClassicCom>, ICoreWebView2PermissionRequestedEventHandler> {
public:
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2* sender, ICoreWebView2PermissionRequestedEventArgs* args) override {
        if (!args) return S_OK;
        COREWEBVIEW2_PERMISSION_KIND kind = COREWEBVIEW2_PERMISSION_KIND_UNKNOWN_PERMISSION;
        args->get_PermissionKind(&kind);
        if (kind == COREWEBVIEW2_PERMISSION_KIND_CAMERA ||
            kind == COREWEBVIEW2_PERMISSION_KIND_MICROPHONE ||
            kind == COREWEBVIEW2_PERMISSION_KIND_CLIPBOARD_READ) {
            LPWSTR uri = nullptr;
            std::wstring originStr;
            if (SUCCEEDED(args->get_Uri(&uri)) && uri) {
                originStr = uri;
                CoTaskMemFree(uri);
            }
            if (IsAppLocal(originStr)) args->put_State(COREWEBVIEW2_PERMISSION_STATE_ALLOW);
            else args->put_State(COREWEBVIEW2_PERMISSION_STATE_DENY);
        }
        return S_OK;
    }
};

class CtrlCompleted : public RuntimeClass<RuntimeClassFlags<ClassicCom>, ICoreWebView2CreateCoreWebView2ControllerCompletedHandler> {
public:
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT result, ICoreWebView2Controller* ctrl) override {
        if (FAILED(result) || !ctrl) {
            MessageBoxW(g_hwnd, L"WebView2 初始化失败，请确认已安装 WebView2 Runtime。", L"犀照", MB_OK | MB_ICONERROR);
            return S_OK;
        }
        g_controller = ctrl;
        ctrl->get_CoreWebView2(&g_webview);
        ComPtr<ICoreWebView2Settings> st;
        if (SUCCEEDED(g_webview->get_Settings(&st)) && st) {
            st->put_AreDefaultContextMenusEnabled(FALSE);
            st->put_IsStatusBarEnabled(FALSE);
            st->put_AreDevToolsEnabled(DebugEnabled() ? TRUE : FALSE);
            /* 安全加固：禁用页面缩放（Ctrl+滚轮 / 触控捏合） */
            st->put_IsZoomControlEnabled(FALSE);
            /* 安全加固：关闭浏览器快捷键（F5 刷新、Ctrl+F 查找、Ctrl+P 打印、F12 等）。
             * 按 WebView2 官方定义，Ctrl+C/V/X/A/Z 等编辑快捷键不受此项影响，仍可正常使用。
             * 不关闭 AreDefaultScriptDialogsEnabled：前端仍在使用 confirm/alert。 */
            ComPtr<ICoreWebView2Settings3> st3;
            if (SUCCEEDED(st.As(&st3)) && st3) {
                st3->put_AreBrowserAcceleratorKeysEnabled(FALSE);
            }
        }
        ComPtr<ICoreWebView2_3> wv3;
        if (SUCCEEDED(g_webview.As(&wv3)) && wv3) {
            std::wstring folder = ExeDir() + L"\\ui";
            wv3->SetVirtualHostNameToFolderMapping(L"app.local", folder.c_str(), COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW);
        }
        EventRegistrationToken tok = {};
        g_webview->add_WebMessageReceived(Make<MsgHandler>().Get(), &tok);
        EventRegistrationToken tokPerm = {};
        g_webview->add_PermissionRequested(Make<PermHandler>().Get(), &tokPerm);
        g_webview->AddWebResourceRequestedFilter(L"http://127.0.0.1:*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
        g_webview->AddWebResourceRequestedFilter(L"http://localhost:*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
        EventRegistrationToken tokReq = {};
        g_webview->add_WebResourceRequested(Make<TokenHeaderHandler>().Get(), &tokReq);

        /* 向前端注入端口偏移与统一后端 API 基址（XZ_PORT_OFFSET 隔离调试实例） */
        {
            int poff = 0;
            wchar_t ob[16] = {0};
            if (GetEnvironmentVariableW(L"XZ_PORT_OFFSET", ob, 16) > 0) poff = _wtoi(ob);
            wchar_t inj[200];
            _snwprintf(inj, 200, L"window.__xzApiBase='http://127.0.0.1:%d';window.__xzPortOffset=%d;", 8766 + poff, poff);
            g_webview->AddScriptToExecuteOnDocumentCreated(inj, nullptr);
        }
        RECT rc; GetClientRect(g_hwnd, &rc);
        ctrl->put_Bounds(rc);
        ctrl->put_IsVisible(TRUE);
        g_webview->Navigate(L"https://app.local/index.html?v=65");
        g_ready = 1;
        return S_OK;
    }
};

class EnvCompleted : public RuntimeClass<RuntimeClassFlags<ClassicCom>, ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler> {
public:
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT result, ICoreWebView2Environment* env) override {
        if (FAILED(result) || !env) {
            MessageBoxW(g_hwnd, L"WebView2 环境创建失败，请安装 Microsoft Edge WebView2 Runtime。", L"犀照", MB_OK | MB_ICONERROR);
            return S_OK;
        }
        env->CreateCoreWebView2Controller(g_hwnd, Make<CtrlCompleted>().Get());
        return S_OK;
    }
};

static void LogWeb(const wchar_t* msg, HRESULT hr) {
    std::wstring p = ExeDir() + L"\\data\\webview.log";
    FILE* f = _wfopen(p.c_str(), L"ab");
    if (!f) return;
    fwprintf(f, L"%s hr=0x%08lx\n", msg, (unsigned long)hr);
    fclose(f);
}

static void CreateWebView() {
    std::wstring dataDir = ExeDir() + L"\\data\\webview2";
    CreateDirectoryW((ExeDir() + L"\\data").c_str(), nullptr);
    CreateDirectoryW(dataDir.c_str(), nullptr);
    auto options = Make<CoreWebView2EnvironmentOptions>();
    std::wstring args =
        L"--use-fake-ui-for-media-stream --autoplay-policy=no-user-gesture-required "
        L"--force_high_performance_gpu --enable-gpu-rasterization --ignore-gpu-blocklist "
        L"--disable-features=BlockInsecurePrivateNetworkRequests,PrivateNetworkAccessSendPreflights";
    if (DebugEnabled()) {
        int poff = 0;
        wchar_t ob[16] = {0};
        if (GetEnvironmentVariableW(L"XZ_PORT_OFFSET", ob, 16) > 0) poff = _wtoi(ob);
        wchar_t pbuf[80];
        _snwprintf(pbuf, 80, L" --remote-debugging-port=%d", 9223 + poff);
        pbuf[79] = 0;
        args += pbuf;
    }
    options->put_AdditionalBrowserArguments(args.c_str());
    auto handler = Make<EnvCompleted>();
    // 自包含优先：程序目录内的固定版运行库
    std::wstring localRt = ExeDir() + L"\\WebView2Runtime";
    if (GetFileAttributesW((localRt + L"\\msedgewebview2.exe").c_str()) == INVALID_FILE_ATTRIBUTES)
        localRt.clear();
    HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(localRt.empty() ? nullptr : localRt.c_str(), dataDir.c_str(), options.Get(), handler.Get());
    LogWeb(L"CreateCoreWebView2EnvironmentWithOptions", hr);
    if (FAILED(hr)) MessageBoxW(g_hwnd, L"无法加载 WebView2。", L"犀照", MB_OK | MB_ICONERROR);
}

static LRESULT CALLBACK HostProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_SIZE:
        if (g_controller) { RECT rc; GetClientRect(h, &rc); g_controller->put_Bounds(rc); }
        return 0;
    case WM_GETMINMAXINFO: {
        auto mmi = (MINMAXINFO*)l;
        MONITORINFO mi = { sizeof(mi) };
        if (GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi)) {
            mmi->ptMaxPosition.x = mi.rcWork.left;
            mmi->ptMaxPosition.y = mi.rcWork.top;
            mmi->ptMaxSize.x = mi.rcWork.right - mi.rcWork.left;
            mmi->ptMaxSize.y = mi.rcWork.bottom - mi.rcWork.top;
        }
        mmi->ptMinTrackSize.x = 1180;
        mmi->ptMinTrackSize.y = 760;
        return 0;
    }
    case WM_NCHITTEST: {
        POINT p = { GET_X_LPARAM(l), GET_Y_LPARAM(l) };
        ScreenToClient(h, &p);
        RECT rc; GetClientRect(h, &rc);
        const int e = 6;
        bool L = p.x < e, R = p.x > rc.right - e, T = p.y < e, B = p.y > rc.bottom - e;
        if (T && L) return HTTOPLEFT;
        if (T && R) return HTTOPRIGHT;
        if (B && L) return HTBOTTOMLEFT;
        if (B && R) return HTBOTTOMRIGHT;
        if (L) return HTLEFT;
        if (R) return HTRIGHT;
        if (T) return HTTOP;
        if (B) return HTBOTTOM;
        return HTCLIENT;
    }
    case WM_CLOSE:
        DestroyWindow(h);
        return 0;
    case WM_DESTROY:
        g_controller = nullptr;
        g_webview = nullptr;
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

extern "C" int WebAppRun(HINSTANCE inst) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    WNDCLASSEXW wc = {0};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = HostProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = CreateSolidBrush(RGB(5, 6, 10));
    wc.hIcon = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, 0, 0, LR_DEFAULTSIZE | LR_SHARED);
    wc.hIconSm = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, 16, 16, LR_DEFAULTCOLOR);
    wc.lpszClassName = L"XzWebHost";
    RegisterClassExW(&wc);

    RECT work; SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    int ww = (int)((work.right - work.left) * 0.86);
    int hh = (int)((work.bottom - work.top) * 0.90);
    int x = work.left + ((work.right - work.left) - ww) / 2;
    int y = work.top + ((work.bottom - work.top) - hh) / 2;
    g_hwnd = CreateWindowExW(0, L"XzWebHost", L"犀照 · 刑侦全流程 AI 办案中枢",
        WS_POPUP | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX,
        x, y, ww, hh, nullptr, nullptr, inst, nullptr);
    if (!g_hwnd) return 1;
    SendMessageW(g_hwnd, WM_SETICON, ICON_BIG, (LPARAM)wc.hIcon);
    SendMessageW(g_hwnd, WM_SETICON, ICON_SMALL, (LPARAM)wc.hIconSm);

    DWORD corner = 2;
    DwmSetWindowAttribute(g_hwnd, 33, &corner, sizeof(corner));
    ShowWindow(g_hwnd, SW_SHOW);
    UpdateWindow(g_hwnd);
    CreateWebView();

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    CoUninitialize();
    return 0;
}

/* ---- 内网办案系统网页自动化：导航 / 注入 JS / 模拟真实鼠标键盘 ---- */
extern "C" int WebNavUtf8(const char* url) {
    if (!g_webview || !url || !*url) return 0;
    std::wstring w = Utf8ToWide(url);
    return SUCCEEDED(g_webview->Navigate(w.c_str())) ? 1 : 0;
}

extern "C" int WebEvalJs(const char* js) {
    if (!g_webview || !js) return 0;
    std::wstring w = Utf8ToWide(js);
    return SUCCEEDED(g_webview->ExecuteScript(w.c_str(), nullptr)) ? 1 : 0;
}

/* 通过 DevTools 协议派发真实输入事件（mouse/key），参数为 UTF-8 JSON 文本 */
extern "C" int WebCdp(const char* method, const char* paramsJson) {
    if (!g_webview || !method || !*method) return 0;
    std::wstring m = Utf8ToWide(method);
    std::wstring p = Utf8ToWide(paramsJson && *paramsJson ? paramsJson : "{}");
    return SUCCEEDED(g_webview->CallDevToolsProtocolMethod(m.c_str(), p.c_str(), nullptr)) ? 1 : 0;
}
