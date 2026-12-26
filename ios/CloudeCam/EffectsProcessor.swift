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
    var toneMapToRec709 = false      // converts HDR / HLG / Apple Log / Log 2 -> Rec.709 right on phone
    var activeProfile: ColorProfile = .srgb

    // Pro Frequency-Separation Face Retouching + Photographic-Style skin controls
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

/// Blazing-fast GPU Metal CoreImage pipeline tuned for zero color shifts and smooth 4K60:
/// - Operates in native gamma/log code space (`NSNull()` working color space) so HLG BT.2020,
///   Apple Log, Log 2, and Standard HDR NEVER get mis-converted to extended-linear P3 (fixes the
///   red/magenta blowout when Retouch + HLG BT.2020 run simultaneously!).
/// - Clears recycled CVPixelBuffer pool attachments and sets exact output matrix/primaries BEFORE
///   `context.render(..., to: dst, bounds: ..., colorSpace: nil)` so metadata matches encoded pixels 100%.
/// - Explicit HDR/HLG/Log -> Rec.709 conversion uses cached 3D ColorCube LUTs built from the exact
///   official Apple Log White Paper + BT.2100 HLG math (matching Windows `color_convert.h`).
/// - Vision runs on a tiny standalone 320px CGImage copy so live camera CVPixelBuffers are released
///   immediately (zero buffer-pool starvation / zero latency creep on mode switches).
final class EffectsProcessor {
    private let context: CIContext
    private let visionQueue = DispatchQueue(label: "cloudecam.vision", qos: .userInitiated)
    private let visionLock = NSLock()
    private var visionBusy = false
    private var segBusy = false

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
    private var lastVisionTs: CFTimeInterval = 0
    private var lastSegTs: CFTimeInterval = 0

    private var pool: CVPixelBufferPool?
    private var poolKey = (0, 0, OSType(0))
    private var greenCube: Data?
    private var blueCube: Data?
    private var toneMapCubes: [ColorProfile: Data] = [:]

    var settings = EffectSettings()
    private let settingsLock = NSLock()

    init() {
        let mtl = MTLCreateSystemDefaultDevice()
        // Native-domain color management disabled (NSNull): input YCbCr->RGB stays in exact [0..1]
        // transfer space (HLG stays HLG, Apple Log stays Apple Log, sRGB stays sRGB) and renders back
        // identically without red shift, negative G/B explosion, or hidden linear-P3 conversions.
        let opts: [CIContextOption: Any] = [
            .cacheIntermediates: false,
            .workingColorSpace: NSNull(),
            .outputColorSpace: NSNull(),
            .priorityRequestLow: false
        ]
        if let mtl {
            context = CIContext(mtlDevice: mtl, options: opts)
        } else {
            context = CIContext(options: opts)
        }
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

    func resetTransientState() {
        clearCachesIfNeeded()
        if let p = pool { CVPixelBufferPoolFlush(p, .excessBuffers) }
    }

    func process(_ input: CVPixelBuffer, fps: Int) -> CVPixelBuffer {
        let s = snapshot()
        let inW = CVPixelBufferGetWidth(input), inH = CVPixelBufferGetHeight(input)
        let cropRect = Self.computeCropRect(width: inW, height: inH, aspect: s.softwareCropAspect)
        let needsCrop = cropRect != nil

        let allowEffects = !s.lowestLatency && !s.rawPassthrough
        let doToneMap = allowEffects && s.toneMapToRec709 && CaptureCapabilityRules.needsRec709Conversion(s.activeProfile)
        let needsGrade = allowEffects && (s.lut != nil || doToneMap || s.brightness != 0 || s.saturation != 1 || s.contrast != 1 || s.sharpness > 0 || s.vignette > 0 || abs(s.temperatureOffset) > 0.01)
        let needsBg = allowEffects && s.background != .none
        let needsRetouch = allowEffects && s.retouchEnabled

        if !needsBg && !needsGrade && !needsRetouch && !needsCrop {
            clearCachesIfNeeded()
            return input
        }

        let now = CACurrentMediaTime()
        let rawOpts: [CIImageOption: Any] = [.colorSpace: NSNull()]
        var image = CIImage(cvPixelBuffer: input, options: rawOpts)
        let extent = image.extent

        // 1. Background segmentation (copies a tiny standalone 320px image for async Vision!)
        if needsBg {
            let minSegInterval = fps >= 50 ? 0.066 : 0.045
            if now - lastSegTs >= minSegInterval {
                schedulePersonSegmentation(on: image, now: now)
            }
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

        // 2. Pro Retouch (safe strictly in [0..1] native space — ZERO red shift on HLG/Log!)
        if needsRetouch {
            let minFaceInterval = (inW >= 3000 || fps >= 50) ? 0.085 : 0.05
            if now - lastVisionTs >= minFaceInterval {
                scheduleFaceDetection(on: image, now: now)
            }
            visionLock.lock()
            let face = cachedFace
            let fVer = cachedFaceVersion
            visionLock.unlock()
            if let face {
                image = applyFastFrequencyRetouch(image, face: face, version: fVer, settings: s, extent: extent)
            }
        }

        // 3. Optional HDR / HLG / Apple Log / Log 2 -> Rec.709 (official curves via cached 3D LUT)
        if doToneMap {
            image = applyRec709ToneMap(image, profile: s.activeProfile)
        }

        // 4. Optional .cube 3D LUT + grading
        if allowEffects, let lut = s.lut {
            let f = CIFilter.colorCube()
            f.inputImage = image
            f.cubeDimension = Float(lut.size)
            f.cubeData = lut.data
            if let graded = f.outputImage {
                image = s.lutIntensity >= 0.99 ? graded : blend(image, graded, amount: s.lutIntensity)
            }
        }
        if allowEffects && (s.brightness != 0 || s.saturation != 1 || s.contrast != 1) {
            let c = CIFilter.colorControls()
            c.inputImage = image
            c.brightness = Float(s.brightness)
            c.saturation = Float(s.saturation)
            c.contrast = Float(s.contrast)
            image = clamp01(c.outputImage ?? image)
        }
        if allowEffects && abs(s.temperatureOffset) > 0.01 {
            let tt = CIFilter.temperatureAndTint()
            tt.inputImage = image
            tt.neutral = CIVector(x: 6500, y: 0)
            tt.targetNeutral = CIVector(x: CGFloat(6500 + s.temperatureOffset * 1500), y: 0)
            image = clamp01(tt.outputImage ?? image)
        }
        if allowEffects && s.sharpness > 0 {
            let sh = CIFilter.sharpenLuminance()
            sh.inputImage = image
            sh.sharpness = Float(s.sharpness)
            image = clamp01(sh.outputImage ?? image)
        }
        if allowEffects && s.vignette > 0 {
            let vg = CIFilter.vignette()
            vg.inputImage = image
            vg.intensity = Float(s.vignette)
            vg.radius = 1.6
            image = clamp01(vg.outputImage ?? image)
        }

        // 5. Software center-crop (guarantees Wide 16:9 / Tall 9:16 / 1:1 / 4:3 / 3:4 on Cinematic & rear!)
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

        // Clear any stale attachments from recycled pool buffers BEFORE setting target attachments & rendering!
        CVBufferRemoveAllAttachments(dst)
        if !doToneMap {
            CVBufferPropagateAttachments(input, dst)
        } else {
            CVBufferSetAttachment(dst, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_709_2, .shouldPropagate)
            CVBufferSetAttachment(dst, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_ITU_R_709_2, .shouldPropagate)
            CVBufferSetAttachment(dst, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_709_2, .shouldPropagate)
        }

        let bounds = CGRect(x: 0, y: 0, width: outW, height: outH)
        context.render(clamp01(image).cropped(to: bounds), to: dst, bounds: bounds, colorSpace: nil)
        return dst
    }

    private func clamp01(_ img: CIImage) -> CIImage {
        let f = CIFilter.colorClamp()
        f.inputImage = img
        f.minComponents = CIVector(x: 0, y: 0, z: 0, w: 0)
        f.maxComponents = CIVector(x: 1, y: 1, z: 1, w: 1)
        return f.outputImage ?? img
    }

    private func clearCachesIfNeeded() {
        visionLock.lock()
        cachedMask = nil; cachedFace = nil
        cachedSkinMask = nil; cachedEyesMask = nil; cachedMouthMask = nil
        visionLock.unlock()
    }

    // MARK: Async Vision on tiny standalone CGImage copies (never retains live camera CVPixelBuffer!)

    private func makeVisionCGImage(from image: CIImage, maxDim: CGFloat = 320) -> CGImage? {
        let ext = image.extent
        guard ext.width > 4, ext.height > 4 else { return nil }
        let sc = min(1.0, maxDim / max(ext.width, ext.height))
        let small = image.transformed(by: CGAffineTransform(scaleX: sc, y: sc))
        let sExt = CGRect(x: 0, y: 0, width: max(16, (ext.width * sc).rounded()), height: max(16, (ext.height * sc).rounded()))
        return context.createCGImage(clamp01(small), from: sExt)
    }

    private func scheduleFaceDetection(on image: CIImage, now: CFTimeInterval) {
        visionLock.lock()
        if visionBusy { visionLock.unlock(); return }
        visionBusy = true
        lastVisionTs = now
        visionLock.unlock()

        guard let cg = makeVisionCGImage(from: image, maxDim: 384) else {
            visionLock.lock(); visionBusy = false; visionLock.unlock()
            return
        }
        visionQueue.async { [weak self] in
            guard let self else { return }
            var found: VNFaceObservation?
            do {
                try self.seqHandler.perform([self.faceRequest], on: cg)
                found = self.faceRequest.results?.first
            } catch {}
            self.visionLock.lock()
            if let found {
                self.cachedFace = found
                self.cachedFaceVersion &+= 1
            }
            self.visionBusy = false
            self.visionLock.unlock()
        }
    }

    private func schedulePersonSegmentation(on image: CIImage, now: CFTimeInterval) {
        visionLock.lock()
        if segBusy { visionLock.unlock(); return }
        segBusy = true
        lastSegTs = now
        visionLock.unlock()

        guard let cg = makeVisionCGImage(from: image, maxDim: 320) else {
            visionLock.lock(); segBusy = false; visionLock.unlock()
            return
        }
        visionQueue.async { [weak self] in
            guard let self else { return }
            var maskImg: CIImage?
            var ext: CGRect = .zero
            do {
                try self.segHandler.perform([self.segRequest], on: cg)
                if let m = self.segRequest.results?.first?.pixelBuffer {
                    let ci = CIImage(cvPixelBuffer: m, options: [.colorSpace: NSNull()])
                    if ci.extent.width > 0 && ci.extent.height > 0 {
                        maskImg = ci.clampedToExtent().applyingGaussianBlur(sigma: 1.5).cropped(to: ci.extent)
                        ext = ci.extent
                    }
                }
            } catch {}
            self.visionLock.lock()
            if let maskImg {
                self.cachedMask = maskImg
                self.cachedMaskExtent = ext
            }
            self.segBusy = false
            self.visionLock.unlock()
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
        let f = CIFilter.colorCube()
        f.inputImage = clamp01(image)
        f.cubeDimension = 32
        f.cubeData = cube
        return clamp01(f.outputImage ?? image)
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

    // MARK: Fast 4K60 Frequency-Separation Retouch (strictly clamped [0..1]!)

    private func rebuildMasksIfNeeded(face: VNFaceObservation, version: UInt64, extent: CGRect) {
        if builtMaskVersion == version && builtMaskExtent == extent && cachedSkinMask != nil { return }
        guard let lm = face.landmarks else { return }
        let bb = face.boundingBox
        let w = extent.width, h = extent.height

        let mw = 256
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

        let feather = max(1.2, bb.width * CGFloat(mw) * 0.025)
        cachedSkinMask = makeMask(filled: [contour], holes: [eyeL, eyeR, browL, browR, lips, nose], feather: feather)
        cachedEyesMask = makeMask(filled: [pts(lm.leftEye, expand: 1.15), pts(lm.rightEye, expand: 1.15)], holes: [], feather: 1.0)
        cachedMouthMask = (innerLips.count >= 4) ? makeMask(filled: [innerLips], holes: [], feather: 0.8) : nil
        builtMaskVersion = version
        builtMaskExtent = extent
    }

    private func applyFastFrequencyRetouch(_ base: CIImage, face: VNFaceObservation, version: UInt64,
                                           settings s: EffectSettings, extent: CGRect) -> CIImage {
        rebuildMasksIfNeeded(face: face, version: version, extent: extent)
        var result = clamp01(base)

        if (s.retouchSmooth > 0.01 || s.retouchGlow > 0.01 || abs(s.retouchWarmth) > 0.02),
           let skinMask = cachedSkinMask {
            let ds: CGFloat = extent.width >= 2500 ? 0.25 : 0.5
            let sigma = max(1.2, CGFloat(1.4 + s.retouchSmooth * 2.6))
            let lowSmall = result
                .transformed(by: CGAffineTransform(scaleX: ds, y: ds))
                .clampedToExtent()
                .applyingGaussianBlur(sigma: sigma)
                .cropped(to: CGRect(x: 0, y: 0, width: extent.width * ds, height: extent.height * ds))
            let lowOrig = clamp01(lowSmall
                .transformed(by: CGAffineTransform(scaleX: 1.0 / ds, y: 1.0 / ds))
                .cropped(to: extent))

            let smoothAmt = max(0.0, min(0.82, s.retouchSmooth * (1.0 - s.retouchTexture * 0.52)))
            var smoothSkin = (smoothAmt > 0.01) ? blend(result, lowOrig, amount: smoothAmt) : result

            // Gentle oil/shine control + under-eye lift via safe clamped colorControls/toneCurve (no red shift!)
            if s.retouchShine > 0.02 || s.retouchUnderEye > 0.02 {
                let lift = s.retouchUnderEye * 0.05
                let compress = s.retouchShine * 0.14
                let tc = CIFilter.toneCurve()
                tc.inputImage = smoothSkin
                tc.point0 = CGPoint(x: 0.0, y: 0.0)
                tc.point1 = CGPoint(x: 0.25, y: min(0.95, 0.25 + lift))
                tc.point2 = CGPoint(x: 0.50, y: min(0.96, 0.50 + lift * 0.4))
                tc.point3 = CGPoint(x: 0.78, y: max(0.50, 0.78 - compress * 0.4))
                tc.point4 = CGPoint(x: 1.0, y: max(0.75, 1.0 - compress))
                if let out = tc.outputImage { smoothSkin = clamp01(out) }
            }

            // Balanced soft-skin diffusion (equal RGB tint — never skews red/magenta!)
            if s.retouchGlow > 0.02 {
                let g = CGFloat(s.retouchGlow * 0.20)
                let scaledGlow = lowOrig.applyingFilter("CIColorMatrix", parameters: [
                    "inputRVector": CIVector(x: g, y: 0, z: 0, w: 0),
                    "inputGVector": CIVector(x: 0, y: g, z: 0, w: 0),
                    "inputBVector": CIVector(x: 0, y: 0, z: g, w: 0)
                ])
                let bloom = CIFilter.screenBlendMode()
                bloom.inputImage = clamp01(scaledGlow)
                bloom.backgroundImage = smoothSkin
                if let out = bloom.outputImage { smoothSkin = clamp01(out.cropped(to: extent)) }
            }

            // Gentle skin-protected warmth via direct RGB gain (predictable across SDR/HDR/HLG/Log!)
            if abs(s.retouchWarmth) > 0.02 {
                let wShift = CGFloat(s.retouchWarmth * 0.05)
                let warm = smoothSkin.applyingFilter("CIColorMatrix", parameters: [
                    "inputRVector": CIVector(x: 1.0 + wShift, y: 0, z: 0, w: 0),
                    "inputGVector": CIVector(x: 0, y: 1.0, z: 0, w: 0),
                    "inputBVector": CIVector(x: 0, y: 0, z: 1.0 - wShift, w: 0)
                ])
                smoothSkin = clamp01(warm)
            }

            result = clamp01(blendWithMask(foreground: smoothSkin, background: result, mask: skinMask))
        }

        if s.retouchEyeClarity > 0.02, let eyesMask = cachedEyesMask {
            let sh = CIFilter.sharpenLuminance()
            sh.inputImage = result
            sh.sharpness = Float(s.retouchEyeClarity * 0.85)
            let cc = CIFilter.colorControls()
            cc.inputImage = sh.outputImage ?? result
            cc.brightness = Float(s.retouchEyeClarity * 0.03)
            cc.contrast = Float(1.0 + s.retouchEyeClarity * 0.08)
            if let enhancedEyes = cc.outputImage {
                result = clamp01(blendWithMask(foreground: clamp01(enhancedEyes), background: result, mask: eyesMask))
            }
        }

        if s.retouchTeeth > 0.02, let mouthMask = cachedMouthMask {
            let cc = CIFilter.colorControls()
            cc.inputImage = result
            cc.saturation = Float(1.0 - s.retouchTeeth * 0.35)
            cc.brightness = Float(s.retouchTeeth * 0.05)
            if let brightTeeth = cc.outputImage {
                result = clamp01(blendWithMask(foreground: clamp01(brightTeeth), background: result, mask: mouthMask))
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
            let ds: CGFloat = extent.width >= 2500 ? 0.25 : 0.5
            let bgSmall = image
                .transformed(by: CGAffineTransform(scaleX: ds, y: ds))
                .clampedToExtent()
                .applyingGaussianBlur(sigma: max(1.0, s.blurRadius * ds))
                .cropped(to: CGRect(x: 0, y: 0, width: extent.width * ds, height: extent.height * ds))
            let bg = bgSmall.transformed(by: CGAffineTransform(scaleX: 1.0 / ds, y: 1.0 / ds)).cropped(to: extent)
            return clamp01(blendWithMask(foreground: image, background: bg, mask: mask))
        case .replace:
            let bg = s.replacementImage.flatMap { aspectFill($0, to: extent) } ?? CIImage(color: .black).cropped(to: extent)
            return clamp01(blendWithMask(foreground: image, background: bg, mask: mask))
        case .chroma:
            let bg = s.replacementImage.flatMap { aspectFill($0, to: extent) } ?? CIImage(color: .black).cropped(to: extent)
            return clamp01(chromaKey(image, blue: false).composited(over: bg).cropped(to: extent))
        case .blueKey:
            let bg = s.replacementImage.flatMap { aspectFill($0, to: extent) } ?? CIImage(color: .black).cropped(to: extent)
            return clamp01(chromaKey(image, blue: true).composited(over: bg).cropped(to: extent))
        }
    }

    private func blendWithMask(foreground: CIImage, background: CIImage, mask: CIImage) -> CIImage {
        let f = CIFilter.blendWithMask()
        f.inputImage = foreground; f.backgroundImage = background; f.maskImage = mask
        return f.outputImage ?? foreground
    }

    private func blend(_ a: CIImage, _ b: CIImage, amount: Double) -> CIImage {
        let d = CIFilter.dissolveTransition()
        d.inputImage = a; d.targetImage = b; d.time = Float(amount)
        return d.outputImage ?? b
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
            let f = CIFilter.colorCube()
            f.inputImage = image; f.cubeDimension = 32; f.cubeData = blueCube!
            return f.outputImage ?? image
        } else {
            if greenCube == nil { greenCube = Self.makeChromaCube(size: 32, hueMin: 0.25, hueMax: 0.45) }
            let f = CIFilter.colorCube()
            f.inputImage = image; f.cubeDimension = 32; f.cubeData = greenCube!
            return f.outputImage ?? image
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
            let poolAttrs: [String: Any] = [kCVPixelBufferPoolMinimumBufferCountKey as String: 4]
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
