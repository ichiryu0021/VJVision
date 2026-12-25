// Frameless Win32 top-level window hosting Microsoft Edge WebView2.
//
// The console front-end is served from the in-exe Qt resource system
// (:/ui/web/...) through WebResourceRequested — no HTTP server, no port.
// C++ <-> JS uses the in-process WebView2 message bridge only.
//
// This host must be created, started and pumped on the same COM STA UI thread.
// It coexists with the Qt event loop (QGuiApplication) used by the visualizer.
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <wrl.h>

// Qt's qcompilerdetection.h defines a stub __has_attribute for MSVC; the
// WebView2EnvironmentOptions header then tries to use a GNU __attribute__.
// Undefine the stub before including the WebView2 SDK headers.
#if defined(__has_attribute) && defined(_MSC_VER) && !defined(__clang__)
#undef __has_attribute
#endif

#include <WebView2.h>
#include <WebView2EnvironmentOptions.h>

#include <QJsonObject>
#include <QString>
#include <functional>

namespace vj {

class WebViewHost {
public:
    using MessageCallback = std::function<void(const QJsonObject&)>;
    using ExitCallback = std::function<void(int)>;

    WebViewHost(HINSTANCE instance, const QString& userDataDir,
                const QString& title, int width = 1440, int height = 900);
    ~WebViewHost();
    WebViewHost(const WebViewHost&) = delete;
    WebViewHost& operator=(const WebViewHost&) = delete;

    // Creates the frameless window and begins asynchronous WebView2 creation.
    // Caller must run the Qt event loop (or another UI message pump) afterwards.
    bool start(MessageCallback onMessage, ExitCallback onExit);
    // Idempotent; call after the UI loop exits.
    void shutdown();
    // Orderly close request. Can be called from any thread on the UI thread.
    void requestClose();

    bool postJson(const QJsonObject& object);
    void setStartPage(const QString& path) { startPath_ = path; }
    void setMinimumSize(int width, int height) { minWidth_ = width; minHeight_ = height; }
    // Optional in-process resolver for a /__media/* path (local cover/standby/background files).
    using ResourceProvider = std::function<bool(const QString& path, QByteArray& body, QString& mime)>;
    void setResourceProvider(ResourceProvider provider) { resourceProvider_ = std::move(provider); }
    HWND hwnd() const { return hwnd_; }
    const QString& lastError() const { return lastError_; }

private:
    enum class Phase { Idle, Starting, CreatingEnvironment, CreatingController, Ready, ShuttingDown, Done };

    static LRESULT CALLBACK StaticWndProc(HWND, UINT, WPARAM, LPARAM);
    LRESULT wndProc(HWND, UINT, WPARAM, LPARAM);

    bool createEnvironment();
    void onEnvironmentCompleted(HRESULT hr, ICoreWebView2Environment* env);
    void onControllerCompleted(HRESULT hr, ICoreWebView2Controller* controller);
    bool configureWebView();
    void onWebMessage(ICoreWebView2* sender, ICoreWebView2WebMessageReceivedEventArgs* args);
    HRESULT onWebResource(ICoreWebView2* sender, ICoreWebView2WebResourceRequestedEventArgs* args);
    void onNavigationCompleted(ICoreWebView2* sender, ICoreWebView2NavigationCompletedEventArgs* args);
    void onProcessFailed(ICoreWebView2* sender, ICoreWebView2ProcessFailedEventArgs* args);

    void layoutWebView();
    void postWindowState();
    void handleWindowAction(const QString& action);
    void toggleFullscreen();
    void failStartup(const QString& detail, int exitCode = 2);
    void shutdownWebView();
    void finalizeWindow();
    void log(const QString& line);

    HINSTANCE instance_ = nullptr;
    QString userDataDir_;
    QString title_;
    QString className_;
    QString logPath_;
    QString lastError_;
    QString startPath_ = QStringLiteral("index.html");
    int requestedWidth_ = 1440;
    int requestedHeight_ = 900;
    int minWidth_ = 1120;
    int minHeight_ = 700;

    HWND hwnd_ = nullptr;
    HBRUSH brush_ = nullptr;
    UINT systemDpi_ = 96;
    UINT windowDpi_ = 96;
    int gutter_ = 6;
    Phase phase_ = Phase::Idle;
    bool closing_ = false;
    bool fullscreen_ = false;
    WINDOWPLACEMENT savedPlacement_{};
    DWORD savedStyle_ = 0;
    bool shutdownDone_ = false;
    int exitCode_ = 0;
    bool dragRegions_ = false;
    bool hasInitMessage_ = false;

    MessageCallback onMessage_;
    ExitCallback onExit_;
    ResourceProvider resourceProvider_;

    Microsoft::WRL::ComPtr<ICoreWebView2Environment> environment_;
    Microsoft::WRL::ComPtr<ICoreWebView2Controller> controller_;
    Microsoft::WRL::ComPtr<ICoreWebView2> webview_;
    Microsoft::WRL::ComPtr<ICoreWebView2EnvironmentOptions> environmentOptions_;
    Microsoft::WRL::ComPtr<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler> environmentHandler_;
    Microsoft::WRL::ComPtr<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler> controllerHandler_;

    EventRegistrationToken messageToken_{};
    EventRegistrationToken resourceToken_{};
    EventRegistrationToken navigationToken_{};
    EventRegistrationToken processFailedToken_{};
    bool hasMessageToken_ = false;
    bool hasResourceToken_ = false;
    bool hasNavigationToken_ = false;
    bool hasProcessFailedToken_ = false;
};

} // namespace vj
