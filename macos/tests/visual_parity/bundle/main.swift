import AppKit
import WebKit
import ImageIO

// ============================================================================
// Default-initialiser / app-bundle locator check for the parity visual host.
//
// Built by macos/tests/visual_parity/run.sh into a throw-away bundle layout:
//   /tmp/vjvisual-parity/VJParity.app/Contents/MacOS/VJVision
//   /tmp/vjvisual-parity/VJParity.app/Contents/Resources/Visual  ← copy of src/ui/web/viz
// The binary is launched from the bundle path with cwd=/tmp (NOT the repo), so
// the only way VisualWindowController() can find index.html is the real bundle
// locator (Bundle.main.resourceURL/Visual). Verifies the same no-argument init
// the app's AppModel uses. Nothing under dist/ or the repo is modified.
// ============================================================================

let TMP = URL(fileURLWithPath: "/tmp/vjvisual-parity", isDirectory: true)

final class D: NSObject, VisualWindowControllerDelegate {
    var ready = false
    var closed = 0
    var errors: [String] = []
    func visualWindowDidRequestClose(_ c: VisualWindowController) { closed += 1; print("[bundle] close requested") }
    func visualWindowDidReceiveMessage(_ m: [String: Any], from c: VisualWindowController) {
        let t = m["type"] as? String ?? "?"
        if t == "ready" { ready = true; print("[bundle] ready") }
        if t == "error" { print("[bundle] page error:", m) }
    }
    func visualWindowDidFail(_ e: String, from c: VisualWindowController) { errors.append(e); print("[bundle] FAIL:", e) }
}

func log(_ s: String) { print(s); fflush(stdout) }
func delay(_ s: Double) async { try? await Task.sleep(nanoseconds: UInt64(s * 1e9)) }
func wait(_ t: Double, _ cond: @escaping () -> Bool) async -> Bool {
    let s = Date()
    while !cond() { if Date().timeIntervalSince(s) > t { return false }; try? await Task.sleep(nanoseconds: 70_000_000) }
    return true
}
@MainActor
func ev(_ c: VisualWindowController, _ js: String) async -> String {
    await withCheckedContinuation { cont in c.evaluateJavaScript(js) { r, _ in cont.resume(returning: (r as? String) ?? "") } }
}

@MainActor
func run() async -> Bool {
    var ok = true
    func check(_ name: String, _ cond: Bool, _ detail: String = "") {
        log("[bundle] \(cond ? "PASS" : "FAIL") \(name)\(detail.isEmpty ? "" : " — " + detail)")
        if !cond { ok = false }
    }
    log("[bundle] bundlePath=\(Bundle.main.bundlePath)")
    log("[bundle] resourceURL=\(Bundle.main.resourceURL?.path ?? "nil")")
    let located = VisualWindowController.locateResources()
    log("[bundle] locateResources()=\(located?.path ?? "nil")")
    let expected = Bundle.main.resourceURL?.appendingPathComponent("Visual").standardizedFileURL.path ?? ""
    check("default locator returns Contents/Resources/Visual", located?.path == expected && located?.path.hasSuffix("/Contents/Resources/Visual") == true, located?.path ?? "nil")

    let d = D()
    let c = VisualWindowController()   // ← no arguments: exactly how AppModel creates it
    c.delegate = d
    c.show()
    NSApp.activate(ignoringOtherApps: true)
    if let w = c.window { w.orderFrontRegardless() }

    let gotReady = await wait(12.0) { d.ready }
    check("page ready with default init", gotReady)
    check("resolvedResourceDirectory is bundle Visual", c.resolvedResourceDirectory?.path == expected, c.resolvedResourceDirectory?.path ?? "nil")
    await delay(0.8)

    let stateStr = await ev(c, "JSON.stringify(window.VJViz ? window.VJViz.getState() : null)")
    let state = (try? JSONSerialization.jsonObject(with: Data(stateStr.utf8))) as? [String: Any] ?? [:]
    log("[bundle] STATE \(stateStr.prefix(500))")
    check("default page is ?demo=0 (no demo, standby before first update)",
          (state["demo"] as? NSNumber)?.boolValue == false && (state["track"] as? String) == "standby" && (state["receivedUpdate"] as? NSNumber)?.boolValue == false)
    check("real WKScriptMessageHandler bridge active", (state["hasBridge"] as? NSNumber)?.boolValue == true)
    check("default 1x zoom / 1280×720", (state["zoom"] as? NSNumber)?.doubleValue == 1.0)
    let shimStr = await ev(c, "JSON.stringify(window.__VJMacShim ? window.__VJMacShim.state() : null)")
    log("[bundle] SHIM \(shimStr)")
    let shim = (try? JSONSerialization.jsonObject(with: Data(shimStr.utf8))) as? [String: Any] ?? [:]
    check("Mac shim active inside bundle (native + chrome + resize zones + update wrapper)",
          (shim["native"] as? NSNumber)?.boolValue == true && (shim["winChrome"] as? NSNumber)?.boolValue == true && (shim["rzDisplay"] as? String) == "block" && (shim["wrapped"] as? NSNumber)?.boolValue == true)
    let cells = await ev(c, "String(document.querySelectorAll('#heroLcd .lcd-cell').length)")
    check("hero LCD 20 slots", cells == "20", cells)
    let chrome = await ev(c, "getComputedStyle(document.getElementById('winChrome')).display + '|' + getComputedStyle(document.getElementById('topbar')).display + '|' + document.getElementById('winChromeState').textContent")
    check("Windows win-chrome visible, legacy topbar hidden, state STANDBY", chrome == "flex|none|STANDBY", chrome)

    // one small snapshot for evidence (bundle-standby.png in /tmp)
    let img: NSImage? = await withCheckedContinuation { cont in c.takeSnapshot { i, _ in cont.resume(returning: i) } }
    if let i = img, let cg = i.cgImage(forProposedRect: nil, context: nil, hints: nil) {
        let w = 1280, h = Int(round(1280.0 * CGFloat(cg.height) / CGFloat(cg.width)))
        let cs = CGColorSpace(name: CGColorSpace.sRGB)!
        let ctx = CGContext(data: nil, width: w, height: h, bitsPerComponent: 8, bytesPerRow: w * 4, space: cs, bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue)!
        ctx.interpolationQuality = .high
        ctx.draw(cg, in: CGRect(x: 0, y: 0, width: w, height: h))
        let url = TMP.appendingPathComponent("bundle-standby.png")
        if let dest = CGImageDestinationCreateWithURL(url as CFURL, "public.png" as CFString, 1, nil), let out = ctx.makeImage() {
            CGImageDestinationAddImage(dest, out, nil)
            _ = CGImageDestinationFinalize(dest)
            log("[bundle] SNAPSHOT bundle-standby.png \(w)x\(h) raw=\(cg.width)x\(cg.height)")
        }
    } else {
        check("takeSnapshot works", false)
    }

    let before = d.closed
    c.close()
    let closed = await wait(4.0) { d.closed > before && !c.isShown }
    check("close() notifies delegate", closed)
    check("no page errors", d.errors.isEmpty, d.errors.joined(separator: " | "))
    log("[bundle] RESULT \(ok ? "ALL PASS" : "FAILED")")
    return ok
}

let app = NSApplication.shared
app.setActivationPolicy(.regular)
log("[bundle] cwd=\(FileManager.default.currentDirectoryPath)")
Task { @MainActor in
    let ok = await run()
    exit(ok ? 0 : 1)
}
NSApp.run()
