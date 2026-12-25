import Foundation

struct AudioDevice: Equatable {
    let index: Int
    let id: String
    let name: String
    let shortName: String
    let isLoopback: Bool

    init?(dictionary: [String: Any]) {
        guard let index = (dictionary["index"] as? NSNumber)?.intValue else { return nil }
        let id = (dictionary["id"] as? String) ?? ""
        let name = (dictionary["name"] as? String) ?? "Audio Input"
        let shortName = (dictionary["shortName"] as? String) ?? name
        let loopback = (dictionary["isLoopback"] as? NSNumber)?.boolValue ?? false
        self.index = index
        self.id = id
        self.name = name
        self.shortName = shortName
        self.isLoopback = loopback
    }

    var snapshot: [String: Any] {
        ["index": index, "id": id, "name": name, "shortName": shortName, "isLoopback": isLoopback]
    }
}

/// macOS counterpart of src/ui/prefs.h. It uses the same JSON keys as the
/// Windows build so an existing VJVision_prefs.json can be migrated by hand.
struct Preferences {
    let dataDir: URL

    var musicDir = ""
    var deviceIdx = -1
    var deviceId = ""
    var standbyPath = ""
    var bgVideoPath = ""
    var bgMode = 0
    var fxTexture = -1
    var performanceMode = 0
    var bgOverlayDepth = 0.5
    var bgColor = "#000000"
    var language = "zh"
    var vizMode = 0
    var djName = "VJVISION"
    var proLinkOn = false
    var logoSizeStandby = 1.0
    var logoSizePlaying = 0.30
    var prefsVersion = 3

    init(dataDir: URL) {
        self.dataDir = dataDir
        load()
    }

    static func resolveDataDir() -> URL {
        let env = ProcessInfo.processInfo.environment
        if let override = env["VJVISION_DATA_DIR"], !override.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty {
            return URL(fileURLWithPath: (override as NSString).expandingTildeInPath, isDirectory: true)
        }
        let fm = FileManager.default
        if let support = fm.urls(for: .applicationSupportDirectory, in: .userDomainMask).first {
            return support.appendingPathComponent("VJVision", isDirectory: true)
        }
        return fm.homeDirectoryForCurrentUser.appendingPathComponent(".vjvision", isDirectory: true)
    }

    var prefsURL: URL { dataDir.appendingPathComponent("VJVision_prefs.json") }
    var dbPath: String { dataDir.appendingPathComponent("VJVision.db").path }

    private static func text(_ o: [String: Any], _ key: String, _ fallback: String) -> String {
        (o[key] as? String) ?? fallback
    }

    mutating func load() {
        try? FileManager.default.createDirectory(at: dataDir, withIntermediateDirectories: true)
        guard let raw = try? Data(contentsOf: prefsURL),
              let any = try? JSONSerialization.jsonObject(with: raw),
              let o = any as? [String: Any] else { return }

        musicDir = Self.text(o, "musicDir", musicDir)
        deviceIdx = (o["deviceIdx"] as? NSNumber)?.intValue ?? deviceIdx
        deviceId = Self.text(o, "deviceId", deviceId)
        standbyPath = Self.text(o, "standbyPath", standbyPath)
        bgVideoPath = Self.text(o, "bgVideoPath", bgVideoPath)
        if let v = (o["bgMode"] as? NSNumber)?.intValue, v == 0 || v == 1 { bgMode = v }
        if let v = (o["fxTexture"] as? NSNumber)?.intValue, v >= -1 && v <= 2 { fxTexture = v }
        if let v = (o["performanceMode"] as? NSNumber)?.intValue, v >= 0 && v <= 3 { performanceMode = v }
        if let v = (o["vizMode"] as? NSNumber)?.intValue, v >= 0 && v <= 2 { vizMode = v }
        djName = Self.normalizeDJName((o["djName"] as? String) ?? "VJVISION")
        proLinkOn = (o["proLinkOn"] as? NSNumber)?.boolValue ?? proLinkOn
        if let v = o["bgOverlayDepth"] as? NSNumber { bgOverlayDepth = min(1.0, max(0.0, v.doubleValue)) }
        let color = Self.text(o, "bgColor", bgColor)
        if Self.isHexColor(color) { bgColor = color }
        let lang = Self.text(o, "language", language)
        if lang == "zh" || lang == "en" { language = lang }
        if let v = o["logoSizeStandby"] as? NSNumber, v.doubleValue >= 0.3, v.doubleValue <= 1.5 {
            logoSizeStandby = v.doubleValue
        }
        if let v = o["logoSizePlaying"] as? NSNumber, v.doubleValue >= 0.05, v.doubleValue <= 0.8 {
            logoSizePlaying = v.doubleValue
        }
        prefsVersion = 3
    }

    func save() {
        var o: [String: Any] = [
            "musicDir": musicDir,
            "deviceIdx": deviceIdx,
            "deviceId": deviceId,
            "standbyPath": standbyPath,
            "bgVideoPath": bgVideoPath,
            "bgMode": bgMode,
            "fxTexture": fxTexture,
            "prefsVersion": prefsVersion,
            "performanceMode": performanceMode,
            "bgOverlayDepth": bgOverlayDepth,
            "bgColor": bgColor,
            "language": language,
            "vizMode": vizMode,
            "djName": djName,
            "proLinkOn": proLinkOn,
            "logoSizeStandby": logoSizeStandby,
            "logoSizePlaying": logoSizePlaying,
        ]
        // Keep the Windows set complete even when a key has its default.
        o["prefsVersion"] = 3
        do {
            try FileManager.default.createDirectory(at: dataDir, withIntermediateDirectories: true)
            let data = try JSONSerialization.data(withJSONObject: o, options: [.prettyPrinted, .sortedKeys])
            try data.write(to: prefsURL, options: .atomic)
        } catch {
            NSLog("VJVision: unable to save preferences: \(error.localizedDescription)")
        }
    }

    var snapshot: [String: Any] {
        [
            "deviceId": deviceId, "deviceIdx": deviceIdx,
            "musicDir": musicDir, "standbyPath": standbyPath, "bgVideoPath": bgVideoPath,
            "bgMode": bgMode, "bgColor": bgColor, "bgOverlayDepth": bgOverlayDepth,
            "fxTexture": fxTexture, "performanceMode": performanceMode, "vizMode": vizMode,
            "djName": djName,
            "logoSizeStandby": logoSizeStandby, "logoSizePlaying": logoSizePlaying,
            "language": language,
        ]
    }

    /// Mirrors ConsoleBridge::applyPrefs / Prefs::load's djName cleaning:
    /// uppercase A-Z 0-9 + single spaces, trimmed, at most MAX_DJ=20 chars.
    static func normalizeDJName(_ raw: String) -> String {
        var s = raw.uppercased()
        s = String(s.unicodeScalars.filter { scalar in
            let v = scalar.value
            return (v >= 65 && v <= 90) || (v >= 48 && v <= 57) || v == 32
        }.map(Character.init))
        while s.contains("  ") { s = s.replacingOccurrences(of: "  ", with: " ") }
        s = s.trimmingCharacters(in: .whitespaces)
        if s.count > 20 { s = String(s.prefix(20)).trimmingCharacters(in: .whitespaces) }
        return s.isEmpty ? "VJVISION" : s
    }

    private static func isHexColor(_ s: String) -> Bool {
        guard s.count == 7, s.hasPrefix("#") else { return false }
        let rest = s.dropFirst()
        return rest.allSatisfy { c in
            (c >= "0" && c <= "9") || (c >= "a" && c <= "f") || (c >= "A" && c <= "F")
        }
    }

    /// Applies the subset of the WebView2 bridge's setPrefs schema that is
    /// meaningful on macOS. Returns true when a persisted value changed.
    @discardableResult
    mutating func apply(patch: [String: Any], devices: [AudioDevice], sessionRunning: Bool) -> Bool {
        var before = snapshot
        // A stable dictionary comparison is enough; values are JSON primitives.
        if let v = patch["language"] as? String, v == "zh" || v == "en" { language = v }
        if let v = patch["musicDir"] as? String { musicDir = v.trimmingCharacters(in: .whitespacesAndNewlines) }
        if let v = patch["standbyPath"] as? String { standbyPath = v.trimmingCharacters(in: .whitespacesAndNewlines) }
        if let v = patch["bgVideoPath"] as? String { bgVideoPath = v.trimmingCharacters(in: .whitespacesAndNewlines) }
        if let n = patch["bgMode"] as? NSNumber, n.intValue == 0 || n.intValue == 1 { bgMode = n.intValue }
        if let v = patch["bgColor"] as? String, Self.isHexColor(v) { bgColor = v }
        if let n = patch["bgOverlayDepth"] as? NSNumber { bgOverlayDepth = min(1.0, max(0.0, n.doubleValue)) }
        if let n = patch["fxTexture"] as? NSNumber, n.intValue >= -1, n.intValue <= 2 { fxTexture = n.intValue }
        if let n = patch["performanceMode"] as? NSNumber, n.intValue >= 0, n.intValue <= 3 { performanceMode = n.intValue }
        if let n = patch["vizMode"] as? NSNumber, n.intValue >= 0, n.intValue <= 2 { vizMode = n.intValue }
        if let v = patch["djName"] as? String { djName = Self.normalizeDJName(v) }
        if let n = patch["logoSizeStandby"] as? NSNumber { logoSizeStandby = min(1.5, max(0.3, n.doubleValue)) }
        if let n = patch["logoSizePlaying"] as? NSNumber { logoSizePlaying = min(0.8, max(0.05, n.doubleValue)) }
        if let v = patch["deviceId"] as? String, !sessionRunning {
            // The Windows bridge also refuses live device changes while a session runs.
            if let d = devices.first(where: { $0.id == v }) {
                deviceId = d.id
                deviceIdx = d.index
            } else {
                deviceId = ""
                deviceIdx = -1
            }
        }
        before["prefsVersion"] = 3
        let now = snapshot
        let beforeJSON = try? JSONSerialization.data(withJSONObject: before, options: [.sortedKeys])
        let nowJSON = try? JSONSerialization.data(withJSONObject: now, options: [.sortedKeys])
        if beforeJSON == nowJSON { return false }
        prefsVersion = 3
        save()
        return true
    }
}
