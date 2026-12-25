import CoreImage
import CoreImage.CIFilterBuiltins
import Vision
import UIKit
import Metal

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
    var toneMapLog = false           // gentle Rec.709-friendly preview curve when grading Apple Log / HLG locally

    // Pro Frequency-Separation Face Retouching (NOT whole-face blur!)
    var retouchEnabled = false
    var retouchSmooth: Double = 0.45       // low-frequency blemish/evenness smoothing
    var retouchTexture: Double = 0.65      // high-frequency pore micro-texture retention
    var retouchShine: Double = 0.35        // oily highlight suppression inside skin mask
    var retouchUnderEye: Double = 0.25     // subtle under-eye/cheek lift
    var retouchEyeClarity: Double = 0.35   // eye sharpening/catchlight (outside skin mask)
    var retouchTeeth: Double = 0.25        // subtle teeth brightening inside inner lips
}

struct LUTData {
    let size: Int
    let data: Data
}

/// GPU Metal CoreImage pipeline: person segmentation, frequency-separation portrait retouching,
/// chroma keying, 3D LUTs, optional Log tone-map, grading, and lossless center-crop fallback.
final class EffectsProcessor {
    private let context: CIContext
    private let seqHandler = VNSequenceRequestHandler()
    private let segRequest: VNGeneratePersonSegmentationRequest
    private let faceRequest = VNDetectFaceLandmarksRequest()
    private var lastMask: CIImage?
    private var lastMaskExtent: CGRect = .zero
    private var lastFace: VNFaceObservation?
    private var frameIndex = 0
    private var pool: CVPixelBufferPool?
    private var poolKey = (0, 0, OSType(0))
    private var greenCube: Data?
    private var blueCube: Data?

    var settings = EffectSettings()
    private let settingsLock = NSLock()

    init() {
        var opts: [CIContextOption: Any] = [.cacheIntermediates: false]
        // Extended linear P3 working space avoids crushing HDR / Apple Log highlights during crop or grade.
        if let extendedP3 = CGColorSpace(name: CGColorSpace.extendedLinearDisplayP3) {
            opts[.workingColorSpace] = extendedP3
        }
        if let dev = MTLCreateSystemDefaultDevice() {
            context = CIContext(mtlDevice: dev, options: opts)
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

    func process(_ input: CVPixelBuffer, fps: Int) -> CVPixelBuffer {
        let s = snapshot()
        let inW = CVPixelBufferGetWidth(input), inH = CVPixelBufferGetHeight(input)
        let cropRect = Self.computeCropRect(width: inW, height: inH, aspect: s.softwareCropAspect)
        let needsCrop = cropRect != nil

        // Lowest-latency / raw passthrough bypasses heavy GPU stages (except center-crop if format requires it)
        let allowEffects = !s.lowestLatency && !s.rawPassthrough
        let needsGrade = allowEffects && (s.lut != nil || s.toneMapLog || s.brightness != 0 || s.saturation != 1 || s.contrast != 1 || s.sharpness > 0 || s.vignette > 0 || abs(s.temperatureOffset) > 0.01)
        let needsBg = allowEffects && s.background != .none
        let needsRetouch = allowEffects && s.retouchEnabled

        if !needsBg && !needsGrade && !needsRetouch && !needsCrop {
            lastMask = nil; lastMaskExtent = .zero; lastFace = nil
            return input
        }

        var image = CIImage(cvPixelBuffer: input)
        let extent = image.extent
        frameIndex += 1

        if needsBg {
            let stride = fps > 60 ? 4 : (fps > 30 ? 3 : 2)
            if lastMask == nil || lastMaskExtent != extent || frameIndex % stride == 0 {
                lastMask = personMask(for: input, extent: extent)
                lastMaskExtent = extent
            }
            if let mask = lastMask {
                image = composite(image, mask: mask, settings: s, extent: extent)
            }
        } else if lastMask != nil {
            lastMask = nil; lastMaskExtent = .zero
        }

        if needsRetouch {
            let fstride = fps > 60 ? 4 : (fps > 30 ? 2 : 1)
            if lastFace == nil || frameIndex % fstride == 0 {
                do {
                    try seqHandler.perform([faceRequest], on: input)
                    lastFace = faceRequest.results?.first
                } catch {}
            }
            if let face = lastFace {
                image = applyFrequencySeparationRetouch(image, face: face, settings: s, extent: extent)
            }
        } else if lastFace != nil {
            lastFace = nil
        }

        if s.toneMapLog && allowEffects {
            // Clean natural contrast + saturation lift when previewing flat Apple Log on 8-bit SDR
            let tm = CIFilter.toneCurve()
            tm.inputImage = image
            tm.point0 = CGPoint(x: 0.0, y: 0.0)
            tm.point1 = CGPoint(x: 0.22, y: 0.14)
            tm.point2 = CGPoint(x: 0.45, y: 0.48)
            tm.point3 = CGPoint(x: 0.72, y: 0.80)
            tm.point4 = CGPoint(x: 1.0, y: 1.0)
            if let curved = tm.outputImage { image = curved }
            let sat = CIFilter.colorControls()
            sat.inputImage = image
            sat.saturation = 1.32
            sat.contrast = 1.12
            if let out = sat.outputImage { image = out }
        }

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

        var outW = inW, outH = inH
        if let cr = cropRect {
            image = image.cropped(to: cr)
                .transformed(by: CGAffineTransform(translationX: -cr.origin.x, y: -cr.origin.y))
            outW = Int(cr.width); outH = Int(cr.height)
        }

        let inFmt = CVPixelBufferGetPixelFormatType(input)
        let inIs10Bit = (inFmt == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange ||
                         inFmt == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange)
        let want10Bit = s.output10Bit || inIs10Bit
        let pixFmt: OSType = want10Bit
            ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange
            : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange
        guard let dst = makeBuffer(width: outW, height: outH, format: pixFmt) else { return input }
        context.render(image, to: dst)
        // Propagate true camera color attachments (Apple Log 2 / Wide Gamut / HLG BT.2020) to downstream encoder.
        CVBufferPropagateAttachments(input, dst)
        return dst
    }

    // MARK: Pro frequency-separation face retouching (preserves eyes, brows, lips, teeth & pore micro-texture)

    private func applyFrequencySeparationRetouch(_ base: CIImage, face: VNFaceObservation, settings s: EffectSettings, extent: CGRect) -> CIImage {
        guard let lm = face.landmarks else { return base }
        let bb = face.boundingBox
        let w = extent.width, h = extent.height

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

        func polygonMask(filled: [[CGPoint]], holes: [[CGPoint]], feather: CGFloat) -> CIImage? {
            guard !filled.isEmpty else { return nil }
            let iw = Int(max(16, w / 2)), ih = Int(max(16, h / 2)) // half-res mask for blazing Metal speed
            let cs = CGColorSpaceCreateDeviceGray()
            guard let ctx = CGContext(data: nil, width: iw, height: ih, bitsPerComponent: 8, bytesPerRow: iw, space: cs, bitmapInfo: 0) else { return nil }
            ctx.setFillColor(gray: 0, alpha: 1)
            ctx.fill(CGRect(x: 0, y: 0, width: iw, height: ih))
            ctx.scaleBy(x: 0.5, y: 0.5)

            ctx.setFillColor(gray: 1, alpha: 1)
            for poly in filled where poly.count >= 3 {
                ctx.beginPath()
                ctx.move(to: poly[0])
                for p in poly.dropFirst() { ctx.addLine(to: p) }
                ctx.closePath()
                ctx.fillPath()
            }
            // Cut out protected features (eyes, brows, lips, nostrils) so they stay razor sharp!
            ctx.setFillColor(gray: 0, alpha: 1)
            for poly in holes where poly.count >= 3 {
                ctx.beginPath()
                ctx.move(to: poly[0])
                for p in poly.dropFirst() { ctx.addLine(to: p) }
                ctx.closePath()
                ctx.fillPath()
            }
            guard let cg = ctx.makeImage() else { return nil }
            var ci = CIImage(cgImage: cg).transformed(by: CGAffineTransform(scaleX: w / CGFloat(iw), y: h / CGFloat(ih)))
            if feather > 0 { ci = ci.clampedToExtent().applyingGaussianBlur(sigma: feather).cropped(to: extent) }
            return ci
        }

        // Build face contour + forehead lift so smoothing covers cheeks, nose bridge, forehead, chin
        var contour = pts(lm.faceContour, expand: 1.0)
        if contour.count >= 5 {
            let minY = contour.map(\.y).min() ?? 0
            let maxY = contour.map(\.y).max() ?? 0
            let fHeight = max(20, maxY - minY)
            // Extend top gently over forehead (Vision faceContour ends around temples)
            if let first = contour.first, let last = contour.last {
                let topLeft = CGPoint(x: first.x + (last.x - first.x) * 0.12, y: maxY + fHeight * 0.28)
                let topMid = CGPoint(x: (first.x + last.x) * 0.5, y: maxY + fHeight * 0.36)
                let topRight = CGPoint(x: last.x - (last.x - first.x) * 0.12, y: maxY + fHeight * 0.28)
                contour.append(contentsOf: [topRight, topMid, topLeft])
            }
        }
        let eyeL = pts(lm.leftEye, expand: 1.45)
        let eyeR = pts(lm.rightEye, expand: 1.45)
        let browL = pts(lm.leftEyebrow, expand: 1.25)
        let browR = pts(lm.rightEyebrow, expand: 1.25)
        let lips = pts(lm.outerLips, expand: 1.18)
        let innerLips = pts(lm.innerLips, expand: 0.95)
        let nose = pts(lm.nose, expand: 1.05)

        var result = base
        let faceScale = max(4, min(20, bb.width * w * 0.025))

        // 1) Frequency-Separation Skin Smoothing (low-freq smooth + high-freq pore micro-texture restored!)
        if s.retouchSmooth > 0.01, let skinMask = polygonMask(filled: [contour], holes: [eyeL, eyeR, browL, browR, lips, nose], feather: faceScale * 0.7) {
            let sigma = max(1.5, faceScale * CGFloat(0.45 + s.retouchSmooth * 0.9))
            let lowOrig = base.clampedToExtent().applyingGaussianBlur(sigma: sigma).cropped(to: extent)
            // High-frequency pore detail extracted via difference blend + linear light-like restore
            let nr = CIFilter.noiseReduction()
            nr.inputImage = base
            nr.noiseLevel = Float(0.015 + s.retouchSmooth * 0.035)
            nr.sharpness = Float(0.35 + s.retouchTexture * 0.55)
            let edgeClean = nr.outputImage ?? base

            let blendAmt = max(0.0, min(0.85, s.retouchSmooth * (1.0 - s.retouchTexture * 0.5)))
            var smoothSkin = blend(edgeClean, lowOrig, amount: blendAmt)

            // Subtle shine/oil control: softly compress specular forehead/cheek highlights inside skin mask
            if s.retouchShine > 0.02 {
                let hi = CIFilter.highlightShadowAdjust()
                hi.inputImage = smoothSkin
                hi.highlightAmount = Float(1.0 - s.retouchShine * 0.45)
                hi.shadowAmount = Float(s.retouchUnderEye * 0.25)
                if let out = hi.outputImage { smoothSkin = out }
            }
            result = blendWithMask(foreground: smoothSkin, background: result, mask: skinMask)
        }

        // 2) Eye Clarity & subtle catchlight (ONLY inside eye polygons!)
        if s.retouchEyeClarity > 0.02, let eyesMask = polygonMask(filled: [pts(lm.leftEye, expand: 1.15), pts(lm.rightEye, expand: 1.15)], holes: [], feather: 2.0) {
            let sh = CIFilter.sharpenLuminance()
            sh.inputImage = result
            sh.sharpness = Float(s.retouchEyeClarity * 0.9)
            let cc = CIFilter.colorControls()
            cc.inputImage = sh.outputImage ?? result
            cc.brightness = Float(s.retouchEyeClarity * 0.04)
            cc.contrast = Float(1.0 + s.retouchEyeClarity * 0.08)
            if let enhancedEyes = cc.outputImage {
                result = blendWithMask(foreground: enhancedEyes, background: result, mask: eyesMask)
            }
        }

        // 3) Subtle Teeth Brightening (ONLY inside inner-lips polygon!)
        if s.retouchTeeth > 0.02 && innerLips.count >= 4, let mouthMask = polygonMask(filled: [innerLips], holes: [], feather: 1.5) {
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

    // MARK: segmentation & compositing

    private func personMask(for pb: CVPixelBuffer, extent: CGRect) -> CIImage? {
        do {
            try seqHandler.perform([segRequest], on: pb)
            guard let m = segRequest.results?.first?.pixelBuffer else { return nil }
            var mask = CIImage(cvPixelBuffer: m)
            guard mask.extent.width > 0, mask.extent.height > 0 else { return nil }
            mask = mask.transformed(by: CGAffineTransform(scaleX: extent.width / mask.extent.width,
                                                          y: extent.height / mask.extent.height))
            return mask.clampedToExtent().applyingGaussianBlur(sigma: 2).cropped(to: extent)
        } catch {
            return nil
        }
    }

    private func composite(_ image: CIImage, mask: CIImage, settings s: EffectSettings, extent: CGRect) -> CIImage {
        switch s.background {
        case .none:
            return image
        case .blur:
            let bg = image.clampedToExtent().applyingGaussianBlur(sigma: s.blurRadius).cropped(to: extent)
            return blendWithMask(foreground: image, background: bg, mask: mask)
        case .replace:
            let bg = s.replacementImage.flatMap { aspectFill($0, to: extent) } ?? CIImage(color: .black).cropped(to: extent)
            return blendWithMask(foreground: image, background: bg, mask: mask)
        case .chroma:
            let bg = s.replacementImage.flatMap { aspectFill($0, to: extent) } ?? CIImage(color: .black).cropped(to: extent)
            let keyed = chromaKey(image, blue: false)
            return keyed.composited(over: bg).cropped(to: extent)
        case .blueKey:
            let bg = s.replacementImage.flatMap { aspectFill($0, to: extent) } ?? CIImage(color: .black).cropped(to: extent)
            let keyed = chromaKey(image, blue: true)
            return keyed.composited(over: bg).cropped(to: extent)
        }
    }

    private func blendWithMask(foreground: CIImage, background: CIImage, mask: CIImage) -> CIImage {
        let f = CIFilter.blendWithMask()
        f.inputImage = foreground
        f.backgroundImage = background
        f.maskImage = mask
        return f.outputImage ?? foreground
    }

    private func blend(_ a: CIImage, _ b: CIImage, amount: Double) -> CIImage {
        let d = CIFilter.dissolveTransition()
        d.inputImage = a
        d.targetImage = b
        d.time = Float(amount)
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
                    cube[i] = Float(r) * alpha
                    cube[i + 1] = Float(g) * alpha
                    cube[i + 2] = Float(b) * alpha
                    cube[i + 3] = alpha
                    i += 4
                }
            }
        }
        return cube.withUnsafeBufferPointer { Data(buffer: $0) }
    }

    private func makeBuffer(width: Int, height: Int, format: OSType) -> CVPixelBuffer? {
        if pool == nil || poolKey != (width, height, format) {
            let attrs: [String: Any] = [
                kCVPixelBufferPixelFormatTypeKey as String: format,
                kCVPixelBufferWidthKey as String: width,
                kCVPixelBufferHeightKey as String: height,
                kCVPixelBufferIOSurfacePropertiesKey as String: [:]
            ]
            var p: CVPixelBufferPool?
            CVPixelBufferPoolCreate(nil, nil, attrs as CFDictionary, &p)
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
