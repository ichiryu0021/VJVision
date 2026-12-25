import AppKit
import WebKit
import ImageIO
import CryptoKit

// ============================================================================
// VJVision 3.0 macOS parity — real WKWebView harness for the authoritative
// Windows visual page (src/ui/web/viz/**) hosted by VisualWindowController.
//
// Built by macos/tests/visual_parity/run.sh; NOT part of the app build.
// Run from the repo root (resource locator dev fallback picks src/ui/web/viz).
//
// Verifies:
//   • new Windows viz ready under WKWebView (no JS errors; demo=0 default)
//   • Mac WKUserScript shim: win-chrome buttons, #winChrome drag, .rz hit zones,
//     HUD (mode/FX/PERF/chrome state/PEAK LCD/BEAT bars), body.is-track,
//     standbyPath stripping
//   • hero-lcd: 20 fixed LCD slots, DJ EXAMPLE SUPREME (18 chars), >20 truncated
//   • motion-v3 + hero-lcd loaded; real 64-bin log snapshot → 48 display bands
//   • mirrored / radial / waterfall via VJViz.update; distinct PNG digests
//   • fullscreen: NSWindow fullscreen, zoom 2.625 @3360×1890, hero local
//     font-size/slot geometry unchanged ("全屏不缩放"), win-chrome hidden
//   • winBtnFull / winBtnMin / winBtnClose; F/Esc; minimize→restore; close→show
//   • dragStart / resizeStart messages; resizedFrame pure math
//   • local background image + overlay; real coverPath; error paths
//
// Screenshots → macos/docs/visual-parity-*.png ; report → visual-parity-report.json
// ============================================================================

let ROOT = URL(fileURLWithPath: #filePath)
    .deletingLastPathComponent()   // visual_parity
    .deletingLastPathComponent()   // tests
    .deletingLastPathComponent()   // macos
    .deletingLastPathComponent()   // repo root
let SRC_VISUAL = ROOT.appendingPathComponent("src/ui/web/viz", isDirectory: true)
let DOCS = ROOT.appendingPathComponent("macos/docs", isDirectory: true)
let TMP = URL(fileURLWithPath: "/tmp/vjvisual-parity", isDirectory: true)

final class HarnessDelegate: NSObject, VisualWindowControllerDelegate {
    var ready = false
    var closedCount = 0
    var errors: [String] = []
    var messages: [[String: Any]] = []
    private var onReady: (() -> Void)?

    func visualWindowDidRequestClose(_ controller: VisualWindowController) {
        closedCount += 1
        log("[harness] delegate: close requested (count=\(closedCount))")
    }
    func visualWindowDidReceiveMessage(_ message: [String: Any], from controller: VisualWindowController) {
        let type = message["type"] as? String ?? "?"
        messages.append(message)
        if type == "ready" {
            ready = true
            log("[harness] delegate: ready")
        } else if type == "error" {
            let scope = message["scope"] as? String ?? "?"
            let msg = message["message"] as? String ?? ""
            log("[harness] delegate: page error [\(scope)] \(msg)")
        } else if type == "key" || type == "dragStart" || type == "resizeStart" || type == "window" {
            log("[harness] delegate: msg \(type) \(message)")
        }
    }
    func visualWindowDidFail(_ error: String, from controller: VisualWindowController) {
        errors.append(error)
        log("[harness] delegate: FAIL \(error)")
    }
    func sawMessage(_ type: String, action: String? = nil) -> Bool {
        for m in messages where (m["type"] as? String) == type {
            if let a = action, (m["action"] as? String) != a { continue }
            return true
        }
        return false
    }
}

// ───────────────────────── logging / checks ─────────────────────────
var checks: [[String: Any]] = []
var failures: [String] = []

func log(_ s: String) { print(s); fflush(stdout) }

@MainActor
func check(_ name: String, _ cond: Bool, _ detail: String = "") {
    let suffix = detail.isEmpty ? "" : " — " + detail
    checks.append(["name": name, "ok": cond, "detail": detail])
    if cond { log("[check] PASS  \(name)\(suffix)") }
    else { failures.append(name); log("[check] FAIL  \(name)\(suffix)") }
}

@MainActor
func delay(_ s: Double) async { try? await Task.sleep(nanoseconds: UInt64(max(0, s) * 1_000_000_000)) }

@MainActor
func waitUntil(_ timeout: Double, _ label: String, _ cond: @escaping () -> Bool) async -> Bool {
    let start = Date()
    while !cond() {
        if Date().timeIntervalSince(start) > timeout {
            log("[harness] TIMEOUT waiting for \(label)")
            return false
        }
        try? await Task.sleep(nanoseconds: 60_000_000)
    }
    return true
}

@MainActor
func evalStr(_ c: VisualWindowController, _ js: String) async -> String {
    await withCheckedContinuation { cont in
        c.evaluateJavaScript(js) { res, err in
            if let err = err { log("[harness] eval error: \(err.localizedDescription)") }
            cont.resume(returning: (res as? String) ?? "")
        }
    }
}

@MainActor
func evalObj(_ c: VisualWindowController, _ js: String) async -> [String: Any]? {
    let out = await evalStr(c, js)
    guard let d = out.data(using: .utf8) else { return nil }
    return (try? JSONSerialization.jsonObject(with: d)) as? [String: Any]
}

@MainActor
func evalState(_ c: VisualWindowController, _ label: String) async -> [String: Any]? {
    let o = await evalObj(c, "JSON.stringify(window.VJViz ? window.VJViz.getState() : null)")
    if let o = o {
        let keys = ["demo", "receivedUpdate", "track", "hasTrack", "title", "artist", "album", "conf",
                    "vizMode", "fxTexture", "performanceMode", "perfResolved", "targetFps",
                    "bgMode", "bgActive", "bgColor", "bgOverlayDepth", "djName",
                    "coverProcedural", "coverLoaded", "nativeFullscreen", "hasBridge",
                    "frames", "peak", "beat", "energy", "binsLen", "titleFontPx",
                    "viewport", "designViewport", "zoom", "status", "statusKind"]
        var parts: [String] = []
        for k in keys { if let v = o[k] { parts.append("\(k)=\(v)") } }
        log("[harness] STATE[\(label)] " + parts.joined(separator: " "))
    } else {
        log("[harness] STATE[\(label)] <nil>")
    }
    return o
}

@MainActor
func evalHero(_ c: VisualWindowController) async -> [String: Any]? {
    await evalObj(c, "JSON.stringify(window.__VJHero ? window.__VJHero.state() : null)")
}

@MainActor
func evalShim(_ c: VisualWindowController) async -> [String: Any]? {
    await evalObj(c, "JSON.stringify(window.__VJMacShim ? window.__VJMacShim.state() : null)")
}

@MainActor
func waitHero(_ c: VisualWindowController, _ timeout: Double, _ label: String,
              _ pred: @escaping ([String: Any]) -> Bool) async -> [String: Any]? {
    let start = Date()
    while Date().timeIntervalSince(start) < timeout {
        if let h = await evalHero(c), pred(h) { return h }
        try? await Task.sleep(nanoseconds: 120_000_000)
    }
    log("[harness] TIMEOUT waiting hero: \(label)")
    return nil
}

func iv(_ s: [String: Any]?, _ k: String) -> Int { (s?[k] as? NSNumber)?.intValue ?? -999 }
func bv(_ s: [String: Any]?, _ k: String) -> Bool { (s?[k] as? NSNumber)?.boolValue ?? false }
func sv(_ s: [String: Any]?, _ k: String) -> String { s?[k] as? String ?? "" }
func dv(_ s: [String: Any]?, _ k: String) -> Double { (s?[k] as? NSNumber)?.doubleValue ?? -999 }
func av(_ s: [String: Any]?, _ k: String) -> [Int] {
    if let a = s?[k] as? [NSNumber] { return a.map { $0.intValue } }
    return []
}
func heroStr(_ h: [String: Any]?, _ k: String) -> String { h?[k] as? String ?? "" }
func heroBool(_ h: [String: Any]?, _ k: String) -> Bool { (h?[k] as? NSNumber)?.boolValue ?? false }

// ───────────────────────── snapshots ─────────────────────────
@discardableResult
func savePNG(_ image: NSImage, to url: URL, maxWidth: CGFloat? = nil) -> (Int, Int, Int, Int) {
    guard let cg = image.cgImage(forProposedRect: nil, context: nil, hints: nil) else { return (0, 0, 0, 0) }
    let rawW = cg.width, rawH = cg.height
    var outCG = cg
    if let mw = maxWidth, CGFloat(cg.width) > mw {
        let scale = mw / CGFloat(cg.width)
        let w = Int(round(CGFloat(cg.width) * scale)), h = Int(round(CGFloat(cg.height) * scale))
        let cs = CGColorSpace(name: CGColorSpace.sRGB)!
        if let ctx = CGContext(data: nil, width: w, height: h, bitsPerComponent: 8, bytesPerRow: w * 4,
                               space: cs, bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue) {
            ctx.interpolationQuality = .high
            ctx.draw(cg, in: CGRect(x: 0, y: 0, width: w, height: h))
            if let s = ctx.makeImage() { outCG = s }
        }
    }
    try? FileManager.default.createDirectory(at: url.deletingLastPathComponent(), withIntermediateDirectories: true)
    guard let dest = CGImageDestinationCreateWithURL(url as CFURL, "public.png" as CFString, 1, nil) else { return (rawW, rawH, 0, 0) }
    CGImageDestinationAddImage(dest, outCG, nil)
    let ok = CGImageDestinationFinalize(dest)
    let mb = ((try? FileManager.default.attributesOfItem(atPath: url.path)[.size] as? NSNumber)?.doubleValue ?? 0) / 1_048_576.0
    log(String(format: "[harness] SNAPSHOT %@ raw=%dx%d out=%dx%d ok=%@ %.2fMB", url.lastPathComponent, rawW, rawH, outCG.width, outCG.height, ok ? "true" : "false", mb))
    return (rawW, rawH, outCG.width, outCG.height)
}

@MainActor
func snap(_ c: VisualWindowController, _ name: String, maxWidth: CGFloat? = nil) async -> String {
    let url = DOCS.appendingPathComponent(name)
    let img: NSImage? = await withCheckedContinuation { cont in
        c.takeSnapshot { i, err in
            if let err = err { log("[harness] SNAPSHOT FAILED \(name): \(err.localizedDescription)") }
            cont.resume(returning: i)
        }
    }
    if let i = img { savePNG(i, to: url, maxWidth: maxWidth) }
    return sha256File(url)
}

func sha256File(_ url: URL) -> String {
    guard let d = try? Data(contentsOf: url) else { return "" }
    return SHA256.hash(data: d).map { String(format: "%02x", $0) }.joined()
}

// ───────────────────────── input helpers ─────────────────────────
@MainActor
func jsClick(_ c: VisualWindowController, _ id: String) async {
    _ = await evalStr(c, "(function(){var e=document.getElementById('\(id)'); if(e){e.click(); return 'clicked';} return 'missing';})()")
}

@MainActor
func jsKey(_ c: VisualWindowController, _ key: String) async {
    _ = await evalStr(c, "window.dispatchEvent(new KeyboardEvent('keydown', { key: '\(key)', bubbles: true, cancelable: true })); true")
}

@MainActor
func postKey(_ win: NSWindow, keyCode: UInt16, chars: String) async -> Bool {
    guard let ev = NSEvent.keyEvent(with: .keyDown, location: .zero, modifierFlags: [],
                                    timestamp: ProcessInfo.processInfo.systemUptime,
                                    windowNumber: win.windowNumber, context: nil,
                                    characters: chars, charactersIgnoringModifiers: chars,
                                    isARepeat: false, keyCode: keyCode) else { return false }
    NSApp.postEvent(ev, atStart: true)
    return true
}

// ───────────────────────── 64-bin log spectrum source (30 Hz–16 kHz) ─────────────────────────
// Mirrors the new Mac engine output required by audio-core(task-5) / Windows
// SpectrumAnalyzer: 64 equal-octave log bands 30 Hz..16 kHz, 0..1.
func logFreq(_ i: Int, _ n: Int = 64) -> Double { 30.0 * pow(16000.0 / 30.0, Double(i) / Double(n - 1)) }

func makeLogBins64(_ t: Double, kick: Double = 0) -> [Double] {
    var b = [Double](repeating: 0, count: 64)
    for i in 0..<64 {
        let logf = log2(logFreq(i) / 30.0) / log2(16000.0 / 30.0)   // 0..1 in log domain
        let low = exp(-pow((logf - 0.08) / 0.14, 2)) * 0.95
        let lowMid = exp(-pow((logf - 0.27) / 0.12, 2)) * 0.62
        let mid = exp(-pow((logf - 0.48) / 0.17, 2)) * 0.46
        let high = exp(-pow((logf - 0.82) / 0.20, 2)) * 0.34
        let ripple = 0.86 + 0.14 * sin(t * 1.7 + Double(i) * 0.42)
        let v = low * (0.62 + 0.5 * kick) + lowMid * ripple + mid * (0.68 + 0.32 * sin(t * 1.1 + Double(i) * 0.3)) + high * (0.72 + 0.28 * cos(t * 2.3 + Double(i) * 0.63))
        b[i] = min(1.0, max(0.015, v))
    }
    return b
}

// ───────────────────────── generated local test media (offline) ─────────────────────────
func writePNG(_ ctx: CGContext, to url: URL) -> Bool {
    guard let img = ctx.makeImage() else { return false }
    guard let dest = CGImageDestinationCreateWithURL(url as CFURL, "public.png" as CFString, 1, nil) else { return false }
    CGImageDestinationAddImage(dest, img, nil)
    return CGImageDestinationFinalize(dest)
}

func makeParityBackground(at url: URL) -> Bool {
    let W = 1600, H = 900
    let cs = CGColorSpace(name: CGColorSpace.sRGB)!
    guard let ctx = CGContext(data: nil, width: W, height: H, bitsPerComponent: 8, bytesPerRow: W * 4, space: cs,
                              bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue) else { return false }
    let base = CGGradient(colorsSpace: cs, colors: [
        CGColor(srgbRed: 0.02, green: 0.05, blue: 0.065, alpha: 1),
        CGColor(srgbRed: 0.03, green: 0.035, blue: 0.04, alpha: 1),
        CGColor(srgbRed: 0.015, green: 0.015, blue: 0.018, alpha: 1)
    ] as CFArray, locations: [0, 0.55, 1])!
    ctx.drawLinearGradient(base, start: CGPoint(x: 0, y: CGFloat(H)), end: CGPoint(x: CGFloat(W), y: 0), options: [])
    ctx.setBlendMode(.screen)
    let warm = CGGradient(colorsSpace: cs, colors: [
        CGColor(srgbRed: 1.0, green: 0.32, blue: 0.14, alpha: 0.85),
        CGColor(srgbRed: 0.65, green: 0.16, blue: 0.07, alpha: 0.32),
        CGColor(srgbRed: 0.2, green: 0.05, blue: 0.02, alpha: 0)
    ] as CFArray, locations: [0, 0.45, 1])!
    ctx.drawRadialGradient(warm, startCenter: CGPoint(x: 1180, y: 540), startRadius: 0, endCenter: CGPoint(x: 1180, y: 540), endRadius: 700, options: [])
    let cool = CGGradient(colorsSpace: cs, colors: [
        CGColor(srgbRed: 0.16, green: 0.74, blue: 0.7, alpha: 0.7),
        CGColor(srgbRed: 0.04, green: 0.25, blue: 0.28, alpha: 0.22),
        CGColor(srgbRed: 0, green: 0.06, blue: 0.08, alpha: 0)
    ] as CFArray, locations: [0, 0.5, 1])!
    ctx.drawRadialGradient(cool, startCenter: CGPoint(x: 240, y: 300), startRadius: 0, endCenter: CGPoint(x: 240, y: 300), endRadius: 600, options: [])
    ctx.setBlendMode(.normal)
    for (i, r) in [170.0, 250.0, 340.0, 430.0, 520.0].enumerated() {
        ctx.setStrokeColor(CGColor(srgbRed: 1.0, green: 0.72, blue: 0.55, alpha: 0.42 - Double(i) * 0.07))
        ctx.setLineWidth(i == 0 ? 3.0 : 1.6)
        ctx.strokeEllipse(in: CGRect(x: 1180 - r, y: 540 - r, width: r * 2, height: r * 2))
    }
    ctx.setStrokeColor(CGColor(srgbRed: 0.49, green: 0.88, blue: 0.83, alpha: 0.68))
    ctx.setLineWidth(3.0)
    ctx.addArc(center: CGPoint(x: 240, y: 300), radius: 220, startAngle: 0.3, endAngle: 2.1, clockwise: false)
    ctx.strokePath()
    ctx.saveGState()
    ctx.translateBy(x: 760, y: 720); ctx.rotate(by: -0.24); ctx.clip(to: CGRect(x: 0, y: 0, width: 900, height: 34))
    ctx.setFillColor(CGColor(srgbRed: 1.0, green: 0.36, blue: 0.16, alpha: 0.55)); ctx.fill(CGRect(x: 0, y: 0, width: 900, height: 34))
    ctx.setFillColor(CGColor(srgbRed: 0.03, green: 0.035, blue: 0.04, alpha: 0.78))
    for x in stride(from: -40, through: 940, by: 40) {
        ctx.beginPath(); ctx.move(to: CGPoint(x: CGFloat(x), y: 0)); ctx.addLine(to: CGPoint(x: CGFloat(x) + 18, y: 0))
        ctx.addLine(to: CGPoint(x: CGFloat(x) + 18 + 34, y: 34)); ctx.addLine(to: CGPoint(x: CGFloat(x) + 34, y: 34)); ctx.closePath(); ctx.fillPath()
    }
    ctx.restoreGState()
    ctx.setStrokeColor(CGColor(srgbRed: 0.93, green: 0.9, blue: 0.84, alpha: 0.06)); ctx.setLineWidth(1)
    for x in stride(from: 0, through: W, by: 80) { ctx.move(to: CGPoint(x: CGFloat(x), y: 0)); ctx.addLine(to: CGPoint(x: CGFloat(x), y: CGFloat(H))) }
    for y in stride(from: 0, through: H, by: 80) { ctx.move(to: CGPoint(x: 0, y: CGFloat(y))); ctx.addLine(to: CGPoint(x: CGFloat(W), y: CGFloat(y))) }
    ctx.strokePath()
    return writePNG(ctx, to: url)
}

func makeParityCover(at url: URL) -> Bool {
    let S = 640
    let cs = CGColorSpace(name: CGColorSpace.sRGB)!
    guard let ctx = CGContext(data: nil, width: S, height: S, bitsPerComponent: 8, bytesPerRow: S * 4, space: cs,
                              bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue) else { return false }
    ctx.setFillColor(CGColor(srgbRed: 0.055, green: 0.06, blue: 0.07, alpha: 1)); ctx.fill(CGRect(x: 0, y: 0, width: S, height: S))
    // hazard band
    ctx.saveGState(); ctx.translateBy(x: 0, y: 120); ctx.rotate(by: -0.22); ctx.clip(to: CGRect(x: -80, y: 0, width: 800, height: 64))
    ctx.setFillColor(CGColor(srgbRed: 1.0, green: 0.36, blue: 0.16, alpha: 0.96)); ctx.fill(CGRect(x: -80, y: 0, width: 800, height: 64))
    ctx.setFillColor(CGColor(srgbRed: 0.05, green: 0.05, blue: 0.06, alpha: 0.9))
    for x in stride(from: -100, through: 820, by: 46) {
        ctx.beginPath(); ctx.move(to: CGPoint(x: CGFloat(x), y: 0)); ctx.addLine(to: CGPoint(x: CGFloat(x) + 22, y: 0))
        ctx.addLine(to: CGPoint(x: CGFloat(x) + 22 + 64, y: 64)); ctx.addLine(to: CGPoint(x: CGFloat(x) + 64, y: 64)); ctx.closePath(); ctx.fillPath()
    }
    ctx.restoreGState()
    // disc / rings
    for (i, r) in [190.0, 225.0, 270.0].enumerated() {
        ctx.setStrokeColor(CGColor(srgbRed: 0.93, green: 0.9, blue: 0.84, alpha: 0.5 - Double(i) * 0.14)); ctx.setLineWidth(2)
        ctx.strokeEllipse(in: CGRect(x: 400 - r, y: 400 - r, width: r * 2, height: r * 2))
    }
    ctx.setFillColor(CGColor(srgbRed: 0.49, green: 0.88, blue: 0.83, alpha: 0.92))
    ctx.fillEllipse(in: CGRect(x: 400 - 120, y: 400 - 120, width: 240, height: 240))
    ctx.setFillColor(CGColor(srgbRed: 0.055, green: 0.06, blue: 0.07, alpha: 0.9))
    ctx.fillEllipse(in: CGRect(x: 400 - 34, y: 400 - 34, width: 68, height: 68))
    ctx.setStrokeColor(CGColor(srgbRed: 0.93, green: 0.9, blue: 0.84, alpha: 0.25)); ctx.setLineWidth(1)
    for k in 0..<36 {
        let a = Double(k) / 36.0 * 2 * Double.pi
        ctx.move(to: CGPoint(x: 400 + cos(a) * 228, y: 400 + sin(a) * 228)); ctx.addLine(to: CGPoint(x: 400 + cos(a) * (k % 3 == 0 ? 250 : 240), y: 400 + sin(a) * (k % 3 == 0 ? 250 : 240)))
    }
    ctx.strokePath()
    // corner marks
    ctx.setStrokeColor(CGColor(srgbRed: 0.93, green: 0.9, blue: 0.84, alpha: 0.6)); ctx.setLineWidth(3)
    for (x, y, dx, dy) in [(28.0, 28.0, 1.0, 1.0), (612.0, 28.0, -1.0, 1.0), (28.0, 612.0, 1.0, -1.0), (612.0, 612.0, -1.0, -1.0)] {
        ctx.move(to: CGPoint(x: x, y: y + 26 * dy)); ctx.addLine(to: CGPoint(x: x, y: y)); ctx.addLine(to: CGPoint(x: x + 26 * dx, y: y)); ctx.strokePath()
    }
    return writePNG(ctx, to: url)
}

// ───────────────────────── controller helpers ─────────────────────────
@MainActor
func startController(_ hd: HarnessDelegate, query: String? = nil, readRoot: URL? = URL(fileURLWithPath: "/", isDirectory: true)) async -> VisualWindowController {
    let c = VisualWindowController(resourceDirectory: nil, frame: nil, readAccessRoot: readRoot, query: query)
    c.delegate = hd
    c.show()
    NSApp.activate(ignoringOtherApps: true)
    if let w = c.window { w.orderFrontRegardless() }
    _ = await waitUntil(12.0, "page ready") { hd.ready }
    await delay(0.35)
    if let w = c.window {
        log("[harness] window occluded=\(!w.occlusionState.contains(.visible)) active=\(NSApp.isActive) key=\(NSApp.keyWindow === w) frame=\(w.frame)")
    }
    return c
}

@MainActor
func closeAndWait(_ c: VisualWindowController, _ hd: HarnessDelegate, _ label: String) async -> Bool {
    let before = hd.closedCount
    c.close()
    let ok = await waitUntil(6.0, "close \(label)") { hd.closedCount > before && !c.isShown }
    check("close \(label)", ok, "closedCount=\(hd.closedCount) isShown=\(c.isShown)")
    return ok
}

var baseSnapshot: [String: Any] {
    [
        "running": true, "hasTrack": false,
        "title": "", "artist": "", "album": "", "coverPath": "", "coverDataUrl": "",
        "conf": 0, "trackId": "parity-000",
        "peak": 0.42, "beat": 0.5, "onset": 0.0,
        "bins": makeLogBins64(0.5),
        "vizMode": 0, "fxTexture": 1, "performanceMode": 1,
        "bgMode": 0, "bgColor": "#07090b", "bgOverlayDepth": 0.5,
        "djName": "DJ EXAMPLE SUPREME",
        "logoSizeStandby": 1.0, "logoSizePlaying": 0.29,
        "standbyPath": "/no/such/visual-parity-standby-logo.png",
        "bgVideoPath": ""
    ]
}

// ───────────────────────── main flow ─────────────────────────
@MainActor
func run() async -> Bool {
    try? FileManager.default.createDirectory(at: TMP, withIntermediateDirectories: true)
    try? FileManager.default.createDirectory(at: DOCS, withIntermediateDirectories: true)

    // local generated media for background / cover (kept in /tmp, never in the repo)
    let bgPath = TMP.appendingPathComponent("parity-bg.png")
    let coverPath = TMP.appendingPathComponent("parity-cover.png")
    let bgOK = makeParityBackground(at: bgPath)
    let coverOK = makeParityCover(at: coverPath)
    check("local generated background PNG", bgOK, bgPath.path)
    check("local generated cover PNG", coverOK, coverPath.path)

    // ══════════════ PHASE 1 — ready / Windows visual loaded / standby + hero + djName ══════════════
    log("")
    log("[harness] ── PHASE 1: Windows viz ready · standby · hero 20 slots · djName ──")
    let hd1 = HarnessDelegate()
    let c1 = await startController(hd1)
    guard let win1 = c1.window else { check("P1: window created", false); return finish() }

    check("P1: ready", hd1.ready)
    let located = c1.resolvedResourceDirectory?.path ?? ""
    check("P1: default locator resolved Windows visual src/ui/web/viz", located.hasSuffix("/src/ui/web/viz"), located)
    let mask = win1.styleMask
    check("P1: borderless window", mask.contains(.borderless))
    check("P1: resizable window", mask.contains(.resizable))
    check("P1: initial frame 1280x720", abs(win1.frame.width - 1280) < 1 && abs(win1.frame.height - 720) < 1, "\(win1.frame)")

    var st = await evalState(c1, "windows-viz-ready")
    check("P1: fresh boot is standby, NOT demo (default ?demo=0)", !bv(st, "demo") && !bv(st, "receivedUpdate") && sv(st, "track") == "standby")
    check("P1: hasBridge (real WKScriptMessageHandler vjViz)", bv(st, "hasBridge"))
    check("P1: default djName VJVISION", sv(st, "djName") == "VJVISION")
    check("P1: default zoom 1x / 1280x720 design", dv(st, "zoom") == 1.0 && av(st, "viewport") == [1280, 720] && av(st, "designViewport") == [1280, 720])
    check("P1: 48 display bands (readBins output)", iv(st, "binsLen") == 48)

    let motionVer = await evalStr(c1, "window.__VJVisionMotion && window.__VJVisionMotion.version || ''")
    check("P1: motion-v3 loaded", motionVer == "motion-v3", motionVer)
    let heroVer = await evalStr(c1, "window.__VJHero && window.__VJHero.version || ''")
    check("P1: hero-lcd loaded", heroVer == "hero-lcd-1", heroVer)
    let pageInfo = await evalObj(c1, "JSON.stringify((function(){var h=document.getElementById('heroLcd');var c=h?h.querySelectorAll('.lcd-cell'):[];var first=c[0];return {cells:c.length,uses:h?h.querySelectorAll('.lcd-cell use').length:0,cellW:first?getComputedStyle(first).width:'',lcdSize:h?getComputedStyle(h).getPropertyValue('--lcd-size'):'',winChrome:getComputedStyle(document.getElementById('winChrome')).display,topbar:getComputedStyle(document.getElementById('topbar')).display,standbyVis:getComputedStyle(document.getElementById('winStandby')).visibility,winChromeState:document.getElementById('winChromeState').textContent,winHudMode:document.getElementById('winHudMode').textContent,winHudFx:document.getElementById('winHudFx').textContent,winHudPerf:document.getElementById('winHudPerf').textContent,peakLcd:document.getElementById('winPeakLcd').textContent,standbyLogoEl:!!document.getElementById('winStandbyLogo')};})())")
    log("[harness] PAGE-READY \(String(describing: pageInfo))")
    check("P1: hero LCD has fixed 20 slots × 57 segments", iv(pageInfo, "cells") == 20 && iv(pageInfo, "uses") == 20 * 57, "cells=\(iv(pageInfo, "cells")) uses=\(iv(pageInfo, "uses"))")
    check("P1: Windows win-chrome visible; legacy Mac topbar hidden", sv(pageInfo, "winChrome") == "flex" && sv(pageInfo, "topbar") == "none")
    check("P1: Windows standby overlay shown", sv(pageInfo, "standbyVis") == "visible")
    check("P1: win chrome state STANDBY", sv(pageInfo, "winChromeState") == "STANDBY")

    var shim = await evalShim(c1)
    log("[harness] SHIM[ready] \(String(describing: shim))")
    check("P1: Mac shim active: native bridge, win-chrome, resize zones, update wrapper", bv(shim, "native") && bv(shim, "winChrome") && sv(shim, "rzDisplay") == "block" && bv(shim, "wrapped") && bv(shim, "hero") && bv(shim, "motion"))

    // screenshot: Windows standby overlay with the big 20-slot hero word (cycles STANDBY ↔ DJ name; accept either settled word)
    if let hs = await waitHero(c1, 5.0, "standby big hero word settled", { heroStr($0, "anchor") == "big" && !heroBool($0, "rolling") && (heroStr($0, "word") == "STANDBY" || heroStr($0, "word") == "VJVISION" || heroStr($0, "word") == "DJ EXAMPLE SUPREME") }) {
        log("[harness] HERO[standby] \(hs)")
        let w = heroStr(hs, "word")
        let r = heroStr(hs, "rendered").trimmingCharacters(in: .whitespaces)
        check("P1: standby big hero word rendered (20-slot grid)", r == w && heroStr(hs, "rendered").count <= 20, "word=\(w) rendered='\(heroStr(hs, "rendered"))'")
        await delay(0.45)
        let dgStandby = await snap(c1, "visual-parity-standby.png", maxWidth: 1280)
        check("P1: standby screenshot written", !dgStandby.isEmpty, String(dgStandby.prefix(16)))
    } else {
        check("P1: standby big hero word settled", false)
    }

    // real snapshot: listening (running, no track), 64 log bins, DJ name, standbyPath must be stripped
    c1.update(baseSnapshot)
    await delay(1.15)
    st = await evalState(c1, "listening-64log")
    check("P1: first snapshot applied (running, no track, listening)", !bv(st, "demo") && bv(st, "receivedUpdate") && bv(st, "hasTrack") == false && sv(st, "track") == "standby")
    check("P1: djName=DJ EXAMPLE SUPREME", sv(st, "djName") == "DJ EXAMPLE SUPREME")
    check("P1: 64 log bins accepted → 48 display bands", iv(st, "binsLen") == 48 && dv(st, "energy") > 0.08, "energy=\(dv(st, "energy"))")
    let binsArr = (st?["bins"] as? [NSNumber])?.map { $0.doubleValue } ?? []
    check("P1: 64→48 log mapping: low band strong, high band present", (binsArr.first ?? 0) > 0.35 && (binsArr.last ?? 0) > 0.03 && (binsArr.first ?? 0) > (binsArr.last ?? 0), "bins[0]=\(binsArr.first ?? -1) bins[47]=\(binsArr.last ?? -1)")
    check("P1: FX/mode/perf applied (matrix/high)", iv(st, "vizMode") == 0 && iv(st, "fxTexture") == 1 && iv(st, "performanceMode") == 1 && iv(st, "perfResolved") == 1)
    shim = await evalShim(c1)
    log("[harness] SHIM[listening] \(String(describing: shim))")
    check("P1: shim HUD reflects settings + state", sv(shim, "hudMode") == "MIRRORED BARS" && sv(shim, "hudFx") == "FX — MATRIX" && sv(shim, "hudPerf") == "PERF HIGH" && sv(shim, "chromeState") == "LISTENING")
    check("P1: shim PEAK LCD + BEAT bars follow snapshot", sv(shim, "peakLcd") == "042" && iv(shim, "beatLit") == 4, "peak=\(sv(shim, "peakLcd")) beatLit=\(iv(shim, "beatLit"))")
    check("P1: body.is-track false while listening", !bv(shim, "isTrack"))
    check("P1: standbyPath stripped by Mac shim → no media error for missing logo", hd1.errors.isEmpty, hd1.errors.joined(separator: " | "))

    // standby DJ name big word: 20-slot hero must roll to DJ EXAMPLE SUPREME (18 chars → slots 0..17)
    if let hs = await waitHero(c1, 17.0, "DJ EXAMPLE SUPREME big hero word", { heroStr($0, "word") == "DJ EXAMPLE SUPREME" && heroStr($0, "anchor") == "big" && !heroBool($0, "rolling") }) {
        log("[harness] HERO[djname-big] \(hs)")
        let tw = ((hs["target"] as? [String: Any])?["targetW"] as? NSNumber)?.doubleValue ?? 0
        check("P1: hero center-anchored small target fixed 20-slot metric (tw=130)", abs(tw - 130) < 0.01, "targetW=\(tw)")
        let rendered = heroStr(hs, "rendered")
        let trimmed = rendered.trimmingCharacters(in: .whitespaces)
        check("P1: hero big word rendered = DJ EXAMPLE SUPREME (20 slots, trailing blanks)", trimmed == "DJ EXAMPLE SUPREME" && rendered.count == 20, "rendered='\(rendered)' len=\(rendered.count)")
        await delay(0.35)
        let dgDj = await snap(c1, "visual-parity-hero-djname.png", maxWidth: 1280)
        check("P1: hero DJ-name screenshot written", !dgDj.isEmpty, String(dgDj.prefix(16)))
        let cells = await evalStr(c1, "String(document.querySelectorAll('#heroLcd .lcd-cell').length)")
        check("P1: still 20 slots while big DJ name displayed", cells == "20", cells)
    } else {
        check("P1: hero big DJ name settled", false)
    }

    // 20-char truncation + sanitisation (viz applySettings: uppercase, A-Z0-9+space, ≤20)
    c1.update(["djName": "DJ EXAMPLE SUPREME EXTRA LONG"])
    await delay(0.45)
    st = await evalState(c1, "djname-over-20")
    let heroOver = await evalHero(c1)
    let expect20 = String("DJ EXAMPLE SUPREME EXTRA LONG".prefix(20))
    check("P1: djName >20 truncated to 20 chars", sv(st, "djName") == expect20 && heroStr(heroOver, "dj") == expect20, "getState='\(sv(st, "djName"))' hero='\(heroStr(heroOver, "dj"))'")
    let cellsOver = await evalStr(c1, "String(document.querySelectorAll('#heroLcd .lcd-cell').length)")
    check("P1: slot grid stays 20 after truncated name", cellsOver == "20", cellsOver)
    c1.update(["djName": "  dj   example supreme!! "])
    await delay(0.45)
    st = await evalState(c1, "djname-sanitised")
    check("P1: djName sanitised → DJ EXAMPLE SUPREME", sv(st, "djName") == "DJ EXAMPLE SUPREME", sv(st, "djName"))
    c1.update(["djName": "DJ EXAMPLE SUPREME"])

    // incremental raw-JSON update + shim HUD meter
    c1.update(snapshotJSON: "{\"peak\":0.73,\"beat\":0.75}")
    await delay(0.3)
    shim = await evalShim(c1)
    check("P1: update(snapshotJSON:) incremental peak/beat → HUD PEAK 073 / 6 beat bars", sv(shim, "peakLcd") == "073" && iv(shim, "beatLit") == 6, "peak=\(sv(shim, "peakLcd")) beatLit=\(iv(shim, "beatLit"))")

    // ══════════════ PHASE 2 — playing: real ticker, motion-v3, hero ON AIR → DJ, 3 modes, bg, fullscreen ══════════════
    log("")
    log("[harness] ── PHASE 2: playing · real 64-bin ticker · hero ON AIR → DJ · 3 modes · bg · fullscreen ──")
    let tickFlag = NSMutableArray(object: NSNumber(value: true))
    var tickBase = makeLogBins64(0)
    let ticker = Task { @MainActor in
        var t = 0.0
        while (tickFlag[0] as? NSNumber)?.boolValue == true {
            t += 0.05
            let phase = (t / 0.49).truncatingRemainder(dividingBy: 1)
            let kick = exp(-phase * 7.5)
            if Int(t * 20) % 10 == 0 { tickBase = makeLogBins64(t, kick: 0) }
            var b = tickBase
            for i in 0..<64 { b[i] = min(1.0, tickBase[i] * (0.84 + 0.22 * kick)) }
            c1.update(["running": true, "hasTrack": true,
                       "title": "Test Track Alpha", "artist": "Test Artist", "album": "Test Album",
                       "conf": 0.973, "trackId": "parity-001",
                       "peak": 0.56 + 0.30 * kick, "beat": 0.12 + 0.88 * kick,
                       "onset": phase < 0.11 ? 1.0 : 0.0, "bins": b])
            try? await Task.sleep(nanoseconds: 50_000_000)
        }
    }
    await delay(0.25)

    // hero: ON AIR small (red) may be visible between roll/flip and the 3s hold → capture if it settles
    if let hs = await waitHero(c1, 6.0, "ON AIR settled small", { heroBool($0, "onAir") && heroStr($0, "anchor") == "small" && heroStr($0, "word") == "ON AIR" && !heroBool($0, "rolling") }) {
        log("[harness] HERO[onair] \(hs)")
        await delay(0.2)
        let dgOnAir = await snap(c1, "visual-parity-hero-onair.png", maxWidth: 1280)
        check("P2: hero ON AIR screenshot written", !dgOnAir.isEmpty, String(dgOnAir.prefix(16)))
    } else {
        log("[harness] hero ON AIR window not captured (timing) — not required")
    }

    // settle: ON AIR (3s hold) → DJ name small in the fixed 20-slot grid
    let heroDJ = await waitHero(c1, 15.0, "DJ name small settled after ON AIR hold", { heroBool($0, "playing") && heroStr($0, "anchor") == "small" && heroStr($0, "word") == "DJ EXAMPLE SUPREME" && !heroBool($0, "rolling") })
    check("P2: hero reaches small DJ EXAMPLE SUPREME after ON AIR hold", heroDJ != nil)
    if let hs = heroDJ { log("[harness] HERO[dj-small] \(hs)") }
    await delay(0.9)

    st = await evalState(c1, "playing")
    check("P2: playing from real 64-bin snapshot", sv(st, "track") == "playing" && bv(st, "hasTrack") && sv(st, "title") == "Test Track Alpha" && sv(st, "artist") == "Test Artist" && sv(st, "album") == "Test Album")
    check("P2: conf readout 0.973", (await evalStr(c1, "document.getElementById('confValue').textContent")) == "0.973")
    check("P2: 64 log bins → 48 display bands with energy", iv(st, "binsLen") == 48 && dv(st, "energy") > 0.08, "energy=\(dv(st, "energy"))")
    check("P2: mode/fx labels reflect settings", (await evalStr(c1, "document.getElementById('modeName').textContent")) == "MIRRORED BARS")
    let entering = await evalStr(c1, "document.getElementById('app').classList.contains('hero-entering') ? 'yes' : 'no'")
    check("P2: hero-entering hold released (motion replayEnter ran)", entering == "no", entering)
    shim = await evalShim(c1)
    check("P2: shim HUD live: LIVE / SIGNAL LOCKED + is-track + beat bars", sv(shim, "chromeState") == "LIVE / SIGNAL LOCKED" && bv(shim, "isTrack") && iv(shim, "beatLit") >= 1, String(describing: shim))
    let vis = await evalObj(c1, "JSON.stringify((function(){var s=document.getElementById('winStandby'),p=document.getElementById('playing');return {standby:getComputedStyle(s).visibility,playing:getComputedStyle(p).visibility};})())")
    check("P2: standby overlay hidden, playing layer visible", sv(vis, "standby") == "hidden" && sv(vis, "playing") == "visible", String(describing: vis))

    // mode mirrored / fx off
    c1.update(["vizMode": 0, "fxTexture": -1])
    await delay(0.8)
    st = await evalState(c1, "mode-mirrored")
    let mName0 = await evalStr(c1, "document.getElementById('modeName').textContent")
    let fx0 = await evalStr(c1, "document.getElementById('fxValue').textContent")
    check("P2: mirrored mode + fx off", iv(st, "vizMode") == 0 && iv(st, "fxTexture") == -1 && mName0 == "MIRRORED BARS" && fx0 == "OFF", "mode=\(mName0) fx=\(fx0)")
    let dg0 = await snap(c1, "visual-parity-playing-mirrored.png", maxWidth: 1280)

    // mode radial / fx raster (2)
    c1.update(["vizMode": 1, "fxTexture": 2])
    await delay(1.1)
    st = await evalState(c1, "mode-radial")
    let mName1 = await evalStr(c1, "document.getElementById('modeName').textContent")
    let fx1 = await evalStr(c1, "document.getElementById('fxValue').textContent")
    check("P2: radial mode + fx raster", iv(st, "vizMode") == 1 && iv(st, "fxTexture") == 2 && mName1 == "RADIAL ARRAY" && fx1 == "RASTER", "mode=\(mName1) fx=\(fx1)")
    let dg1 = await snap(c1, "visual-parity-playing-radial.png", maxWidth: 1280)

    // mode waterfall / fx raster
    c1.update(["vizMode": 2])
    await delay(1.5)
    st = await evalState(c1, "mode-waterfall")
    let mName2 = await evalStr(c1, "document.getElementById('modeName').textContent")
    check("P2: waterfall mode", iv(st, "vizMode") == 2 && mName2 == "WATERFALL", "mode=\(mName2)")
    let dg2 = await snap(c1, "visual-parity-playing-waterfall.png", maxWidth: 1280)
    log("[harness] MODE DIGESTS mirrored=\(dg0.prefix(16)) radial=\(dg1.prefix(16)) waterfall=\(dg2.prefix(16))")
    check("P2: three mode PNG digests distinct", !dg0.isEmpty && dg0 != dg1 && dg1 != dg2 && dg0 != dg2)

    // local background image + overlay + real coverPath
    c1.update(["vizMode": 0, "fxTexture": 0, "bgMode": 1, "bgVideoPath": bgPath.path, "bgOverlayDepth": 0.55,
               "coverPath": coverPath.path, "coverDataUrl": ""])
    await delay(1.8)
    st = await evalState(c1, "bg-media-cover")
    check("P2: local background image active (bgMode=1, bgActive)", iv(st, "bgMode") == 1 && bv(st, "bgActive"))
    let bgDimOp = await evalStr(c1, "document.getElementById('bgDim').style.opacity")
    check("P2: bg overlay depth applied", abs(dv(st, "bgOverlayDepth") - 0.55) < 0.001 && abs((Double(bgDimOp) ?? -1) - 0.55) < 0.005, "bgDim=\(bgDimOp)")
    check("P2: real coverPath loaded (not procedural)", bv(st, "coverLoaded") && !bv(st, "coverProcedural"))
    let bgInfo = await evalObj(c1, "JSON.stringify((function(){var i=document.getElementById('bgImg'),v=document.getElementById('bgVideo');return {hidden:i.hidden,complete:i.complete,nw:i.naturalWidth,nh:i.naturalHeight,src:i.currentSrc.slice(-24),vhidden:v.hidden};})())")
    log("[harness] BG \(String(describing: bgInfo))")
    check("P2: <img> background loaded 1600×900", iv(bgInfo, "nw") == 1600 && iv(bgInfo, "nh") == 900 && !bv(bgInfo, "hidden"))
    let dgBg = await snap(c1, "visual-parity-bg-media.png", maxWidth: 1280)
    check("P2: bg media screenshot written", !dgBg.isEmpty, String(dgBg.prefix(16)))
    // restore default background/cover for the fullscreen shot
    c1.update(["bgMode": 0, "bgVideoPath": "", "coverPath": "", "coverDataUrl": "", "vizMode": 0, "fxTexture": 1])
    await delay(0.9)
    st = await evalState(c1, "bg-off")
    check("P2: bg media disabled again", !bv(st, "bgActive"))

    // ── fullscreen while playing: 3360×1890, zoom 2.625, hero local metrics unchanged ──
    let pre = await evalObj(c1, "JSON.stringify((function(){var h=document.getElementById('heroLcd');var c=h.querySelectorAll('.lcd-cell');var f=c[0];return {zoom:(window.VJViz.getState().zoom),lcdSize:getComputedStyle(h).getPropertyValue('--lcd-size').trim(),cellW:getComputedStyle(f).width,cellH:getComputedStyle(f).height,cells:c.length};})())")
    let preHero = await evalHero(c1)
    let preBig = preHero?["big"] as? [String: Any]
    let preTarget = preHero?["target"] as? [String: Any]
    log("[harness] HERO-PRE-FULLSCREEN \(String(describing: preHero))")
    log("[harness] METRICS-PRE \(String(describing: pre))")

    await jsClick(c1, "winBtnFull")   // Mac shim → {type:'window', action:'toggleFullscreen'}
    let fsOn = await waitUntil(6.0, "enter fullscreen via winBtnFull") { c1.isFullScreen }
    check("P2: winBtnFull enters NSWindow fullscreen", fsOn)
    await delay(1.5)
    let scr = win1.screen ?? NSScreen.main!
    log("[harness] fullscreen frame=\(win1.frame) screen.frame=\(scr.frame) styleMask=\(win1.styleMask.rawValue)")
    check("P2: fullscreen frame covers screen", abs(win1.frame.width - scr.frame.width) < 3 && abs(win1.frame.height - scr.frame.height) < 3)
    st = await evalState(c1, "fullscreen")
    let isFsClass = await evalStr(c1, "document.body.classList.contains('is-fullscreen') ? 'yes' : 'no'")
    check("P2: page notified (nativeFullscreen), is-fullscreen class", bv(st, "nativeFullscreen") && isFsClass == "yes", isFsClass)
    check("P2: large-screen zoom 2.625, design 1280×720", abs(dv(st, "zoom") - 2.625) < 0.02 && av(st, "designViewport") == [1280, 720], "zoom=\(dv(st, "zoom")) design=\(av(st, "designViewport"))")
    let post = await evalObj(c1, "JSON.stringify((function(){var h=document.getElementById('heroLcd');var c=h.querySelectorAll('.lcd-cell');var f=c[0];var w=document.querySelector('.win-standby .ws-word');var cp=document.querySelector('.win-standby .ws-copy');return {zoom:(window.VJViz.getState().zoom),lcdSize:getComputedStyle(h).getPropertyValue('--lcd-size').trim(),cellW:getComputedStyle(f).width,cellH:getComputedStyle(f).height,cells:c.length,cqVar:getComputedStyle(document.documentElement).getPropertyValue('--vj-mac-z').trim(),cqStyle:!!document.getElementById('vj-mac-cq-fix'),wsWordFs:getComputedStyle(w).fontSize,wsCopyLeft:getComputedStyle(cp).left,wsCopyTop:getComputedStyle(cp).top};})())")
    let postHero = await evalHero(c1)
    let postBig = postHero?["big"] as? [String: Any]
    let postTarget = postHero?["target"] as? [String: Any]
    log("[harness] HERO-POST-FULLSCREEN \(String(describing: postHero))")
    log("[harness] METRICS-POST \(String(describing: post))")
    let sameLcd = sv(pre, "lcdSize") == sv(post, "lcdSize") && sv(pre, "lcdSize") == "166.5px"
    let preCW = Double(sv(pre, "cellW").replacingOccurrences(of: "px", with: "")) ?? 0
    let postCW = Double(sv(post, "cellW").replacingOccurrences(of: "px", with: "")) ?? 0
    let preCH = Double(sv(pre, "cellH").replacingOccurrences(of: "px", with: "")) ?? 0
    let postCH = Double(sv(post, "cellH").replacingOccurrences(of: "px", with: "")) ?? 0
    let sameCell = abs(preCW - postCW) < 0.05 && abs(preCH - postCH) < 0.05
    let sameBig = abs(dv(preBig, "w") - dv(postBig, "w")) < 0.6 && abs(dv(preBig, "h") - dv(postBig, "h")) < 0.6 && abs(dv(preBig, "left") - dv(postBig, "left")) < 1.2 && abs(dv(preBig, "top") - dv(postBig, "top")) < 1.2
    let sameTarget = abs(dv(preTarget, "targetW") - dv(postTarget, "targetW")) < 0.01 && abs(dv(preTarget, "scale") - dv(postTarget, "scale")) < 0.0005 && abs(dv(preTarget, "targetH") - dv(postTarget, "targetH")) < 0.05
    func px(_ s: String) -> Double { Double(s.replacingOccurrences(of: "px", with: "")) ?? -999 }
    let cqOK = sv(post, "cqVar") == "2.625" && bv(post, "cqStyle") && abs(px(sv(post, "wsWordFs")) - 133.12) < 0.02 && abs(px(sv(post, "wsCopyLeft")) - 102.4) < 0.02 && abs(px(sv(post, "wsCopyTop")) - 246.96) < 0.02
    check("P2: WebKit cq zoom fix active in fullscreen (--vj-mac-z=2.625, standby layer stays design-sized)", cqOK, "cqVar=\(sv(post, "cqVar")) wordFs=\(sv(post, "wsWordFs")) left=\(sv(post, "wsCopyLeft")) top=\(sv(post, "wsCopyTop"))")
    check("P2: HERO fullscreen no-scale — fixed 20 slots preserved", iv(pre, "cells") == 20 && iv(post, "cells") == 20)
    check("P2: HERO fullscreen no-scale — local --lcd-size stays 166.5px", sameLcd, "pre=\(sv(pre, "lcdSize")) post=\(sv(post, "lcdSize"))")
    check("P2: HERO fullscreen no-scale — cell CSS size unchanged", sameCell, "pre=\(sv(pre, "cellW"))×\(sv(pre, "cellH")) post=\(sv(post, "cellW"))×\(sv(post, "cellH"))")
    check("P2: HERO fullscreen no-scale — big rect/slot metrics unchanged (local px)", sameBig, "pre=\(String(describing: preBig)) post=\(String(describing: postBig))")
    check("P2: HERO fullscreen no-scale — small target tw130 / scale / h unchanged", sameTarget, "pre=\(String(describing: preTarget)) post=\(String(describing: postTarget))")
    let fsUi = await evalObj(c1, "JSON.stringify((function(){var c=document.getElementById('winChrome'),rz=document.querySelector('.rz-layer');var cs=getComputedStyle(c);return {chromeOpacity:cs.opacity,chromePE:cs.pointerEvents,rz:getComputedStyle(rz).display,chromeState:document.getElementById('winChromeState').textContent};})())")
    let fsOp = Double(sv(fsUi, "chromeOpacity")) ?? -1
    let fsPE = sv(fsUi, "chromePE")
    let fsRz = sv(fsUi, "rz")
    check("P2: win-chrome hidden + resize zones hidden in fullscreen", fsOp < 0.03 && fsPE == "none" && fsRz == "none", "opacity=\(fsOp) pe='\(fsPE)' rz='\(fsRz)' raw=\(String(describing: fsUi))")
    let dgFs = await snap(c1, "visual-parity-fullscreen.png", maxWidth: 1600)
    check("P2: fullscreen screenshot written", !dgFs.isEmpty, String(dgFs.prefix(16)))

    // JS Escape exits fullscreen (viz.js keydown → key escape → native), window stays open
    await jsKey(c1, "Escape")
    let fsOff = await waitUntil(6.0, "exit fullscreen via JS Escape") { !c1.isFullScreen }
    check("P2: JS Escape exits fullscreen", fsOff)
    await delay(1.2)
    check("P2: window stays open after fullscreen exit", c1.isShown && hd1.closedCount == 0)
    st = await evalState(c1, "after-fullscreen")
    check("P2: page back to windowed (nativeFullscreen=false, zoom=1)", !bv(st, "nativeFullscreen") && abs(dv(st, "zoom") - 1.0) < 0.001)
    let backHero = await evalHero(c1)
    let backBig = backHero?["big"] as? [String: Any]
    check("P2: hero local geometry restored unchanged after exit", abs(dv(backBig, "w") - dv(preBig, "w")) < 0.6 && heroStr(backHero, "anchor") == "small")
    let chromeBack = await evalStr(c1, "getComputedStyle(document.getElementById('winChrome')).opacity")
    check("P2: win-chrome visible again in windowed mode", (Double(chromeBack) ?? 0) > 0.5, chromeBack)
    check("P2: no page JS/media errors during positive phase", hd1.errors.isEmpty, hd1.errors.joined(separator: " | "))

    tickFlag[0] = NSNumber(value: false)
    await ticker.value
    await closeAndWait(c1, hd1, "c1-parity")

    // ══════════════ PHASE 3 — window chrome: minimize / native F+Esc / close+show / drag / resize ══════════════
    log("")
    log("[harness] ── PHASE 3: win-chrome buttons · native F/Esc · minimize/restore · close/show · drag/resize ──")
    let hd2 = HarnessDelegate()
    let c2 = await startController(hd2)
    guard let win2 = c2.window else { check("P3: window created", false); return finish() }
    c2.update(baseSnapshot)
    await delay(0.8)

    // pure resize math (unchanged from baseline, re-verified)
    let baseF = NSRect(x: 100, y: 100, width: 1280, height: 720)
    let minS = NSSize(width: 600, height: 360)
    let r1 = VisualWindowController.resizedFrame(from: baseF, edge: "se", dx: 100, dy: -80, minSize: minS)
    check("P3: resize math SE", r1 == NSRect(x: 100, y: 20, width: 1380, height: 800), "\(r1)")
    let r2 = VisualWindowController.resizedFrame(from: baseF, edge: "nw", dx: -50, dy: 40, minSize: minS)
    check("P3: resize math NW", r2 == NSRect(x: 50, y: 100, width: 1330, height: 760), "\(r2)")
    let r3 = VisualWindowController.resizedFrame(from: baseF, edge: "se", dx: -2000, dy: 2000, minSize: minS)
    check("P3: resize math min clamp", r3 == NSRect(x: 100, y: 460, width: 600, height: 360), "\(r3)")
    let r4 = VisualWindowController.resizedFrame(from: baseF, edge: "w", dx: 60, dy: 0, minSize: minS)
    check("P3: resize math W shrink", r4 == NSRect(x: 160, y: 100, width: 1220, height: 720), "\(r4)")

    // resize hit zones wired: .rz-se pointerdown → viz.js → resizeStart native message
    let msgsBefore = hd2.messages.count
    _ = await evalStr(c2, "(function(){var e=document.querySelector('.rz-se'); if(!e) return 'missing'; e.dispatchEvent(new PointerEvent('pointerdown',{button:0,bubbles:true,cancelable:true,clientX:1260,clientY:700})); return 'sent';})()")
    let gotResize = await waitUntil(2.0, "resizeStart message") { hd2.sawMessage("resizeStart") }
    check("P3: .rz-se pointerdown → resizeStart message (Mac shim re-enabled .rz-layer)", gotResize, "messages=\(hd2.messages.dropFirst(msgsBefore).map { ($0["type"] as? String ?? "?") + ":" + String(describing: $0["edge"] ?? "") })")
    // drag chrome → dragStart native message
    _ = await evalStr(c2, "(function(){var e=document.querySelector('#winChrome .wc-brand')||document.getElementById('winChrome'); if(!e) return 'missing'; e.dispatchEvent(new PointerEvent('pointerdown',{button:0,bubbles:true,cancelable:true,clientX:160,clientY:20})); return 'sent';})()")
    let gotDrag = await waitUntil(2.0, "dragStart message") { hd2.sawMessage("dragStart") }
    check("P3: #winChrome pointerdown → dragStart message (Mac shim)", gotDrag)
    // double-click chrome → fullscreen toggle
    _ = await evalStr(c2, "(function(){var e=document.querySelector('#winChrome .wc-brand')||document.getElementById('winChrome'); e.dispatchEvent(new MouseEvent('dblclick',{bubbles:true,cancelable:true})); return 'sent';})()")
    let dblFs = await waitUntil(6.0, "dblclick chrome → fullscreen") { c2.isFullScreen }
    check("P3: #winChrome double-click toggles fullscreen", dblFs)
    await delay(0.9)
    await jsKey(c2, "Escape")
    let dblExit = await waitUntil(6.0, "Escape exit after dblclick") { !c2.isFullScreen }
    check("P3: Escape exits fullscreen after dblclick", dblExit)
    await delay(0.9)

    // winBtnMin → minimize; isShown stays true (Dock) ; show() restores
    await jsClick(c2, "winBtnMin")
    let mini = await waitUntil(3.0, "winBtnMin → miniaturized") { win2.isMiniaturized }
    check("P3: winBtnMin minimizes window", mini)
    check("P3: isShown still true while miniaturized (Dock)", c2.isShown && !win2.isVisible, "isShown=\(c2.isShown) isVisible=\(win2.isVisible) isMini=\(win2.isMiniaturized)")
    await delay(0.35)
    c2.show()
    let restored = await waitUntil(4.0, "show() deminiaturize") { !win2.isMiniaturized && win2.isVisible && c2.isShown }
    check("P3: show() restores miniaturized window", restored)
    await delay(0.6)

    // native key monitor: post real NSEvents (F keyCode 3, Esc keyCode 53)
    await postKey(win2, keyCode: 3, chars: "f")
    let nativeF = await waitUntil(3.0, "native F → fullscreen") { c2.isFullScreen }
    if nativeF {
        check("P3: native F key monitor enters fullscreen", true)
        await delay(0.9)
        await postKey(win2, keyCode: 53, chars: "\u{1b}")
        let nativeEsc = await waitUntil(3.0, "native Esc → exit fullscreen") { !c2.isFullScreen }
        check("P3: native Esc key monitor exits fullscreen", nativeEsc)
        await delay(0.8)
    } else {
        log("[harness] synthetic NSEvent did not reach local key monitor — falling back to JS key path for F/Esc")
        await jsKey(c2, "f")
        let jsF = await waitUntil(4.0, "JS f → fullscreen") { c2.isFullScreen }
        check("P3: JS 'f' toggles fullscreen (fallback path)", jsF)
        await delay(0.8)
        await jsKey(c2, "Escape")
        let jsEsc = await waitUntil(5.0, "JS Esc → exit fullscreen") { !c2.isFullScreen }
        check("P3: JS Escape exits fullscreen (fallback path)", jsEsc)
        await delay(0.8)
    }

    // winBtnClose → closes + notifies native; show() re-opens; close while fullscreen works
    let closedBefore = hd2.closedCount
    await jsClick(c2, "winBtnClose")
    let closedByBtn = await waitUntil(4.0, "winBtnClose → closed") { hd2.closedCount > closedBefore && !c2.isShown }
    check("P3: winBtnClose closes window and notifies native", closedByBtn, "closedCount=\(hd2.closedCount)")
    await delay(0.4)
    c2.show()
    let shownAgain = await waitUntil(4.0, "show() after close") { c2.isShown }
    check("P3: show() works after close", shownAgain)
    await delay(0.7)
    st = await evalState(c2, "re-shown")
    let shimStill = await evalStr(c2, "typeof window.__VJMacShim === 'object' ? 'yes' : 'no'")
    check("P3: page still live after re-show (Windows viz + shim intact)", sv(st, "track") == "standby" && iv(st, "binsLen") == 48 && shimStill == "yes", "shim=\(shimStill)")
    // fullscreen then close(): must exit fullscreen and close, not get stuck
    await jsClick(c2, "winBtnFull")
    _ = await waitUntil(6.0, "re-enter fullscreen") { c2.isFullScreen }
    await delay(0.9)
    let cb = hd2.closedCount
    c2.close()
    let closedFs = await waitUntil(6.0, "close while fullscreen") { hd2.closedCount > cb && !c2.isShown }
    check("P3: close() while fullscreen exits fullscreen and closes", closedFs, "closedCount=\(hd2.closedCount) isFullScreen=\(c2.isFullScreen) isShown=\(c2.isShown)")
    await delay(0.5)
    check("P3: no page errors in chrome phase", hd2.errors.isEmpty, hd2.errors.joined(separator: " | "))

    // ══════════════ PHASE 4 — error path ══════════════
    log("")
    log("[harness] ── PHASE 4: missing resource directory error path ──")
    let hd3 = HarnessDelegate()
    let c3 = VisualWindowController(resourceDirectory: URL(fileURLWithPath: "/tmp/vjvisual-parity/__no_such_visual__", isDirectory: true))
    c3.delegate = hd3
    c3.show()
    let gotErr = await waitUntil(4.0, "navigation failure report") { !hd3.errors.isEmpty }
    check("P4: missing resource directory reported via delegate", gotErr, hd3.errors.first ?? "")
    await delay(0.6)
    await closeAndWait(c3, hd3, "c3-error")
    try? FileManager.default.removeItem(at: bgPath)
    try? FileManager.default.removeItem(at: coverPath)

    return finish()
}

@MainActor
func finish() -> Bool {
    let failed = failures
    let report: [String: Any] = [
        "generatedAt": ISO8601DateFormatter().string(from: Date()),
        "host": "macOS WKWebView (VisualWindowController)",
        "visualSource": "src/ui/web/viz (authoritative Windows visual, unchanged)",
        "pageDefaultQuery": VisualWindowController.defaultQuery,
        "checks": checks,
        "passed": checks.filter { ($0["ok"] as? Bool) == true }.count,
        "failed": failed.count,
        "failures": failed
    ]
    if let d = try? JSONSerialization.data(withJSONObject: report, options: [.prettyPrinted, .sortedKeys]) {
        try? d.write(to: DOCS.appendingPathComponent("visual-parity-report.json"))
    }
    log("")
    log("════════════════════════════════════════════")
    if failed.isEmpty { log("[harness] ALL CHECKS PASSED (\(checks.count) checks)") }
    else { log("[harness] CHECKS FAILED (\(failed.count)): \(failed.joined(separator: "; "))") }
    log("════════════════════════════════════════════")
    return failed.isEmpty
}

// ───────────────────────── entry ─────────────────────────
let app = NSApplication.shared
app.setActivationPolicy(.regular)
log("[harness] parity harness · root=\(ROOT.path)")

Task { @MainActor in
    let ok = await run()
    exit(ok ? 0 : 1)
}
NSApp.run()
