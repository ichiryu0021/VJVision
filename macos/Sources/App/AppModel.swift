import AppKit
import Foundation
import UniformTypeIdentifiers

/// Application state coordinator for the macOS shell. It is the counterpart of
/// src/ui/console_bridge.cpp plus the parts of viz_controller.cpp that decide
/// whether a visualizer window is open. All methods run on the main actor.
@MainActor
final class AppModel: NSObject, ConsoleMessageDelegate, @preconcurrency VisualWindowControllerDelegate {
    var prefs: Preferences
    private(set) var engine: OpaquePointer?
    private var consoleController: ConsoleWindowController?
    private var visualController: VisualWindowController?

    private var ready = false

    /// Read-only hooks used by the in-app smoke harness.
    var isConsoleReady: Bool { ready }
    var smokeVisualController: VisualWindowController? { visualController }
    private var logs: [[String: Any]] = []
    private let logURL: URL

    private var devices: [AudioDevice] = []
    private var indexBusy = false
    private var indexCancelling = false
    private var indexDone = 0
    private var indexTotal = 0
    private var indexInfo = ""
    private var indexResult: [String: Any]?
    private var indexError = ""
    private var lastIndexError = ""
    private var wasIndexBusy = false
    private var songCount = -1
    private var dbExists = false

    private var sessionRunning = false
    private var startingSession = false
    private var stoppingSession = false
    private var lastLevelSent: Float = -2
    private var lastBattery: [String: Any] = AppModel.emptyBattery
    private var lastVizSnapshot: [String: Any]?
    private var lastSessionError = ""

    private var linkWanted = false
    private var linkSnapshot: [String: Any] = AppModel.emptyLink
    private var playersSnapshot: [[String: Any]] = []
    private var lastLinkPayload: Data?
    private var lastLinkLogSignature = ""

    // ProDJ Link metadata fallback handed to the engine while no fingerprint
    // track is locked (mirrors ConsoleBridge::updateVizLinkFallback).
    private var lastVizLinkKey = ""
    private var lastVizLinkNumber = 0
    private var lastVizLinkTitle = ""

    private var pollTimer: Timer?
    private var pollStep = 0
    private var linkService: OpaquePointer?
    private var updateController: MacUpdateController?
    private var lastUpdateStatus = ""

    static let emptyBattery: [String: Any] = [
        "curId": -1, "curBar": 0, "candId": -1, "candBar": 0, "ev": 0, "conf": 0.0,
    ]
    static let emptyLink: [String: Any] = [
        "enabled": false, "listening": false, "error": "", "node": "",
        "interface": "", "interfaces": [],
    ]

    init(prefs: Preferences) {
        self.prefs = prefs
        self.logURL = prefs.dataDir.appendingPathComponent("console.log")
        super.init()
        try? FileManager.default.createDirectory(at: prefs.dataDir, withIntermediateDirectories: true)
        let uc = MacUpdateController(appDir: Bundle.main.bundleURL.deletingLastPathComponent().path,
                                     dataDir: prefs.dataDir.path)
        uc.onState = { [weak self] state in self?.handleUpdateState(state) }
        uc.onLog = { [weak self] line in self?.appendLog(line) }
        uc.onApply = { NSApp.terminate(nil) }
        updateController = uc
        createEngine()
        refreshDevices(persist: true, logChanges: false)
        pollIndex(sendChanges: false)
        appendLog("VJVision 3.0 macOS console bridge ready. Data folder: \(prefs.dataDir.path)")
        startPolling()
        // Windows 3.0 warms the ProDJ Link stack at launch even while LINK is
        // hidden (passive DeviceFinder/ConnectionManager plus a warm worker),
        // so turning LINK on later adopts the existing snapshot without
        // restarting VirtualCdj and replaying the CDJ 7 s trackId=0 transient.
        startLinkWarmAtLaunch()
        if prefs.proLinkOn {
            // Keep the read-only ProDJ Link view enabled across launches.
            toggleLink()
        }
    }

    // MARK: - Setup / teardown

    private func createEngine() {
        var config = VjEngineConfig()
        config.struct_size = UInt32(MemoryLayout<VjEngineConfig>.size)
        config.index_workers = 0
        let dbPath = prefs.dbPath
        let dataDir = prefs.dataDir.path
        engine = dbPath.withCString { db in
            dataDir.withCString { dir in
                config.db_path = db
                config.data_dir = dir
                return vj_engine_create(&config)
            }
        }
        if engine == nil {
            appendLog("ERROR: failed to create the macOS audio engine.")
        } else {
            appendLog("Native audio engine ready (\(String(cString: vj_engine_version()))).")
        }
    }

    func attachConsole(_ controller: ConsoleWindowController) {
        consoleController = controller
        controller.delegate = self
    }

    func shutdown() {
        pollTimer?.invalidate()
        pollTimer = nil
        stopViz()
        stopLinkInternal(announce: false)
        if let linkService {
            vj_link_destroy(linkService)
            self.linkService = nil
        }
        if let engine {
            vj_engine_destroy(engine)
            self.engine = nil
        }
        prefs.save()
    }

    // MARK: - Logging

    private static func clockString(_ date: Date = Date()) -> String {
        let c = Calendar.current.dateComponents([.hour, .minute, .second], from: date)
        return String(format: "%02d:%02d:%02d", c.hour ?? 0, c.minute ?? 0, c.second ?? 0)
    }

    @discardableResult
    private func appendLog(_ text: String) -> [String: Any] {
        let line = text.trimmingCharacters(in: .newlines)
        let entry: [String: Any] = ["t": Self.clockString(), "text": line]
        logs.append(entry)
        if logs.count > 400 { logs.removeFirst(logs.count - 400) }
        if let data = "\(entry["t"]!)  \(line)\n".data(using: .utf8) {
            if !FileManager.default.fileExists(atPath: logURL.path) {
                FileManager.default.createFile(atPath: logURL.path, contents: nil)
            }
            if let fh = try? FileHandle(forWritingTo: logURL) {
                defer { try? fh.close() }
                _ = try? fh.seekToEnd()
                try? fh.write(contentsOf: data)
            }
        }
        if ready {
            send(["type": "log", "entry": entry])
        }
        return entry
    }

    private func send(_ message: [String: Any]) {
        guard let consoleController else { return }
        _ = consoleController.sendMessage(message)
    }

    private func toast(_ text: String, level: String = "info") {
        guard ready else { return }
        send(["type": "toast", "level": level, "text": text])
    }

    private static func tr(_ language: String, _ zh: String, _ en: String) -> String {
        language == "en" ? en : zh
    }

    // MARK: - State snapshot

    func stateSnapshot() -> [String: Any] {
        var st: [String: Any] = [
            "version": "3.0.0",
            "language": prefs.language,
            "dataDir": prefs.dataDir.path,
            "dbPath": prefs.dbPath,
            "dbExists": dbExists,
            "songCount": songCount >= 0 ? songCount : NSNull(),
            "devices": devices.map { $0.snapshot },
            "prefs": prefs.snapshot,
            "indexing": indexBusy,
            "cancelling": indexBusy && indexCancelling,
            "indexProgress": ["done": indexDone, "total": indexTotal, "info": indexInfo],
            "indexResult": indexResult ?? NSNull(),
            "running": sessionRunning,
            "battery": lastBattery,
            "link": linkSnapshot,
            "players": playersSnapshot.map { $0 as Any },
            "update": updateController?.snapshot() ?? [:],
        ]
        // Make sure a JSON null is used for the "no result" state.
        if indexResult == nil { st["indexResult"] = NSNull() }
        if songCount < 0 { st["songCount"] = NSNull() }
        return st
    }

    private func sendInit() {
        ready = true
        send(["type": "init", "state": stateSnapshot(), "logs": logs])
        lastLevelSent = -2
        sendLevel(0)
        updateController?.scheduleStartupCheck()
        if sessionRunning, let snap = lastVizSnapshot {
            _ = snap // the next poll sends level/battery; nothing else is needed here.
        }
    }

    private func sendState() {
        guard ready else { return }
        send(["type": "state", "state": stateSnapshot()])
    }

    /// Console `level` message: mirrors Windows `{type:"level", value, bins}`
    /// where bins are the 64 log bands 30 Hz..16 kHz (low -> high). When a
    /// visualizer session is running we copy the exact display bins via the
    /// engine's lightweight C accessor; otherwise (no light-monitor lane yet)
    /// the payload is all zeros, which renders as the baseline hump.
    private func sendLevel(_ value: Float) {
        guard ready else { return }
        var arr = [Double](repeating: 0, count: 64)
        var outPeak = value
        if sessionRunning, let engine {
            var bins = [Float](repeating: 0, count: 64)
            var peak: Float = 0
            let ok = bins.withUnsafeMutableBufferPointer { buf in
                vj_engine_read_level(engine, buf.baseAddress, 64, &peak)
            }
            if ok != 0 {
                outPeak = peak
                arr = bins.map { Double(round(max(0, min(1, $0)) * 1000) / 1000) }
            }
        }
        send(["type": "level", "value": Double(outPeak), "bins": arr])
    }

    private func sendBattery(_ battery: [String: Any]) {
        guard ready else { return }
        send(["type": "battery", "battery": battery])
    }

    /// Mirrors ConsoleBridge::onUpdateState: push the snapshot to the shared
    /// update UI and surface the same user-facing toasts at status transitions.
    private func handleUpdateState(_ state: [String: Any]) {
        send(["type": "update", "update": state])
        guard ready else { return }
        let st = (state["status"] as? String) ?? ""
        if st == lastUpdateStatus { return }
        let ver = (state["latest"] as? String) ?? ""
        if st == "available" {
            toast(Self.tr(prefs.language,
                          "发现新版本 v\(ver)，正在后台下载…",
                          "Update v\(ver) available — downloading…"), level: "info")
        } else if st == "ready" {
            toast(Self.tr(prefs.language,
                          "更新 v\(ver) 已下载并通过校验 · 点击左下 UPDATE 重启并更新",
                          "Update v\(ver) downloaded & verified · click UPDATE to restart"), level: "info")
        } else if st == "upToDate" && (state["manual"] as? Bool ?? false) {
            let cur = (state["current"] as? String) ?? "3.0.0"
            toast(Self.tr(prefs.language,
                          "已是最新版本 v\(cur)",
                          "You are on the latest version v\(cur)"), level: "info")
        } else if st == "error" && ((state["manual"] as? Bool ?? false) || lastUpdateStatus == "applying") {
            let err = (state["error"] as? String) ?? ""
            toast(Self.tr(prefs.language, "更新失败：\(err)", "Update failed: \(err)"), level: "error")
        }
        lastUpdateStatus = st
    }

    // MARK: - Console messages

    func consoleDidReceive(_ message: [String: Any]) {
        let type = (message["type"] as? String) ?? ""
        switch type {
        case "ready":
            // A WebView navigation/reload may send ready again.
            ready = false
            sendInit()
        case "uiReady":
            appendLog("Bridge JS -> C++: uiReady (state rendered)")
        case "jsError":
            appendLog("JS_ERROR: \((message["detail"] as? String) ?? "")")
        case "setPrefs":
            applyPrefs(message["patch"] as? [String: Any] ?? [:])
        case "toggle-viz":
            toggleViz()
        case "refresh-devices":
            refreshDevices(persist: true, logChanges: true)
            appendLog("Audio devices refreshed.")
            sendState()
        case "analyze":
            startIndex()
        case "cancel-analysis":
            cancelIndex()
        case "reindex":
            forceReindex()
        case "toggle-link":
            toggleLink()
        case "updateCheck":
            updateController?.check(manual: true)
        case "updateApply":
            appendLog("[update] closing console for update restart")
            _ = updateController?.applyAndRestart()
        case "updateOpenPage":
            updateController?.openReleasePage()
        case "set-link-interface":
            // Interface selection is not exposed by beat-link-cpp. The JS
            // select simply remains "auto".
            break
        case "browse":
            browse(target: (message["target"] as? String) ?? "")
        case "openPath":
            openPath(target: (message["target"] as? String) ?? "")
        case "window", "windowState":
            // ConsoleWindowController owns window chrome state.
            break
        default:
            appendLog("[bridge] unknown message type: \(type)")
            sendState()
        }
    }

    func consoleWindowDidClose(_ controller: ConsoleWindowController) {
        // The AppDelegate's onClose closure terminates the app. If a test closes
        // the window without ordering termination, keep the backend alive.
    }

    // MARK: - Preferences

    private func applyPrefs(_ patch: [String: Any]) {
        let languageBefore = prefs.language
        let changed = prefs.apply(patch: patch, devices: devices, sessionRunning: sessionRunning)
        let requestedDevice = patch.keys.contains("deviceId")
        if requestedDevice && sessionRunning {
            appendLog("[ui] audio device change ignored: session is running.")
        } else if changed {
            appendLog("[ui] preferences updated.")
        }
        if changed || languageBefore != prefs.language {
            sendState()
            if sessionRunning { sendVisualUpdate(force: true) }
        } else {
            sendState()
        }
    }

    // MARK: - Audio devices

    private func refreshDevices(persist: Bool, logChanges: Bool) {
        var newDevices: [AudioDevice] = []
        if let raw = vj_engine_list_devices_json() {
            defer { vj_engine_free_string(raw) }
            if let data = String(cString: raw).data(using: .utf8),
               let arr = try? JSONSerialization.jsonObject(with: data) as? [[String: Any]] {
                newDevices = arr.compactMap { AudioDevice(dictionary: $0) }
            }
        }
        devices = newDevices

        let beforeIdx = prefs.deviceIdx
        let beforeId = prefs.deviceId
        var matched = false
        if !prefs.deviceId.isEmpty, let d = devices.first(where: { $0.id == prefs.deviceId }) {
            prefs.deviceIdx = d.index
            matched = true
        } else if prefs.deviceId.isEmpty, prefs.deviceIdx >= 0,
                  let d = devices.first(where: { $0.index == prefs.deviceIdx }) {
            prefs.deviceId = d.id
            matched = true
        }
        if !matched && (!prefs.deviceId.isEmpty || prefs.deviceIdx >= 0) {
            prefs.deviceId = ""
            prefs.deviceIdx = -1
            if logChanges || beforeId != prefs.deviceId {
                appendLog("[ui] saved audio device unavailable — falling back to the default input.")
            }
        }
        if persist && (beforeIdx != prefs.deviceIdx || beforeId != prefs.deviceId) {
            prefs.save()
        }
    }

    // MARK: - Library indexing

    private func pollIndex(sendChanges: Bool) {
        guard let engine else { return }
        guard let raw = vj_engine_index_snapshot_json(engine) else { return }
        defer { vj_engine_free_string(raw) }
        guard let data = String(cString: raw).data(using: .utf8),
              let obj = try? JSONSerialization.jsonObject(with: data) as? [String: Any] else { return }

        let newBusy = (obj["busy"] as? Bool) ?? false
        let newCancelling = (obj["cancelling"] as? Bool) ?? false
        let newDone = (obj["done"] as? NSNumber)?.intValue ?? 0
        let newTotal = (obj["total"] as? NSNumber)?.intValue ?? 0
        let newInfo = (obj["info"] as? String) ?? ""
        let newResult = obj["result"] as? [String: Any]
        let newError = (obj["error"] as? String) ?? ""
        let newSongCount = (obj["songCount"] as? NSNumber)?.intValue ?? -1
        let newDbExists = (obj["dbExists"] as? Bool) ?? FileManager.default.fileExists(atPath: prefs.dbPath)
        let newDbPath = (obj["dbPath"] as? String) ?? prefs.dbPath

        var changed = false
        if newBusy != indexBusy { indexBusy = newBusy; changed = true }
        if newCancelling != indexCancelling { indexCancelling = newCancelling; changed = true }
        if newDone != indexDone || newTotal != indexTotal || newInfo != indexInfo {
            indexDone = newDone; indexTotal = newTotal; indexInfo = newInfo; changed = true
        }
        if indexResult != nil || newResult != nil {
            let oldData = indexResult.flatMap { try? JSONSerialization.data(withJSONObject: $0, options: [.sortedKeys]) }
            let newData = newResult.flatMap { try? JSONSerialization.data(withJSONObject: $0, options: [.sortedKeys]) }
            if oldData != newData { indexResult = newResult; changed = true }
        }
        if newSongCount != songCount { songCount = newSongCount; changed = true }
        if newDbExists != dbExists { dbExists = newDbExists; changed = true }
        _ = newDbPath

        if newError != lastIndexError {
            lastIndexError = newError
            indexError = newError
            if !newError.isEmpty {
                appendLog("Analysis failed: \(newError)")
                toast(Self.tr(prefs.language, "曲库分析失败，请查看日志。", "Library analysis failed; check the event stream."), level: "error")
                changed = true
            }
        }

        // Windows writes these summary lines when a run finishes; keep the same
        // console-facing wording even if the engine itself logs extra detail.
        if wasIndexBusy && !newBusy {
            if let r = indexResult {
                let ok = (r["ok"] as? NSNumber)?.intValue ?? 0
                let skipped = (r["skipped"] as? NSNumber)?.intValue ?? 0
                let failed = (r["failed"] as? NSNumber)?.intValue ?? 0
                let cancelled = (r["cancelled"] as? Bool) ?? false
                appendLog(cancelled
                    ? "Analysis cancelled: ok=\(ok) skipped=\(skipped) failed=\(failed)"
                    : "Analysis complete: ok=\(ok) skipped=\(skipped) failed=\(failed)")
            }
            changed = true
        }
        wasIndexBusy = newBusy

        if changed {
            if sendChanges { sendState() }
        }
    }

    private func startIndex() {
        guard let engine else { return }
        if indexBusy { return }
        var dir = prefs.musicDir.trimmingCharacters(in: .whitespacesAndNewlines)
        if (dir as NSString).isAbsolutePath == false && dir.hasPrefix("~") {
            dir = (dir as NSString).expandingTildeInPath
        }
        if dir.isEmpty {
            appendLog("[ui] need a music directory first.")
            toast(Self.tr(prefs.language, "请先选择音乐目录", "Pick a music directory first"), level: "warn")
            return
        }
        try? FileManager.default.createDirectory(at: prefs.dataDir, withIntermediateDirectories: true)
        let db = prefs.dbPath
        let ok = dir.withCString { d in db.withCString { p in vj_engine_index_start(engine, d, p) } }
        if ok == 0 {
            appendLog("Analysis could not start (busy or invalid directory).")
            toast(Self.tr(prefs.language, "无法开始分析，请查看日志。", "Analysis could not start; check the event stream."), level: "error")
            pollIndex(sendChanges: true)
            return
        }
        lastIndexError = ""
        appendLog("Analysis started: \(dir)")
        pollIndex(sendChanges: true)
        sendState()
    }

    private func cancelIndex() {
        guard let engine, indexBusy else { return }
        _ = vj_engine_index_cancel(engine)
        appendLog("Analysis cancellation requested…")
        pollIndex(sendChanges: true)
    }

    private func forceReindex() {
        guard let engine else { return }
        if indexBusy { return }
        let dir = prefs.musicDir.trimmingCharacters(in: .whitespacesAndNewlines)
        if dir.isEmpty {
            appendLog("[ui] need a music directory first.")
            toast(Self.tr(prefs.language, "请先选择音乐目录", "Pick a music directory first"), level: "warn")
            return
        }
        if sessionRunning { stopViz() }
        let db = prefs.dbPath
        let ok = db.withCString { vj_engine_db_clear(engine, $0) }
        if ok == 0 {
            appendLog("Analysis failed: cannot clear database.")
            toast(Self.tr(prefs.language, "无法清空曲库，请查看日志。", "Could not clear the library database."), level: "error")
            return
        }
        appendLog("Database cleared; re-analyzing…")
        pollIndex(sendChanges: true)
        startIndex()
    }

    // MARK: - Visualizer session

    private func toggleViz() {
        if sessionRunning || startingSession { stopViz() } else { startViz() }
    }

    private func startViz() {
        guard let engine else { return }
        if sessionRunning || startingSession { return }
        startingSession = true

        // AVFoundation prompts for microphone access on the first capture. Do
        // the blocking authorization call on a background queue so the UI and
        // WKWebView message pump stay responsive.
        let auth = vj_engine_mic_authorization_status()
        if auth == 3 {
            startingSession = false
            beginSession(engine: engine, injectOnly: false)
            return
        }
        appendLog("Requesting microphone access for the selected audio input…")
        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            let granted = vj_engine_request_mic_access(30.0) != 0
            DispatchQueue.main.async { [weak self] in
                guard let self else { return }
                self.startingSession = false
                guard let engine = self.engine else { return }
                if granted {
                    self.beginSession(engine: engine, injectOnly: false)
                } else {
                    self.appendLog("ERROR: microphone access denied or unavailable — enable it in System Settings → Privacy & Security → Microphone.")
                    self.toast(Self.tr(self.prefs.language,
                                        "麦克风权限被拒绝，请在系统设置中允许，或选择 BlackHole 等虚拟输入设备。",
                                        "Microphone access was denied. Allow it in System Settings, or choose a virtual input such as BlackHole."), level: "error")
                    self.sendState()
                }
            }
        }
        sendState()
    }

    /// Used by the smoke harness to feed PCM without triggering TCC prompts.
    func beginInjectedSession(dbPath: String?, deviceId: String?) -> Bool {
        guard let engine else { return false }
        guard !sessionRunning, !startingSession else { return false }
        startingSession = false
        let accepted = (dbPath ?? "").withCString { db -> Bool in
            (deviceId ?? "").withCString { dev in
                vj_engine_session_start_ex(engine, db, dev, VJ_ENGINE_SESSION_INJECT_ONLY) != 0
            }
        }
        guard accepted else { return false }
        sessionRunning = true
        lastVizSnapshot = nil
        lastBattery = Self.emptyBattery
        lastLevelSent = -1
        lastSessionError = ""
        showVisualWindow()
        appendLog("Visualizer session started (inject-only smoke mode).")
        sendState()
        pollNow()
        return true
    }

    private func beginSession(engine: OpaquePointer, injectOnly: Bool) {
        let dbPath = FileManager.default.fileExists(atPath: prefs.dbPath) ? prefs.dbPath : nil
        let deviceId = prefs.deviceId.isEmpty ? nil : prefs.deviceId
        let flags = injectOnly ? VJ_ENGINE_SESSION_INJECT_ONLY : VJ_ENGINE_SESSION_CAPTURE
        let accepted: Bool = { () -> Bool in
            if let dbPath, let deviceId {
                return dbPath.withCString { db in deviceId.withCString { dev in
                    vj_engine_session_start_ex(engine, db, dev, flags) != 0
                } }
            } else if let dbPath {
                return dbPath.withCString { db in vj_engine_session_start_ex(engine, db, nil, flags) != 0 }
            } else if let deviceId {
                return deviceId.withCString { dev in vj_engine_session_start_ex(engine, nil, dev, flags) != 0 }
            } else {
                return vj_engine_session_start_ex(engine, nil, nil, flags) != 0
            }
        }()

        if !accepted {
            appendLog("ERROR: failed to start the visualizer session.")
            toast(Self.tr(prefs.language, "可视化启动失败，请查看日志。", "Visualizer failed to start; check the event stream."), level: "error")
            sendState()
            return
        }
        sessionRunning = true
        lastVizSnapshot = nil
        lastBattery = Self.emptyBattery
        lastLevelSent = -1
        lastSessionError = ""
        showVisualWindow()
        appendLog("Visualizer session started (device=\(prefs.deviceId.isEmpty ? "default input" : "selected input")).")
        sendState()
        pollNow()
    }

    private func showVisualWindow() {
        if visualController == nil {
            let vc = VisualWindowController()
            vc.delegate = self
            visualController = vc
        }
        visualController?.show()
        sendVisualUpdate(force: true)
    }

    private func stopViz() {
        guard !stoppingSession else { return }
        stoppingSession = true
        defer { stoppingSession = false }

        let wasRunning = sessionRunning
        let wasStarting = startingSession
        startingSession = false
        if wasRunning, let engine {
            _ = vj_engine_session_stop(engine)
        }
        sessionRunning = false
        lastVizSnapshot = nil
        lastLevelSent = 0
        lastSessionError = ""
        lastBattery = Self.emptyBattery
        if wasRunning || wasStarting {
            appendLog(wasStarting ? "Visualizer start cancelled." : "Visualizer session stopped.")
            sendLevel(0)
            sendBattery(Self.emptyBattery)
        }
        if let vc = visualController, vc.isShown {
            vc.close()
        }
        if wasRunning || wasStarting { sendState() }
    }

    private func pollSession() {
        guard let engine else { return }
        let alive = vj_engine_session_running(engine) != 0
        if !alive {
            if sessionRunning {
                // The worker stopped without stopViz() (unexpected). Keep the
                // AppKit state consistent instead of leaving a dead window.
                sessionRunning = false
                lastVizSnapshot = nil
                lastBattery = Self.emptyBattery
                sendLevel(0)
                sendBattery(Self.emptyBattery)
                if let vc = visualController, vc.isShown { vc.close() }
                sendState()
            }
            return
        }
        guard let raw = vj_engine_viz_snapshot_json(engine) else { return }
        defer { vj_engine_free_string(raw) }
        guard let data = String(cString: raw).data(using: .utf8),
              let obj = try? JSONSerialization.jsonObject(with: data) as? [String: Any] else { return }
        lastVizSnapshot = obj

        if !sessionRunning {
            sessionRunning = true
            sendState()
        }
        let peak = Float((obj["peak"] as? NSNumber)?.doubleValue ?? 0.0)
        // Bins can change even when the peak is steady, so always send at the
        // 20 Hz poll cadence (Windows emits the real FFT bins in this message).
        lastLevelSent = peak
        sendLevel(peak)
        if let b = obj["battery"] as? [String: Any], !jsonEqual(b, lastBattery) {
            lastBattery = b
            sendBattery(b)
            sendState()
        }
        if let err = obj["error"] as? String, !err.isEmpty, err != lastSessionError {
            lastSessionError = err
            appendLog("ERROR: \(err)")
            toast(Self.tr(prefs.language,
                          "音频采集不可用，请检查麦克风权限或输入设备。",
                          "Audio capture is unavailable; check microphone permission or the input device."), level: "error")
        }
        sendVisualUpdate()
    }

    private func sendVisualUpdate(force: Bool = false) {
        guard let vc = visualController else { return }
        var snap: [String: Any] = lastVizSnapshot ?? [:]
        snap["vizMode"] = prefs.vizMode
        snap["fxTexture"] = prefs.fxTexture
        snap["performanceMode"] = prefs.performanceMode
        snap["bgMode"] = prefs.bgMode
        snap["bgColor"] = prefs.bgColor
        snap["bgOverlayDepth"] = prefs.bgOverlayDepth
        snap["logoSizeStandby"] = prefs.logoSizeStandby
        snap["logoSizePlaying"] = prefs.logoSizePlaying
        snap["djName"] = prefs.djName
        snap["standbyPath"] = expandPath(prefs.standbyPath)
        snap["bgVideoPath"] = expandPath(prefs.bgVideoPath)
        snap["running"] = sessionRunning
        // Windows WebVizSink sends 64 log display bins per frame; the Mac
        // engine snapshot carries them downsampled 64->48 for JSON compactness,
        // so use the same lightweight accessor as the console meter to pass
        // the full 64 bands (identical values, no lossy round-trip) to the
        // WKWebView visual, which then performs Windows' 64->48 resampling.
        if sessionRunning, let engine {
            var bins = [Float](repeating: 0, count: 64)
            var peak: Float = 0
            let ok = bins.withUnsafeMutableBufferPointer { buf in
                vj_engine_read_level(engine, buf.baseAddress, 64, &peak)
            }
            if ok != 0 {
                snap["bins"] = bins.map { Double($0) }
                snap["peak"] = Double(peak)
            }
        }
        vc.update(snap)
    }

    // MARK: - VisualWindowControllerDelegate

    func visualWindowDidRequestClose(_ controller: VisualWindowController) {
        stopViz()
    }

    func visualWindowDidReceiveMessage(_ message: [String: Any], from controller: VisualWindowController) {
        let type = (message["type"] as? String) ?? ""
        switch type {
        case "ready":
            sendVisualUpdate(force: true)
        case "key":
            if (message["key"] as? String)?.lowercased() == "escape" && !sessionRunning {
                // The controller closes itself; nothing else to do.
            }
        case "error":
            appendLog("Visual JS error: \((message["message"] as? String) ?? "\(message)")")
        case "state":
            break
        default:
            break
        }
    }

    func visualWindowDidFail(_ error: String, from controller: VisualWindowController) {
        appendLog("ERROR: visualizer window: \(error)")
        toast(Self.tr(prefs.language, "视觉窗口加载失败，请查看日志。", "The visualizer window failed to load; check the event stream."), level: "error")
    }

    // MARK: - Paths / dialogs / folders

    private func expandPath(_ path: String) -> String {
        let trimmed = path.trimmingCharacters(in: .whitespacesAndNewlines)
        if trimmed.isEmpty { return "" }
        if trimmed.hasPrefix("file://") { return trimmed }
        return (trimmed as NSString).expandingTildeInPath
    }

    private func browse(target: String) {
        let panel = NSOpenPanel()
        panel.canChooseFiles = target != "musicDir"
        panel.canChooseDirectories = target == "musicDir"
        panel.allowsMultipleSelection = false
        panel.canCreateDirectories = false
        if target == "musicDir" {
            panel.message = Self.tr(prefs.language, "选择音乐目录", "Choose the music directory")
            panel.prompt = Self.tr(prefs.language, "选择", "Choose")
        } else if target == "standby" {
            panel.message = Self.tr(prefs.language, "选择待机 Logo", "Choose a standby logo")
            panel.allowedContentTypes = [.image]
        } else {
            panel.message = Self.tr(prefs.language, "选择背景媒体", "Choose background media")
            panel.allowedContentTypes = [.image, .movie, .video]
        }
        let handler: (NSApplication.ModalResponse) -> Void = { [weak self] response in
            guard let self else { return }
            if response == .OK, let url = panel.url {
                switch target {
                case "musicDir": self.applyPrefs(["musicDir": url.path])
                case "standby": self.applyPrefs(["standbyPath": url.path])
                case "bgVideo": self.applyPrefs(["bgVideoPath": url.path])
                default: break
                }
            }
        }
        if let window = consoleController?.window {
            panel.beginSheetModal(for: window, completionHandler: handler)
        } else {
            handler(panel.runModal())
        }
    }

    private func openPath(target: String) {
        let path: String
        if target == "dataDir" { path = prefs.dataDir.path }
        else if target == "musicDir" { path = expandPath(prefs.musicDir) }
        else { path = "" }
        var isDir: ObjCBool = false
        if path.isEmpty || !FileManager.default.fileExists(atPath: path, isDirectory: &isDir) || !isDir.boolValue {
            appendLog("[ui] folder does not exist: \(path)")
            toast(Self.tr(prefs.language, "目录不存在或无法打开", "Folder does not exist or cannot be opened"), level: "warn")
            return
        }
        NSWorkspace.shared.open(URL(fileURLWithPath: path, isDirectory: true))
    }

    // MARK: - Polling

    private func startPolling() {
        let timer = Timer(timeInterval: 0.05, target: self,
                          selector: #selector(pollTimerFired), userInfo: nil, repeats: true)
        RunLoop.main.add(timer, forMode: .common)
        pollTimer = timer
    }

    @objc private func pollTimerFired() {
        pollTick()
    }

    private func pollNow() {
        pollTick()
    }

    private func pollTick() {
        if let engine {
            drainLogs(engine)
        }
        pollStep += 1
        // Index state at 20 Hz is useful for a smooth progress bar; the other
        // pollers can be cheaper. All of them are direct in-process calls.
        pollIndex(sendChanges: true)
        if sessionRunning { pollSession() }
        pollLink()
    }

    private func drainLogs(_ engine: OpaquePointer) {
        guard let raw = vj_engine_drain_logs_json(engine) else { return }
        defer { vj_engine_free_string(raw) }
        guard let data = String(cString: raw).data(using: .utf8),
              let arr = try? JSONSerialization.jsonObject(with: data) as? [String] else { return }
        for line in arr where !line.isEmpty {
            appendLog(line)
        }
    }

    // MARK: - ProDJ Link (native service, warm lifecycle + metadata fallback)

    private func ensureLinkService() -> OpaquePointer? {
        if let linkService { return linkService }
        let service = vj_link_create()
        linkService = service
        if let service { vj_link_warmup(service) }
        return service
    }

    private func startLinkWarmAtLaunch() {
        guard let service = ensureLinkService() else {
            appendLog("[link] failed to create ProDJ Link service.")
            return
        }
        // Always keep a warm worker (Windows ConsoleBridge::startLinkWorker).
        // The UI still shows LINK off until toggleLink() / prefs.proLinkOn.
        _ = vj_link_start(service, "VJVision", 0)
    }

    private func toggleLink() {
        if linkWanted {
            prefs.proLinkOn = false
            prefs.save()
            linkWanted = false
            linkSnapshot = Self.emptyLink
            playersSnapshot = []
            lastLinkLogSignature = ""
            clearVizLinkFallback()
            appendLog("[link] ProDJ Link monitoring stopped.")
            if ready {
                send(["type": "players", "link": linkSnapshot, "players": playersSnapshot])
            }
            sendState()
            // Keep the worker warm: only hide the data, exactly like Windows
            // toggleLink() — re-joining the LAN makes CDJs replay trackId=0.
            return
        }
        prefs.proLinkOn = true
        prefs.save()
        linkWanted = true
        clearVizLinkFallback()
        linkSnapshot = Self.emptyLink
        linkSnapshot["enabled"] = true
        linkSnapshot["listening"] = false
        playersSnapshot = []
        lastLinkPayload = nil
        lastLinkLogSignature = ""
        appendLog("[link] ProDJ Link monitoring starting…")
        if let service = ensureLinkService() {
            // Idempotent when the warm worker is already running; adopts its
            // latest snapshot via pollLink(force: true) below.
            _ = vj_link_start(service, "VJVision", 0)
        } else {
            linkWanted = false
            appendLog("[link] failed to create ProDJ Link service.")
        }
        sendState()
        pollLink(force: true)
    }

    /// Shutdown-only cleanup; normal LINK OFF deliberately keeps the worker warm.
    private func stopLinkInternal(announce: Bool) {
        if let service = linkService { vj_link_stop(service) }
        let wasWanted = linkWanted
        linkWanted = false
        linkSnapshot = Self.emptyLink
        playersSnapshot = []
        lastLinkPayload = nil
        clearVizLinkFallback()
        if announce && wasWanted {
            appendLog("[link] ProDJ Link monitoring stopped.")
            if ready {
                send(["type": "players", "link": linkSnapshot, "players": playersSnapshot])
            }
            sendState()
        }
    }

    private func pollLink(force: Bool = false) {
        guard let service = linkService else { return }
        // Snapshot cadence mirrors the Windows bridge (4 Hz); poll every fourth
        // 20 Hz tick. While LINK is hidden we still refresh the warm snapshot.
        if !force && pollStep % 4 != 0 { return }
        guard let raw = vj_link_snapshot(service) else { return }
        defer { vj_link_free_string(raw) }
        guard let data = String(cString: raw).data(using: .utf8),
              let obj = try? JSONSerialization.jsonObject(with: data) as? [String: Any] else { return }
        let link = (obj["link"] as? [String: Any]) ?? Self.emptyLink
        let players = (obj["players"] as? [[String: Any]]) ?? []
        let err = (link["error"] as? String) ?? ""
        let normalizedLink: [String: Any] = [
            "enabled": err.isEmpty,
            "listening": (link["listening"] as? Bool) ?? false,
            "error": err,
            "node": (link["node"] as? String) ?? "",
            "interface": (link["interface"] as? String) ?? "",
            "interfaces": (link["interfaces"] as? [[String: Any]]) ?? [],
        ]
        let payload = try? JSONSerialization.data(withJSONObject: ["link": normalizedLink, "players": players], options: [.sortedKeys])
        guard payload != lastLinkPayload else { return }
        lastLinkPayload = payload
        guard linkWanted else { return } // silently refresh the warm snapshot
        applyLinkSnapshot(normalizedLink, players)
    }

    private func applyLinkSnapshot(_ normalizedLink: [String: Any], _ players: [[String: Any]]) {
        let err = (normalizedLink["error"] as? String) ?? ""
        let listening = (normalizedLink["listening"] as? Bool) == true
        var link = normalizedLink
        link["enabled"] = err.isEmpty
        let listeningChanged = (self.linkSnapshot["listening"] as? Bool) != listening
        self.linkSnapshot = link
        self.playersSnapshot = players
        // The engine only displays this while no fingerprint track is locked.
        updateVizLinkFallback(players, holdOnEmpty: err.isEmpty && listening)
        if ready {
            send(["type": "players", "link": link, "players": players])
        }
        sendState()
        if !err.isEmpty {
            linkWanted = false
            appendLog("[link] \(err)")
            toast(Self.tr(prefs.language, "ProDJ Link 启动失败：\(err)", "ProDJ Link failed to start: \(err)"), level: "error")
            if let service = linkService { vj_link_stop(service) }
            if ready {
                send(["type": "players", "link": link, "players": self.playersSnapshot])
            }
            sendState()
            return
        }
        if listening {
            let sig = Self.linkLogSignature(link: link, players: players)
            if sig != lastLinkLogSignature {
                lastLinkLogSignature = sig
                let online = players.filter { (($0["online"] as? Bool) ?? false) }
                if online.isEmpty {
                    appendLog("[link] listening — no players online yet.")
                } else {
                    let summary = online.map { p -> String in
                        let num = (p["number"] as? NSNumber)?.intValue ?? 0
                        let title = (p["title"] as? String) ?? ""
                        let artist = (p["artist"] as? String) ?? ""
                        let state = (p["state"] as? String) ?? ""
                        let bpm = (p["bpm"] as? NSNumber)?.doubleValue ?? 0
                        return String(format: "P%d %@ / %@ [%@, %.1f BPM]", num, title, artist, state, bpm)
                    }
                    appendLog("[link] \((link["node"] as? String) ?? "") — \(summary.joined(separator: " | "))")
                }
            }
        } else if listeningChanged && false {
            // no-op; retained for symmetry with prior log-only path
        }
    }

    private static func linkLogSignature(link: [String: Any], players: [[String: Any]]) -> String {
        var s = String(players.count)
        for p in players {
            let num = (p["number"] as? NSNumber)?.intValue ?? 0
            let title = (p["title"] as? String) ?? ""
            let playing = (p["playing"] as? Bool) ?? false
            let bpm = (p["bpm"] as? NSNumber)?.doubleValue ?? 0
            let tid = (p["trackId"] as? NSNumber)?.intValue ?? 0
            let state = (p["state"] as? String) ?? ""
            s += "|\(num):\(title):\(playing):\(String(format: "%.1f", bpm)):\(tid):\(state)"
        }
        return s
    }

    /// Swift port of ConsoleBridge::updateVizLinkFallback (src/ui/console_bridge.cpp
    /// 873-959): select the playing deck (onAir wins, then tempo master), cache
    /// its art as a local file, and feed the engine's metadata fallback. A
    /// paused-but-loaded same deck becomes a soft pause so scratch / jog holds
    /// remain visible while audio energy is audible.
    private func updateVizLinkFallback(_ players: [[String: Any]], holdOnEmpty: Bool) {
        guard let engine else { return }
        var best: [String: Any]?
        var bestScore = -1
        for p in players {
            guard (p["online"] as? Bool) == true, (p["playing"] as? Bool) == true else { continue }
            let title = ((p["title"] as? String) ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
            if title.isEmpty { continue }
            let score = ((p["onAir"] as? Bool) == true ? 4 : 0) + ((p["master"] as? Bool) == true ? 2 : 0)
            if score > bestScore { bestScore = score; best = p }
        }
        guard let best else {
            if holdOnEmpty && !lastVizLinkKey.isEmpty {
                for p in players {
                    guard (p["online"] as? Bool) == true, (p["loaded"] as? Bool) == true else { continue }
                    let num = (p["number"] as? NSNumber)?.intValue ?? 0
                    if num != lastVizLinkNumber { continue }
                    let title = ((p["title"] as? String) ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
                    if !lastVizLinkTitle.isEmpty && !title.isEmpty && title != lastVizLinkTitle { continue }
                    _ = vj_engine_set_link_paused(engine, 1)
                    return
                }
            }
            clearVizLinkFallback()
            return
        }
        let num = (best["number"] as? NSNumber)?.intValue ?? 0
        let trackId = (best["trackId"] as? NSNumber)?.intValue ?? 0
        let title = ((best["title"] as? String) ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
        let artist = ((best["artist"] as? String) ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
        let album = ((best["album"] as? String) ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
        let art = (best["artDataUrl"] as? String) ?? ""
        let artHash = Self.fnvHex(art)
        let key = "\(num)|\(trackId)|\(title)|\(artist)|\(album)|\(artHash)"
        lastVizLinkNumber = num
        lastVizLinkTitle = title
        _ = vj_engine_set_link_paused(engine, 0)
        if key == lastVizLinkKey { return }

        var coverPath = ""
        let lower = art.lowercased()
        if lower.hasPrefix("data:image/"), let comma = art.firstIndex(of: ",") {
            let b64 = String(art[art.index(after: comma)...])
            if let bytes = Data(base64Encoded: b64, options: .ignoreUnknownCharacters), !bytes.isEmpty {
                let dir = prefs.dataDir.appendingPathComponent("link-cache", isDirectory: true)
                try? FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
                let file = dir.appendingPathComponent("cover.jpg")
                do {
                    try bytes.write(to: file, options: .atomic)
                    coverPath = file.path
                } catch { coverPath = "" }
            }
        }
        _ = title.withCString { t in
            artist.withCString { a in
                album.withCString { al in
                    coverPath.withCString { cp in
                        key.withCString { k in
                            vj_engine_set_link_fallback(engine, t, a, al, cp, k)
                        }
                    }
                }
            }
        }
        lastVizLinkKey = key
    }

    private func clearVizLinkFallback(allowAudioHold: Bool = false) {
        lastVizLinkKey = ""
        lastVizLinkNumber = 0
        lastVizLinkTitle = ""
        if let engine {
            _ = vj_engine_clear_link_fallback(engine, allowAudioHold ? 1 : 0)
        }
    }

    private static func fnvHex(_ s: String) -> String {
        var h: UInt64 = 1469598103934665603
        for b in s.utf8 { h ^= UInt64(b); h = h &* 1099511628211 }
        return String(h, radix: 16)
    }

    // MARK: - Small JSON helpers

    private func jsonEqual(_ a: [String: Any], _ b: [String: Any]) -> Bool {
        let ad = try? JSONSerialization.data(withJSONObject: a, options: [.sortedKeys])
        let bd = try? JSONSerialization.data(withJSONObject: b, options: [.sortedKeys])
        return ad == bd
    }
}
