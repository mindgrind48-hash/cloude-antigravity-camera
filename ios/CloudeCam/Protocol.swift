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

    /// Startup default fallback chain:
    /// Main 4K@30 Cinematic -> Main 1080p@30 Cinematic -> Main 4K@30 Standard -> Main 1080p@30 Standard.
    struct StartupChoice: Equatable {
        let width: Int
        let height: Int
        let fps: Int
        let cinematic: Bool
    }

    static func resolveStartupDefault(cinematicModes: [(w: Int, h: Int, fps: [Int])],
                                      standardModes: [(w: Int, h: Int, fps: [Int])]) -> StartupChoice {
        func match(_ list: [(w: Int, h: Int, fps: [Int])], targetH: Int, targetFps: Int) -> Int? {
            if let exact = list.first(where: { $0.h == targetH && $0.fps.contains(targetFps) }) {
                return exact.fps.contains(targetFps) ? targetFps : exact.fps.first
            }
            return nil
        }
        if let f = match(cinematicModes, targetH: 2160, targetFps: 30) {
            return StartupChoice(width: 3840, height: 2160, fps: f, cinematic: true)
        }
        if let f = match(cinematicModes, targetH: 1080, targetFps: 30) {
            return StartupChoice(width: 1920, height: 1080, fps: f, cinematic: true)
        }
        if let anyCin = cinematicModes.last, let f = (anyCin.fps.contains(30) ? 30 : anyCin.fps.first) {
            return StartupChoice(width: anyCin.w, height: anyCin.h, fps: f, cinematic: true)
        }
        if let f = match(standardModes, targetH: 2160, targetFps: 30) {
            return StartupChoice(width: 3840, height: 2160, fps: f, cinematic: false)
        }
        if let f = match(standardModes, targetH: 1080, targetFps: 30) {
            return StartupChoice(width: 1920, height: 1080, fps: f, cinematic: false)
        }
        if let best = standardModes.last, let f = (best.fps.contains(30) ? 30 : best.fps.first) {
            return StartupChoice(width: best.w, height: best.h, fps: f, cinematic: false)
        }
        return StartupChoice(width: 1920, height: 1080, fps: 30, cinematic: false)
    }

    // MARK: Verified color math (shared with EffectsProcessor & matches Windows color_convert.h)

    /// Official Apple Log Profile White Paper (Sept 2023) inverse OETF: Apple Log [0..1] -> scene linear.
    static func appleLogToLinear(_ p: Float) -> Float {
        let r0: Float = -0.05641088
        let rt: Float = 0.01
        let c: Float = 47.28711236
        let beta: Float = 0.00964052
        let gamma: Float = 0.08550479
        let delta: Float = 0.69336945
        let pt: Float = c * (rt - r0) * (rt - r0) // 0.20855532
        if p >= pt {
            return max(0, powf(2.0, (p - delta) / gamma) - beta)
        } else if p >= 0 {
            return max(0, sqrtf(p / c) + r0)
        }
        return 0
    }

    /// ITU-R BT.2100 HLG inverse OETF: HLG signal [0..1] -> scene linear [0..1].
    static func hlgToLinear(_ e: Float) -> Float {
        let v = max(0, min(1, e))
        if v <= 0.5 { return (v * v) / 3.0 }
        let a: Float = 0.17883277
        let b: Float = 0.28466892
        let c: Float = 0.55991073
        return (expf((v - c) / a) + b) / 12.0
    }

    /// Piecewise soft highlight shoulder: linear up to knee (preserves 18% mid-gray accurately!).
    static func softShoulder(_ lin: Float, knee: Float = 0.65, roll: Float = 1.15) -> Float {
        let x = max(0, lin)
        if x <= knee { return x }
        return min(1, knee + (1 - knee) * (1 - expf(-(x - knee) / roll)))
    }

    static func linearToSRGB(_ lin: Float) -> Float {
        let x = max(0, min(1, lin))
        return x <= 0.0031308 ? (12.92 * x) : (1.055 * powf(x, 1.0 / 2.4) - 0.055)
    }

    /// Soft gamut-preserving BT.2020 -> BT.709 matrix (avoids hard-clipping negative G/B into neon hues).
    static func bt2020To709Soft(_ r: Float, _ g: Float, _ b: Float) -> (Float, Float, Float) {
        var r7 =  1.6605 * r - 0.5876 * g - 0.0728 * b
        var g7 = -0.1246 * r + 1.1329 * g - 0.0083 * b
        var b7 = -0.0182 * r - 0.1006 * g + 1.1187 * b
        let minC = min(r7, min(g7, b7))
        if minC < 0 {
            let luma = max(0, 0.2126 * r + 0.7152 * g + 0.0722 * b)
            let denom = max(1e-5, luma - minC)
            let t = max(0, min(1, luma / denom))
            r7 = luma + (r7 - luma) * t
            g7 = luma + (g7 - luma) * t
            b7 = luma + (b7 - luma) * t
        }
        return (max(0, r7), max(0, g7), max(0, b7))
    }

    /// Unified tone-map function mapping encoded [0..1] HDR/HLG/Apple Log RGB -> Rec.709/sRGB [0..1].
    static func convertToRec709(r: Float, g: Float, b: Float, profile: ColorProfile) -> (Float, Float, Float) {
        switch profile {
        case .log, .log2:
            let lr = appleLogToLinear(r)
            let lg = appleLogToLinear(g)
            let lb = appleLogToLinear(b)
            let (r7, g7, b7) = profile == .log
                ? bt2020To709Soft(lr, lg, lb)
                : (max(0, lr), max(0, lg), max(0, lb))
            let sr = softShoulder(r7, knee: 0.65, roll: 1.25)
            let sg = softShoulder(g7, knee: 0.65, roll: 1.25)
            let sb = softShoulder(b7, knee: 0.65, roll: 1.25)
            return (linearToSRGB(sr), linearToSRGB(sg), linearToSRGB(sb))
        case .hlg:
            let gain: Float = 3.5 // maps 18% gray (~0.38 HLG) -> ~0.17 lin -> ~0.45 sRGB; white 0.75 -> ~0.87!
            let lr = hlgToLinear(r) * gain
            let lg = hlgToLinear(g) * gain
            let lb = hlgToLinear(b) * gain
            let (r7, g7, b7) = bt2020To709Soft(lr, lg, lb)
            let sr = softShoulder(r7, knee: 0.65, roll: 1.0)
            let sg = softShoulder(g7, knee: 0.65, roll: 1.0)
            let sb = softShoulder(b7, knee: 0.65, roll: 1.0)
            return (linearToSRGB(sr), linearToSRGB(sg), linearToSRGB(sb))
        case .hdr:
            // Standard Video HDR (non-Log): keep shadows & midtones untouched, gentle highlight rolloff only.
            let roll: (Float) -> Float = { v in
                let x = max(0, min(1, v))
                if x <= 0.75 { return x }
                return 0.75 + 0.25 * (1 - expf(-(x - 0.75) / 0.35)) / (1 - expf(-0.25 / 0.35))
            }
            return (roll(r), roll(g), roll(b))
        case .srgb:
            return (r, g, b)
        }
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
