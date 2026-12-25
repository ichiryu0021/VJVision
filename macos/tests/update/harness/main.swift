// Test harness for the macOS auto-updater (task-9). It is compiled together
// with macos/Sources/Update/*.swift and copied into a throwaway VJVision.app
// bundle under a temp folder, so it can act as the "old app" that exits for
// the helper and as the "new app" that the helper opens after replacement.
//
// It is NOT part of the shipped app. Production wiring lives in AppModel; this
// file only drives MacUpdateController and records what happens.
//
// Modes:
//   (no --scenario)           stub mode: an app opened by the helper / `open`
//                             reads Contents/Resources/TestVersion.txt and
//                             appends a line to <appDir>/launch-log.txt.
//   --scenario logic          pure helper/version/asset/URL assertions.
//   --scenario github         real GitHub check (no feed override).
//   --scenario check          generic check (waits for upToDate/error/ready).
//   --scenario e2e            check -> wait for confirm file -> apply; exits in
//                             onApply so the helper can replace the bundle.
//   --scenario apply-not-ready  applyAndRestart() without a ready package.

import Foundation

// MARK: - Shared helpers

func isoNow() -> String {
    let f = ISO8601DateFormatter()
    f.formatOptions = [.withInternetDateTime, .withFractionalSeconds]
    f.timeZone = TimeZone(secondsFromGMT: 0)
    return f.string(from: Date())
}

func appendLine(_ path: String, _ text: String) {
    let fm = FileManager.default
    if !fm.fileExists(atPath: path) {
        fm.createFile(atPath: path, contents: nil)
    }
    guard let handle = try? FileHandle(forWritingTo: URL(fileURLWithPath: path)) else { return }
    defer { try? handle.close() }
    _ = try? handle.seekToEnd()
    try? handle.write(contentsOf: Data((text + "\n").utf8))
}

func writeJSON(_ object: Any, to path: String) {
    guard let data = try? JSONSerialization.data(withJSONObject: object, options: [.prettyPrinted, .sortedKeys]) else { return }
    try? data.write(to: URL(fileURLWithPath: path), options: .atomic)
}

@discardableResult
func pumpUntil(timeout: Double, _ condition: () -> Bool) -> Bool {
    let deadline = Date().addingTimeInterval(timeout)
    while Date() < deadline {
        if condition() { return true }
        RunLoop.main.run(until: Date().addingTimeInterval(0.02))
    }
    return condition()
}

// MARK: - Stub app mode (launched by helper's `open`)

func runStub() -> Never {
    let exe = URL(fileURLWithPath: CommandLine.arguments[0]).standardizedFileURL
    // .../VJVision.app/Contents/MacOS/VJVision -> .../VJVision.app
    let bundle = exe.deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let appDir = bundle.deletingLastPathComponent()
    var version = "unknown"
    let versionFile = bundle.appendingPathComponent("Contents/Resources/TestVersion.txt")
    if let text = try? String(contentsOf: versionFile, encoding: .utf8) {
        let trimmed = text.trimmingCharacters(in: .whitespacesAndNewlines)
        if !trimmed.isEmpty { version = trimmed }
    } else if let plist = NSDictionary(contentsOf: bundle.appendingPathComponent("Contents/Info.plist")),
              let v = plist["CFBundleShortVersionString"] as? String {
        version = v
    }
    let entry: [String: Any] = [
        "version": version,
        "pid": Int(ProcessInfo.processInfo.processIdentifier),
        "bundle": bundle.path,
        "at": isoNow(),
        "arguments": Array(CommandLine.arguments.dropFirst()),
    ]
    if let data = try? JSONSerialization.data(withJSONObject: entry, options: [.sortedKeys]),
       let line = String(data: data, encoding: .utf8) {
        appendLine(appDir.appendingPathComponent("launch-log.txt").path, line)
    }
    usleep(200_000)
    exit(0)
}

// MARK: - Options

struct Options {
    var scenario = ""
    var workDir = ""
    var dataDir = ""
    var appDir = ""
    var appName = "VJVision.app"
    var currentVersion: String? = nil
    var confirmFile: String? = nil
    var startup = false
    var timeout: Double = 60
    var verbose = false
}

func parseOptions() -> Options {
    var o = Options()
    let args = Array(CommandLine.arguments.dropFirst())
    var i = 0
    while i < args.count {
        let key = args[i]
        let next: String? = i + 1 < args.count ? args[i + 1] : nil
        switch key {
        case "--scenario": o.scenario = next ?? ""; i += 2; continue
        case "--work-dir": o.workDir = next ?? ""; i += 2; continue
        case "--data-dir": o.dataDir = next ?? ""; i += 2; continue
        case "--app-dir": o.appDir = next ?? ""; i += 2; continue
        case "--app-name": o.appName = next ?? "VJVision.app"; i += 2; continue
        case "--current-version": o.currentVersion = next; i += 2; continue
        case "--confirm-file": o.confirmFile = next; i += 2; continue
        case "--timeout": o.timeout = Double(next ?? "60") ?? 60; i += 2; continue
        case "--startup": o.startup = true; i += 1; continue
        case "--verbose": o.verbose = true; i += 1; continue
        default:
            i += 1
            continue
        }
    }
    return o
}

// MARK: - Recorder

final class Recorder {
    let workDir: String
    let eventsPath: String
    let logsPath: String
    let outPath: String
    var lastSnapshot: [String: Any] = [:]
    var eventCount = 0
    var logCount = 0
    var verbose = false

    init(workDir: String, verbose: Bool) {
        self.workDir = workDir
        self.eventsPath = (workDir as NSString).appendingPathComponent("events.jsonl")
        self.logsPath = (workDir as NSString).appendingPathComponent("logs.txt")
        self.outPath = (workDir as NSString).appendingPathComponent("out.json")
        self.verbose = verbose
    }

    func record(_ snapshot: [String: Any]) {
        lastSnapshot = snapshot
        eventCount += 1
        let event: [String: Any] = ["at": isoNow(), "seq": eventCount, "snapshot": snapshot]
        if let data = try? JSONSerialization.data(withJSONObject: event, options: [.sortedKeys]),
           let line = String(data: data, encoding: .utf8) {
            appendLine(eventsPath, line)
        }
        if verbose, let data = try? JSONSerialization.data(withJSONObject: snapshot, options: [.sortedKeys]),
           let line = String(data: data, encoding: .utf8) {
            FileHandle.standardError.write(Data("STATE \(line)\n".utf8))
        }
    }

    func recordLog(_ line: String) {
        logCount += 1
        appendLine(logsPath, line)
        if verbose {
            FileHandle.standardError.write(Data("LOG \(line)\n".utf8))
        }
    }

    func writeOut() {
        writeJSON(lastSnapshot, to: outPath)
    }
}

// MARK: - Logic scenario

func runLogic(opts: Options) -> Int32 {
    var checks: [[String: Any]] = []
    func check(_ name: String, _ ok: Bool, _ detail: String = "") {
        checks.append(["name": name, "ok": ok, "detail": detail])
        if !ok { FileHandle.standardError.write(Data("FAIL \(name): \(detail)\n".utf8)) }
    }

    // Semver parsing / normalisation / comparison (mirrors updater.cpp).
    check("normalize v3.0.1", UpdateVersioning.normalize("v3.0.1") == "3.0.1")
    check("normalize 3.0", UpdateVersioning.normalize("3.0") == "3.0.0")
    check("normalize prerelease+build", UpdateVersioning.normalize("v3.0.1-beta.1+build.7") == "3.0.1-beta.1")
    check("normalize invalid", UpdateVersioning.normalize("nightly") == "")
    check("normalize four parts invalid", UpdateVersioning.normalize("v3.0.1.2") == "")
    check("normalize non-numeric invalid", UpdateVersioning.normalize("v3.x.1") == "")
    check("compare patch newer", UpdateVersioning.compare("3.0.1", "3.0.0") == 1)
    check("compare equal", UpdateVersioning.compare("3.0.0", "v3.0.0") == 0)
    check("compare older", UpdateVersioning.compare("2.2.2", "3.0.0") == -1)
    check("compare numeric not lexical", UpdateVersioning.compare("3.0.10", "3.0.9") == 1)
    check("compare minor", UpdateVersioning.compare("3.1.0", "3.0.9") == 1)
    check("compare stable beats prerelease", UpdateVersioning.compare("3.0.1", "3.0.1-beta") == 1)
    check("compare prerelease lexical", UpdateVersioning.compare("3.0.1-beta", "3.0.1-alpha") == 1)
    check("compare invalid returns 0", UpdateVersioning.compare("nightly", "3.0.0") == 0)

    // Asset selection: only macOS arm64 ZIPs.
    let goodAssets = [
        "VJVision-3.0.1-macOS-arm64.zip",
        "VJVision-3.0.1-mac-arm64.zip",
        "VJVision-3.0.1-darwin-arm64.zip",
        "VJVision-3.0.1-macOS-apple-silicon.zip",
        "VJVision-3.0.1-macOS-aarch64.zip",
    ]
    for a in goodAssets {
        check("asset accepts \(a)", UpdateVersioning.isMacOSArm64ZipAsset(a), a)
    }
    let badAssets = [
        "VJVision-3.0.1-windows-x64.zip",
        "VJVision-3.0.1-windows-x64-installer.exe",
        "VJVision-3.0.1-windows-arm64.zip",
        "VJVision-3.0.1-macOS-x64.zip",
        "VJVision-3.0.1-macOS-x86_64.zip",
        "VJVision-3.0.1-macOS-amd64.zip",
        "VJVision-3.0.1-macOS-intel.zip",
        "VJVision-3.0.1-macOS-universal.zip",
        "VJVision-3.0.1-linux-arm64.zip",
        "VJVision-3.0.1-macOS-arm64.dmg",
        "VJVision-3.0.1-macOS-arm64-installer.zip",
        "VJVision-3.0.1-macOS-arm64.zip.sha256",
        "VJVision-3.0.1-windows-x64.zip",
    ]
    for a in badAssets {
        check("asset rejects \(a)", !UpdateVersioning.isMacOSArm64ZipAsset(a), a)
    }

    let candidates: [[String: Any]] = [
        ["name": "VJVision-3.0.1-windows-x64.zip", "browser_download_url": "https://example.invalid/win.zip"],
        ["name": "VJVision-3.0.1-macOS-x64.zip", "browser_download_url": "https://example.invalid/macx64.zip"],
        ["name": "VJVision-3.0.1-linux-arm64.zip", "browser_download_url": "https://example.invalid/linux.zip"],
        ["name": "VJVision-3.0.1-macOS-arm64.dmg", "browser_download_url": "https://example.invalid/mac.dmg"],
        ["name": "VJVision-macOS-arm64.zip", "browser_download_url": "https://example.invalid/alt.zip"],
        ["name": "VJVision-3.0.1-macOS-arm64.zip", "browser_download_url": "https://example.invalid/good.zip"],
        ["name": "VJVision-3.0.1-macOS-arm64-installer.zip", "browser_download_url": "https://example.invalid/installer.zip"],
    ]
    let picked = UpdateVersioning.pickMacOSArm64Asset(from: candidates, latest: "3.0.1")
    check("pick prefers versioned macOS arm64 zip", (picked?["name"] as? String) == "VJVision-3.0.1-macOS-arm64.zip", "\(picked?["name"] ?? "nil")")
    let noPick = UpdateVersioning.pickMacOSArm64Asset(from: Array(candidates.prefix(4)), latest: "3.0.1")
    check("pick returns nil when no mac arm64 zip", noPick == nil)

    // Digest parsing.
    let hex = String(repeating: "a", count: 64)
    check("digest sha256 prefix", UpdateVersioning.parseDigest("sha256:" + hex) == hex)
    check("digest uppercase prefix/hex", UpdateVersioning.parseDigest("SHA256:" + hex.uppercased()) == hex)
    check("digest bare hex rejected", UpdateVersioning.parseDigest(hex) == nil)
    check("digest short rejected", UpdateVersioning.parseDigest("sha256:" + String(repeating: "a", count: 63)) == nil)
    check("digest non-hex rejected", UpdateVersioning.parseDigest("sha256:" + String(repeating: "g", count: 64)) == nil)
    check("digest empty rejected", UpdateVersioning.parseDigest("") == nil)
    check("digest nil rejected", UpdateVersioning.parseDigest(nil) == nil)

    // Cache filename sanitation.
    check("cache name strips traversal", UpdateVersioning.safeCacheFileName("../../evil.zip") == "evil.zip", UpdateVersioning.safeCacheFileName("../../evil.zip"))
    check("cache name absolute path", UpdateVersioning.safeCacheFileName("/tmp/a/VJVision-3.0.1-macOS-arm64.zip") == "VJVision-3.0.1-macOS-arm64.zip")
    check("cache name dotdot fallback", UpdateVersioning.safeCacheFileName("..") == "update.zip")
    check("cache name dot fallback", UpdateVersioning.safeCacheFileName(".") == "update.zip")
    check("cache name spaces removed", UpdateVersioning.safeCacheFileName("a b/c.zip") == "c.zip")

    // Release page whitelist.
    let releases = "https://github.com/ichiryu0021/VJVision/releases"
    let validNew = "https://github.com/ichiryu0021/VJVision/releases/tag/v3.0.1"
    check("page valid newer release", UpdateVersioning.safeReleasePageURL(htmlUrl: validNew, latest: "3.0.1", current: "3.0.0").absoluteString == validNew)
    check("page up-to-date ignores release url", UpdateVersioning.safeReleasePageURL(htmlUrl: validNew, latest: "3.0.0", current: "3.0.0").absoluteString == releases)
    check("page older ignores release url", UpdateVersioning.safeReleasePageURL(htmlUrl: validNew, latest: "2.2.2", current: "3.0.0").absoluteString == releases)
    let evilURLs = [
        "https://evil.example/ichiryu0021/VJVision/releases/tag/v3.0.1",
        "https://github.com.evil.example/ichiryu0021/VJVision/releases/tag/v3.0.1",
        "https://evil.example/github.com/ichiryu0021/VJVision/releases/tag/v3.0.1",
        "http://github.com/ichiryu0021/VJVision/releases/tag/v3.0.1",
        "https://github.com/ichiryu0021/Other/releases/tag/v3.0.1",
        "https://github.com/ichiryu0021/VJVision-evil/releases/tag/v3.0.1",
        "https://github.com:443/ichiryu0021/VJVision/releases/tag/v3.0.1",
        "https://user@github.com/ichiryu0021/VJVision/releases/tag/v3.0.1",
        "javascript:alert(1)//github.com/ichiryu0021/VJVision",
        "https://github.com/ichiryu0021/VJVision/../../evil/releases",
        "",
    ]
    for u in evilURLs {
        let got = UpdateVersioning.safeReleasePageURL(htmlUrl: u, latest: "3.0.1", current: "3.0.0").absoluteString
        check("page rejects unsafe: \(u)", got == releases, got)
    }

    // Idle snapshot shape / field set.
    let tmp = (opts.workDir as NSString).appendingPathComponent("logic-data")
    let c = MacUpdateController(appDir: "/tmp/vjvision-update-logic-apps", dataDir: tmp,
                                currentVersion: "3.0.0", feedURL: "https://example.invalid/feed")
    let snap = c.snapshot()
    let required = ["status", "current", "latest", "tag", "name", "notes", "htmlUrl", "publishedAt",
                    "assetName", "assetSize", "downloaded", "progress", "sha256", "message", "error",
                    "manual", "installed", "checkedAt", "source"]
    for key in required {
        check("idle snapshot has \(key)", snap[key] != nil, "missing \(key)")
    }
    check("idle status", (snap["status"] as? String) == "idle")
    check("idle current", (snap["current"] as? String) == "3.0.0")
    check("idle latest defaults to current", (snap["latest"] as? String) == "3.0.0")
    check("idle installed false", (snap["installed"] as? Bool) == false)
    check("idle manual false", (snap["manual"] as? Bool) == false)
    check("idle progress 0", ((snap["progress"] as? NSNumber)?.doubleValue ?? -1) == 0)
    check("idle source", (snap["source"] as? String) == "ichiryu0021/VJVision")
    check("idle htmlUrl releases page", (snap["htmlUrl"] as? String) == releases)
    check("idle checkedAt empty", (snap["checkedAt"] as? String) == "")
    check("idle releasePageURL releases page", c.releasePageURL().absoluteString == releases)

    // JSON-serialisable snapshot (needed by the console bridge).
    check("snapshot is JSON object", JSONSerialization.isValidJSONObject(snap))

    let failed = checks.filter { ($0["ok"] as? Bool) != true }.count
    let report: [String: Any] = [
        "passed": checks.count - failed,
        "failed": failed,
        "checks": checks,
    ]
    writeJSON(report, to: (opts.workDir as NSString).appendingPathComponent("logic.json"))
    print("logic: \(checks.count - failed) passed, \(failed) failed")
    return failed == 0 ? 0 : 1
}

// MARK: - Controller scenarios

func makeController(opts: Options, rec: Recorder, onApply: (() -> Void)? = nil) -> MacUpdateController {
    let c = MacUpdateController(appDir: opts.appDir, dataDir: opts.dataDir,
                                currentVersion: opts.currentVersion, appBundleName: opts.appName)
    c.onState = { snap in rec.record(snap) }
    c.onLog = { line in rec.recordLog(line) }
    if let onApply { c.onApply = onApply }
    return c
}

func waitForTerminal(_ rec: Recorder, timeout: Double, readyIsTerminal: Bool) -> Bool {
    let terminal: Set<String> = readyIsTerminal ? ["upToDate", "error", "ready"] : ["upToDate", "error"]
    return pumpUntil(timeout: timeout) {
        guard let status = rec.lastSnapshot["status"] as? String else { return false }
        return terminal.contains(status)
    }
}

func runCheck(opts: Options) -> Int32 {
    let rec = Recorder(workDir: opts.workDir, verbose: opts.verbose)
    let c = makeController(opts: opts, rec: rec)
    if opts.startup {
        c.scheduleStartupCheck(delay: 0.2)
    } else {
        c.check(manual: true)
    }
    let ok = waitForTerminal(rec, timeout: opts.timeout, readyIsTerminal: true)
    rec.writeOut()
    if !ok {
        writeJSON(["error": "timeout waiting for terminal state", "snapshot": rec.lastSnapshot],
                  to: (opts.workDir as NSString).appendingPathComponent("summary.json"))
        return 3
    }
    return 0
}

func runE2E(opts: Options) -> Int32 {
    let rec = Recorder(workDir: opts.workDir, verbose: opts.verbose)
    var controllerRef: MacUpdateController?
    let c = makeController(opts: opts, rec: rec, onApply: {
        // Mimic the real app quitting after onApply (NSApp.terminate). The
        // helper is already waiting for this PID.
        appendLine((opts.workDir as NSString).appendingPathComponent("old-exit.txt"),
                   "pid=\(ProcessInfo.processInfo.processIdentifier)\nat=\(isoNow())\n")
        rec.writeOut()
        exit(0)
    })
    controllerRef = c
    _ = controllerRef
    if opts.startup {
        c.scheduleStartupCheck(delay: 0.2)
    } else {
        c.check(manual: true)
    }
    let terminal = waitForTerminal(rec, timeout: opts.timeout, readyIsTerminal: true)
    rec.writeOut()
    if !terminal {
        writeJSON(["error": "timeout waiting for ready/error"],
                  to: (opts.workDir as NSString).appendingPathComponent("summary.json"))
        return 3
    }
    let status = (rec.lastSnapshot["status"] as? String) ?? ""
    if status != "ready" {
        // Error before apply: record and exit so the runner can assert it.
        return 0
    }
    if let confirm = opts.confirmFile, !confirm.isEmpty {
        // Stay alive and do NOT apply until the test runner explicitly confirms
        // (this is the "never applies/restarts on its own" check).
        let appeared = pumpUntil(timeout: 30) {
            FileManager.default.fileExists(atPath: confirm)
        }
        if !appeared {
            writeJSON(["error": "confirm file never appeared"],
                      to: (opts.workDir as NSString).appendingPathComponent("summary.json"))
            return 5
        }
        RunLoop.main.run(until: Date().addingTimeInterval(0.05))
        let applied = c.applyAndRestart()
        if !applied {
            RunLoop.main.run(until: Date().addingTimeInterval(0.3))
            rec.writeOut()
            writeJSON(["applied": false, "returned": false, "snapshot": c.snapshot()],
                      to: (opts.workDir as NSString).appendingPathComponent("apply-result.json"))
            return 0
        }
        // onApply should exit the process after ~0.35s.
        let exited = pumpUntil(timeout: 5) { false }
        _ = exited
        rec.writeOut()
        writeJSON(["applied": true, "returned": true, "error": "onApply did not exit the harness"],
                  to: (opts.workDir as NSString).appendingPathComponent("apply-result.json"))
        return 4
    }
    return 0
}

func runApplyNotReady(opts: Options) -> Int32 {
    let rec = Recorder(workDir: opts.workDir, verbose: opts.verbose)
    let c = makeController(opts: opts, rec: rec)
    let returned = c.applyAndRestart()
    RunLoop.main.run(until: Date().addingTimeInterval(0.3))
    rec.writeOut()
    writeJSON(["returned": returned, "snapshot": c.snapshot()],
              to: (opts.workDir as NSString).appendingPathComponent("apply-result.json"))
    return 0
}

// MARK: - Main

let rawArgs = Array(CommandLine.arguments.dropFirst())
if !rawArgs.contains("--scenario") {
    runStub()
}

let opts = parseOptions()
if opts.workDir.isEmpty || opts.dataDir.isEmpty {
    FileHandle.standardError.write(Data("usage: UpdateHarness --scenario <name> --work-dir DIR --data-dir DIR --app-dir DIR\n".utf8))
    exit(64)
}
try? FileManager.default.createDirectory(atPath: opts.workDir, withIntermediateDirectories: true)
try? FileManager.default.createDirectory(atPath: opts.dataDir, withIntermediateDirectories: true)

var exitCode: Int32 = 0
switch opts.scenario {
case "logic":
    exitCode = runLogic(opts: opts)
case "github", "check":
    exitCode = runCheck(opts: opts)
case "e2e", "rollback", "permission-error":
    exitCode = runE2E(opts: opts)
case "apply-not-ready":
    exitCode = runApplyNotReady(opts: opts)
default:
    FileHandle.standardError.write(Data("unknown scenario: \(opts.scenario)\n".utf8))
    exitCode = 64
}
exit(exitCode)
