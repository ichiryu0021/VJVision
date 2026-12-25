// Pure, dependency-free helpers shared by the macOS auto-updater. They mirror
// the behaviour of src/update/updater.cpp (Windows) so both platforms agree on
// which GitHub Release is the newest and which asset is installable.

import Foundation

public struct UpdateSemVer: Equatable {
    public let major: Int
    public let minor: Int
    public let patch: Int
    public let prerelease: String
}

public enum UpdateVersioning {
    public static let repoSlug = "ichiryu0021/VJVision"
    public static let releasesAPI = "https://api.github.com/repos/ichiryu0021/VJVision/releases?per_page=20"
    public static let releasesPage = "https://github.com/ichiryu0021/VJVision/releases"

    /// Parses "v3.0.1", "3.0.1", "3.0", "3.0.1-beta.1+build" the same way as
    /// `parseSemVer` in updater.cpp: optional leading v, optional +build
    /// metadata, optional -prerelease suffix, 2 or 3 numeric components.
    public static func parse(_ raw: String) -> UpdateSemVer? {
        var s = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        if s.hasPrefix("v") || s.hasPrefix("V") { s.removeFirst() }
        if let plus = s.firstIndex(of: "+") { s = String(s[..<plus]) }
        var pre = ""
        if let dash = s.firstIndex(of: "-") {
            pre = String(s[s.index(after: dash)...])
            s = String(s[..<dash])
        }
        let parts = s.split(separator: ".", omittingEmptySubsequences: false).map(String.init)
        guard parts.count == 2 || parts.count == 3 else { return nil }
        func number(_ part: String) -> Int? {
            guard !part.isEmpty, part.allSatisfy({ $0.isASCII && $0.isNumber }) else { return nil }
            return Int(part)
        }
        guard let a = number(parts[0]), let b = number(parts[1]) else { return nil }
        let c: Int
        if parts.count == 3 {
            guard let parsed = number(parts[2]) else { return nil }
            c = parsed
        } else {
            c = 0
        }
        return UpdateSemVer(major: a, minor: b, patch: c, prerelease: pre)
    }

    /// "v3.0.1" -> "3.0.1"; invalid tags -> "".
    public static func normalize(_ tag: String) -> String {
        guard let v = parse(tag) else { return "" }
        var out = "\(v.major).\(v.minor).\(v.patch)"
        if !v.prerelease.isEmpty { out += "-\(v.prerelease)" }
        return out
    }

    /// Same ordering as `Updater::compareVersions`: stable > prerelease,
    /// prerelease suffixes compared case-insensitively; invalid input -> 0.
    public static func compare(_ a: String, _ b: String) -> Int {
        guard let va = parse(a), let vb = parse(b) else { return 0 }
        if va.major != vb.major { return va.major < vb.major ? -1 : 1 }
        if va.minor != vb.minor { return va.minor < vb.minor ? -1 : 1 }
        if va.patch != vb.patch { return va.patch < vb.patch ? -1 : 1 }
        let pa = va.prerelease.lowercased()
        let pb = vb.prerelease.lowercased()
        if pa == pb { return 0 }
        if pa.isEmpty { return 1 }
        if pb.isEmpty { return -1 }
        return pa < pb ? -1 : 1
    }

    /// True only for a macOS arm64 ZIP. Windows installers/zips, macOS x64,
    /// Linux, DMG/PKG and universal (non-arm64-labelled) archives are ignored.
    public static func isMacOSArm64ZipAsset(_ name: String) -> Bool {
        let lower = name.lowercased()
        guard lower.hasSuffix(".zip") else { return false }
        // "x64" also rejects "x86_64"; "amd64" rejects another x64 spelling.
        let rejected = [
            "windows", "win64", "win-x64", "win32", "linux", "installer",
            "x64", "x86_64", "amd64", "intel", "universal", ".exe", ".dmg", ".pkg",
        ]
        for token in rejected where lower.contains(token) { return false }
        let isMac = lower.contains("macos") || lower.contains("mac-os") || lower.contains("osx")
            || lower.contains("darwin") || lower.contains("mac-arm") || lower.contains("mac_arm")
        let isArm = lower.contains("arm64") || lower.contains("aarch64")
            || lower.contains("apple-silicon") || lower.contains("apple_silicon")
        return isMac && isArm
    }

    /// Picks the best macOS arm64 ZIP from a release's assets. Mirrors the
    /// Windows scoring: prefer an asset carrying the new version, then the
    /// canonical "macOS-arm64" spelling; ties keep the first asset.
    public static func pickMacOSArm64Asset(from assets: [[String: Any]], latest: String) -> [String: Any]? {
        var chosen: [String: Any]?
        var chosenScore = -1
        let version = latest.lowercased()
        for asset in assets {
            let name = asset["name"] as? String ?? ""
            guard isMacOSArm64ZipAsset(name) else { continue }
            let lower = name.lowercased()
            var score = 1
            if !version.isEmpty, lower.contains(version) { score += 2 }
            if lower.contains("macos") && lower.contains("arm64") { score += 2 }
            if lower.contains("macos-arm64") || lower.contains("macos_arm64") { score += 1 }
            if score > chosenScore {
                chosen = asset
                chosenScore = score
            }
        }
        return chosen
    }

    /// Extracts a lowercase 64-hex SHA-256 from GitHub's "sha256:<hex>"
    /// digest field. Returns nil when missing/malformed (caller then logs a
    /// warning and falls back to size verification, like the Windows updater).
    public static func parseDigest(_ raw: String?) -> String? {
        var s = (raw ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
        guard s.lowercased().hasPrefix("sha256:") else { return nil }
        s = String(s.dropFirst("sha256:".count)).lowercased()
        guard s.count == 64, s.allSatisfy({ $0.isASCII && ($0.isNumber || ($0 >= "a" && $0 <= "f")) }) else {
            return nil
        }
        return s
    }

    /// Basename sanitised for use inside `<dataDir>/update-cache`. Never
    /// returns a path component such as "." or "..".
    public static func safeCacheFileName(_ raw: String) -> String {
        let base = raw.split(whereSeparator: { $0 == "/" || $0 == "\\" }).last.map(String.init) ?? ""
        var out = ""
        for ch in base {
            if ch.isLetter || ch.isNumber || ch == "." || ch == "-" || ch == "_" {
                out.append(ch)
            }
        }
        if out.isEmpty || out == "." || out == ".." { return "update.zip" }
        return out
    }

    /// Returns the release's html_url only when it is a newer version and the
    /// URL is a safe github.com/ichiryu0021/VJVision page; otherwise the
    /// Releases list (same rule as `Updater::releasePageUrl`).
    public static func safeReleasePageURL(htmlUrl: String, latest: String, current: String) -> URL {
        let fallback = URL(string: releasesPage)!
        guard compare(latest, current) > 0, !htmlUrl.isEmpty,
              let url = URL(string: htmlUrl),
              let comps = URLComponents(url: url, resolvingAgainstBaseURL: false) else {
            return fallback
        }
        guard comps.scheme?.lowercased() == "https",
              comps.host?.lowercased() == "github.com",
              comps.port == nil,
              comps.user == nil,
              comps.password == nil else {
            return fallback
        }
        let path = comps.path.lowercased()
        let encodedPath = comps.percentEncodedPath.lowercased()
        // Reject dot segments: /ichiryu0021/VJVision/../../evil/releases would
        // otherwise resolve to a different GitHub page.
        let segments = path.split(separator: "/", omittingEmptySubsequences: false)
        guard !segments.contains(".."), !segments.contains(".") else { return fallback }
        guard path == "/ichiryu0021/vjvision" || path.hasPrefix("/ichiryu0021/vjvision/") else {
            return fallback
        }
        guard encodedPath == "/ichiryu0021/vjvision" || encodedPath.hasPrefix("/ichiryu0021/vjvision/") else {
            return fallback
        }
        return url
    }
}
