import SwiftUI
import AVFoundation
import CoreImage
import Combine

/// Glues CameraController + AudioEngine + EffectsProcessor + VideoEncoder + TransportServer.
final class StreamEngine: ObservableObject {
    @Published var status = "Starting..."
    @Published var connected = false

    // Performance & workflow modes
    @Published var pcOffload = false {
        didSet {
            guard pcOffload != oldValue, !suppress else { return }
            effects.update { $0.pcOffload = self.pcOffload }
            if pcOffload {
                status = "PC Offload ON (zero phone GPU effects — locked FPS!)"
            }
            reconfigure()
            sendState()
        }
    }
    @Published var lowestLatency = false {
        didSet {
            guard lowestLatency != oldValue, !suppress else { return }
            effects.update { $0.lowestLatency = self.lowestLatency }
            if lowestLatency {
                suppress = true
                stabilization = 0
                rawPassthrough = false
                toneMapLog = false
                cinematic = false
                retouchEnabled = false
                background = .none
                if colorProfile != .srgb { colorProfile = .srgb }
                suppress = false
                status = "Lowest Latency ON (8-bit sRGB, effects/stab/Cinematic off)"
            }
            reconfigure()
        }
    }
    @Published var colorProfile: ColorProfile = .srgb {
        didSet {
            guard colorProfile != oldValue, !suppress else { return }
            if colorProfile.is10Bit && codec == .h264 {
                suppress = true; codec = .hevc; suppress = false
            }
            updateEffectsColorFlags()
            reconfigure()
        }
    }
    /// True = send untouched 10-bit Log/HLG for external grading; False = apply native grade/LUT/retouch on phone.
    /// NOTE: Does NOT downgrade 10-bit capture or HEVC Main10 encoding!
    @Published var rawPassthrough = false {
        didSet {
            guard rawPassthrough != oldValue, !suppress else { return }
            updateEffectsColorFlags()
            reconfigureEncoder()
            sendState()
        }
    }
    @Published var toneMapLog = false {
        didSet {
            guard toneMapLog != oldValue, !suppress else { return }
            updateEffectsColorFlags()
            reconfigureEncoder()
            sendState()
        }
    }
    @Published var availableProfiles: [ColorProfile] = [.srgb]
    @Published var colorProfileNotes: [String: String] = [:]
    @Published var colorDebug = ""
    @Published var cinematicSupported = true
    @Published var lastConfigError = ""

    // Capture format — DEFAULT: Back Main camera, 4K (3840x2160), 30 fps, Cinematic ON (f/2.0)
    @Published var lens: Lens = .backWide { didSet { if lens != oldValue && !suppress { lensOrCinematicChanged() } } }
    @Published var cinematic = true {
        didSet {
            guard cinematic != oldValue, !suppress else { return }
            if cinematic {
                suppress = true
                if lowestLatency { lowestLatency = false }
                manualFocus = false
                centerStage = false
                suppress = false
            }
            lensOrCinematicChanged()
        }
    }
    @Published var mode = VideoMode(width: 3840, height: 2160) { didSet { if mode != oldValue && !suppress { modeChanged() } } }
    @Published var fps = 30 { didSet { if fps != oldValue && !suppress { reconfigure() } } }
    @Published var options: [ModeOption] = []
    @Published var crop = 0 { didSet { if crop != oldValue { camera.setCrop(crop) } } }
    /// 0 = Auto (Horizon via RotationCoordinator), 1 = 0°, 2 = 90°, 3 = 180°, 4 = 270°
    @Published var orientation = 0 { didSet { if orientation != oldValue { camera.setRotationMode(orientation) } } }
    @Published var effectiveAngle = 1
    @Published var mirrored = false { didSet { if mirrored != oldValue { reconfigure() } } }

    // Encoder
    @Published var codec: VideoCodec = .hevc { didSet { if codec != oldValue { reconfigureEncoder() } } }
    @Published var autoBitrate = true { didSet { if autoBitrate != oldValue { reconfigureEncoder() } } }
    @Published var bitrateMbps = 30.0 { didSet { if !autoBitrate && bitrateMbps != oldValue { reconfigureEncoder() } } }
    @Published var effectiveBitrateMbps = 0.0

    // Cinematic aperture (default f/2.0!)
    @Published var cinematicActive = false
    @Published var aperture = 2.0 { didSet { camera.setSimulatedAperture(Float(aperture)) } }
    @Published var apertureRange: ClosedRange<Double> = 1.4...16

    // Camera controls
    static let stabModes: [(String, AVCaptureVideoStabilizationMode)] = [
        ("Off", .off), ("Low Latency", .lowLatency), ("Standard", .standard), ("Cinematic", .cinematic),
        ("Cinematic Extended", .cinematicExtended), ("Cinematic Ext. Enh.", .cinematicExtendedEnhanced),
        ("Preview Optimized", .previewOptimized), ("Auto", .auto)
    ]
    @Published var stabilization = 0 {
        didSet { camera.setStabilization(Self.stabModes[max(0, min(Self.stabModes.count - 1, stabilization))].1) }
    }
    @Published var zoomRange: ClosedRange<Double> = 1...10
    @Published var lowLightBoost = true { didSet { if lowLightBoost != oldValue { camera.setLowLightBoost(lowLightBoost) } } }
    @Published var centerStage = false { didSet { if centerStage != oldValue { camera.setCenterStage(centerStage) } } }
    @Published var zoom = 1.0 { didSet { camera.setZoom(CGFloat(zoom)) } }
    @Published var torchPct = 0.0 { didSet { camera.setTorchLevel(Float(torchPct / 100)) } }
    @Published var lockExposure = false { didSet { if lockExposure != oldValue { applyExposure() } } }
    @Published var lockFocus = false { didSet { if lockFocus != oldValue { applyFocus() } } }

    // Screen blanking (only auto-triggers after 1 min while PC is connected — saves GPU!)
    @Published var dimScreen = false {
        didSet {
            guard dimScreen != oldValue else { return }
            setDim(dimScreen)
            if !dimScreen { lastActivity = CACurrentMediaTime() }
        }
    }
    @Published var autoDim = true

    // Manual exposure / focus / WB
    @Published var exposureBias = 0.0 { didSet { camera.setExposureBias(Float(exposureBias)) } }
    @Published var manualExposure = false { didSet { if manualExposure != oldValue { applyExposure() } } }
    @Published var iso = 200.0 { didSet { if manualExposure { applyExposure() } } }
    @Published var shutterDenominator = 60.0 { didSet { if manualExposure { applyExposure() } } }
    @Published var manualFocus = false { didSet { if manualFocus != oldValue { applyFocus() } } }
    @Published var focusPosition = 0.5 { didSet { if manualFocus { applyFocus() } } }
    @Published var manualWB = false { didSet { if manualWB != oldValue { applyWB() } } }
    @Published var kelvin = 5000.0 { didSet { if manualWB { applyWB() } } }

    // Effects & LUT
    @Published var background: BackgroundMode = .none { didSet { effects.update { $0.background = self.background } } }
    @Published var blurRadius = 18.0 { didSet { effects.update { $0.blurRadius = self.blurRadius } } }
    @Published var lutName: String?
    @Published var lutIntensity = 1.0 { didSet { effects.update { $0.lutIntensity = self.lutIntensity } } }
    @Published var brightness = 0.0 { didSet { effects.update { $0.brightness = self.brightness } } }
    @Published var saturation = 1.0 { didSet { effects.update { $0.saturation = self.saturation } } }
    @Published var contrast = 1.0 { didSet { effects.update { $0.contrast = self.contrast } } }
    @Published var sharpness = 0.0 { didSet { effects.update { $0.sharpness = self.sharpness } } }
    @Published var vignette = 0.0 { didSet { effects.update { $0.vignette = self.vignette } } }

    // Pro frequency-separation face retouching
    @Published var retouchEnabled = false { didSet { effects.update { $0.retouchEnabled = self.retouchEnabled } } }
    @Published var retouchSmooth = 0.45 { didSet { effects.update { $0.retouchSmooth = self.retouchSmooth } } }
    @Published var retouchTexture = 0.65 { didSet { effects.update { $0.retouchTexture = self.retouchTexture } } }
    @Published var retouchShine = 0.35 { didSet { effects.update { $0.retouchShine = self.retouchShine } } }
    @Published var retouchUnderEye = 0.25 { didSet { effects.update { $0.retouchUnderEye = self.retouchUnderEye } } }
    @Published var retouchEyeClarity = 0.35 { didSet { effects.update { $0.retouchEyeClarity = self.retouchEyeClarity } } }
    @Published var retouchTeeth = 0.25 { didSet { effects.update { $0.retouchTeeth = self.retouchTeeth } } }
    @Published var retouchGlow = 0.0 { didSet { effects.update { $0.retouchGlow = self.retouchGlow } } }
    @Published var retouchWarmth = 0.0 { didSet { effects.update { $0.retouchWarmth = self.retouchWarmth } } }

    // Blackmagic monitoring HUD guides (phone overlay only)
    @Published var showGrid = false
    @Published var showSafeArea = false
    @Published var showCrosshair = false
    @Published var showTimecode = true
    @Published var guideAspect = 0 // 0 Off, 1 16:9, 2 9:16, 3 2.39:1, 4 4:3, 5 1:1

    // Audio / Microphone (Blackmagic-grade)
    @Published var audioEnabled = true { didSet { audio.enabled = audioEnabled; audio.applySettings() } }
    @Published var audioMuted = false { didSet { audio.muted = audioMuted } }
    @Published var audioGain = 1.0 { didSet { audio.gain = Float(audioGain); if audio.isGainSettable { audio.applySettings() } } }
    @Published var audioHPF = false { didSet { audio.highPass = audioHPF } }
    @Published var audioVoiceIso = false { didSet { audio.voiceIsolation = audioVoiceIso; audio.applySettings() } }
    @Published var audioSampleRate = 48000.0 { didSet { audio.targetSampleRate = audioSampleRate; audio.applySettings() } }
    @Published var audioChannelMode = 0 { didSet { audio.channelMode = audioChannelMode; audio.applySettings() } }
    @Published var selectedMicUID = "" { didSet { audio.selectedInputUID = selectedMicUID; audio.applySettings(); refreshAudioLists() } }
    @Published var selectedDataSource = "" { didSet { audio.selectedDataSource = selectedDataSource; audio.applySettings(); refreshAudioLists() } }
    @Published var selectedPolar = "" { didSet { audio.selectedPolarPattern = selectedPolar; audio.applySettings() } }
    @Published var micOptions: [AudioInputOption] = []
    @Published var micDataSources: [String] = []
    @Published var micPolars: [String] = []
    @Published var vuPeakL: Float = -60
    @Published var vuPeakR: Float = -60

    // Local iPhone recording
    @Published var localRecording = false
    @Published var localRecordNote = ""

    let camera = CameraController()
    let audio = AudioEngine()
    private let encoder = VideoEncoder()
    private let effects = EffectsProcessor()
    private let server = TransportServer()
    private var started = false
    private var suppress = false
    private var bag = Set<AnyCancellable>()
    private var statePending = false
    private(set) var thermalState = ProcessInfo.processInfo.thermalState
    private var lastKeyRequest = 0.0
    private var lastActivity = CACurrentMediaTime()
    private var autoDimTimer: Timer?
    private var statsTimer: Timer?
    private var savedBrightness: CGFloat = 0.5
    private var isBrightnessZeroed = false
    private let countLock = NSLock()
    private var capCount = 0, encCount = 0, dropCount = 0
    private var droppedFps = 0, capFps = 0, encFps = 0
    private var audioTxPackets: UInt64 = 0
    private var micPermissionDenied = false
    private var encW = 0, encH = 0
    private var active10Bit = false
    private var configInFlight = false
    private var configDirty = false
    private var confirmedColor: ColorProfile = .srgb
    private var standardHDRActive = false
    private var hdrUsesP3 = false

    var addresses: [String] { TransportServer.localIPv4Addresses() }
    var fpsOptions: [Int] { options.first(where: { $0.mode == mode })?.fps ?? [30] }

    init() {
        startAutoDim()
        encoder.onError = { [weak self] msg in DispatchQueue.main.async { self?.status = msg; self?.lastConfigError = msg } }
        encoder.onFormatMismatch = { [weak self] w, h, _ in
            guard let self else { return }
            self.countLock.lock(); self.encW = w; self.encH = h; self.countLock.unlock()
            DispatchQueue.main.async { self.reconfigureEncoder() }
        }
        encoder.onFrame = { [weak self] data, isKey, pts in
            guard let self else { return }
            self.countLock.lock(); self.encCount += 1; self.countLock.unlock()
            let pkt = makeVideoPacket(annexB: data, isKey: isKey, ptsUs: pts)
            if !self.server.send(pkt, droppable: !isKey) {
                self.countLock.lock(); self.dropCount += 1; self.countLock.unlock()
                let now = CACurrentMediaTime()
                if now - self.lastKeyRequest > 1 { self.lastKeyRequest = now; self.encoder.requestKeyFrame() }
            }
        }
        audio.onAudio = { [weak self] pcm, sr, ch, pts in
            guard let self, self.server.isConnected else { return }
            if self.server.send(makeAudioPacket(pcm16: pcm, sampleRate: sr, channels: ch, ptsUs: pts), droppable: true) {
                self.countLock.lock(); self.audioTxPackets &+= 1; self.countLock.unlock()
            }
        }
        audio.onDevicesChanged = { [weak self] in self?.refreshAudioLists(); self?.sendState() }
        camera.onNeedReconfigure = { [weak self] in self?.reconfigure() }
        camera.onSoftwareCrop = { [weak self] aspect in self?.effects.update { $0.softwareCropAspect = aspect } }
        camera.onEffectiveAngle = { [weak self] a in self?.effectiveAngle = a }
        camera.onLocalRecordStatus = { [weak self] rec, note in
            self?.localRecording = rec
            self?.localRecordNote = note
            self?.sendState()
        }
        effects.onOutput = { [weak self] out, pts in
            guard let self, self.server.isConnected else { return }
            let w = CVPixelBufferGetWidth(out), h = CVPixelBufferGetHeight(out)
            self.countLock.lock()
            let busy = self.configInFlight
            let changed = (!busy && (w != self.encW || h != self.encH))
            if changed { self.encW = w; self.encH = h }
            self.countLock.unlock()
            if busy { return }
            if changed {
                DispatchQueue.main.async { self.reconfigureEncoder() }
                return
            }
            self.encoder.encode(out, pts: pts)
        }
        camera.onFrame = { [weak self] pb, pts in
            guard let self, self.server.isConnected else { return }
            self.countLock.lock(); self.capCount += 1; self.countLock.unlock()
            // Stage 1 is now 100% NON-BLOCKING: zero-copy bypass or 1-slot async GPU mailbox!
            self.effects.submit(pb, pts: pts, fps: self.fps)
        }
        camera.onHardwareZoom = { [weak self] v in
            guard let self else { return }
            self.zoom = max(self.zoomRange.lowerBound, min(v, self.zoomRange.upperBound))
        }
        camera.onHardwareAperture = { [weak self] v in
            guard let self, self.cinematicActive else { return }
            self.aperture = min(max(v, self.apertureRange.lowerBound), self.apertureRange.upperBound)
        }
        server.onConnect = { [weak self] in
            DispatchQueue.main.async {
                guard let self else { return }
                self.connected = true
                self.lastActivity = CACurrentMediaTime()
                self.status = "PC connected"
                self.sendHello()
                self.sendState()
                self.encoder.requestKeyFrame()
            }
        }
        server.onDisconnect = { [weak self] in
            DispatchQueue.main.async {
                guard let self else { return }
                self.connected = false
                self.status = "Waiting for PC"
                if self.dimScreen { self.dimScreen = false }
                self.lastActivity = CACurrentMediaTime()
            }
        }
        server.onControl = { [weak self] data in
            guard let s = String(data: data, encoding: .utf8) else { return }
            if s.contains("\"keyframe\"") { self?.encoder.requestKeyFrame() }
            if s.contains("\"codec\"") && s.contains("h264") && !s.contains("\"set\"") {
                DispatchQueue.main.async { self?.codec = .h264 }
            }
            if let obj = try? JSONSerialization.jsonObject(with: data) as? [String: Any],
               let cmd = obj["cmd"] as? String {
                DispatchQueue.main.async {
                    switch cmd {
                    case "set": if let k = obj["key"] as? String, let v = obj["value"] { self?.applyRemote(k, v) }
                    case "focus": if let x = obj["x"] as? Double, let y = obj["y"] as? Double { self?.tapFocus(CGPoint(x: x, y: y)) }
                    case "record": if let on = obj["value"] as? Bool { self?.setLocalRecording(on) }
                    case "state": self?.sendState()
                    case "reset": self?.resetDefaults()
                    default: break
                    }
                }
            }
        }
        objectWillChange
            .sink { [weak self] _ in
                guard let self, !self.statePending else { return }
                self.statePending = true
                DispatchQueue.main.asyncAfter(deadline: .now() + 0.25) { self.statePending = false; self.sendState() }
            }.store(in: &bag)
        statsTimer = Timer.scheduledTimer(withTimeInterval: 0.25, repeats: true) { [weak self] _ in
            guard let self else { return }
            if !self.dimScreen {
                self.vuPeakL = self.audio.peakL
                self.vuPeakR = self.audio.peakR
            }
        }
        Timer.scheduledTimer(withTimeInterval: 1, repeats: true) { [weak self] _ in
            guard let self else { return }
            self.countLock.lock()
            let c = self.capCount, e = self.encCount, dr = self.dropCount
            self.capCount = 0; self.encCount = 0; self.dropCount = 0
            self.droppedFps = dr; self.capFps = c; self.encFps = e
            self.countLock.unlock()
            self.sendState()
        }
        NotificationCenter.default.addObserver(forName: ProcessInfo.thermalStateDidChangeNotification, object: nil, queue: .main) { [weak self] _ in
            self?.thermalState = ProcessInfo.processInfo.thermalState
            self?.objectWillChange.send()
        }
        NotificationCenter.default.addObserver(forName: UIApplication.willResignActiveNotification, object: nil, queue: .main) { [weak self] _ in
            self?.restoreBrightnessTemporarily()
        }
        NotificationCenter.default.addObserver(forName: UIApplication.willTerminateNotification, object: nil, queue: .main) { [weak self] _ in
            self?.restoreBrightnessTemporarily()
        }
        NotificationCenter.default.addObserver(forName: UIApplication.didBecomeActiveNotification, object: nil, queue: .main) { [weak self] _ in
            guard let self else { return }
            if self.dimScreen && self.connected { self.setDim(true) }
        }
        UIApplication.shared.isIdleTimerDisabled = true
        camera.requestAccess { [weak self] ok in
            guard let self else { return }
            if ok {
                self.audio.requestAccess { ok in
                    self.micPermissionDenied = !ok
                    if ok {
                        self.audio.start()
                    }
                    self.refreshAudioLists()
                    self.sendState()
                }
                self.server.start()
                self.started = true
                self.applyStartupDefaults()
                self.reconfigure()
                self.status = "Waiting for PC"
            } else {
                self.status = "Camera permission denied"
            }
        }
    }

    deinit {
        autoDimTimer?.invalidate()
        statsTimer?.invalidate()
        restoreBrightnessTemporarily()
        audio.stop()
        server.stop()
        camera.stop()
    }

    func touch() { lastActivity = CACurrentMediaTime() }

    private func startAutoDim() {
        autoDimTimer?.invalidate()
        autoDimTimer = Timer.scheduledTimer(withTimeInterval: 2, repeats: true) { [weak self] _ in
            guard let self, self.autoDim, self.connected, !self.dimScreen else { return }
            if CACurrentMediaTime() - self.lastActivity >= 60 { self.dimScreen = true }
        }
    }

    func refreshAudioLists() {
        micOptions = audio.availableInputs
        micDataSources = audio.availableDataSources
        micPolars = audio.availablePolarPatterns
    }

    func setLocalRecording(_ on: Bool) {
        if on { camera.startLocalRecording() } else { camera.stopLocalRecording() }
    }

    private func updateEffectsColorFlags() {
        effects.update {
            $0.pcOffload = self.pcOffload
            $0.rawPassthrough = self.rawPassthrough
            $0.lowestLatency = self.lowestLatency
            // Capture/encoder 10-bit depth is independent of rawPassthrough!
            $0.output10Bit = self.active10Bit || (!self.lowestLatency && self.confirmedColor.is10Bit)
            $0.activeProfile = self.confirmedColor
            $0.toneMapToRec709 = self.toneMapLog && !self.pcOffload && CaptureCapabilityRules.needsRec709Conversion(self.confirmedColor)
        }
    }

    private func refreshColorCapabilities() {
        let caps = camera.colorCapabilities(
            lens: lens, mode: mode, fps: fps,
            cinematic: cinematic, lowestLatency: lowestLatency
        )
        availableProfiles = caps.profiles
        colorProfileNotes = caps.notes
        colorDebug = camera.colorSpaceDebugSummary(lens: lens, cinematic: cinematic)
        cinematicSupported = camera.cinematicSupported(for: lens)
    }

    /// Picks Back Main 4K@30 Cinematic when supported, falling back cleanly:
    /// Main 4K@30 Cinematic -> Main 1080p@30 Cinematic -> Main 4K@30 Standard -> Main 1080p@30 Standard.
    private func applyStartupDefaults() {
        let cinOpts = CameraController.availableModes(lens: .backWide, cinematic: true)
        let stdOpts = CameraController.availableModes(lens: .backWide, cinematic: false)
        let choice = CaptureCapabilityRules.resolveStartupDefault(
            cinematicModes: cinOpts.map { ($0.mode.width, $0.mode.height, $0.fps) },
            standardModes: stdOpts.map { ($0.mode.width, $0.mode.height, $0.fps) }
        )
        suppress = true
        lens = .backWide
        cinematic = choice.cinematic
        mode = VideoMode(width: choice.width, height: choice.height)
        fps = choice.fps
        aperture = 2.0
        suppress = false
        refreshOptions()
    }

    private func refreshOptions() {
        options = CameraController.availableModes(lens: lens, cinematic: cinematic)
        if options.isEmpty {
            status = cinematic ? "No Cinematic formats on \(lens.rawValue)" : "No video formats found"
        }
        suppress = true
        if !options.contains(where: { $0.mode == mode }) {
            mode = options.first(where: { $0.mode.height == 1080 })?.mode ?? options.last?.mode ?? mode
        }
        if !fpsOptions.contains(fps) { fps = fpsOptions.contains(30) ? 30 : (fpsOptions.first ?? 30) }
        suppress = false
        refreshColorCapabilities()
    }

    private func lensOrCinematicChanged() {
        if cinematic && lens != .backWide && lens != .front {
            suppress = true; lens = .backWide; suppress = false
        }
        refreshOptions()
        reconfigure()
    }

    private func modeChanged() {
        if suppress { return }
        if !fpsOptions.contains(fps) {
            suppress = true; fps = fpsOptions.contains(30) ? 30 : (fpsOptions.first ?? 30); suppress = false
        }
        refreshColorCapabilities()
        reconfigure()
    }

    /// Serialized, coalescing configuration transaction: prevents overlapping AVCaptureSession or encoder changes.
    private func reconfigure() {
        guard started, !suppress else { return }
        if configInFlight {
            configDirty = true
            return
        }
        configInFlight = true
        configDirty = false
        effects.resetTransientState()
        refreshColorCapabilities()

        let wantLens = lens
        // When PC Offload is ON, turn OFF hardware Cinematic on iPhone so phone drops zero FPS
        // and sends a crisp zero-delay stream; PC simulates Cinematic bokeh & retouch on RTX/CPU!
        let wantCin = pcOffload ? false : cinematic
        let wantMode = mode
        let wantFps = fps
        let wantColor = colorProfile
        let wantRaw = pcOffload ? true : rawPassthrough
        let wantLowLat = lowestLatency
        let wantMirror = mirrored

        camera.setStabilization(Self.stabModes[max(0, min(Self.stabModes.count - 1, stabilization))].1)
        camera.setRotationMode(orientation)
        camera.prepareCrop(crop)
        camera.configure(
            lens: wantLens, cinematic: wantCin, mode: wantMode, fps: wantFps,
            colorProfile: wantColor, rawPassthrough: wantRaw,
            lowestLatency: wantLowLat, mirrored: wantMirror
        ) { [weak self] r in
            guard let self else { return }
            self.cinematicActive = r.cinematicActive
            self.active10Bit = r.output10Bit
            self.confirmedColor = r.activeColor
            self.standardHDRActive = r.standardHDRActive
            self.hdrUsesP3 = r.hdrUsesP3

            // Reset encW/encH so the first post-config frame matches cleanly without double-reconfigure!
            self.countLock.lock(); self.encW = wantMode.width; self.encH = wantMode.height; self.countLock.unlock()

            // Sync UI state to the ACTUAL confirmed profile (never silently lie!)
            if self.colorProfile != r.activeColor && !self.lowestLatency {
                self.suppress = true
                self.colorProfile = r.activeColor
                self.suppress = false
            }
            self.updateEffectsColorFlags()
            self.refreshColorCapabilities()

            if let range = r.apertureRange {
                self.apertureRange = Double(range.lowerBound)...Double(range.upperBound)
                self.aperture = Double(r.apertureDefault ?? CaptureCapabilityRules.clampedAperture(
                    requested: 2.0, min: range.lowerBound, max: range.upperBound
                ))
            }
            if !r.ok {
                self.lastConfigError = r.diag.isEmpty ? "\(wantLens.rawValue) can't do \(wantMode.label)@\(wantFps)" : r.diag
                self.status = self.lastConfigError
            } else {
                self.lastConfigError = r.colorFallbackNote
                if wantCin && !r.cinematicActive {
                    self.status = "Cinematic OFF: \(wantLens.rawValue) \(wantMode.label)@\(wantFps) [\(r.diag)]"
                } else if r.cinematicActive {
                    self.status = "Cinematic f/\(String(format: "%.1f", self.aperture)) • \(r.activeColor.label)"
                } else if !r.colorFallbackNote.isEmpty {
                    self.status = r.colorFallbackNote
                } else {
                    self.status = "\(r.activeColor.label) • \(r.output10Bit ? "10-bit" : "8-bit")"
                }
                self.reconfigureEncoder()
                self.camera.setZoom(CGFloat(self.zoom))
                self.camera.setExposureBias(Float(self.exposureBias))
                self.applyExposure(); self.applyFocus(); self.applyWB()
                self.zoomRange = self.camera.zoomRange
            }
            self.sendState()

            self.configInFlight = false
            if self.configDirty {
                self.configDirty = false
                self.reconfigure()
            }
        }
    }

    private func reconfigureEncoder() {
        guard started else { return }
        countLock.lock()
        let sw = encW > 0 ? encW : mode.width
        let sh = encH > 0 ? encH : mode.height
        countLock.unlock()
        if codec == .h264 && (sw > 4096 || sh > 4096 || (!lowestLatency && confirmedColor.is10Bit)) {
            suppress = true; codec = .hevc; suppress = false
            status = "Switched to HEVC (required for >4096px or 10-bit Log/HLG)"
        }
        let forceRec709 = toneMapLog && !rawPassthrough && !lowestLatency && CaptureCapabilityRules.needsRec709Conversion(confirmedColor)
        let use10 = forceRec709 ? false : CaptureCapabilityRules.resolveEncoder10Bit(
            codec: codec, colorProfile: confirmedColor,
            lowestLatency: lowestLatency, captureIs10Bit: active10Bit
        )
        let pixels = Double(sw * sh)
        let bpp = codec == .hevc ? (use10 ? 0.07 : 0.05) : 0.09
        let auto = min(140, max(6, pixels * Double(fps) * bpp / 1_000_000))
        effectiveBitrateMbps = autoBitrate ? auto : bitrateMbps
        encoder.configure(
            codec: codec, width: sw, height: sh, fps: fps,
            bitrate: Int(effectiveBitrateMbps * 1_000_000),
            colorProfile: confirmedColor, captureIs10Bit: active10Bit,
            lowestLatency: lowestLatency, forceRec709Signaling: forceRec709,
            hdrUsesP3: hdrUsesP3
        )
        // Ultra-tight send queue budget eliminates stale multi-frame buffering!
        server.sendBudgetBytes = (lowestLatency || pcOffload)
            ? max(96_000, min(750_000, Int(effectiveBitrateMbps * 1_000_000 / 8 * 0.05)))
            : max(140_000, min(1_200_000, Int(effectiveBitrateMbps * 1_000_000 / 8 * 0.10)))
        sendHello()
    }

    private var streamW: Int { countLock.lock(); defer { countLock.unlock() }; return encW > 0 ? encW : mode.width }
    private var streamH: Int { countLock.lock(); defer { countLock.unlock() }; return encH > 0 ? encH : mode.height }

    private func sendHello() {
        let alreadyRec709 = toneMapLog && !pcOffload && !rawPassthrough && !lowestLatency && CaptureCapabilityRules.needsRec709Conversion(confirmedColor)
        let d: [String: Any] = [
            "v": 2,
            "name": UIDevice.current.name,
            "width": streamW,
            "height": streamH,
            "fps": fps,
            "codec": codec.wire,
            "bitDepth": encoder.is10Bit ? 10 : 8,
            // CRITICAL: Report "srgb" wire profile when phone already converted HDR/Log -> Rec.709
            // so Windows NEVER applies a second Rec.709 tone-map pass!
            "colorProfile": alreadyRec709 ? "srgb" : confirmedColor.rawValue,
            "sourceProfile": confirmedColor.rawValue,
            "toneMappedOnPhone": alreadyRec709,
            "pcOffload": pcOffload,
            "colorActive": camera.activeColorName,
            "standardHDR": standardHDRActive,
            "cinematic": cinematicActive,
            "rawPass": rawPassthrough || pcOffload,
            "audioRate": Int(audio.activeRate),
            "audioCh": Int(audio.activeChannels)
        ]
        guard let data = try? JSONSerialization.data(withJSONObject: d) else { return }
        server.send(makePacket(type: .hello, payload: data), droppable: false)
    }

    private func applyExposure() {
        if manualExposure { camera.setManualExposure(iso: Float(iso), shutterDenominator: shutterDenominator) }
        else if lockExposure { camera.setLockExposure(true) }
        else { camera.setAutoExposure() }
    }
    private func applyFocus() {
        if manualFocus { camera.setManualFocus(Float(focusPosition)) }
        else if lockFocus { camera.setLockFocus(true) }
        else { camera.setAutoFocus() }
    }
    private func applyWB() {
        if manualWB { camera.setManualWhiteBalance(kelvin: Float(kelvin)) } else { camera.setAutoWhiteBalance() }
    }

    private static var activeScreen: UIScreen? {
        UIApplication.shared.connectedScenes
            .compactMap { $0 as? UIWindowScene }
            .first(where: { $0.activationState == .foregroundActive })?.screen
            ?? UIApplication.shared.connectedScenes.compactMap { $0 as? UIWindowScene }.first?.screen
    }

    private func setDim(_ on: Bool) {
        if on {
            if !isBrightnessZeroed {
                let cur = Self.activeScreen?.brightness ?? 0.5
                if cur > 0.05 { savedBrightness = cur }
                isBrightnessZeroed = true
            }
            Self.activeScreen?.brightness = 0
        } else {
            restoreBrightnessTemporarily()
        }
    }

    private func restoreBrightnessTemporarily() {
        guard isBrightnessZeroed else { return }
        isBrightnessZeroed = false
        Self.activeScreen?.brightness = max(0.1, savedBrightness)
    }

    func resetDefaults() {
        suppress = true
        pcOffload = false; lowestLatency = false; colorProfile = .srgb; rawPassthrough = false; toneMapLog = false
        zoom = 1; exposureBias = 0; manualExposure = false; manualFocus = false; manualWB = false
        lockExposure = false; lockFocus = false; torchPct = 0
        background = .none; brightness = 0; saturation = 1; contrast = 1; sharpness = 0; vignette = 0; lutIntensity = 1
        retouchEnabled = false; retouchSmooth = 0.45; retouchTexture = 0.65; retouchShine = 0.35
        retouchUnderEye = 0.25; retouchEyeClarity = 0.35; retouchTeeth = 0.25; retouchGlow = 0.0; retouchWarmth = 0.0
        stabilization = 0; lowLightBoost = true; centerStage = false
        orientation = 0; crop = 0; mirrored = false; dimScreen = false
        audioMuted = false; audioGain = 1.0; audioHPF = false; audioVoiceIso = false
        suppress = false
        applyStartupDefaults()
        updateEffectsColorFlags()
        reconfigure()
    }

    func tapFocus(_ normalized: CGPoint) { camera.focus(at: normalized, cinematic: cinematicActive) }

    func setReplacementImage(_ ui: UIImage?) {
        let ci = ui.flatMap { CIImage(image: $0) }
        effects.update { $0.replacementImage = ci }
    }

    func importLUT(from url: URL) {
        let ok = url.startAccessingSecurityScopedResource()
        defer { if ok { url.stopAccessingSecurityScopedResource() } }
        guard let text = try? String(contentsOf: url, encoding: .utf8),
              let lut = CubeLUTParser.parse(text) else { status = "Invalid .cube file"; return }
        effects.update { $0.lut = lut }
        lutName = url.deletingPathExtension().lastPathComponent
    }

    func clearLUT() {
        effects.update { $0.lut = nil }
        lutName = nil
    }

    // MARK: Remote control from PC app

    private func num(_ v: Any) -> Double? {
        if let d = v as? Double { return d }
        if let i = v as? Int { return Double(i) }
        if let b = v as? Bool { return b ? 1 : 0 }
        if let s = v as? String { return Double(s) }
        return nil
    }

    func applyRemote(_ key: String, _ v: Any) {
        let n = num(v)
        let b = (n ?? 0) != 0
        switch key {
        case "pcOffload": pcOffload = b
        case "lowestLatency": lowestLatency = b
        case "colorProfile":
            if let s = v as? String {
                let parsed = ColorProfile.fromWire(s)
                if let note = parsed.note { lastConfigError = note; status = note }
                colorProfile = parsed.profile
            }
        case "rawPass": rawPassthrough = b
        case "toneMapLog": toneMapLog = b
        case "lens": if let s = v as? String, let l = Lens(rawValue: s) { lens = l }
        case "cinematic": cinematic = b
        case "mode": if let s = v as? String, let o = options.first(where: { $0.mode.id == s }) { mode = o.mode }
        case "fps": if let n { let f = Int(n); if fpsOptions.contains(f) { fps = f } }
        case "codec": if let s = v as? String { codec = (s == "H.264") ? .h264 : .hevc }
        case "autoBitrate": autoBitrate = b
        case "bitrate": if let n { bitrateMbps = max(4, min(200, n)) }
        case "stab": if let n { stabilization = max(0, min(Self.stabModes.count - 1, Int(n))) }
        case "lowLight": lowLightBoost = b
        case "centerStage": centerStage = b
        case "zoom": if let n { zoom = max(zoomRange.lowerBound, min(n, zoomRange.upperBound)) }
        case "torchPct": if let n { torchPct = max(0, min(100, n)) }
        case "lockExposure": lockExposure = b
        case "lockFocus": lockFocus = b
        case "dim": dimScreen = b
        case "autoDim": autoDim = b; lastActivity = CACurrentMediaTime()
        case "contrast": if let n { contrast = max(0.5, min(1.8, n)) }
        case "sharp": if let n { sharpness = max(0, min(2, n)) }
        case "vignette": if let n { vignette = max(0, min(2, n)) }
        case "crop": if let n { crop = max(0, min(CameraController.cropNames.count - 1, Int(n))) }
        case "ev": if let n { exposureBias = max(-3, min(3, n)) }
        case "manualExp": manualExposure = b
        case "iso": if let n { iso = max(25, min(3200, n)) }
        case "shutter": if let n { shutterDenominator = max(30, min(1000, n)) }
        case "manualFocus": manualFocus = b
        case "focus": if let n { focusPosition = max(0, min(1, n)) }
        case "manualWB": manualWB = b
        case "kelvin": if let n { kelvin = max(2500, min(8000, n)) }
        case "aperture": if let n { aperture = max(apertureRange.lowerBound, min(n, apertureRange.upperBound)) }
        case "angle": if let n { orientation = max(0, min(4, Int(n))) }
        case "mirror": mirrored = b
        case "bg": if let s = v as? String, let m = BackgroundMode(rawValue: s) { background = m }
        case "blur": if let n { blurRadius = max(4, min(50, n)) }
        case "bright": if let n { brightness = max(-0.5, min(0.5, n)) }
        case "sat": if let n { saturation = max(0, min(2, n)) }
        case "retouch": retouchEnabled = b
        case "retouchSmooth": if let n { retouchSmooth = max(0, min(1, n)) }
        case "retouchTexture": if let n { retouchTexture = max(0, min(1, n)) }
        case "retouchShine": if let n { retouchShine = max(0, min(1, n)) }
        case "retouchUnderEye": if let n { retouchUnderEye = max(0, min(1, n)) }
        case "retouchEye": if let n { retouchEyeClarity = max(0, min(1, n)) }
        case "retouchTeeth": if let n { retouchTeeth = max(0, min(1, n)) }
        case "retouchGlow": if let n { retouchGlow = max(0, min(1, n)) }
        case "retouchWarmth": if let n { retouchWarmth = max(-1, min(1, n)) }
        case "audioEnabled": audioEnabled = b
        case "audioMuted": audioMuted = b
        case "audioGain": if let n { audioGain = max(0, min(4, n)) }
        case "audioHPF": audioHPF = b
        case "audioVoiceIso": audioVoiceIso = b
        case "audioRate": if let n { audioSampleRate = n < 46000 ? 44100 : 48000 }
        case "audioChMode": if let n { audioChannelMode = max(0, min(2, Int(n))) }
        case "micUID": if let s = v as? String { selectedMicUID = s }
        case "micSource": if let s = v as? String { selectedDataSource = s }
        case "micPolar": if let s = v as? String { selectedPolar = s }
        default: break
        }
    }

    func sendState() {
        guard server.isConnected else { return }
        countLock.lock()
        let cf = capFps, ef = encFps, df = droppedFps, ew = encW, eh = encH
        countLock.unlock()
        let availLenses = Lens.allCases.filter { $0.device(cinematic: cinematic) != nil }.map(\.rawValue)
        let d: [String: Any] = [
            "pcOffload": pcOffload,
            "renderMs": effects.lastRenderMs,
            "mailboxDrop": effects.droppedByMailbox,
            "lowestLatency": lowestLatency,
            "colorProfile": confirmedColor.rawValue,
            "colorProfiles": availableProfiles.map(\.rawValue),
            "colorProfileNotes": colorProfileNotes,
            "colorDebug": colorDebug,
            "colorActive": camera.activeColorName,
            "standardHDR": standardHDRActive,
            "standardHDRSupported": availableProfiles.contains(.hdr),
            "rawPass": rawPassthrough,
            "toneMapLog": toneMapLog,
            "toneMappedOnPhone": (toneMapLog && !rawPassthrough && !lowestLatency && CaptureCapabilityRules.needsRec709Conversion(confirmedColor)),
            "bitDepth": encoder.is10Bit ? 10 : 8,
            "lens": lens.rawValue, "lenses": availLenses,
            "cinematic": cinematic, "cinematicActive": cinematicActive,
            "cinematicSupported": cinematicSupported,
            "lastConfigError": lastConfigError,
            "mode": mode.id, "modes": options.map { $0.mode.id }, "modeLabels": options.map { $0.mode.label },
            "fps": fps, "fpsOptions": fpsOptions,
            "codec": codec.rawValue, "autoBitrate": autoBitrate, "bitrate": bitrateMbps, "effBitrate": effectiveBitrateMbps,
            "stab": stabilization, "stabActive": camera.activeStabName,
            "zMin": zoomRange.lowerBound, "zMax": zoomRange.upperBound,
            "lowLight": lowLightBoost, "centerStage": centerStage,
            "zoom": zoom, "torchPct": torchPct, "lockExposure": lockExposure, "lockFocus": lockFocus,
            "dim": dimScreen, "autoDim": autoDim,
            "contrast": contrast, "sharp": sharpness, "vignette": vignette,
            "crop": crop, "dropped": df, "ev": exposureBias,
            "manualExp": manualExposure, "iso": iso, "shutter": shutterDenominator,
            "manualFocus": manualFocus, "focus": focusPosition, "manualWB": manualWB, "kelvin": kelvin,
            "aperture": aperture, "apMin": apertureRange.lowerBound, "apMax": apertureRange.upperBound,
            "angle": orientation, "effAngle": effectiveAngle,
            "capFps": cf, "encFps": ef, "encW": ew, "encH": eh, "mirror": mirrored,
            "bg": background.rawValue, "blur": blurRadius, "bright": brightness, "sat": saturation,
            "retouch": retouchEnabled, "retouchSmooth": retouchSmooth, "retouchTexture": retouchTexture,
            "retouchShine": retouchShine, "retouchUnderEye": retouchUnderEye,
            "retouchEye": retouchEyeClarity, "retouchTeeth": retouchTeeth,
            "retouchGlow": retouchGlow, "retouchWarmth": retouchWarmth,
            "audioEnabled": audioEnabled, "audioMuted": audioMuted, "audioGain": audioGain,
            "audioHPF": audioHPF, "audioVoiceIso": audioVoiceIso,
            "audioRate": Int(audioSampleRate), "audioChMode": audioChannelMode,
            "audioRunning": audio.isRunning,
            "audioActiveMic": audio.activeInputName,
            "audioStatus": micPermissionDenied ? "Mic permission denied (iPhone Settings > CloudeCam)" : audio.statusMessage,
            "audioPackets": Int(audio.packetsCaptured),
            "metalRetouch": effects.metalRetouchActive,
            "micUID": selectedMicUID, "micUIDs": micOptions.map(\.uid), "micNames": micOptions.map(\.name),
            "micSource": selectedDataSource, "micSources": micDataSources,
            "micPolar": selectedPolar, "micPolars": micPolars,
            "vuL": Double(audio.peakL), "vuR": Double(audio.peakR),
            "localRec": localRecording, "localRecNote": localRecordNote,
            "status": status + (thermalState.rawValue >= 2 ? "  [PHONE HOT]" : ""),
            "note": camera.unsupportedNote, "hdrActive": camera.hdrActive, "lowLightActive": camera.lowLightActive
        ]
        guard let data = try? JSONSerialization.data(withJSONObject: d) else { return }
        server.send(makePacket(type: .state, payload: data), droppable: false)
    }
}
