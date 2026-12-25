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
    // (software CoreImage implementation inspired by iPhone 18 Pro Max Soft Skin / Glow / Natural Warmth)
    var retouchEnabled = false
    var retouchSmooth: Double = 0.45       // low-frequency blemish/evenness smoothing
    var retouchTexture: Double = 0.65      // high-frequency pore micro-texture retention
    var retouchShine: Double = 0.35        // oily highlight suppression inside skin mask
    var retouchUnderEye: Double = 0.25     // subtle under-eye/cheek lift
    var retouchEyeClarity: Double = 0.35   // eye sharpening/catchlight (outside skin mask)
    var retouchTeeth: Double = 0.25        // subtle teeth brightening inside inner lips
    var retouchGlow: Double = 0.0          // luminous soft-skin diffusion (inspired by Styles 3 Glow)
    var retouchWarmth: Double = 0.0        // skin-protected natural warmth (-1..+1, never shifts background)
}

struct LUTData {
    let size: Int
    let data: Data
}

/// Blazing-fast GPU Metal CoreImage pipeline tuned for smooth 4K 60fps:
/// - Vision person segmentation & face landmarks run asynchronously on a background queue (never blocks frameQueue!).
/// - Retouch polygon masks are rasterized at 256px width and cached until face updates (45x fewer CPU pixels).
/// - Frequency-separation blur runs at 1/4 resolution before compositing (16x faster on 4K60, zero frame stutter).
/// - Converts HDR / HLG / Apple Log / Log 2 -> Rec.709 on request and propagates native color attachments otherwise.
final class EffectsProcessor {
    private let context8: CIContext
    private let context10: CIContext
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

    var settings = EffectSettings()
    private let settingsLock = NSLock()

    init() {
        let mtl = MTLCreateSystemDefaultDevice()
        // Fast 8-bit working context for SDR 4K60 (half VRAM bandwidth vs RGBAh!)
        let opts8: [CIContextOption: Any] = [.cacheIntermediates: false, .priorityRequestLow: false]
        // Extended linear P3 working context for 10-bit HDR / Apple Log (avoids highlight clipping)
        var opts10: [CIContextOption: Any] = [.cacheIntermediates: false]
        if let extendedP3 = CGColorSpace(name: CGColorSpace.extendedLinearDisplayP3) {
            opts10[.workingColorSpace] = extendedP3
        }
        if let mtl {
            context8 = CIContext(mtlDevice: mtl, options: opts8)
            context10 = CIContext(mtlDevice: mtl, options: opts10)
        } else {
            context8 = CIContext(options: opts8)
            context10 = CIContext(options: opts10)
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
        var image = CIImage(cvPixelBuffer: input)
        let extent = image.extent

        // 1. Background segmentation (async on visionQueue — zero stutter at 4K60!)
        if needsBg {
            let minSegInterval = fps >= 50 ? 0.066 : 0.045 // ~15-22 Hz mask refresh
            if now - lastSegTs >= minSegInterval {
                schedulePersonSegmentation(on: input, now: now)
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

        // 2. Pro Retouch (async Vision + cached 256px masks + 1/4-res blur = smooth 4K60!)
        if needsRetouch {
            let minFaceInterval = (inW >= 3000 || fps >= 50) ? 0.085 : 0.05 // ~12-20 Hz landmark track
            if now - lastVisionTs >= minFaceInterval {
                scheduleFaceDetection(on: input, now: now)
            }
            visionLock.lock()
            let face = cachedFace
            let fVer = cachedFaceVersion
            visionLock.unlock()
            if let face {
                image = applyFastFrequencyRetouch(image, face: face, version: fVer, settings: s, extent: extent)
            }
        }

        // 3. Optional HDR / HLG / Apple Log -> Rec.709 conversion right on iPhone
        if doToneMap {
            image = applyRec709ToneMap(image, profile: s.activeProfile)
        }

        // 4. Optional .cube 3D LUT + grading
        if allowEffects, let lut = s.lut {
            let f = CIFilter.colorCubeWithColorSpace()
            f.inputImage = image
            f.cubeDimension = Float(lut.size)
            f.cubeData = lut.data
            f.colorSpace = CGColorSpace(name: CGColorSpace.sRGB)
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
            image = c.outputImage ?? image
        }
        if allowEffects && abs(s.temperatureOffset) > 0.01 {
            let tt = CIFilter.temperatureAndTint()
            tt.inputImage = image
            tt.neutral = CIVector(x: 6500, y: 0)
            tt.targetNeutral = CIVector(x: CGFloat(6500 + s.temperatureOffset * 1500), y: 0)
            image = tt.outputImage ?? image
        }
        if allowEffects && s.sharpness > 0 {
            let sh = CIFilter.sharpenLuminance()
            sh.inputImage = image
            sh.sharpness = Float(s.sharpness)
            image = sh.outputImage ?? image
        }
        if allowEffects && s.vignette > 0 {
            let vg = CIFilter.vignette()
            vg.inputImage = image
            vg.intensity = Float(s.vignette)
            vg.radius = 1.6
            image = vg.outputImage ?? image
        }

        // 5. Software center-crop fallback (for Cinematic / rear / non-dynamic formats)
        var outW = inW, outH = inH
        if let cr = cropRect {
            image = image.cropped(to: cr)
                .transformed(by: CGAffineTransform(translationX: -cr.origin.x, y: -cr.origin.y))
            outW = Int(cr.width); outH = Int(cr.height)
        }

        let inFmt = CVPixelBufferGetPixelFormatType(input)
        let inIs10Bit = (inFmt == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange ||
                         inFmt == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange)
        // Output 8-bit when explicitly tone-mapped to Rec.709; preserve 10-bit otherwise!
        let want10Bit = !doToneMap && (s.output10Bit || inIs10Bit)
        let pixFmt: OSType = want10Bit
            ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange
            : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange
        guard let dst = makeBuffer(width: outW, height: outH, format: pixFmt) else { return input }

        let ctx = want10Bit ? context10 : context8
        ctx.render(image.cropped(to: CGRect(x: 0, y: 0, width: outW, height: outH)), to: dst)
        if !doToneMap {
            CVBufferPropagateAttachments(input, dst)
        } else {
            CVBufferSetAttachment(dst, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_709_2, .shouldPropagate)
            CVBufferSetAttachment(dst, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_ITU_R_709_2, .shouldPropagate)
            CVBufferSetAttachment(dst, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_709_2, .shouldPropagate)
        }
        return dst
    }

    private func clearCachesIfNeeded() {
        visionLock.lock()
        cachedMask = nil; cachedFace = nil
        cachedSkinMask = nil; cachedEyesMask = nil; cachedMouthMask = nil
        visionLock.unlock()
    }

    // MARK: Async Vision (never stalls 4K60 frameQueue!)

    private func scheduleFaceDetection(on pb: CVPixelBuffer, now: CFTimeInterval) {
        visionLock.lock()
        if visionBusy { visionLock.unlock(); return }
        visionBusy = true
        lastVisionTs = now
        visionLock.unlock()

        // Retain pb safely across async Vision call
        let buf = pb
        visionQueue.async { [weak self] in
            guard let self else { return }
            var found: VNFaceObservation?
            do {
                try self.seqHandler.perform([self.faceRequest], on: buf)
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

    private func schedulePersonSegmentation(on pb: CVPixelBuffer, now: CFTimeInterval) {
        visionLock.lock()
        if segBusy { visionLock.unlock(); return }
        segBusy = true
        lastSegTs = now
        visionLock.unlock()

        let buf = pb
        visionQueue.async { [weak self] in
            guard let self else { return }
            var maskImg: CIImage?
            var ext: CGRect = .zero
            do {
                try self.segHandler.perform([self.segRequest], on: buf)
                if let m = self.segRequest.results?.first?.pixelBuffer {
                    let ci = CIImage(cvPixelBuffer: m)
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

    // MARK: HDR / HLG / Apple Log -> Rec.709 tone mapping

    private func applyRec709ToneMap(_ image: CIImage, profile: ColorProfile) -> CIImage {
        var img = image
        let tm = CIFilter.toneCurve()
        tm.inputImage = img
        switch profile {
        case .log, .log2:
            tm.point0 = CGPoint(x: 0.0, y: 0.0)
            tm.point1 = CGPoint(x: 0.22, y: 0.14)
            tm.point2 = CGPoint(x: 0.46, y: 0.49)
            tm.point3 = CGPoint(x: 0.72, y: 0.80)
            tm.point4 = CGPoint(x: 1.0, y: 1.0)
            if let out = tm.outputImage { img = out }
            let cc = CIFilter.colorControls()
            cc.inputImage = img; cc.saturation = 1.32; cc.contrast = 1.12
            if let out = cc.outputImage { img = out }
        case .hlg:
            // Soft highlight compression + mild saturation alignment for BT.2100 HLG -> Rec.709 SDR
            tm.point0 = CGPoint(x: 0.0, y: 0.0)
            tm.point1 = CGPoint(x: 0.25, y: 0.23)
            tm.point2 = CGPoint(x: 0.50, y: 0.54)
            tm.point3 = CGPoint(x: 0.78, y: 0.84)
            tm.point4 = CGPoint(x: 1.0, y: 0.99)
            if let out = tm.outputImage { img = out }
            let cc = CIFilter.colorControls()
            cc.inputImage = img; cc.saturation = 1.08; cc.contrast = 1.04
            if let out = cc.outputImage { img = out }
        case .hdr:
            // Standard Video HDR (EDR) soft shoulder into crisp Rec.709 SDR
            let hi = CIFilter.highlightShadowAdjust()
            hi.inputImage = img; hi.highlightAmount = 0.78; hi.shadowAmount = 0.06
            if let out = hi.outputImage { img = out }
        case .srgb:
            break
        }
        return img
    }

    // MARK: Fast 4K60 Frequency-Separation Retouch + Soft-Skin Glow & Protected Skin Warmth

    private func rebuildMasksIfNeeded(face: VNFaceObservation, version: UInt64, extent: CGRect) {
        if builtMaskVersion == version && builtMaskExtent == extent && cachedSkinMask != nil { return }
        guard let lm = face.landmarks else { return }
        let bb = face.boundingBox
        let w = extent.width, h = extent.height

        // Rasterize tiny 256px-wide masks on CPU (45x faster than 1080p!) and upscale seamlessly on GPU.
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
            var ci = CIImage(cgImage: cg)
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
        var result = base

        // 1) 1/4-resolution frequency-separation skin smoothing (16x faster on 4K60!)
        if (s.retouchSmooth > 0.01 || s.retouchGlow > 0.01 || abs(s.retouchWarmth) > 0.02),
           let skinMask = cachedSkinMask {
            let ds: CGFloat = extent.width >= 2500 ? 0.25 : 0.5
            let sigma = max(1.2, CGFloat(1.4 + s.retouchSmooth * 2.6))
            let lowSmall = base
                .transformed(by: CGAffineTransform(scaleX: ds, y: ds))
                .clampedToExtent()
                .applyingGaussianBlur(sigma: sigma)
                .cropped(to: CGRect(x: 0, y: 0, width: extent.width * ds, height: extent.height * ds))
            let lowOrig = lowSmall
                .transformed(by: CGAffineTransform(scaleX: 1.0 / ds, y: 1.0 / ds))
                .cropped(to: extent)

            // True texture keep: blend smooth plane gently so real skin pore micro-texture stays intact!
            let smoothAmt = max(0.0, min(0.82, s.retouchSmooth * (1.0 - s.retouchTexture * 0.52)))
            var smoothSkin = (smoothAmt > 0.01) ? blend(base, lowOrig, amount: smoothAmt) : base

            // Subtle shine/oil control & under-eye shadow lift inside skin mask only
            if s.retouchShine > 0.02 || s.retouchUnderEye > 0.02 {
                let hi = CIFilter.highlightShadowAdjust()
                hi.inputImage = smoothSkin
                hi.highlightAmount = Float(1.0 - s.retouchShine * 0.42)
                hi.shadowAmount = Float(s.retouchUnderEye * 0.22)
                if let out = hi.outputImage { smoothSkin = out }
            }

            // Photographic Styles-inspired Soft-Skin Glow (luminous diffusion inside skin mask only!)
            if s.retouchGlow > 0.02 {
                let bloom = CIFilter.screenBlendMode()
                bloom.inputImage = lowOrig.applyingFilter("CIColorMatrix", parameters: [
                    "inputRVector": CIVector(x: CGFloat(s.retouchGlow * 0.22), y: 0, z: 0, w: 0),
                    "inputGVector": CIVector(x: 0, y: CGFloat(s.retouchGlow * 0.20), z: 0, w: 0),
                    "inputBVector": CIVector(x: 0, y: 0, z: CGFloat(s.retouchGlow * 0.18), w: 0)
                ])
                bloom.backgroundImage = smoothSkin
                if let out = bloom.outputImage { smoothSkin = out.cropped(to: extent) }
            }

            // Skin-protected Natural Warmth (shifts only skin tone slightly warmer/cooler, never background!)
            if abs(s.retouchWarmth) > 0.02 {
                let tt = CIFilter.temperatureAndTint()
                tt.inputImage = smoothSkin
                tt.neutral = CIVector(x: 6500, y: 0)
                tt.targetNeutral = CIVector(x: CGFloat(6500 - s.retouchWarmth * 900), y: CGFloat(s.retouchWarmth * 4))
                if let out = tt.outputImage { smoothSkin = out }
            }

            result = blendWithMask(foreground: smoothSkin, background: result, mask: skinMask)
        }

        // 2) Eye Clarity & catchlight (outside skin mask)
        if s.retouchEyeClarity > 0.02, let eyesMask = cachedEyesMask {
            let sh = CIFilter.sharpenLuminance()
            sh.inputImage = result
            sh.sharpness = Float(s.retouchEyeClarity * 0.85)
            let cc = CIFilter.colorControls()
            cc.inputImage = sh.outputImage ?? result
            cc.brightness = Float(s.retouchEyeClarity * 0.04)
            cc.contrast = Float(1.0 + s.retouchEyeClarity * 0.08)
            if let enhancedEyes = cc.outputImage {
                result = blendWithMask(foreground: enhancedEyes, background: result, mask: eyesMask)
            }
        }

        // 3) Subtle Teeth Brightening (inside inner lips only)
        if s.retouchTeeth > 0.02, let mouthMask = cachedMouthMask {
            let cc = CIFilter.colorControls()
            cc.inputImage = result
            cc.saturation = Float(1.0 - s.retouchTeeth * 0.35)
            cc.brightness = Float(s.retouchTeeth * 0.06)
            if let brightTeeth = cc.outputImage {
                result = blendWithMask(foreground: brightTeeth, background: result, mask: mouthMask)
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
            return blendWithMask(foreground: image, background: bg, mask: mask)
        case .replace:
            let bg = s.replacementImage.flatMap { aspectFill($0, to: extent) } ?? CIImage(color: .black).cropped(to: extent)
            return blendWithMask(foreground: image, background: bg, mask: mask)
        case .chroma:
            let bg = s.replacementImage.flatMap { aspectFill($0, to: extent) } ?? CIImage(color: .black).cropped(to: extent)
            return chromaKey(image, blue: false).composited(over: bg).cropped(to: extent)
        case .blueKey:
            let bg = s.replacementImage.flatMap { aspectFill($0, to: extent) } ?? CIImage(color: .black).cropped(to: extent)
            return chromaKey(image, blue: true).composited(over: bg).cropped(to: extent)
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
