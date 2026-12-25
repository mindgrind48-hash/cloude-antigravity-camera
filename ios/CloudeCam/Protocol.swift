import Foundation

/// Wire format: see docs/PROTOCOL.md (v2)
enum PacketType: UInt8 {
    case hello = 1
    case video = 2
    case control = 3
    case state = 4
    case audio = 5
}

enum VideoCodec: String, CaseIterable, Identifiable {
    case hevc = "HEVC"
    case h264 = "H.264"
    var id: String { rawValue }
    var wire: String { self == .hevc ? "hevc" : "h264" }
}

/// Honest live-stream color profiles.
/// Note: VideoToolbox live HEVC streams do NOT emit Dolby Vision Profile 8.4 RPU dynamic metadata,
/// so plain HLG is never advertised as Dolby Vision 8.4. Legacy "dv" wire commands map cleanly to .hlg.
enum ColorProfile: String, CaseIterable, Identifiable {
    case srgb = "srgb"
    case hdr  = "hdr"   // Genuine non-Log Standard Video HDR (AVCaptureDevice.isVideoHDREnabled)
    case hlg  = "hlg"   // Genuine 10-bit HLG BT.2020 (ITU-R BT.2100 HLG)
    case log  = "log"   // Genuine 10-bit Apple Log
    case log2 = "log2"  // Genuine 10-bit Apple Log 2 (Apple Wide Gamut)

    var id: String { rawValue }
    var label: String {
        switch self {
        case .srgb: return "Standard SDR (sRGB)"
        case .hdr:  return "Standard HDR (Video HDR)"
        case .hlg:  return "HDR (HLG BT.2020)"
        case .log:  return "Apple Log"
        case .log2: return "Apple Log 2"
        }
    }

    /// True for profiles that require 10-bit capture + HEVC Main10 live encoding (independent of rawPassthrough!).
    var is10Bit: Bool {
        self == .hlg || self == .log || self == .log2
    }

    var isLog: Bool {
        self == .log || self == .log2
    }

    var isStandardNonLogHDR: Bool {
        self == .hdr
    }

    /// Backward-compatible wire parser for presets/remotes.
    static func fromWire(_ raw: String) -> (profile: ColorProfile, note: String?) {
        if raw == "dv" {
            return (.hlg, "Dolby Vision 8.4 RPU metadata isn't emitted by live VideoToolbox streams; using HLG BT.2020 10-bit.")
        }
        if let cp = ColorProfile(rawValue: raw) {
            return (cp, nil)
        }
        return (.srgb, "Unknown color profile '\(raw)'; using Standard SDR (sRGB).")
    }
}

/// Pure, hardware-independent capability and geometry rules shared by app & CI unit tests.
enum CaptureCapabilityRules {
    struct CropRect: Equatable {
        let x: Int
        let y: Int
        let width: Int
        let height: Int
    }

    static func computeCropRect(width: Int, height: Int, aspect: Double?) -> CropRect? {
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
        return CropRect(x: ox, y: oy, width: cw, height: ch)
    }

    /// Capture / encoder 10-bit decision — intentionally NOT gated on rawPassthrough!
    static func resolveEncoder10Bit(codec: VideoCodec, colorProfile: ColorProfile,
                                    lowestLatency: Bool, captureIs10Bit: Bool) -> Bool {
        if lowestLatency || codec != .hevc { return false }
        return colorProfile.is10Bit || (colorProfile == .hdr && captureIs10Bit)
    }

    static func clampedAperture(requested: Float, min minAp: Float, max maxAp: Float) -> Float {
        guard maxAp > 0, maxAp >= minAp else { return requested }
        return Swift.max(minAp, Swift.min(requested, maxAp))
    }

    /// Computes accurate available profiles & per-profile incompatibility reasons.
    /// Reports a profile available if ANY format on the lens supports it (so Apple Log isn't hidden
    /// just because the current resolution/FPS defaulted to 1080p SDR) and notes when a mode switch is required.
    static func compatibleProfiles(hasSRGB: Bool, hasVideoHDR: Bool, hasHLG: Bool,
                                   hasAppleLog: Bool, hasAppleLog2: Bool,
                                   lensHasLog: Bool = false, lensHasLog2: Bool = false,
                                   lensHasHLG: Bool = false, lensHasVideoHDR: Bool = false,
                                   lowestLatency: Bool, contextLabel: String) -> (profiles: [ColorProfile], notes: [String: String]) {
        var list: [ColorProfile] = []
        var notes: [String: String] = [:]

        if hasSRGB || lowestLatency {
            list.append(.srgb)
        }
        if lowestLatency {
            notes[ColorProfile.hdr.rawValue]  = "Disabled in Lowest Latency Mode."
            notes[ColorProfile.hlg.rawValue]  = "Disabled in Lowest Latency Mode."
            notes[ColorProfile.log.rawValue]  = "Disabled in Lowest Latency Mode."
            notes[ColorProfile.log2.rawValue] = "Disabled in Lowest Latency Mode."
            return (list.isEmpty ? [.srgb] : list, notes)
        }

        if hasVideoHDR || lensHasVideoHDR {
            list.append(.hdr)
            if !hasVideoHDR && lensHasVideoHDR {
                notes[ColorProfile.hdr.rawValue] = "Auto-switches format to enable Standard Video HDR."
            }
        } else {
            notes[ColorProfile.hdr.rawValue] = "Standard HDR (isVideoHDRSupported) isn't available on \(contextLabel)."
        }

        if hasHLG || lensHasHLG {
            list.append(.hlg)
            if !hasHLG && lensHasHLG {
                notes[ColorProfile.hlg.rawValue] = "Auto-switches format to enable HLG BT.2020."
            }
        } else {
            notes[ColorProfile.hlg.rawValue] = "HLG BT.2020 isn't supported on \(contextLabel)."
        }

        if hasAppleLog || lensHasLog {
            list.append(.log)
            if !hasAppleLog && lensHasLog {
                notes[ColorProfile.log.rawValue] = "Auto-switches to compatible format (e.g. 4K/30–60) for Apple Log."
            }
        } else {
            notes[ColorProfile.log.rawValue] = "Apple Log isn't supported on \(contextLabel)."
        }

        if hasAppleLog2 || lensHasLog2 {
            list.append(.log2)
            if !hasAppleLog2 && lensHasLog2 {
                notes[ColorProfile.log2.rawValue] = "Auto-switches to compatible format (e.g. 4K/30–60) for Apple Log 2."
            }
        } else {
            notes[ColorProfile.log2.rawValue] = "Apple Log 2 isn't supported on \(contextLabel)."
        }

        if list.isEmpty { list.append(.srgb) }
        return (list, notes)
    }

    /// True if profile is a Log or HDR mode that can be converted to Rec.709 for calls/SDR monitors.
    static func needsRec709Conversion(_ cp: ColorProfile) -> Bool {
        cp == .hdr || cp == .hlg || cp == .log || cp == .log2
    }

    /// Fallback rule: never silently stay on a profile the format cannot run.
    static func selectEffectiveProfile(wanted: ColorProfile, available: [ColorProfile]) -> (effective: ColorProfile, didFallback: Bool) {
        if available.contains(wanted) { return (wanted, false) }
        if wanted == .log2, available.contains(.log) { return (.log, true) }
        if wanted == .hdr, available.contains(.hlg) { return (.hlg, true) }
        return (.srgb, true)
    }
}

func makePacket(type: PacketType, flags: UInt8 = 0, payload: Data) -> Data {
    var d = Data(capacity: 8 + payload.count)
    d.append(type.rawValue)
    d.append(flags)
    d.append(contentsOf: [0, 0])
    var len = UInt32(payload.count).littleEndian
    withUnsafeBytes(of: &len) { d.append(contentsOf: $0) }
    d.append(payload)
    return d
}

func makeVideoPacket(annexB: Data, isKey: Bool, ptsUs: UInt64) -> Data {
    var payload = Data(capacity: 8 + annexB.count)
    var pts = ptsUs.littleEndian
    withUnsafeBytes(of: &pts) { payload.append(contentsOf: $0) }
    payload.append(annexB)
    return makePacket(type: .video, flags: isKey ? 1 : 0, payload: payload)
}

func makeAudioPacket(pcm16: Data, sampleRate: UInt32, channels: UInt16, ptsUs: UInt64) -> Data {
    var payload = Data(capacity: 16 + pcm16.count)
    var pts = ptsUs.littleEndian
    var sr = sampleRate.littleEndian
    var ch = channels.littleEndian
    var bits = UInt16(16).littleEndian
    withUnsafeBytes(of: &pts) { payload.append(contentsOf: $0) }
    withUnsafeBytes(of: &sr) { payload.append(contentsOf: $0) }
    withUnsafeBytes(of: &ch) { payload.append(contentsOf: $0) }
    withUnsafeBytes(of: &bits) { payload.append(contentsOf: $0) }
    payload.append(pcm16)
    return makePacket(type: .audio, flags: 0, payload: payload)
}
