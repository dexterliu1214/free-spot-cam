import AppKit
import Foundation
import ImageIO
import UniformTypeIdentifiers

// MARK: - Self-test Mode

private func runSelfTest(seconds: Double) -> Int32 {
    let config = AppConfig.load()
    let video = VideoRenderer()
    let audio = ALawAudioPlayer()
    let client = OwspClient(config: config)

    let stateLock = NSLock()
    var connectedHost: String?
    var connectedPort: Int?
    var activeMode = config.mode ?? 0

    client.onStatusChange = { state in
        if case let .connected(host, port, mode) = state {
            stateLock.lock()
            connectedHost = host
            connectedPort = port
            activeMode = mode
            stateLock.unlock()
        }
    }
    client.onVideoFrame = { sps, pps, nals, ts, isKey in
        video.enqueueFrame(newSps: sps, newPps: pps, nals: nals, timestampMs: ts, isKeyframe: isKey)
    }
    client.onAudioFrame = { data, _ in
        audio.feed(g711ALaw: data)
    }

    client.start()
    Thread.sleep(forTimeInterval: max(2.0, seconds))

    let snapshotOk = (video.captureSnapshot() != nil)
    client.stop()

    stateLock.lock()
    let host = connectedHost
    let port = connectedPort
    let mode = activeMode
    stateLock.unlock()

    let payload: [String: Any] = [
        "connected": host != nil,
        "camera_ip": host ?? NSNull(),
        "camera_port": port ?? NSNull(),
        "mode": mode,
        "width": video.width,
        "height": video.height,
        "video_frames": video.videoFrames,
        "audio_frames": audio.audioFrames,
        "snapshot_ok": snapshotOk,
    ]
    if let jsonData = try? JSONSerialization.data(withJSONObject: payload, options: [.prettyPrinted, .sortedKeys]),
       let str = String(data: jsonData, encoding: .utf8) {
        print(str)
    }
    let ok = (host != nil) && video.videoFrames > 0 && video.width > 0 && snapshotOk
    return ok ? 0 : 1
}

// MARK: - Video Container View with Mouse Tracking

final class VideoContainerView: NSView {
    let videoLayer: CALayer
    var onMouseActivity: (() -> Void)?
    var onBackgroundClick: (() -> Void)?
    private var trackingArea: NSTrackingArea?

    init(videoLayer: CALayer) {
        self.videoLayer = videoLayer
        super.init(frame: .zero)
        wantsLayer = true
        layer?.backgroundColor = NSColor.black.cgColor
        layer?.addSublayer(videoLayer)
    }

    required init?(coder: NSCoder) {
        fatalError("init(coder:) not supported")
    }

    override func layout() {
        super.layout()
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        videoLayer.frame = bounds
        CATransaction.commit()
    }

    override func updateTrackingAreas() {
        super.updateTrackingAreas()
        if let existing = trackingArea {
            removeTrackingArea(existing)
        }
        let area = NSTrackingArea(
            rect: bounds,
            options: [.mouseMoved, .mouseEnteredAndExited, .activeInKeyWindow, .inVisibleRect],
            owner: self,
            userInfo: nil
        )
        addTrackingArea(area)
        trackingArea = area
    }

    override func mouseMoved(with event: NSEvent) {
        onMouseActivity?()
    }

    override func mouseEntered(with event: NSEvent) {
        onMouseActivity?()
    }

    override func mouseDown(with event: NSEvent) {
        onBackgroundClick?()
        super.mouseDown(with: event)
    }
}

final class HoldablePtzButton: NSButton {
    var onTap: (() -> Void)?
    var onHoldTick: (() -> Void)?
    var onHoldEnd: (() -> Void)?

    private var holdStartTimer: Timer?
    private var holdRepeatTimer: Timer?
    private var isPressed = false
    private var didHold = false

    override func mouseDown(with event: NSEvent) {
        guard isEnabled else { return }
        isPressed = true
        didHold = false
        layer?.backgroundColor = NSColor.controlAccentColor.withAlphaComponent(0.55).cgColor

        holdStartTimer?.invalidate()
        holdRepeatTimer?.invalidate()
        holdStartTimer = Timer.scheduledTimer(withTimeInterval: 0.30, repeats: false) { [weak self] _ in
            guard let self = self, self.isPressed else { return }
            self.didHold = true
            self.onHoldTick?()
            self.holdRepeatTimer = Timer.scheduledTimer(withTimeInterval: 0.90, repeats: true) { [weak self] _ in
                guard let self = self, self.isPressed else { return }
                self.onHoldTick?()
            }
        }
    }

    override func mouseUp(with event: NSEvent) {
        finishInteraction(sendAction: true)
    }

    func resetHold() {
        finishInteraction(sendAction: false)
    }

    private func finishInteraction(sendAction: Bool) {
        holdStartTimer?.invalidate()
        holdStartTimer = nil
        holdRepeatTimer?.invalidate()
        holdRepeatTimer = nil
        let wasPressed = isPressed
        let wasHold = didHold
        isPressed = false
        didHold = false
        layer?.backgroundColor = NSColor.labelColor.withAlphaComponent(0.12).cgColor
        guard wasPressed else { return }
        if wasHold {
            onHoldEnd?()
        } else if sendAction {
            onTap?()
        }
    }
}

// MARK: - App Delegate

final class AppDelegate: NSObject, NSApplicationDelegate, NSWindowDelegate {
    private var config = AppConfig.load()
    private lazy var client = OwspClient(config: config)
    private lazy var cloudPTZ = SpotCamCloudPTZ(sn: config.sn, fallbackUID: config.uid)
    private let video = VideoRenderer()
    private let audio = ALawAudioPlayer()

    private var window: NSWindow!
    private var containerView: VideoContainerView!
    private var topLeftHudView: NSVisualEffectView!
    private var topRightHudView: NSVisualEffectView!
    private var hudView: NSVisualEffectView!
    private var ptzHudView: NSVisualEffectView?
    private var ptzP1Button: NSButton?
    private var ptzP2Button: NSButton?
    private var ptzDirButtons: [HoldablePtzButton] = []
    private lazy var setupPortal = PhoneSetupPortal()
    private var setupOverlayView: NSVisualEffectView!
    private var setupQrImageView: NSImageView!
    private var setupUrlButton: NSButton!
    private var currentSetupUrl = ""
    private var statusDot: NSView!
    private var statusLabel: NSTextField!
    private var muteButton: NSButton!
    private var volumePanelView: NSVisualEffectView!
    private var volumePercentLabel: NSTextField!
    private var volumeSlider: NSSlider!
    private var volumePanelMuteButton: NSButton!
    private var isVolumePanelOpen = false
    private var ptzToggleButton: NSButton!
    private var isPtzPanelOpen = false
    private var pinButton: NSButton!
    private var updateButton: NSButton!
    private var fullscreenButton: NSButton!
    private var accountButton: NSButton!
    private var toastLabel: NSTextField!
    private var availableUpdate: AppUpdateInfo?
    private var isUpdating = false

    private var statusTimer: Timer?
    private var hudHideTimer: Timer?
    private var toastHideTimer: Timer?

    private var lastState: ConnectionState = .idle
    private var isAlwaysOnTop = false

    func applicationDidFinishLaunching(_ notification: Notification) {
        buildMenuBar()
        buildWindow()
        bindClient()

        audio.start()
        client.start()
        bindAndStartPTZ()
        bindSetupPortal()

        statusTimer = Timer.scheduledTimer(withTimeInterval: 1.0, repeats: true) { [weak self] _ in
            self?.refreshStatusUI()
        }
        showHUDTemporarily()

        if !cloudPTZ.isConfigured && !AppConfig.hasUserConfig() {
            DispatchQueue.main.async { [weak self] in
                self?.showLoginDialog()
            }
        }

        DispatchQueue.main.asyncAfter(deadline: .now() + 2.0) { [weak self] in
            self?.checkForUpdates(manual: false)
        }
    }

    private func bindAndStartPTZ() {
        guard cloudPTZ.isConfigured else { return }
        cloudPTZ.onToast = { [weak self] msg, _ in
            self?.showToast(msg)
        }
        cloudPTZ.onPresets = { [weak self] p1, p2 in
            guard let self = self else { return }
            if let name1 = p1, !name1.isEmpty {
                self.ptzP1Button?.toolTip = "Preset 1: \(name1)"
            }
            if let name2 = p2, !name2.isEmpty {
                self.ptzP2Button?.toolTip = "Preset 2: \(name2)"
            }
        }
        cloudPTZ.start()
    }

    func applicationWillTerminate(_ notification: Notification) {
        statusTimer?.invalidate()
        hudHideTimer?.invalidate()
        toastHideTimer?.invalidate()
        setupPortal.stop()
        cloudPTZ.stop()
        client.stop()
        audio.stop()
    }

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool {
        return true
    }

    func windowDidResignKey(_ notification: Notification) {
        for btn in ptzDirButtons {
            btn.resetHold()
        }
        setVolumePanelOpen(false)
        setPtzPanelOpen(false)
    }

    func windowDidEnterFullScreen(_ notification: Notification) {
        updateFullscreenButtonUI(isFull: true)
    }

    func windowDidExitFullScreen(_ notification: Notification) {
        updateFullscreenButtonUI(isFull: false)
    }

    // MARK: - Window & HUD

    private func buildWindow() {
        let initialRect = NSRect(x: 0, y: 0, width: 960, height: 540)
        window = NSWindow(
            contentRect: initialRect,
            styleMask: [.titled, .closable, .miniaturizable, .resizable, .fullSizeContentView],
            backing: .buffered,
            defer: false
        )
        window.title = "FreeSpotCam — \(config.sn)"
        window.titlebarAppearsTransparent = true
        window.titleVisibility = .hidden
        window.backgroundColor = .black
        window.minSize = NSSize(width: 480, height: 270)
        window.collectionBehavior = [.fullScreenPrimary]
        window.isMovableByWindowBackground = true
        window.delegate = self
        window.center()
        window.setFrameAutosaveName("FreeSpotCamMainWindow")

        let container = VideoContainerView(videoLayer: video.displayLayer)
        container.onMouseActivity = { [weak self] in
            self?.showHUDTemporarily()
        }
        container.onBackgroundClick = { [weak self] in
            guard let self = self else { return }
            if self.isVolumePanelOpen { self.setVolumePanelOpen(false) }
            if self.isPtzPanelOpen { self.setPtzPanelOpen(false) }
        }
        self.containerView = container
        window.contentView = container

        // Top-left status pill (matches Pi top-left status, clear of macOS traffic lights)
        topLeftHudView = NSVisualEffectView()
        topLeftHudView.material = .hudWindow
        topLeftHudView.blendingMode = .withinWindow
        topLeftHudView.state = .active
        topLeftHudView.wantsLayer = true
        topLeftHudView.layer?.cornerRadius = 12
        topLeftHudView.layer?.masksToBounds = true
        topLeftHudView.translatesAutoresizingMaskIntoConstraints = false
        container.addSubview(topLeftHudView)

        statusDot = NSView()
        statusDot.wantsLayer = true
        statusDot.layer?.cornerRadius = 4.5
        statusDot.layer?.backgroundColor = NSColor.systemOrange.cgColor
        statusDot.translatesAutoresizingMaskIntoConstraints = false

        statusLabel = NSTextField(labelWithString: "Connecting...")
        statusLabel.font = .monospacedDigitSystemFont(ofSize: 12, weight: .medium)
        statusLabel.textColor = .labelColor
        statusLabel.translatesAutoresizingMaskIntoConstraints = false

        let topLeftStack = NSStackView(views: [statusDot, statusLabel])
        topLeftStack.orientation = .horizontal
        topLeftStack.alignment = .centerY
        topLeftStack.spacing = 8
        topLeftStack.translatesAutoresizingMaskIntoConstraints = false
        topLeftHudView.addSubview(topLeftStack)

        // Top-right utility/account pill (matches Pi top-right LOGIN / EXIT)
        topRightHudView = NSVisualEffectView()
        topRightHudView.material = .hudWindow
        topRightHudView.blendingMode = .withinWindow
        topRightHudView.state = .active
        topRightHudView.wantsLayer = true
        topRightHudView.layer?.cornerRadius = 12
        topRightHudView.layer?.masksToBounds = true
        topRightHudView.translatesAutoresizingMaskIntoConstraints = false
        container.addSubview(topRightHudView)

        updateButton = makeIconButton(symbol: "arrow.down.circle.fill", tooltip: "Update Available", action: #selector(promptInstallUpdate))
        updateButton.contentTintColor = .systemGreen
        updateButton.isHidden = true
        pinButton = makeIconButton(symbol: "pin", tooltip: "Always on Top (⌘T)", action: #selector(toggleAlwaysOnTop))
        accountButton = makeIconButton(symbol: "person.crop.circle", tooltip: "Account & Camera (⌘,)", action: #selector(openAccountDialog))

        let topRightStack = NSStackView(views: [updateButton, pinButton, accountButton])
        topRightStack.orientation = .horizontal
        topRightStack.alignment = .centerY
        topRightStack.spacing = 6
        topRightStack.translatesAutoresizingMaskIntoConstraints = false
        topRightHudView.addSubview(topRightStack)

        // Bottom unified playback dock: [Volume] [PTZ] [Fullscreen]
        hudView = NSVisualEffectView()
        hudView.material = .hudWindow
        hudView.blendingMode = .withinWindow
        hudView.state = .active
        hudView.wantsLayer = true
        hudView.layer?.cornerRadius = 14
        hudView.layer?.masksToBounds = true
        hudView.translatesAutoresizingMaskIntoConstraints = false
        container.addSubview(hudView)

        muteButton = makeIconButton(symbol: "speaker.wave.2.fill", tooltip: "Volume (Click) / Mute (⌘M)", action: #selector(toggleVolumePanel))
        ptzToggleButton = makeIconButton(symbol: "arrow.up.and.down.and.arrow.left.and.right", tooltip: "Camera Pan/Tilt (PTZ)", action: #selector(togglePtzPanel))
        ptzToggleButton.isHidden = !cloudPTZ.isConfigured
        fullscreenButton = makeIconButton(symbol: "arrow.up.left.and.arrow.down.right", tooltip: "Toggle Full Screen (⌃⌘F)", action: #selector(toggleFullscreen))

        let stack = NSStackView(views: [
            muteButton,
            ptzToggleButton,
            fullscreenButton,
        ])
        stack.orientation = .horizontal
        stack.alignment = .centerY
        stack.spacing = 10
        stack.translatesAutoresizingMaskIntoConstraints = false
        hudView.addSubview(stack)

        // Vertical volume popover (hidden by default, toggled by clicking speaker button)
        volumePanelView = NSVisualEffectView()
        volumePanelView.material = .hudWindow
        volumePanelView.blendingMode = .withinWindow
        volumePanelView.state = .active
        volumePanelView.wantsLayer = true
        volumePanelView.layer?.cornerRadius = 12
        volumePanelView.layer?.masksToBounds = true
        volumePanelView.alphaValue = 0.0
        volumePanelView.isHidden = true
        volumePanelView.translatesAutoresizingMaskIntoConstraints = false
        container.addSubview(volumePanelView)

        volumePercentLabel = NSTextField(labelWithString: "100%")
        volumePercentLabel.font = .monospacedDigitSystemFont(ofSize: 10, weight: .semibold)
        volumePercentLabel.textColor = .labelColor
        volumePercentLabel.alignment = .center
        volumePercentLabel.translatesAutoresizingMaskIntoConstraints = false

        volumeSlider = NSSlider(value: audio.isMuted ? 0.0 : Double(audio.volume), minValue: 0.0, maxValue: 1.0, target: self, action: #selector(volumeSliderChanged(_:)))
        volumeSlider.isVertical = true
        volumeSlider.controlSize = .small
        volumeSlider.isContinuous = true
        volumeSlider.toolTip = "Volume (⌘↑ / ⌘↓)"
        volumeSlider.translatesAutoresizingMaskIntoConstraints = false
        volumeSlider.heightAnchor.constraint(equalToConstant: 110).isActive = true

        volumePanelMuteButton = makeIconButton(symbol: "speaker.wave.2.fill", tooltip: "Mute / Unmute (⌘M)", action: #selector(toggleMute))

        let volStack = NSStackView(views: [volumePercentLabel, volumeSlider, volumePanelMuteButton])
        volStack.orientation = .vertical
        volStack.alignment = .centerX
        volStack.spacing = 6
        volStack.translatesAutoresizingMaskIntoConstraints = false
        volumePanelView.addSubview(volStack)

        updateAudioControlsUI()

        toastLabel = NSTextField(labelWithString: "")
        toastLabel.font = .systemFont(ofSize: 12, weight: .medium)
        toastLabel.textColor = .white
        toastLabel.backgroundColor = NSColor.black.withAlphaComponent(0.72)
        toastLabel.isBezeled = false
        toastLabel.isEditable = false
        toastLabel.drawsBackground = true
        toastLabel.alignment = .center
        toastLabel.wantsLayer = true
        toastLabel.layer?.cornerRadius = 8
        toastLabel.layer?.masksToBounds = true
        toastLabel.alphaValue = 0
        toastLabel.translatesAutoresizingMaskIntoConstraints = false
        container.addSubview(toastLabel)

        // Centered QR Code Setup Overlay (unified across Mac, Windows, and Pi)
        setupOverlayView = NSVisualEffectView()
        setupOverlayView.material = .hudWindow
        setupOverlayView.blendingMode = .withinWindow
        setupOverlayView.state = .active
        setupOverlayView.wantsLayer = true
        setupOverlayView.layer?.cornerRadius = 18
        setupOverlayView.layer?.masksToBounds = true
        setupOverlayView.layer?.borderWidth = 1
        setupOverlayView.layer?.borderColor = NSColor.white.withAlphaComponent(0.22).cgColor
        setupOverlayView.isHidden = true
        setupOverlayView.translatesAutoresizingMaskIntoConstraints = false
        container.addSubview(setupOverlayView)

        let qrTitle = NSTextField(labelWithString: "掃描 QR Code 登入")
        qrTitle.font = .systemFont(ofSize: 16, weight: .bold)
        qrTitle.textColor = .white
        qrTitle.alignment = .center

        setupQrImageView = NSImageView()
        setupQrImageView.imageScaling = .scaleProportionallyUpOrDown
        setupQrImageView.wantsLayer = true
        setupQrImageView.layer?.cornerRadius = 10
        setupQrImageView.layer?.masksToBounds = true
        setupQrImageView.translatesAutoresizingMaskIntoConstraints = false
        setupQrImageView.widthAnchor.constraint(equalToConstant: 210).isActive = true
        setupQrImageView.heightAnchor.constraint(equalToConstant: 210).isActive = true

        setupUrlButton = NSButton(title: "http://127.0.0.1:8099", target: self, action: #selector(openSetupURLInBrowser))
        setupUrlButton.isBordered = false
        setupUrlButton.font = .monospacedSystemFont(ofSize: 13, weight: .semibold)
        setupUrlButton.contentTintColor = .systemCyan

        let qrHint = NSTextField(labelWithString: "手機掃碼登入並選擇攝影機，完成後自動關閉")
        qrHint.font = .systemFont(ofSize: 11, weight: .regular)
        qrHint.textColor = .secondaryLabelColor
        qrHint.alignment = .center

        let closeBtn = NSButton(title: "關閉", target: self, action: #selector(closeSetupPortal))
        closeBtn.bezelStyle = .rounded

        let qrStack = NSStackView(views: [qrTitle, setupQrImageView, setupUrlButton, qrHint, closeBtn])
        qrStack.orientation = .vertical
        qrStack.alignment = .centerX
        qrStack.spacing = 10
        qrStack.translatesAutoresizingMaskIntoConstraints = false
        setupOverlayView.addSubview(qrStack)

        NSLayoutConstraint.activate([
            setupOverlayView.centerXAnchor.constraint(equalTo: container.centerXAnchor),
            setupOverlayView.centerYAnchor.constraint(equalTo: container.centerYAnchor),
            setupOverlayView.widthAnchor.constraint(equalToConstant: 300),

            qrStack.topAnchor.constraint(equalTo: setupOverlayView.topAnchor, constant: 18),
            qrStack.bottomAnchor.constraint(equalTo: setupOverlayView.bottomAnchor, constant: -16),
            qrStack.leadingAnchor.constraint(equalTo: setupOverlayView.leadingAnchor, constant: 16),
            qrStack.trailingAnchor.constraint(equalTo: setupOverlayView.trailingAnchor, constant: -16),
            topLeftHudView.leadingAnchor.constraint(equalTo: container.leadingAnchor, constant: 82),
            topLeftHudView.topAnchor.constraint(equalTo: container.topAnchor, constant: 10),
            topLeftHudView.heightAnchor.constraint(equalToConstant: 30),

            topLeftStack.leadingAnchor.constraint(equalTo: topLeftHudView.leadingAnchor, constant: 10),
            topLeftStack.trailingAnchor.constraint(equalTo: topLeftHudView.trailingAnchor, constant: -12),
            topLeftStack.centerYAnchor.constraint(equalTo: topLeftHudView.centerYAnchor),

            topRightHudView.trailingAnchor.constraint(equalTo: container.trailingAnchor, constant: -14),
            topRightHudView.topAnchor.constraint(equalTo: container.topAnchor, constant: 10),
            topRightHudView.heightAnchor.constraint(equalToConstant: 30),

            topRightStack.leadingAnchor.constraint(equalTo: topRightHudView.leadingAnchor, constant: 8),
            topRightStack.trailingAnchor.constraint(equalTo: topRightHudView.trailingAnchor, constant: -8),
            topRightStack.centerYAnchor.constraint(equalTo: topRightHudView.centerYAnchor),

            hudView.centerXAnchor.constraint(equalTo: container.centerXAnchor),
            hudView.bottomAnchor.constraint(equalTo: container.bottomAnchor, constant: -18),
            hudView.heightAnchor.constraint(equalToConstant: 42),

            stack.leadingAnchor.constraint(equalTo: hudView.leadingAnchor, constant: 12),
            stack.trailingAnchor.constraint(equalTo: hudView.trailingAnchor, constant: -12),
            stack.centerYAnchor.constraint(equalTo: hudView.centerYAnchor),

            statusDot.widthAnchor.constraint(equalToConstant: 9),
            statusDot.heightAnchor.constraint(equalToConstant: 9),

            toastLabel.centerXAnchor.constraint(equalTo: container.centerXAnchor),
            toastLabel.topAnchor.constraint(equalTo: container.topAnchor, constant: 48),
            toastLabel.heightAnchor.constraint(equalToConstant: 26),
            toastLabel.widthAnchor.constraint(greaterThanOrEqualToConstant: 140),

            volumePanelView.centerXAnchor.constraint(equalTo: muteButton.centerXAnchor),
            volumePanelView.bottomAnchor.constraint(equalTo: hudView.topAnchor, constant: -8),
            volumePanelView.widthAnchor.constraint(equalToConstant: 44),

            volStack.topAnchor.constraint(equalTo: volumePanelView.topAnchor, constant: 8),
            volStack.bottomAnchor.constraint(equalTo: volumePanelView.bottomAnchor, constant: -8),
            volStack.leadingAnchor.constraint(equalTo: volumePanelView.leadingAnchor, constant: 4),
            volStack.trailingAnchor.constraint(equalTo: volumePanelView.trailingAnchor, constant: -4),
        ])

        if cloudPTZ.isConfigured {
            buildPtzHUD(in: container)
        }

        window.makeKeyAndOrderFront(nil)
        NSApp.activate(ignoringOtherApps: true)
    }

    private func buildPtzHUD(in container: NSView) {
        let panel = NSVisualEffectView()
        panel.material = .hudWindow
        panel.blendingMode = .withinWindow
        panel.state = .active
        panel.wantsLayer = true
        panel.layer?.cornerRadius = 14
        panel.layer?.masksToBounds = true
        panel.alphaValue = 0.0
        panel.isHidden = true
        panel.translatesAutoresizingMaskIntoConstraints = false
        container.addSubview(panel)
        ptzHudView = panel

        let p1Btn = makePtzTextButton(title: "P1", tooltip: "Preset 1", action: #selector(ptzPreset1))
        let upBtn = makeHoldablePtzButton(symbol: "chevron.up", cmd: "up", label: "Up", tooltip: "Tap: Up 1° / Hold: Continuous Up")
        let p2Btn = makePtzTextButton(title: "P2", tooltip: "Preset 2", action: #selector(ptzPreset2))
        let leftBtn = makeHoldablePtzButton(symbol: "chevron.left", cmd: "left", label: "Left", tooltip: "Tap: Left 1° / Hold: Continuous Left")
        let homeBtn = makePtzIconButton(symbol: "house.fill", tooltip: "PTZ Home", action: #selector(ptzHome))
        homeBtn.contentTintColor = .controlAccentColor
        let rightBtn = makeHoldablePtzButton(symbol: "chevron.right", cmd: "right", label: "Right", tooltip: "Tap: Right 1° / Hold: Continuous Right")
        let downBtn = makeHoldablePtzButton(symbol: "chevron.down", cmd: "down", label: "Down", tooltip: "Tap: Down 1° / Hold: Continuous Down")
        ptzP1Button = p1Btn
        ptzP2Button = p2Btn
        ptzDirButtons = [upBtn, downBtn, leftBtn, rightBtn]

        let grid = NSGridView(views: [
            [p1Btn, upBtn, p2Btn],
            [leftBtn, homeBtn, rightBtn],
            [NSGridCell.emptyContentView, downBtn, NSGridCell.emptyContentView],
        ])
        grid.rowSpacing = 4
        grid.columnSpacing = 4
        grid.translatesAutoresizingMaskIntoConstraints = false
        panel.addSubview(grid)

        NSLayoutConstraint.activate([
            panel.trailingAnchor.constraint(equalTo: container.trailingAnchor, constant: -20),
            panel.centerYAnchor.constraint(equalTo: container.centerYAnchor),

            grid.topAnchor.constraint(equalTo: panel.topAnchor, constant: 8),
            grid.bottomAnchor.constraint(equalTo: panel.bottomAnchor, constant: -8),
            grid.leadingAnchor.constraint(equalTo: panel.leadingAnchor, constant: 8),
            grid.trailingAnchor.constraint(equalTo: panel.trailingAnchor, constant: -8),
        ])
    }

    private func makeHoldablePtzButton(symbol: String, cmd: String, label: String, tooltip: String) -> HoldablePtzButton {
        let btn = HoldablePtzButton()
        btn.bezelStyle = .regularSquare
        btn.isBordered = false
        btn.wantsLayer = true
        btn.layer?.cornerRadius = 8
        btn.layer?.backgroundColor = NSColor.labelColor.withAlphaComponent(0.12).cgColor
        btn.image = NSImage(systemSymbolName: symbol, accessibilityDescription: tooltip)
        btn.symbolConfiguration = NSImage.SymbolConfiguration(pointSize: 13, weight: .semibold)
        btn.contentTintColor = .labelColor
        btn.toolTip = tooltip
        btn.translatesAutoresizingMaskIntoConstraints = false
        btn.onTap = { [weak self] in
            guard let self = self else { return }
            self.showHUDTemporarily()
            self.cloudPTZ.move(cmd: cmd, angle: 1, label: "\(label) 1")
        }
        btn.onHoldTick = { [weak self] in
            guard let self = self else { return }
            self.showHUDTemporarily()
            self.cloudPTZ.move(cmd: cmd, angle: 0, label: "\(label) HOLD")
        }
        btn.onHoldEnd = { [weak self] in
            guard let self = self else { return }
            self.showHUDTemporarily()
            self.cloudPTZ.stopAndClear()
        }
        NSLayoutConstraint.activate([
            btn.widthAnchor.constraint(equalToConstant: 34),
            btn.heightAnchor.constraint(equalToConstant: 34),
        ])
        return btn
    }

    private func makePtzIconButton(symbol: String, tooltip: String, action: Selector) -> NSButton {
        let btn = NSButton()
        btn.bezelStyle = .regularSquare
        btn.isBordered = false
        btn.wantsLayer = true
        btn.layer?.cornerRadius = 8
        btn.layer?.backgroundColor = NSColor.labelColor.withAlphaComponent(0.12).cgColor
        btn.image = NSImage(systemSymbolName: symbol, accessibilityDescription: tooltip)
        btn.symbolConfiguration = NSImage.SymbolConfiguration(pointSize: 13, weight: .semibold)
        btn.contentTintColor = .labelColor
        btn.toolTip = tooltip
        btn.target = self
        btn.action = action
        btn.translatesAutoresizingMaskIntoConstraints = false
        NSLayoutConstraint.activate([
            btn.widthAnchor.constraint(equalToConstant: 34),
            btn.heightAnchor.constraint(equalToConstant: 34),
        ])
        return btn
    }

    private func makePtzTextButton(title: String, tooltip: String, action: Selector) -> NSButton {
        let btn = NSButton(title: title, target: self, action: action)
        btn.bezelStyle = .regularSquare
        btn.isBordered = false
        btn.wantsLayer = true
        btn.layer?.cornerRadius = 8
        btn.layer?.backgroundColor = NSColor.labelColor.withAlphaComponent(0.12).cgColor
        btn.font = .systemFont(ofSize: 11, weight: .semibold)
        btn.contentTintColor = .labelColor
        btn.toolTip = tooltip
        btn.translatesAutoresizingMaskIntoConstraints = false
        NSLayoutConstraint.activate([
            btn.widthAnchor.constraint(equalToConstant: 34),
            btn.heightAnchor.constraint(equalToConstant: 34),
        ])
        return btn
    }

    private func makeIconButton(symbol: String, tooltip: String, action: Selector) -> NSButton {
        let btn = NSButton()
        btn.bezelStyle = .inline
        btn.isBordered = false
        btn.image = NSImage(systemSymbolName: symbol, accessibilityDescription: tooltip)
        btn.symbolConfiguration = NSImage.SymbolConfiguration(pointSize: 13, weight: .medium)
        btn.contentTintColor = .labelColor
        btn.toolTip = tooltip
        btn.target = self
        btn.action = action
        btn.translatesAutoresizingMaskIntoConstraints = false
        NSLayoutConstraint.activate([
            btn.widthAnchor.constraint(equalToConstant: 26),
            btn.heightAnchor.constraint(equalToConstant: 26),
        ])
        return btn
    }

    private func makeSpacer(width: CGFloat) -> NSView {
        let v = NSView()
        v.translatesAutoresizingMaskIntoConstraints = false
        v.widthAnchor.constraint(equalToConstant: width).isActive = true
        return v
    }

    private func buildMenuBar() {
        let mainMenu = NSMenu()

        // App menu
        let appMenuItem = NSMenuItem()
        let appMenu = NSMenu()
        appMenu.addItem(withTitle: "About FreeSpotCam", action: #selector(NSApplication.orderFrontStandardAboutPanel(_:)), keyEquivalent: "")
        appMenu.addItem(withTitle: "檢查更新…", action: #selector(checkForUpdatesManually), keyEquivalent: "")
        appMenu.addItem(.separator())
        appMenu.addItem(withTitle: "Account & Camera…", action: #selector(openAccountDialog), keyEquivalent: ",")
        let signOutItem = appMenu.addItem(withTitle: "Sign Out…", action: #selector(signOutFromMenu), keyEquivalent: "")
        signOutItem.isEnabled = cloudPTZ.isConfigured
        appMenu.addItem(.separator())
        appMenu.addItem(withTitle: "Hide FreeSpotCam", action: #selector(NSApplication.hide(_:)), keyEquivalent: "h")
        appMenu.addItem(withTitle: "Quit FreeSpotCam", action: #selector(NSApplication.terminate(_:)), keyEquivalent: "q")
        appMenuItem.submenu = appMenu
        mainMenu.addItem(appMenuItem)

        // Controls menu
        let ctrlMenuItem = NSMenuItem()
        let ctrlMenu = NSMenu(title: "Controls")
        ctrlMenu.addItem(withTitle: "Toggle Mute", action: #selector(toggleMute), keyEquivalent: "m")
        ctrlMenu.addItem(withTitle: "Volume Up", action: #selector(volumeUp), keyEquivalent: String(UnicodeScalar(NSUpArrowFunctionKey)!))
        ctrlMenu.addItem(withTitle: "Volume Down", action: #selector(volumeDown), keyEquivalent: String(UnicodeScalar(NSDownArrowFunctionKey)!))
        ctrlMenu.addItem(withTitle: "Toggle Always on Top", action: #selector(toggleAlwaysOnTop), keyEquivalent: "t")
        ctrlMenu.addItem(withTitle: "Reconnect", action: #selector(reconnectNow), keyEquivalent: "r")
        if cloudPTZ.isConfigured {
            ctrlMenu.addItem(.separator())
            ctrlMenu.addItem(withTitle: "Pan Up", action: #selector(ptzUp), keyEquivalent: "")
            ctrlMenu.addItem(withTitle: "Pan Down", action: #selector(ptzDown), keyEquivalent: "")
            ctrlMenu.addItem(withTitle: "Pan Left", action: #selector(ptzLeft), keyEquivalent: "")
            ctrlMenu.addItem(withTitle: "Pan Right", action: #selector(ptzRight), keyEquivalent: "")
            ctrlMenu.addItem(withTitle: "PTZ Home", action: #selector(ptzHome), keyEquivalent: "")
            ctrlMenu.addItem(withTitle: "Preset 1", action: #selector(ptzPreset1), keyEquivalent: "")
            ctrlMenu.addItem(withTitle: "Preset 2", action: #selector(ptzPreset2), keyEquivalent: "")
        }
        ctrlMenuItem.submenu = ctrlMenu
        mainMenu.addItem(ctrlMenuItem)

        // View menu
        let viewMenuItem = NSMenuItem()
        let viewMenu = NSMenu(title: "View")
        let fsItem = viewMenu.addItem(withTitle: "Enter Full Screen", action: #selector(NSWindow.toggleFullScreen(_:)), keyEquivalent: "f")
        fsItem.keyEquivalentModifierMask = [.command, .control]
        viewMenuItem.submenu = viewMenu
        mainMenu.addItem(viewMenuItem)

        // Window menu
        let winMenuItem = NSMenuItem()
        let winMenu = NSMenu(title: "Window")
        winMenu.addItem(withTitle: "Close Window", action: #selector(NSWindow.performClose(_:)), keyEquivalent: "w")
        winMenu.addItem(withTitle: "Minimize", action: #selector(NSWindow.performMiniaturize(_:)), keyEquivalent: "")
        winMenuItem.submenu = winMenu
        mainMenu.addItem(winMenuItem)

        NSApp.mainMenu = mainMenu
    }

    // MARK: - Client Binding

    private func bindClient() {
        client.onStatusChange = { [weak self] state in
            DispatchQueue.main.async {
                guard let self = self else { return }
                self.lastState = state
                self.refreshStatusUI()
                if case .connected = state {
                    self.video.reset()
                }
            }
        }
        client.onVideoFrame = { [weak self] sps, pps, nals, ts, isKey in
            self?.video.enqueueFrame(newSps: sps, newPps: pps, nals: nals, timestampMs: ts, isKeyframe: isKey)
        }
        client.onAudioFrame = { [weak self] data, _ in
            self?.audio.feed(g711ALaw: data)
        }
    }

    private func refreshStatusUI() {
        switch lastState {
        case .idle:
            statusDot.layer?.backgroundColor = NSColor.systemGray.cgColor
            statusLabel.stringValue = "Idle"
        case .discovering:
            statusDot.layer?.backgroundColor = NSColor.systemOrange.cgColor
            statusLabel.stringValue = "Discovering…"
        case let .connecting(host, _):
            statusDot.layer?.backgroundColor = NSColor.systemOrange.cgColor
            statusLabel.stringValue = "Connecting \(host)…"
        case let .connected(_, _, mode):
            statusDot.layer?.backgroundColor = NSColor.systemGreen.cgColor
            let resText = (mode == 0) ? "1080p" : "360p"
            let fps = video.currentFps
            if fps > 0.1 {
                statusLabel.stringValue = String(format: "%@ • %.1f fps", resText, fps)
            } else {
                statusLabel.stringValue = "\(resText) • Live"
            }
        case let .error(msg):
            statusDot.layer?.backgroundColor = NSColor.systemRed.cgColor
            statusLabel.stringValue = msg
        }
    }

    // MARK: - HUD Fade

    private func showHUDTemporarily() {
        hudHideTimer?.invalidate()
        NSAnimationContext.runAnimationGroup { ctx in
            ctx.duration = 0.18
            topLeftHudView.animator().alphaValue = 1.0
            topRightHudView.animator().alphaValue = 1.0
            hudView.animator().alphaValue = 1.0
            if isPtzPanelOpen {
                ptzHudView?.animator().alphaValue = 1.0
            }
        }
        hudHideTimer = Timer.scheduledTimer(withTimeInterval: 2.5, repeats: false) { [weak self] _ in
            guard let self = self else { return }
            self.setVolumePanelOpen(false)
            self.setPtzPanelOpen(false)
            NSAnimationContext.runAnimationGroup { ctx in
                ctx.duration = 0.35
                self.topLeftHudView.animator().alphaValue = 0.0
                self.topRightHudView.animator().alphaValue = 0.0
                self.hudView.animator().alphaValue = 0.0
            }
        }
    }

    private func showToast(_ text: String) {
        toastHideTimer?.invalidate()
        toastLabel.stringValue = "  \(text)  "
        NSAnimationContext.runAnimationGroup { ctx in
            ctx.duration = 0.15
            toastLabel.animator().alphaValue = 1.0
        }
        toastHideTimer = Timer.scheduledTimer(withTimeInterval: 2.0, repeats: false) { [weak self] _ in
            guard let self = self else { return }
            NSAnimationContext.runAnimationGroup { ctx in
                ctx.duration = 0.3
                self.toastLabel.animator().alphaValue = 0.0
            }
        }
    }

    // MARK: - Actions

    private func setVolumePanelOpen(_ open: Bool) {
        isVolumePanelOpen = open
        muteButton?.contentTintColor = open ? .controlAccentColor : .labelColor
        if open {
            volumePanelView?.isHidden = false
            NSAnimationContext.runAnimationGroup { ctx in
                ctx.duration = 0.15
                volumePanelView?.animator().alphaValue = 1.0
            }
        } else {
            NSAnimationContext.runAnimationGroup({ ctx in
                ctx.duration = 0.15
                volumePanelView?.animator().alphaValue = 0.0
            }, completionHandler: { [weak self] in
                guard let self = self, !self.isVolumePanelOpen else { return }
                self.volumePanelView?.isHidden = true
            })
        }
    }

    private func setPtzPanelOpen(_ open: Bool) {
        let canOpen = open && cloudPTZ.isConfigured && ptzHudView != nil
        isPtzPanelOpen = canOpen
        ptzToggleButton?.contentTintColor = canOpen ? .controlAccentColor : .labelColor
        if !canOpen {
            for btn in ptzDirButtons { btn.resetHold() }
        }
        if canOpen {
            ptzHudView?.isHidden = false
            NSAnimationContext.runAnimationGroup { ctx in
                ctx.duration = 0.15
                ptzHudView?.animator().alphaValue = 1.0
            }
        } else {
            NSAnimationContext.runAnimationGroup({ ctx in
                ctx.duration = 0.15
                ptzHudView?.animator().alphaValue = 0.0
            }, completionHandler: { [weak self] in
                guard let self = self, !self.isPtzPanelOpen else { return }
                self.ptzHudView?.isHidden = true
            })
        }
    }

    @objc private func togglePtzPanel() {
        setPtzPanelOpen(!isPtzPanelOpen)
        showHUDTemporarily()
    }

    @objc private func toggleVolumePanel() {
        setVolumePanelOpen(!isVolumePanelOpen)
        showHUDTemporarily()
    }

    private func updateAudioControlsUI() {
        let effective = audio.isMuted ? Float(0.0) : audio.volume
        let pct = Int(round(effective * 100.0))
        volumeSlider?.doubleValue = Double(effective)
        volumePercentLabel?.stringValue = "\(pct)%"
        let symbolName: String
        if audio.isMuted || effective <= 0.001 {
            symbolName = "speaker.slash.fill"
        } else if effective < 0.34 {
            symbolName = "speaker.wave.1.fill"
        } else if effective < 0.67 {
            symbolName = "speaker.wave.2.fill"
        } else {
            symbolName = "speaker.wave.3.fill"
        }
        let img = NSImage(systemSymbolName: symbolName, accessibilityDescription: "Mute")
        muteButton?.image = img
        volumePanelMuteButton?.image = img
        volumePanelMuteButton?.contentTintColor = (audio.isMuted || effective <= 0.001) ? .systemOrange : .labelColor
    }

    @objc private func volumeSliderChanged(_ sender: NSSlider) {
        audio.setVolume(Float(sender.doubleValue))
        updateAudioControlsUI()
        let pct = Int(round((audio.isMuted ? 0.0 : audio.volume) * 100.0))
        showToast(audio.isMuted ? "Muted" : "Volume: \(pct)%")
        showHUDTemporarily()
    }

    @objc private func volumeUp() {
        audio.adjustVolume(by: 0.1)
        updateAudioControlsUI()
        let pct = Int(round(audio.volume * 100.0))
        showToast("Volume: \(pct)%")
        showHUDTemporarily()
    }

    @objc private func volumeDown() {
        audio.adjustVolume(by: -0.1)
        updateAudioControlsUI()
        let pct = Int(round((audio.isMuted ? 0.0 : audio.volume) * 100.0))
        showToast(audio.isMuted ? "Muted" : "Volume: \(pct)%")
        showHUDTemporarily()
    }

    @objc private func toggleMute() {
        let next = !audio.isMuted
        audio.setMuted(next)
        updateAudioControlsUI()
        let pct = Int(round(audio.volume * 100.0))
        showToast(next ? "Muted" : "Volume: \(pct)%")
        showHUDTemporarily()
    }

    private func updateFullscreenButtonUI(isFull: Bool) {
        fullscreenButton?.image = NSImage(
            systemSymbolName: isFull ? "arrow.down.right.and.arrow.up.left" : "arrow.up.left.and.arrow.down.right",
            accessibilityDescription: "Toggle Full Screen"
        )
        fullscreenButton?.toolTip = isFull ? "Exit Full Screen (⌃⌘F)" : "Enter Full Screen (⌃⌘F)"
    }

    @objc private func toggleFullscreen() {
        window.toggleFullScreen(nil)
        showHUDTemporarily()
    }

    @objc private func toggleAlwaysOnTop() {
        isAlwaysOnTop.toggle()
        window.level = isAlwaysOnTop ? .floating : .normal
        pinButton.image = NSImage(
            systemSymbolName: isAlwaysOnTop ? "pin.fill" : "pin",
            accessibilityDescription: "Always on Top"
        )
        pinButton.contentTintColor = isAlwaysOnTop ? .systemGreen : .labelColor
        showToast(isAlwaysOnTop ? "Always on Top: ON" : "Always on Top: OFF")
        showHUDTemporarily()
    }

    @objc private func openAccountDialog() {
        showLoginDialog()
    }

    @objc private func checkForUpdatesManually() {
        checkForUpdates(manual: true)
    }

    private func checkForUpdates(manual: Bool) {
        if isUpdating { return }
        DispatchQueue.global(qos: .utility).async { [weak self] in
            let info = AppUpdater.check()
            DispatchQueue.main.async {
                guard let self = self else { return }
                if info.available {
                    self.availableUpdate = info
                    self.updateButton?.toolTip = "有新版 v\(info.latestVersion) 可更新"
                    self.updateButton?.isHidden = false
                    self.showToast("有新版 v\(info.latestVersion) 可更新")
                    self.showHUDTemporarily()
                    if manual {
                        self.promptInstallUpdate()
                    }
                } else if manual {
                    let alert = NSAlert()
                    if info.error.isEmpty {
                        alert.messageText = "目前已是最新版本"
                        alert.informativeText = "目前版本：v\(info.currentVersion)"
                        alert.alertStyle = .informational
                    } else {
                        alert.messageText = "目前無法取得更新資訊"
                        alert.informativeText = "目前版本：v\(info.currentVersion)\n\(info.error)"
                        alert.alertStyle = .warning
                    }
                    alert.addButton(withTitle: "好")
                    alert.runModal()
                }
            }
        }
    }

    @objc private func promptInstallUpdate() {
        guard let info = availableUpdate, info.available, !isUpdating else { return }
        let alert = NSAlert()
        alert.messageText = "發現 FreeSpotCam 新版本 v\(info.latestVersion)"
        var body = "目前版本：v\(info.currentVersion)\n最新版本：v\(info.latestVersion)"
        if !info.releaseNotes.isEmpty {
            body += "\n\n更新內容：\n\(info.releaseNotes)"
        }
        alert.informativeText = body
        alert.alertStyle = .informational
        alert.addButton(withTitle: "立即更新並重啟")
        alert.addButton(withTitle: "稍後")
        guard alert.runModal() == .alertFirstButtonReturn else { return }

        isUpdating = true
        updateButton?.isEnabled = false
        showToast("正在下載更新 v\(info.latestVersion)…")
        showHUDTemporarily()

        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            var lastPct = -1
            let started = AppUpdater.downloadAndInstall(
                info: info,
                onProgress: { pct in
                    guard pct != lastPct else { return }
                    lastPct = pct
                    DispatchQueue.main.async {
                        self?.showToast("下載更新中 \(pct)%")
                    }
                },
                onFailure: { msg in
                    DispatchQueue.main.async {
                        guard let self = self else { return }
                        self.isUpdating = false
                        self.updateButton?.isEnabled = true
                        let errAlert = NSAlert()
                        errAlert.messageText = "更新失敗"
                        errAlert.informativeText = msg
                        errAlert.alertStyle = .warning
                        errAlert.addButton(withTitle: "好")
                        errAlert.runModal()
                    }
                }
            )
            if started {
                DispatchQueue.main.async {
                    guard let self = self else { return }
                    self.showToast("更新完成，正在重新啟動…")
                    DispatchQueue.main.asyncAfter(deadline: .now() + 0.3) {
                        NSApp.terminate(nil)
                    }
                }
            }
        }
    }

    @objc private func signOutFromMenu() {
        let alert = NSAlert()
        alert.messageText = "確定要登出 SpotCam 帳號嗎？"
        alert.informativeText = "這會移除本機儲存的 cloud_auth.json 並停用雲端 PTZ 控制。"
        alert.alertStyle = .warning
        alert.addButton(withTitle: "登出")
        alert.addButton(withTitle: "取消")
        guard alert.runModal() == .alertFirstButtonReturn else { return }
        SpotCamCloudAccount.clearAuth()
        handleSignedOut()
    }

    private func bindSetupPortal() {
        setupPortal.updateSnapshot(config: config, ptzEnabled: cloudPTZ.isConfigured)
        setupPortal.onStateChanged = { [weak self] running, url in
            guard let self = self else { return }
            self.accountButton?.contentTintColor = running ? .systemCyan : .labelColor
            if running && !url.isEmpty {
                self.currentSetupUrl = url
                self.setupUrlButton?.title = url
                self.setupQrImageView?.image = QrCodeHelper.makeImage(for: url, modulePx: 6)
                self.setupOverlayView?.isHidden = false
                self.showHUDTemporarily()
            } else {
                self.setupOverlayView?.isHidden = true
            }
        }
        setupPortal.onReload = { [weak self] cfgChanged, newCfg, toast in
            guard let self = self else { return }
            if cfgChanged {
                self.reloadCameraAndCloud(newConfig: newCfg)
            } else {
                self.handleSignedOut()
            }
            if !toast.isEmpty {
                self.showToast(toast)
            }
        }
    }

    @objc private func openSetupURLInBrowser() {
        guard let url = URL(string: currentSetupUrl) else { return }
        NSWorkspace.shared.open(url)
    }

    @objc private func closeSetupPortal() {
        setupPortal.stop()
    }

    private func showLoginDialog() {
        if setupPortal.isRunning {
            setupPortal.stop()
            showToast("已關閉掃碼設定")
        } else {
            setupPortal.updateSnapshot(config: config, ptzEnabled: cloudPTZ.isConfigured)
            if !setupPortal.start() {
                showToast("無法啟動掃碼設定伺服器")
            }
        }
        showHUDTemporarily()
    }

    private func rebuildPtzHUD() {
        for btn in ptzDirButtons { btn.resetHold() }
        ptzDirButtons.removeAll()
        ptzP1Button = nil
        ptzP2Button = nil
        isPtzPanelOpen = false
        ptzHudView?.removeFromSuperview()
        ptzHudView = nil
        ptzToggleButton?.isHidden = !cloudPTZ.isConfigured
        ptzToggleButton?.contentTintColor = .labelColor
        if cloudPTZ.isConfigured, let container = containerView {
            buildPtzHUD(in: container)
        }
    }

    private func reloadCameraAndCloud(newConfig: AppConfig) {
        cloudPTZ.stop()
        client.stop()

        config = newConfig
        video.reset()
        client = OwspClient(config: config)
        bindClient()
        window.title = "FreeSpotCam — \(config.sn)"
        client.start()

        cloudPTZ = SpotCamCloudPTZ(sn: config.sn, fallbackUID: config.uid)
        rebuildPtzHUD()
        bindAndStartPTZ()
        setupPortal.updateSnapshot(config: config, ptzEnabled: cloudPTZ.isConfigured)
        buildMenuBar()
        showToast("已切換攝影機：\(config.sn)")
        showHUDTemporarily()
    }

    private func handleSignedOut() {
        cloudPTZ.stop()
        cloudPTZ = SpotCamCloudPTZ(sn: config.sn, fallbackUID: config.uid)
        rebuildPtzHUD()
        setupPortal.updateSnapshot(config: config, ptzEnabled: false)
        buildMenuBar()
        showToast("已登出雲端帳號")
        showHUDTemporarily()
    }

    @objc private func reconnectNow() {
        video.reset()
        client.reconnect()
        showToast("Reconnecting…")
        showHUDTemporarily()
    }

    @objc private func ptzUp() {
        showHUDTemporarily()
        cloudPTZ.move(cmd: "up", angle: 1, label: "UP 1")
    }

    @objc private func ptzDown() {
        showHUDTemporarily()
        cloudPTZ.move(cmd: "down", angle: 1, label: "DOWN 1")
    }

    @objc private func ptzLeft() {
        showHUDTemporarily()
        cloudPTZ.move(cmd: "left", angle: 1, label: "LEFT 1")
    }

    @objc private func ptzRight() {
        showHUDTemporarily()
        cloudPTZ.move(cmd: "right", angle: 1, label: "RIGHT 1")
    }

    @objc private func ptzHome() {
        showHUDTemporarily()
        cloudPTZ.move(cmd: "home", angle: 0, label: "HOME")
    }

    @objc private func ptzPreset1() {
        showHUDTemporarily()
        cloudPTZ.goPreset(index: 1)
    }

    @objc private func ptzPreset2() {
        showHUDTemporarily()
        cloudPTZ.goPreset(index: 2)
    }
}

// MARK: - Entry Point

@main
struct FreeSpotCamMain {
    static func main() {
        fsc_global_init()
        let args = CommandLine.arguments
        if let idx = args.firstIndex(of: "--self-test") {
            let secs = (idx + 1 < args.count ? Double(args[idx + 1]) : nil) ?? 5.0
            exit(runSelfTest(seconds: secs))
        }
        if args.contains("--test-ptz") {
            let config = AppConfig.load()
            let ptz = SpotCamCloudPTZ(sn: config.sn, fallbackUID: config.uid)
            exit(ptz.runSelfTest())
        }
        if args.contains("--test-login-list") {
            exit(SpotCamCloudAccount.runLoginListTest())
        }
        if args.contains("--check-update") {
            exit(AppUpdater.runCheckJSON())
        }

        let app = NSApplication.shared
        app.setActivationPolicy(.regular)
        let delegate = AppDelegate()
        app.delegate = delegate
        app.run()
    }
}
