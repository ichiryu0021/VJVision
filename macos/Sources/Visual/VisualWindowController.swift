// ============================================================================
//  VisualWindowController.swift — VJVision 3.0 / macOS visual output host
//  AppKit + WKWebView shell for the **authoritative Windows visual page**:
//      src/ui/web/viz/**  →  copied by macos/build_macos.sh into
//      VJVision.app/Contents/Resources/Visual/{index.html,viz.css,viz.js,
//      hero-lcd.*,motion.*,win_adapter.js,vendor/**}
//
//  3.0.0 parity (task-7): the old macOS-only custom visual is retired. The
//  page is loaded unchanged (no CSS/JS fork). The only Mac-specific addition
//  is a WKUserScript shim (VisualMacShim.source below, injected at document
//  end, never written into src/ui/web):
//    • winBtnFull / winBtnMin / winBtnClose → native window actions
//      (the upstream win_adapter.js is WebView2-only and inert in WKWebView)
//    • #winChrome drag / double-click      → dragStart / toggleFullscreen
//    • .rz-layer (hidden for the WebView2 native resize gutter) re-enabled
//      so the page's own 8-way resize hit zones reach the Mac host
//    • VJViz.update wrapper strips standbyPath/standbyDataUrl because the
//      latest Windows visual disables the standby logo (win_adapter.setStandby)
//  Ready / key / error / dragStart / resizeStart come from the page itself via
//  the real WKScriptMessageHandler named "vjViz".
//
//  Default URL: Contents/Resources/Visual/index.html?demo=0
//  (matches Windows start page `viz/index.html?demo=0`, src/viz/web_viz.cpp:100).
//  `query:` can override it, e.g. "demo=1&track=1&perf=1" for visual QA.
//
//  Public API (stable — see macos/docs/visual-notes.md):
//    init(resourceDirectory:frame:readAccessRoot:query:)
//    show() / close() / update(_:) / update(snapshotJSON:) / toggleFullScreen()
//    evaluateJavaScript(_:completion:) / takeSnapshot(completion:)
//    isFullScreen / isShown / window
//    delegate (VisualWindowControllerDelegate) + onMessage / onClose / onError
//
//  No @main, no AppDelegate, no third-party dependencies. All types are
//  Visual*-prefixed so this file can be compiled together with the console
//  and app sources. AppKit / WebKit work is performed on the main thread;
//  update()/evaluateJavaScript() may be called from any thread.
// ============================================================================

import AppKit
import WebKit

// MARK: - Delegate

public protocol VisualWindowControllerDelegate: AnyObject {
    /// The visual window was closed (Esc / close button / native close). The app decides what to do next.
    func visualWindowDidRequestClose(_ controller: VisualWindowController)
    /// Every JSON message posted by the page: ready / key / error / dragStart / resizeStart / state ...
    func visualWindowDidReceiveMessage(_ message: [String: Any], from controller: VisualWindowController)
    /// Non-fatal navigation, JS bridge or media errors. The visual page keeps running where possible.
    func visualWindowDidFail(_ error: String, from controller: VisualWindowController)
}

public extension VisualWindowControllerDelegate {
    func visualWindowDidRequestClose(_ controller: VisualWindowController) {}
    func visualWindowDidReceiveMessage(_ message: [String: Any], from controller: VisualWindowController) {}
    func visualWindowDidFail(_ error: String, from controller: VisualWindowController) {}
}

// MARK: - Small helpers

/// Box used only to carry values across a thread hop under Swift 5 concurrency checking.
private final class VisualBox<T>: @unchecked Sendable {
    let value: T
    init(_ value: T) { self.value = value }
}

/// JSON helpers: sanitize non-finite numbers, bridge-friendly dictionaries, parse raw JSON.
public enum VisualJSON {
    public static func sanitize(_ value: Any) -> Any {
        if value is NSNull { return NSNull() }
        if let s = value as? String { return s }
        if let n = value as? NSNumber {
            // Bool is bridged as NSNumber; preserve it when finite.
            let d = n.doubleValue
            if d.isFinite { return n }
            return 0
        }
        if let d = value as? Double { return d.isFinite ? d : 0 }
        if let f = value as? Float { return f.isFinite ? Double(f) : 0 }
        if let dict = value as? [String: Any] {
            var out: [String: Any] = [:]
            for (k, v) in dict { out[k] = sanitize(v) }
            return out
        }
        if let dict = value as? [AnyHashable: Any] {
            var out: [String: Any] = [:]
            for (k, v) in dict { out[String(describing: k)] = sanitize(v) }
            return out
        }
        if let arr = value as? [Any] {
            return arr.map { sanitize($0) }
        }
        if let date = value as? Date {
            return ISO8601DateFormatter().string(from: date)
        }
        if let url = value as? URL { return url.absoluteString }
        if let data = value as? Data { return data.base64EncodedString() }
        // Unknown object — stringify rather than letting JSONSerialization throw.
        return String(describing: value)
    }

    public static func encode(_ object: [String: Any]) -> String? {
        let safe = sanitize(object)
        guard JSONSerialization.isValidJSONObject(safe),
              let data = try? JSONSerialization.data(withJSONObject: safe, options: []),
              let text = String(data: data, encoding: .utf8) else { return nil }
        return text
    }

    public static func parseObject(_ text: String) -> [String: Any]? {
        guard let data = text.data(using: .utf8),
              let obj = try? JSONSerialization.jsonObject(with: data, options: []),
              let dict = obj as? [String: Any] else { return nil }
        return sanitize(dict) as? [String: Any]
    }
}

/// Borderless windows need this to become key / accept the keyboard.
public final class VisualPanelWindow: NSWindow {
    public override var canBecomeKey: Bool { true }
    public override var canBecomeMain: Bool { true }
}

/// Weak proxy so the WKUserContentController never retains the controller.
private final class VisualScriptProxy: NSObject, WKScriptMessageHandler {
    weak var target: VisualWindowController?
    init(target: VisualWindowController) { self.target = target }
    func userContentController(_ userContentController: WKUserContentController, didReceive message: WKScriptMessage) {
        target?.didReceiveScriptMessage(message)
    }
}


// MARK: - Mac WKWebView shim for the unchanged Windows visual page

/// Small Mac-only hook script injected with WKUserScript(.atDocumentEnd).
/// Upstream files under src/ui/web/viz are never modified or forked.
///
/// win_adapter.js (Windows/WebView2) is inert in WKWebView because there is no
/// `window.chrome.webview`, so this shim replicates only the adapter's DOM/host
/// side effects that WKWebView would otherwise miss:
///   • win-chrome buttons / #winChrome drag & double-click → native messages
///   • .rz-layer re-enabled (Windows CSS hides it for the WebView2 native gutter)
///   • body.is-track toggled on hasTrack (standby exit transform, hero geometry)
///   • win-standby HUD (mode / FX / PERF / chrome state / PEAK LCD / BEAT bars)
///   • standbyPath/standbyDataUrl stripped from snapshots (latest Windows visual
///     disables the standby logo; win_adapter.setStandby never feeds it)
enum VisualMacShim {
    static let source = #"""
    (function () {
      'use strict';
      if (window.__VJMacShim) return;
      var wv = window.chrome && window.chrome.webview;
      if (wv && typeof wv.postMessage === 'function') return; // Windows WebView2: win_adapter.js owns the chrome
      var handlers = window.webkit && window.webkit.messageHandlers;
      var bridge = handlers && handlers.vjViz;
      var hasNative = !!(bridge && typeof bridge.postMessage === 'function');
      function send(msg) {
        if (!hasNative) return false;
        try { bridge.postMessage(msg); return true; } catch (e) { return false; }
      }
      function isFullscreen() { return document.body.classList.contains('is-fullscreen'); }

      // WebKit resolves cqw/cqh against the zoomed box while Chromium (where the Windows
      // visual was authored) resolves them against the design box. The CQ compatibility
      // stylesheet divides every cq unit by --vj-mac-z; keep it equal to #app.style.zoom.
      var appEl = null;
      var lastZ = -1;
      function syncZoom() {
        if (!appEl) appEl = document.getElementById('app');
        var z = parseFloat(appEl && appEl.style.zoom) || 1;
        if (z === lastZ) return;
        lastZ = z;
        document.documentElement.style.setProperty('--vj-mac-z', String(z));
        // let hero-lcd / motion re-measure now that the corrected cq sizes are in effect
        try { window.dispatchEvent(new Event('resize')); } catch (e) {}
      }

      // Windows CSS hides .rz-layer because the WebView2 host resizes from a native gutter.
      // On macOS the WKWebView host uses the page's own .rz hit zones (viz.js binds them).
      var SHIM_STYLE = [
        'body:not(.is-fullscreen):not(.no-chrome) .rz-layer{display:block !important;}',
        'body.no-chrome .win-chrome{display:none !important;}'
      ].join('\n');
      var bound = {};
      function once(el, key, type, fn, opts) {
        if (!el || bound[key]) return;
        bound[key] = true;
        el.addEventListener(type, fn, opts || false);
      }
      function bindChrome() {
        var full = document.getElementById('winBtnFull');
        var min = document.getElementById('winBtnMin');
        var close = document.getElementById('winBtnClose');
        once(full, 'winBtnFull', 'click', function (ev) { ev.preventDefault(); ev.stopPropagation(); send({ type: 'window', action: 'toggleFullscreen' }); });
        once(min, 'winBtnMin', 'click', function (ev) { ev.preventDefault(); ev.stopPropagation(); send({ type: 'window', action: 'minimize' }); });
        once(close, 'winBtnClose', 'click', function (ev) { ev.preventDefault(); ev.stopPropagation(); send({ type: 'window', action: 'close' }); });
        // Legacy topbar buttons are hidden by the Windows merge CSS; kept as harmless fallbacks.
        once(document.getElementById('btnMin'), 'btnMin', 'click', function (ev) { ev.preventDefault(); ev.stopPropagation(); send({ type: 'window', action: 'minimize' }); });
        once(document.getElementById('btnFull'), 'btnFull', 'click', function (ev) { ev.preventDefault(); ev.stopPropagation(); send({ type: 'window', action: 'toggleFullscreen' }); });
        once(document.getElementById('btnClose'), 'btnClose', 'click', function (ev) { ev.preventDefault(); ev.stopPropagation(); send({ type: 'window', action: 'close' }); });
      }
      function bindWindowChrome() {
        var chrome = document.getElementById('winChrome');
        once(chrome, 'winChromeDrag', 'pointerdown', function (ev) {
          if (ev.button !== 0 || isFullscreen() || !hasNative) return;
          if (ev.target && ev.target.closest && ev.target.closest('button')) return;
          ev.preventDefault();
          send({ type: 'dragStart' });
        });
        once(chrome, 'winChromeDbl', 'dblclick', function (ev) {
          if (ev.target && ev.target.closest && ev.target.closest('button')) return;
          send({ type: 'window', action: 'toggleFullscreen' });
        });
      }
      function installResizeStyle() {
        if (document.getElementById('vj-mac-shim-style')) return;
        var st = document.createElement('style');
        st.id = 'vj-mac-shim-style';
        st.textContent = SHIM_STYLE;
        (document.head || document.documentElement).appendChild(st);
      }

      // ── win_adapter.js DOM effects that WKWebView would otherwise miss ──────
      var MODE_NAMES = ['MIRRORED BARS', 'RADIAL ARRAY', 'WATERFALL'];
      var FX_NAMES = ['OFF', 'RULER', 'MATRIX', 'RASTER'];
      var PERF_NAMES = ['AUTO', 'HIGH', 'MID', 'LOW'];
      var hud = { mode: 0, fx: -1, perf: 0, hasTrack: false, running: false, peak: 0, beat: 0, lastPeak: '', lastBeat: -1 };
      function clamp01(v) { return v < 0 ? 0 : (v > 1 ? 1 : v); }
      function norm01(v) { var n = Number(v); if (!isFinite(n)) return 0; if (n > 1 && n <= 100) n = n / 100; return clamp01(n); }
      function setLcd(id, text) {
        var el = document.getElementById(id);
        if (!el) return;
        text = String(text);
        if (el.dataset.macLcd === text && el.querySelector('.lcd')) return;
        el.dataset.macLcd = text;
        try {
          if (window.LCDDigits) {
            if (!el.querySelector('.lcd')) window.LCDDigits.mount(el, text);
            else window.LCDDigits.setValue(el, text);
          } else { el.textContent = text; }
        } catch (e) { el.textContent = text; }
      }
      function updateHud() {
        if (!document.getElementById('winChrome')) return;
        var hm = document.getElementById('winHudMode');
        if (hm) hm.textContent = MODE_NAMES[Math.max(0, Math.min(2, hud.mode | 0))] || MODE_NAMES[0];
        var hf = document.getElementById('winHudFx');
        if (hf) hf.textContent = 'FX — ' + (FX_NAMES[Math.max(0, Math.min(3, (hud.fx | 0) + 1))] || 'OFF');
        var hp = document.getElementById('winHudPerf');
        if (hp) hp.textContent = 'PERF ' + (PERF_NAMES[Math.max(0, Math.min(3, hud.perf | 0))] || 'AUTO');
        var cs = document.getElementById('winChromeState');
        if (cs) cs.textContent = hud.hasTrack ? 'LIVE / SIGNAL LOCKED' : (hud.running ? 'LISTENING' : 'STANDBY');
        var peakTxt = String(Math.round(clamp01(hud.peak) * 100)).padStart(3, '0');
        if (peakTxt !== hud.lastPeak) { hud.lastPeak = peakTxt; setLcd('winPeakLcd', peakTxt); }
        var lit = Math.round(clamp01(hud.beat) * 8);
        if (lit !== hud.lastBeat) {
          hud.lastBeat = lit;
          var bars = document.querySelectorAll('#winBeatBars i');
          for (var i = 0; i < bars.length; i++) bars[i].classList.toggle('on', i < lit);
        }
      }
      function noteSnapshot(s) {
        if (!s || typeof s !== 'object') return;
        if ('vizMode' in s) hud.mode = Number(s.vizMode) || 0;
        if ('fxTexture' in s) { var f = Number(s.fxTexture); hud.fx = isFinite(f) ? f : -1; }
        if ('performanceMode' in s) hud.perf = Number(s.performanceMode) || 0;
        if ('hasTrack' in s) { hud.hasTrack = !!s.hasTrack; document.body.classList.toggle('is-track', hud.hasTrack); }
        if ('running' in s) hud.running = !!s.running;
        if ('peak' in s) hud.peak = norm01(s.peak);
        if ('beat' in s) hud.beat = norm01(s.beat);
        updateHud();
      }

      function wrapUpdate() {
        var v = window.VJViz;
        if (!v || typeof v.update !== 'function' || v.__vjMacShimWrapped) return;
        var inner = v.update;
        v.update = function (snapshot) {
          var s = snapshot;
          if (s && typeof s === 'object' && ('standbyPath' in s || 'standbyDataUrl' in s)) {
            s = {};
            for (var k in snapshot) { if (Object.prototype.hasOwnProperty.call(snapshot, k)) s[k] = snapshot[k]; }
            delete s.standbyPath;
            delete s.standbyDataUrl;
          }
          noteSnapshot(s);
          return inner.apply(this, arguments.length ? [s] : arguments);
        };
        v.__vjMacShimWrapped = true;
      }
      function init() {
        installResizeStyle();
        bindChrome();
        bindWindowChrome();
        wrapUpdate();
        syncZoom();
        if (appEl && window.MutationObserver) {
          try { new MutationObserver(syncZoom).observe(appEl, { attributes: true, attributeFilter: ['style'] }); } catch (e) {}
        }
        setInterval(syncZoom, 200);
      }
      window.__VJMacShim = {
        version: 'mac-wkwebview-1',
        native: hasNative,
        init: init,
        state: function () {
          var rz = document.querySelector('.rz-layer');
          return {
            native: hasNative,
            fullscreen: isFullscreen(),
            winChrome: !!document.getElementById('winChrome'),
            rzDisplay: rz ? getComputedStyle(rz).display : 'missing',
            wrapped: !!(window.VJViz && window.VJViz.__vjMacShimWrapped),
            hero: !!window.__VJHero,
            motion: !!(window.__VJVisionMotion),
            hudMode: (document.getElementById('winHudMode') || {}).textContent || '',
            hudFx: (document.getElementById('winHudFx') || {}).textContent || '',
            hudPerf: (document.getElementById('winHudPerf') || {}).textContent || '',
            chromeState: (document.getElementById('winChromeState') || {}).textContent || '',
            peakLcd: (document.getElementById('winPeakLcd') || {}).textContent || '',
            beatLit: document.querySelectorAll('#winBeatBars i.on').length,
            isTrack: document.body.classList.contains('is-track')
          };
        }
      };
      if (document.readyState === 'loading') document.addEventListener('DOMContentLoaded', init);
      else init();
      window.addEventListener('load', function () { bindChrome(); bindWindowChrome(); wrapUpdate(); });
    })();
    """#
}


// MARK: - Mac WebKit container-query zoom compensation

/// Chromium resolves `cqw`/`cqh` against the **design** box of a CSS-zoomed
/// subtree; WebKit resolves them against the **zoomed** (viewport) size. The
/// Windows visual authors `.win-standby` / the motion backdrop in container
/// units assuming Chromium semantics ("#app gets CSS zoom on large screens").
///
/// Measured on WKWebView at 3360×1890 fullscreen (`#app` zoom 2.625):
///   `.win-standby .ws-copy` left  8cqw  → 268.8 design px (expected 102.4)
///   `.win-standby .ws-word` font         → 240 px cap (expected 133.12)
///   hero-lcd `layout.big` top/left       → 737 / 258 (expected 280 / 98)
/// i.e. the Windows standby layer and the big hero word would drift / fall
/// below the viewport in fullscreen on macOS.
///
/// Mac-only fix — upstream files stay untouched: read viz.css + motion.css +
/// hero-lcd.css from the resource dir, append a copy in which every
/// `N cqw/cqh` becomes `calc(Ncqw / var(--vj-mac-z, 1))`, and inject that copy
/// with a WKUserScript at documentEnd (after the originals, so equal-specificity
/// rules win). The Mac shim keeps `--vj-mac-z` equal to `#app.style.zoom`
/// (1 when unzoomed, 2.625 at 3360×1890 fullscreen). With zoom = 1 the formula
/// is identical to the original declaration.
enum VisualMacCQCompat {
    static let cssFiles = ["viz.css", "motion.css", "hero-lcd.css"]
    private static let tokenRegex = try! NSRegularExpression(pattern: #"(-?\d*\.?\d+)(cq[wh])\b"#)

    /// Replace `Ncqw` / `Ncqh` with `calc(Ncqw / var(--vj-mac-z, 1))`.
    static func transform(_ css: String) -> String {
        let range = NSRange(css.startIndex..., in: css)
        return tokenRegex.stringByReplacingMatches(in: css, options: [], range: range,
                                                    withTemplate: "calc($1$2 / var(--vj-mac-z, 1))")
    }

    /// Full JS snippet that appends the corrected stylesheet (nil if no CSS found).
    static func injectionScript(resourceDir: URL) -> String? {
        var combined = ""
        for f in cssFiles {
            let url = resourceDir.appendingPathComponent(f)
            guard let css = try? String(contentsOf: url, encoding: .utf8), !css.isEmpty else { continue }
            combined += "\n/* vj-mac-cq-fix: \(f) — appended by VisualWindowController (WebKit cqw/cqh zoom compensation) */\n"
            combined += transform(css)
        }
        guard !combined.isEmpty else { return nil }
        guard let data = try? JSONSerialization.data(withJSONObject: [combined], options: []),
              let arr = String(data: data, encoding: .utf8), arr.count >= 2 else { return nil }
        let literal = String(arr.dropFirst().dropLast())
        return "(()=>{try{var s=document.getElementById('vj-mac-cq-fix');if(!s){s=document.createElement('style');s.id='vj-mac-cq-fix';(document.head||document.documentElement).appendChild(s);}s.textContent=\(literal);}catch(e){}})();"
    }
}

// MARK: - Controller

public final class VisualWindowController: NSObject, NSWindowDelegate, WKNavigationDelegate {

    // MARK: Public configuration

    /// Optional delegate. Both the delegate and the closures below are invoked when set.
    public weak var delegate: VisualWindowControllerDelegate?
    /// Closure alternative to the delegate: receives every page message (ready/key/error/...).
    public var onMessage: (([String: Any]) -> Void)?
    /// Closure alternative to `visualWindowDidRequestClose`; called after the window closes.
    public var onClose: (() -> Void)?
    /// Closure alternative to `visualWindowDidFail`.
    public var onError: ((String) -> Void)?

    /// The visual window (borderless, resizable). Kept alive across close()/show() cycles.
    public private(set) var window: NSWindow?
    /// The web view, available once show() has run (exposed for advanced diagnostics/snapshotting).
    public private(set) var webView: WKWebView?

    public var isFullScreen: Bool { window?.styleMask.contains(.fullScreen) ?? false }
    /// True while the visual window is on screen **or** in the Dock (miniaturized).
    /// Keeping miniaturized in `isShown` lets AppModel.stopViz() close a minimized window instead of leaking it.
    public var isShown: Bool {
        guard let w = window else { return false }
        return w.isVisible || w.isMiniaturized
    }
    public var isReady: Bool { pageReady }

    /// Directory containing index.html / viz.css / viz.js (resolved on show()).
    public private(set) var resolvedResourceDirectory: URL?

    // MARK: Private state

    private let explicitResourceDirectory: URL?
    private let explicitFrame: NSRect?
    private let explicitReadAccessRoot: URL?
    private let launchQuery: String?

    private var scriptProxy: VisualScriptProxy?
    private var pageReady = false
    private var keyMonitor: Any?
    private var pointerMonitor: Any?
    private var fullScreenTransition = false
    private var pendingCloseAfterFullScreen = false
    private var didNotifyClose = false

    private enum PointerMode { case none, drag, resize(String) }
    private var pointerMode: PointerMode = .none
    private var pointerStart: NSPoint?
    private var windowStartFrame: NSRect?

    /// Latest merged snapshot (top-level merge so incremental update() calls are supported).
    private var mergedSnapshot: [String: Any] = [:]
    private var mergedSnapshotJSON: String?
    private var hasMergedSnapshot = false

    private var lastKeyActionAt: TimeInterval = 0

    // MARK: Init

    /// - Parameters:
    ///   - resourceDirectory: folder holding the Windows visual `index.html`. `nil` → auto-locate
    ///     (bundle Contents/Resources/Visual, executable-adjacent Visual/, repo src/ui/web/viz, …).
    ///   - frame: initial window frame. `nil` → 1280×720 centred on the main screen (clamped to fit).
    ///   - readAccessRoot: root for local file media access (coverPath/bgVideoPath/coverDataUrl…).
    ///     Defaults to the user's home directory; the actual WKWebView read root is the common
    ///     ancestor of this and the resource directory.
    ///   - query: optional URL query for the visual page. `nil` → `VJVISION_VISUAL_QUERY` env, else
    ///     `"demo=0"` (same as the Windows start page `viz/index.html?demo=0`). Pass e.g.
    ///     `"demo=1&track=1&perf=1"` only for visual QA / screenshots.
    public init(resourceDirectory: URL? = nil,
                frame: NSRect? = nil,
                readAccessRoot: URL? = nil,
                query: String? = nil) {
        self.explicitResourceDirectory = resourceDirectory
        self.explicitFrame = frame
        self.explicitReadAccessRoot = readAccessRoot
        var q = query
        if let s = q, s.hasPrefix("?") { q = String(s.dropFirst()) }
        self.launchQuery = (q?.isEmpty ?? true) ? nil : q
        super.init()
    }

    deinit {
        if let m = keyMonitor { NSEvent.removeMonitor(m) }
        if let m = pointerMonitor { NSEvent.removeMonitor(m) }
        webView?.configuration.userContentController.removeScriptMessageHandler(forName: "vjViz")
        webView?.navigationDelegate = nil
        window?.delegate = nil
        window?.orderOut(nil)
    }

    // MARK: Resource discovery

    /// Same start-page query as the Windows WebView2 host (`viz/index.html?demo=0`).
    public static let defaultQuery = "demo=0"

    /// Find the folder that contains the visual `index.html`, trying bundle / executable / cwd / source-relative locations.
    /// In the built app this resolves to `VJVision.app/Contents/Resources/Visual` (source: `src/ui/web/viz`).
    public static func locateResources() -> URL? {
        var candidates: [URL] = []
        let fm = FileManager.default
        if let env = ProcessInfo.processInfo.environment["VJVISION_VISUAL_DIR"], !env.isEmpty {
            candidates.append(URL(fileURLWithPath: env, isDirectory: true))
        }
        if let res = Bundle.main.resourceURL {
            candidates.append(res.appendingPathComponent("Visual", isDirectory: true))
            candidates.append(res.appendingPathComponent("Resources/Visual", isDirectory: true))
        }
        candidates.append(Bundle.main.bundleURL.appendingPathComponent("Contents/Resources/Visual", isDirectory: true))
        let exeURL = URL(fileURLWithPath: CommandLine.arguments.first ?? "", isDirectory: false)
        let exeDir = exeURL.deletingLastPathComponent()
        candidates.append(exeDir.appendingPathComponent("Visual", isDirectory: true))
        candidates.append(exeDir.appendingPathComponent("../Resources/Visual", isDirectory: true))
        candidates.append(exeDir.appendingPathComponent("Resources/Visual", isDirectory: true))
        candidates.append(exeDir.appendingPathComponent("../../Resources/Visual", isDirectory: true))
        let cwd = URL(fileURLWithPath: fm.currentDirectoryPath, isDirectory: true)
        // Parity: the authoritative Windows visual source (dev fallback; the app bundle uses
        // Contents/Resources/Visual copied from src/ui/web/viz by build_macos.sh).
        candidates.append(cwd.appendingPathComponent("src/ui/web/viz", isDirectory: true))
        // Legacy macOS-only visual directory (retired; kept only as a last-resort fallback).
        candidates.append(cwd.appendingPathComponent("macos/Resources/Visual", isDirectory: true))
        candidates.append(cwd.appendingPathComponent("Resources/Visual", isDirectory: true))
        candidates.append(cwd.appendingPathComponent("../Resources/Visual", isDirectory: true))
        candidates.append(cwd.appendingPathComponent("Visual", isDirectory: true))
        // Development convenience: file lives at macos/Sources/Visual/VisualWindowController.swift
        let srcDir = URL(fileURLWithPath: #filePath, isDirectory: false).deletingLastPathComponent()
        candidates.append(srcDir.appendingPathComponent("../../../src/ui/web/viz", isDirectory: true).standardizedFileURL)
        candidates.append(srcDir.appendingPathComponent("../../Resources/Visual", isDirectory: true).standardizedFileURL)
        candidates.append(srcDir.appendingPathComponent("../../../Resources/Visual", isDirectory: true).standardizedFileURL)

        for c in candidates {
            let index = c.appendingPathComponent("index.html").path
            var isDir: ObjCBool = false
            if fm.fileExists(atPath: index, isDirectory: &isDir), !isDir.boolValue {
                return c.standardizedFileURL
            }
        }
        return nil
    }

    private func computeReadAccessRoot(resourceDir: URL) -> URL {
        let base = (explicitReadAccessRoot ?? FileManager.default.homeDirectoryForCurrentUser).standardizedFileURL
        let res = resourceDir.standardizedFileURL
        return VisualWindowController.commonAncestor(base, res) ?? base
    }

    private static func commonAncestor(_ a: URL, _ b: URL) -> URL? {
        let ca = a.standardizedFileURL.pathComponents
        let cb = b.standardizedFileURL.pathComponents
        var out: [String] = []
        var i = 0
        while i < ca.count && i < cb.count && ca[i] == cb[i] {
            out.append(ca[i]); i += 1
        }
        guard !out.isEmpty else { return nil }
        let path = NSString.path(withComponents: out)
        return URL(fileURLWithPath: path.isEmpty ? "/" : path, isDirectory: true)
    }

    // MARK: Public lifecycle

    /// Create (if needed) and show the 1280×720 borderless resizable visual window.
    /// Safe to call repeatedly; after close() it re-shows the existing web view.
    public func show() {
        performOnMain { [weak self] in self?.showOnMain() }
    }

    /// Close the visual window and notify `onClose` / delegate. Does not terminate the app.
    public func close() {
        performOnMain { [weak self] in self?.closeOnMain() }
    }

    /// Toggle real NSWindow fullscreen (the same action as pressing F).
    public func toggleFullScreen() {
        performOnMain { [weak self] in self?.toggleFullScreenOnMain() }
    }

    /// Feed a snapshot (any thread). Top-level keys are merged; keys present overwrite previous ones.
    /// See visual-notes.md for the snapshot schema. Safe to call before the page is ready.
    public func update(_ snapshot: [String: Any]) {
        let box = VisualBox(snapshot)
        performOnMain { [weak self] in self?.enqueueUpdate(box.value) }
    }

    /// Feed a raw JSON snapshot (any thread). Equivalent to update(_:) after parsing.
    public func update(snapshotJSON: String) {
        guard let obj = VisualJSON.parseObject(snapshotJSON) else {
            reportFailure("VisualWindowController.update(snapshotJSON:): malformed JSON object")
            return
        }
        update(obj)
    }

    /// Evaluate a JS expression in the visual page (any thread; completion is delivered on main).
    public func evaluateJavaScript(_ script: String, completion: ((Any?, Error?) -> Void)? = nil) {
        let box = VisualBox(script)
        performOnMain { [weak self] in
            guard let self = self else {
                completion?(nil, NSError(domain: "VJVisionVisual", code: 2,
                                         userInfo: [NSLocalizedDescriptionKey: "VisualWindowController deallocated"]))
                return
            }
            guard let web = self.webView else {
                completion?(nil, NSError(domain: "VJVisionVisual", code: 1,
                                         userInfo: [NSLocalizedDescriptionKey: "visual window not created yet (call show() first)"]))
                return
            }
            web.evaluateJavaScript(box.value) { result, error in
                completion?(result, error)
            }
        }
    }

    /// WKWebView snapshot of the visual page (must be called after show(); on main or any thread).
    public func takeSnapshot(completion: @escaping (NSImage?, Error?) -> Void) {
        performOnMain { [weak self] in
            guard let self = self, let web = self.webView else {
                completion(nil, NSError(domain: "VJVisionVisual", code: 1,
                                        userInfo: [NSLocalizedDescriptionKey: "visual window not created yet"]))
                return
            }
            let cfg = WKSnapshotConfiguration()
            cfg.rect = NSRect(origin: .zero, size: web.bounds.size)
            web.takeSnapshot(with: cfg) { image, error in
                if let image = image {
                    completion(image, nil)
                } else {
                    completion(nil, error ?? NSError(domain: "VJVisionVisual", code: 3,
                                                     userInfo: [NSLocalizedDescriptionKey: "empty snapshot"]))
                }
            }
        }
    }

    // MARK: Main-thread implementations

    private func performOnMain(_ block: @escaping () -> Void) {
        if Thread.isMainThread { block() } else { DispatchQueue.main.async(execute: block) }
    }

    private func showOnMain() {
        if window == nil { buildWindowOnMain() }
        guard let win = window else { return }
        didNotifyClose = false
        pendingCloseAfterFullScreen = false
        if win.isMiniaturized { win.deminiaturize(nil) }
        if !win.isVisible { win.makeKeyAndOrderFront(nil) }
        if #available(macOS 14.0, *) {
            NSApp.activate()
        } else {
            NSApp.activate(ignoringOtherApps: true)
        }
        if let web = webView { win.makeFirstResponder(web) }
        installKeyMonitor()
        sendNativeState()
    }

    private func closeOnMain() {
        guard let win = window else { return }
        if win.styleMask.contains(.fullScreen) || fullScreenTransition {
            if win.styleMask.contains(.fullScreen) {
                pendingCloseAfterFullScreen = true
                if !fullScreenTransition { win.toggleFullScreen(nil) }
            }
            return
        }
        if win.isVisible || win.isMiniaturized {
            win.close() // → windowWillClose → notify close once
        }
    }

    private func toggleFullScreenOnMain() {
        guard let win = window, !fullScreenTransition else { return }
        if win.isMiniaturized { win.deminiaturize(nil) }
        guard win.isVisible else { return }
        win.toggleFullScreen(nil)
    }

    // MARK: Window construction / page loading

    private func computedInitialFrame() -> NSRect {
        if let f = explicitFrame { return f }
        let size = NSSize(width: 1280, height: 720)
        let screen = NSScreen.main ?? NSScreen.screens.first
        let vis = screen?.visibleFrame ?? NSRect(x: 0, y: 0, width: 1440, height: 900)
        var w = min(size.width, vis.width - 40)
        var h = min(size.height, vis.height - 40)
        if w < 600 { w = 600 }
        if h < 360 { h = 360 }
        let x = vis.midX - w / 2
        let y = vis.midY - h / 2
        return NSRect(x: round(x), y: round(y), width: round(w), height: round(h))
    }

    /// Diagnostics for the Mac cq zoom compensation (visible in harness logs / Console).
    private func logMacCQCompat(dir: URL, scriptLength: Int) {
        let has = FileManager.default.fileExists(atPath: dir.appendingPathComponent("viz.css").path)
        if !has { return }
        NSLog("[VJVisionVisual] mac cq zoom compat stylesheet injected (%d chars) from %@", scriptLength, dir.path)
    }

    private func buildWindowOnMain() {
        let initial = computedInitialFrame()
        let win = VisualPanelWindow(contentRect: initial,
                                    styleMask: [.borderless, .resizable, .miniaturizable],
                                    backing: .buffered,
                                    defer: false)
        win.title = "VJVision Visual"
        win.isReleasedWhenClosed = false
        win.isOpaque = true
        win.hasShadow = true
        win.backgroundColor = NSColor(srgbRed: 0.024, green: 0.027, blue: 0.031, alpha: 1)
        win.minSize = NSSize(width: 600, height: 360)
        win.collectionBehavior = [.fullScreenPrimary]
        win.isMovableByWindowBackground = false
        win.hidesOnDeactivate = false
        win.isExcludedFromWindowsMenu = true
        win.acceptsMouseMovedEvents = true
        win.delegate = self

        let config = WKWebViewConfiguration()
        let ucc = WKUserContentController()
        let proxy = VisualScriptProxy(target: self)
        ucc.add(proxy, name: "vjViz")
        // Mac-only host hooks for the unchanged Windows visual page (win-chrome buttons, drag,
        // resize hit zones, HUD, standby-field parity). See VisualMacShim above.
        ucc.addUserScript(WKUserScript(source: VisualMacShim.source,
                                       injectionTime: .atDocumentEnd,
                                       forMainFrameOnly: true))
        // Mac-only cqw/cqh zoom compensation for the Windows standby/motion layers
        // (WebKit resolves container units against the zoomed box; Chromium does not).
        let preDir = explicitResourceDirectory?.standardizedFileURL ?? VisualWindowController.locateResources()
        if let dir = preDir, let cqScript = VisualMacCQCompat.injectionScript(resourceDir: dir) {
            ucc.addUserScript(WKUserScript(source: cqScript,
                                           injectionTime: .atDocumentEnd,
                                           forMainFrameOnly: true))
            logMacCQCompat(dir: dir, scriptLength: cqScript.count)
        }
        self.scriptProxy = proxy
        config.userContentController = ucc
        // Local page only; allow muted/looping background video to start without a click.
        config.mediaTypesRequiringUserActionForPlayback = []
        config.suppressesIncrementalRendering = false
        if #available(macOS 11.0, *) {
            config.defaultWebpagePreferences.allowsContentJavaScript = true
        }

        let web = WKWebView(frame: NSRect(origin: .zero, size: initial.size), configuration: config)
        web.autoresizingMask = [.width, .height]
        web.navigationDelegate = self
        web.allowsBackForwardNavigationGestures = false
        web.allowsMagnification = false
        if #available(macOS 12.0, *) {
            web.underPageBackgroundColor = NSColor(srgbRed: 0.024, green: 0.027, blue: 0.031, alpha: 1)
        }
        win.contentView = web
        win.initialFirstResponder = web

        self.window = win
        self.webView = web
        self.pageReady = false

        loadVisualPage()
    }

    private func loadVisualPage() {
        guard let web = webView else { return }
        let dir = explicitResourceDirectory?.standardizedFileURL ?? VisualWindowController.locateResources()
        resolvedResourceDirectory = dir
        guard let resDir = dir else {
            let msg = "Visual resources not found (expected index.html in Contents/Resources/Visual copied from src/ui/web/viz, or VJVISION_VISUAL_DIR)."
            reportFailure(msg)
            loadErrorPage(message: msg)
            return
        }
        let index = resDir.appendingPathComponent("index.html")
        guard FileManager.default.fileExists(atPath: index.path) else {
            let msg = "Visual index.html missing at \(index.path)"
            reportFailure(msg)
            loadErrorPage(message: msg)
            return
        }
        let accessRoot = computeReadAccessRoot(resourceDir: resDir)
        var target = index
        // Default ?demo=0 mirrors the Windows start page (src/viz/web_viz.cpp:100); the visual is
        // driven by AppModel snapshots from the first frame. `query:` or VJVISION_VISUAL_QUERY override.
        let envQ = ProcessInfo.processInfo.environment["VJVISION_VISUAL_QUERY"]
        let chosen = launchQuery ?? ((envQ?.isEmpty ?? true) ? nil : envQ) ?? VisualWindowController.defaultQuery
        if !chosen.isEmpty {
            var comps = URLComponents(url: index, resolvingAgainstBaseURL: false)
            comps?.query = chosen
            if let u = comps?.url { target = u }
        }
        web.loadFileURL(target, allowingReadAccessTo: accessRoot)
    }

    private func loadErrorPage(message: String) {
        let escaped = message
            .replacingOccurrences(of: "&", with: "&amp;")
            .replacingOccurrences(of: "<", with: "&lt;")
            .replacingOccurrences(of: ">", with: "&gt;")
        let html = """
        <!doctype html><html><head><meta charset="utf-8"><style>
        html,body{margin:0;height:100%;background:#060708;color:#ece6d8;font-family:-apple-system,'PingFang SC',sans-serif;display:flex;align-items:center;justify-content:center}
        .box{max-width:640px;padding:36px 40px;border:1px solid rgba(236,230,216,.22);background:#0b0d0f}
        h1{font-size:22px;margin:0 0 12px;letter-spacing:.06em} .tag{font:600 10px 'SF Mono',Menlo,monospace;letter-spacing:.2em;color:#ff5b2a;margin-bottom:12px}
        p{font-size:13px;line-height:1.7;color:#b9b5a9;margin:8px 0;word-break:break-word} code{color:#7ce0d3;font-family:'SF Mono',Menlo,monospace;font-size:11px}
        </style></head><body><div class="box"><div class="tag">VJVISION // VISUAL ARCHIVE — LOAD ERROR</div>
        <h1>视觉页面未能载入</h1><p>\(escaped)</p>
        <p>请确认 <code>Contents/Resources/Visual/</code> 已随 app 打包（来源 <code>src/ui/web/viz</code>：index.html、viz.css、viz.js、hero-lcd.*、motion.*、win_adapter.js、vendor/）。</p></div></body></html>
        """
        webView?.loadHTMLString(html, baseURL: nil)
    }

    // MARK: Snapshot updates

    private func enqueueUpdate(_ snapshot: [String: Any]) {
        for (k, v) in snapshot { mergedSnapshot[k] = v }
        hasMergedSnapshot = true
        guard let json = VisualJSON.encode(mergedSnapshot) else {
            reportFailure("VisualWindowController.update(): snapshot contains non-JSON-serializable values")
            return
        }
        mergedSnapshotJSON = json
        if pageReady, webView != nil {
            evaluateUpdate(json)
        }
    }

    private func evaluateUpdate(_ json: String) {
        guard let web = webView else { return }
        let js = "window.VJViz && window.VJViz.update(\(json));"
        web.evaluateJavaScript(js) { [weak self] _, error in
            if let error = error {
                self?.reportFailure("Visual JS update failed: \(error.localizedDescription)")
            }
        }
    }

    private func sendNativeState() {
        guard pageReady, let web = webView else { return }
        let fs = window?.styleMask.contains(.fullScreen) ?? false
        let visible = (window?.isVisible ?? false) && !(window?.isMiniaturized ?? false)
        let js = "window.VJViz && window.VJViz.onNativeState && window.VJViz.onNativeState({fullscreen:\(fs ? "true" : "false"), visible:\(visible ? "true" : "false")});"
        web.evaluateJavaScript(js, completionHandler: nil)
    }

    // MARK: Script messages

    fileprivate func didReceiveScriptMessage(_ message: WKScriptMessage) {
        guard message.name == "vjViz" else { return }
        var body: [String: Any]
        if let dict = message.body as? [String: Any] {
            body = dict
        } else if let text = message.body as? String, let parsed = VisualJSON.parseObject(text) {
            body = parsed
        } else {
            body = ["type": "unknown", "raw": String(describing: message.body)]
        }
        let type = body["type"] as? String ?? ""
        switch type {
        case "ready":
            handlePageReady()
        case "key":
            handleKey(body["key"] as? String ?? "")
        case "dragStart":
            beginWindowDrag()
        case "resizeStart":
            beginWindowResize(edge: body["edge"] as? String ?? "se")
        case "window":
            // Mac shim mirrors the Windows win_adapter window actions
            // (toggleFullscreen / exitFullscreen / minimize / close / drag).
            handleWindowAction(body["action"] as? String ?? "")
        case "minimize":
            minimizeOnMain()
        case "close":
            closeOnMain()
        case "error":
            let msg = body["message"] as? String ?? "visual page reported an error"
            let scope = body["scope"] as? String ?? "page"
            let full = "[\(scope)] \(msg)"
            delegate?.visualWindowDidFail(full, from: self)
            onError?(full)
        default:
            break
        }
        delegate?.visualWindowDidReceiveMessage(body, from: self)
        onMessage?(body)
    }

    private func handlePageReady() {
        pageReady = true
        // Re-send the latest merged state (covers late native attachment and page reloads).
        if hasMergedSnapshot, let json = mergedSnapshotJSON { evaluateUpdate(json) }
        sendNativeState()
    }

    private func handleKey(_ raw: String) {
        let k = raw.lowercased()
        let now = ProcessInfo.processInfo.systemUptime
        if k == "f" || k == "fullscreen" || k == "togglefullscreen" {
            if now - lastKeyActionAt < 0.18 { return }
            lastKeyActionAt = now
            toggleFullScreenOnMain()
        } else if k == "escape" || k == "esc" {
            if now - lastKeyActionAt < 0.18 { return }
            lastKeyActionAt = now
            handleEscapeOnMain()
        } else if k == "close" {
            if now - lastKeyActionAt < 0.18 { return }
            lastKeyActionAt = now
            closeOnMain()
        } else if k == "minimize" {
            if now - lastKeyActionAt < 0.18 { return }
            lastKeyActionAt = now
            minimizeOnMain()
        }
    }

    /// Window actions posted by the Mac shim (mirrors Windows `win_adapter.js` → WebViewHost).
    private func handleWindowAction(_ raw: String) {
        switch raw.lowercased() {
        case "togglefullscreen", "fullscreen":
            handleKey("togglefullscreen")
        case "exitfullscreen":
            if let win = window, win.styleMask.contains(.fullScreen), !fullScreenTransition {
                win.toggleFullScreen(nil)
            }
        case "minimize":
            minimizeOnMain()
        case "close":
            closeOnMain()
        case "drag":
            beginWindowDrag()
        default:
            break
        }
    }

    private func minimizeOnMain() {
        guard let win = window, win.isVisible, !win.isMiniaturized else { return }
        removePointerMonitor()
        win.miniaturize(nil)
    }

    private func handleEscapeOnMain() {
        guard let win = window, win.isVisible else { return }
        if win.styleMask.contains(.fullScreen) {
            if !fullScreenTransition { win.toggleFullScreen(nil) }
        } else if fullScreenTransition {
            // in the middle of exiting fullscreen — ignore
        } else {
            closeOnMain()
        }
    }

    // MARK: Keyboard monitor (authoritative F / Esc handling)

    private func installKeyMonitor() {
        guard keyMonitor == nil else { return }
        keyMonitor = NSEvent.addLocalMonitorForEvents(matching: [.keyDown]) { [weak self] event in
            guard let self = self, let win = self.window else { return event }
            let targetsUs = (NSApp.keyWindow === win) || (event.window === win)
            guard targetsUs else { return event }
            let mods = event.modifierFlags.intersection([.command, .control, .option])
            if !mods.isEmpty { return event }
            let key = (event.charactersIgnoringModifiers ?? "").lowercased()
            if key == "f" {
                if !event.isARepeat { self.handleKey("f") }
                return nil
            }
            if event.keyCode == 53 { // Escape
                if !event.isARepeat { self.handleKey("escape") }
                return nil
            }
            return event
        }
    }

    private func removeKeyMonitor() {
        if let m = keyMonitor { NSEvent.removeMonitor(m); keyMonitor = nil }
    }

    // MARK: Native window drag / resize (borderless window)

    private func removePointerMonitor() {
        if let m = pointerMonitor { NSEvent.removeMonitor(m); pointerMonitor = nil }
        pointerMode = .none
        pointerStart = nil
        windowStartFrame = nil
    }

    private func beginWindowDrag() {
        guard let win = window, win.isVisible, !win.styleMask.contains(.fullScreen), !fullScreenTransition else { return }
        removePointerMonitor()
        pointerMode = .drag
        pointerStart = NSEvent.mouseLocation
        windowStartFrame = win.frame
        pointerMonitor = NSEvent.addLocalMonitorForEvents(matching: [.leftMouseDragged, .leftMouseUp]) { [weak self] event in
            guard let self = self, let win = self.window else { return event }
            if event.type == .leftMouseDragged {
                if case .drag = self.pointerMode, let s = self.pointerStart, let f = self.windowStartFrame {
                    let p = NSEvent.mouseLocation
                    win.setFrameOrigin(NSPoint(x: round(f.origin.x + (p.x - s.x)),
                                               y: round(f.origin.y + (p.y - s.y))))
                }
            } else {
                self.removePointerMonitor()
            }
            return event
        }
    }

    private func beginWindowResize(edge: String) {
        guard let win = window, win.isVisible, !win.styleMask.contains(.fullScreen), !fullScreenTransition else { return }
        let allowed: Set<String> = ["n", "s", "e", "w", "ne", "nw", "se", "sw"]
        let e = edge.lowercased()
        guard allowed.contains(e) else { return }
        removePointerMonitor()
        pointerMode = .resize(e)
        pointerStart = NSEvent.mouseLocation
        windowStartFrame = win.frame
        pointerMonitor = NSEvent.addLocalMonitorForEvents(matching: [.leftMouseDragged, .leftMouseUp]) { [weak self] event in
            guard let self = self, let win = self.window else { return event }
            if event.type == .leftMouseDragged {
                if case .resize(let edgeName) = self.pointerMode, let s = self.pointerStart, let f = self.windowStartFrame {
                    let p = NSEvent.mouseLocation
                    let nf = VisualWindowController.resizedFrame(from: f, edge: edgeName,
                                                                  dx: p.x - s.x, dy: p.y - s.y,
                                                                  minSize: win.minSize)
                    win.setFrame(nf, display: true)
                }
            } else {
                self.removePointerMonitor()
            }
            return event
        }
    }

    /// Pure frame math for edge-driven resizing (AppKit screen coordinates: y grows upward).
    /// `dx` / `dy` are screen-space deltas from the drag start; exposed for unit-level verification.
    public static func resizedFrame(from frame: NSRect, edge: String, dx: CGFloat, dy: CGFloat, minSize: NSSize) -> NSRect {
        var r = frame
        let minW = max(200, minSize.width)
        let minH = max(160, minSize.height)
        let e = edge.lowercased()
        if e.contains("e") { r.size.width = max(minW, frame.size.width + dx) }
        if e.contains("w") {
            let nw = max(minW, frame.size.width - dx)
            r.origin.x = frame.origin.x + (frame.size.width - nw)
            r.size.width = nw
        }
        if e.contains("n") { r.size.height = max(minH, frame.size.height + dy) }
        if e.contains("s") {
            let nh = max(minH, frame.size.height - dy)
            r.origin.y = frame.origin.y + (frame.size.height - nh)
            r.size.height = nh
        }
        return r
    }

    // MARK: Failure reporting

    private func reportFailure(_ message: String) {
        let text = message
        performOnMain { [weak self] in
            guard let self = self else { return }
            self.delegate?.visualWindowDidFail(text, from: self)
            self.onError?(text)
        }
    }

    // MARK: NSWindowDelegate

    public func windowWillClose(_ notification: Notification) {
        removeKeyMonitor()
        removePointerMonitor()
        fullScreenTransition = false
        pendingCloseAfterFullScreen = false
        guard !didNotifyClose else { return }
        didNotifyClose = true
        delegate?.visualWindowDidRequestClose(self)
        onClose?()
    }

    public func windowWillEnterFullScreen(_ notification: Notification) {
        fullScreenTransition = true
    }

    public func windowDidEnterFullScreen(_ notification: Notification) {
        fullScreenTransition = false
        pendingCloseAfterFullScreen = false
        sendNativeState()
    }

    public func windowWillExitFullScreen(_ notification: Notification) {
        fullScreenTransition = true
    }

    public func windowDidExitFullScreen(_ notification: Notification) {
        fullScreenTransition = false
        sendNativeState()
        if pendingCloseAfterFullScreen {
            pendingCloseAfterFullScreen = false
            closeOnMain()
        }
    }

    public func windowDidResignKey(_ notification: Notification) {
        removePointerMonitor()
    }

    public func windowDidMiniaturize(_ notification: Notification) {
        removePointerMonitor()
        sendNativeState()
    }

    public func windowDidDeminiaturize(_ notification: Notification) {
        sendNativeState()
    }

    public func windowDidBecomeKey(_ notification: Notification) {
        if let web = webView, let win = window, win.firstResponder !== web {
            // Keep keyboard events flowing to the page (native monitor handles F / Esc regardless).
            win.makeFirstResponder(web)
        }
    }

    // MARK: WKNavigationDelegate

    public func webView(_ webView: WKWebView, didFinish navigation: WKNavigation!) {
        sendNativeState()
    }

    public func webView(_ webView: WKWebView, didFailProvisionalNavigation navigation: WKNavigation!, withError error: Error) {
        handleNavigationFailure(error)
    }

    public func webView(_ webView: WKWebView, didFail navigation: WKNavigation!, withError error: Error) {
        handleNavigationFailure(error)
    }

    public func webViewWebContentProcessDidTerminate(_ webView: WKWebView) {
        reportFailure("Visual web content process terminated — reloading visual page.")
        pageReady = false
        webView.reload()
    }

    private func handleNavigationFailure(_ error: Error) {
        let ns = error as NSError
        if ns.domain == NSURLErrorDomain && ns.code == NSURLErrorCancelled { return }
        let msg = "Visual page navigation failed: \(ns.localizedDescription) (domain=\(ns.domain), code=\(ns.code))"
        reportFailure(msg)
        if !pageReady {
            loadErrorPage(message: msg)
        }
    }
}
