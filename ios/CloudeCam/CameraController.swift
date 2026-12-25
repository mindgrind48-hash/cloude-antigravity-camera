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

    /// The iPhone 17-series front camera is an 18MP square-sensor "Center Stage" camera exposed as
    /// the front *Ultra Wide* (with `isSmartFramingSupported` and `supportedDynamicAspectRatios`).
    /// Older iPhones expose TrueDepth / Wide. For Cinematic, prefer whichever device supports it.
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
            // Prefer the square-sensor Center Stage front camera that exposes dynamic aspect ratios / smart framing.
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

/// Owns the AVCaptureSession. Frames are NV12 (video range) and delivered on `frameQueue`.
final class CameraController: NSObject, AVCaptureVideoDataOutputSampleBufferDelegate,
                              AVCaptureSessionControlsDelegate {
    let session = AVCaptureSession()
    var onFrame: ((CVPixelBuffer, CMTime) -> Void)?
    /// Called on main when hardware Camera Control (iPhone 16/17) changes a value.
    var onHardwareZoom: ((Double) -> Void)?
    var onHardwareAperture: ((Double) -> Void)?
    /// Called on main when changing crop requires switching to a different capture format.
    var onNeedReconfigure: (() -> Void)?
    /// Called on main when hardware dynamic crop is unavailable and software center-crop should be used (w/h aspect), or nil when hardware crop handles it.
    var onSoftwareCrop: ((Double?) -> Void)?

    private let sessionQueue = DispatchQueue(label: "cloudecam.session")
    private let frameQueue = DispatchQueue(label: "cloudecam.frames", qos: .userInteractive)
    private let output = AVCaptureVideoDataOutput()
    private let metadataOutput = AVCaptureMetadataOutput()
    private var input: AVCaptureDeviceInput?
    private var currentLens: Lens = .backWide
    private var _device: AVCaptureDevice?
    private var controlsInstalled = false
    private var stabilization: AVCaptureVideoStabilizationMode = .off
    /// Device zoom factor that corresponds to "1x" in the UI (the main camera sits at the first switch-over on virtual devices).
    private var _baseZoom: CGFloat = 1
    private let stateLock = NSLock()
    private var _activeStabName = "-"
    private var _baseNote = ""
    private var _runtimeNote = ""
    private var _lastBufW = 0, _lastBufH = 0
    private var _cropDiag = ""
    private var rotation: CGFloat = 0
    private var autoRot: CGFloat = 0
    private var autoRotCheckedForEpoch = -1
    private var cropEpoch = 0
    private var cropSettling = false
    private var lowLightWanted = true, hdrWanted = false, centerStageWanted = false
    private var lockExposureWanted = false, lockFocusWanted = false
    private var manualExposureWanted = false, manualFocusWanted = false
    private var torchLevel: Float = 0
    private var lastFocusPoint = CGPoint(x: 0.5, y: 0.5)
    private var cropIndex = 0
    private var hardwareCropActive = false

    static let cropNames = ["16:9", "9:16", "1:1", "4:3", "3:4"]
    static let cropAspects: [Double] = [16.0 / 9.0, 9.0 / 16.0, 1.0, 4.0 / 3.0, 3.0 / 4.0]
    static let cropRatios: [AVCaptureDevice.AspectRatio] = [.ratio16x9, .ratio9x16, .ratio1x1, .ratio4x3, .ratio3x4]

    var device: AVCaptureDevice? { stateLock.lock(); defer { stateLock.unlock() }; return _device }
    private var baseZoom: CGFloat {
        get { stateLock.lock(); defer { stateLock.unlock() }; return _baseZoom }
        set { stateLock.lock(); _baseZoom = newValue; stateLock.unlock() }
    }
    var activeStabName: String { stateLock.lock(); defer { stateLock.unlock() }; return _activeStabName }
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
    var hdrActive: Bool { device?.isVideoHDREnabled ?? false }
    var lowLightActive: Bool { device?.isLowLightBoostEnabled ?? false }

    func requestAccess(_ done: @escaping (Bool) -> Void) {
        AVCaptureDevice.requestAccess(for: .video) { ok in DispatchQueue.main.async { done(ok) } }
    }

    struct Result {
        var ok: Bool
        var cinematicActive: Bool
        var apertureRange: ClosedRange<Float>?
        var apertureDefault: Float?
        var diag = ""
    }

    func configure(lens: Lens, cinematic: Bool, mode: VideoMode, fps: Int, hdr: Bool,
                   mirrored: Bool, completion: @escaping (Result) -> Void) {
        sessionQueue.async {
            func finish(_ r: Result) { DispatchQueue.main.async { completion(r) } }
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
                // Restore previous input so the camera doesn't go permanently dead.
                if let old = oldInput, self.session.canAddInput(old) { self.session.addInput(old) }
                self.session.commitConfiguration()
                if !self.session.isRunning { self.session.startRunning() }
                finish(Result(ok: false, cinematicActive: false)); return
            }
            self.session.addInput(newInput)
            self.input = newInput
            self.currentLens = lens
            self.stateLock.lock(); self._device = dev; self.stateLock.unlock()

            if !self.session.outputs.contains(self.output) {
                self.output.videoSettings = [
                    kCVPixelBufferPixelFormatTypeKey as String: kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange
                ]
                self.output.alwaysDiscardsLateVideoFrames = true
                self.output.setSampleBufferDelegate(self, queue: self.frameQueue)
                if self.session.canAddOutput(self.output) { self.session.addOutput(self.output) }
            }

            // Disable Center Stage auto-framing when Cinematic is active or when a manual square-sensor crop is used.
            if lens == .front && (cinematic || !self.centerStageWanted) {
                if dev.activeFormat.isCenterStageSupported || dev.formats.contains(where: { $0.isCenterStageSupported }) {
                    AVCaptureDevice.centerStageControlMode = .app
                    AVCaptureDevice.isCenterStageEnabled = false
                }
            }

            let targetRatio = Self.ratio(for: self.cropIndex)
            var ok = false
            if let fmt = Self.bestFormat(dev, mode: mode, fps: fps, cinematic: cinematic,
                                         preferHDR: hdr, ratio: targetRatio) {
                do {
                    try dev.lockForConfiguration()
                    dev.activeFormat = fmt
                    let d = CMTime(value: 1, timescale: CMTimeScale(max(1, fps)))
                    dev.activeVideoMinFrameDuration = d
                    dev.activeVideoMaxFrameDuration = d
                    if dev.activeFormat.supportedColorSpaces.contains(.sRGB) { dev.activeColorSpace = .sRGB }
                    dev.unlockForConfiguration()
                    ok = true
                } catch {}
            }

            // Cinematic Video: enabled on the input, and the metadata output must carry the required types.
            var cinematicActive = false
            if cinematic, ok {
                newInput.isCinematicVideoCaptureEnabled = true
                if !self.session.outputs.contains(self.metadataOutput), self.session.canAddOutput(self.metadataOutput) {
                    self.session.addOutput(self.metadataOutput)
                }
                let reqTypes = self.metadataOutput.requiredMetadataObjectTypesForCinematicVideoCapture
                let avail = Set(self.metadataOutput.availableMetadataObjectTypes)
                let filtered = reqTypes.filter { avail.contains($0) }
                if !filtered.isEmpty {
                    self.metadataOutput.metadataObjectTypes = filtered
                }
                cinematicActive = newInput.isCinematicVideoCaptureEnabled
            } else if self.session.outputs.contains(self.metadataOutput) {
                self.session.removeOutput(self.metadataOutput)
            }

            self.autoRot = 0
            self.autoRotCheckedForEpoch = -1
            self.cropEpoch += 1
            if let conn = self.output.connection(with: .video) {
                let angle = Self.normAngle(self.rotation + self.autoRot)
                if conn.isVideoRotationAngleSupported(angle) { conn.videoRotationAngle = angle }
                if conn.isVideoMirroringSupported {
                    conn.automaticallyAdjustsVideoMirroring = false
                    conn.isVideoMirrored = mirrored
                }
                if conn.isVideoStabilizationSupported {
                    conn.preferredVideoStabilizationMode = self.stabilization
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
            self.applyDeviceSettings(dev, cinematic: cinematicActive)
            self.installHardwareControlsIfNeeded()

            var range: ClosedRange<Float>?
            var def: Float?
            if cinematicActive {
                let f = dev.activeFormat
                if f.minSimulatedAperture > 0, f.maxSimulatedAperture >= f.minSimulatedAperture {
                    range = f.minSimulatedAperture...f.maxSimulatedAperture
                    def = f.defaultSimulatedAperture
                    newInput.simulatedAperture = f.defaultSimulatedAperture
                }
            }
            var diag = ""
            if cinematic && !cinematicActive {
                let cinFmts = dev.formats.filter { $0.isCinematicVideoCaptureSupported }
                let list = cinFmts.prefix(5).map { f -> String in
                    let d = CMVideoFormatDescriptionGetDimensions(f.formatDescription)
                    return "\(d.width)x\(d.height)"
                }.joined(separator: ",")
                diag = "\(dev.localizedName) [\(Self.shortType(dev.deviceType))]: \(cinFmts.count) Cinematic formats (\(list)), active supports=\(dev.activeFormat.isCinematicVideoCaptureSupported) \(CMVideoFormatDescriptionGetDimensions(dev.activeFormat.formatDescription).width)w"
            }
            finish(Result(ok: ok, cinematicActive: cinematicActive, apertureRange: range, apertureDefault: def, diag: diag))
        }
    }

    func stop() { sessionQueue.async { self.session.stopRunning() } }

    // MARK: formats

    private static func is8Bit420(_ t: FourCharCode) -> Bool {
        t == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange || t == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange
    }
    private static func is10Bit420(_ t: FourCharCode) -> Bool {
        t == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange || t == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange
    }

    /// Allow 8-bit NV12 and 10-bit x420 formats (AVCaptureVideoDataOutput converts 10-bit to 8-bit NV12 automatically).
    /// Some iPhone 17 square-sensor dynamic-aspect-ratio formats are 10-bit!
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

    /// Square-sensor formats (iPhone 17 Pro Max 18MP front camera) expose `supportedDynamicAspectRatios`
    /// and output the crop selected via `setDynamicAspectRatio`. Normalize mode lookup to 16:9 dimensions.
    static func supportsDynamic(_ f: AVCaptureDevice.Format) -> Bool {
        !f.supportedDynamicAspectRatios.isEmpty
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
                           preferHDR: Bool = false, ratio: AVCaptureDevice.AspectRatio? = nil) -> AVCaptureDevice.Format? {
        var cands = dev.formats.filter { f in
            let d = effectiveSize(f)
            return d.0 == mode.width && d.1 == mode.height && usable(f, cinematic: cinematic)
                && f.videoSupportedFrameRateRanges.contains { $0.maxFrameRate >= Double(fps) }
                && (!cinematic || f.isCinematicVideoCaptureSupported)
        }
        guard !cands.isEmpty else { return nil }

        // Prefer formats that support the requested dynamic aspect ratio (square Center Stage sensor).
        if let ratio {
            let withRatio = cands.filter { $0.supportedDynamicAspectRatios.contains(ratio) }
            if !withRatio.isEmpty {
                cands = withRatio
            } else {
                let withAnyDynamic = cands.filter { !$0.supportedDynamicAspectRatios.isEmpty }
                if !withAnyDynamic.isEmpty { cands = withAnyDynamic }
            }
        }
        // Prefer smart-framing formats (full square-sensor dynamic crop support).
        let smart = cands.filter { $0.isSmartFramingSupported }
        if !smart.isEmpty { cands = smart }

        // If Video HDR is requested, prefer HDR-capable formats.
        if preferHDR && !cinematic {
            let hdr = cands.filter { $0.isVideoHDRSupported }
            if !hdr.isEmpty { cands = hdr }
        }

        // Score candidates: most dynamic ratios supported > 8-bit preference (when HDR off) > widest FOV.
        return cands.max { a, b in
            let ac = a.supportedDynamicAspectRatios.count, bc = b.supportedDynamicAspectRatios.count
            if ac != bc { return ac < bc }
            if !preferHDR && !cinematic {
                let a8 = is8Bit420(CMFormatDescriptionGetMediaSubType(a.formatDescription)) ? 1 : 0
                let b8 = is8Bit420(CMFormatDescriptionGetMediaSubType(b.formatDescription)) ? 1 : 0
                if a8 != b8 { return a8 < b8 }
            }
            return a.videoFieldOfView < b.videoFieldOfView
        }
    }

    /// Everything this device actually reports, so the UI never offers a mode the sensor can't do.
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

    // MARK: native-camera extras

    func setStabilization(_ mode: AVCaptureVideoStabilizationMode) {
        sessionQueue.async {
            self.stabilization = mode
            if let conn = self.output.connection(with: .video), conn.isVideoStabilizationSupported {
                conn.preferredVideoStabilizationMode = mode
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
        case .cinematicExtendedEnhanced: name = "Cinematic Extended Enhanced"
        case .previewOptimized: name = "Preview Optimized"
        default: name = "Auto"
        }
        stateLock.lock(); _activeStabName = name; stateLock.unlock()
    }

    /// Rotates the output picture (0, 90, 180, 270) - what you'd get turning the phone.
    func setRotation(_ angle: CGFloat) {
        sessionQueue.async {
            self.rotation = angle
            self.autoRot = 0
            self.autoRotCheckedForEpoch = -1
            if let d = self.device { self.applyOrientation(d) }
        }
    }

    private func applyOrientation(_ dev: AVCaptureDevice) {
        let a = Self.normAngle(rotation + autoRot)
        if let conn = output.connection(with: .video), conn.isVideoRotationAngleSupported(a) {
            conn.videoRotationAngle = a
        }
    }

    /// Records the desired crop index before `configure(...)` runs (no premature apply/reconfigure).
    func prepareCrop(_ index: Int) {
        sessionQueue.async {
            self.cropIndex = max(0, min(Self.cropNames.count - 1, index))
        }
    }

    /// Center Stage front camera (square sensor): crop the sensor to a different aspect ratio.
    func setCrop(_ index: Int, allowReconfigure: Bool = true) {
        sessionQueue.async {
            let clamped = max(0, min(Self.cropNames.count - 1, index))
            self.cropIndex = clamped
            self.autoRot = 0
            self.autoRotCheckedForEpoch = -1
            self.cropEpoch += 1
            guard let dev = self.device else { return }
            self.applyOrientation(dev)
            let want = Self.ratio(for: clamped)
            // If current format doesn't support `want` but another format on this device does, reconfigure onto it.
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

    /// Applies the hardware square-sensor dynamic aspect ratio when supported.
    /// Falls back cleanly to software center-crop when the active lens/format does not expose `want`.
    @discardableResult
    private func applyCrop(_ dev: AVCaptureDevice) -> Bool {
        let idx = cropIndex
        let want = Self.ratio(for: idx)
        let f = dev.activeFormat
        let supported = f.supportedDynamicAspectRatios
        let epoch = cropEpoch

        guard supported.contains(want) else {
            hardwareCropActive = false
            let fallbackAspect: Double? = (idx == 0) ? nil : Self.cropAspects[idx]
            DispatchQueue.main.async { self.onSoftwareCrop?(fallbackAspect) }
            let d = CMVideoFormatDescriptionGetDimensions(f.formatDescription)
            let supStr = supported.isEmpty ? "none" : supported.map(Self.ratioLabel).joined(separator: ",")
            let reason: String
            if idx == 0 {
                runtimeNote = ""
                return true
            }
            if cinematicOn {
                reason = "Cinematic format lacks dynamic \(Self.cropNames[idx]) (using center-crop)"
            } else if currentLens == .front {
                reason = "\(dev.localizedName) [\(Self.shortType(dev.deviceType))] fmt \(d.width)x\(d.height) smart=\(f.isSmartFramingSupported) ratios=[\(supStr)] — using center-crop"
            } else {
                reason = "Square-sensor crop is Front-camera only; using center-crop \(Self.cropNames[idx])"
            }
            runtimeNote = reason
            return false
        }

        // Disable Center Stage auto-framing so it doesn't fight manual dynamic aspect ratio selection.
        if f.isCenterStageSupported && AVCaptureDevice.isCenterStageEnabled && centerStageWanted {
            runtimeNote = "Center Stage is ON and may override manual crop \(Self.cropNames[idx])"
        }

        // Hardware dynamic aspect ratio is available: disable software crop fallback.
        hardwareCropActive = true
        DispatchQueue.main.async { self.onSoftwareCrop?(nil) }

        if dev.dynamicAspectRatio == want {
            updateCropDiag(dev, epoch: epoch, prefix: "HW crop \(Self.cropNames[idx])")
            scheduleOrientationCheck(epoch: epoch, delay: 0.25)
            return true
        }

        guard (try? dev.lockForConfiguration()) != nil else {
            runtimeNote = "Crop \(Self.cropNames[idx]) failed: could not lock camera"
            return false
        }
        cropSettling = true
        dev.setDynamicAspectRatio(want) { [weak self] _, err in
            guard let self else { return }
            self.sessionQueue.async {
                guard self.cropEpoch == epoch else { return }
                self.cropSettling = false
                if let err {
                    self.hardwareCropActive = false
                    let fallbackAspect: Double? = (idx == 0) ? nil : Self.cropAspects[idx]
                    DispatchQueue.main.async { self.onSoftwareCrop?(fallbackAspect) }
                    self.runtimeNote = "HW crop \(Self.cropNames[idx]) failed (\(err.localizedDescription)); using center-crop"
                    return
                }
                self.scheduleOrientationCheck(epoch: epoch, delay: 0.35)
                self.updateCropDiag(dev, epoch: epoch, prefix: "HW crop \(Self.cropNames[idx])")
            }
        }
        dev.unlockForConfiguration()
        return true
    }

    private func scheduleOrientationCheck(epoch: Int, delay: TimeInterval) {
        sessionQueue.asyncAfter(deadline: .now() + delay) { [weak self] in
            guard let self, self.cropEpoch == epoch, !self.cropSettling, let dev = self.device else { return }
            self.checkCropOrientationOnce(dev, epoch: epoch)
            self.updateCropDiag(dev, epoch: epoch, prefix: "HW crop \(Self.cropNames[self.cropIndex])")
        }
    }

    /// The square sensor may emit landscape or portrait buffers depending on its mounting vs `videoRotationAngle`.
    /// Check once per crop change (after `setDynamicAspectRatio` completes and delivers fresh buffers).
    /// Only adjust `autoRot` when the user's own Rotate setting is 0°.
    private func checkCropOrientationOnce(_ dev: AVCaptureDevice, epoch: Int) {
        guard hardwareCropActive, autoRotCheckedForEpoch != epoch else { return }
        guard rotation == 0 else { autoRot = 0; return }
        let idx = cropIndex
        if idx == 2 { return } // 1:1 square has no portrait/landscape mismatch
        stateLock.lock()
        let w = _lastBufW, h = _lastBufH
        stateLock.unlock()
        guard w > 0, h > 0 else { return }
        let portraitWanted = (idx == 1 || idx == 4)
        let portraitNow = h > w
        if portraitNow != portraitWanted {
            autoRotCheckedForEpoch = epoch
            autoRot = 90
            applyOrientation(dev)
        }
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
        let msg = "\(prefix)\(csWarn) [\(Self.shortType(dev.deviceType)) fmt \(fd.width)x\(fd.height) smart=\(f.isSmartFramingSupported) ratios=\(sup) dyn=\(dr) \(dd.width)x\(dd.height) rot=\(Int(angle))° out=\(bw)x\(bh)]"
        runtimeNote = msg
    }

    /// Re-applies Low-light boost / Video HDR / Center Stage / torch / crop after configuration.
    private func applyDeviceSettings(_ dev: AVCaptureDevice, cinematic: Bool) {
        var notes: [String] = []
        if (try? dev.lockForConfiguration()) != nil {
            let fpsNow = dev.activeVideoMinFrameDuration.seconds > 0 ? 1 / dev.activeVideoMinFrameDuration.seconds : 30
            if dev.activeFormat.isAutoVideoFrameRateSupported { dev.isAutoVideoFrameRateEnabled = false }
            if dev.isLowLightBoostSupported {
                dev.automaticallyEnablesLowLightBoostWhenAvailable = lowLightWanted && fpsNow <= 31
            }
            if lowLightWanted && fpsNow > 31 {
                notes.append("Low-light boost is off above 30 fps (it would lower the frame rate)")
            } else if !dev.isLowLightBoostSupported && lowLightWanted {
                notes.append("Low-light boost isn't offered by this camera/mode (needs ~30 fps or less)")
            }
            if dev.activeFormat.isVideoHDRSupported {
                dev.automaticallyAdjustsVideoHDREnabled = false
                dev.isVideoHDREnabled = hdrWanted
            } else if hdrWanted {
                notes.append("Video HDR isn't offered at this resolution/fps (try 4K30 or 1080p30)")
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
            if let d = self.device { self.applyDeviceSettings(d, cinematic: self.cinematicOn) }
        }
    }
    func setVideoHDR(_ on: Bool) {
        sessionQueue.async {
            self.hdrWanted = on
            if let d = self.device { self.applyDeviceSettings(d, cinematic: self.cinematicOn) }
        }
    }
    func setCenterStage(_ on: Bool) {
        sessionQueue.async {
            self.centerStageWanted = on
            if let d = self.device { self.applyDeviceSettings(d, cinematic: self.cinematicOn) }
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
                    self.runtimeNote = (d.exposureMode == .custom) ? "" : "This mode ignored manual ISO/shutter (the camera keeps auto exposure)"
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
                self.runtimeNote = "Manual focus isn't available in Cinematic (Apple drives focus): tap to rack focus, or use Lock focus"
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
        aperture.value = 2.8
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
        stateLock.lock()
        _lastBufW = w
        _lastBufH = h
        stateLock.unlock()
        onFrame?(pb, CMSampleBufferGetPresentationTimeStamp(sampleBuffer))
    }
}
