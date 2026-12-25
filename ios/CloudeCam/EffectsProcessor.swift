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
    var id: String { rawValue }
}

struct EffectSettings {
    var background: BackgroundMode = .none
    var blurRadius: Double = 18
    var replacementImage: CIImage?
    var lut: LUTData?
    var lutIntensity: Double = 1.0
    var brightness: Double = 0
    var saturation: Double = 1
    var contrast: Double = 1
    var sharpness: Double = 0
    /// Target width/height aspect ratio for software center-crop fallback (nil when hardware crop handles it or Off).
    var softwareCropAspect: Double?
}

struct LUTData {
    let size: Int
    let data: Data   // RGBA float32
}

/// Person segmentation + compositing + colour grading + optional software center-crop fallback. Runs on the capture queue.
final class EffectsProcessor {
    private let context: CIContext
    private let seqHandler = VNSequenceRequestHandler()
    private let segRequest: VNGeneratePersonSegmentationRequest
    private var lastMask: CIImage?
    private var lastMaskExtent: CGRect = .zero
    private var frameIndex = 0
    private var pool: CVPixelBufferPool?
    private var poolSize = (0, 0)
    private var chromaCube: Data?

    var settings = EffectSettings()
    private let settingsLock = NSLock()

    init() {
        if let dev = MTLCreateSystemDefaultDevice() {
            context = CIContext(mtlDevice: dev, options: [.cacheIntermediates: false])
        } else {
            context = CIContext()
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

    /// Returns the input buffer untouched when no effect or crop is active.
    func process(_ input: CVPixelBuffer, fps: Int) -> CVPixelBuffer {
        let s = snapshot()
        let needsGrade = s.lut != nil || s.brightness != 0 || s.saturation != 1 || s.contrast != 1 || s.sharpness != 0
        let inW = CVPixelBufferGetWidth(input), inH = CVPixelBufferGetHeight(input)
        let cropRect = Self.computeCropRect(width: inW, height: inH, aspect: s.softwareCropAspect)
        let needsCrop = cropRect != nil

        if s.background == .none && !needsGrade && !needsCrop {
            lastMask = nil
            lastMaskExtent = .zero
            return input
        }

        var image = CIImage(cvPixelBuffer: input)
        let extent = image.extent

        if s.background != .none {
            frameIndex += 1
            let stride = fps > 60 ? 4 : (fps > 30 ? 3 : 2)
            if lastMask == nil || lastMaskExtent != extent || frameIndex % stride == 0 {
                lastMask = personMask(for: input, extent: extent)
                lastMaskExtent = extent
            }
            if let mask = lastMask {
                image = composite(image, mask: mask, settings: s, extent: extent)
            }
        } else if lastMask != nil {
            lastMask = nil
            lastMaskExtent = .zero
        }

        if let lut = s.lut {
            let f = CIFilter.colorCubeWithColorSpace()
            f.inputImage = image
            f.cubeDimension = Float(lut.size)
            f.cubeData = lut.data
            f.colorSpace = CGColorSpace(name: CGColorSpace.sRGB)
            if let graded = f.outputImage {
                image = s.lutIntensity >= 0.99 ? graded : blend(image, graded, amount: s.lutIntensity)
            }
        }
        if s.brightness != 0 || s.saturation != 1 || s.contrast != 1 {
            let c = CIFilter.colorControls()
            c.inputImage = image
            c.brightness = Float(s.brightness)
            c.saturation = Float(s.saturation)
            c.contrast = Float(s.contrast)
            image = c.outputImage ?? image
        }
        if s.sharpness > 0 {
            let sh = CIFilter.sharpenLuminance()
            sh.inputImage = image
            sh.sharpness = Float(s.sharpness)
            image = sh.outputImage ?? image
        }

        var outW = inW, outH = inH
        if let cr = cropRect {
            image = image.cropped(to: cr)
                .transformed(by: CGAffineTransform(translationX: -cr.origin.x, y: -cr.origin.y))
            outW = Int(cr.width)
            outH = Int(cr.height)
        }

        guard let dst = makeBuffer(width: outW, height: outH) else { return input }
        context.render(image, to: dst)
        return dst
    }

    private static func computeCropRect(width: Int, height: Int, aspect: Double?) -> CGRect? {
        guard let aspect, aspect > 0.1, width >= 4, height >= 4 else { return nil }
        let cur = Double(width) / Double(height)
        if abs(cur - aspect) < 0.02 { return nil }
        var cw: Int, ch: Int
        if cur > aspect {
            ch = height & ~1
            cw = Int((Double(ch) * aspect).rounded()) & ~1
        } else {
            cw = width & ~1
            ch = Int((Double(cw) / aspect).rounded()) & ~1
        }
        cw = max(2, min(cw, width & ~1))
        ch = max(2, min(ch, height & ~1))
        let ox = ((width - cw) / 2) & ~1
        let oy = ((height - ch) / 2) & ~1
        return CGRect(x: ox, y: oy, width: cw, height: ch)
    }

    // MARK: segmentation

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
            let keyed = chromaKey(image)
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

    // MARK: chroma key (hue range around green -> alpha 0)

    private func chromaKey(_ image: CIImage) -> CIImage {
        if chromaCube == nil { chromaCube = Self.makeChromaCube(size: 32, hueMin: 0.25, hueMax: 0.45) }
        let f = CIFilter.colorCube()
        f.inputImage = image
        f.cubeDimension = 32
        f.cubeData = chromaCube!
        return f.outputImage ?? image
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

    // MARK: buffers

    private func makeBuffer(width: Int, height: Int) -> CVPixelBuffer? {
        if pool == nil || poolSize != (width, height) {
            let attrs: [String: Any] = [
                kCVPixelBufferPixelFormatTypeKey as String: kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                kCVPixelBufferWidthKey as String: width,
                kCVPixelBufferHeightKey as String: height,
                kCVPixelBufferIOSurfacePropertiesKey as String: [:]
            ]
            var p: CVPixelBufferPool?
            CVPixelBufferPoolCreate(nil, nil, attrs as CFDictionary, &p)
            pool = p
            poolSize = (width, height)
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
            if line.first?.isLetter == true { continue }   // TITLE, DOMAIN_MIN, ...
            let nums = parts.compactMap { Float($0) }
            if nums.count == 3 { values.append(contentsOf: [nums[0], nums[1], nums[2], 1]) }
        }
        guard size >= 2, values.count == size * size * size * 4 else { return nil }
        return LUTData(size: size, data: values.withUnsafeBufferPointer { Data(buffer: $0) })
    }
}
