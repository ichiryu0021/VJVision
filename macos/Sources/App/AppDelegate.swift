import AppKit

@MainActor
final class AppDelegate: NSObject, NSApplicationDelegate {
    private var instanceGuard: SingleInstanceGuard?
    private var prefs: Preferences?
    private var model: AppModel?
    private var consoleController: ConsoleWindowController?
    private var smokeHarness: MacSmokeHarness?

    func applicationDidFinishLaunching(_ notification: Notification) {
        AppMenu.install()
        NSApp.appearance = NSAppearance(named: .darkAqua)

        let dataDir = Preferences.resolveDataDir()
        let guardObject = SingleInstanceGuard(dataDir: dataDir)
        instanceGuard = guardObject
        guard guardObject.acquired else {
            NSApp.terminate(nil)
            return
        }

        let prefs = Preferences(dataDir: dataDir)
        self.prefs = prefs
        let model = AppModel(prefs: prefs)
        self.model = model

        do {
            let console = try ConsoleWindowController()
            consoleController = console
            model.attachConsole(console)
            console.onClose = {
                NSApp.terminate(nil)
            }
            console.showWindow()
            let env = ProcessInfo.processInfo.environment
            let smokeRequested = env["VJVISION_SMOKE_REPORT"] != nil
            if !smokeRequested && env["VJVISION_NO_ACTIVATE"] == nil {
                NSApp.activate(ignoringOtherApps: true)
            }
            if smokeRequested {
                smokeHarness = MacSmokeHarness(model: model, console: console, prefs: prefs)
                smokeHarness?.start()
            }
        } catch {
            let alert = NSAlert()
            alert.messageText = "VJVision 无法启动"
            alert.informativeText = "无法加载本地控制台资源：\(error.localizedDescription)"
            alert.alertStyle = .critical
            alert.runModal()
            NSApp.terminate(nil)
        }
    }

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool {
        true
    }

    func applicationWillTerminate(_ notification: Notification) {
        smokeHarness?.finishIfNeeded()
        smokeHarness = nil
        model?.shutdown()
        model = nil
        consoleController = nil
        instanceGuard = nil
    }
}
