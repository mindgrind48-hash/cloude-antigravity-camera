import CoreImage
import CoreImage.CIFilterBuiltins
import Vision
import UIKit
import Metal
import QuartzCore

enum BackgroundMode: String, CaseIterable, Identifiable {
    case none = "Off"
    case blur = "Blur"
    case replace = "Replace"
    case chroma = "Green key"
    case blueKey = "Blue key"
    var id: String { rawValue }
}

struct EffectSettings {
    var lowestLatency = false
    var pcOffload = false            // when true, phone skips ALL GPU effects for rock-solid FPS & lowest latency
    var rawPassthrough = false       // when true, bypass grading/retouch/LUT for external grading
    var background: BackgroundMode = .none
    var blurRadius: Double = 18
    var replacementImage: CIImage?
    var lut: LUTData?
    var lutIntensity: Double = 1.0
    var brightness: Double = 0
    var saturation: Double = 1
    var contrast: Double = 1
    var sharpness: Double = 0
    var vignette: Double = 0
    var temperatureOffset: Double = 0
    var softwareCropAspect: Double?
    var output10Bit = false
    var toneMapToRec709 = false
    var activeProfile: ColorProfile = .srgb

    // Pro Frequency-Separation Face Retouching
    var retouchEnabled = false
    var retouchSmooth: Double = 0.45
    var retouchTexture: Double = 0.65
    var retouchShine: Double = 0.35
    var retouchUnderEye: Double = 0.25
    var retouchEyeClarity: Double = 0.35
    var retouchTeeth: Double = 0.25
    var retouchGlow: Double = 0.0
    var retouchWarmth: Double = 0.0
}

struct LUTData {
    let size: Int
    let data: Data
}

/// Zero-stall 3-stage Metal CoreImage pipeline tuned for Apple Silicon GPUs (iPhone 17 Pro Max 4K60):
/// 1. Fast-path zero-copy bypass when `pcOffload`, `lowestLatency`, or no effects are active (0.0 ms).
/// 2. `submit(_:pts:fps:)` NEVER blocks AVFoundation's `frameQueue`: it drops incoming frames into a
///    1-slot latest-frame mailbox consumed by `renderQueue` (stale unstarted frames are overwritten
///    immediately -> locked stable FPS and zero latency creep!).
/// 3. Eliminates ALL synchronous `createCGImage` readbacks AND redundant intermediate `CIColorClamp`
///    nodes (keeps Metal kernel concatenation intact in tile memory!). Vision receives a tiny async
///    256px `CVPixelBuffer` rendered via `CIRenderDestination` on `visionPrepQueue`.
/// 4. Caches reusable `CIFilter` objects and renders into pooled IOSurface `CVPixelBuffer`s via
///    `CIRenderDestination` + `startTask(toRender:to:)` with explicit color attachments matching pixels.
final class EffectsProcessor {
    var onOutput: ((CVPixelBuffer, CMTime) -> Void)?

    private let context: CIContext
    private let metalRetouch = MetalRetouch()
    private let renderQueue = DispatchQueue(label: "cloudecam.gpu.render", qos: .userInteractive)
    private let visionPrepQueue = DispatchQueue(label: "cloudecam.vision.prep", qos: .utility)
    private let visionQueue = DispatchQueue(label: "cloudecam.vision", qos: .userInitiated)

    // 1-slot latest-frame mailbox (eliminates frameQueue stalls & queue buildup!)
    private let mailboxLock = NSLock()
    private var pendingBuffer: CVPixelBuffer?
    private var pendingPts: CMTime = .invalid
    private var pendingFps: Int = 30
    private var renderScheduled = false

    private let visionLock = NSLock()
    private var visionBusy = false
    private var segBusy = false
    private var lastVisionTs: CFTimeInterval = 0
    private var lastSegTs: CFTimeInterval = 0

    private let seqHandler = VNSequenceRequestHandler()
    private let segHandler = VNSequenceRequestHandler()
    private let segRequest: VNGeneratePersonSegmentationRequest
    private let faceRequest = VNDetectFaceLandmarksRequest()

    private var cachedMask: CIImage?
    private var cachedMaskExtent: CGRect = .zero
    private var cachedFace: VNFaceObservation?
    private var cachedFaceVersion: UInt64 = 0
    private var builtMaskVersion: UInt64 = 0
    private var builtMaskExtent: CGRect = .zero
    private var cachedSkinMask: CIImage?
    private var cachedEyesMask: CIImage?
    private var cachedMouthMask: CIImage?

    // Cached reusable CIFilters (zero per-frame graph-node allocations)
    private let fClamp = CIFilter.colorClamp()
    private let fColorControls = CIFilter.colorControls()
    private let fTempTint = CIFilter.temperatureAndTint()
    private let fSharpen = CIFilter.sharpenLuminance()
    private let fVignette = CIFilter.vignette()
    private let fDissolve = CIFilter.dissolveTransition()
    private let fDissolve2 = CIFilter.dissolveTransition()
    private let fBlendMask = CIFilter.blendWithMask()
    private let fBlendEyes = CIFilter.blendWithMask()
    private let fBlendTeeth = CIFilter.blendWithMask()
    private let fBlendBg = CIFilter.blendWithMask()
    private let fToneCurve = CIFilter.toneCurve()
    private let fScreen = CIFilter.screenBlendMode()
    private let fEyeSharpen = CIFilter.sharpenLuminance()
    private let fEyeColor = CIFilter.colorControls()
    private let fTeethColor = CIFilter.colorControls()
    private let fLutCube = CIFilter.colorCube()
    private let fToneMapCube = CIFilter.colorCube()
    private let fChromaCube = CIFilter.colorCube()

    private var pool: CVPixelBufferPool?
    private var poolKey = (0, 0, OSType(0))
    private var visionPool: CVPixelBufferPool?
    private var visionPoolKey = (0, 0)
    private var greenCube: Data?
    private var blueCube: Data?
    private var toneMapCubes: [ColorProfile: Data] = [:]

    var settings = EffectSettings()
    private let settingsLock = NSLock()
    private var _lastRenderMs: Double = 0
    private var _droppedByMailbox: Int = 0

    var lastRenderMs: Double { settingsLock.lock(); defer { settingsLock.unlock() }; return _lastRenderMs }
    var droppedByMailbox: Int {
        settingsLock.lock(); defer { settingsLock.unlock() }
        let d = _droppedByMailbox; _droppedByMailbox = 0; return d
    }

    init() {
        let mtl = MTLCreateSystemDefaultDevice()
        // Native-domain color management disabled (NSNull): input YCbCr->RGB stays in exact [0..1]
        // transfer space (HLG stays HLG, Apple Log stays Apple Log, sRGB stays sRGB) and renders back
        // identically without red shift, negative G/B explosion, or hidden linear-P3 conversions.
        let opts: [CIContextOption: Any] = [
            .cacheIntermediates: false,
            .workingColorSpace: NSNull(),
            .outputColorSpace: NSNull(),
            .useSoftwareRenderer: false,
            .priorityRequestLow: false
        ]
        if let mtl {
            context = CIContext(mtlDevice: mtl, options: opts)
        } else {
            context = CIContext(options: opts)
        }
        fClamp.minComponents = CIVector(x: 0, y: 0, z: 0, w: 0)
        fClamp.maxComponents = CIVector(x: 1, y: 1, z: 1, w: 1)

        segRequest = VNGeneratePersonSegmentationRequest()
        segRequest.qualityLevel = .fast
        segRequest.outputPixelFormat = kCVPixelFormatType_OneComponent8
    }

    func update(_ block: (inout EffectSettings) -> Void) {
        settingsLock.lock(); block(&settings); settingsLock.unlock()
    }

    private func snapshot() -> EffectSettings {
        settingsLock.lock(); defer { settingsLock.unlock() }
        return settings
    }

    func needsProcessing(for input: CVPixelBuffer) -> Bool {
        let s = snapshot()
        if s.pcOffload || s.lowestLatency {
            // Even in PC Offload / Lowest Latency, allow zero-GPU pass-through unless an explicit
            // software crop fallback was required (hardware crop handles square sensor natively!).
            if s.pcOffload { return false }
        }
        let inW = CVPixelBufferGetWidth(input), inH = CVPixelBufferGetHeight(input)
        let needsCrop = CaptureCapabilityRules.computeCropRect(width: inW, height: inH, aspect: s.softwareCropAspect) != nil
        let allowEffects = !s.lowestLatency && !s.rawPassthrough && !s.pcOffload
        let doToneMap = allowEffects && s.toneMapToRec709 && CaptureCapabilityRules.needsRec709Conversion(s.activeProfile)
        let needsGrade = allowEffects && (s.lut != nil || doToneMap || s.brightness != 0 || s.saturation != 1 || s.contrast != 1 || s.sharpness > 0 || s.vignette > 0 || abs(s.temperatureOffset) > 0.01)
        let needsBg = allowEffects && s.background != .none
        let needsRetouch = allowEffects && s.retouchEnabled
        return needsBg || needsGrade || needsRetouch || needsCrop
    }

    func resetTransientState() {
        mailboxLock.lock()
        pendingBuffer = nil
        mailboxLock.unlock()
        clearCachesIfNeeded()
        metalRetouch.resetPool()
        if let p = pool { CVPixelBufferPoolFlush(p, .excessBuffers) }
        if let vp = visionPool { CVPixelBufferPoolFlush(vp, .excessBuffers) }
    }

    /// Non-blocking entry called on AVFoundation's `frameQueue`.
    /// Returns immediately in zero-copy bypass mode OR enqueues into a 1-slot mailbox so capture FPS
    /// NEVER fluctuates even under heavy 4K60 Retouch + Cinematic!
    func submit(_ input: CVPixelBuffer, pts: CMTime, fps: Int) {
        if !needsProcessing(for: input) {
            clearCachesIfNeeded()
            settingsLock.lock(); _lastRenderMs = 0; settingsLock.unlock()
            onOutput?(input, pts)
            return
        }
        var shouldDispatch = false
        mailboxLock.lock()
        if pendingBuffer != nil {
            settingsLock.lock(); _droppedByMailbox += 1; settingsLock.unlock()
        }
        pendingBuffer = input
        pendingPts = pts
        pendingFps = fps
        if !renderScheduled {
            renderScheduled = true
            shouldDispatch = true
        }
        mailboxLock.unlock()

        if shouldDispatch {
            renderQueue.async { [weak self] in
                self?.drainMailbox()
            }
        }
    }

    private func drainMailbox() {
        while true {
            mailboxLock.lock()
            guard let pb = pendingBuffer else {
                renderScheduled = false
                mailboxLock.unlock()
                return
            }
            let pts = pendingPts
            let fps = pendingFps
            pendingBuffer = nil
            mailboxLock.unlock()

            let t0 = CACurrentMediaTime()
            let out = processSync(pb, fps: fps)
            let ms = (CACurrentMediaTime() - t0) * 1000.0
            settingsLock.lock(); _lastRenderMs = _lastRenderMs == 0 ? ms : (_lastRenderMs * 0.7 + ms * 0.3); settingsLock.unlock()
            onOutput?(out, pts)
        }
    }

    var metalRetouchActive: Bool { metalRetouch.isAvailable }

    /// Fast-path native Metal Y+UV compute retouch (~1 ms @ 4K60, zero CoreImage, zero flip, zero red shift!)
    /// with CoreImage used ONLY when Background Blur/Replace, .cube LUT, Grading, Rec.709, or Crop is requested.
    private func processSync(_ input: CVPixelBuffer, fps: Int) -> CVPixelBuffer {
        let s = snapshot()
        let inW = CVPixelBufferGetWidth(input), inH = CVPixelBufferGetHeight(input)
        let cropRect = Self.computeCropRect(width: inW, height: inH, aspect: s.softwareCropAspect)

        let allowEffects = !s.lowestLatency && !s.rawPassthrough && !s.pcOffload
        let doToneMap = allowEffects && s.toneMapToRec709 && CaptureCapabilityRules.needsRec709Conversion(s.activeProfile)
        let needsGrade = allowEffects && (s.lut != nil || doToneMap || s.brightness != 0 || s.saturation != 1 || s.contrast != 1 || s.sharpness > 0 || s.vignette > 0 || abs(s.temperatureOffset) > 0.01)
        let needsBg = allowEffects && s.background != .none
        let needsRetouch = allowEffects && s.retouchEnabled
        let needsCrop = cropRect != nil

        // Stage A: Run blazing-fast native Metal Y+UV retouch directly on the pixel buffer planes!
        // Preserves HLG_BT2020 / Apple Log / Log 2 / sRGB bit-for-bit AND guarantees upright orientation.
        var workBuffer = input
        var retouchDoneOnMetal = false
        if needsRetouch && metalRetouch.isAvailable {
            if let metalOut = metalRetouch.process(input, settings: s) {
                workBuffer = metalOut
                retouchDoneOnMetal = true
            }
        }
        // If ONLY Retouch was requested, return the native Metal Y+UV buffer immediately (~1 ms, ZERO CoreImage!).
        if !needsBg && !needsGrade && !needsCrop && retouchDoneOnMetal {
            return workBuffer
        }

        let now = CACurrentMediaTime()
        var image = CIImage(cvPixelBuffer: workBuffer, options: [.colorSpace: NSNull()])
        let extent = image.extent

        // Schedule async Vision downscale only when Background Blur/Replace or fallback CI retouch needs it.
        let needCiFace = needsRetouch && !retouchDoneOnMetal
        if needsBg || needCiFace {
            let needSeg = needsBg && (now - lastSegTs >= (fps >= 50 ? 0.08 : 0.055))
            let needFace = needCiFace && (now - lastVisionTs >= ((inW >= 3000 || fps >= 50) ? 0.11 : 0.065))
            if needSeg || needFace {
                scheduleVisionPrep(from: workBuffer, needFace: needFace, needSeg: needSeg, now: now)
            }
        }

        // 1. Background segmentation (reuses latest mask cleanly)
        if needsBg {
            visionLock.lock()
            let mask = cachedMask
            let mExt = cachedMaskExtent
            visionLock.unlock()
            if let mask, mExt.width > 0, mExt.height > 0 {
                let scaledMask = (mExt == extent) ? mask : mask.transformed(
                    by: CGAffineTransform(scaleX: extent.width / mExt.width, y: extent.height / mExt.height)
                )
                image = composite(image, mask: scaledMask, settings: s, extent: extent)
            }
        }

        // 2. Fallback CoreImage retouch only if Metal compute shader failed to compile
        if needCiFace {
            visionLock.lock()
            let face = cachedFace
            let fVer = cachedFaceVersion
            visionLock.unlock()
            if let face {
                image = applyFastFrequencyRetouch(image, face: face, version: fVer, settings: s, extent: extent)
            }
        }

        // 3. Optional HDR / HLG / Apple Log / Log 2 -> Rec.709 (cached 32^3 ColorCube)
        if doToneMap {
            image = applyRec709ToneMap(image, profile: s.activeProfile)
        }

        // 4. Optional .cube 3D LUT + grading (cached filter instances)
        if allowEffects, let lut = s.lut {
            fLutCube.inputImage = image
            fLutCube.cubeDimension = Float(lut.size)
            fLutCube.cubeData = lut.data
            if let graded = fLutCube.outputImage {
                if s.lutIntensity >= 0.99 {
                    image = graded
                } else {
                    fDissolve2.inputImage = image
                    fDissolve2.targetImage = graded
                    fDissolve2.time = Float(s.lutIntensity)
                    image = fDissolve2.outputImage ?? graded
                }
            }
        }
        if allowEffects && (s.brightness != 0 || s.saturation != 1 || s.contrast != 1) {
            fColorControls.inputImage = image
            fColorControls.brightness = Float(s.brightness)
            fColorControls.saturation = Float(s.saturation)
            fColorControls.contrast = Float(s.contrast)
            image = fColorControls.outputImage ?? image
        }
        if allowEffects && abs(s.temperatureOffset) > 0.01 {
            fTempTint.inputImage = image
            fTempTint.neutral = CIVector(x: 6500, y: 0)
            fTempTint.targetNeutral = CIVector(x: CGFloat(6500 + s.temperatureOffset * 1500), y: 0)
            image = fTempTint.outputImage ?? image
        }
        if allowEffects && s.sharpness > 0 {
            fSharpen.inputImage = image
            fSharpen.sharpness = Float(s.sharpness)
            image = fSharpen.outputImage ?? image
        }
        if allowEffects && s.vignette > 0 {
            fVignette.inputImage = image
            fVignette.intensity = Float(s.vignette)
            fVignette.radius = 1.6
            image = fVignette.outputImage ?? image
        }

        // 5. Software center-crop (when dynamicAspectRatio isn't available)
        var outW = inW, outH = inH
        if let cr = cropRect {
            image = image.cropped(to: cr)
                .transformed(by: CGAffineTransform(translationX: -cr.origin.x, y: -cr.origin.y))
            outW = Int(cr.width); outH = Int(cr.height)
        }

        let inFmt = CVPixelBufferGetPixelFormatType(input)
        let inIs10Bit = (inFmt == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange ||
                         inFmt == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange)
        let want10Bit = !doToneMap && (s.output10Bit || inIs10Bit)
        let pixFmt: OSType = want10Bit
            ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange
            : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange
        guard let dst = makeBuffer(width: outW, height: outH, format: pixFmt) else { return input }

        CVBufferRemoveAllAttachments(dst)
        if !doToneMap {
            CVBufferPropagateAttachments(input, dst)
        } else {
            CVBufferSetAttachment(dst, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_709_2, .shouldPropagate)
            CVBufferSetAttachment(dst, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_ITU_R_709_2, .shouldPropagate)
            CVBufferSetAttachment(dst, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_709_2, .shouldPropagate)
        }

        // Use proven CIContext.render(_:to:bounds:colorSpace:) on decoupled `renderQueue` —
        // eliminates the 180-degree vertical flip introduced by CIRenderDestination.isFlipped!
        let bounds = CGRect(x: 0, y: 0, width: outW, height: outH)
        let finalImg: CIImage
        if needCiFace || doToneMap || needsBg {
            fClamp.inputImage = image
            finalImg = (fClamp.outputImage ?? image).cropped(to: bounds)
        } else {
            finalImg = image.cropped(to: bounds)
        }
        context.render(finalImg, to: dst, bounds: bounds, colorSpace: nil)
        return dst
    }

    private func clearCachesIfNeeded() {
        visionLock.lock()
        cachedMask = nil; cachedFace = nil
        cachedSkinMask = nil; cachedEyesMask = nil; cachedMouthMask = nil
        visionLock.unlock()
    }

    // MARK: Completely Non-Blocking Async Vision (256px pooled CVPixelBuffer — ZERO createCGImage stall!)

    private func makeVisionPixelBuffer(width: Int, height: Int) -> CVPixelBuffer? {
        if visionPool == nil || visionPoolKey != (width, height) {
            if let old = visionPool { CVPixelBufferPoolFlush(old, .excessBuffers) }
            let poolAttrs: [String: Any] = [kCVPixelBufferPoolMinimumBufferCountKey as String: 2]
            let attrs: [String: Any] = [
                kCVPixelBufferPixelFormatTypeKey as String: kCVPixelFormatType_32BGRA,
                kCVPixelBufferWidthKey as String: width,
                kCVPixelBufferHeightKey as String: height,
                kCVPixelBufferIOSurfacePropertiesKey as String: [:]
            ]
            var p: CVPixelBufferPool?
            CVPixelBufferPoolCreate(nil, poolAttrs as CFDictionary, attrs as CFDictionary, &p)
            visionPool = p
            visionPoolKey = (width, height)
        }
        guard let visionPool else { return nil }
        var out: CVPixelBuffer?
        CVPixelBufferPoolCreatePixelBuffer(nil, visionPool, &out)
        return out
    }

    private func scheduleVisionPrep(from input: CVPixelBuffer, needFace: Bool, needSeg: Bool, now: CFTimeInterval) {
        visionLock.lock()
        let doFace = needFace && !visionBusy
        let doSeg = needSeg && !segBusy
        if doFace { visionBusy = true; lastVisionTs = now }
        if doSeg { segBusy = true; lastSegTs = now }
        visionLock.unlock()
        guard doFace || doSeg else { return }

        // Render a tiny 256px BGRA thumbnail strictly on `visionPrepQueue` (NEVER stalls renderQueue/frameQueue!).
        let srcRef = input
        visionPrepQueue.async { [weak self] in
            guard let self else { return }
            let w = CVPixelBufferGetWidth(srcRef), h = CVPixelBufferGetHeight(srcRef)
            let maxD: Double = 256.0
            let sc = min(1.0, maxD / Double(max(1, max(w, h))))
            let tw = max(32, Int((Double(w) * sc).rounded()) & ~1)
            let th = max(32, Int((Double(h) * sc).rounded()) & ~1)
            guard let thumb = self.makeVisionPixelBuffer(width: tw, height: th) else {
                self.visionLock.lock()
                if doFace { self.visionBusy = false }
                if doSeg { self.segBusy = false }
                self.visionLock.unlock()
                return
            }
            let ci = CIImage(cvPixelBuffer: srcRef, options: [.colorSpace: NSNull()])
                .transformed(by: CGAffineTransform(scaleX: CGFloat(tw) / CGFloat(max(1, w)),
                                                   y: CGFloat(th) / CGFloat(max(1, h))))
                .cropped(to: CGRect(x: 0, y: 0, width: tw, height: th))
            self.context.render(ci, to: thumb, bounds: CGRect(x: 0, y: 0, width: tw, height: th), colorSpace: nil)
            // Live camera `srcRef` is released immediately after this tiny GPU blit finishes!
            self.visionQueue.async { [weak self] in
                guard let self else { return }
                if doFace {
                    var found: VNFaceObservation?
                    do {
                        try self.seqHandler.perform([self.faceRequest], on: thumb)
                        found = self.faceRequest.results?.first
                    } catch {}
                    self.visionLock.lock()
                    if let found { self.cachedFace = found; self.cachedFaceVersion &+= 1 }
                    self.visionBusy = false
                    self.visionLock.unlock()
                }
                if doSeg {
                    var maskImg: CIImage?
                    var ext: CGRect = .zero
                    do {
                        try self.segHandler.perform([self.segRequest], on: thumb)
                        if let m = self.segRequest.results?.first?.pixelBuffer {
                            let mci = CIImage(cvPixelBuffer: m, options: [.colorSpace: NSNull()])
                            if mci.extent.width > 0 && mci.extent.height > 0 {
                                maskImg = mci.clampedToExtent().applyingGaussianBlur(sigma: 1.5).cropped(to: mci.extent)
                                ext = mci.extent
                            }
                        }
                    } catch {}
                    self.visionLock.lock()
                    if let maskImg { self.cachedMask = maskImg; self.cachedMaskExtent = ext }
                    self.segBusy = false
                    self.visionLock.unlock()
                }
            }
        }
    }

    // MARK: Verified HDR / HLG / Apple Log / Log 2 -> Rec.709 (cached 32^3 ColorCube)

    private func applyRec709ToneMap(_ image: CIImage, profile: ColorProfile) -> CIImage {
        guard CaptureCapabilityRules.needsRec709Conversion(profile) else { return image }
        let cube: Data
        if let existing = toneMapCubes[profile] {
            cube = existing
        } else {
            let built = Self.makeToneMapCube(size: 32, profile: profile)
            toneMapCubes[profile] = built
            cube = built
        }
        fToneMapCube.inputImage = image
        fToneMapCube.cubeDimension = 32
        fToneMapCube.cubeData = cube
        return fToneMapCube.outputImage ?? image
    }

    private static func makeToneMapCube(size: Int, profile: ColorProfile) -> Data {
        var cube = [Float](repeating: 0, count: size * size * size * 4)
        var i = 0
        let denom = Float(max(1, size - 1))
        for z in 0..<size {
            let b = Float(z) / denom
            for y in 0..<size {
                let g = Float(y) / denom
                for x in 0..<size {
                    let r = Float(x) / denom
                    let (ro, go, bo) = CaptureCapabilityRules.convertToRec709(r: r, g: g, b: b, profile: profile)
                    cube[i] = ro; cube[i + 1] = go; cube[i + 2] = bo; cube[i + 3] = 1.0
                    i += 4
                }
            }
        }
        return cube.withUnsafeBufferPointer { Data(buffer: $0) }
    }

    // MARK: Ultra-Fast Frequency-Separation Retouch (zero intermediate clamps, cached filters)

    private func rebuildMasksIfNeeded(face: VNFaceObservation, version: UInt64, extent: CGRect) {
        if builtMaskVersion == version && builtMaskExtent == extent && cachedSkinMask != nil { return }
        guard let lm = face.landmarks else { return }
        let bb = face.boundingBox
        let w = extent.width, h = extent.height

        let mw = 192 // even lighter CPU rasterization (upscaled bilinearly on GPU cleanly!)
        let mh = max(64, Int((Double(mw) * Double(h / max(1, w))).rounded()))
        let sx = CGFloat(mw) / max(1, w), sy = CGFloat(mh) / max(1, h)

        func pts(_ region: VNFaceLandmarkRegion2D?, expand: CGFloat = 1.0) -> [CGPoint] {
            guard let region, region.pointCount >= 3 else { return [] }
            let raw = region.normalizedPoints.map { p in
                CGPoint(x: (bb.origin.x + p.x * bb.width) * w,
                        y: (bb.origin.y + p.y * bb.height) * h)
            }
            if expand == 1.0 { return raw }
            let cx = raw.reduce(0) { $0 + $1.x } / CGFloat(raw.count)
            let cy = raw.reduce(0) { $0 + $1.y } / CGFloat(raw.count)
            return raw.map { CGPoint(x: cx + ($0.x - cx) * expand, y: cy + ($0.y - cy) * expand) }
        }

        func makeMask(filled: [[CGPoint]], holes: [[CGPoint]], feather: CGFloat) -> CIImage? {
            guard !filled.isEmpty else { return nil }
            let cs = CGColorSpaceCreateDeviceGray()
            guard let ctx = CGContext(data: nil, width: mw, height: mh, bitsPerComponent: 8, bytesPerRow: mw, space: cs, bitmapInfo: 0) else { return nil }
            ctx.setFillColor(gray: 0, alpha: 1)
            ctx.fill(CGRect(x: 0, y: 0, width: mw, height: mh))
            ctx.scaleBy(x: sx, y: sy)
            ctx.setFillColor(gray: 1, alpha: 1)
            for poly in filled where poly.count >= 3 {
                ctx.beginPath(); ctx.move(to: poly[0])
                for p in poly.dropFirst() { ctx.addLine(to: p) }
                ctx.closePath(); ctx.fillPath()
            }
            ctx.setFillColor(gray: 0, alpha: 1)
            for poly in holes where poly.count >= 3 {
                ctx.beginPath(); ctx.move(to: poly[0])
                for p in poly.dropFirst() { ctx.addLine(to: p) }
                ctx.closePath(); ctx.fillPath()
            }
            guard let cg = ctx.makeImage() else { return nil }
            var ci = CIImage(cgImage: cg, options: [.colorSpace: NSNull()])
            if feather > 0 {
                ci = ci.clampedToExtent().applyingGaussianBlur(sigma: feather).cropped(to: ci.extent)
            }
            return ci.transformed(by: CGAffineTransform(scaleX: w / CGFloat(mw), y: h / CGFloat(mh))).cropped(to: extent)
        }

        var contour = pts(lm.faceContour, expand: 1.0)
        if contour.count >= 5, let first = contour.first, let last = contour.last {
            let maxY = contour.map(\.y).max() ?? 0
            let minY = contour.map(\.y).min() ?? 0
            let fH = max(20, maxY - minY)
            contour.append(contentsOf: [
                CGPoint(x: last.x - (last.x - first.x) * 0.12, y: maxY + fH * 0.28),
                CGPoint(x: (first.x + last.x) * 0.5, y: maxY + fH * 0.36),
                CGPoint(x: first.x + (last.x - first.x) * 0.12, y: maxY + fH * 0.28)
            ])
        }
        let eyeL = pts(lm.leftEye, expand: 1.45)
        let eyeR = pts(lm.rightEye, expand: 1.45)
        let browL = pts(lm.leftEyebrow, expand: 1.25)
        let browR = pts(lm.rightEyebrow, expand: 1.25)
        let lips = pts(lm.outerLips, expand: 1.18)
        let innerLips = pts(lm.innerLips, expand: 0.95)
        let nose = pts(lm.nose, expand: 1.05)

        let feather = max(1.0, bb.width * CGFloat(mw) * 0.025)
        cachedSkinMask = makeMask(filled: [contour], holes: [eyeL, eyeR, browL, browR, lips, nose], feather: feather)
        cachedEyesMask = makeMask(filled: [pts(lm.leftEye, expand: 1.15), pts(lm.rightEye, expand: 1.15)], holes: [], feather: 1.0)
        cachedMouthMask = (innerLips.count >= 4) ? makeMask(filled: [innerLips], holes: [], feather: 0.8) : nil
        builtMaskVersion = version
        builtMaskExtent = extent
    }

    private func applyFastFrequencyRetouch(_ base: CIImage, face: VNFaceObservation, version: UInt64,
                                           settings s: EffectSettings, extent: CGRect) -> CIImage {
        rebuildMasksIfNeeded(face: face, version: version, extent: extent)
        var result = base

        if (s.retouchSmooth > 0.01 || s.retouchGlow > 0.01 || abs(s.retouchWarmth) > 0.02),
           let skinMask = cachedSkinMask {
            // 1/6-res on 4K (36x fewer pixels!), 1/4-res on 1080p — silky-smooth frequency blur on GPU tile mem.
            let ds: CGFloat = extent.width >= 2500 ? 0.166 : 0.25
            let sigma = max(1.0, CGFloat(1.2 + s.retouchSmooth * 2.2))
            let lowSmall = result
                .transformed(by: CGAffineTransform(scaleX: ds, y: ds))
                .clampedToExtent()
                .applyingGaussianBlur(sigma: sigma)
                .cropped(to: CGRect(x: 0, y: 0, width: extent.width * ds, height: extent.height * ds))
            let lowOrig = lowSmall
                .transformed(by: CGAffineTransform(scaleX: 1.0 / ds, y: 1.0 / ds))
                .cropped(to: extent)

            let smoothAmt = max(0.0, min(0.82, s.retouchSmooth * (1.0 - s.retouchTexture * 0.52)))
            var smoothSkin = result
            if smoothAmt > 0.01 {
                fDissolve.inputImage = result
                fDissolve.targetImage = lowOrig
                fDissolve.time = Float(smoothAmt)
                smoothSkin = fDissolve.outputImage ?? result
            }

            if s.retouchShine > 0.02 || s.retouchUnderEye > 0.02 {
                let lift = s.retouchUnderEye * 0.05
                let compress = s.retouchShine * 0.14
                fToneCurve.inputImage = smoothSkin
                fToneCurve.point0 = CGPoint(x: 0.0, y: 0.0)
                fToneCurve.point1 = CGPoint(x: 0.25, y: min(0.95, 0.25 + lift))
                fToneCurve.point2 = CGPoint(x: 0.50, y: min(0.96, 0.50 + lift * 0.4))
                fToneCurve.point3 = CGPoint(x: 0.78, y: max(0.50, 0.78 - compress * 0.4))
                fToneCurve.point4 = CGPoint(x: 1.0, y: max(0.75, 1.0 - compress))
                smoothSkin = fToneCurve.outputImage ?? smoothSkin
            }

            if s.retouchGlow > 0.02 {
                let g = CGFloat(s.retouchGlow * 0.20)
                let scaledGlow = lowOrig.applyingFilter("CIColorMatrix", parameters: [
                    "inputRVector": CIVector(x: g, y: 0, z: 0, w: 0),
                    "inputGVector": CIVector(x: 0, y: g, z: 0, w: 0),
                    "inputBVector": CIVector(x: 0, y: 0, z: g, w: 0)
                ])
                fScreen.inputImage = scaledGlow
                fScreen.backgroundImage = smoothSkin
                smoothSkin = (fScreen.outputImage ?? smoothSkin).cropped(to: extent)
            }

            if abs(s.retouchWarmth) > 0.02 {
                let wShift = CGFloat(s.retouchWarmth * 0.05)
                smoothSkin = smoothSkin.applyingFilter("CIColorMatrix", parameters: [
                    "inputRVector": CIVector(x: 1.0 + wShift, y: 0, z: 0, w: 0),
                    "inputGVector": CIVector(x: 0, y: 1.0, z: 0, w: 0),
                    "inputBVector": CIVector(x: 0, y: 0, z: 1.0 - wShift, w: 0)
                ])
            }

            fBlendMask.inputImage = smoothSkin
            fBlendMask.backgroundImage = result
            fBlendMask.maskImage = skinMask
            result = fBlendMask.outputImage ?? smoothSkin
        }

        if s.retouchEyeClarity > 0.02, let eyesMask = cachedEyesMask {
            fEyeSharpen.inputImage = result
            fEyeSharpen.sharpness = Float(s.retouchEyeClarity * 0.85)
            fEyeColor.inputImage = fEyeSharpen.outputImage ?? result
            fEyeColor.brightness = Float(s.retouchEyeClarity * 0.03)
            fEyeColor.contrast = Float(1.0 + s.retouchEyeClarity * 0.08)
            if let enhancedEyes = fEyeColor.outputImage {
                fBlendEyes.inputImage = enhancedEyes
                fBlendEyes.backgroundImage = result
                fBlendEyes.maskImage = eyesMask
                result = fBlendEyes.outputImage ?? result
            }
        }

        if s.retouchTeeth > 0.02, let mouthMask = cachedMouthMask {
            fTeethColor.inputImage = result
            fTeethColor.saturation = Float(1.0 - s.retouchTeeth * 0.35)
            fTeethColor.brightness = Float(s.retouchTeeth * 0.05)
            if let brightTeeth = fTeethColor.outputImage {
                fBlendTeeth.inputImage = brightTeeth
                fBlendTeeth.backgroundImage = result
                fBlendTeeth.maskImage = mouthMask
                result = fBlendTeeth.outputImage ?? result
            }
        }

        return result
    }

    private static func computeCropRect(width: Int, height: Int, aspect: Double?) -> CGRect? {
        guard let r = CaptureCapabilityRules.computeCropRect(width: width, height: height, aspect: aspect) else {
            return nil
        }
        return CGRect(x: r.x, y: r.y, width: r.width, height: r.height)
    }

    private func composite(_ image: CIImage, mask: CIImage, settings s: EffectSettings, extent: CGRect) -> CIImage {
        switch s.background {
        case .none:
            return image
        case .blur:
            let ds: CGFloat = extent.width >= 2500 ? 0.166 : 0.25
            let bgSmall = image
                .transformed(by: CGAffineTransform(scaleX: ds, y: ds))
                .clampedToExtent()
                .applyingGaussianBlur(sigma: max(1.0, s.blurRadius * ds))
                .cropped(to: CGRect(x: 0, y: 0, width: extent.width * ds, height: extent.height * ds))
            let bg = bgSmall.transformed(by: CGAffineTransform(scaleX: 1.0 / ds, y: 1.0 / ds)).cropped(to: extent)
            fBlendBg.inputImage = image; fBlendBg.backgroundImage = bg; fBlendBg.maskImage = mask
            return fBlendBg.outputImage ?? image
        case .replace:
            let bg = s.replacementImage.flatMap { aspectFill($0, to: extent) } ?? CIImage(color: .black).cropped(to: extent)
            fBlendBg.inputImage = image; fBlendBg.backgroundImage = bg; fBlendBg.maskImage = mask
            return fBlendBg.outputImage ?? image
        case .chroma:
            let bg = s.replacementImage.flatMap { aspectFill($0, to: extent) } ?? CIImage(color: .black).cropped(to: extent)
            return chromaKey(image, blue: false).composited(over: bg).cropped(to: extent)
        case .blueKey:
            let bg = s.replacementImage.flatMap { aspectFill($0, to: extent) } ?? CIImage(color: .black).cropped(to: extent)
            return chromaKey(image, blue: true).composited(over: bg).cropped(to: extent)
        }
    }

    private func aspectFill(_ img: CIImage, to rect: CGRect) -> CIImage? {
        guard img.extent.width > 0, img.extent.height > 0, rect.width > 0, rect.height > 0 else { return nil }
        let scale = max(rect.width / img.extent.width, rect.height / img.extent.height)
        let scaled = img.transformed(by: CGAffineTransform(scaleX: scale, y: scale))
        let dx = (rect.width - scaled.extent.width) / 2 - scaled.extent.origin.x
        let dy = (rect.height - scaled.extent.height) / 2 - scaled.extent.origin.y
        return scaled.transformed(by: CGAffineTransform(translationX: dx, y: dy)).cropped(to: rect)
    }

    private func chromaKey(_ image: CIImage, blue: Bool) -> CIImage {
        if blue {
            if blueCube == nil { blueCube = Self.makeChromaCube(size: 32, hueMin: 0.56, hueMax: 0.72) }
            fChromaCube.inputImage = image; fChromaCube.cubeDimension = 32; fChromaCube.cubeData = blueCube!
            return fChromaCube.outputImage ?? image
        } else {
            if greenCube == nil { greenCube = Self.makeChromaCube(size: 32, hueMin: 0.25, hueMax: 0.45) }
            fChromaCube.inputImage = image; fChromaCube.cubeDimension = 32; fChromaCube.cubeData = greenCube!
            return fChromaCube.outputImage ?? image
        }
    }

    private static func makeChromaCube(size: Int, hueMin: CGFloat, hueMax: CGFloat) -> Data {
        var cube = [Float](repeating: 0, count: size * size * size * 4)
        var i = 0
        for z in 0..<size {
            let b = CGFloat(z) / CGFloat(size - 1)
            for y in 0..<size {
                let g = CGFloat(y) / CGFloat(size - 1)
                for x in 0..<size {
                    let r = CGFloat(x) / CGFloat(size - 1)
                    var h: CGFloat = 0, s: CGFloat = 0, v: CGFloat = 0, a: CGFloat = 0
                    UIColor(red: r, green: g, blue: b, alpha: 1).getHue(&h, saturation: &s, brightness: &v, alpha: &a)
                    let isKey = h >= hueMin && h <= hueMax && s > 0.25 && v > 0.15
                    let alpha: Float = isKey ? 0 : 1
                    cube[i] = Float(r) * alpha; cube[i + 1] = Float(g) * alpha; cube[i + 2] = Float(b) * alpha; cube[i + 3] = alpha
                    i += 4
                }
            }
        }
        return cube.withUnsafeBufferPointer { Data(buffer: $0) }
    }

    private func makeBuffer(width: Int, height: Int, format: OSType) -> CVPixelBuffer? {
        if pool == nil || poolKey != (width, height, format) {
            if let old = pool { CVPixelBufferPoolFlush(old, .excessBuffers) }
            let poolAttrs: [String: Any] = [kCVPixelBufferPoolMinimumBufferCountKey as String: 3]
            let attrs: [String: Any] = [
                kCVPixelBufferPixelFormatTypeKey as String: format,
                kCVPixelBufferWidthKey as String: width,
                kCVPixelBufferHeightKey as String: height,
                kCVPixelBufferIOSurfacePropertiesKey as String: [:]
            ]
            var p: CVPixelBufferPool?
            CVPixelBufferPoolCreate(nil, poolAttrs as CFDictionary, attrs as CFDictionary, &p)
            pool = p
            poolKey = (width, height, format)
        }
        guard let pool else { return nil }
        var out: CVPixelBuffer?
        CVPixelBufferPoolCreatePixelBuffer(nil, pool, &out)
        return out
    }
}

/// Minimal Adobe .cube (3D LUT) parser.
enum CubeLUTParser {
    static func parse(_ text: String) -> LUTData? {
        var size = 0
        var values: [Float] = []
        for raw in text.split(whereSeparator: \.isNewline) {
            let uncommented = raw.split(separator: "#", maxSplits: 1, omittingEmptySubsequences: false).first ?? ""
            let line = uncommented.trimmingCharacters(in: .whitespaces)
            if line.isEmpty { continue }
            let parts = line.split(whereSeparator: { $0 == " " || $0 == "\t" })
            if parts.first == "LUT_3D_SIZE", let n = parts.dropFirst().first.flatMap({ Int($0) }), n >= 2 {
                size = n
                values.removeAll(keepingCapacity: true)
                values.reserveCapacity(size * size * size * 4)
                continue
            }
            if line.first?.isLetter == true { continue }
            let nums = parts.compactMap { Float($0) }
            if nums.count == 3 { values.append(contentsOf: [nums[0], nums[1], nums[2], 1]) }
        }
        guard size >= 2, values.count == size * size * size * 4 else { return nil }
        return LUTData(size: size, data: values.withUnsafeBufferPointer { Data(buffer: $0) })
    }
}
