import AppKit
import WebKit

// MARK: - Public types

/// Receives JSON-shaped messages from the console page (src/ui/web/app.js),
/// plus window lifecycle notifications. All methods are called on the main
/// thread / main actor.
///
/// The existing WebView2 bridge contract is preserved verbatim: every
/// non-`window` message from JS is delivered as a `[String: Any]` dictionary
/// whose `type` and payload fields are identical to the ones
/// `src/ui/console_bridge.cpp` receives (`ready`, `uiReady`, `jsError`,
/// `setPrefs`, `analyze`, `cancel-analysis`, `reindex`, `toggle-viz`,
/// `toggle-link`, `refresh-devices`, `browse`, `openPath`, ...). `window`
/// messages are consumed natively by `ConsoleWindowController` (as the
/// WebView2 host does) and are not forwarded.
///
/// `consoleWindowDidClose(_:)` fires when the window actually closes (window
/// button, closeWindow(), or system close). The controller never terminates
/// the application; the host decides what to do.
///
/// `consoleWindowStateDidChange(_:)` fires after the window is maximized,
/// zoomed, restored, resized, minimized or toggled in/out of full screen.
@MainActor
public protocol ConsoleMessageDelegate: AnyObject {
    func consoleDidReceive(_ message: [String: Any])
    func consoleWindowDidClose(_ controller: ConsoleWindowController)
    func consoleWindowStateDidChange(_ state: ConsoleWindowState)
}

public extension ConsoleMessageDelegate {
    func consoleWindowDidClose(_ controller: ConsoleWindowController) {}
    func consoleWindowStateDidChange(_ state: ConsoleWindowState) {}
}

/// Snapshot of the console window's geometry/state. `maximized` is true when
/// the window is zoomed or in full screen (and matches the `maximized` flag
/// pushed to the page in `{type:"windowState"}`).
public struct ConsoleWindowState: Equatable {
    public let maximized: Bool
    public let fullScreen: Bool
    public let width: CGFloat
    public let height: CGFloat

    public init(maximized: Bool, fullScreen: Bool = false, width: CGFloat, height: CGFloat) {
        self.maximized = maximized
        self.fullScreen = fullScreen
        self.width = width
        self.height = height
    }
}

/// Errors thrown while locating or loading the console resources.
public enum ConsoleWindowError: Error, LocalizedError, CustomStringConvertible {
    case webRootNotFound(searched: [String])
    case indexHTMLNotFound(URL)
    case shimNotFound(searched: [String])
    case shimUnreadable(URL, String)

    public var errorDescription: String? { description }

    public var description: String {
        switch self {
        case .webRootNotFound(let searched):
            return "VJVision console web root not found. Searched for index.html at:\n  " + searched.joined(separator: "\n  ")
        case .indexHTMLNotFound(let url):
            return "VJVision console index.html not found at \(url.path)"
        case .shimNotFound(let searched):
            return "VJVision console_shim.js not found. Searched:\n  " + searched.joined(separator: "\n  ")
        case .shimUnreadable(let url, let detail):
            return "VJVision console_shim.js at \(url.path) could not be read: \(detail)"
        }
    }
}

/// Result of resource discovery, including every path that was tried so a
/// missing file produces an actionable error instead of a blank window.
public struct ConsoleResourceLookup {
    public let url: URL?
    public let searched: [String]
}

/// Finds the console web root (the existing `src/ui/web` directory or its
/// bundle copy) and `console_shim.js`.
///
/// Search order for the web root:
///   1. `VJVISION_CONSOLE_WEB_ROOT` environment variable, if set.
///   2. `Contents/Resources/ConsoleWeb` in the app bundle (lead's layout).
///   3. `Contents/Resources/web` / `Contents/Resources/Console/web` (alternatives).
///   4. Ancestors of the running executable: `<dir>/src/ui/web` and
///      `<dir>/macos/Resources/Console/web` (covers `macos/build/VJVision.app`).
///   5. Current working directory + `/src/ui/web`.
///   6. Repository path derived from this source file (dev fallback only;
///      harmless in a bundled app installed elsewhere).
///
/// Search order for the shim:
///   1. `VJVISION_CONSOLE_SHIM` environment variable, if set.
///   2. `Contents/Resources/Console/console_shim.js` (lead's layout), then
///      `Contents/Resources/console_shim.js` and `Contents/Resources/ConsoleWeb/console_shim.js`.
///   3. Next to the web root (`console_shim.js`, or the parent of `web/`).
///   4. Executable ancestors + `macos/Resources/Console/console_shim.js` / `Resources/Console/console_shim.js`.
///   5. Current working directory + `macos/Resources/Console/console_shim.js`.
///   6. Repository path derived from this source file (dev fallback only).
public enum ConsoleResourceLocator {
    public static let webRootEnvironmentVariable = "VJVISION_CONSOLE_WEB_ROOT"
    public static let shimEnvironmentVariable = "VJVISION_CONSOLE_SHIM"

    public static func locateWebRoot() -> ConsoleResourceLookup {
        let fm = FileManager.default
        var candidates: [URL] = []
        let environment = ProcessInfo.processInfo.environment

        if let raw = environment[webRootEnvironmentVariable], !raw.isEmpty {
            candidates.append(URL(fileURLWithPath: raw, isDirectory: true))
        }
        if let resources = Bundle.main.resourceURL {
            candidates.append(resources.appendingPathComponent("ConsoleWeb", isDirectory: true))
            candidates.append(resources.appendingPathComponent("web", isDirectory: true))
            candidates.append(resources.appendingPathComponent("Console/web", isDirectory: true))
        }
        for directory in ancestorDirectories(of: Bundle.main.executableURL, maxDepth: 7) {
            candidates.append(directory.appendingPathComponent("src/ui/web", isDirectory: true))
            candidates.append(directory.appendingPathComponent("macos/Resources/Console/web", isDirectory: true))
        }
        let cwd = URL(fileURLWithPath: fm.currentDirectoryPath, isDirectory: true)
        candidates.append(cwd.appendingPathComponent("src/ui/web", isDirectory: true))
        candidates.append(cwd.appendingPathComponent("macos/Resources/Console/web", isDirectory: true))

        // Dev fallback relative to this source file:
        // <repo>/macos/Sources/Console/ConsoleWindowController.swift -> <repo>/src/ui/web
        let sourceFile = URL(fileURLWithPath: #filePath)
        let repoRoot = sourceFile
            .deletingLastPathComponent() // Console
            .deletingLastPathComponent() // Sources
            .deletingLastPathComponent() // macos
            .deletingLastPathComponent() // repo
        candidates.append(repoRoot.appendingPathComponent("src/ui/web", isDirectory: true))
        candidates.append(repoRoot.appendingPathComponent("macos/Resources/Console/web", isDirectory: true))

        let unique = uniqueURLs(candidates)
        let searched = unique.map { $0.appendingPathComponent("index.html", isDirectory: false).path }
        for root in unique {
            var isDirectory: ObjCBool = false
            let index = root.appendingPathComponent("index.html", isDirectory: false)
            if fm.fileExists(atPath: root.path, isDirectory: &isDirectory),
               isDirectory.boolValue,
               fm.fileExists(atPath: index.path) {
                return ConsoleResourceLookup(url: root.standardizedFileURL, searched: searched)
            }
        }
        return ConsoleResourceLookup(url: nil, searched: searched)
    }

    public static func locateShim(webRootURL: URL? = nil) -> ConsoleResourceLookup {
        let fm = FileManager.default
        var candidates: [URL] = []
        let environment = ProcessInfo.processInfo.environment

        if let raw = environment[shimEnvironmentVariable], !raw.isEmpty {
            candidates.append(URL(fileURLWithPath: raw, isDirectory: false))
        }
        if let resources = Bundle.main.resourceURL {
            candidates.append(resources.appendingPathComponent("Console/console_shim.js", isDirectory: false))
            candidates.append(resources.appendingPathComponent("console_shim.js", isDirectory: false))
            candidates.append(resources.appendingPathComponent("ConsoleWeb/console_shim.js", isDirectory: false))
        }
        if let webRoot = webRootURL?.standardizedFileURL {
            candidates.append(webRoot.appendingPathComponent("console_shim.js", isDirectory: false))
            // <...>/Console/web -> <...>/Console/console_shim.js
            candidates.append(webRoot.deletingLastPathComponent().appendingPathComponent("console_shim.js", isDirectory: false))
            // <repo>/src/ui/web -> <repo>/macos/Resources/Console/console_shim.js
            let repoRoot = webRoot
                .deletingLastPathComponent() // ui
                .deletingLastPathComponent() // src
                .deletingLastPathComponent() // repo
            candidates.append(repoRoot.appendingPathComponent("macos/Resources/Console/console_shim.js", isDirectory: false))
        }
        for directory in ancestorDirectories(of: Bundle.main.executableURL, maxDepth: 7) {
            candidates.append(directory.appendingPathComponent("macos/Resources/Console/console_shim.js", isDirectory: false))
            candidates.append(directory.appendingPathComponent("Resources/Console/console_shim.js", isDirectory: false))
        }
        let cwd = URL(fileURLWithPath: fm.currentDirectoryPath, isDirectory: true)
        candidates.append(cwd.appendingPathComponent("macos/Resources/Console/console_shim.js", isDirectory: false))
        candidates.append(cwd.appendingPathComponent("Resources/Console/console_shim.js", isDirectory: false))

        // Dev fallback: <repo>/macos/Sources/Console/ConsoleWindowController.swift
        //            -> <repo>/macos/Resources/Console/console_shim.js
        let sourceFile = URL(fileURLWithPath: #filePath)
        let macosRoot = sourceFile
            .deletingLastPathComponent() // Console
            .deletingLastPathComponent() // Sources
            .deletingLastPathComponent() // macos
        candidates.append(macosRoot.appendingPathComponent("Resources/Console/console_shim.js", isDirectory: false))

        let unique = uniqueURLs(candidates)
        let searched = unique.map(\.path)
        for candidate in unique {
            var isDirectory: ObjCBool = false
            if fm.fileExists(atPath: candidate.path, isDirectory: &isDirectory), !isDirectory.boolValue {
                return ConsoleResourceLookup(url: candidate.standardizedFileURL, searched: searched)
            }
        }
        return ConsoleResourceLookup(url: nil, searched: searched)
    }

    private static func uniqueURLs(_ urls: [URL]) -> [URL] {
        var seen = Set<String>()
        var result: [URL] = []
        for url in urls {
            let key = url.standardizedFileURL.path
            if seen.insert(key).inserted {
                result.append(url)
            }
        }
        return result
    }

    private static func ancestorDirectories(of url: URL?, maxDepth: Int) -> [URL] {
        guard let url else { return [] }
        var result: [URL] = []
        var current = url.deletingLastPathComponent()
        for _ in 0..<maxDepth {
            result.append(current)
            let parent = current.deletingLastPathComponent()
            if parent.path == current.path { break }
            current = parent
        }
        return result
    }
}

/// Configuration for a console window. The defaults match the Windows
/// WebView2 host: 1280x820 initial size, 1120x700 minimum size, frameless.
public struct ConsoleWindowConfiguration {
    /// Default native -> JS payload limit (64 MiB; covers `players` with base64 artwork).
    public static let defaultMaximumOutgoingMessageBytes = 64 * 1024 * 1024
    /// Payloads at or above this size are logged/timed (4 MiB).
    public static let defaultSlowSendWarningBytes = 4 * 1024 * 1024

    /// Directory containing the existing page (`index.html`, `app.js`, `styles.css`, `i18n.js`, `vendor/`).
    public var webRootURL: URL
    /// Path to `console_shim.js`, injected at document start.
    public var shimURL: URL
    public var initialSize: NSSize
    public var minimumSize: NSSize
    public var windowTitle: String
    /// Activate the application (bring it to the foreground) inside `showWindow()`.
    /// Default false: the host AppDelegate decides when activation is appropriate
    /// (it skips activation for scripted smoke / `VJVISION_NO_ACTIVATE` runs).
    /// `showWindow()` still orders the window front and makes it key when the
    /// app is active.
    public var activateOnShow: Bool
    /// Center the window on the main screen when it is created.
    public var centerOnFirstShow: Bool
    /// Log bridge lifecycle lines through the default logger when no `logger` closure is set.
    public var verboseLogging: Bool
    /// Enable WKWebView's Web Inspector (macOS 13.3+). Off by default.
    public var enablesWebInspector: Bool
    /// Maximum native -> JS JSON payload in bytes.
    public var maximumOutgoingMessageBytes: Int
    /// Payloads at or above this size are logged (and timed) so expensive snapshots are visible.
    public var slowSendWarningBytes: Int

    public init(
        webRootURL: URL,
        shimURL: URL,
        initialSize: NSSize = NSSize(width: 1280, height: 820),
        minimumSize: NSSize = NSSize(width: 1120, height: 700),
        windowTitle: String = "VJVision // Archive Console",
        activateOnShow: Bool = false,
        centerOnFirstShow: Bool = true,
        verboseLogging: Bool = false,
        enablesWebInspector: Bool = false,
        maximumOutgoingMessageBytes: Int = ConsoleWindowConfiguration.defaultMaximumOutgoingMessageBytes,
        slowSendWarningBytes: Int = ConsoleWindowConfiguration.defaultSlowSendWarningBytes
    ) {
        self.webRootURL = webRootURL
        self.shimURL = shimURL
        self.initialSize = initialSize
        self.minimumSize = minimumSize
        self.windowTitle = windowTitle
        self.activateOnShow = activateOnShow
        self.centerOnFirstShow = centerOnFirstShow
        self.verboseLogging = verboseLogging
        self.enablesWebInspector = enablesWebInspector
        self.maximumOutgoingMessageBytes = maximumOutgoingMessageBytes
        self.slowSendWarningBytes = slowSendWarningBytes
    }

    /// Resolve `src/ui/web` + `console_shim.js` from the app bundle or the
    /// development tree. Throws a descriptive `ConsoleWindowError` when either
    /// is missing.
    public static func resolveDefault() throws -> ConsoleWindowConfiguration {
        let webLookup = ConsoleResourceLocator.locateWebRoot()
        guard let webRoot = webLookup.url else {
            throw ConsoleWindowError.webRootNotFound(searched: webLookup.searched)
        }
        let shimLookup = ConsoleResourceLocator.locateShim(webRootURL: webRoot)
        guard let shimURL = shimLookup.url else {
            throw ConsoleWindowError.shimNotFound(searched: shimLookup.searched)
        }
        return ConsoleWindowConfiguration(webRootURL: webRoot, shimURL: shimURL)
    }
}

// MARK: - ConsoleWindowController

/// AppKit controller for the VJVision 3.0 archive console: a frameless,
/// resizable `NSWindow` hosting a `WKWebView` that loads the existing
/// `src/ui/web/index.html` from disk (no HTTP/TCP port) with
/// `console_shim.js` injected at document start.
///
/// Usage from the host's `@MainActor` AppDelegate:
///
///     consoleController = try ConsoleWindowController()   // or (webRootURL:shimURL:)
///     consoleController.delegate = self                   // ConsoleMessageDelegate
///     consoleController.onClose = { NSApp.terminate(nil) }
///     consoleController.showWindow()
///
/// When the page posts `{type:"ready"}`, the delegate receives it and should
/// answer with a `{type:"init", state: ..., logs: [...]}` message via
/// `sendMessage(_:)`; the page then posts `uiReady`. All other protocol
/// messages are documented in `macos/docs/console-notes.md`.
@MainActor
public final class ConsoleWindowController {
    // MARK: Public state

    public let configuration: ConsoleWindowConfiguration
    /// The frameless window. Owned by this controller (`isReleasedWhenClosed = false`).
    public let window: NSWindow
    /// The sole subview of the window's content view.
    public let webView: WKWebView

    /// Primary delegate. All callbacks happen on the main actor.
    public weak var delegate: ConsoleMessageDelegate?
    /// Optional closure alternative/addition to `delegate.consoleDidReceive`.
    /// Both are invoked when both are set.
    public var onMessage: (([String: Any]) -> Void)?
    /// Invoked when the window closes, before `delegate.consoleWindowDidClose`.
    /// The host typically calls `NSApp.terminate(nil)` here.
    public var onClose: (() -> Void)?
    /// Invoked when the window state changes (maximize/zoom/restore/full screen/resize end).
    public var onWindowStateChange: ((ConsoleWindowState) -> Void)?
    /// Debug/observability hook for consumed `{type:"window", action:...}` messages.
    public var onWindowAction: ((String, [String: Any]) -> Void)?
    /// Invoked when the page fails to load or its web content process terminates.
    public var onLoadError: ((Error) -> Void)?
    /// Diagnostics sink. When nil, only errors (and verbose lines if enabled) go to NSLog.
    public var logger: ((String) -> Void)?

    public var indexURL: URL {
        configuration.webRootURL.appendingPathComponent("index.html", isDirectory: false)
    }

    public var isMaximized: Bool {
        guard !isClosed else { return false }
        return window.isZoomed || window.styleMask.contains(.fullScreen)
    }

    public var isFullScreen: Bool {
        window.styleMask.contains(.fullScreen)
    }

    public var isWindowVisible: Bool {
        window.isVisible
    }

    /// True while the page is loaded and accepting native -> JS messages.
    public var isPageReady: Bool { isPageReadyStorage }

    // MARK: Private state

    private static let maximumPendingOutbound = 512

    private let hostProxy = ConsoleHostProxy()
    private let pointerTracker: ConsolePointerTracker

    private var isPageReadyStorage = false
    private var isClosed = false
    private var pendingOutbound: [PendingSend] = []
    private var lastStateSignature: WindowStateSignature?
    private var lastReportedSize: NSSize?
    private var stateReportToken: UInt64 = 0
    private var pendingForcedStateReport = false

    private struct WindowStateSignature: Equatable {
        let maximized: Bool
        let fullScreen: Bool
    }

    private struct PendingSend {
        let type: String
        let script: String
        let byteCount: Int
    }

    // MARK: Init

    /// Resolve `src/ui/web` and `console_shim.js` from the bundle or the
    /// development tree, then create the (not yet visible) console window.
    public convenience init() throws {
        try self.init(configuration: ConsoleWindowConfiguration.resolveDefault())
    }

    /// Create a console window for an explicit web root. When `shimURL` is nil
    /// the shim is located next to the web root, in the app bundle, or in the
    /// development tree.
    public convenience init(webRootURL: URL, shimURL: URL? = nil) throws {
        let root = webRootURL.standardizedFileURL
        let index = root.appendingPathComponent("index.html", isDirectory: false)
        guard FileManager.default.fileExists(atPath: index.path) else {
            throw ConsoleWindowError.indexHTMLNotFound(index)
        }
        let resolvedShim: URL
        if let shimURL {
            resolvedShim = shimURL
        } else {
            let lookup = ConsoleResourceLocator.locateShim(webRootURL: root)
            guard let found = lookup.url else {
                throw ConsoleWindowError.shimNotFound(searched: lookup.searched)
            }
            resolvedShim = found
        }
        try self.init(configuration: ConsoleWindowConfiguration(webRootURL: root, shimURL: resolvedShim))
    }

    /// Designated initializer. Creates the window, WKWebView, shim injection
    /// and starts loading the local `index.html`; the window is NOT ordered on
    /// screen until `showWindow()` is called.
    public init(configuration: ConsoleWindowConfiguration) throws {
        precondition(Thread.isMainThread, "ConsoleWindowController must be created on the main thread")
        let fm = FileManager.default
        let webRoot = configuration.webRootURL.standardizedFileURL
        let indexURL = webRoot.appendingPathComponent("index.html", isDirectory: false)
        guard fm.fileExists(atPath: indexURL.path) else {
            throw ConsoleWindowError.indexHTMLNotFound(indexURL)
        }
        let shimURL = configuration.shimURL.standardizedFileURL
        guard fm.fileExists(atPath: shimURL.path) else {
            throw ConsoleWindowError.shimNotFound(searched: [shimURL.path])
        }
        let shimSource: String
        do {
            shimSource = try String(contentsOf: shimURL, encoding: .utf8)
        } catch {
            throw ConsoleWindowError.shimUnreadable(shimURL, error.localizedDescription)
        }
        guard !shimSource.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty else {
            throw ConsoleWindowError.shimUnreadable(shimURL, "file is empty")
        }

        let minimumSize = NSSize(
            width: max(240, configuration.minimumSize.width),
            height: max(200, configuration.minimumSize.height)
        )
        let requestedSize = NSSize(
            width: max(minimumSize.width, configuration.initialSize.width),
            height: max(minimumSize.height, configuration.initialSize.height)
        )
        let initialFrame = Self.initialWindowFrame(
            for: requestedSize,
            minimumSize: minimumSize,
            center: configuration.centerOnFirstShow
        )
        let background = NSColor(srgbRed: 8.0 / 255.0, green: 10.0 / 255.0, blue: 12.0 / 255.0, alpha: 1.0)

        // Frameless window; ConsoleChromeWindow overrides canBecomeKey/Main so
        // the WKWebView's text inputs can receive keyboard focus.
        let window = ConsoleChromeWindow(
            contentRect: initialFrame,
            styleMask: [.borderless, .resizable, .miniaturizable, .closable],
            backing: .buffered,
            defer: false
        )
        window.isReleasedWhenClosed = false
        window.isRestorable = false
        window.title = configuration.windowTitle
        window.minSize = minimumSize
        window.backgroundColor = background
        window.isOpaque = true
        window.hasShadow = true
        window.isMovable = false
        window.isMovableByWindowBackground = false
        window.collectionBehavior.insert(.fullScreenPrimary)
        window.tabbingMode = .disallowed
        window.acceptsMouseMovedEvents = true
        window.setFrame(initialFrame, display: false)

        let userContentController = WKUserContentController()
        let userScript = WKUserScript(
            source: shimSource,
            injectionTime: .atDocumentStart,
            forMainFrameOnly: true
        )
        userContentController.addUserScript(userScript)

        let webConfiguration = WKWebViewConfiguration()
        webConfiguration.userContentController = userContentController
        webConfiguration.websiteDataStore = .nonPersistent()
        webConfiguration.defaultWebpagePreferences.allowsContentJavaScript = true
        webConfiguration.preferences.javaScriptCanOpenWindowsAutomatically = false

        let webView = WKWebView(frame: NSRect(origin: .zero, size: initialFrame.size), configuration: webConfiguration)
        webView.autoresizingMask = [.width, .height]
        webView.allowsBackForwardNavigationGestures = false
        webView.allowsMagnification = false
        webView.allowsLinkPreview = false
        webView.underPageBackgroundColor = background
        if #available(macOS 13.3, *) {
            webView.isInspectable = configuration.enablesWebInspector
        }

        let contentView = NSView(frame: NSRect(origin: .zero, size: initialFrame.size))
        contentView.wantsLayer = true
        contentView.layer?.backgroundColor = background.cgColor
        contentView.autoresizingMask = [.width, .height]
        webView.frame = contentView.bounds
        contentView.addSubview(webView)
        window.contentView = contentView
        window.initialFirstResponder = webView

        self.configuration = configuration
        self.window = window
        self.webView = webView
        self.pointerTracker = ConsolePointerTracker(window: window, minimumSize: minimumSize)
        self.hostProxy.target = self

        window.delegate = hostProxy
        webView.navigationDelegate = hostProxy
        webView.uiDelegate = hostProxy
        userContentController.add(hostProxy, name: ConsoleBridgeCodec.messageHandlerName)
        pointerTracker.onFinished = { [weak self] in
            self?.scheduleWindowStateReport(force: true, after: 0.02)
        }

        // Start loading immediately; the window stays off-screen until
        // showWindow(). Messages sent before the page is ready are queued.
        loadWebPage()
    }

    // MARK: Public window / bridge API

    /// Order the console window in front and make it key. The first call shows
    /// the pre-positioned window; after a close, the page is reloaded and the
    /// window is shown again. Does not terminate the app, and does not activate
    /// the application unless `configuration.activateOnShow` is true (the host
    /// AppDelegate calls `NSApp.activate(...)` itself when appropriate).
    public func showWindow() {
        let wasClosed = isClosed
        if wasClosed {
            isClosed = false
            lastStateSignature = nil
            lastReportedSize = nil
        }
        if window.isMiniaturized {
            window.deminiaturize(nil)
        }
        if configuration.activateOnShow {
            if #available(macOS 14.0, *) {
                NSApp.activate()
            } else {
                NSApp.activate(ignoringOtherApps: true)
            }
        }
        window.makeKeyAndOrderFront(nil)
        window.makeFirstResponder(webView)
        if wasClosed {
            // NSWindow keeps its content view because isReleasedWhenClosed is
            // false; reload to guarantee a clean page + shim after reopening.
            loadWebPage()
        }
    }

    /// Close the window exactly as if the page's close button was pressed.
    /// `onClose` / `delegate.consoleWindowDidClose` are notified from
    /// `windowWillClose`. Does not call `exit` or `NSApp.terminate`.
    public func closeWindow() {
        guard !isClosed else { return }
        window.close()
    }

    /// Miniaturize the window into the Dock.
    public func minimizeWindow() {
        guard !isClosed else { return }
        window.miniaturize(nil)
    }

    /// Toggle between the zoomed ("maximized") frame and the previous frame.
    /// If the window is in full screen, this leaves full screen instead.
    public func toggleMaximize() {
        guard !isClosed else { return }
        if window.styleMask.contains(.fullScreen) {
            window.toggleFullScreen(nil)
            return
        }
        window.zoom(nil)
        // windowDidResize fires many times during the zoom animation and
        // debounces into one trailing state report with the final frame. The
        // longer fallback covers a zoom that emits no resize notification.
        scheduleWindowStateReport(force: true, after: 0.8)
    }

    /// Set the maximized state explicitly. `false` restores the saved frame or
    /// leaves full screen. No-op when already in the requested state.
    public func setMaximized(_ maximized: Bool) {
        guard !isClosed else { return }
        if window.styleMask.contains(.fullScreen) {
            if !maximized { window.toggleFullScreen(nil) }
            return
        }
        if window.isZoomed != maximized {
            window.zoom(nil)
        }
        scheduleWindowStateReport(force: true, after: 0.8)
    }

    /// Toggle native macOS full screen (own Space). `windowState` is pushed to
    /// the page when the transition completes; while full screen the page
    /// treats the window as maximized (grips hidden, restore glyph shown).
    public func toggleFullScreen() {
        guard !isClosed else { return }
        window.toggleFullScreen(nil)
        // Delegate callbacks report the transition; this fallback covers a
        // transition that completes without a frame-change notification.
        scheduleWindowStateReport(force: true, after: 1.0)
    }

    /// Reload the local page (also re-injects the shim via the user script).
    public func reloadPage() {
        guard !isClosed else { return }
        loadWebPage()
    }

    /// Send a JSON object to the page by evaluating
    /// `window.__vjConsoleReceive(<json literal>)`. Safe for arbitrary string
    /// content (quotes, newlines, unicode, `</script>`, U+2028/U+2029) and for
    /// multi-megabyte payloads such as `players` with base64 artwork.
    ///
    /// Messages sent before the page has loaded are queued in order and
    /// flushed as soon as `ready` arrives or the page finishes loading.
    /// Returns false if the message is not JSON-compatible, exceeds
    /// `configuration.maximumOutgoingMessageBytes`, or the window is closed.
    @discardableResult
    public func sendMessage(_ message: [String: Any]) -> Bool {
        guard !isClosed else {
            log("sendMessage ignored: window is closed")
            return false
        }
        let type = (message["type"] as? String) ?? "?"
        let script: String
        do {
            script = try ConsoleBridgeCodec.receiveScript(
                for: message,
                maximumBytes: configuration.maximumOutgoingMessageBytes
            )
        } catch {
            logError("sendMessage(\(type)) rejected: \(error)")
            return false
        }
        let byteCount = script.utf8.count
        if byteCount >= configuration.slowSendWarningBytes {
            log("large message type=\(type) payload=\(byteCount) bytes ready=\(isPageReadyStorage)")
        }
        let send = PendingSend(type: type, script: script, byteCount: byteCount)
        guard isPageReadyStorage else {
            if pendingOutbound.count >= Self.maximumPendingOutbound {
                let dropped = pendingOutbound.removeFirst()
                log("outbound queue full; dropped oldest \(dropped.type) message")
            }
            pendingOutbound.append(send)
            log("queued \(type) until page ready (queue=\(pendingOutbound.count))")
            return true
        }
        evaluateOutbound(send)
        return true
    }

    /// Convenience escape hatch to evaluate arbitrary JavaScript in the page
    /// (used by smoke tests and diagnostics). Runs on the main actor; the
    /// completion handler is called on the main thread. Errors are also sent
    /// to `logger`.
    public func evaluateJavaScript(_ script: String, completion: ((Any?, Error?) -> Void)? = nil) {
        webView.evaluateJavaScript(script) { [weak self] result, error in
            if let error {
                self?.logError("evaluateJavaScript failed: \(error.localizedDescription)")
            }
            completion?(result, error)
        }
    }

    // MARK: Window state reporting

    /// Coalesces forced state reports (final frame/size after zoom, resize,
    /// full-screen transitions, minimize/restore) into one trailing report.
    /// `notifyWindowState` itself only pushes a new state when maximized or
    /// full-screen status changes, or when a forced report sees a new size.
    private func scheduleWindowStateReport(force: Bool = true, after delay: TimeInterval = 0.06) {
        guard !isClosed else { return }
        if force { pendingForcedStateReport = true }
        stateReportToken &+= 1
        let token = stateReportToken
        DispatchQueue.main.asyncAfter(deadline: .now() + delay) { [weak self] in
            guard let self, self.stateReportToken == token, !self.isClosed else { return }
            let shouldForce = self.pendingForcedStateReport
            self.pendingForcedStateReport = false
            self.notifyWindowState(force: shouldForce)
        }
    }

    private func notifyWindowState(force: Bool = false) {
        guard !isClosed else { return }
        let fullScreen = window.styleMask.contains(.fullScreen)
        let maximized = window.isZoomed || fullScreen
        let frame = window.frame
        let signature = WindowStateSignature(maximized: maximized, fullScreen: fullScreen)
        let signatureChanged = signature != lastStateSignature
        let sizeChanged = lastReportedSize != frame.size
        // Non-forced callers only care about maximize/full-screen transitions
        // (windowDidResize fires many times per animation); forced callers also
        // report a final size once, e.g. at the end of a resize or zoom.
        guard signatureChanged || (force && sizeChanged) else { return }
        lastStateSignature = signature
        lastReportedSize = frame.size

        let state = ConsoleWindowState(
            maximized: maximized,
            fullScreen: fullScreen,
            width: frame.width,
            height: frame.height
        )
        log("windowState -> maximized=\(maximized) fullscreen=\(fullScreen) size=\(Int(frame.width.rounded()))x\(Int(frame.height.rounded())) force=\(force)")
        _ = sendMessage([
            "type": "windowState",
            "maximized": maximized,
            "fullscreen": fullScreen,
            "width": Int(frame.width.rounded()),
            "height": Int(frame.height.rounded())
        ])
        onWindowStateChange?(state)
        delegate?.consoleWindowStateDidChange(state)
    }

    // MARK: Page loading

    private func loadWebPage() {
        isPageReadyStorage = false
        pendingOutbound.removeAll(keepingCapacity: true)
        lastReportedSize = nil
        stateReportToken &+= 1
        pendingForcedStateReport = false
        webView.loadFileURL(indexURL, allowingReadAccessTo: configuration.webRootURL)
    }

    private func markPageReady() {
        if !isPageReadyStorage {
            log("page ready (pending outbound=\(pendingOutbound.count))")
            isPageReadyStorage = true
            flushPendingOutbound()
        }
        // First call after load sends the initial windowState (deduped by
        // signature once the page has been told).
        notifyWindowState()
    }

    private func flushPendingOutbound() {
        guard isPageReadyStorage, !pendingOutbound.isEmpty else { return }
        let queued = pendingOutbound
        pendingOutbound.removeAll(keepingCapacity: true)
        log("flushing \(queued.count) queued message(s): \(queued.map(\.type).joined(separator: ", "))")
        for send in queued {
            evaluateOutbound(send)
        }
    }

    private func evaluateOutbound(_ send: PendingSend) {
        let started = CFAbsoluteTimeGetCurrent()
        webView.evaluateJavaScript(send.script) { [weak self] _, error in
            guard let self else { return }
            if let error {
                self.logError("evaluateJavaScript(\(send.type)) failed: \(error.localizedDescription)")
                return
            }
            if self.configuration.verboseLogging || send.byteCount >= self.configuration.slowSendWarningBytes {
                let elapsedMilliseconds = (CFAbsoluteTimeGetCurrent() - started) * 1000
                self.log("sent \(send.type) \(send.byteCount) bytes in \(String(format: "%.1f", elapsedMilliseconds)) ms")
            }
        }
    }

    private func handleLoadFailure(_ error: Error) {
        isPageReadyStorage = false
        pendingOutbound.removeAll(keepingCapacity: true)
        logError("page load failed: \(error.localizedDescription)")
        onLoadError?(error)
    }

    private func isWithinWebRoot(_ url: URL) -> Bool {
        let root = configuration.webRootURL.standardizedFileURL.resolvingSymlinksInPath().path
        let target = url.standardizedFileURL.resolvingSymlinksInPath().path
        if target == root { return true }
        let prefix = root.hasSuffix("/") ? root : root + "/"
        return target.hasPrefix(prefix)
    }

    // MARK: JS -> native dispatch

    fileprivate func handleScriptMessage(_ message: WKScriptMessage) {
        guard message.name == ConsoleBridgeCodec.messageHandlerName else { return }
        guard let object = ConsoleBridgeCodec.messageObject(from: message.body) else {
            logError("ignored script message named \(message.name): body is \(type(of: message.body)), expected an object")
            return
        }
        let type = (object["type"] as? String) ?? ""

        // Window chrome messages are consumed here, matching WebViewHost on
        // Windows (they never reach ConsoleBridge::handleMessage).
        if type == "window" {
            handleWindowMessage(object)
            return
        }
        if type == "jsError" {
            let detail = (object["detail"] as? String) ?? "unspecified JavaScript error"
            logError("JavaScript: \(detail)")
        }
        deliverToHost(object)
        if type == "ready" {
            // app.js registered its 'message' listener before posting ready.
            // The delegate has just answered with init (queued or sent), so
            // flush now and make sure the page knows the window state.
            markPageReady()
        }
    }

    private func deliverToHost(_ message: [String: Any]) {
        delegate?.consoleDidReceive(message)
        onMessage?(message)
    }

    private func handleWindowMessage(_ message: [String: Any]) {
        let action = (message["action"] as? String) ?? ""
        onWindowAction?(action, message)
        switch action {
        case "drag":
            beginPointerTracking(.drag)
        case "resize":
            let edge = ((message["edge"] as? String) ?? "").lowercased()
            guard ConsoleResizeGeometry.validEdges.contains(edge) else {
                log("window resize ignored: invalid edge '\(edge)'")
                return
            }
            beginPointerTracking(.resize(edge: edge))
        case "minimize":
            minimizeWindow()
        case "maximize", "toggleMaximize":
            toggleMaximize()
        case "close":
            closeWindow()
        case "toggleFullscreen", "toggleFullScreen", "fullscreen":
            toggleFullScreen()
        case "":
            log("window message without an action ignored")
        default:
            log("window action '\(action)' is not supported")
        }
    }

    private func beginPointerTracking(_ mode: ConsolePointerTracker.Mode) {
        guard !isClosed else { return }
        if isMaximized {
            // app.js already ignores drag/resize while its `maximized` flag is
            // true; enforce the same rule natively in case state lags.
            log("pointer tracking ignored while maximized/full screen")
            return
        }
        if pointerTracker.begin(mode) {
            log("pointer tracking started: \(mode)")
        } else {
            log("pointer tracking skipped: left mouse button is not down")
        }
    }

    // MARK: Logging

    private func log(_ message: String) {
        if let logger {
            logger(message)
        } else if configuration.verboseLogging {
            NSLog("[VJVisionConsole] %@", message)
        }
    }

    private func logError(_ message: String) {
        if let logger {
            logger("ERROR: " + message)
        } else {
            NSLog("[VJVisionConsole] ERROR: %@", message)
        }
    }

    // MARK: Geometry helpers

    private static func initialWindowFrame(for requestedSize: NSSize, minimumSize: NSSize, center: Bool) -> NSRect {
        let screen = NSScreen.main ?? NSScreen.screens.first
        let visible = screen?.visibleFrame
        var width = requestedSize.width
        var height = requestedSize.height
        if let visible {
            width = min(width, max(visible.width, minimumSize.width))
            height = min(height, max(visible.height, minimumSize.height))
        }
        width = max(width, minimumSize.width)
        height = max(height, minimumSize.height)
        let origin: NSPoint
        if center, let visible {
            origin = NSPoint(
                x: (visible.midX - width / 2).rounded(),
                y: (visible.midY - height / 2).rounded()
            )
        } else {
            origin = NSPoint(x: 80, y: 80)
        }
        return NSRect(x: origin.x, y: origin.y, width: width.rounded(), height: height.rounded())
    }
}

// MARK: - NSWindowDelegate

extension ConsoleWindowController {
    fileprivate func windowShouldClose(_ sender: NSWindow) -> Bool {
        true
    }

    fileprivate func windowWillClose(_ notification: Notification) {
        guard !isClosed else { return }
        isClosed = true
        isPageReadyStorage = false
        pendingOutbound.removeAll()
        lastStateSignature = nil
        lastReportedSize = nil
        stateReportToken &+= 1
        pendingForcedStateReport = false
        pointerTracker.cancel()
        log("window will close")
        // onClose is the host's hook (typically NSApp.terminate); the delegate
        // callback is the protocol-based alternative. Both are invoked.
        onClose?()
        delegate?.consoleWindowDidClose(self)
    }

    fileprivate func windowDidResize(_ notification: Notification) {
        // Fires many times during zoom/full-screen animations and live resize.
        // Wait for the frame to settle, then report once with final geometry.
        scheduleWindowStateReport(force: true, after: 0.08)
    }

    fileprivate func windowDidEndLiveResize(_ notification: Notification) {
        scheduleWindowStateReport(force: true, after: 0.02)
    }

    fileprivate func windowDidMiniaturize(_ notification: Notification) {
        notifyWindowState()
    }

    fileprivate func windowDidDeminiaturize(_ notification: Notification) {
        notifyWindowState()
    }

    fileprivate func windowDidEnterFullScreen(_ notification: Notification) {
        scheduleWindowStateReport(force: true, after: 0.08)
    }

    fileprivate func windowDidExitFullScreen(_ notification: Notification) {
        scheduleWindowStateReport(force: true, after: 0.08)
    }

    fileprivate func windowDidFailToEnterFullScreen(_ window: NSWindow) {
        log("failed to enter full screen")
        scheduleWindowStateReport(force: true, after: 0.06)
    }

    fileprivate func windowDidFailToExitFullScreen(_ window: NSWindow) {
        log("failed to exit full screen")
        scheduleWindowStateReport(force: true, after: 0.06)
    }
}

// MARK: - WKNavigationDelegate

extension ConsoleWindowController {
    fileprivate func webView(
        _ webView: WKWebView,
        decidePolicyFor navigationAction: WKNavigationAction,
        decisionHandler: @escaping (WKNavigationActionPolicy) -> Void
    ) {
        guard let url = navigationAction.request.url else {
            decisionHandler(.cancel)
            return
        }
        if url.isFileURL, isWithinWebRoot(url) {
            decisionHandler(.allow)
            return
        }
        if let scheme = url.scheme?.lowercased(), scheme == "about" {
            decisionHandler(.allow)
            return
        }
        // The console is strictly local: no HTTP/TCP, no external file access,
        // no navigation away from the bundled page.
        log("blocked navigation to \(url.absoluteString)")
        decisionHandler(.cancel)
    }

    fileprivate func webView(_ webView: WKWebView, didStartProvisionalNavigation navigation: WKNavigation!) {
        log("navigation started")
        // A fresh page is loading: hold native -> JS messages until ready /
        // didFinish. Do NOT clear the queue here - messages that were queued
        // between controller creation and this callback belong to this load.
        isPageReadyStorage = false
    }

    fileprivate func webView(_ webView: WKWebView, didFinish navigation: WKNavigation!) {
        log("page loaded: \(webView.url?.absoluteString ?? "unknown")")
        markPageReady()
    }

    fileprivate func webView(_ webView: WKWebView, didFail navigation: WKNavigation!, withError error: Error) {
        handleLoadFailure(error)
    }

    fileprivate func webView(_ webView: WKWebView, didFailProvisionalNavigation navigation: WKNavigation!, withError error: Error) {
        handleLoadFailure(error)
    }

    fileprivate func webViewWebContentProcessDidTerminate(_ webView: WKWebView) {
        isPageReadyStorage = false
        pendingOutbound.removeAll(keepingCapacity: true)
        logError("web content process terminated")
        let error = NSError(
            domain: "VJConsole",
            code: -100,
            userInfo: [NSLocalizedDescriptionKey: "WKWebView web content process terminated"]
        )
        onLoadError?(error)
    }
}

// MARK: - WKUIDelegate

extension ConsoleWindowController {
    fileprivate func webView(
        _ webView: WKWebView,
        createWebViewWith configuration: WKWebViewConfiguration,
        for navigationAction: WKNavigationAction,
        windowFeatures: WKWindowFeatures
    ) -> WKWebView? {
        log("blocked window.open()/target=_blank from the console page")
        return nil
    }
}

// MARK: - Host proxy

/// Weak trampoline for every AppKit/WebKit delegate the controller needs.
///
/// `ConsoleWindowController` deliberately does not inherit NSObject, so it can
/// expose `try ConsoleWindowController()` without colliding with
/// `NSObject.init()`. WKUserContentController retains its message handler and
/// NSWindow/WKWebView hold their delegates weakly; this proxy is retained by
/// the controller, holds the controller weakly, and forwards everything on
/// the main actor.
@MainActor
private final class ConsoleHostProxy: NSObject, NSWindowDelegate, WKNavigationDelegate, WKUIDelegate, WKScriptMessageHandler {
    weak var target: ConsoleWindowController?

    // MARK: NSWindowDelegate

    func windowShouldClose(_ sender: NSWindow) -> Bool {
        target?.windowShouldClose(sender) ?? true
    }

    func windowWillClose(_ notification: Notification) {
        target?.windowWillClose(notification)
    }

    func windowDidResize(_ notification: Notification) {
        target?.windowDidResize(notification)
    }

    func windowDidEndLiveResize(_ notification: Notification) {
        target?.windowDidEndLiveResize(notification)
    }

    func windowDidMiniaturize(_ notification: Notification) {
        target?.windowDidMiniaturize(notification)
    }

    func windowDidDeminiaturize(_ notification: Notification) {
        target?.windowDidDeminiaturize(notification)
    }

    func windowDidEnterFullScreen(_ notification: Notification) {
        target?.windowDidEnterFullScreen(notification)
    }

    func windowDidExitFullScreen(_ notification: Notification) {
        target?.windowDidExitFullScreen(notification)
    }

    func windowDidFailToEnterFullScreen(_ window: NSWindow) {
        target?.windowDidFailToEnterFullScreen(window)
    }

    func windowDidFailToExitFullScreen(_ window: NSWindow) {
        target?.windowDidFailToExitFullScreen(window)
    }

    // MARK: WKNavigationDelegate

    func webView(
        _ webView: WKWebView,
        decidePolicyFor navigationAction: WKNavigationAction,
        decisionHandler: @escaping (WKNavigationActionPolicy) -> Void
    ) {
        if let target {
            target.webView(webView, decidePolicyFor: navigationAction, decisionHandler: decisionHandler)
        } else {
            decisionHandler(.cancel)
        }
    }

    func webView(_ webView: WKWebView, didStartProvisionalNavigation navigation: WKNavigation!) {
        target?.webView(webView, didStartProvisionalNavigation: navigation)
    }

    func webView(_ webView: WKWebView, didFinish navigation: WKNavigation!) {
        target?.webView(webView, didFinish: navigation)
    }

    func webView(_ webView: WKWebView, didFail navigation: WKNavigation!, withError error: Error) {
        target?.webView(webView, didFail: navigation, withError: error)
    }

    func webView(_ webView: WKWebView, didFailProvisionalNavigation navigation: WKNavigation!, withError error: Error) {
        target?.webView(webView, didFailProvisionalNavigation: navigation, withError: error)
    }

    func webViewWebContentProcessDidTerminate(_ webView: WKWebView) {
        target?.webViewWebContentProcessDidTerminate(webView)
    }

    // MARK: WKUIDelegate

    func webView(
        _ webView: WKWebView,
        createWebViewWith configuration: WKWebViewConfiguration,
        for navigationAction: WKNavigationAction,
        windowFeatures: WKWindowFeatures
    ) -> WKWebView? {
        target?.webView(webView, createWebViewWith: configuration, for: navigationAction, windowFeatures: windowFeatures) ?? nil
    }

    // MARK: WKScriptMessageHandler

    func userContentController(_ userContentController: WKUserContentController, didReceive message: WKScriptMessage) {
        target?.handleScriptMessage(message)
    }
}
