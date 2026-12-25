import AppKit
import Darwin
import Foundation
import WebKit

/// In-app end-to-end regression run by `macos/tests/run_macos_smoke.sh` through
/// VJVISION_SMOKE_REPORT. It drives the *real* WKWebView console and AppModel
/// (no demo mode), sets preferences through the JS bridge, runs the library
/// indexer, starts an inject-only recognition session, exercises the visual
/// window and toggles ProDJ Link.
@MainActor
final class MacSmokeHarness {
    private let model: AppModel
    private let console: ConsoleWindowController
    private let prefs: Preferences
    private let reportDir: URL
    private let fixturesDir: URL
    private let musicDir: URL

    private var checks: [[String: Any]] = []
    private var failures = 0
    private var screenshotNames: [String] = []
    private var screenshotDigests: [String: String] = [:]
    private let startedAt = Date()

    init(model: AppModel, console: ConsoleWindowController, prefs: Preferences) {
        self.model = model
        self.console = console
        self.prefs = prefs
        let env = ProcessInfo.processInfo.environment
        let defaultReport = FileManager.default.temporaryDirectory.appendingPathComponent("vjvision-smoke-\(getpid())")
        self.reportDir = URL(fileURLWithPath: env["VJVISION_SMOKE_REPORT"] ?? defaultReport.path, isDirectory: true)
        let root = URL(fileURLWithPath: env["VJVISION_REPO_ROOT"] ?? FileManager.default.currentDirectoryPath, isDirectory: true)
        self.fixturesDir = root.appendingPathComponent("macos/tests/fixtures", isDirectory: true)
        self.musicDir = URL(fileURLWithPath: env["VJVISION_SMOKE_MUSIC_DIR"] ?? fixturesDir.appendingPathComponent("music").path, isDirectory: true)
        try? FileManager.default.createDirectory(at: reportDir, withIntermediateDirectories: true)
    }

    func start() {
        Task { @MainActor [weak self] in
            await self?.run()
        }
    }

    func finishIfNeeded() {}

    // MARK: - Result capture

    private func check(_ name: String, _ ok: Bool, _ detail: String = "") {
        checks.append(["name": name, "ok": ok, "detail": detail])
        if !ok { failures += 1 }
        let line = "[SMOKE] \(ok ? "PASS" : "FAIL") \(name)\(detail.isEmpty ? "" : " — \(detail)")"
        print(line)
        fflush(stdout)
    }

    private func info(_ label: String, _ detail: String) {
        print("[SMOKE] INFO \(label) — \(detail)")
        fflush(stdout)
    }

    private func waitUntil(_ timeout: TimeInterval, _ condition: @escaping @MainActor () -> Bool) async -> Bool {
        let deadline = Date().addingTimeInterval(timeout)
        while Date() < deadline {
            if condition() { return true }
            try? await Task.sleep(nanoseconds: 50_000_000)
        }
        return condition()
    }

    private func sleep(_ seconds: TimeInterval) async {
        try? await Task.sleep(nanoseconds: UInt64(max(0, seconds) * 1_000_000_000))
    }

    // MARK: - JS bridge helpers

    private func js(_ script: String) async throws -> Any? {
        try await withCheckedThrowingContinuation { (continuation: CheckedContinuation<Any?, Error>) in
            console.evaluateJavaScript(script) { value, error in
                if let error {
                    continuation.resume(throwing: error)
                } else {
                    continuation.resume(returning: value)
                }
            }
        }
    }

    private func jsString(_ script: String) async throws -> String {
        if let value = try await js(script) as? String { return value }
        return ""
    }

    private func evalWeb(_ webView: WKWebView, _ script: String) async throws -> Any? {
        try await withCheckedThrowingContinuation { (continuation: CheckedContinuation<Any?, Error>) in
            webView.evaluateJavaScript(script) { value, error in
                if let error { continuation.resume(throwing: error) }
                else { continuation.resume(returning: value) }
            }
        }
    }

    private func jsJSON(_ script: String) async throws -> [String: Any] {
        let raw = try await js(script)
        guard let text = raw as? String, let data = text.data(using: .utf8),
              let obj = try JSONSerialization.jsonObject(with: data) as? [String: Any] else { return [:] }
        return obj
    }

    private func postConsole(_ message: [String: Any]) async {
        guard let data = try? JSONSerialization.data(withJSONObject: message, options: []),
              let json = String(data: data, encoding: .utf8) else { return }
        _ = try? await js("window.chrome.webview.postMessage(\(json)); true;")
    }

    // MARK: - Screenshots

    private func snapshotPNG(_ webView: WKWebView, name: String) async {
        let configuration = WKSnapshotConfiguration()
        configuration.rect = webView.bounds
        configuration.afterScreenUpdates = true
        let image: NSImage? = await withCheckedContinuation { (continuation: CheckedContinuation<NSImage?, Never>) in
            webView.takeSnapshot(with: configuration) { image, error in
                if let error { print("[SMOKE] snapshot error \(name): \(error.localizedDescription)") }
                continuation.resume(returning: image)
            }
        }
        guard let image, let tiff = image.tiffRepresentation,
              let bitmap = NSBitmapImageRep(data: tiff),
              let png = bitmap.representation(using: .png, properties: [:]) else {
            check("screenshot:\(name)", false, "WKWebView.takeSnapshot returned no image")
            return
        }
        let url = reportDir.appendingPathComponent(name)
        do {
            try png.write(to: url, options: .atomic)
            screenshotNames.append(name)
            screenshotDigests[name] = String(png.hashValue)
            check("screenshot:\(name)", png.count > 5000, "\(png.count) bytes, \(Int(image.size.width))x\(Int(image.size.height))")
        } catch {
            check("screenshot:\(name)", false, error.localizedDescription)
        }
    }

    private func firstWebView(in view: NSView?) -> WKWebView? {
        guard let view else { return nil }
        if let web = view as? WKWebView { return web }
        for sub in view.subviews {
            if let found = firstWebView(in: sub) { return found }
        }
        return nil
    }

    // MARK: - Engine snapshot helpers

    private func engineVizSnapshot() -> [String: Any] {
        guard let engine = model.engine, let raw = vj_engine_viz_snapshot_json(engine) else { return [:] }
        defer { vj_engine_free_string(raw) }
        guard let data = String(cString: raw).data(using: .utf8),
              let obj = try? JSONSerialization.jsonObject(with: data) as? [String: Any] else { return [:] }
        return obj
    }

    private func prefsOnDisk() -> [String: Any] {
        guard let data = try? Data(contentsOf: prefs.prefsURL),
              let obj = try? JSONSerialization.jsonObject(with: data) as? [String: Any] else { return [:] }
        return obj
    }

    // MARK: - WAV (16-bit PCM) for injected recognition

    private struct Wav16 {
        var samples: [Int16]
        var sampleRate: Int
        var channels: Int
    }

    private static func loadWav16(_ url: URL) -> Wav16? {
        guard let data = try? Data(contentsOf: url), data.count > 44,
              data.prefix(4) == Data("RIFF".utf8), data.dropFirst(8).prefix(4) == Data("WAVE".utf8) else { return nil }
        var pos = 12
        var channels = 0, rate = 0, bits = 0, format = 0
        var pcm: [Int16] = []
        while pos + 8 <= data.count {
            let id = data[pos..<pos+4]
            let size = Int(data[pos+4..<pos+8].withUnsafeBytes { $0.loadUnaligned(as: UInt32.self) })
            let body = pos + 8
            if id == Data("fmt ".utf8), body + 16 <= data.count {
                format = Int(data[body..<body+2].withUnsafeBytes { $0.loadUnaligned(as: UInt16.self) })
                channels = Int(data[body+2..<body+4].withUnsafeBytes { $0.loadUnaligned(as: UInt16.self) })
                rate = Int(data[body+4..<body+8].withUnsafeBytes { $0.loadUnaligned(as: UInt32.self) })
                bits = Int(data[body+14..<body+16].withUnsafeBytes { $0.loadUnaligned(as: UInt16.self) })
            } else if id == Data("data".utf8), body <= data.count {
                let end = min(data.count, body + size)
                let chunk = data[body..<end]
                let count = chunk.count / 2
                pcm = chunk.withUnsafeBytes { raw in
                    let ptr = raw.bindMemory(to: Int16.self)
                    return Array(ptr.prefix(count))
                }
                if pcm.count > 0 { break }
            }
            pos = body + size + (size & 1)
        }
        guard format == 1, bits == 16, channels > 0, rate > 0, !pcm.isEmpty else { return nil }
        return Wav16(samples: pcm, sampleRate: rate, channels: channels)
    }

    private func injectForRecognition(_ wav: Wav16) async -> (frames: Int, accepted: Int) {
        guard let engine = model.engine else { return (0, 0) }
        let framesPerChunk = max(wav.channels * 2205, wav.channels) // ~50 ms of audio
        let chunks = wav.samples.count / wav.channels / (framesPerChunk / wav.channels)
        _ = chunks
        var offset = 0
        var acceptedFrames = 0
        var totalInputFrames = 0
        while offset < wav.samples.count {
            if !model.isConsoleReady { break }
            let end = min(wav.samples.count, offset + framesPerChunk)
            let count = end - offset
            let frames = count / wav.channels
            let accepted: Int = wav.samples[offset..<end].withUnsafeBufferPointer { buf in
                vj_engine_inject_pcm_s16(engine, buf.baseAddress, frames, Int32(wav.channels), Int32(wav.sampleRate))
            }
            acceptedFrames += accepted
            totalInputFrames += frames
            offset = end
            try? await Task.sleep(nanoseconds: 35_000_000)
            if accepted == 0 && totalInputFrames > 1000 { break }
        }
        // Let the last window be analysed by a few worker ticks.
        await sleep(0.8)
        return (totalInputFrames, acceptedFrames)
    }

    // MARK: - Main script

    private func run() async {
        print("[SMOKE] starting in \(reportDir.path)")
        fflush(stdout)

        // 1. Wait for the console's real ready -> init -> rendered path.
        let becameReady = await waitUntil(15) { self.model.isConsoleReady }
        check("console.ready_to_init", becameReady, "ConsoleController sent ready; AppModel replied init")
        guard becameReady else { await finish(); return }
        await sleep(0.7)

        do {
            let first = try await jsJSON("""
            JSON.stringify({
              title: document.title,
              lang: document.documentElement.lang,
              page: document.documentElement.dataset.page,
              activePage: document.querySelector('.page.is-active')?.dataset.page || '',
              navCount: document.querySelectorAll('[data-nav]').length,
              navLabels: Array.from(document.querySelectorAll('[data-nav]')).map(n => n.innerText.replace(/\\s+/g,' ').trim()),
              overviewTitle: document.querySelector('#pageTitle')?.textContent || '',
              nowPlaying: !!document.querySelector('#nowPlayingPanel'),
              linkButton: !!document.querySelector('#overviewLinkToggle'),
              hasTongli: !!document.querySelector('.lcd'),
              updateRail: !!document.querySelector('#updateOpen'),
              updateLayer: !!document.querySelector('#updateLayer'),
              updateApply: !!document.querySelector('#updApply'),
              djInput: !!document.querySelector('#djNameInput'),
              djMax: document.querySelector('#djNameInput')?.getAttribute('maxlength') || '',
              bodyTextLength: document.body.innerText.length,
              readyState: document.readyState
            })
            """)
            check("console.initial_render", first["readyState"] as? String == "complete" && (first["bodyTextLength"] as? NSNumber)?.intValue ?? 0 > 500, "\(first)")
            check("console.nav_count_5", (first["navCount"] as? NSNumber)?.intValue == 5, "\(first["navLabels"] ?? "")")
            check("console.default_page_overview", (first["activePage"] as? String) == "overview" && (first["page"] as? String) == "overview", "")
            check("console.now_playing_and_listen_button", (first["nowPlaying"] as? Bool) == true && (first["linkButton"] as? Bool) == true, "")
            check("console.tongli_lcd_rendered", (first["hasTongli"] as? Bool) == true, "")
            check("console.update_ui_present", (first["updateRail"] as? Bool) == true && (first["updateLayer"] as? Bool) == true && (first["updateApply"] as? Bool) == true, "rail/layer/apply")
            check("console.dj_name_input_max20", (first["djInput"] as? Bool) == true && (first["djMax"] as? String) == "20", "max=\(first["djMax"] ?? "")")
            let initUpdate = (model.stateSnapshot()["update"] as? [String: Any]) ?? [:]
            check("state.update_snapshot_shape", initUpdate["current"] as? String == "3.0.0" && initUpdate["source"] != nil && initUpdate["installed"] != nil && initUpdate["status"] != nil, "\(initUpdate["status"] ?? "?") installed=\(initUpdate["installed"] ?? "?")")
            await snapshotPNG(console.webView, name: "macos-console-overview.png")

            // New UPDATE rail/modal: the real shared page must open the modal
            // and route its buttons through the shim/AppModel (updateCheck is
            // observable as a state push; updateOpenPage/updateApply are covered
            // by the update tests through the same native switch).
            _ = try? await js("document.querySelector('#updateOpen').click(); true;")
            await sleep(0.3)
            let updModal = try await jsJSON("JSON.stringify({hidden: document.querySelector('#updateLayer')?.hidden, status: document.querySelector('#updStatus')?.textContent || '', rail: document.querySelector('#railUpdate')?.textContent || '', mode: document.querySelector('#updMode')?.textContent || ''})")
            check("console.update_modal_opens", (updModal["hidden"] as? Bool) == false, "\(updModal)")
            await snapshotPNG(console.webView, name: "macos-console-update-modal.png")
            _ = try? await js("document.querySelector('#updateLayer [data-update-close]')?.click(); true;")
            await sleep(0.2)
            let modalClosed = (try? await jsString("document.querySelector('#updateLayer')?.hidden ? '1' : '0'")) ?? "0"
            check("console.update_modal_closes", modalClosed == "1", "")

            // Real GitHub Releases check (the app's default feed, no mock env):
            // latest stable v3.0.0 == local 3.0.0 must settle as upToDate even
            // though the release has no macOS asset yet. This also verifies the
            // update state push and manual-check flag in the shared modal.
            let updateSettled = await waitUntil(20) {
                let u = self.model.stateSnapshot()["update"] as? [String: Any] ?? [:]
                let st = (u["status"] as? String) ?? ""
                return st == "upToDate" || st == "error"
            }
            let updateState = (model.stateSnapshot()["update"] as? [String: Any]) ?? [:]
            let updateStatus = (updateState["status"] as? String) ?? ""
            let updateLatest = (updateState["latest"] as? String) ?? ""
            let updateCurrent = (updateState["current"] as? String) ?? ""
            let updateManual = (updateState["manual"] as? Bool) ?? false
            check("update.real_github_check_up_to_date", updateSettled && updateStatus == "upToDate" && updateLatest == "3.0.0" && updateCurrent == "3.0.0", "status=\(updateStatus) current=\(updateCurrent) latest=\(updateLatest) manual=\(updateManual) error=\(updateState["error"] ?? "")")
            if updateStatus == "upToDate" {
                _ = try? await js("document.querySelector('#updateOpen').click(); true;")
                await sleep(0.3)
                let upText = (try? await jsString("document.querySelector('#updStatus')?.textContent || ''")) ?? ""
                let upRail = (try? await jsString("document.querySelector('#railUpdate')?.textContent || ''")) ?? ""
                check("console.update_modal_uptodate", upText.contains("已是最新") && upRail == "OK", "status=\(upText) rail=\(upRail)")
                await snapshotPNG(console.webView, name: "macos-console-update-uptodate.png")
                _ = try? await js("document.querySelector('#updateLayer [data-update-close]')?.click(); true;")
                await sleep(0.2)
            }

            // 2. Page navigation (all five pages, order + DOM state).
            let expectedPages = ["archive", "visual", "decode", "players", "overview"]
            for page in expectedPages {
                _ = try? await js("document.querySelector('[data-nav=\"\(page)\"]').click(); true;")
                await sleep(0.18)
                let now = try await jsJSON("JSON.stringify({active:document.querySelector('.page.is-active')?.dataset.page || '', root:document.documentElement.dataset.page || '', title:document.querySelector('#pageTitle')?.textContent || ''})")
                check("console.nav.\(page)", (now["active"] as? String) == page && (now["root"] as? String) == page, "\(now)")
                if page == "archive" { await snapshotPNG(console.webView, name: "macos-console-archive-empty.png") }
                if page == "visual" { await snapshotPNG(console.webView, name: "macos-console-visual-settings.png") }
                if page == "players" { await snapshotPNG(console.webView, name: "macos-console-prolink-idle.png") }
            }

            // 3. Language preference through the original JS bridge, persisted to disk, then restored.
            await postConsole(["type": "setPrefs", "patch": ["language": "en"]])
            let langBecameEn = await waitUntil(3) { self.model.prefs.language == "en" }
            await sleep(0.25)
            let langJS = try await jsString("document.documentElement.lang")
            let langDisk = (prefsOnDisk()["language"] as? String) ?? ""
            check("prefs.set_language_persisted", langBecameEn && langJS == "en" && langDisk == "en", "model=\(model.prefs.language) js=\(langJS) disk=\(langDisk)")
            await postConsole(["type": "setPrefs", "patch": ["language": "zh"]])
            _ = await waitUntil(2) { self.model.prefs.language == "zh" }
            await sleep(0.2)

            // 3b. djName through the shared UI input (update event -> debounce ->
            // setPrefs): 18-char DJ EXAMPLE SUPREME saves exactly; 26 chars is
            // cleaned to MAX_DJ=20; prefs JSON persists it for the visual hero.
            _ = try? await js("(() => { const el = document.querySelector('#djNameInput'); el.value = 'dj example supreme'; el.dispatchEvent(new Event('input', {bubbles:true})); el.dispatchEvent(new Event('blur', {bubbles:true})); return true; })()")
            let djSaved = await waitUntil(2) { self.model.prefs.djName == "DJ EXAMPLE SUPREME" }
            await sleep(0.25)
            let djDisk = (prefsOnDisk()["djName"] as? String) ?? ""
            let djState = (model.stateSnapshot()["prefs"] as? [String: Any])?["djName"] as? String ?? ""
            check("prefs.dj_name_ui_persisted", djSaved && djDisk == "DJ EXAMPLE SUPREME" && djState == "DJ EXAMPLE SUPREME", "model=\(model.prefs.djName) disk=\(djDisk) state=\(djState)")
            _ = try? await js("(() => { const el = document.querySelector('#djNameInput'); el.value = 'abcdefghijklmnopqrstuvwxyz'; el.dispatchEvent(new Event('input', {bubbles:true})); return true; })()")
            let djClipped = await waitUntil(2) { self.model.prefs.djName == "ABCDEFGHIJKLMNOPQRST" }
            let djClipVal = (try? await jsString("document.querySelector('#djNameInput')?.value || ''")) ?? ""
            await sleep(0.2)
            check("prefs.dj_name_max20", djClipped && djClipVal == "ABCDEFGHIJKLMNOPQRST" && ((prefsOnDisk()["djName"] as? String) ?? "") == "ABCDEFGHIJKLMNOPQRST", "value=\(djClipVal) model=\(model.prefs.djName)")
            _ = try? await js("(() => { const el = document.querySelector('#djNameInput'); el.value = 'DJ EXAMPLE SUPREME'; el.dispatchEvent(new Event('input', {bubbles:true})); el.dispatchEvent(new Event('blur', {bubbles:true})); return true; })()")
            _ = await waitUntil(2) { self.model.prefs.djName == "DJ EXAMPLE SUPREME" }
            await sleep(0.2)

            // 4. Library analysis: set musicDir via bridge → click analyze → wait for ok=2.
            let mp = musicDir.path
            await postConsole(["type": "setPrefs", "patch": ["musicDir": mp]])
            _ = await waitUntil(3) { self.model.prefs.musicDir == mp }
            _ = try? await js("document.querySelector('[data-nav=\"archive\"]').click(); true;")
            await postConsole(["type": "analyze"])
            let sawIndexStart = await waitUntil(4) {
                let s = self.model.stateSnapshot()
                return (s["indexing"] as? Bool) == true || s["indexResult"] != nil
            }
            let indexFinished = await waitUntil(40) {
                let s = self.model.stateSnapshot()
                return !((s["indexing"] as? Bool) ?? false) && !(s["indexResult"] is NSNull) && s["indexResult"] != nil
            }
            let stateAfterIndex = model.stateSnapshot()
            let result = stateAfterIndex["indexResult"] as? [String: Any] ?? [:]
            let okCount = (result["ok"] as? NSNumber)?.intValue ?? -1
            let failedCount = (result["failed"] as? NSNumber)?.intValue ?? -1
            let count = (stateAfterIndex["songCount"] as? NSNumber)?.intValue ?? -1
            let sqliteExists = FileManager.default.fileExists(atPath: prefs.dbPath)
            check("index.started", sawIndexStart, "busy or result observed")
            check("index.finished_ok2", indexFinished && okCount == 2 && failedCount == 0 && count == 2 && sqliteExists, "ok=\(okCount) failed=\(failedCount) songCount=\(count) db=\(sqliteExists) \(result)")
            await sleep(0.4)
            let archiveUI = try await jsJSON("JSON.stringify({tagDb:document.querySelector('#tagDb')?.textContent || '', count:document.querySelector('[data-song-count]')?.textContent || '', detail:document.querySelector('[data-index-detail]')?.textContent || '', status:document.querySelector('[data-index-status]')?.textContent || ''})")
            check("index.ui_reflects_result", ((archiveUI["tagDb"] as? String) ?? "").contains("2"), "\(archiveUI)")
            await snapshotPNG(console.webView, name: "macos-console-archive-indexed.png")

            // 5. Recognition session: inject-only avoids a microphone TCC prompt
            // while exercising the same capture ring, spectrum, fingerprints,
            // ChargeBar engine and visual snapshot path.
            let sessAccepted = model.beginInjectedSession(dbPath: prefs.dbPath, deviceId: nil)
            check("session.inject_only_started", sessAccepted, "normal microphone path is described in docs/audio-notes.md")
            if sessAccepted {
                let visualShown = await waitUntil(3) { self.model.smokeVisualController?.isShown == true }
                check("visual.window_shown", visualShown, "")
                _ = await waitUntil(2) { self.engineVizSnapshot()["running"] as? Bool == true }

                if let query = Self.loadWav16(fixturesDir.appendingPathComponent("query_anchor_12s.wav")) {
                    let injected = await injectForRecognition(query)
                    info("inject", "input frames=\(injected.frames) accepted=\(injected.accepted)")
                    check("session.injected_pcm", injected.accepted > 0, "accepted=\(injected.accepted)/\(injected.frames) frames")
                } else {
                    check("session.injected_pcm", false, "could not load query_anchor_12s.wav")
                }

                let matched = await waitUntil(20) {
                    let s = self.engineVizSnapshot()
                    return (s["hasTrack"] as? Bool) == true
                }
                let vs = engineVizSnapshot()
                let matchedTitle = (vs["title"] as? String) ?? ""
                let matchedSong = (vs["songName"] as? String) ?? ""
                let peak = (vs["peak"] as? NSNumber)?.doubleValue ?? 0
                let bins = (vs["bins"] as? [NSNumber])?.count ?? 0
                let matchedArtist = (vs["artist"] as? String) ?? ""
                let coverPath = (vs["coverPath"] as? String) ?? ""
                let coverExists = !coverPath.isEmpty && FileManager.default.fileExists(atPath: coverPath)
                check("recognition.injected_match", matched, "hasTrack=\(vs["hasTrack"] ?? false) title=\(matchedTitle) song=\(matchedSong) event=\(vs["event"] ?? "")")
                check("recognition.tagged_metadata_cover", matchedTitle == "Test Track Alpha" && matchedArtist == "Test Artist" && coverExists, "title=\(matchedTitle) artist=\(matchedArtist) cover=\(coverPath)")
                check("visual.snapshot_has_48_bins_and_peak", bins == 48 && peak >= 0, "bins=\(bins) peak=\(peak) conf=\(vs["conf"] ?? "-")")

                if let vc = model.smokeVisualController, let vw = vc.window,
                   let wv = firstWebView(in: vw.contentView) ?? (vw.contentView as? WKWebView) {
                    let visualAPI = (try? await evalWeb(wv, "JSON.stringify({api:!!(window.VJViz && typeof window.VJViz.update === 'function'), w:innerWidth, h:innerHeight, title:document.title, mode:(window.VJViz && window.VJViz.getState) ? window.VJViz.getState().vizMode : null})")) as? String
                    info("visual.js", visualAPI ?? "")
                    let visualObj = visualAPI?.data(using: .utf8).flatMap { try? JSONSerialization.jsonObject(with: $0) as? [String: Any] } ?? [:]
                    check("visual.wkwebview_script_ready", (visualObj["api"] as? Bool) == true, visualAPI ?? "")
                    // Let the hero LCD's ON AIR roll/flip settle (it consumes
                    // ~1.5 s after the first playing snapshot) so evidence
                    // screenshots show the stable frame instead of mid-wheel.
                    await sleep(1.6)
                    // Ensure a clean fixture: bg defaults, texture off, zh UI.
                    await postConsole(["type": "setPrefs", "patch": ["vizMode": 0, "fxTexture": -1, "performanceMode": 0, "bgMode": 0, "language": "zh"]])
                    await sleep(0.55)
                    await snapshotPNG(wv, name: "macos-visual-mirrored.png")

                    await postConsole(["type": "setPrefs", "patch": ["vizMode": 1, "fxTexture": 2]])
                    await sleep(0.65)
                    await snapshotPNG(wv, name: "macos-visual-radial.png")

                    await postConsole(["type": "setPrefs", "patch": ["vizMode": 2]])
                    await sleep(0.65)
                    await snapshotPNG(wv, name: "macos-visual-waterfall.png")
                    let dm = screenshotDigests["macos-visual-mirrored.png"] ?? "m"
                    let dr = screenshotDigests["macos-visual-radial.png"] ?? "r"
                    let dw = screenshotDigests["macos-visual-waterfall.png"] ?? "w"
                    let namesOK = screenshotNames.contains("macos-visual-mirrored.png") && screenshotNames.contains("macos-visual-radial.png") && screenshotNames.contains("macos-visual-waterfall.png")
                    check("visual.three_mode_screenshots", namesOK && Set([dm, dr, dw]).count == 3, "mirrored/radial/waterfall digests distinct=\(Set([dm, dr, dw]).count == 3)")
                    await postConsole(["type": "setPrefs", "patch": ["vizMode": 0, "fxTexture": -1]])
                } else {
                    check("visual.screenshot", false, "Could not locate VisualWindowController's WKWebView")
                }

                // Stop through the real console bridge message.
                await postConsole(["type": "toggle-viz"])
                let stopped = await waitUntil(4) {
                    (self.model.stateSnapshot()["running"] as? Bool) == false
                }
                await sleep(0.25)
                check("session.stop_via_bridge", stopped && !(model.smokeVisualController?.isShown ?? false), "running=\(model.stateSnapshot()["running"] ?? "?")")
            }

            // 6. ProDJ Link start/stop via the same overview button message.
            await postConsole(["type": "toggle-link"])
            let linkStarted = await waitUntil(3) { (self.model.stateSnapshot()["link"] as? [String: Any])?["enabled"] as? Bool == true }
            check("link.toggle_started", linkStarted, "enabled=\(((model.stateSnapshot()["link"] as? [String: Any])?["enabled"]) ?? "?")")
            let linkTerminal = await waitUntil(10) {
                guard let l = self.model.stateSnapshot()["link"] as? [String: Any] else { return false }
                return (l["listening"] as? Bool) == true || !(((l["error"] as? String) ?? "").isEmpty)
            }
            let linkState = (model.stateSnapshot()["link"] as? [String: Any]) ?? [:]
            let linkListening = (linkState["listening"] as? Bool) ?? false
            let linkError = (linkState["error"] as? String) ?? ""
            let linkResultText = "listening=\(linkListening) error=\(linkError) node=\(linkState["node"] ?? "") players=\((model.stateSnapshot()["players"] as? [Any])?.count ?? 0)"
            check("link.reached_terminal_state", linkTerminal, linkResultText)
            info("link", linkResultText)
            _ = try? await js("document.querySelector('[data-nav=\"players\"]').click(); true;")
            await sleep(0.3)
            await snapshotPNG(console.webView, name: "macos-console-prolink-result.png")
            if ((model.stateSnapshot()["link"] as? [String: Any])?["enabled"] as? Bool) == true {
                await postConsole(["type": "toggle-link"])
                let linkStopped = await waitUntil(4) {
                    ((self.model.stateSnapshot()["link"] as? [String: Any])?["enabled"] as? Bool) == false
                }
                check("link.toggle_stopped", linkStopped, "")
            } else {
                info("link", "Service already auto-stopped after its error; the UI returns to not-enabled.")
            }

            _ = try? await js("document.querySelector('[data-nav=\"overview\"]').click(); true;")
            await sleep(0.2)

            // 7. Window chrome: the self-drawn maximize button posts the same
            // `window` message as Windows; the NSWindow must zoom and the JS
            // body class must follow windowState. Restore afterwards.
            let zoomedBefore = console.isMaximized
            _ = try? await js("document.querySelector('#winMax').click(); true;")
            let didMaximize = await waitUntil(3) { self.console.isMaximized }
            // toggleMaximize() debounces its forced windowState report (0.8 s)
            // so give the JS message round-trip time before reading the class.
            await sleep(1.05)
            let maxClass = (try? await jsString("document.body.classList.contains('is-maximized') ? '1' : '0'")) ?? "0"
            check("window.maximize_button_bridge", !zoomedBefore && didMaximize && maxClass == "1", "isMaximized=\(console.isMaximized) bodyClass=\(maxClass)")
            if didMaximize {
                _ = try? await js("document.querySelector('#winMax').click(); true;")
                let restored = await waitUntil(3) { !self.console.isMaximized }
                await sleep(1.05)
                let restoredClass = (try? await jsString("document.body.classList.contains('is-maximized') ? '1' : '0'")) ?? "0"
                check("window.maximize_restore", restored && restoredClass == "0", "isMaximized=\(console.isMaximized) bodyClass=\(restoredClass)")
            }
            _ = try? await js("document.querySelector('#winMin').click(); true;")
            let didMinimize = await waitUntil(2) { self.console.window.isMiniaturized }
            check("window.minimize_button_bridge", didMinimize, "isMiniaturized=\(console.window.isMiniaturized)")
            if didMinimize {
                self.console.showWindow()
                let demini = await waitUntil(3) { !self.console.window.isMiniaturized }
                check("window.restore_after_minimize", demini, "isMiniaturized=\(console.window.isMiniaturized)")
                await sleep(0.3)
            }
            await snapshotPNG(console.webView, name: "macos-console-overview-after.png")
        } catch {
            check("smoke.unexpected_error", false, error.localizedDescription)
        }

        await finish()
    }

    private func finish() async {
        let elapsed = Date().timeIntervalSince(startedAt)
        let report: [String: Any] = [
            "ok": failures == 0,
            "failures": failures,
            "checks": checks,
            "screenshots": screenshotNames,
            "elapsedSec": elapsed,
            "timestamp": ISO8601DateFormatter().string(from: Date()),
            "macOS": ProcessInfo.processInfo.operatingSystemVersionString,
            "architecture": "arm64",
            "engine": (model.engine != nil ? String(cString: vj_engine_version()) : "unavailable"),
            "dataDir": prefs.dataDir.path,
            "dbPath": prefs.dbPath,
            "dbExists": FileManager.default.fileExists(atPath: prefs.dbPath),
            "consoleLog": model.stateSnapshot()["dataDir"] ?? "",
        ]
        do {
            let data = try JSONSerialization.data(withJSONObject: report, options: [.prettyPrinted, .sortedKeys])
            try data.write(to: reportDir.appendingPathComponent("smoke-report.json"), options: .atomic)
        } catch {
            print("[SMOKE] could not write report: \(error)")
        }
        print("[SMOKE] COMPLETE failures=\(failures) elapsed=\(String(format: "%.1f", elapsed))s")
        fflush(stdout)
        model.shutdown()
        exit(failures == 0 ? 0 : 1)
    }
}
