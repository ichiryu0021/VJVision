import AppKit

/// Borderless console window.
///
/// A borderless `NSWindow` refuses key/main status by default, which would
/// leave WKWebView inputs (the music directory field, path fields, selects)
/// unable to receive keyboard input. These overrides make the frameless window
/// behave like a normal document window while keeping `styleMask` borderless
/// (the page draws its own title bar and window buttons).
final class ConsoleChromeWindow: NSWindow {
    override var canBecomeKey: Bool { true }
    override var canBecomeMain: Bool { true }
}

/// Pure geometry used by the frameless drag/resize tracker.
///
/// The page's `.rz` grips post `{type:"window", action:"resize", edge}` on
/// mousedown; this computes the new window frame for each pointer delta.
/// Deltas arrive in screen coordinates (origin bottom-left, y up), which is
/// also AppKit's `NSEvent.mouseLocation` / `NSWindow.frame` convention.
enum ConsoleResizeGeometry {
    static let validEdges: Set<String> = ["n", "s", "e", "w", "ne", "nw", "se", "sw"]

    /// Resize `initialFrame` by dragging `edge` by `delta`, enforcing
    /// `minimumSize` while keeping the opposite edge pinned.
    static func resizedFrame(initialFrame: NSRect, edge: String, delta: NSPoint, minimumSize: NSSize) -> NSRect {
        guard validEdges.contains(edge) else { return initialFrame }
        let base = initialFrame.standardized
        let minWidth = max(1, minimumSize.width)
        let minHeight = max(1, minimumSize.height)

        var left = base.minX
        var right = base.maxX
        var bottom = base.minY
        var top = base.maxY

        if edge.contains("e") { right = base.maxX + delta.x }
        if edge.contains("w") { left = base.minX + delta.x }
        if edge.contains("n") { top = base.maxY + delta.y }
        if edge.contains("s") { bottom = base.minY + delta.y }

        // Clamp against the anchored opposite edge so a drag past the minimum
        // stops at 1120x700 (or the configured minimum) instead of shrinking
        // the window or flipping it inside out.
        if edge.contains("e") { right = max(right, left + minWidth) }
        if edge.contains("w") { left = min(left, right - minWidth) }
        if edge.contains("n") { top = max(top, bottom + minHeight) }
        if edge.contains("s") { bottom = min(bottom, top - minHeight) }

        return NSRect(
            x: left,
            y: bottom,
            width: max(0, right - left),
            height: max(0, top - bottom)
        )
    }

    /// Keep at least a strip of the window (160x64 pt, or the whole window if
    /// smaller) inside the union of the screens it started on. Without this a
    /// fast flick could leave a frameless window completely off-screen with no
    /// way to grab its title bar again.
    static func clampedDragOrigin(_ proposed: NSPoint, windowSize: NSSize, screenFrames: [NSRect]) -> NSPoint {
        guard !screenFrames.isEmpty else { return proposed }
        let unionMinX = screenFrames.map(\.minX).min() ?? proposed.x
        let unionMaxX = screenFrames.map(\.maxX).max() ?? proposed.x
        let unionMinY = screenFrames.map(\.minY).min() ?? proposed.y
        let unionMaxY = screenFrames.map(\.maxY).max() ?? proposed.y

        let visibleWidth = min(windowSize.width, 160)
        let visibleHeight = min(windowSize.height, 64)
        let minX = unionMinX - windowSize.width + visibleWidth
        let maxX = unionMaxX - visibleWidth
        let minY = unionMinY - windowSize.height + visibleHeight
        let maxY = unionMaxY - visibleHeight

        let x = minX <= maxX ? min(max(proposed.x, minX), maxX) : proposed.x
        let y = minY <= maxY ? min(max(proposed.y, minY), maxY) : proposed.y
        return NSPoint(x: x, y: y)
    }
}

/// Tracks a real mouse-down drag or edge resize for the frameless window.
///
/// Why an event monitor rather than `NSWindow.performDrag(with:)`: the only
/// signal that the user grabbed the WebView's title bar or `.rz` grip is a
/// `WKScriptMessage` delivered asynchronously on the main run loop. By then
/// the original mouse-down event has already been consumed by WebKit, so we
/// install a local monitor for `.leftMouseDragged` / `.leftMouseUp`, compute
/// window frames from `NSEvent.mouseLocation`, and remove it on mouse-up.
/// Events are passed through so click/double-click still reach app.js
/// (titlebar double-click -> maximize, buttons -> minimize/close).
@MainActor
final class ConsolePointerTracker {
    enum Mode: Equatable {
        case drag
        case resize(edge: String)
    }

    private weak var window: NSWindow?
    private let minimumSize: NSSize
    /// Called after a tracked drag/resize ends (including cancellation).
    var onFinished: (() -> Void)?

    private var monitor: Any?
    private var safetyTimer: Timer?
    private var mode: Mode?
    private var initialMouseLocation: NSPoint = .zero
    private var initialFrame: NSRect = .zero
    private var screenFramesAtStart: [NSRect] = []

    init(window: NSWindow, minimumSize: NSSize) {
        self.window = window
        self.minimumSize = minimumSize
    }

    deinit {
        // The tracker lives on the main thread with its window; removing the
        // monitor here prevents a dangling closure if the controller is torn
        // down mid-drag. NSEvent.removeMonitor is safe to call from deinit.
        if let monitor {
            NSEvent.removeMonitor(monitor)
        }
        safetyTimer?.invalidate()
    }

    var isTracking: Bool { monitor != nil }

    /// Starts tracking if the left mouse button is still down. Returns false
    /// when the mouse-down was already released (a click or a stale message),
    /// in which case no monitor is installed and no state is captured.
    @discardableResult
    func begin(_ mode: Mode) -> Bool {
        guard monitor == nil else { return false }
        guard (NSEvent.pressedMouseButtons & 1) != 0 else { return false }
        guard let window, window.isVisible, !window.isMiniaturized else { return false }
        if case .resize(let edge) = mode, !ConsoleResizeGeometry.validEdges.contains(edge) {
            return false
        }

        self.mode = mode
        self.initialMouseLocation = NSEvent.mouseLocation
        self.initialFrame = window.frame
        self.screenFramesAtStart = NSScreen.screens.map(\.frame)

        self.monitor = NSEvent.addLocalMonitorForEvents(matching: [.leftMouseDragged, .leftMouseUp]) { [weak self] event in
            MainActor.assumeIsolated {
                self?.handle(event)
            }
            return event
        }

        // Safety net: if the mouse-up never reaches our app (e.g. the user
        // switched apps mid-drag and released elsewhere), drop the monitor as
        // soon as the physical button is observed up, instead of leaving it
        // installed for the next click.
        let timer = Timer(timeInterval: 0.15, repeats: true) { [weak self] _ in
            MainActor.assumeIsolated {
                guard let self else { return }
                if (NSEvent.pressedMouseButtons & 1) == 0 {
                    self.finish()
                }
            }
        }
        RunLoop.main.add(timer, forMode: .common)
        self.safetyTimer = timer
        return true
    }

    /// Stops tracking early (window closed / controller torn down).
    func cancel() {
        finish()
    }

    private func handle(_ event: NSEvent) {
        switch event.type {
        case .leftMouseDragged:
            applyPointerMovement()
        case .leftMouseUp:
            finish()
        default:
            break
        }
    }

    private func applyPointerMovement() {
        guard let window, let mode else { return }
        let location = NSEvent.mouseLocation
        let delta = NSPoint(
            x: location.x - initialMouseLocation.x,
            y: location.y - initialMouseLocation.y
        )

        switch mode {
        case .drag:
            let proposed = NSPoint(
                x: initialFrame.origin.x + delta.x,
                y: initialFrame.origin.y + delta.y
            )
            let origin = ConsoleResizeGeometry.clampedDragOrigin(
                proposed,
                windowSize: initialFrame.size,
                screenFrames: screenFramesAtStart
            )
            guard origin != window.frame.origin else { return }
            window.setFrameOrigin(origin)

        case .resize(let edge):
            let frame = ConsoleResizeGeometry.resizedFrame(
                initialFrame: initialFrame,
                edge: edge,
                delta: delta,
                minimumSize: minimumSize
            )
            guard frame != window.frame else { return }
            window.setFrame(frame, display: true)
        }
    }

    private func finish() {
        let wasTracking = monitor != nil
        if let monitor {
            NSEvent.removeMonitor(monitor)
        }
        monitor = nil
        safetyTimer?.invalidate()
        safetyTimer = nil
        mode = nil
        if wasTracking {
            onFinished?()
        }
    }
}
