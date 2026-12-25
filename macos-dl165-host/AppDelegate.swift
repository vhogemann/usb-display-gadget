import Cocoa
import Foundation

struct AppConfig {
    var vidFilter: UInt16 = 0x17E9
    var pidFilter: UInt16 = 0x0000
    var fps: Int = 30
    var verbose: Bool = false
    var cliOnly: Bool = false
}

final class AppDelegate: NSObject, NSApplicationDelegate {
    private let config: AppConfig
    private var watcher: OpaquePointer?
    private var session: DisplaySession?

    private var statusItem: NSStatusItem?
    private var statusHeaderItem: NSMenuItem?
    private var deviceHeaderItem: NSMenuItem?
    private var redrawMenuItem: NSMenuItem?

    init(config: AppConfig) {
        self.config = config
        super.init()
    }

    func applicationDidFinishLaunching(_ notification: Notification) {
        if !config.cliOnly {
            setupStatusBar()
        }

        if !CGPreflightScreenCaptureAccess() {
            fputs("[dl165] Requesting Screen Recording permission...\n", stderr)
            _ = CGRequestScreenCaptureAccess()
        }

        let ctx = Unmanaged.passUnretained(self).toOpaque()
        watcher = dl165_usb_watcher_start(
            config.vidFilter,
            config.pidFilter,
            { infoPtr, refcon in
                guard let infoPtr = infoPtr, let refcon = refcon else { return }
                let delegate = Unmanaged<AppDelegate>.fromOpaque(refcon).takeUnretainedValue()
                delegate.handleDeviceAttach(infoPtr.pointee)
            },
            { entryID, refcon in
                guard let refcon = refcon else { return }
                let delegate = Unmanaged<AppDelegate>.fromOpaque(refcon).takeUnretainedValue()
                delegate.handleDeviceDetach(entryID)
            },
            ctx
        )

        if watcher == nil {
            fputs("[dl165] Failed to start IOKit USB watcher.\n", stderr)
            updateStatusText(title: "DL-165: Err", detail: "USB watcher failed")
        } else if session == nil {
            fputs(String(format: "[dl165] Watching USB VID=0x%04x PID=%@ (fps=%d)...\n",
                         config.vidFilter,
                         config.pidFilter == 0 ? "any" : String(format: "0x%04x", config.pidFilter),
                         config.fps), stderr)
        }
    }

    func applicationWillTerminate(_ notification: Notification) {
        shutdown()
    }

    func shutdown() {
        if let active = session {
            session = nil
            active.stop(sendBlank: true)
        }
        if let w = watcher {
            watcher = nil
            dl165_usb_watcher_stop(w)
        }
    }

    private func setupStatusBar() {
        let item = NSStatusBar.system.statusItem(withLength: NSStatusItem.variableLength)
        if let button = item.button {
            button.image = MenuBarIcon.makeTemplateImage()
            button.imagePosition = .imageOnly
            button.title = ""
            button.toolTip = "DL-165 Display — Waiting…"
            button.appearsDisabled = true
        }

        let menu = NSMenu()
        let initialStatus = CGPreflightScreenCaptureAccess()
            ? "Waiting for DisplayLink device…"
            : "Enable Screen Recording in Settings & relaunch"
        let statusLine = NSMenuItem(title: initialStatus, action: nil, keyEquivalent: "")
        statusLine.isEnabled = false
        menu.addItem(statusLine)

        let deviceLine = NSMenuItem(title: String(format: "Filter: VID 0x%04x", config.vidFilter), action: nil, keyEquivalent: "")
        deviceLine.isEnabled = false
        menu.addItem(deviceLine)

        menu.addItem(NSMenuItem.separator())

        let redraw = NSMenuItem(title: "Force Redraw", action: #selector(forceRedrawClicked), keyEquivalent: "r")
        redraw.target = self
        redraw.isEnabled = false
        menu.addItem(redraw)

        let settings = NSMenuItem(title: "Open Screen Recording Settings…", action: #selector(openPrivacyClicked), keyEquivalent: "")
        settings.target = self
        menu.addItem(settings)

        menu.addItem(NSMenuItem.separator())

        let quit = NSMenuItem(title: "Quit DL165Display", action: #selector(quitClicked), keyEquivalent: "q")
        quit.target = self
        menu.addItem(quit)

        item.menu = menu
        self.statusItem = item
        self.statusHeaderItem = statusLine
        self.deviceHeaderItem = deviceLine
        self.redrawMenuItem = redraw
    }

    private func updateStatusText(title: String, detail: String, deviceDetail: String? = nil, active: Bool = false) {
        DispatchQueue.main.async { [weak self] in
            guard let self = self else { return }
            if let button = self.statusItem?.button {
                button.title = ""
                button.toolTip = "\(title) — \(detail)"
                button.appearsDisabled = !active
            }
            self.statusHeaderItem?.title = detail
            if let dev = deviceDetail {
                self.deviceHeaderItem?.title = dev
            }
            self.redrawMenuItem?.isEnabled = active
        }
    }

    private func handleDeviceAttach(_ info: dl165_usb_info_t) {
        DispatchQueue.main.async { [weak self] in
            guard let self = self else { return }
            if let current = self.session, current.entryID == info.entry_id {
                return
            }
            if let old = self.session {
                self.session = nil
                old.stop(sendBlank: false)
            }

            let newSession = DisplaySession(
                info: info,
                fps: self.config.fps,
                verbose: self.config.verbose,
                onStats: { [weak self] stats in
                    self?.handleStats(stats)
                },
                onError: { [weak self] message in
                    fputs("[dl165] \(message)\n", stderr)
                    self?.updateStatusText(title: "DL-165: Err", detail: message)
                },
                onDisconnect: { [weak self] in
                    guard let self = self else { return }
                    if let active = self.session {
                        self.session = nil
                        active.stop(sendBlank: false)
                    }
                    self.updateStatusText(
                        title: "DL-165: Waiting…",
                        detail: "Waiting for DisplayLink device…",
                        deviceDetail: String(format: "Filter: VID 0x%04x", self.config.vidFilter),
                        active: false
                    )
                }
            )

            if newSession.start() {
                self.session = newSession
                self.updateStatusText(
                    title: "DL-165: Active",
                    detail: "Connected — starting capture…",
                    deviceDetail: String(format: "%04x:%04x", info.vid, info.pid),
                    active: true
                )
            }
        }
    }

    private func handleDeviceDetach(_ entryID: UInt64) {
        DispatchQueue.main.async { [weak self] in
            guard let self = self else { return }
            guard let active = self.session, active.entryID == entryID else { return }
            fputs("[dl165] Device detached.\n", stderr)
            self.session = nil
            active.stop(sendBlank: false)
            self.updateStatusText(
                title: "DL-165: Waiting…",
                detail: "Waiting for DisplayLink device…",
                deviceDetail: String(format: "Filter: VID 0x%04x", self.config.vidFilter),
                active: false
            )
        }
    }

    private func handleStats(_ stats: SessionStats) {
        let mibPerSec = Double(stats.bytesPerSec) / (1024.0 * 1024.0)
        let summary = String(format: "%dx%d • %d fps • %.2f MiB/s",
                             stats.width, stats.height, stats.fps, mibPerSec)
        let devLine = String(format: "%@ (%04x:%04x)", stats.monitorName, stats.vid, stats.pid)
        updateStatusText(title: "DL-165: \(stats.width)×\(stats.height)",
                         detail: summary,
                         deviceDetail: devLine,
                         active: true)
        if config.verbose || config.cliOnly {
            fputs("[dl165] \(summary)\n", stderr)
        }
    }

    @objc private func forceRedrawClicked() {
        session?.forceRedraw()
    }

    @objc private func openPrivacyClicked() {
        if let url = URL(string: "x-apple.systempreferences:com.apple.preference.security?Privacy_ScreenCapture") {
            NSWorkspace.shared.open(url)
        }
    }

    @objc private func quitClicked() {
        NSApp.terminate(nil)
    }
}
