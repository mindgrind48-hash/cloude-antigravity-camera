import Foundation
import VideoToolbox
import CoreMedia

/// Hardware H.264 / HEVC (Main & Main10) encoder producing Annex-B access units.
/// Supports true 10-bit HDR (HLG BT.2020), Dolby Vision 8.4 base, Apple Log, and Apple Log 2.
final class VideoEncoder {
    var onFrame: ((Data, Bool, UInt64) -> Void)?
    var onError: ((String) -> Void)?

    private var session: VTCompressionSession?
    private let lock = NSLock()
    private var wantKeyFrame = true
    private var codec: VideoCodec = .hevc
    private var configuredW = 0
    private var configuredH = 0
    private var configured10Bit = false

    @discardableResult
    func configure(codec: VideoCodec, width: Int, height: Int, fps: Int, bitrate: Int,
                   colorProfile: ColorProfile = .srgb, rawPassthrough: Bool = false,
                   lowestLatency: Bool = false) -> Bool {
        invalidate()
        guard width >= 2, height >= 2, (width & 1) == 0, (height & 1) == 0 else { return false }

        let use10Bit = (codec == .hevc) && rawPassthrough && colorProfile.is10Bit && !lowestLatency
        var s: VTCompressionSession?
        let pixelRate = Double(width) * Double(height) * Double(fps)
        var spec: [String: Any] = [kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder as String: true]
        if lowestLatency || pixelRate <= 1920.0 * 1080.0 * 120.0 * 1.01 {
            spec[kVTVideoEncoderSpecification_EnableLowLatencyRateControl as String] = true
        }
        let status = VTCompressionSessionCreate(
            allocator: kCFAllocatorDefault,
            width: Int32(width), height: Int32(height),
            codecType: codec == .hevc ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264,
            encoderSpecification: spec as CFDictionary,
            imageBufferAttributes: nil,
            compressedDataAllocator: nil,
            outputCallback: nil, refcon: nil,
            compressionSessionOut: &s)
        guard status == noErr, let s else {
            onError?("Encoder init failed (\(codec.rawValue) \(width)x\(height), code \(status))")
            return false
        }

        func set(_ key: CFString, _ value: CFTypeRef) {
            VTSessionSetProperty(s, key: key, value: value)
        }
        set(kVTCompressionPropertyKey_RealTime, kCFBooleanTrue)
        set(kVTCompressionPropertyKey_PrioritizeEncodingSpeedOverQuality, kCFBooleanTrue)
        let profile: CFString
        if codec == .hevc {
            profile = use10Bit ? kVTProfileLevel_HEVC_Main10_AutoLevel : kVTProfileLevel_HEVC_Main_AutoLevel
        } else {
            profile = kVTProfileLevel_H264_High_AutoLevel
        }
        set(kVTCompressionPropertyKey_ProfileLevel, profile)
        set(kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse)
        let maxDelay = lowestLatency ? 0 : (pixelRate > 3840.0 * 2160.0 * 60.0 * 1.01 ? 4 : 0)
        set(kVTCompressionPropertyKey_MaxFrameDelayCount, NSNumber(value: maxDelay))
        set(kVTCompressionPropertyKey_AverageBitRate, NSNumber(value: bitrate))
        set(kVTCompressionPropertyKey_ExpectedFrameRate, NSNumber(value: fps))
        set(kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration, NSNumber(value: lowestLatency ? 1 : 2))
        set(kVTCompressionPropertyKey_DataRateLimits,
            [NSNumber(value: max(500_000, bitrate * 3 / 2 / 8)), NSNumber(value: 1)] as CFArray)

        // Color metadata tags for HDR / Log streams
        if use10Bit {
            set(kVTCompressionPropertyKey_ColorPrimaries, kCVImageBufferColorPrimaries_ITU_R_2020)
            set(kVTCompressionPropertyKey_YCbCrMatrix, kCVImageBufferYCbCrMatrix_ITU_R_2020)
            if colorProfile == .hlg || colorProfile == .dv {
                set(kVTCompressionPropertyKey_TransferFunction, kCVImageBufferTransferFunction_ITU_R_2100_HLG)
            }
        } else {
            set(kVTCompressionPropertyKey_ColorPrimaries, kCVImageBufferColorPrimaries_ITU_R_709_2)
            set(kVTCompressionPropertyKey_TransferFunction, kCVImageBufferTransferFunction_ITU_R_709_2)
            set(kVTCompressionPropertyKey_YCbCrMatrix, kCVImageBufferYCbCrMatrix_ITU_R_709_2)
        }
        VTCompressionSessionPrepareToEncodeFrames(s)

        lock.lock()
        self.codec = codec
        self.session = s
        self.configuredW = width
        self.configuredH = height
        self.configured10Bit = use10Bit
        self.wantKeyFrame = true
        lock.unlock()
        return true
    }

    var is10Bit: Bool { lock.lock(); defer { lock.unlock() }; return configured10Bit }

    func invalidate() {
        lock.lock()
        let s = session
        session = nil
        configuredW = 0
        configuredH = 0
        configured10Bit = false
        lock.unlock()
        if let s {
            VTCompressionSessionCompleteFrames(s, untilPresentationTimeStamp: .invalid)
            VTCompressionSessionInvalidate(s)
        }
    }

    func requestKeyFrame() {
        lock.lock(); wantKeyFrame = true; lock.unlock()
    }

    func encode(_ pixelBuffer: CVPixelBuffer, pts: CMTime) {
        let pw = CVPixelBufferGetWidth(pixelBuffer)
        let ph = CVPixelBufferGetHeight(pixelBuffer)
        lock.lock()
        let s = session
        let match = (pw == configuredW && ph == configuredH)
        let force = wantKeyFrame
        let isHEVC = (codec == .hevc)
        if s != nil && match { wantKeyFrame = false }
        lock.unlock()
        guard let s, match else { return }

        let props: CFDictionary? = force
            ? [kVTEncodeFrameOptionKey_ForceKeyFrame as String: true] as CFDictionary
            : nil
        let st = VTCompressionSessionEncodeFrame(
            s, imageBuffer: pixelBuffer, presentationTimeStamp: pts,
            duration: .invalid, frameProperties: props, infoFlagsOut: nil
        ) { [weak self] status, _, sampleBuffer in
            guard status == noErr, let sampleBuffer else { return }
            self?.handle(sampleBuffer, isHEVC: isHEVC)
        }
        if st != noErr { requestKeyFrame() }
    }

    private func parameterSets(_ fmt: CMFormatDescription, isHEVC: Bool) -> [Data] {
        var sets: [Data] = []
        var count = 0
        func get(_ i: Int, _ p: inout UnsafePointer<UInt8>?, _ size: inout Int, _ cnt: UnsafeMutablePointer<Int>?) -> OSStatus {
            isHEVC
                ? CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(fmt, parameterSetIndex: i, parameterSetPointerOut: &p, parameterSetSizeOut: &size, parameterSetCountOut: cnt, nalUnitHeaderLengthOut: nil)
                : CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fmt, parameterSetIndex: i, parameterSetPointerOut: &p, parameterSetSizeOut: &size, parameterSetCountOut: cnt, nalUnitHeaderLengthOut: nil)
        }
        var p0: UnsafePointer<UInt8>?; var s0 = 0
        guard get(0, &p0, &s0, &count) == noErr, count > 0 else { return [] }
        for i in 0..<count {
            var p: UnsafePointer<UInt8>?; var size = 0
            if get(i, &p, &size, nil) == noErr, let p { sets.append(Data(bytes: p, count: size)) }
        }
        return sets
    }

    private func handle(_ sb: CMSampleBuffer, isHEVC: Bool) {
        guard let block = CMSampleBufferGetDataBuffer(sb),
              let fmt = CMSampleBufferGetFormatDescription(sb) else { return }

        var isKey = true
        if let arr = CMSampleBufferGetSampleAttachmentsArray(sb, createIfNecessary: false) as? [[CFString: Any]],
           let first = arr.first {
            isKey = !((first[kCMSampleAttachmentKey_NotSync] as? Bool) ?? false)
        }

        let startCode: [UInt8] = [0, 0, 0, 1]
        var out = Data()
        if isKey {
            for ps in parameterSets(fmt, isHEVC: isHEVC) { out.append(contentsOf: startCode); out.append(ps) }
        }

        var total = 0
        var ptr: UnsafeMutablePointer<CChar>?
        guard CMBlockBufferGetDataPointer(block, atOffset: 0, lengthAtOffsetOut: nil,
                                          totalLengthOut: &total, dataPointerOut: &ptr) == kCMBlockBufferNoErr,
              let base = ptr else { return }

        var offset = 0
        while offset + 4 <= total {
            var len: UInt32 = 0
            memcpy(&len, base + offset, 4)
            len = UInt32(bigEndian: len)
            offset += 4
            guard offset + Int(len) <= total else { break }
            out.append(contentsOf: startCode)
            out.append(UnsafeRawPointer(base + offset).assumingMemoryBound(to: UInt8.self), count: Int(len))
            offset += Int(len)
        }

        let pts = CMSampleBufferGetPresentationTimeStamp(sb)
        let sec = CMTimeGetSeconds(pts)
        let us = (sec.isFinite && sec > 0) ? UInt64(sec * 1_000_000) : 0
        onFrame?(out, isKey, us)
    }
}
