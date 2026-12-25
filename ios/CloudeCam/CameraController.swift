import AVFoundation
import UIKit

enum Lens: String, CaseIterable, Identifiable {
    case backWide = "Main"
    case backUltraWide = "Ultra Wide"
    case backTele = "Telephoto"
    case front = "Front"

    var id: String { rawValue }

    var deviceType: AVCaptureDevice.DeviceType {
        switch self {
        case .backWide, .front: return .builtInWideAngleCamera
        case .backUltraWide: return .builtInUltraWideCamera
        case .backTele: return .builtInTelephotoCamera
        }
    }
    var position: AVCaptureDevice.Position { self == .front ? .front : .back }

    func device(cinematic: Bool) -> AVCaptureDevice? {
        let types: [AVCaptureDevice.DeviceType]
        switch self {
        case .front:
            types = [.builtInUltraWideCamera, .builtInTrueDepthCamera, .builtInWideAngleCamera]
        case .backWide where cinematic:
            types = [.builtInDualWideCamera, .builtInTripleCamera, .builtInDualCamera, .builtInWideAngleCamera]
        default:
            return AVCaptureDevice.default(deviceType, for: .video, position: position)
        }
        let found = AVCaptureDevice.DiscoverySession(deviceTypes: types, mediaType: .video, position: position).devices
        let ordered = types.compactMap { t in found.first { $0.deviceType == t } }
        if cinematic {
            return ordered.first(where: { d in d.formats.contains { $0.isCinematicVideoCaptureSupported } }) ?? ordered.first
        }
        if self == .front {
            if let smart = ordered.first(where: { d in d.formats.contains { $0.isSmartFramingSupported && !$0.supportedDynamicAspectRatios.isEmpty } }) {
                return smart
            }
            if let dyn = ordered.first(where: { d in d.formats.contains { !$0.supportedDynamicAspectRatios.isEmpty } }) {
                return dyn
            }
        }
        return ordered.first
    }
    var device: AVCaptureDevice? { device(cinematic: false) }
}

struct VideoMode: Hashable, Identifiable {
    let width: Int
    let height: Int
    var id: String { "\(width)x\(height)" }
    var label: String { height >= 2160 ? "4K" : "\(height)p" }
}

struct ModeOption: Hashable {
    let mode: VideoMode
    let fps: [Int]
}

/// Owns the AVCaptureSession. Uses Apple's RotationCoordinator so upright portrait stays upright
/// when switching between 16:9 / 9:16 / 1:1 / 4:3 / 3:4 on square front sensors.
final class CameraController: NSObject, AVCaptureVideoDataOutputSampleBufferDelegate,
                              AVCaptureSessionControlsDelegate, AVCaptureFileOutputRecordingDelegate {
    let session = AVCaptureSession()
    var onFrame: ((CVPixelBuffer, CMTime) -> Void)?
    var onHardwareZoom: ((Double) -> Void)?
    var onHardwareAperture: ((Double) -> Void)?
    var onNeedReconfigure: (() -> Void)?
    var onSoftwareCrop: ((Double?) -> Void)?
    var onEffectiveAngle: ((Int) -> Void)?
    var onLocalRecordStatus: ((Bool, String) -> Void)?

    private let sessionQueue = DispatchQueue(label: "cloudecam.session")
    private let frameQueue = DispatchQueue(label: "cloudecam.frames", qos: .userInteractive)
    private let output = AVCaptureVideoDataOutput()
    private let metadataOutput = AVCaptureMetadataOutput()
    private let movieOutput = AVCaptureMovieFileOutput()
    private var audioInput: AVCaptureDeviceInput?
    private var input: AVCaptureDeviceInput?
    private var currentLens: Lens = .backWide
    private var _device: AVCaptureDevice?
    private var controlsInstalled = false
    private var stabilization: AVCaptureVideoStabilizationMode = .off
    private var _baseZoom: CGFloat = 1
    private let stateLock = NSLock()
    private var _activeStabName = "-"
    private var _activeColorName = "sRGB"
    private var _baseNote = ""
    private var _runtimeNote = ""
    private var _lastBufW = 0, _lastBufH = 0
    private var _effectiveAngle: CGFloat = 90
    private var rotationCoordinator: AVCaptureDevice.RotationCoordinator?
    private var rotationObs: NSKeyValueObservation?
    /// 0 = Auto (Horizon via RotationCoordinator), 1 = 0°, 2 = 90°, 3 = 180°, 4 = 270°
    private var rotationMode = 0
    private var lowLightWanted = true
    private var colorProfileWanted: ColorProfile = .srgb
    private var rawPassthroughWanted = false
    private var lowestLatencyWanted = false
    private var centerStageWanted = false
    private var lockExposureWanted = false, lockFocusWanted = false
    private var manualExposureWanted = false, manualFocusWanted = false
    private var torchLevel: Float = 0
    private var lastFocusPoint = CGPoint(x: 0.5, y: 0.5)
    private var cropIndex = 0
    private var cropEpoch = 0
    private var hardwareCropActive = false
    private var isRecordingLocal = false
    private var localRecordURL: URL?

    static let cropNames = ["16:9", "9:16", "1:1", "4:3", "3:4"]
    static let cropAspects: [Double] = [16.0 / 9.0, 9.0 / 16.0, 1.0, 4.0 / 3.0, 3.0 / 4.0]
    static let cropRatios: [AVCaptureDevice.AspectRatio] = [.ratio16x9, .ratio9x16, .ratio1x1, .ratio4x3, .ratio3x4]

    var device: AVCaptureDevice? { stateLock.lock(); defer { stateLock.unlock() }; return _device }
    private var baseZoom: CGFloat {
        get { stateLock.lock(); defer { stateLock.unlock() }; return _baseZoom }
        set { stateLock.lock(); _baseZoom = newValue; stateLock.unlock() }
    }
    var activeStabName: String { stateLock.lock(); defer { stateLock.unlock() }; return _activeStabName }
    var activeColorName: String { stateLock.lock(); defer { stateLock.unlock() }; return _activeColorName }
    var effectiveAngleDeg: Int {
        stateLock.lock(); defer { stateLock.unlock() }
        return Int((Self.normAngle(_effectiveAngle) / 90.0).rounded()) & 3
    }
    private var baseNote: String {
        get { stateLock.lock(); defer { stateLock.unlock() }; return _baseNote }
        set { stateLock.lock(); _baseNote = newValue; stateLock.unlock() }
    }
    private var runtimeNote: String {
        get { stateLock.lock(); defer { stateLock.unlock() }; return _runtimeNote }
        set { stateLock.lock(); _runtimeNote = newValue; stateLock.unlock() }
    }
    var unsupportedNote: String {
        stateLock.lock(); defer { stateLock.unlock() }
        return [_baseNote, _runtimeNote].filter { !$0.isEmpty }.joined(separator: "; ")
    }
    private var cinematicOn: Bool { input?.isCinematicVideoCaptureEnabled ?? false }
    var hdrActive: Bool {
        guard let d = device else { return false }
        return d.isVideoHDREnabled || d.activeColorSpace == .HLG_BT2020
    }
    var lowLightActive: Bool { device?.isLowLightBoostEnabled ?? false }
    var availableColorProfiles: [String] {
        guard let d = device else { return [ColorProfile.srgb.rawValue] }
        let spaces = Set(d.formats.flatMap { $0.supportedColorSpaces })
        var list = [ColorProfile.srgb.rawValue]
        if spaces.contains(.HLG_BT2020) {
            list.append(ColorProfile.hlg.rawValue)
            list.append(ColorProfile.dv.rawValue)
        }
        if spaces.contains(.appleLog) { list.append(ColorProfile.log.rawValue) }
        if spaces.contains(.appleLog2) { list.append(ColorProfile.log2.rawValue) }
        return list
    }

    func requestAccess(_ done: @escaping (Bool) -> Void) {
        AVCaptureDevice.requestAccess(for: .video) { ok in DispatchQueue.main.async { done(ok) } }
    }

    struct Result {
        var ok: Bool
        var cinematicActive: Bool
        var apertureRange: ClosedRange<Float>?
        var apertureDefault: Float?
        var activeColor: ColorProfile = .srgb
        var output10Bit = false
        var diag = ""
    }

    func configure(lens: Lens, cinematic: Bool, mode: VideoMode, fps: Int,
                   colorProfile: ColorProfile, rawPassthrough: Bool, lowestLatency: Bool,
                   mirrored: Bool, completion: @escaping (Result) -> Void) {
        sessionQueue.async {
            func finish(_ r: Result) { DispatchQueue.main.async { completion(r) } }
            self.colorProfileWanted = lowestLatency ? .srgb : colorProfile
            self.rawPassthroughWanted = rawPassthrough
            self.lowestLatencyWanted = lowestLatency

            guard let dev = lens.device(cinematic: cinematic),
                  let newInput = try? AVCaptureDeviceInput(device: dev) else {
                finish(Result(ok: false, cinematicActive: false)); return
            }
            let wasCinematic = self.input?.isCinematicVideoCaptureEnabled ?? false
            let oldInput = self.input
            if self.session.isRunning && (cinematic || wasCinematic) { self.session.stopRunning() }

            self.session.beginConfiguration()
            self.session.sessionPreset = .inputPriority
            if let old = oldInput { self.session.removeInput(old) }
            guard self.session.canAddInput(newInput) else {
                if let old = oldInput, self.session.canAddInput(old) { self.session.addInput(old) }
                self.session.commitConfiguration()
                if !self.session.isRunning { self.session.startRunning() }
                finish(Result(ok: false, cinematicActive: false)); return
            }
            self.session.addInput(newInput)
            self.input = newInput
            self.currentLens = lens
            self.stateLock.lock(); self._device = dev; self.stateLock.unlock()

            let want10Bit = !lowestLatency && rawPassthrough && self.colorProfileWanted.is10Bit
            let pixFmt: OSType = want10Bit
                ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange
                : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange
            self.output.videoSettings = [kCVPixelBufferPixelFormatTypeKey as String: pixFmt]
            if !self.session.outputs.contains(self.output) {
                self.output.alwaysDiscardsLateVideoFrames = true
                self.output.setSampleBufferDelegate(self, queue: self.frameQueue)
                if self.session.canAddOutput(self.output) { self.session.addOutput(self.output) }
            }

            if lens == .front && (cinematic || !self.centerStageWanted) {
                if dev.activeFormat.isCenterStageSupported || dev.formats.contains(where: { $0.isCenterStageSupported }) {
                    AVCaptureDevice.centerStageControlMode = .app
                    AVCaptureDevice.isCenterStageEnabled = false
                }
            }

            let targetRatio = Self.ratio(for: self.cropIndex)
            let targetCS = Self.targetColorSpace(for: self.colorProfileWanted)
            var ok = false
            var actualColor: ColorProfile = .srgb
            if let fmt = Self.bestFormat(dev, mode: mode, fps: fps, cinematic: cinematic,
                                         preferColor: targetCS, ratio: targetRatio) {
                do {
                    try dev.lockForConfiguration()
                    dev.activeFormat = fmt
                    let d = CMTime(value: 1, timescale: CMTimeScale(max(1, fps)))
                    dev.activeVideoMinFrameDuration = d
                    dev.activeVideoMaxFrameDuration = d
                    if let targetCS, dev.activeFormat.supportedColorSpaces.contains(targetCS) {
                        dev.activeColorSpace = targetCS
                        actualColor = self.colorProfileWanted
                    } else if dev.activeFormat.supportedColorSpaces.contains(.sRGB) {
                        dev.activeColorSpace = .sRGB
                        actualColor = .srgb
                    }
                    dev.unlockForConfiguration()
                    ok = true
                } catch {}
            }

            self.stateLock.lock(); self._activeColorName = actualColor.label; self.stateLock.unlock()

            var cinematicActive = false
            if cinematic, ok {
                newInput.isCinematicVideoCaptureEnabled = true
                if !self.session.outputs.contains(self.metadataOutput), self.session.canAddOutput(self.metadataOutput) {
                    self.session.addOutput(self.metadataOutput)
                }
                let reqTypes = self.metadataOutput.requiredMetadataObjectTypesForCinematicVideoCapture
                let avail = Set(self.metadataOutput.availableMetadataObjectTypes)
                let filtered = reqTypes.filter { avail.contains($0) }
                if !filtered.isEmpty { self.metadataOutput.metadataObjectTypes = filtered }
                cinematicActive = newInput.isCinematicVideoCaptureEnabled
            } else if self.session.outputs.contains(self.metadataOutput) {
                self.session.removeOutput(self.metadataOutput)
            }

            self.installRotationCoordinator(dev)
            if let conn = self.output.connection(with: .video) {
                let angle = self.desiredAngle()
                if conn.isVideoRotationAngleSupported(angle) {
                    conn.videoRotationAngle = angle
                    self.recordEffectiveAngle(angle)
                }
                if conn.isVideoMirroringSupported {
                    conn.automaticallyAdjustsVideoMirroring = false
                    conn.isVideoMirrored = mirrored
                }
                if conn.isVideoStabilizationSupported {
                    conn.preferredVideoStabilizationMode = lowestLatency ? .off : self.stabilization
                }
            }
            self.session.commitConfiguration()
            cinematicActive = cinematicActive && newInput.isCinematicVideoCaptureEnabled

            var bz: CGFloat = 1
            if lens == .backWide, let main = dev.virtualDeviceSwitchOverVideoZoomFactors.first?.doubleValue, main > 1 {
                bz = CGFloat(main)
            }
            self.baseZoom = bz
            if (try? dev.lockForConfiguration()) != nil { dev.videoZoomFactor = bz; dev.unlockForConfiguration() }
            self.refreshStabName()
            if !self.session.isRunning { self.session.startRunning() }
            self.applyOrientation(dev)
            self.applyDeviceSettings(dev, cinematic: cinematicActive, actualColor: actualColor)
            self.installHardwareControlsIfNeeded()

            // Cinematic Video: default aperture f/2.0 (clamped to hardware range!)
            var range: ClosedRange<Float>?
            var defAp: Float?
            if cinematicActive {
                let f = dev.activeFormat
                if f.minSimulatedAperture > 0, f.maxSimulatedAperture >= f.minSimulatedAperture {
                    range = f.minSimulatedAperture...f.maxSimulatedAperture
                    let wantF2: Float = 2.0
                    let clamped = max(f.minSimulatedAperture, min(wantF2, f.maxSimulatedAperture))
                    defAp = clamped
                    newInput.simulatedAperture = clamped
                }
            }
            var diag = ""
            if cinematic && !cinematicActive {
                let cinFmts = dev.formats.filter { $0.isCinematicVideoCaptureSupported }
                let list = cinFmts.prefix(5).map { f -> String in
                    let d = CMVideoFormatDescriptionGetDimensions(f.formatDescription)
                    return "\(d.width)x\(d.height)"
                }.joined(separator: ",")
                diag = "\(dev.localizedName) [\(Self.shortType(dev.deviceType))]: \(cinFmts.count) Cinematic fmts (\(list))"
            }
            finish(Result(ok: ok, cinematicActive: cinematicActive, apertureRange: range,
                          apertureDefault: defAp, activeColor: actualColor,
                          output10Bit: want10Bit && actualColor.is10Bit, diag: diag))
        }
    }

    func stop() { sessionQueue.async { self.session.stopRunning() } }

    // MARK: Local iPhone MOV recording (preserves HDR / Dolby Vision 8.4 / Apple Log / Apple Log 2!)

    func startLocalRecording() {
        sessionQueue.async {
            guard !self.isRecordingLocal else { return }
            self.session.beginConfiguration()
            if self.audioInput == nil, let mic = AVCaptureDevice.default(for: .audio),
               let ai = try? AVCaptureDeviceInput(device: mic), self.session.canAddInput(ai) {
                self.session.addInput(ai)
                self.audioInput = ai
            }
            if !self.session.outputs.contains(self.movieOutput), self.session.canAddOutput(self.movieOutput) {
                self.session.addOutput(self.movieOutput)
            }
            if let conn = self.movieOutput.connection(with: .video) {
                let a = self.desiredAngle()
                if conn.isVideoRotationAngleSupported(a) { conn.videoRotationAngle = a }
                if conn.isVideoStabilizationSupported { conn.preferredVideoStabilizationMode = self.stabilization }
            }
            self.session.commitConfiguration()

            let docs = FileManager.default.urls(for: .documentDirectory, in: .userDomainMask)[0]
            let df = DateFormatter(); df.dateFormat = "yyyyMMdd_HHmmss"
            let url = docs.appendingPathComponent("CloudeCam_\(df.string(from: Date())).mov")
            try? FileManager.default.removeItem(at: url)
            self.localRecordURL = url
            self.isRecordingLocal = true
            self.movieOutput.startRecording(to: url, recordingDelegate: self)
            DispatchQueue.main.async { self.onLocalRecordStatus?(true, url.lastPathComponent) }
        }
    }

    func stopLocalRecording() {
        sessionQueue.async {
            guard self.isRecordingLocal else { return }
            self.movieOutput.stopRecording()
        }
    }

    func fileOutput(_ output: AVCaptureFileOutput, didFinishRecordingTo outputFileURL: URL,
                    from connections: [AVCaptureConnection], error: (any Error)?) {
        isRecordingLocal = false
        let ok = (error == nil)
        let msg = ok ? "Saved \(outputFileURL.lastPathComponent) (Files app)" : "Record error: \(error!.localizedDescription)"
        DispatchQueue.main.async { self.onLocalRecordStatus?(false, msg) }
    }

    // MARK: RotationCoordinator (fixes upright portrait staying upright across 16:9 / 9:16!)

    private func installRotationCoordinator(_ dev: AVCaptureDevice) {
        rotationObs?.invalidate()
        let coord = AVCaptureDevice.RotationCoordinator(device: dev, previewLayer: nil)
        rotationCoordinator = coord
        rotationObs = coord.observe(\.videoRotationAngleForHorizonLevelCapture, options: [.new]) { [weak self] c, _ in
            guard let self else { return }
            self.sessionQueue.async {
                guard self.rotationMode == 0, let d = self.device else { return }
                let a = c.videoRotationAngleForHorizonLevelCapture
                if let conn = self.output.connection(with: .video), conn.isVideoRotationAngleSupported(a) {
                    conn.videoRotationAngle = a
                    self.recordEffectiveAngle(a)
                }
                _ = d
            }
        }
    }

    private func desiredAngle() -> CGFloat {
        switch rotationMode {
        case 1: return 0
        case 2: return 90
        case 3: return 180
        case 4: return 270
        default:
            return rotationCoordinator?.videoRotationAngleForHorizonLevelCapture ?? 90
        }
    }

    private func recordEffectiveAngle(_ a: CGFloat) {
        let norm = Self.normAngle(a)
        stateLock.lock(); _effectiveAngle = norm; stateLock.unlock()
        let q = Int((norm / 90.0).rounded()) & 3
        DispatchQueue.main.async { self.onEffectiveAngle?(q) }
    }

    // MARK: formats & color spaces

    private static func targetColorSpace(for cp: ColorProfile) -> AVCaptureColorSpace? {
        switch cp {
        case .srgb: return .sRGB
        case .hlg, .dv: return .HLG_BT2020
        case .log: return .appleLog
        case .log2: return .appleLog2
        }
    }

    private static func is8Bit420(_ t: FourCharCode) -> Bool {
        t == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange || t == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange
    }
    private static func is10Bit420(_ t: FourCharCode) -> Bool {
        t == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange || t == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange
    }

    private static func usable(_ f: AVCaptureDevice.Format, cinematic: Bool) -> Bool {
        if cinematic { return f.isCinematicVideoCaptureSupported }
        let t = CMFormatDescriptionGetMediaSubType(f.formatDescription)
        return is8Bit420(t) || is10Bit420(t)
    }

    static func ratio(for index: Int) -> AVCaptureDevice.AspectRatio {
        cropRatios[max(0, min(cropRatios.count - 1, index))]
    }

    static func ratioLabel(_ r: AVCaptureDevice.AspectRatio) -> String {
        switch r {
        case .ratio16x9: return "16:9"
        case .ratio9x16: return "9:16"
        case .ratio1x1: return "1:1"
        case .ratio4x3: return "4:3"
        case .ratio3x4: return "3:4"
        default: return r.rawValue
        }
    }

    static func shortType(_ t: AVCaptureDevice.DeviceType) -> String {
        t.rawValue.replacingOccurrences(of: "AVCaptureDeviceType", with: "")
    }

    static func normAngle(_ a: CGFloat) -> CGFloat {
        var r = a.truncatingRemainder(dividingBy: 360)
        if r < 0 { r += 360 }
        return r
    }

    static func effectiveSize(_ f: AVCaptureDevice.Format) -> (Int, Int) {
        let d = CMVideoFormatDescriptionGetDimensions(f.formatDescription)
        let w = Int(d.width), h = Int(d.height)
        let longSide = max(w, h)
        if f.supportedDynamicAspectRatios.contains(.ratio16x9) {
            return (longSide, (longSide * 9 / 16) & ~1)
        }
        return (w, h)
    }

    static func bestFormat(_ dev: AVCaptureDevice, mode: VideoMode, fps: Int, cinematic: Bool,
                           preferColor: AVCaptureColorSpace? = nil, ratio: AVCaptureDevice.AspectRatio? = nil) -> AVCaptureDevice.Format? {
        var cands = dev.formats.filter { f in
            let d = effectiveSize(f)
            return d.0 == mode.width && d.1 == mode.height && usable(f, cinematic: cinematic)
                && f.videoSupportedFrameRateRanges.contains { $0.maxFrameRate >= Double(fps) }
                && (!cinematic || f.isCinematicVideoCaptureSupported)
        }
        guard !cands.isEmpty else { return nil }

        if let ratio {
            let withRatio = cands.filter { $0.supportedDynamicAspectRatios.contains(ratio) }
            if !withRatio.isEmpty { cands = withRatio }
            else {
                let anyDyn = cands.filter { !$0.supportedDynamicAspectRatios.isEmpty }
                if !anyDyn.isEmpty { cands = anyDyn }
            }
        }
        let smart = cands.filter { $0.isSmartFramingSupported }
        if !smart.isEmpty { cands = smart }

        let prefer10 = (preferColor != nil && preferColor != .sRGB)
        if let cs = preferColor, prefer10 {
            let matching = cands.filter { $0.supportedColorSpaces.contains(cs) }
            if !matching.isEmpty { cands = matching }
        }

        return cands.max { a, b in
            let ac = a.supportedDynamicAspectRatios.count, bc = b.supportedDynamicAspectRatios.count
            if ac != bc { return ac < bc }
            if !prefer10 && !cinematic {
                let a8 = is8Bit420(CMFormatDescriptionGetMediaSubType(a.formatDescription)) ? 1 : 0
                let b8 = is8Bit420(CMFormatDescriptionGetMediaSubType(b.formatDescription)) ? 1 : 0
                if a8 != b8 { return a8 < b8 }
            } else if prefer10 {
                let a10 = is10Bit420(CMFormatDescriptionGetMediaSubType(a.formatDescription)) ? 1 : 0
                let b10 = is10Bit420(CMFormatDescriptionGetMediaSubType(b.formatDescription)) ? 1 : 0
                if a10 != b10 { return a10 < b10 }
            }
            return a.videoFieldOfView < b.videoFieldOfView
        }
    }

    static func availableModes(lens: Lens, cinematic: Bool) -> [ModeOption] {
        guard let dev = lens.device(cinematic: cinematic) else { return [] }
        var best: [VideoMode: Double] = [:]
        for f in dev.formats where usable(f, cinematic: cinematic) {
            if cinematic && !f.isCinematicVideoCaptureSupported { continue }
            let d = effectiveSize(f)
            guard d.1 >= 720, d.0 >= d.1, abs(Double(d.0) / Double(d.1) - 16.0 / 9.0) < 0.03 else { continue }
            let m = VideoMode(width: d.0, height: d.1)
            let maxFps = f.videoSupportedFrameRateRanges.map(\.maxFrameRate).max() ?? 0
            best[m] = max(best[m] ?? 0, maxFps)
        }
        return best.keys.sorted { $0.height < $1.height }.map { m in
            let maxFps = best[m] ?? 30
            let opts = [24, 25, 30, 60, 100, 120].filter { Double($0) <= maxFps + 0.5 }
            return ModeOption(mode: m, fps: opts.isEmpty ? [30] : opts)
        }
    }

    // MARK: stabilization, rotation & square-sensor crop

    func setStabilization(_ mode: AVCaptureVideoStabilizationMode) {
        sessionQueue.async {
            self.stabilization = mode
            if let conn = self.output.connection(with: .video), conn.isVideoStabilizationSupported {
                conn.preferredVideoStabilizationMode = self.lowestLatencyWanted ? .off : mode
            }
            self.refreshStabName()
        }
    }

    private func refreshStabName() {
        guard let conn = output.connection(with: .video) else { return }
        let name: String
        switch conn.activeVideoStabilizationMode {
        case .off: name = "Off"
        case .standard: name = "Standard"
        case .lowLatency: name = "Low Latency"
        case .cinematic: name = "Cinematic"
        case .cinematicExtended: name = "Cinematic Extended"
        case .cinematicExtendedEnhanced: name = "Cinematic Ext. Enh."
        case .previewOptimized: name = "Preview Optimized"
        default: name = "Auto"
        }
        stateLock.lock(); _activeStabName = name; stateLock.unlock()
    }

    /// 0 = Auto (Horizon), 1 = 0°, 2 = 90°, 3 = 180°, 4 = 270°
    func setRotationMode(_ mode: Int) {
        sessionQueue.async {
            self.rotationMode = max(0, min(4, mode))
            if let d = self.device { self.applyOrientation(d) }
        }
    }

    private func applyOrientation(_ dev: AVCaptureDevice) {
        let a = desiredAngle()
        if let conn = output.connection(with: .video), conn.isVideoRotationAngleSupported(a) {
            conn.videoRotationAngle = a
            recordEffectiveAngle(a)
        }
    }

    func prepareCrop(_ index: Int) {
        sessionQueue.async {
            self.cropIndex = max(0, min(Self.cropNames.count - 1, index))
        }
    }

    func setCrop(_ index: Int, allowReconfigure: Bool = true) {
        sessionQueue.async {
            let clamped = max(0, min(Self.cropNames.count - 1, index))
            self.cropIndex = clamped
            self.cropEpoch += 1
            guard let dev = self.device else { return }
            // Keep horizon-level orientation untouched! Do NOT reset videoRotationAngle to 0.
            self.applyOrientation(dev)
            let want = Self.ratio(for: clamped)
            if allowReconfigure
                && !dev.activeFormat.supportedDynamicAspectRatios.contains(want)
                && dev.formats.contains(where: { $0.supportedDynamicAspectRatios.contains(want) })
                && !self.cinematicOn {
                DispatchQueue.main.async { self.onNeedReconfigure?() }
                return
            }
            self.applyCrop(dev)
        }
    }

    @discardableResult
    private func applyCrop(_ dev: AVCaptureDevice) -> Bool {
        let idx = cropIndex
        let want = Self.ratio(for: idx)
        let f = dev.activeFormat
        let supported = f.supportedDynamicAspectRatios
        let epoch = cropEpoch

        guard supported.contains(want) else {
            hardwareCropActive = false
            // Always fall back to clean software center-crop (fixes Cinematic + rear + non-square formats!)
            let fallbackAspect: Double? = (idx == 0) ? nil : Self.cropAspects[idx]
            DispatchQueue.main.async { self.onSoftwareCrop?(fallbackAspect) }
            if idx == 0 {
                runtimeNote = ""
                return true
            }
            let d = CMVideoFormatDescriptionGetDimensions(f.formatDescription)
            let supStr = supported.isEmpty ? "none" : supported.map(Self.ratioLabel).joined(separator: ",")
            if cinematicOn {
                runtimeNote = "Cinematic \(Self.cropNames[idx]): center-crop active (iOS format lacks dynamic ratio)"
            } else if currentLens == .front {
                runtimeNote = "\(dev.localizedName) [\(Self.shortType(dev.deviceType))] fmt \(d.width)x\(d.height) smart=\(f.isSmartFramingSupported) ratios=[\(supStr)] — center-crop"
            } else {
                runtimeNote = "Rear lens \(Self.cropNames[idx]): center-crop active"
            }
            return false
        }

        hardwareCropActive = true
        DispatchQueue.main.async { self.onSoftwareCrop?(nil) }

        if dev.dynamicAspectRatio == want {
            updateCropDiag(dev, epoch: epoch, prefix: "HW crop \(Self.cropNames[idx])")
            return true
        }
        guard (try? dev.lockForConfiguration()) != nil else {
            runtimeNote = "Crop \(Self.cropNames[idx]) failed: could not lock camera"
            return false
        }
        dev.setDynamicAspectRatio(want) { [weak self] _, err in
            guard let self else { return }
            self.sessionQueue.async {
                guard self.cropEpoch == epoch else { return }
                if let err {
                    self.hardwareCropActive = false
                    let fallbackAspect: Double? = (idx == 0) ? nil : Self.cropAspects[idx]
                    DispatchQueue.main.async { self.onSoftwareCrop?(fallbackAspect) }
                    self.runtimeNote = "HW crop \(Self.cropNames[idx]) failed (\(err.localizedDescription)); center-crop"
                    return
                }
                self.sessionQueue.asyncAfter(deadline: .now() + 0.3) { [weak self] in
                    guard let self, self.cropEpoch == epoch, let d = self.device else { return }
                    self.updateCropDiag(d, epoch: epoch, prefix: "HW crop \(Self.cropNames[self.cropIndex])")
                }
            }
        }
        dev.unlockForConfiguration()
        return true
    }

    private func updateCropDiag(_ dev: AVCaptureDevice, epoch: Int, prefix: String) {
        guard cropEpoch == epoch else { return }
        let f = dev.activeFormat
        let fd = CMVideoFormatDescriptionGetDimensions(f.formatDescription)
        let dd = dev.dynamicDimensions
        let dr = dev.dynamicAspectRatio.map(Self.ratioLabel) ?? "none"
        let sup = f.supportedDynamicAspectRatios.map(Self.ratioLabel).joined(separator: ",")
        let angle = output.connection(with: .video)?.videoRotationAngle ?? 0
        stateLock.lock()
        let bw = _lastBufW, bh = _lastBufH
        stateLock.unlock()
        let csWarn = (cropIndex != 0 && f.isCenterStageSupported && AVCaptureDevice.isCenterStageEnabled)
            ? " (Center Stage ON may override)" : ""
        runtimeNote = "\(prefix)\(csWarn) [\(Self.shortType(dev.deviceType)) fmt \(fd.width)x\(fd.height) smart=\(f.isSmartFramingSupported) ratios=\(sup) dyn=\(dr) \(dd.width)x\(dd.height) rot=\(Int(angle))° out=\(bw)x\(bh)]"
    }

    private func applyDeviceSettings(_ dev: AVCaptureDevice, cinematic: Bool, actualColor: ColorProfile) {
        var notes: [String] = []
        if colorProfileWanted != .srgb && actualColor == .srgb && !lowestLatencyWanted {
            notes.append("\(colorProfileWanted.label) isn't supported on \(currentLens.rawValue) — using sRGB")
        }
        if (try? dev.lockForConfiguration()) != nil {
            let fpsNow = dev.activeVideoMinFrameDuration.seconds > 0 ? 1 / dev.activeVideoMinFrameDuration.seconds : 30
            if dev.activeFormat.isAutoVideoFrameRateSupported { dev.isAutoVideoFrameRateEnabled = false }
            if dev.isLowLightBoostSupported {
                dev.automaticallyEnablesLowLightBoostWhenAvailable = lowLightWanted && fpsNow <= 31
            }
            if lowLightWanted && fpsNow > 31 {
                notes.append("Low-light boost off above 30 fps")
            }
            // Note: Apple forbids manually setting isVideoHDREnabled when activeColorSpace is HLG_BT2020/appleLog/appleLog2.
            if actualColor == .srgb && dev.activeFormat.isVideoHDRSupported {
                dev.automaticallyAdjustsVideoHDREnabled = false
                dev.isVideoHDREnabled = false
            }
            if dev.hasTorch && dev.isTorchAvailable {
                if torchLevel <= 0 { dev.torchMode = .off }
                else { try? dev.setTorchModeOn(level: min(max(torchLevel, 0.01), AVCaptureDevice.maxAvailableTorchLevel)) }
            }
            dev.unlockForConfiguration()
        }
        if centerStageWanted {
            if dev.activeFormat.isCenterStageSupported && !cinematic {
                AVCaptureDevice.centerStageControlMode = .app
                AVCaptureDevice.isCenterStageEnabled = true
            } else {
                notes.append("Center Stage isn't offered by this camera/mode")
            }
        } else if dev.activeFormat.isCenterStageSupported && AVCaptureDevice.isCenterStageEnabled {
            AVCaptureDevice.centerStageControlMode = .app
            AVCaptureDevice.isCenterStageEnabled = false
        }
        applyCrop(dev)
        baseNote = notes.joined(separator: "; ")
    }

    func setLowLightBoost(_ on: Bool) {
        sessionQueue.async {
            self.lowLightWanted = on
            if let d = self.device { self.applyDeviceSettings(d, cinematic: self.cinematicOn, actualColor: self.colorProfileWanted) }
        }
    }
    func setCenterStage(_ on: Bool) {
        sessionQueue.async {
            self.centerStageWanted = on
            if let d = self.device { self.applyDeviceSettings(d, cinematic: self.cinematicOn, actualColor: self.colorProfileWanted) }
        }
    }

    func setLockExposure(_ on: Bool) {
        withDevice { d in
            self.lockExposureWanted = on
            if on {
                self.manualExposureWanted = false
                if d.isExposureModeSupported(.locked) { d.exposureMode = .locked }
            } else if d.isExposureModeSupported(.continuousAutoExposure) {
                d.exposureMode = .continuousAutoExposure
            }
        }
    }

    func setLockFocus(_ on: Bool) {
        withDevice { d in
            self.lockFocusWanted = on
            if self.cinematicOn {
                if on { d.setCinematicVideoFixedFocus(at: self.lastFocusPoint, focusMode: .strong) }
                else { d.setCinematicVideoTrackingFocus(at: self.lastFocusPoint, focusMode: .strong) }
                return
            }
            if on {
                self.manualFocusWanted = false
                if d.isFocusModeSupported(.locked) { d.focusMode = .locked }
            } else if d.isFocusModeSupported(.continuousAutoFocus) {
                d.focusMode = .continuousAutoFocus
            }
        }
    }

    // MARK: manual controls

    private func withDevice(_ body: @escaping (AVCaptureDevice) -> Void) {
        sessionQueue.async {
            guard let d = self.device else { return }
            do { try d.lockForConfiguration(); body(d); d.unlockForConfiguration() } catch {}
        }
    }

    func setZoom(_ factor: CGFloat) {
        withDevice { d in
            let bz = self.baseZoom
            let target = factor * bz
            let maxZ = min(d.maxAvailableVideoZoomFactor, d.activeFormat.videoMaxZoomFactor, 10 * bz)
            d.videoZoomFactor = max(d.minAvailableVideoZoomFactor, min(target, maxZ))
        }
    }

    var zoomRange: ClosedRange<Double> {
        guard let d = device else { return 1...10 }
        let bz = max(0.01, baseZoom)
        let lo = Double(d.minAvailableVideoZoomFactor / bz)
        let hi = Double(min(d.maxAvailableVideoZoomFactor, d.activeFormat.videoMaxZoomFactor, 10 * bz) / bz)
        return lo...max(lo + 0.1, hi)
    }

    func setTorchLevel(_ level: Float) {
        sessionQueue.async {
            self.torchLevel = level
            guard let d = self.device, d.hasTorch, d.isTorchAvailable else { return }
            if (try? d.lockForConfiguration()) != nil {
                if level <= 0 { d.torchMode = .off }
                else { try? d.setTorchModeOn(level: min(max(level, 0.01), AVCaptureDevice.maxAvailableTorchLevel)) }
                d.unlockForConfiguration()
            }
        }
    }

    func setSimulatedAperture(_ f: Float) {
        sessionQueue.async {
            guard let i = self.input, i.isCinematicVideoCaptureEnabled else { return }
            let fmt = i.device.activeFormat
            guard fmt.maxSimulatedAperture >= fmt.minSimulatedAperture, fmt.maxSimulatedAperture > 0 else { return }
            i.simulatedAperture = max(fmt.minSimulatedAperture, min(f, fmt.maxSimulatedAperture))
        }
    }

    func focus(at point: CGPoint, cinematic: Bool) {
        let clamped = CGPoint(x: max(0, min(1, point.x)), y: max(0, min(1, point.y)))
        lastFocusPoint = clamped
        withDevice { d in
            if cinematic && self.cinematicOn {
                d.setCinematicVideoTrackingFocus(at: clamped, focusMode: .strong)
            } else {
                if !self.lockFocusWanted && !self.manualFocusWanted {
                    if d.isFocusPointOfInterestSupported { d.focusPointOfInterest = clamped }
                    if d.isFocusModeSupported(.continuousAutoFocus) { d.focusMode = .continuousAutoFocus }
                }
                if !self.lockExposureWanted && !self.manualExposureWanted {
                    if d.isExposurePointOfInterestSupported { d.exposurePointOfInterest = clamped }
                    if d.isExposureModeSupported(.continuousAutoExposure) { d.exposureMode = .continuousAutoExposure }
                }
            }
        }
    }

    func setAutoExposure() {
        withDevice { d in
            self.lockExposureWanted = false
            self.manualExposureWanted = false
            if d.isExposureModeSupported(.continuousAutoExposure) { d.exposureMode = .continuousAutoExposure }
        }
    }

    func setManualExposure(iso: Float, shutterDenominator: Double) {
        withDevice { d in
            self.lockExposureWanted = false
            self.manualExposureWanted = true
            let f = d.activeFormat
            let clampedISO = max(f.minISO, min(iso, f.maxISO))
            let denom = max(1, min(10000, Int32(shutterDenominator.rounded())))
            var dur = CMTime(value: 1, timescale: denom)
            if dur < f.minExposureDuration { dur = f.minExposureDuration }
            if dur > f.maxExposureDuration { dur = f.maxExposureDuration }
            guard d.isExposureModeSupported(.custom) else {
                self.runtimeNote = "Manual exposure isn't offered by this camera/mode"
                return
            }
            d.setExposureModeCustom(duration: dur, iso: clampedISO, completionHandler: nil)
            self.sessionQueue.asyncAfter(deadline: .now() + 0.5) {
                if self.manualExposureWanted {
                    self.runtimeNote = (d.exposureMode == .custom) ? "" : "This mode kept auto exposure"
                }
            }
        }
    }

    func setExposureBias(_ ev: Float) {
        withDevice { d in
            d.setExposureTargetBias(max(d.minExposureTargetBias, min(ev, d.maxExposureTargetBias)), completionHandler: nil)
        }
    }

    func setAutoFocus() {
        withDevice { d in
            self.lockFocusWanted = false
            self.manualFocusWanted = false
            if !self.cinematicOn, d.isFocusModeSupported(.continuousAutoFocus) { d.focusMode = .continuousAutoFocus }
        }
    }

    func setManualFocus(_ position: Float) {
        withDevice { d in
            self.lockFocusWanted = false
            self.manualFocusWanted = true
            if self.cinematicOn {
                self.runtimeNote = "Manual focus unavailable in Cinematic: tap to rack focus or Lock AF"
                return
            }
            if d.isLockingFocusWithCustomLensPositionSupported {
                d.setFocusModeLocked(lensPosition: max(0, min(1, position)), completionHandler: nil)
            }
        }
    }

    func setAutoWhiteBalance() {
        withDevice { d in
            if d.isWhiteBalanceModeSupported(.continuousAutoWhiteBalance) { d.whiteBalanceMode = .continuousAutoWhiteBalance }
        }
    }

    func setManualWhiteBalance(kelvin: Float) {
        withDevice { d in
            guard d.isLockingWhiteBalanceWithCustomDeviceGainsSupported else { return }
            let k = max(1500, min(12000, kelvin))
            let tt = AVCaptureDevice.WhiteBalanceTemperatureAndTintValues(temperature: k, tint: 0)
            var g = d.deviceWhiteBalanceGains(for: tt)
            let m = d.maxWhiteBalanceGain
            g.redGain = max(1, min(g.redGain, m))
            g.greenGain = max(1, min(g.greenGain, m))
            g.blueGain = max(1, min(g.blueGain, m))
            d.setWhiteBalanceModeLocked(with: g, completionHandler: nil)
        }
    }

    // MARK: Camera Control (iPhone 16/17 hardware button)

    private func installHardwareControlsIfNeeded() {
        guard !controlsInstalled, session.supportsControls else { return }
        controlsInstalled = true
        session.setControlsDelegate(self, queue: DispatchQueue.main)
        let zoom = AVCaptureSlider("Zoom", symbolName: "plus.magnifyingglass", in: 0.5...10, step: 0.1)
        zoom.value = 1
        zoom.setActionQueue(DispatchQueue.main) { [weak self] v in self?.onHardwareZoom?(Double(v)) }
        let aperture = AVCaptureSlider("Aperture", symbolName: "camera.aperture", in: 1.4...16, step: 0.1)
        aperture.value = 2.0
        aperture.setActionQueue(DispatchQueue.main) { [weak self] v in self?.onHardwareAperture?(Double(v)) }
        session.beginConfiguration()
        for c in [zoom, aperture] where session.canAddControl(c) { session.addControl(c) }
        session.commitConfiguration()
    }

    func sessionControlsDidBecomeActive(_ session: AVCaptureSession) {}
    func sessionControlsWillEnterFullscreenAppearance(_ session: AVCaptureSession) {}
    func sessionControlsWillExitFullscreenAppearance(_ session: AVCaptureSession) {}
    func sessionControlsDidBecomeInactive(_ session: AVCaptureSession) {}

    // MARK: delegate

    func captureOutput(_ output: AVCaptureOutput, didOutput sampleBuffer: CMSampleBuffer, from connection: AVCaptureConnection) {
        guard let pb = CMSampleBufferGetImageBuffer(sampleBuffer) else { return }
        let w = CVPixelBufferGetWidth(pb), h = CVPixelBufferGetHeight(pb)
        stateLock.lock(); _lastBufW = w; _lastBufH = h; stateLock.unlock()
        onFrame?(pb, CMSampleBufferGetPresentationTimeStamp(sampleBuffer))
    }
}
