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
            // Per Apple WWDC25 / iOS 26+ docs: iPhone 17 Pro Max's square-sensor Center Stage front camera
            // is .builtInUltraWideCamera (95 deg FoV) with supportedDynamicAspectRatios. Prefer a
            // Cinematic-capable device that ALSO supports dynamic aspect ratios first!
            let cinDevices = ordered.filter { d in d.formats.contains { $0.isCinematicVideoCaptureSupported } }
            if self == .front,
               let sqCin = cinDevices.first(where: { d in
                   d.deviceType == .builtInUltraWideCamera &&
                   d.formats.contains { $0.isCinematicVideoCaptureSupported && !$0.supportedDynamicAspectRatios.isEmpty }
               }) {
                return sqCin
            }
            if let anyCinDyn = cinDevices.first(where: { d in
                d.formats.contains { $0.isCinematicVideoCaptureSupported && !$0.supportedDynamicAspectRatios.isEmpty }
            }) {
                return anyCinDyn
            }
            return cinDevices.max { a, b in
                let maxA = a.formats.filter(\.isCinematicVideoCaptureSupported).map {
                    let d = CMVideoFormatDescriptionGetDimensions($0.formatDescription); return Int(d.width) * Int(d.height)
                }.max() ?? 0
                let maxB = b.formats.filter(\.isCinematicVideoCaptureSupported).map {
                    let d = CMVideoFormatDescriptionGetDimensions($0.formatDescription); return Int(d.width) * Int(d.height)
                }.max() ?? 0
                return maxA < maxB
            } ?? ordered.first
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
    private var sessionObserversInstalled = false
    /// 0 = Auto (Horizon via RotationCoordinator), 1 = 0°, 2 = 90°, 3 = 180°, 4 = 270°
    private var rotationMode = 0
    private var lowLightWanted = true
    private var colorProfileWanted: ColorProfile = .srgb
    private var activeColorProfile: ColorProfile = .srgb
    private var rawPassthroughWanted = false
    private var lowestLatencyWanted = false
    private var centerStageWanted = false
    private var _active10Bit = false
    private var _standardHDRActive = false
    private var _activeHdrUsesP3 = false
    private var _lastColorFallbackNote = ""
    private var lockExposureWanted = false, lockFocusWanted = false
    private var manualExposureWanted = false, manualFocusWanted = false
    private var torchLevel: Float = 0
    private var lastFocusPoint = CGPoint(x: 0.5, y: 0.5)
    private var cropIndex = 0
    private var cropEpoch = 0
    private var hardwareCropActive = false
    private var isRecordingLocal = false
    private var localRecordURL: URL?

    // Fixed orientation-honest labels matching Windows studio_ui.h 1:1.
    // Index 0 ("16:9 Wide") guarantees w > h; Index 1 ("9:16 Tall") guarantees h > w.
    static let cropNames = ["16:9 Wide", "9:16 Tall", "1:1 Square", "4:3 Wide", "3:4 Tall"]
    static let cropAspects: [Double] = [16.0 / 9.0, 9.0 / 16.0, 1.0, 4.0 / 3.0, 3.0 / 4.0]
    static let cropRatios: [AVCaptureDevice.AspectRatio] = [.ratio16x9, .ratio9x16, .ratio1x1, .ratio4x3, .ratio3x4]
    static let swappedRatios: [AVCaptureDevice.AspectRatio] = [.ratio9x16, .ratio16x9, .ratio1x1, .ratio3x4, .ratio4x3]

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
        stateLock.lock(); defer { stateLock.unlock() }
        return _standardHDRActive || activeColorProfile == .hlg
    }
    var standardHDRActive: Bool { stateLock.lock(); defer { stateLock.unlock() }; return _standardHDRActive }
    var activeHdrUsesP3: Bool { stateLock.lock(); defer { stateLock.unlock() }; return _activeHdrUsesP3 }
    var lowLightActive: Bool { device?.isLowLightBoostEnabled ?? false }

    func cinematicSupported(for lens: Lens) -> Bool {
        guard let d = lens.device(cinematic: true) else { return false }
        return d.formats.contains { $0.isCinematicVideoCaptureSupported }
    }

    /// Computes genuinely compatible color profiles across the lens.
    /// Shows Apple Log / Log 2 / HLG / Standard HDR whenever ANY usable format on the lens supports it
    /// (so Apple Log isn't hidden just because 1080p SDR was the initial mode!) and auto-switches on select.
    func colorCapabilities(lens: Lens, mode: VideoMode, fps: Int, cinematic: Bool, lowestLatency: Bool) -> (profiles: [ColorProfile], notes: [String: String]) {
        guard let d = lens.device(cinematic: cinematic) else {
            return ([.srgb], ["hdr": "Camera unavailable.", "hlg": "Camera unavailable.", "log": "Camera unavailable.", "log2": "Camera unavailable."])
        }
        let matching = d.formats.filter { f in
            let sz = Self.effectiveSize(f)
            let sizeOk = (sz.0 == mode.width && sz.1 == mode.height) || (cinematic && f.isCinematicVideoCaptureSupported)
            return sizeOk
                && Self.usable(f, cinematic: cinematic)
                && f.videoSupportedFrameRateRanges.contains { $0.maxFrameRate >= Double(fps) - 0.1 }
                && (!cinematic || f.isCinematicVideoCaptureSupported)
        }
        let curPool = matching.isEmpty ? d.formats : matching
        let curSpaces = Set(curPool.flatMap { $0.supportedColorSpaces })
        let curVideoHDR = curPool.contains { $0.isVideoHDRSupported && ($0.supportedColorSpaces.contains(.sRGB) || $0.supportedColorSpaces.contains(.P3_D65)) }

        let allSpaces = Set(d.formats.flatMap { $0.supportedColorSpaces })
        let lensHasVideoHDR = d.formats.contains { $0.isVideoHDRSupported && ($0.supportedColorSpaces.contains(.sRGB) || $0.supportedColorSpaces.contains(.P3_D65)) }
        let ctx = "\(lens.rawValue) \(mode.label)@\(fps)\(cinematic ? " Cinematic" : "")"
        return CaptureCapabilityRules.compatibleProfiles(
            hasSRGB: curSpaces.contains(.sRGB) || curSpaces.isEmpty,
            hasVideoHDR: curVideoHDR,
            hasHLG: curSpaces.contains(.HLG_BT2020),
            hasAppleLog: curSpaces.contains(.appleLog),
            hasAppleLog2: curSpaces.contains(.appleLog2),
            lensHasLog: allSpaces.contains(.appleLog),
            lensHasLog2: allSpaces.contains(.appleLog2),
            lensHasHLG: allSpaces.contains(.HLG_BT2020),
            lensHasVideoHDR: lensHasVideoHDR,
            lowestLatency: lowestLatency,
            contextLabel: ctx
        )
    }

    func colorSpaceDebugSummary(lens: Lens, cinematic: Bool) -> String {
        guard let d = lens.device(cinematic: cinematic) else { return "no device" }
        let spaces = Set(d.formats.flatMap { $0.supportedColorSpaces }).map { cs -> String in
            switch cs {
            case .sRGB: return "sRGB"
            case .P3_D65: return "P3"
            case .HLG_BT2020: return "HLG2020"
            case .appleLog: return "AppleLog"
            case .appleLog2: return "AppleLog2"
            default: return "cs(\(cs.rawValue))"
            }
        }.sorted()
        let logFmts = d.formats.filter { $0.supportedColorSpaces.contains(.appleLog) || $0.supportedColorSpaces.contains(.appleLog2) }.count
        let cinFmts = d.formats.filter { $0.isCinematicVideoCaptureSupported }.count
        return "\(d.localizedName): [\(spaces.joined(separator: ","))] logFmts=\(logFmts) cinFmts=\(cinFmts)"
    }

    var availableColorProfiles: [String] {
        guard let d = device else { return [ColorProfile.srgb.rawValue] }
        let f = d.activeFormat
        let spaces = Set(f.supportedColorSpaces)
        let hasVideoHDR = f.isVideoHDRSupported && (spaces.contains(.sRGB) || spaces.contains(.P3_D65))
        let res = CaptureCapabilityRules.compatibleProfiles(
            hasSRGB: spaces.contains(.sRGB) || spaces.isEmpty,
            hasVideoHDR: hasVideoHDR,
            hasHLG: spaces.contains(.HLG_BT2020),
            hasAppleLog: spaces.contains(.appleLog),
            hasAppleLog2: spaces.contains(.appleLog2),
            lowestLatency: lowestLatencyWanted,
            contextLabel: currentLens.rawValue
        )
        return res.profiles.map(\.rawValue)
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
        var standardHDRActive = false
        var hdrUsesP3 = false
        var colorFallbackNote = ""
        var diag = ""
    }

    func configure(lens: Lens, cinematic: Bool, mode: VideoMode, fps: Int,
                   colorProfile: ColorProfile, rawPassthrough: Bool, lowestLatency: Bool,
                   mirrored: Bool, completion: @escaping (Result) -> Void) {
        sessionQueue.async {
            func finish(_ r: Result) { DispatchQueue.main.async { completion(r) } }
            let requestedProfile: ColorProfile = lowestLatency ? .srgb : colorProfile
            self.colorProfileWanted = requestedProfile
            self.rawPassthroughWanted = rawPassthrough
            self.lowestLatencyWanted = lowestLatency

            // Snapshot previous known-good configuration for transactional rollback.
            let oldInput = self.input
            let oldDevice = self._device
            let oldLens = self.currentLens
            let oldCinematic = oldInput?.isCinematicVideoCaptureEnabled ?? false
            let oldFormat = oldDevice?.activeFormat
            let oldColorSpace = oldDevice?.activeColorSpace
            let oldMinDur = oldDevice?.activeVideoMinFrameDuration
            let oldMaxDur = oldDevice?.activeVideoMaxFrameDuration
            let oldVideoSettings = self.output.videoSettings
            let oldActiveColor = self.activeColorProfile

            func rollback(reason: String) {
                var ignoreErr: NSError?
                if let oldDev = oldDevice, oldDev.isConnected, let oldFmt = oldFormat {
                    if (try? oldDev.lockForConfiguration()) != nil {
                        _ = CloudeTryObjC({
                            oldDev.activeFormat = oldFmt
                            if let mn = oldMinDur, let mx = oldMaxDur,
                               oldFmt.videoSupportedFrameRateRanges.contains(where: { $0.minFrameDuration <= mn && mx <= $0.maxFrameDuration }) {
                                oldDev.activeVideoMinFrameDuration = mn
                                oldDev.activeVideoMaxFrameDuration = mx
                            }
                            if let oldCS = oldColorSpace, oldFmt.supportedColorSpaces.contains(oldCS) {
                                oldDev.activeColorSpace = oldCS
                            }
                            if oldFmt.isVideoHDRSupported && oldDev.activeColorSpace != .HLG_BT2020
                                && oldDev.activeColorSpace != .appleLog && oldDev.activeColorSpace != .appleLog2 {
                                oldDev.automaticallyAdjustsVideoHDREnabled = false
                                oldDev.isVideoHDREnabled = false
                            }
                        }, &ignoreErr)
                        oldDev.unlockForConfiguration()
                    }
                }
                if let old = oldInput {
                    self.input = old
                    self.currentLens = oldLens
                    self.stateLock.lock(); self._device = oldDevice; self.stateLock.unlock()
                }
                if let vs = oldVideoSettings {
                    _ = CloudeTryObjC({ self.output.videoSettings = vs }, &ignoreErr)
                }
                self.activeColorProfile = oldActiveColor
                self.runtimeNote = "Fallback: \(reason)"
                if !self.session.isRunning {
                    _ = CloudeTryObjC({ self.session.startRunning() }, &ignoreErr)
                }
            }

            self.installSessionObserversIfNeeded()
            if self.isRecordingLocal { self.movieOutput.stopRecording() }

            guard let dev = lens.device(cinematic: cinematic),
                  let newInput = try? AVCaptureDeviceInput(device: dev) else {
                finish(Result(ok: false, cinematicActive: false, diag: "Camera device unavailable for \(lens.rawValue)")); return
            }

            // Pass targetRatio for BOTH standard and Cinematic formats so iPhone 17's square front sensor
            // prefers a Cinematic format that natively exposes supportedDynamicAspectRatios!
            let targetRatio: AVCaptureDevice.AspectRatio? = Self.ratio(for: self.cropIndex)
            let caps = self.colorCapabilities(lens: lens, mode: mode, fps: fps, cinematic: cinematic, lowestLatency: lowestLatency)
            let resolved = CaptureCapabilityRules.selectEffectiveProfile(wanted: requestedProfile, available: caps.profiles)
            let targetProfile = resolved.effective
            var fallbackNote = ""
            if resolved.didFallback {
                fallbackNote = caps.notes[requestedProfile.rawValue] ?? "\(requestedProfile.label) unavailable — using \(targetProfile.label)"
            }
            let targetCS = Self.targetColorSpace(for: targetProfile)

            guard let fmt = Self.bestFormat(dev, mode: mode, fps: fps, cinematic: cinematic,
                                            preferColor: targetCS, preferVideoHDR: targetProfile == .hdr, ratio: targetRatio) else {
                finish(Result(ok: false, cinematicActive: false,
                              activeColor: oldActiveColor,
                              diag: "\(lens.rawValue) has no format for \(mode.label)@\(fps)\(cinematic ? " Cinematic" : "")")); return
            }

            if self.session.isRunning && (cinematic || oldCinematic) {
                var stopErr: NSError?
                _ = CloudeTryObjC({ self.session.stopRunning() }, &stopErr)
            }

            var cfgErr: NSError?
            var fmtFailErr: NSError?
            var actualColor: ColorProfile = .srgb
            var stdHDRActive = false
            var hdrUsesP3 = false
            var actual10Bit = false
            var cinematicRequestedOk = false

            let cfgOk = CloudeTryObjC({
                self.session.beginConfiguration()
                self.session.sessionPreset = .inputPriority
                // CRITICAL FIX: Stop AVCaptureSession from hijacking/resetting AVAudioSession underneath AVAudioEngine!
                self.session.automaticallyConfiguresApplicationAudioSession = false
                if let old = oldInput { self.session.removeInput(old) }
                guard self.session.canAddInput(newInput) else {
                    if let old = oldInput, self.session.canAddInput(old) { self.session.addInput(old) }
                    self.session.commitConfiguration()
                    return
                }
                self.session.addInput(newInput)
                self.input = newInput
                self.currentLens = lens
                self.stateLock.lock(); self._device = dev; self.stateLock.unlock()

                if !self.session.outputs.contains(self.output) {
                    self.output.alwaysDiscardsLateVideoFrames = true
                    self.output.setSampleBufferDelegate(self, queue: self.frameQueue)
                    if self.session.canAddOutput(self.output) { self.session.addOutput(self.output) }
                }

                if lens == .front && (cinematic || !self.centerStageWanted) {
                    if dev.formats.contains(where: { $0.isCenterStageSupported }) {
                        AVCaptureDevice.centerStageControlMode = .app
                        AVCaptureDevice.isCenterStageEnabled = false
                    }
                }

                // Step 1: Set activeFormat + frame duration + colorSpace FIRST (before videoSettings!)
                guard (try? dev.lockForConfiguration()) != nil else {
                    self.session.commitConfiguration()
                    return
                }
                defer { dev.unlockForConfiguration() }

                var stepErr: NSError?
                let fmtOk = CloudeTryObjC({
                    dev.activeFormat = fmt
                    var dur = CMTime(value: 1, timescale: CMTimeScale(max(1, fps)))
                    if let r = fmt.videoSupportedFrameRateRanges.first(where: { $0.maxFrameRate >= Double(fps) - 0.1 })
                        ?? fmt.videoSupportedFrameRateRanges.max(by: { $0.maxFrameRate < $1.maxFrameRate }) {
                        if dur < r.minFrameDuration { dur = r.minFrameDuration }
                        if dur > r.maxFrameDuration { dur = r.maxFrameDuration }
                    }
                    dev.activeVideoMinFrameDuration = dur
                    dev.activeVideoMaxFrameDuration = dur
                }, &stepErr)
                if !fmtOk {
                    fmtFailErr = stepErr
                    self.session.commitConfiguration()
                    return
                }

                // Safe transactional colorSpace & isVideoHDREnabled setup with per-step Obj-C exception guards!
                let sup = fmt.supportedColorSpaces
                switch targetProfile {
                case .srgb:
                    if sup.contains(.sRGB) { _ = CloudeTryObjC({ dev.activeColorSpace = .sRGB }, &stepErr) }
                    if fmt.isVideoHDRSupported {
                        _ = CloudeTryObjC({
                            dev.automaticallyAdjustsVideoHDREnabled = false
                            dev.isVideoHDREnabled = false
                        }, &stepErr)
                    }
                    actualColor = .srgb

                case .hdr:
                    // Prefer sRGB first for Standard Video HDR (most stable across iPhone camera formats),
                    // falling back to P3_D65 if sRGB isn't listed, then HLG, then SDR — NEVER crash!
                    if fmt.isVideoHDRSupported && (sup.contains(.sRGB) || sup.contains(.P3_D65)) {
                        var csOk = false
                        if sup.contains(.sRGB) {
                            csOk = CloudeTryObjC({
                                dev.activeColorSpace = .sRGB
                                dev.automaticallyAdjustsVideoHDREnabled = false
                                dev.isVideoHDREnabled = true
                            }, &stepErr)
                            if csOk && dev.isVideoHDREnabled {
                                hdrUsesP3 = false
                            } else {
                                csOk = false
                            }
                        }
                        if !csOk && sup.contains(.P3_D65) {
                            csOk = CloudeTryObjC({
                                dev.activeColorSpace = .P3_D65
                                dev.automaticallyAdjustsVideoHDREnabled = false
                                dev.isVideoHDREnabled = true
                            }, &stepErr)
                            if csOk && dev.isVideoHDREnabled {
                                hdrUsesP3 = true
                            } else {
                                csOk = false
                            }
                        }
                        if csOk {
                            stdHDRActive = true
                            actualColor = .hdr
                        } else {
                            if sup.contains(.sRGB) { _ = CloudeTryObjC({ dev.activeColorSpace = .sRGB }, &stepErr) }
                            _ = CloudeTryObjC({ dev.isVideoHDREnabled = false }, &stepErr)
                            actualColor = .srgb
                            fallbackNote = "Standard Video HDR rejected by format (\(stepErr?.localizedDescription ?? "unsupported")); using sRGB."
                        }
                    } else if sup.contains(.HLG_BT2020) {
                        if CloudeTryObjC({ dev.activeColorSpace = .HLG_BT2020 }, &stepErr) {
                            actualColor = .hlg
                            fallbackNote = "Non-Log Video HDR unavailable on this format; using HLG BT.2020."
                        } else {
                            actualColor = .srgb
                            fallbackNote = "HDR unavailable on this format; using sRGB."
                        }
                    } else {
                        if sup.contains(.sRGB) { _ = CloudeTryObjC({ dev.activeColorSpace = .sRGB }, &stepErr) }
                        actualColor = .srgb
                        fallbackNote = "Standard HDR isn't supported on \(lens.rawValue) \(mode.label)@\(fps); using sRGB."
                    }

                case .hlg:
                    if sup.contains(.HLG_BT2020), CloudeTryObjC({ dev.activeColorSpace = .HLG_BT2020 }, &stepErr) {
                        actualColor = .hlg
                    } else {
                        if sup.contains(.sRGB) { _ = CloudeTryObjC({ dev.activeColorSpace = .sRGB }, &stepErr) }
                        actualColor = .srgb
                        fallbackNote = "HLG BT.2020 isn't supported on \(lens.rawValue) \(mode.label)@\(fps); using sRGB."
                    }

                case .log:
                    if sup.contains(.appleLog), CloudeTryObjC({ dev.activeColorSpace = .appleLog }, &stepErr) {
                        actualColor = .log
                    } else {
                        if sup.contains(.sRGB) { _ = CloudeTryObjC({ dev.activeColorSpace = .sRGB }, &stepErr) }
                        actualColor = .srgb
                        fallbackNote = "Apple Log isn't supported on \(lens.rawValue) \(mode.label)@\(fps); using sRGB."
                    }

                case .log2:
                    if sup.contains(.appleLog2), CloudeTryObjC({ dev.activeColorSpace = .appleLog2 }, &stepErr) {
                        actualColor = .log2
                    } else if sup.contains(.appleLog), CloudeTryObjC({ dev.activeColorSpace = .appleLog }, &stepErr) {
                        actualColor = .log
                        fallbackNote = "Apple Log 2 isn't supported on this format; using Apple Log."
                    } else {
                        if sup.contains(.sRGB) { _ = CloudeTryObjC({ dev.activeColorSpace = .sRGB }, &stepErr) }
                        actualColor = .srgb
                        fallbackNote = "Apple Log 2 isn't supported on \(lens.rawValue) \(mode.label)@\(fps); using sRGB."
                    }
                }

                // Step 2: Now that activeFormat & colorSpace are set, pick output pixel format!
                // Standard Video HDR stays rock-solid in 8-bit 420v unless the format requires 10-bit.
                let fmtIs10Bit = Self.is10Bit420(CMFormatDescriptionGetMediaSubType(fmt.formatDescription))
                let want10Bit = !lowestLatency && (actualColor.is10Bit || (actualColor == .hdr && fmtIs10Bit))
                let availPix = Set(self.output.availableVideoPixelFormatTypes)
                let p10 = kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange
                let p8  = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange
                let chosenPix: OSType = (want10Bit && availPix.contains(p10)) ? p10 : p8
                actual10Bit = (chosenPix == p10)
                self.output.videoSettings = [
                    kCVPixelBufferPixelFormatTypeKey as String: chosenPix,
                    kCVPixelBufferMetalCompatibilityKey as String: true
                ]

                // Step 3: Cinematic mode (with metadata output validation).
                if cinematic && fmt.isCinematicVideoCaptureSupported {
                    var cinErr: NSError?
                    let okCin = CloudeTryObjC({
                        newInput.isCinematicVideoCaptureEnabled = true
                        if !self.session.outputs.contains(self.metadataOutput), self.session.canAddOutput(self.metadataOutput) {
                            self.session.addOutput(self.metadataOutput)
                        }
                        let reqTypes = self.metadataOutput.requiredMetadataObjectTypesForCinematicVideoCapture
                        let avail = Set(self.metadataOutput.availableMetadataObjectTypes)
                        let filtered = reqTypes.filter { avail.contains($0) }
                        if !filtered.isEmpty { self.metadataOutput.metadataObjectTypes = filtered }
                    }, &cinErr)
                    cinematicRequestedOk = okCin && newInput.isCinematicVideoCaptureEnabled
                    if !cinematicRequestedOk && cinErr != nil {
                        fallbackNote = "Cinematic unavailable on this format (\(cinErr!.localizedDescription))"
                    }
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
            }, &cfgErr)

            if !cfgOk || fmtFailErr != nil || self.input !== newInput {
                let errMsg = fmtFailErr?.localizedDescription ?? cfgErr?.localizedDescription ?? "AVCaptureSession configuration failed"
                rollback(reason: errMsg)
                finish(Result(ok: false, cinematicActive: false, activeColor: oldActiveColor, diag: errMsg))
                return
            }

            let cinematicActive = cinematicRequestedOk && newInput.isCinematicVideoCaptureEnabled
            let out10 = actual10Bit && (actualColor.is10Bit || actualColor == .hdr)
            self.activeColorProfile = actualColor
            self.stateLock.lock()
            self._activeColorName = actualColor.label
            self._active10Bit = out10
            self._standardHDRActive = stdHDRActive
            self._activeHdrUsesP3 = hdrUsesP3
            self._lastColorFallbackNote = fallbackNote
            self.stateLock.unlock()

            var bz: CGFloat = 1
            if lens == .backWide, let main = dev.virtualDeviceSwitchOverVideoZoomFactors.first?.doubleValue, main > 1 {
                bz = CGFloat(main)
            }
            let clampedBz = max(dev.minAvailableVideoZoomFactor, min(bz, min(dev.maxAvailableVideoZoomFactor, dev.activeFormat.videoMaxZoomFactor)))
            self.baseZoom = clampedBz
            if (try? dev.lockForConfiguration()) != nil {
                var zErr: NSError?
                _ = CloudeTryObjC({ dev.videoZoomFactor = clampedBz }, &zErr)
                dev.unlockForConfiguration()
            }
            self.refreshStabName()
            if !self.session.isRunning {
                var startErr: NSError?
                _ = CloudeTryObjC({ self.session.startRunning() }, &startErr)
            }
            self.applyOrientation(dev)
            self.applyDeviceSettings(dev, cinematic: cinematicActive, actualColor: actualColor, extraNote: fallbackNote)
            self.installHardwareControlsIfNeeded()

            // Cinematic Video: default simulated aperture f/2.0 (clamped safely to hardware limits!)
            var range: ClosedRange<Float>?
            var defAp: Float?
            if cinematicActive {
                let f = dev.activeFormat
                if f.minSimulatedAperture.isFinite && f.maxSimulatedAperture.isFinite
                    && f.minSimulatedAperture > 0 && f.maxSimulatedAperture >= f.minSimulatedAperture {
                    range = f.minSimulatedAperture...f.maxSimulatedAperture
                    let clamped = CaptureCapabilityRules.clampedAperture(
                        requested: 2.0, min: f.minSimulatedAperture, max: f.maxSimulatedAperture
                    )
                    defAp = clamped
                    var apErr: NSError?
                    _ = CloudeTryObjC({ newInput.simulatedAperture = clamped }, &apErr)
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
            finish(Result(ok: true, cinematicActive: cinematicActive, apertureRange: range,
                          apertureDefault: defAp, activeColor: actualColor,
                          output10Bit: out10, standardHDRActive: stdHDRActive,
                          hdrUsesP3: hdrUsesP3, colorFallbackNote: fallbackNote, diag: diag))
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

    // MARK: Session resilience (prevents permanent freeze/crash on interruptions or runtime errors)

    private func installSessionObserversIfNeeded() {
        guard !sessionObserversInstalled else { return }
        sessionObserversInstalled = true
        NotificationCenter.default.addObserver(
            forName: AVCaptureSession.runtimeErrorNotification, object: session, queue: nil
        ) { [weak self] note in
            guard let self else { return }
            let err = note.userInfo?[AVCaptureSessionErrorKey] as? NSError
            self.sessionQueue.async {
                self.runtimeNote = "Camera restarted after error: \(err?.localizedDescription ?? "unknown")"
                if !self.session.isRunning { self.session.startRunning() }
            }
        }
        NotificationCenter.default.addObserver(
            forName: AVCaptureSession.interruptionEndedNotification, object: session, queue: nil
        ) { [weak self] _ in
            guard let self else { return }
            self.sessionQueue.async {
                if !self.session.isRunning { self.session.startRunning() }
            }
        }
        NotificationCenter.default.addObserver(
            forName: UIDevice.orientationDidChangeNotification, object: nil, queue: .main
        ) { [weak self] _ in
            guard let self else { return }
            self.sessionQueue.async {
                guard self.rotationMode == 0, let d = self.device else { return }
                self.applyOrientation(d)
                if self.cinematicOn { self.applyCrop(d) }
            }
        }
    }

    // MARK: RotationCoordinator (fixes upright portrait AND horizontal landscape!)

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
                if self.cinematicOn { self.applyCrop(d) }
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
            if let a = rotationCoordinator?.videoRotationAngleForHorizonLevelCapture {
                return a
            }
            // Safe backup from UIDevice orientation if RotationCoordinator isn't populated yet
            let isFront = (currentLens == .front)
            switch UIDevice.current.orientation {
            case .landscapeLeft:  return isFront ? 180 : 0
            case .landscapeRight: return isFront ? 0 : 180
            case .portraitUpsideDown: return 270
            default: return 90
            }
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
        case .hdr:  return .P3_D65
        case .hlg:  return .HLG_BT2020
        case .log:  return .appleLog
        case .log2: return .appleLog2
        }
    }

    private static func is8Bit420(_ t: FourCharCode) -> Bool {
        t == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange || t == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange
    }
    private static func is10Bit420(_ t: FourCharCode) -> Bool {
        t == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange ||
        t == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange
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
                           preferColor: AVCaptureColorSpace? = nil, preferVideoHDR: Bool = false,
                           ratio: AVCaptureDevice.AspectRatio? = nil) -> AVCaptureDevice.Format? {
        var cands = dev.formats.filter { f in
            let d = effectiveSize(f)
            return d.0 == mode.width && d.1 == mode.height && usable(f, cinematic: cinematic)
                && f.videoSupportedFrameRateRanges.contains { $0.maxFrameRate >= Double(fps) - 0.1 }
                && (!cinematic || f.isCinematicVideoCaptureSupported)
        }
        // If user explicitly picked Apple Log / Log 2 / HLG and the current mode/fps lacks it,
        // auto-search ALL usable formats on this lens (just like Blackmagic Camera!).
        if let cs = preferColor, cs != .sRGB && !preferVideoHDR {
            let csInCands = cands.filter { $0.supportedColorSpaces.contains(cs) }
            if csInCands.isEmpty {
                let csAll = dev.formats.filter { f in
                    usable(f, cinematic: cinematic) && f.supportedColorSpaces.contains(cs)
                }
                if !csAll.isEmpty {
                    let csSameFps = csAll.filter { $0.videoSupportedFrameRateRanges.contains { $0.maxFrameRate >= Double(fps) - 0.1 } }
                    cands = csSameFps.isEmpty ? csAll : csSameFps
                }
            } else {
                cands = csInCands
            }
        }
        // Fallback for Cinematic front cameras whose native dimensions differ from 16:9 standard modes.
        if cands.isEmpty && cinematic {
            cands = dev.formats.filter { f in
                f.isCinematicVideoCaptureSupported && f.videoSupportedFrameRateRanges.contains { $0.maxFrameRate >= Double(fps) - 0.1 }
            }
            if cands.isEmpty {
                cands = dev.formats.filter { $0.isCinematicVideoCaptureSupported }
            }
        }
        guard !cands.isEmpty else { return nil }

        if let ratio {
            let withRatio = cands.filter { $0.supportedDynamicAspectRatios.contains(ratio) }
            if !withRatio.isEmpty {
                cands = withRatio
            } else {
                let anyDyn = cands.filter { !$0.supportedDynamicAspectRatios.isEmpty }
                if !anyDyn.isEmpty { cands = anyDyn }
            }
            if !cinematic {
                let smart = cands.filter { $0.isSmartFramingSupported }
                if !smart.isEmpty { cands = smart }
            }
        }

        if preferVideoHDR {
            let hdrFmts = cands.filter { $0.isVideoHDRSupported && ($0.supportedColorSpaces.contains(.sRGB) || $0.supportedColorSpaces.contains(.P3_D65)) }
            if !hdrFmts.isEmpty { cands = hdrFmts }
        }

        let prefer10 = (preferColor != nil && preferColor != .sRGB && !preferVideoHDR)
        if let cs = preferColor, prefer10 {
            let matching = cands.filter { $0.supportedColorSpaces.contains(cs) }
            if !matching.isEmpty { cands = matching }
        }

        return cands.max { a, b in
            if !cinematic {
                let ac = a.supportedDynamicAspectRatios.count, bc = b.supportedDynamicAspectRatios.count
                if ac != bc { return ac < bc }
            }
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
            let ratio = Double(d.0) / Double(max(1, d.1))
            let ratioOk = abs(ratio - 16.0 / 9.0) < 0.03 || (cinematic && (abs(ratio - 4.0 / 3.0) < 0.04 || abs(ratio - 1.0) < 0.04))
            guard d.1 >= 720, d.0 >= d.1, ratioOk else { continue }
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
            let otherFmtHasRatio = dev.formats.contains {
                $0.supportedDynamicAspectRatios.contains(want) && (!self.cinematicOn || $0.isCinematicVideoCaptureSupported)
            }
            if allowReconfigure
                && !dev.activeFormat.supportedDynamicAspectRatios.contains(want)
                && otherFmtHasRatio {
                DispatchQueue.main.async { self.onNeedReconfigure?() }
                return
            }
            self.applyCrop(dev)
        }
    }

    @discardableResult
    private func applyCrop(_ dev: AVCaptureDevice, allowFlip: Bool = true) -> Bool {
        let idx = cropIndex
        let f = dev.activeFormat
        let supported = f.supportedDynamicAspectRatios
        let epoch = cropEpoch
        let targetAsp = Self.cropAspects[idx]
        let want = allowFlip ? Self.ratio(for: idx) : Self.swappedRatios[idx]

        // Per Apple AVFoundation docs: use setDynamicAspectRatio(_:completionHandler:) whenever the
        // ACTIVE format (including Cinematic on iPhone 17's square front sensor!) lists `want` in
        // `supportedDynamicAspectRatios`. Fall back to clean post-rotation center-crop ONLY if
        // unsupported or if the hardware rejects / ignores the ratio.
        guard supported.contains(want) else {
            hardwareCropActive = false
            let fallbackAspect: Double? = (idx == 2) ? 1.0 : targetAsp
            DispatchQueue.main.async { self.onSoftwareCrop?(fallbackAspect) }
            if idx == 0 && !cinematicOn {
                runtimeNote = ""
            } else {
                let d = CMVideoFormatDescriptionGetDimensions(f.formatDescription)
                let supStr = supported.isEmpty ? "none" : supported.map(Self.ratioLabel).joined(separator: ",")
                runtimeNote = "\(cinematicOn ? "Cinematic" : currentLens.rawValue) \(Self.cropNames[idx]): center-crop [\(Self.shortType(dev.deviceType)) \(d.width)x\(d.height) ratios=\(supStr)]"
            }
            return false
        }

        hardwareCropActive = true
        DispatchQueue.main.async { self.onSoftwareCrop?(nil) }

        if dev.dynamicAspectRatio == want && allowFlip {
            let dd = dev.dynamicDimensions
            if dd.width >= 4 && dd.height >= 4 {
                let da = Double(dd.width) / Double(dd.height)
                if abs(da - targetAsp) >= 0.08 && abs(da - (1.0 / targetAsp)) < 0.08 && idx != 2
                    && supported.contains(Self.swappedRatios[idx]) {
                    return applyCrop(dev, allowFlip: false)
                }
            }
            updateCropDiag(dev, epoch: epoch, prefix: "HW crop \(Self.cropNames[idx])")
            return true
        }
        guard (try? dev.lockForConfiguration()) != nil else {
            runtimeNote = "Crop \(Self.cropNames[idx]) failed: could not lock camera"
            return false
        }
        var cErr: NSError?
        _ = CloudeTryObjC({
            dev.setDynamicAspectRatio(want) { [weak self] _, err in
                guard let self else { return }
                self.sessionQueue.async {
                    guard self.cropEpoch == epoch else { return }
                    if let err {
                        self.hardwareCropActive = false
                        DispatchQueue.main.async { self.onSoftwareCrop?(targetAsp) }
                        self.runtimeNote = "HW crop \(Self.cropNames[idx]) rejected (\(err.localizedDescription)); center-crop"
                        return
                    }
                    // Verify via Apple's dynamicDimensions right away + real delivered frame shortly after!
                    if let d = self.device {
                        let dd = d.dynamicDimensions
                        if dd.width >= 4 && dd.height >= 4 {
                            let da = Double(dd.width) / Double(dd.height)
                            let matchDirect = abs(da - targetAsp) < 0.08
                            let matchInverted = abs(da - (1.0 / targetAsp)) < 0.08
                            if !matchDirect && matchInverted && allowFlip && idx != 2 && d.activeFormat.supportedDynamicAspectRatios.contains(Self.swappedRatios[idx]) {
                                _ = self.applyCrop(d, allowFlip: false)
                                return
                            }
                        }
                    }
                    self.sessionQueue.asyncAfter(deadline: .now() + 0.25) { [weak self] in
                        guard let self, self.cropEpoch == epoch, let d = self.device else { return }
                        self.stateLock.lock(); let bw = self._lastBufW, bh = self._lastBufH; self.stateLock.unlock()
                        if bw >= 4 && bh >= 4 {
                            let curAspect = Double(bw) / Double(bh)
                            let matchDirect = abs(curAspect - targetAsp) < 0.08
                            let matchInverted = abs(curAspect - (1.0 / targetAsp)) < 0.08
                            if !matchDirect && matchInverted && allowFlip && idx != 2 && d.activeFormat.supportedDynamicAspectRatios.contains(Self.swappedRatios[idx]) {
                                _ = self.applyCrop(d, allowFlip: false)
                                return
                            }
                            if !matchDirect {
                                self.hardwareCropActive = false
                                DispatchQueue.main.async { self.onSoftwareCrop?(targetAsp) }
                                self.runtimeNote = "HW crop \(Self.cropNames[idx]) gave \(bw)x\(bh); center-crop enforced"
                                return
                            }
                        }
                        self.updateCropDiag(d, epoch: epoch, prefix: "\(self.cinematicOn ? "Cin+HW" : "HW") crop \(Self.cropNames[self.cropIndex])")
                    }
                }
            }
        }, &cErr)
        dev.unlockForConfiguration()
        if let cErr {
            hardwareCropActive = false
            DispatchQueue.main.async { self.onSoftwareCrop?(targetAsp) }
            runtimeNote = "HW crop error (\(cErr.localizedDescription)); center-crop active"
            return false
        }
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

    private func applyDeviceSettings(_ dev: AVCaptureDevice, cinematic: Bool, actualColor: ColorProfile, extraNote: String = "") {
        var notes: [String] = []
        if !extraNote.isEmpty { notes.append(extraNote) }
        if (try? dev.lockForConfiguration()) != nil {
            let fpsNow = dev.activeVideoMinFrameDuration.seconds > 0 ? 1 / dev.activeVideoMinFrameDuration.seconds : 30
            if dev.activeFormat.isAutoVideoFrameRateSupported { dev.isAutoVideoFrameRateEnabled = false }
            if dev.isLowLightBoostSupported {
                dev.automaticallyEnablesLowLightBoostWhenAvailable = lowLightWanted && fpsNow <= 31
            }
            if lowLightWanted && fpsNow > 31 {
                notes.append("Low-light boost off above 30 fps")
            }
            // Note: Only mutate isVideoHDREnabled when it actually differs (avoids live session crashes!)
            let cs = dev.activeColorSpace
            if cs != .HLG_BT2020 && cs != .appleLog && cs != .appleLog2 && dev.activeFormat.isVideoHDRSupported {
                let wantHDR = (actualColor == .hdr)
                if dev.isVideoHDREnabled != wantHDR {
                    var hErr: NSError?
                    _ = CloudeTryObjC({
                        dev.automaticallyAdjustsVideoHDREnabled = false
                        dev.isVideoHDREnabled = wantHDR
                    }, &hErr)
                }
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
            if let d = self.device { self.applyDeviceSettings(d, cinematic: self.cinematicOn, actualColor: self.activeColorProfile) }
        }
    }
    func setCenterStage(_ on: Bool) {
        sessionQueue.async {
            self.centerStageWanted = on
            if let d = self.device { self.applyDeviceSettings(d, cinematic: self.cinematicOn, actualColor: self.activeColorProfile) }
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
            if let inp = self.input, inp.isCinematicVideoCaptureEnabled, d.activeFormat.isCinematicVideoCaptureSupported {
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
            guard let i = self.input, i.isCinematicVideoCaptureEnabled,
                  i.device.activeFormat.isCinematicVideoCaptureSupported else { return }
            let fmt = i.device.activeFormat
            guard fmt.maxSimulatedAperture >= fmt.minSimulatedAperture, fmt.maxSimulatedAperture > 0 else { return }
            i.simulatedAperture = CaptureCapabilityRules.clampedAperture(
                requested: f, min: fmt.minSimulatedAperture, max: fmt.maxSimulatedAperture
            )
        }
    }

    func focus(at point: CGPoint, cinematic: Bool) {
        let clamped = CGPoint(x: max(0, min(1, point.x)), y: max(0, min(1, point.y)))
        lastFocusPoint = clamped
        withDevice { d in
            if cinematic, let inp = self.input, inp.isCinematicVideoCaptureEnabled,
               d.activeFormat.isCinematicVideoCaptureSupported {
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
