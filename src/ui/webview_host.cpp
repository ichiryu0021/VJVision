#include "webview_host.h"

#include <objbase.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <windowsx.h>

#include <QByteArray>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QUrl>

#include <algorithm>
#include <atomic>

namespace vj {
namespace {

constexpr wchar_t kVirtualHost[] = L"https://vjvision.localhost";
constexpr UINT kTimerCloseWatchdog = 1;
constexpr UINT WM_APP_MINIMIZE = WM_APP + 1;
constexpr UINT WM_APP_TOGGLE_MAXIMIZE = WM_APP + 2;
constexpr UINT WM_APP_DELAYED_CLOSE = WM_APP + 3;
constexpr UINT WM_APP_TOGGLE_FULLSCREEN = WM_APP + 4;

QString fromWide(const wchar_t* s) { return s ? QString::fromWCharArray(s) : QString(); }

QString hrText(HRESULT hr) {
    wchar_t* buf = nullptr;
    const DWORD n = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                                       FORMAT_MESSAGE_IGNORE_INSERTS,
                                   nullptr, static_cast<DWORD>(hr), 0,
                                   reinterpret_cast<LPWSTR>(&buf), 0, nullptr);
    QString msg = (n && buf) ? QString::fromWCharArray(buf, static_cast<int>(n)).trimmed() : QString();
    if (buf) LocalFree(buf);
    return QStringLiteral("0x%1%2").arg(static_cast<quint32>(hr), 8, 16, QChar('0'))
        .arg(msg.isEmpty() ? QString() : QStringLiteral(" ") + msg);
}

const wchar_t* mimeFor(const QString& path) {
    if (path.endsWith(QStringLiteral(".html"), Qt::CaseInsensitive)) return L"text/html";
    if (path.endsWith(QStringLiteral(".css"), Qt::CaseInsensitive)) return L"text/css";
    if (path.endsWith(QStringLiteral(".js"), Qt::CaseInsensitive)) return L"text/javascript";
    if (path.endsWith(QStringLiteral(".svg"), Qt::CaseInsensitive)) return L"image/svg+xml";
    if (path.endsWith(QStringLiteral(".png"), Qt::CaseInsensitive)) return L"image/png";
    if (path.endsWith(QStringLiteral(".json"), Qt::CaseInsensitive)) return L"application/json";
    if (path.endsWith(QStringLiteral(".txt"), Qt::CaseInsensitive)) return L"text/plain";
    if (path.endsWith(QStringLiteral(".woff2"), Qt::CaseInsensitive)) return L"font/woff2";
    return L"application/octet-stream";
}

} // namespace

WebViewHost::WebViewHost(HINSTANCE instance, const QString& userDataDir,
                         const QString& title, int width, int height)
    : instance_(instance), userDataDir_(QDir::cleanPath(userDataDir)), title_(title),
      requestedWidth_(width), requestedHeight_(height) {
    static std::atomic<int> hostCounter{0};
    className_ = QStringLiteral("VJVisionWebHost_") + QString::number(GetCurrentProcessId()) +
                 QStringLiteral("_") + QString::number(hostCounter.fetch_add(1));
}

WebViewHost::~WebViewHost() { shutdown(); }

void WebViewHost::log(const QString& line) {
    if (logPath_.isEmpty()) logPath_ = QDir(userDataDir_).filePath(QStringLiteral("webview2-host.log"));
    QFile f(logPath_);
    if (f.open(QIODevice::Append | QIODevice::Text)) {
        const QString stamp = QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss.zzz"));
        f.write((stamp + QStringLiteral("  ") + line + QStringLiteral("\n")).toUtf8());
    }
}

bool WebViewHost::start(MessageCallback onMessage, ExitCallback onExit) {
    onMessage_ = std::move(onMessage);
    onExit_ = std::move(onExit);
    QDir().mkpath(userDataDir_);
    QFile::remove(QDir(userDataDir_).filePath(QStringLiteral("webview2-host.log")));
    log(QStringLiteral("start: WebView2 host initializing; data dir = %1").arg(userDataDir_));

    APTTYPE apt = APTTYPE_CURRENT;
    APTTYPEQUALIFIER qual = APTTYPEQUALIFIER_NONE;
    if (FAILED(CoGetApartmentType(&apt, &qual)) || (apt != APTTYPE_STA && apt != APTTYPE_MAINSTA)) {
        lastError_ = QStringLiteral("The UI thread is not in a COM STA; WebView2 cannot start.");
        log(lastError_);
        return false;
    }

    LPWSTR versionRaw = nullptr;
    const HRESULT verHr = GetAvailableCoreWebView2BrowserVersionString(nullptr, &versionRaw);
    const QString runtime = fromWide(versionRaw);
    if (versionRaw) CoTaskMemFree(versionRaw);
    if (FAILED(verHr) || runtime.isEmpty()) {
        lastError_ = QStringLiteral("Microsoft Edge WebView2 Runtime 未安装或不可用（%1）。\n"
                                    "请安装 WebView2 Evergreen Runtime (x64) 后重试。").arg(hrText(verHr));
        log(lastError_);
        return false;
    }
    log(QStringLiteral("WebView2 Runtime %1").arg(runtime));

    // Preflight the user-data folder: an unusable UDF can make the runtime open a modal
    // error and never deliver the controller callback.
    QFileInfo udi(userDataDir_);
    if (!udi.exists() || !udi.isDir()) {
        lastError_ = QStringLiteral("WebView2 用户数据目录不可用：%1").arg(userDataDir_);
        log(lastError_);
        return false;
    }
    {
        QFile probe(QDir(userDataDir_).filePath(QStringLiteral(".vj_write_probe.tmp")));
        if (!probe.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            lastError_ = QStringLiteral("WebView2 用户数据目录不可写：%1").arg(userDataDir_);
            log(lastError_);
            return false;
        }
        probe.close();
        probe.remove();
    }

    systemDpi_ = GetDpiForSystem();
    brush_ = CreateSolidBrush(RGB(8, 10, 12));
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = &WebViewHost::StaticWndProc;
    wc.hInstance = instance_;
    wc.hIcon = LoadIconW(instance_, MAKEINTRESOURCEW(1));
    if (!wc.hIcon) wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = brush_;
    wc.lpszClassName = reinterpret_cast<LPCWSTR>(className_.utf16());
    if (!RegisterClassExW(&wc)) {
        lastError_ = QStringLiteral("RegisterClassExW failed: Win32 error %1").arg(GetLastError());
        log(lastError_);
        return false;
    }

    const int dpi = systemDpi_ ? static_cast<int>(systemDpi_) : 96;
    int width = MulDiv(requestedWidth_, dpi, 96);
    int height = MulDiv(requestedHeight_, dpi, 96);
    HMONITOR monitor = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!monitor || !GetMonitorInfoW(monitor, &mi)) {
        lastError_ = QStringLiteral("GetMonitorInfoW failed");
        log(lastError_);
        UnregisterClassW(reinterpret_cast<LPCWSTR>(className_.utf16()), instance_);
        return false;
    }
    const int workW = mi.rcWork.right - mi.rcWork.left;
    const int workH = mi.rcWork.bottom - mi.rcWork.top;
    width = std::min(width, std::max(900, workW - 40));
    height = std::min(height, std::max(600, workH - 40));
    const int x = mi.rcWork.left + (workW - width) / 2;
    const int y = mi.rcWork.top + (workH - height) / 2;
    const DWORD style = WS_POPUP | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX |
                        WS_SYSMENU | WS_CLIPCHILDREN;
    phase_ = Phase::Starting;
    const std::wstring wtitle = title_.toStdWString();
    if (!CreateWindowExW(WS_EX_APPWINDOW, reinterpret_cast<LPCWSTR>(className_.utf16()),
                         wtitle.c_str(), style, x, y, width, height, nullptr, nullptr,
                         instance_, this)) {
        lastError_ = QStringLiteral("CreateWindowExW failed: Win32 error %1").arg(GetLastError());
        log(lastError_);
        UnregisterClassW(reinterpret_cast<LPCWSTR>(className_.utf16()), instance_);
        return false;
    }
    windowDpi_ = GetDpiForWindow(hwnd_);
    gutter_ = MulDiv(5, static_cast<int>(windowDpi_), 96);
    ShowWindow(hwnd_, SW_SHOW);
    UpdateWindow(hwnd_);
    log(QStringLiteral("Window created (%1x%2 @ %3,%4, dpi=%5)").arg(width).arg(height).arg(x).arg(y).arg(windowDpi_));

    createEnvironment();
    if (phase_ == Phase::Done || !hwnd_) {
        lastError_ = lastError_.isEmpty() ? QStringLiteral("WebView2 initialization failed") : lastError_;
        return false;
    }
    return true;
}

bool WebViewHost::createEnvironment() {
    if (closing_ || !hwnd_) return false;
    phase_ = Phase::CreatingEnvironment;
    environmentOptions_ = Microsoft::WRL::Make<CoreWebView2EnvironmentOptions>();
    if (!environmentOptions_) {
        failStartup(QStringLiteral("Cannot allocate WebView2 environment options"));
        return false;
    }
    environmentHandler_ = Microsoft::WRL::Callback<
        ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
        [this](HRESULT hr, ICoreWebView2Environment* env) -> HRESULT {
            onEnvironmentCompleted(hr, env);
            return S_OK;
        });
    if (!environmentHandler_) {
        failStartup(QStringLiteral("Cannot create WebView2 environment handler"));
        return false;
    }
    log(QStringLiteral("CreateCoreWebView2EnvironmentWithOptions: userData=%1").arg(userDataDir_));
    const std::wstring udf = userDataDir_.toStdWString();
    const HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(
        nullptr, udf.c_str(), environmentOptions_.Get(), environmentHandler_.Get());
    if (FAILED(hr)) {
        failStartup(QStringLiteral("CreateCoreWebView2EnvironmentWithOptions failed: %1").arg(hrText(hr)));
        return false;
    }
    return true;
}

void WebViewHost::onEnvironmentCompleted(HRESULT hr, ICoreWebView2Environment* env) {
    if (closing_) {
        log(QStringLiteral("Environment callback arrived while closing"));
        shutdownWebView();
        finalizeWindow();
        return;
    }
    if (FAILED(hr) || !env) {
        failStartup(QStringLiteral("WebView2 environment creation failed: %1").arg(hrText(hr)));
        return;
    }
    environment_ = env;
    phase_ = Phase::CreatingController;
    controllerHandler_ = Microsoft::WRL::Callback<
        ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
        [this](HRESULT cHr, ICoreWebView2Controller* controller) -> HRESULT {
            onControllerCompleted(cHr, controller);
            return S_OK;
        });
    if (!controllerHandler_) {
        failStartup(QStringLiteral("Cannot create WebView2 controller handler"));
        return;
    }
    log(QStringLiteral("Environment ready; creating controller on hwnd=0x%1")
            .arg(static_cast<quintptr>(reinterpret_cast<quintptr>(hwnd_)), 0, 16));
    const HRESULT cHr = environment_->CreateCoreWebView2Controller(hwnd_, controllerHandler_.Get());
    if (FAILED(cHr)) failStartup(QStringLiteral("CreateCoreWebView2Controller failed: %1").arg(hrText(cHr)));
}

void WebViewHost::onControllerCompleted(HRESULT hr, ICoreWebView2Controller* controller) {
    if (closing_) {
        if (controller && SUCCEEDED(hr)) controller_ = controller;
        log(QStringLiteral("Controller callback arrived while closing"));
        shutdownWebView();
        finalizeWindow();
        return;
    }
    if (FAILED(hr) || !controller) {
        failStartup(QStringLiteral("CreateCoreWebView2Controller failed: %1").arg(hrText(hr)));
        return;
    }
    controller_ = controller;
    const HRESULT ghr = controller_->get_CoreWebView2(&webview_);
    if (FAILED(ghr) || !webview_) {
        failStartup(QStringLiteral("controller->get_CoreWebView2 failed: %1").arg(hrText(ghr)));
        return;
    }
    if (!configureWebView()) return;
}

bool WebViewHost::configureWebView() {
    Microsoft::WRL::ComPtr<ICoreWebView2Settings> settings;
    HRESULT hr = webview_->get_Settings(&settings);
    if (FAILED(hr) || !settings) {
        failStartup(QStringLiteral("webview->get_Settings failed: %1").arg(hrText(hr)));
        return false;
    }
    settings->put_IsWebMessageEnabled(TRUE);
    settings->put_IsStatusBarEnabled(FALSE);
    settings->put_IsZoomControlEnabled(FALSE);
    settings->put_AreDevToolsEnabled(FALSE);
    settings->put_AreDefaultContextMenusEnabled(FALSE);
    settings->put_AreDefaultScriptDialogsEnabled(FALSE);
    settings->put_IsBuiltInErrorPageEnabled(FALSE);

    Microsoft::WRL::ComPtr<ICoreWebView2Settings9> settings9;
    if (SUCCEEDED(settings.As(&settings9)) && settings9) {
        const HRESULT nhr = settings9->put_IsNonClientRegionSupportEnabled(TRUE);
        if (SUCCEEDED(nhr)) {
            BOOL enabled = FALSE;
            settings9->get_IsNonClientRegionSupportEnabled(&enabled);
            dragRegions_ = enabled != FALSE;
        }
        log(QStringLiteral("Settings9 non-client drag regions: enabled=%1 hr=%2")
                .arg(dragRegions_ ? 1 : 0).arg(hrText(nhr)));
    } else {
        log(QStringLiteral("ICoreWebView2Settings9 unavailable; CSS app-region drag disabled"));
    }

    auto attachFail = [this](const QString& what, HRESULT h) -> bool {
        failStartup(QStringLiteral("%1: %2").arg(what, hrText(h)));
        return false;
    };
    hr = webview_->add_WebMessageReceived(
        Microsoft::WRL::Callback<ICoreWebView2WebMessageReceivedEventHandler>(
            [this](ICoreWebView2* sender, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
                onWebMessage(sender, args);
                return S_OK;
            }).Get(), &messageToken_);
    if (FAILED(hr)) return attachFail(QStringLiteral("add_WebMessageReceived failed"), hr);
    hasMessageToken_ = true;

    hr = webview_->add_WebResourceRequested(
        Microsoft::WRL::Callback<ICoreWebView2WebResourceRequestedEventHandler>(
            [this](ICoreWebView2* sender, ICoreWebView2WebResourceRequestedEventArgs* args) -> HRESULT {
                return onWebResource(sender, args);
            }).Get(), &resourceToken_);
    if (FAILED(hr)) return attachFail(QStringLiteral("add_WebResourceRequested failed"), hr);
    hasResourceToken_ = true;

    hr = webview_->AddWebResourceRequestedFilter(L"https://vjvision.localhost/*",
                                                  COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
    if (FAILED(hr)) return attachFail(QStringLiteral("AddWebResourceRequestedFilter failed"), hr);

    hr = webview_->add_NavigationCompleted(
        Microsoft::WRL::Callback<ICoreWebView2NavigationCompletedEventHandler>(
            [this](ICoreWebView2* sender, ICoreWebView2NavigationCompletedEventArgs* args) -> HRESULT {
                onNavigationCompleted(sender, args);
                return S_OK;
            }).Get(), &navigationToken_);
    if (FAILED(hr)) return attachFail(QStringLiteral("add_NavigationCompleted failed"), hr);
    hasNavigationToken_ = true;

    hr = webview_->add_ProcessFailed(
        Microsoft::WRL::Callback<ICoreWebView2ProcessFailedEventHandler>(
            [this](ICoreWebView2* sender, ICoreWebView2ProcessFailedEventArgs* args) -> HRESULT {
                onProcessFailed(sender, args);
                return S_OK;
            }).Get(), &processFailedToken_);
    if (FAILED(hr)) log(QStringLiteral("add_ProcessFailed failed: %1").arg(hrText(hr)));
    else hasProcessFailedToken_ = true;

    controller_->put_IsVisible(TRUE);
    layoutWebView();
    phase_ = Phase::Ready;
    const QString startUrl = QStringLiteral("https://vjvision.localhost/") + startPath_;
    const std::wstring startWide = startUrl.toStdWString();
    log(QStringLiteral("Navigate %1").arg(startUrl));
    hr = webview_->Navigate(startWide.c_str());
    if (FAILED(hr)) return attachFail(QStringLiteral("webview->Navigate failed"), hr);
    return true;
}

void WebViewHost::onWebMessage(ICoreWebView2* /*sender*/, ICoreWebView2WebMessageReceivedEventArgs* args) {
    if (!args) return;
    LPWSTR sourceRaw = nullptr;
    if (SUCCEEDED(args->get_Source(&sourceRaw)) && sourceRaw) {
        const QString src = fromWide(sourceRaw);
        CoTaskMemFree(sourceRaw);
        if (!src.startsWith(QStringLiteral("https://vjvision.localhost/"), Qt::CaseInsensitive)) {
            log(QStringLiteral("Rejected message from unexpected origin: %1").arg(src));
            return;
        }
    }
    LPWSTR raw = nullptr;
    const HRESULT hr = args->get_WebMessageAsJson(&raw);
    if (FAILED(hr) || !raw) {
        log(QStringLiteral("get_WebMessageAsJson failed: %1").arg(hrText(hr)));
        return;
    }
    const QString json = fromWide(raw);
    CoTaskMemFree(raw);
    if (json.size() > 2 * 1024 * 1024) {
        log(QStringLiteral("Bridge message too large (%1 chars); ignored").arg(json.size()));
        return;
    }
    const QJsonDocument doc = QJsonDocument::fromJson(json.toUtf8());
    if (!doc.isObject()) {
        log(QStringLiteral("Bridge message is not a JSON object; ignored"));
        return;
    }
    const QJsonObject obj = doc.object();
    hasInitMessage_ = true;
    const QString type = obj.value(QStringLiteral("type")).toString();
    if (type == QStringLiteral("uiReady")) {
        log(QStringLiteral("Bridge JS -> C++: uiReady (state rendered)"));
        return;
    }
    if (type == QStringLiteral("jsError")) {
        log(QStringLiteral("JS_ERROR: %1").arg(obj.value(QStringLiteral("detail")).toString()));
        return;
    }
    if (type == QStringLiteral("window")) {
        handleWindowAction(obj.value(QStringLiteral("action")).toString());
        return;
    }
    log(QStringLiteral("Bridge JS -> C++: type=%1 (%2 chars)").arg(type).arg(json.size()));
    if (onMessage_) onMessage_(obj);
}

void WebViewHost::handleWindowAction(const QString& action) {
    if (!hwnd_) return;
    if (action == QStringLiteral("minimize")) {
        PostMessageW(hwnd_, WM_APP_MINIMIZE, 0, 0);
    } else if (action == QStringLiteral("toggleMaximize") || action == QStringLiteral("maximize")) {
        PostMessageW(hwnd_, WM_APP_TOGGLE_MAXIMIZE, 0, 0);
    } else if (action == QStringLiteral("close")) {
        PostMessageW(hwnd_, WM_CLOSE, 0, 0);
    } else if (action == QStringLiteral("toggleFullscreen") || action == QStringLiteral("fullscreen")) {
        toggleFullscreen();
    } else if (action == QStringLiteral("exitFullscreen")) {
        if (fullscreen_) toggleFullscreen();
    } else if (action == QStringLiteral("drag")) {
        // Fallback when CSS app-region non-client regions are unavailable.
        ReleaseCapture();
        SendMessageW(hwnd_, WM_NCLBUTTONDOWN, HTCAPTION, 0);
    } else {
        log(QStringLiteral("Unknown window action: %1").arg(action));
    }
}

HRESULT WebViewHost::onWebResource(ICoreWebView2* /*sender*/, ICoreWebView2WebResourceRequestedEventArgs* args) {
    if (!args || !environment_) return S_OK;
    Microsoft::WRL::ComPtr<ICoreWebView2WebResourceRequest> request;
    if (FAILED(args->get_Request(&request)) || !request) return S_OK;
    LPWSTR uriRaw = nullptr;
    request->get_Uri(&uriRaw);
    const QString uri = fromWide(uriRaw);
    if (uriRaw) CoTaskMemFree(uriRaw);

    QString path = uri;
    const QString prefix = QString::fromWCharArray(kVirtualHost);
    if (path.startsWith(prefix, Qt::CaseInsensitive)) path = path.mid(prefix.size());
    const int cutQ = path.indexOf(QLatin1Char('?'));
    const int cutH = path.indexOf(QLatin1Char('#'));
    int cut = -1;
    if (cutQ >= 0) cut = cutQ;
    if (cutH >= 0 && (cut < 0 || cutH < cut)) cut = cutH;
    if (cut >= 0) path.truncate(cut);
    path = QUrl::fromPercentEncoding(path.toUtf8());
    if (path.isEmpty() || path == QStringLiteral("/")) path = QStringLiteral("/index.html");
    if (path.contains(QStringLiteral("..")) || path.contains(QLatin1Char('\\'))) {
        path = QStringLiteral("/__forbidden__");
    }

    int status = 200;
    const wchar_t* reason = L"OK";
    QByteArray body;
    QString mime = QStringLiteral("text/plain");
    if (path == QStringLiteral("/favicon.ico")) {
        status = 204;
        reason = L"No Content";
    } else if (resourceProvider_ && path.startsWith(QStringLiteral("/__media/"))) {
        if (!resourceProvider_(path, body, mime)) {
            status = 404;
            reason = L"Not Found";
            body = QByteArrayLiteral("Not found");
            mime = QStringLiteral("text/plain");
        }
    } else {
        QFile file(QStringLiteral(":/ui/web") + path);
        if (file.open(QIODevice::ReadOnly)) {
            body = file.readAll();
            mime = QString::fromWCharArray(mimeFor(path));
        } else {
            status = 404;
            reason = L"Not Found";
            body = QByteArrayLiteral("Not found");
            mime = QStringLiteral("text/plain");
        }
    }

    QString headers = QStringLiteral("Cache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n");
    if (status != 204) {
        headers += QStringLiteral("Content-Type: %1").arg(mime);
        if (mime == QStringLiteral("text/html") || mime == QStringLiteral("text/css") || mime == QStringLiteral("text/javascript") || mime == QStringLiteral("application/json"))
            headers += QStringLiteral("; charset=utf-8");
        headers += QStringLiteral("\r\nContent-Length: %1\r\n").arg(body.size());
    }
    const std::wstring wheaders = headers.toStdWString();
    Microsoft::WRL::ComPtr<IStream> stream;
    if (!body.isEmpty()) {
        stream.Attach(SHCreateMemStream(reinterpret_cast<const BYTE*>(body.constData()),
                                         static_cast<UINT>(body.size())));
    }
    Microsoft::WRL::ComPtr<ICoreWebView2WebResourceResponse> response;
    const HRESULT hr = environment_->CreateWebResourceResponse(
        stream.Get(), status, reason, wheaders.c_str(), &response);
    if (SUCCEEDED(hr) && response) {
        args->put_Response(response.Get());
        if (status >= 400) log(QStringLiteral("Resource %1 -> %2").arg(path).arg(status));
    } else {
        log(QStringLiteral("CreateWebResourceResponse failed for %1: %2").arg(path, hrText(hr)));
    }
    return S_OK;
}

void WebViewHost::onNavigationCompleted(ICoreWebView2* /*sender*/, ICoreWebView2NavigationCompletedEventArgs* args) {
    if (!args) return;
    BOOL ok = FALSE;
    args->get_IsSuccess(&ok);
    if (!ok && !closing_) {
        COREWEBVIEW2_WEB_ERROR_STATUS st = COREWEBVIEW2_WEB_ERROR_STATUS_UNKNOWN;
        args->get_WebErrorStatus(&st);
        failStartup(QStringLiteral("Console navigation failed (WebErrorStatus=%1)").arg(static_cast<int>(st)));
    } else {
        log(QStringLiteral("Navigation completed"));
    }
}

void WebViewHost::onProcessFailed(ICoreWebView2* /*sender*/, ICoreWebView2ProcessFailedEventArgs* args) {
    if (!args) return;
    COREWEBVIEW2_PROCESS_FAILED_KIND kind = COREWEBVIEW2_PROCESS_FAILED_KIND_BROWSER_PROCESS_EXITED;
    args->get_ProcessFailedKind(&kind);
    log(QStringLiteral("WebView2 process failed: kind=%1").arg(static_cast<int>(kind)));
}

void WebViewHost::layoutWebView() {
    if (!controller_ || !hwnd_) return;
    if (IsIconic(hwnd_)) return;
    RECT client{};
    GetClientRect(hwnd_, &client);
    const int inset = (IsZoomed(hwnd_) || fullscreen_) ? 0 : gutter_;
    RECT bounds{client.left + inset, client.top + inset, client.right - inset, client.bottom - inset};
    if (bounds.right <= bounds.left || bounds.bottom <= bounds.top) return;
    controller_->put_Bounds(bounds);
    postWindowState();
}

bool WebViewHost::postJson(const QJsonObject& object) {
    if (!webview_ || closing_) return false;
    const QByteArray bytes = QJsonDocument(object).toJson(QJsonDocument::Compact);
    const std::wstring json = QString::fromUtf8(bytes).toStdWString();
    const HRESULT hr = webview_->PostWebMessageAsJson(json.c_str());
    if (FAILED(hr)) {
        log(QStringLiteral("PostWebMessageAsJson failed: %1").arg(hrText(hr)));
        return false;
    }
    return true;
}

void WebViewHost::postWindowState() {
    if (!webview_ || !hwnd_ || closing_ || !hasInitMessage_) return;
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    QJsonObject o;
    o[QStringLiteral("type")] = QStringLiteral("windowState");
    o[QStringLiteral("maximized")] = IsZoomed(hwnd_) != FALSE;
    o[QStringLiteral("fullscreen")] = fullscreen_;
    o[QStringLiteral("width")] = static_cast<int>(rc.right - rc.left);
    o[QStringLiteral("height")] = static_cast<int>(rc.bottom - rc.top);
    postJson(o);
}

void WebViewHost::failStartup(const QString& detail, int exitCode) {
    lastError_ = detail;
    exitCode_ = exitCode;
    log(QStringLiteral("FAIL: %1").arg(detail));
    if (closing_) return;
    closing_ = true;
    shutdownWebView();
    finalizeWindow();
}

void WebViewHost::shutdownWebView() {
    closing_ = true;
    if (hwnd_) {
        KillTimer(hwnd_, kTimerCloseWatchdog);
    }
    if (webview_) {
        if (hasMessageToken_) { webview_->remove_WebMessageReceived(messageToken_); hasMessageToken_ = false; }
        if (hasResourceToken_) { webview_->remove_WebResourceRequested(resourceToken_); hasResourceToken_ = false; }
        if (hasNavigationToken_) { webview_->remove_NavigationCompleted(navigationToken_); hasNavigationToken_ = false; }
        if (hasProcessFailedToken_) { webview_->remove_ProcessFailed(processFailedToken_); hasProcessFailedToken_ = false; }
    }
    if (controller_) controller_->Close();
    webview_.Reset();
    controller_.Reset();
    environment_.Reset();
    environmentOptions_.Reset();
    environmentHandler_.Reset();
    controllerHandler_.Reset();
    phase_ = Phase::ShuttingDown;
}

void WebViewHost::finalizeWindow() {
    if (!hwnd_) { phase_ = Phase::Done; return; }
    HWND h = hwnd_;
    hwnd_ = nullptr;
    DestroyWindow(h);
    phase_ = Phase::Done;
}

void WebViewHost::requestClose() {
    if (closing_ || phase_ == Phase::Done) return;
    if (phase_ == Phase::Ready) {
        closing_ = true;
        shutdownWebView();
        finalizeWindow();
        return;
    }
    closing_ = true;
    if (hwnd_) {
        ShowWindow(hwnd_, SW_HIDE);
        SetTimer(hwnd_, kTimerCloseWatchdog, 15000, nullptr);
    }
}

void WebViewHost::toggleFullscreen() {
    if (!hwnd_) return;
    if (!fullscreen_) {
        savedStyle_ = static_cast<DWORD>(GetWindowLongPtrW(hwnd_, GWL_STYLE));
        savedPlacement_.length = sizeof(savedPlacement_);
        if (!GetWindowPlacement(hwnd_, &savedPlacement_)) savedPlacement_.length = 0;
        HMONITOR monitor = MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (!monitor || !GetMonitorInfoW(monitor, &mi)) return;
        fullscreen_ = true;
        SetWindowLongPtrW(hwnd_, GWL_STYLE,
                          (savedStyle_ & ~static_cast<DWORD>(WS_OVERLAPPEDWINDOW | WS_POPUP)) |
                              WS_POPUP | WS_CLIPCHILDREN);
        SetWindowPos(hwnd_, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top,
                     mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top,
                     SWP_FRAMECHANGED | SWP_SHOWWINDOW);
        layoutWebView();
        postWindowState();
        log(QStringLiteral("Fullscreen on"));
    } else {
        fullscreen_ = false;
        SetWindowLongPtrW(hwnd_, GWL_STYLE, savedStyle_);
        if (savedPlacement_.length) SetWindowPlacement(hwnd_, &savedPlacement_);
        else ShowWindow(hwnd_, SW_RESTORE);
        SetWindowPos(hwnd_, nullptr, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED | SWP_SHOWWINDOW);
        layoutWebView();
        postWindowState();
        log(QStringLiteral("Fullscreen off"));
    }
}

void WebViewHost::shutdown() {
    if (shutdownDone_) return;
    closing_ = true;
    shutdownWebView();
    if (hwnd_) {
        HWND h = hwnd_;
        hwnd_ = nullptr;
        DestroyWindow(h);
    }
    if (!className_.isEmpty()) UnregisterClassW(reinterpret_cast<LPCWSTR>(className_.utf16()), instance_);
    if (brush_) { DeleteObject(brush_); brush_ = nullptr; }
    phase_ = Phase::Done;
    shutdownDone_ = true;
    log(QStringLiteral("shutdown complete"));
}

LRESULT CALLBACK WebViewHost::StaticWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    WebViewHost* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<WebViewHost*>(cs->lpCreateParams);
        if (self) {
            self->hwnd_ = hwnd;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
    } else {
        self = reinterpret_cast<WebViewHost*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) return self->wndProc(hwnd, msg, wParam, lParam);
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT WebViewHost::wndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_NCCALCSIZE:
        // Extend the client area over the whole window for both creation-time and later calls.
        return 0;
    case WM_NCHITTEST: {
        if (!hwnd_ || IsZoomed(hwnd_) || fullscreen_) return HTCLIENT;
        RECT wr{};
        GetWindowRect(hwnd_, &wr);
        const int x = GET_X_LPARAM(lParam) - wr.left;
        const int y = GET_Y_LPARAM(lParam) - wr.top;
        const int w = wr.right - wr.left;
        const int h = wr.bottom - wr.top;
        const int g = gutter_;
        const bool left = x < g, right = x >= w - g, top = y < g, bottom = y >= h - g;
        if (top && left) return HTTOPLEFT;
        if (top && right) return HTTOPRIGHT;
        if (bottom && left) return HTBOTTOMLEFT;
        if (bottom && right) return HTBOTTOMRIGHT;
        if (left) return HTLEFT;
        if (right) return HTRIGHT;
        if (top) return HTTOP;
        if (bottom) return HTBOTTOM;
        return HTCLIENT;
    }
    case WM_GETMINMAXINFO: {
        auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
        if (!mmi) return 0;
        const int dpi = windowDpi_ ? static_cast<int>(windowDpi_) : 96;
        mmi->ptMinTrackSize.x = MulDiv(minWidth_, dpi, 96);
        mmi->ptMinTrackSize.y = MulDiv(minHeight_, dpi, 96);
        HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (monitor && GetMonitorInfoW(monitor, &mi)) {
            mmi->ptMaxPosition.x = mi.rcWork.left - mi.rcMonitor.left;
            mmi->ptMaxPosition.y = mi.rcWork.top - mi.rcMonitor.top;
            mmi->ptMaxSize.x = mi.rcWork.right - mi.rcWork.left;
            mmi->ptMaxSize.y = mi.rcWork.bottom - mi.rcWork.top;
        }
        return 0;
    }
    case WM_DPICHANGED: {
        windowDpi_ = HIWORD(wParam);
        gutter_ = MulDiv(5, static_cast<int>(windowDpi_), 96);
        const RECT* suggested = reinterpret_cast<const RECT*>(lParam);
        if (suggested) SetWindowPos(hwnd, nullptr, suggested->left, suggested->top,
                                    suggested->right - suggested->left, suggested->bottom - suggested->top,
                                    SWP_NOZORDER | SWP_NOACTIVATE);
        layoutWebView();
        return 0;
    }
    case WM_SIZE:
        layoutWebView();
        return 0;
    case WM_MOVE:
        if (controller_) controller_->NotifyParentWindowPositionChanged();
        return 0;
    case WM_TIMER:
        if (wParam == kTimerCloseWatchdog) {
            KillTimer(hwnd, kTimerCloseWatchdog);
            log(QStringLiteral("WebView2 startup callback timed out; closing"));
            exitCode_ = exitCode_ ? exitCode_ : 2;
            shutdownWebView();
            if (hwnd_) { HWND h = hwnd_; hwnd_ = nullptr; DestroyWindow(h); }
            return 0;
        }
        break;
    case WM_APP_MINIMIZE:
        ShowWindow(hwnd, SW_MINIMIZE);
        return 0;
    case WM_APP_TOGGLE_MAXIMIZE:
        ShowWindow(hwnd, IsZoomed(hwnd) ? SW_RESTORE : SW_MAXIMIZE);
        return 0;
    case WM_APP_TOGGLE_FULLSCREEN:
        toggleFullscreen();
        return 0;
    case WM_APP_DELAYED_CLOSE:
        requestClose();
        return 0;
    case WM_CLOSE:
        requestClose();
        return 0;
    case WM_DESTROY:
        if (onExit_) onExit_(exitCode_);
        return 0;
    case WM_NCDESTROY:
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        hwnd_ = nullptr;
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    case WM_ERASEBKGND: {
        HDC dc = reinterpret_cast<HDC>(wParam);
        RECT rc{};
        GetClientRect(hwnd, &rc);
        if (dc && brush_) FillRect(dc, &rc, brush_);
        return 1;
    }
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace vj
