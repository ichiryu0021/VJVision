import AppKit
import Darwin

/// A per-data-directory advisory lock plus a convenience activation of an
/// already-running instance. The lock is held for the entire process lifetime.
final class SingleInstanceGuard {
    private var fd: Int32 = -1
    private let lockURL: URL

    init(dataDir: URL) {
        lockURL = dataDir.appendingPathComponent(".VJVision.lock")
        try? FileManager.default.createDirectory(at: dataDir, withIntermediateDirectories: true)
        fd = open(lockURL.path, O_CREAT | O_RDWR, 0o600)
        if fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) == 0 {
            let pid = "\(getpid())\n"
            _ = ftruncate(fd, 0)
            _ = pid.withCString { write(fd, $0, strlen($0)) }
            return
        }

        // Another instance owns the lock. Re-activate it when we can find its pid.
        if let text = try? String(contentsOf: lockURL, encoding: .utf8),
           let pid = pid_t(text.trimmingCharacters(in: .whitespacesAndNewlines)),
           let app = NSRunningApplication(processIdentifier: pid),
           app.processIdentifier != getpid() {
            app.activate(options: [.activateAllWindows])
        }
        if fd >= 0 { close(fd); fd = -1 }
    }

    deinit {
        if fd >= 0 {
            _ = flock(fd, LOCK_UN)
            close(fd)
        }
    }

    var acquired: Bool { fd >= 0 }
}
