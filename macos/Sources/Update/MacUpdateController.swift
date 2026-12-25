// GitHub Releases auto-updater for VJVision on macOS.
//
// Behaviour mirrors src/update/updater.{h,cpp}: background/manual check ->
// semver compare with the current version -> pick the macOS arm64 ZIP asset ->
// stream it to <dataDir>/update-cache -> verify size + GitHub's sha256 digest
// -> wait for the user to confirm "restart & update" -> run the /bin/sh helper
// (which waits for this PID, extracts the ZIP into staging beside the app,
// backs up the old bundle as VJVision.previous.app, swaps the new bundle in and
// opens it) -> the app quits.
//
// It never restarts the app on its own: an update must not interrupt a live
// DJ set. The helper is launched and preflighted (staging folder created, ready
// marker written) before `onApply` asks the app to terminate.
//
// User data lives in ~/Library/Application Support/VJVision (or
// VJVISION_DATA_DIR) and is never touched by the helper; only the .app bundle
// is replaced. There is no UAC equivalent: /Applications is usually writable
// by the logged-in user; if the app folder is not writable the helper fails
// with a clear error and the app keeps running (no administrator prompt).

import AppKit
import CryptoKit
import Foundation

public enum UpdateStatus: String {
    case idle
    case checking
    case upToDate
    case available
    case downloading
    case ready
    case error
    case applying
}

public final class MacUpdateController: NSObject, URLSessionDataDelegate {
    private static let defaultFeedURL = UpdateVersioning.releasesAPI
    private static let maxNotesLength = 12000

    // MARK: - Configuration

    /// Folder containing the running VJVision.app (e.g. /Applications).
    public let appDir: String
    /// Name of the running app bundle inside `appDir` (normally VJVision.app).
    public let appBundleName: String
    /// Folder holding VJVision.db, VJVision_prefs.json, console.log, update-cache.
    public let dataDir: String
    public let currentVersion: String
    public let cacheDir: String
    public let feedURLString: String
    public let allowInsecure: Bool
    public let taskUserAgent: String

    // MARK: - Callbacks (set before calling check; always delivered on main)

    private let callbackLock = NSLock()
    private var _onState: (([String: Any]) -> Void)?
    private var _onLog: ((String) -> Void)?
    private var _onApply: (() -> Void)?

    /// Snapshot updates (status/progress/ready/error...). Delivered on the main queue.
    public var onState: (([String: Any]) -> Void)? {
        get { callbackLock.lock(); defer { callbackLock.unlock() }; return _onState }
        set { callbackLock.lock(); _onState = newValue; callbackLock.unlock() }
    }
    /// Log lines, already prefixed "[update] ". Delivered on the main queue.
    public var onLog: ((String) -> Void)? {
        get { callbackLock.lock(); defer { callbackLock.unlock() }; return _onLog }
        set { callbackLock.lock(); _onLog = newValue; callbackLock.unlock() }
    }
    /// Called on the main queue after the helper is launched and waiting for
    /// this PID. The app should terminate (AppModel: NSApp.terminate(nil)).
    public var onApply: (() -> Void)? {
        get { callbackLock.lock(); defer { callbackLock.unlock() }; return _onApply }
        set { callbackLock.lock(); _onApply = newValue; callbackLock.unlock() }
    }

    // MARK: - State (only mutated on stateQueue; snapshot() reads the lock-protected cache)

    private let stateQueue: DispatchQueue
    private var session: URLSession!
    private let snapshotLock = NSLock()
    private var cachedSnapshot: [String: Any] = [:]

    private let startupLock = NSLock()
    private var startupCheckScheduled = false

    private var status: UpdateStatus = .idle
    private var message = ""
    private var error = ""
    private var checkedAt = ""
    private var manual = false

    // Release under consideration.
    private var latest = ""
    private var tag = ""
    private var releaseName = ""
    private var releaseNotes = ""
    private var releaseURL = ""
    private var publishedAt = ""

    // Selected asset / download.
    private var assetName = ""
    private var assetURL = ""
    private var assetSHA256 = ""
    private var assetSize: Int64 = 0
    private var downloaded: Int64 = 0
    private var progress: Double = 0
    private var lastProgressPct = -1
    private var localZip = ""

    private enum ActiveKind { case none, check, download }
    private var activeTask: URLSessionDataTask?
    private var activeKind: ActiveKind = .none

    private var checkData = Data()
    private var checkFailure: String?

    private var downloadHandle: FileHandle?
    private var downloadPartPath = ""
    private var downloadBytes: Int64 = 0
    private var downloadExpected: Int64 = 0
    private var downloadFailure: String?

    private var helperProcess: Process?

    private struct HelperError: Error, LocalizedError {
        let reason: String
        var errorDescription: String? { reason }
    }

    // MARK: - Init / teardown

    /// - Parameters:
    ///   - appDir: folder containing the running VJVision.app (not the .app itself).
    ///   - dataDir: VJVision data folder (same value as Preferences.dataDir).
    ///   - currentVersion: defaults to Info.plist CFBundleShortVersionString, then "3.0.0".
    ///   - feedURL: defaults to VJVISION_UPDATE_FEED_URL, then GitHub Releases API.
    ///   - appBundleName: name of the running bundle inside appDir; defaults to "VJVision.app".
    public init(appDir: String,
                dataDir: String,
                currentVersion: String? = nil,
                feedURL: String? = nil,
                appBundleName: String = "VJVision.app") {
        let env = ProcessInfo.processInfo.environment
        self.appDir = URL(fileURLWithPath: appDir).standardizedFileURL.path
        let bundleName = appBundleName.trimmingCharacters(in: .whitespacesAndNewlines)
        if bundleName.isEmpty || bundleName == "." || bundleName == ".." || bundleName.contains("/") {
            self.appBundleName = "VJVision.app"
        } else {
            self.appBundleName = bundleName
        }
        self.dataDir = URL(fileURLWithPath: dataDir).standardizedFileURL.path
        self.cacheDir = (self.dataDir as NSString).appendingPathComponent("update-cache")

        let plistVersion = (Bundle.main.object(forInfoDictionaryKey: "CFBundleShortVersionString") as? String) ?? ""
        let chosenVersion = currentVersion ?? (plistVersion.isEmpty ? "3.0.0" : plistVersion)
        let trimmedVersion = chosenVersion.trimmingCharacters(in: .whitespacesAndNewlines)
        self.currentVersion = trimmedVersion.isEmpty ? "3.0.0" : trimmedVersion

        let envFeed = (env["VJVISION_UPDATE_FEED_URL"] ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
        let explicitFeed = (feedURL ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
        let chosenFeed = !explicitFeed.isEmpty ? explicitFeed : (!envFeed.isEmpty ? envFeed : Self.defaultFeedURL)
        self.feedURLString = chosenFeed

        let insecureFlag = (env["VJVISION_UPDATE_ALLOW_INSECURE"] ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
        self.allowInsecure = insecureFlag == "1" || insecureFlag.lowercased() == "true"
        self.taskUserAgent = "VJVision/\(self.currentVersion) (+https://github.com/\(UpdateVersioning.repoSlug))"

        let queue = DispatchQueue(label: "com.vjvision.update.state.\(UUID().uuidString)")
        self.stateQueue = queue
        super.init()

        try? FileManager.default.createDirectory(atPath: self.cacheDir, withIntermediateDirectories: true)

        let config = URLSessionConfiguration.ephemeral
        config.timeoutIntervalForRequest = 30
        config.timeoutIntervalForResource = 900
        config.requestCachePolicy = .reloadIgnoringLocalCacheData
        config.httpCookieAcceptPolicy = .never
        config.urlCache = nil
        let delegateQueue = OperationQueue()
        delegateQueue.name = "com.vjvision.update.network"
        delegateQueue.maxConcurrentOperationCount = 1
        delegateQueue.underlyingQueue = queue
        self.session = URLSession(configuration: config, delegate: self, delegateQueue: delegateQueue)

        self.cachedSnapshot = self.buildSnapshot()
    }

    deinit {
        activeTask?.cancel()
        if let handle = downloadHandle { try? handle.close() }
        session?.invalidateAndCancel()
    }

    // MARK: - Public API

    /// Latest emitted snapshot. Safe from any thread. `installed` is always
    /// false on macOS (there is no installed edition / UAC path).
    public func snapshot() -> [String: Any] {
        snapshotLock.lock()
        defer { snapshotLock.unlock() }
        return cachedSnapshot
    }

    /// Checks GitHub Releases. `manual == true` is a user-initiated check;
    /// `manual == false` is the silent startup check (exposed in snapshot.manual).
    /// Ignored while a check/download/apply is already in flight.
    public func check(manual: Bool = false) {
        stateQueue.sync { self.checkOnQueue(manual: manual) }
    }

    /// One-shot convenience for the startup check: runs `check(manual: false)`
    /// after `delay` seconds on the main queue, but only if the controller is
    /// still idle (a manual check in the meantime wins). Safe to call twice.
    public func scheduleStartupCheck(delay: TimeInterval = 1.8) {
        startupLock.lock()
        if startupCheckScheduled {
            startupLock.unlock()
            return
        }
        startupCheckScheduled = true
        startupLock.unlock()
        let d = max(0, delay)
        DispatchQueue.main.asyncAfter(deadline: .now() + d) { [weak self] in
            guard let self else { return }
            self.stateQueue.sync {
                if self.status == .idle && self.activeTask == nil {
                    self.checkOnQueue(manual: false)
                }
            }
        }
    }

    /// Only valid in `ready`: spawns the helper, waits for its preflight
    /// handshake, then asks the app to quit via `onApply` so the helper can
    /// replace the bundle. Returns false on failure (state becomes `error`
    /// and the app keeps running). Never applies automatically.
    @discardableResult
    public func applyAndRestart() -> Bool {
        stateQueue.sync { self.applyOnQueue() }
    }

    /// URL opened by `updateOpenPage`: the release's github.com html_url when
    /// it is newer and whitelisted, otherwise the GitHub Releases list.
    public func releasePageURL() -> URL {
        let snap = snapshot()
        if let s = snap["htmlUrl"] as? String, let url = URL(string: s) {
            return url
        }
        return URL(string: UpdateVersioning.releasesPage)!
    }

    /// Opens `releasePageURL()` in the default browser (whitelist enforced).
    public func openReleasePage() {
        let url = releasePageURL()
        if Thread.isMainThread {
            _ = NSWorkspace.shared.open(url)
        } else {
            DispatchQueue.main.async { _ = NSWorkspace.shared.open(url) }
        }
    }

    // MARK: - Snapshot

    private func buildSnapshot() -> [String: Any] {
        let latestOut = latest.isEmpty ? currentVersion : latest
        let htmlUrl = UpdateVersioning.safeReleasePageURL(
            htmlUrl: releaseURL, latest: latest, current: currentVersion
        ).absoluteString
        return [
            "status": status.rawValue,
            "current": currentVersion,
            "latest": latestOut,
            "tag": tag,
            "name": releaseName,
            "notes": releaseNotes,
            "htmlUrl": htmlUrl,
            "publishedAt": publishedAt,
            "assetName": assetName,
            "assetSize": assetSize,
            "downloaded": downloaded,
            "progress": progress,
            "sha256": assetSHA256,
            "message": message,
            "error": error,
            "manual": manual,
            // macOS has no installed edition / UAC helper; keep the shared UI's
            // PORTABLE mode honest (lead decision 2026-12-25).
            "installed": false,
            "checkedAt": checkedAt,
            "source": UpdateVersioning.repoSlug,
        ]
    }

    /// Must be called on stateQueue (or during init before any task exists).
    private func publish(notify: Bool = true) {
        let snap = buildSnapshot()
        snapshotLock.lock()
        cachedSnapshot = snap
        snapshotLock.unlock()
        guard notify, let cb = onState else { return }
        DispatchQueue.main.async { cb(snap) }
    }

    private func logLine(_ line: String) {
        guard let cb = onLog else { return }
        let text = "[update] " + line
        DispatchQueue.main.async { cb(text) }
    }

    // MARK: - Check

    private func checkOnQueue(manual: Bool) {
        if status == .checking || status == .downloading || status == .applying { return }
        self.manual = manual
        cancelActiveTask()
        error = ""
        let url: URL
        if let parsed = URL(string: feedURLString),
           let scheme = parsed.scheme?.lowercased(),
           let host = parsed.host, !host.isEmpty,
           scheme == "https" || (allowInsecure && scheme == "http") {
            url = parsed
        } else {
            fail("update feed must be HTTPS")
            return
        }
        status = .checking
        message = "Checking GitHub Releases…"
        publish()
        logLine("checking GitHub Releases (\(feedURLString))")

        var request = URLRequest(url: url)
        request.httpMethod = "GET"
        request.timeoutInterval = 20
        request.cachePolicy = .reloadIgnoringLocalCacheData
        request.setValue(taskUserAgent, forHTTPHeaderField: "User-Agent")
        request.setValue("application/vnd.github+json", forHTTPHeaderField: "Accept")

        let task = session.dataTask(with: request)
        activeTask = task
        activeKind = .check
        checkData = Data()
        checkFailure = nil
        task.resume()
    }

    private func handleCheckFinished(task: URLSessionTask, data: Data, error: Error?) {
        let http = (task.response as? HTTPURLResponse)?.statusCode ?? 0
        if let preset = checkFailure {
            fail("GitHub check failed: \(preset)")
            return
        }
        if let error = error {
            var detail = error.localizedDescription
            if http > 0 { detail += " (HTTP \(http))" }
            if let gh = githubErrorMessage(data) { detail += " — \(gh)" }
            fail("GitHub check failed: \(detail)")
            return
        }
        if !(200..<300).contains(http) {
            var detail = http > 0 ? "HTTP \(http)" : "unknown network error"
            if let gh = githubErrorMessage(data) { detail += " — \(gh)" }
            fail("GitHub check failed: \(detail)")
            return
        }
        let parsed: Any
        do {
            parsed = try JSONSerialization.jsonObject(with: data)
        } catch {
            fail("GitHub API returned invalid JSON")
            return
        }
        var releases: [[String: Any]] = []
        if let arr = parsed as? [[String: Any]] {
            releases = arr
        } else if let obj = parsed as? [String: Any] {
            releases = [obj]
        }
        // Scalar JSON (string/number/null) yields no releases, like Qt's
        // QJsonDocument::isArray()/isObject() checks in updater.cpp.

        var best: [String: Any]?
        var bestNormalized = ""
        for release in releases {
            if (release["draft"] as? Bool) == true { continue }
            if (release["prerelease"] as? Bool) == true { continue }
            let rawTag = (release["tag_name"] as? String) ?? ""
            guard let semver = UpdateVersioning.parse(rawTag) else { continue }
            _ = semver
            let normalized = UpdateVersioning.normalize(rawTag)
            if let existing = best {
                let existingTag = (existing["tag_name"] as? String) ?? ""
                let existingNormalized = UpdateVersioning.normalize(existingTag)
                if UpdateVersioning.compare(normalized, existingNormalized) > 0 {
                    best = release
                    bestNormalized = normalized
                }
            } else {
                best = release
                bestNormalized = normalized
            }
        }
        guard let best else {
            fail("no stable GitHub Release found")
            return
        }
        _ = bestNormalized

        checkedAt = Self.iso8601Now()
        tag = (best["tag_name"] as? String) ?? ""
        latest = UpdateVersioning.normalize(tag)
        releaseName = (best["name"] as? String) ?? ""
        if releaseName.isEmpty { releaseName = "VJVision \(latest)" }
        var notes = (best["body"] as? String) ?? ""
        if notes.count > Self.maxNotesLength {
            notes = String(notes.prefix(Self.maxNotesLength)) + "\n…"
        }
        releaseNotes = notes
        releaseURL = (best["html_url"] as? String) ?? ""
        publishedAt = (best["published_at"] as? String) ?? ""

        assetName = ""
        assetURL = ""
        assetSHA256 = ""
        assetSize = 0
        downloaded = 0
        progress = 0
        lastProgressPct = -1
        localZip = ""

        if UpdateVersioning.compare(latest, currentVersion) <= 0 {
            message = "VJVision \(currentVersion) is up to date (latest stable: v\(latest))."
            status = .upToDate
            publish()
            logLine("up to date: local \(currentVersion), GitHub latest v\(latest)")
            return
        }

        let assets = (best["assets"] as? [[String: Any]]) ?? []
        guard let chosen = UpdateVersioning.pickMacOSArm64Asset(from: assets, latest: latest) else {
            fail("Release v\(latest) has no macOS arm64 zip asset")
            return
        }
        assetName = (chosen["name"] as? String) ?? ""
        assetURL = (chosen["browser_download_url"] as? String) ?? ""
        assetSize = (chosen["size"] as? NSNumber)?.int64Value ?? 0
        assetSHA256 = UpdateVersioning.parseDigest(chosen["digest"] as? String) ?? ""

        let validAssetURL: Bool
        if let u = URL(string: assetURL),
           let scheme = u.scheme?.lowercased(),
           let host = u.host, !host.isEmpty {
            validAssetURL = scheme == "https" || (allowInsecure && scheme == "http")
        } else {
            validAssetURL = false
        }
        if !validAssetURL {
            fail("Release asset has no HTTPS download URL")
            return
        }

        let safeName = UpdateVersioning.safeCacheFileName(assetName)
        let cachePath = (cacheDir as NSString).appendingPathComponent(safeName)

        if let attrs = try? FileManager.default.attributesOfItem(atPath: cachePath),
           let cachedSize = (attrs[.size] as? NSNumber)?.int64Value,
           assetSize <= 0 || cachedSize == assetSize {
            if let actual = Self.sha256File(cachePath),
               assetSHA256.isEmpty || actual == assetSHA256 {
                localZip = cachePath
                downloaded = cachedSize
                progress = 1.0
                lastProgressPct = 100
                message = "Update v\(latest) already downloaded and verified."
                status = .ready
                publish()
                logLine("cached update v\(latest) verified (\(cachedSize) bytes)")
                return
            }
            // Stale/corrupt cache: remove it so the fresh download cannot be
            // confused with it, then download again.
            logLine("warning: cached update failed verification; downloading again")
            try? FileManager.default.removeItem(atPath: cachePath)
        }

        message = "Update v\(latest) available — downloading…"
        status = .available
        publish()
        let shaText = assetSHA256.isEmpty ? "(not provided; size check only)" : assetSHA256
        logLine("new version v\(latest) (local \(currentVersion)): asset \(assetName), \(assetSize) bytes, sha256=\(shaText)")

        stateQueue.async { [weak self] in
            guard let self, self.status == .available else { return }
            self.startDownloadOnQueue()
        }
    }

    private func githubErrorMessage(_ data: Data) -> String? {
        guard let obj = try? JSONSerialization.jsonObject(with: data) as? [String: Any],
              let msg = obj["message"] as? String, !msg.isEmpty else { return nil }
        return msg
    }

    private static func iso8601Now() -> String {
        let formatter = ISO8601DateFormatter()
        formatter.formatOptions = [.withInternetDateTime]
        formatter.timeZone = TimeZone(secondsFromGMT: 0)
        return formatter.string(from: Date())
    }

    // MARK: - Download

    private func startDownloadOnQueue() {
        guard status == .available, !assetURL.isEmpty, let url = URL(string: assetURL) else { return }
        let fm = FileManager.default
        try? fm.createDirectory(atPath: cacheDir, withIntermediateDirectories: true)
        let zipPath = (cacheDir as NSString).appendingPathComponent(UpdateVersioning.safeCacheFileName(assetName))
        let partPath = zipPath + ".part"
        try? fm.removeItem(atPath: partPath)
        guard fm.createFile(atPath: partPath, contents: nil, attributes: [.posixPermissions: 0o600]) else {
            fail("cannot create update download file: \(partPath)")
            return
        }
        do {
            downloadHandle = try FileHandle(forWritingTo: URL(fileURLWithPath: partPath))
        } catch {
            try? fm.removeItem(atPath: partPath)
            fail("cannot create update download file: \(error.localizedDescription)")
            return
        }
        localZip = zipPath
        downloaded = 0
        progress = 0
        lastProgressPct = -1
        downloadBytes = 0
        downloadExpected = 0
        downloadPartPath = partPath
        downloadFailure = nil

        status = .downloading
        message = "Downloading update v\(latest)…"
        publish()
        logLine("downloading \(assetURL)")

        var request = URLRequest(url: url)
        request.httpMethod = "GET"
        request.timeoutInterval = 45
        request.cachePolicy = .reloadIgnoringLocalCacheData
        request.setValue(taskUserAgent, forHTTPHeaderField: "User-Agent")

        let task = session.dataTask(with: request)
        activeTask = task
        activeKind = .download
        task.resume()
    }

    private func finishDownload(task: URLSessionTask, error: Error?) {
        let fm = FileManager.default
        let partPath = downloadPartPath
        let zipPath = localZip
        downloadPartPath = ""
        if let handle = downloadHandle {
            try? handle.close()
            downloadHandle = nil
        }
        func removePart() {
            if !partPath.isEmpty { try? fm.removeItem(atPath: partPath) }
        }

        if let preset = downloadFailure {
            downloadFailure = nil
            removePart()
            fail(preset)
            return
        }
        let http = (task.response as? HTTPURLResponse)?.statusCode ?? 0
        if let error = error {
            removePart()
            var detail = error.localizedDescription
            if http > 0 { detail += " (HTTP \(http))" }
            fail("update download failed: \(detail)")
            return
        }
        if !(200..<300).contains(http) {
            removePart()
            fail("update download failed: HTTP \(http)")
            return
        }
        guard let attrs = try? fm.attributesOfItem(atPath: partPath),
              let size = (attrs[.size] as? NSNumber)?.int64Value else {
            removePart()
            fail("update download missing")
            return
        }
        if assetSize > 0 && size != assetSize {
            removePart()
            fail("update size mismatch: got \(size), expected \(assetSize)")
            return
        }
        if !assetSHA256.isEmpty {
            guard let actual = Self.sha256File(partPath) else {
                removePart()
                fail("update verification failed: cannot read update package")
                return
            }
            if actual != assetSHA256 {
                removePart()
                fail("SHA-256 mismatch: got \(actual), expected \(assetSHA256)")
                return
            }
        } else {
            logLine("warning: GitHub did not provide a sha256 digest; only size was verified")
        }

        // Finalize: remove any stale cache file, then atomically rename .part.
        try? fm.removeItem(atPath: zipPath)
        do {
            try fm.moveItem(atPath: partPath, toPath: zipPath)
        } catch {
            removePart()
            fail("cannot finalize update package")
            return
        }
        let finalSize = ((try? fm.attributesOfItem(atPath: zipPath))?[.size] as? NSNumber)?.int64Value ?? size
        downloaded = finalSize
        progress = 1.0
        lastProgressPct = 100
        status = .ready
        message = "Update v\(latest) downloaded and verified (SHA-256)."
        publish()
        logLine("update v\(latest) downloaded & verified (\(finalSize) bytes) -> \(zipPath)")
    }

    private static func sha256File(_ path: String) -> String? {
        guard let handle = FileHandle(forReadingAtPath: path) else { return nil }
        defer { try? handle.close() }
        var hasher = SHA256()
        while true {
            let chunk: Data?
            do {
                chunk = try handle.read(upToCount: 1024 * 1024)
            } catch {
                return nil
            }
            guard let chunk, !chunk.isEmpty else { break }
            hasher.update(data: chunk)
        }
        return hasher.finalize().map { String(format: "%02x", $0) }.joined()
    }

    // MARK: - Apply

    private func applyOnQueue() -> Bool {
        let fm = FileManager.default
        guard status == .ready, !localZip.isEmpty, fm.fileExists(atPath: localZip) else {
            fail("no verified update package is ready")
            return false
        }
        let size = ((try? fm.attributesOfItem(atPath: localZip))?[.size] as? NSNumber)?.int64Value ?? 0
        guard assetSize > 0, size == assetSize else {
            fail("update package size changed; re-check for updates")
            return false
        }
        if !assetSHA256.isEmpty {
            guard let actual = Self.sha256File(localZip), actual == assetSHA256 else {
                fail("update package failed SHA-256 verification; re-check for updates")
                return false
            }
        }

        status = .applying
        message = "Launching update helper — VJVision will restart…"
        publish()
        logLine("applying update v\(latest) (\(localZip))")

        do {
            try launchHelperAndWaitForReady()
        } catch {
            let reason = (error as? HelperError)?.reason ?? error.localizedDescription
            let cleaned = reason.count > 700 ? String(reason.prefix(700)) + "…" : reason
            fail("update helper failed: \(cleaned)")
            return false
        }

        logLine("update helper started; closing VJVision for replacement")
        let applyCallback = onApply
        // The helper is already waiting for this PID (ready handshake above),
        // so a short delay is enough to let the UI paint "applying".
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.35) {
            applyCallback?()
        }
        return true
    }

    private func launchHelperAndWaitForReady() throws {
        let fm = FileManager.default
        try fm.createDirectory(atPath: cacheDir, withIntermediateDirectories: true)

        let scriptPath = (cacheDir as NSString).appendingPathComponent("apply-update.sh")
        let logPath = (cacheDir as NSString).appendingPathComponent("apply.log")
        let readyPath = (cacheDir as NSString).appendingPathComponent("apply.ready")
        let errPath = (cacheDir as NSString).appendingPathComponent("apply-error.txt")
        let metaPath = (cacheDir as NSString).appendingPathComponent("apply-update.json")
        let appPath = (appDir as NSString).appendingPathComponent(appBundleName)
        let oldPid = ProcessInfo.processInfo.processIdentifier

        do {
            try UpdateApplyHelperScript.source.write(toFile: scriptPath, atomically: true, encoding: .utf8)
        } catch {
            throw HelperError(reason: "cannot write update helper: \(error.localizedDescription)")
        }
        try? fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: scriptPath)

        let meta: [String: Any] = [
            "oldPid": Int(oldPid),
            "zip": localZip,
            "appPath": appPath,
            "appDir": appDir,
            "logPath": logPath,
            "readyPath": readyPath,
            "errorPath": errPath,
            "helper": scriptPath,
            "createdAt": Self.iso8601Now(),
        ]
        if let data = try? JSONSerialization.data(withJSONObject: meta, options: [.prettyPrinted, .sortedKeys]) {
            try? data.write(to: URL(fileURLWithPath: metaPath), options: .atomic)
        }
        try? fm.removeItem(atPath: readyPath)
        try? fm.removeItem(atPath: errPath)

        if !fm.fileExists(atPath: logPath) {
            fm.createFile(atPath: logPath, contents: nil)
        }
        if !fm.isWritableFile(atPath: logPath) {
            throw HelperError(reason: "cannot write apply log: \(logPath)")
        }

        let process = Process()
        process.executableURL = URL(fileURLWithPath: "/bin/sh")
        process.arguments = [
            scriptPath, "\(oldPid)", localZip, appPath, logPath, readyPath, errPath,
        ]
        process.currentDirectoryURL = URL(fileURLWithPath: cacheDir)
        process.standardInput = FileHandle.nullDevice
        // The helper itself redirects stdout/stderr to apply.log with O_APPEND
        // (exec >> "$LOG" 2>&1). Keeping the parent out of that file avoids two
        // open file descriptions overwriting each other's log lines.
        process.standardOutput = FileHandle.nullDevice
        process.standardError = FileHandle.nullDevice
        do {
            try process.run()
        } catch {
            throw HelperError(reason: "could not start the update helper: \(error.localizedDescription)")
        }

        // Preflight handshake: the helper creates the staging folder beside the
        // app and writes `<cache>/apply.ready` before waiting for our PID. Only
        // after that do we ask the app to quit, so permission/setup errors leave
        // the running app untouched in status `error`.
        let deadline = Date().addingTimeInterval(8.0)
        var ready = false
        while Date() < deadline {
            if fm.fileExists(atPath: readyPath) { ready = true; break }
            if !process.isRunning { break }
            usleep(50_000)
        }
        if !ready {
            if process.isRunning {
                process.terminate()
                let killDeadline = Date().addingTimeInterval(1.0)
                while process.isRunning && Date() < killDeadline { usleep(50_000) }
                if process.isRunning { kill(process.processIdentifier, SIGKILL) }
            }
            var reason = ""
            if let text = try? String(contentsOfFile: errPath, encoding: .utf8) {
                reason = text.trimmingCharacters(in: .whitespacesAndNewlines)
            }
            if reason.isEmpty,
               let text = try? String(contentsOfFile: logPath, encoding: .utf8) {
                let lines = text.split(separator: "\n").map(String.init)
                if let lastError = lines.last(where: { $0.contains(" ERROR ") }) {
                    reason = String(lastError.suffix(500))
                }
            }
            if reason.isEmpty {
                if process.isRunning {
                    reason = "update helper did not become ready within 8s"
                } else {
                    reason = "update helper exited before becoming ready (status \(process.terminationStatus))"
                }
            }
            throw HelperError(reason: reason)
        }
        helperProcess = process
    }

    // MARK: - Helpers

    private func cleanupDownloadArtifacts() {
        if let handle = downloadHandle {
            try? handle.close()
            downloadHandle = nil
        }
        if !downloadPartPath.isEmpty {
            try? FileManager.default.removeItem(atPath: downloadPartPath)
            downloadPartPath = ""
        }
    }

    private func cancelActiveTask() {
        if let task = activeTask {
            activeTask = nil
            activeKind = .none
            task.cancel()
        } else {
            activeKind = .none
        }
        checkData = Data()
        checkFailure = nil
        downloadFailure = nil
        cleanupDownloadArtifacts()
    }

    private func fail(_ text: String) {
        if let task = activeTask {
            activeTask = nil
            activeKind = .none
            task.cancel()
        }
        checkData = Data()
        checkFailure = nil
        downloadFailure = nil
        cleanupDownloadArtifacts()
        localZip = ""
        downloadExpected = 0
        status = .error
        error = text
        message = text
        publish()
        logLine("error: \(text)")
    }

    // MARK: - URLSessionDataDelegate

    public func urlSession(_ session: URLSession,
                           dataTask: URLSessionDataTask,
                           didReceive response: URLResponse,
                    completionHandler: @escaping (URLSession.ResponseDisposition) -> Void) {
        guard dataTask === activeTask else {
            completionHandler(.cancel)
            return
        }
        switch activeKind {
        case .download:
            let http = (response as? HTTPURLResponse)?.statusCode ?? 0
            guard (200..<300).contains(http) else {
                downloadFailure = "update download failed: HTTP \(http)"
                completionHandler(.cancel)
                return
            }
            let announced: Int64 = {
                if response.expectedContentLength > 0 { return response.expectedContentLength }
                if let header = (response as? HTTPURLResponse)?.value(forHTTPHeaderField: "Content-Length"),
                   let n = Int64(header.trimmingCharacters(in: .whitespaces)) , n > 0 {
                    return n
                }
                return -1
            }()
            if assetSize > 0 && announced > 0 && announced != assetSize {
                downloadFailure = "update size mismatch: server announced \(announced), expected \(assetSize)"
                completionHandler(.cancel)
                return
            }
            if assetSize <= 0 && announced > 0 {
                assetSize = announced
            }
            downloadExpected = assetSize > 0 ? assetSize : (announced > 0 ? announced : 0)
            completionHandler(.allow)
        case .check:
            completionHandler(.allow)
        case .none:
            completionHandler(.cancel)
        }
    }

    public func urlSession(_ session: URLSession, dataTask: URLSessionDataTask, didReceive data: Data) {
        guard dataTask === activeTask else { return }
        switch activeKind {
        case .check:
            let limit = 8 * 1024 * 1024
            if checkData.count + data.count > limit {
                checkFailure = "GitHub API response too large"
                dataTask.cancel()
                return
            }
            checkData.append(data)
        case .download:
            guard let handle = downloadHandle else { return }
            do {
                try handle.write(contentsOf: data)
            } catch {
                downloadFailure = "cannot write update download file: \(error.localizedDescription)"
                dataTask.cancel()
                return
            }
            downloadBytes += Int64(data.count)
            downloaded = downloadBytes
            let known = downloadExpected > 0 ? downloadExpected : 0
            let ratio = known > 0 ? min(1.0, max(0.0, Double(downloadBytes) / Double(known))) : 0.0
            progress = ratio
            let pct = Int(ratio * 100.0)
            if pct != lastProgressPct {
                lastProgressPct = pct
                publish()
            } else {
                // Keep snapshot().downloaded fresh without spamming onState.
                publish(notify: false)
            }
        case .none:
            break
        }
    }

    public func urlSession(_ session: URLSession, task: URLSessionTask, didCompleteWithError error: Error?) {
        guard task === activeTask else { return }
        let kind = activeKind
        activeTask = nil
        activeKind = .none
        switch kind {
        case .check:
            let data = checkData
            checkData = Data()
            let preset = checkFailure
            checkFailure = nil
            handleCheckFinished(task: task, data: data, error: error, presetFailure: preset)
        case .download:
            finishDownload(task: task, error: error)
        case .none:
            break
        }
    }

    public func urlSession(_ session: URLSession,
                           task: URLSessionTask,
                           willPerformHTTPRedirection response: HTTPURLResponse,
                    newRequest request: URLRequest,
                    completionHandler: @escaping (URLRequest?) -> Void) {
        // `NoLessSafeRedirectPolicy` equivalent: allow https -> https, and
        // http only when the test-only insecure override is on. Block
        // https -> http downgrades (and any non-HTTP scheme).
        guard let scheme = request.url?.scheme?.lowercased(),
              scheme == "https" || (allowInsecure && scheme == "http") else {
            completionHandler(nil)
            return
        }
        completionHandler(request)
    }

    // `handleCheckFinished` needs the preset failure (response too large) for
    // symmetry with the download path; the public delegate method above calls
    // this overload.
    private func handleCheckFinished(task: URLSessionTask, data: Data, error: Error?, presetFailure: String?) {
        if let presetFailure {
            fail("GitHub check failed: \(presetFailure)")
            return
        }
        handleCheckFinished(task: task, data: data, error: error)
    }
}
