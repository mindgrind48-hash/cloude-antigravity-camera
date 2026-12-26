import Foundation

@main
struct CapabilityTests {
    static func main() {
        var passed = 0
        var failed = 0

        func check(_ cond: Bool, _ msg: String) {
            if cond {
                passed += 1
            } else {
                fputs("FAIL: \(msg)\n", stderr)
                failed += 1
            }
        }

        // 1. ColorProfile honesty & backward compat
        check(ColorProfile.allCases.contains(.hdr), "Standard non-Log HDR profile present")
        check(!ColorProfile.allCases.contains(where: { $0.rawValue == "dv" }), "No fake Dolby Vision 8.4 live option")
        let dvParsed = ColorProfile.fromWire("dv")
        check(dvParsed.profile == .hlg && dvParsed.note != nil, "Legacy dv maps honestly to HLG with note")
        check(!ColorProfile.srgb.is10Bit, "sRGB is 8-bit")
        check(ColorProfile.hlg.is10Bit && ColorProfile.log.is10Bit && ColorProfile.log2.is10Bit, "HLG/Log/Log2 are 10-bit")

        // 2. Encoder 10-bit depth decoupled from rawPassthrough
        check(CaptureCapabilityRules.resolveEncoder10Bit(codec: .hevc, colorProfile: .log, lowestLatency: false, captureIs10Bit: true),
              "Apple Log uses 10-bit HEVC Main10 even without rawPassthrough")
        check(CaptureCapabilityRules.resolveEncoder10Bit(codec: .hevc, colorProfile: .log2, lowestLatency: false, captureIs10Bit: true),
              "Apple Log 2 uses 10-bit HEVC Main10")
        check(CaptureCapabilityRules.resolveEncoder10Bit(codec: .hevc, colorProfile: .hlg, lowestLatency: false, captureIs10Bit: true),
              "HLG uses 10-bit HEVC Main10")
        check(!CaptureCapabilityRules.resolveEncoder10Bit(codec: .h264, colorProfile: .log, lowestLatency: false, captureIs10Bit: true),
              "H.264 cannot use HEVC Main10")
        check(!CaptureCapabilityRules.resolveEncoder10Bit(codec: .hevc, colorProfile: .log, lowestLatency: true, captureIs10Bit: true),
              "Lowest latency stays 8-bit")

        // 3. Crop geometry fallback for Cinematic + Wide/Vertical/Square/4:3/3:4 (even dimensions!)
        let aspects: [Double] = [16.0/9.0, 9.0/16.0, 1.0, 4.0/3.0, 3.0/4.0]
        for (bw, bh) in [(1920, 1080), (1080, 1920), (1440, 1440)] {
            for a in aspects {
                if let cr = CaptureCapabilityRules.computeCropRect(width: bw, height: bh, aspect: a) {
                    check((cr.width & 1) == 0 && (cr.height & 1) == 0, "Even dims for \(bw)x\(bh) aspect \(a)")
                    check(cr.x >= 0 && cr.y >= 0 && cr.x + cr.width <= bw && cr.y + cr.height <= bh, "In-bounds crop")
                }
            }
        }

        // 4. Aperture clamping (default f/2.0)
        check(CaptureCapabilityRules.clampedAperture(requested: 2.0, min: 1.4, max: 16.0) == 2.0, "Default f/2.0 kept when in range")
        check(CaptureCapabilityRules.clampedAperture(requested: 2.0, min: 2.8, max: 16.0) == 2.8, "Clamps up to min f/2.8")
        check(CaptureCapabilityRules.clampedAperture(requested: 2.0, min: 1.4, max: 1.8) == 1.8, "Clamps down to max f/1.8")

        // 5. Capability filtering + 40-transition profile stress test
        let caps = CaptureCapabilityRules.compatibleProfiles(
            hasSRGB: true, hasVideoHDR: true, hasHLG: true, hasAppleLog: true, hasAppleLog2: false,
            lowestLatency: false, contextLabel: "Front 1080p@30"
        )
        check(caps.profiles.contains(.hdr) && caps.profiles.contains(.log) && !caps.profiles.contains(.log2),
              "Exact format-level profile availability")
        check(caps.notes["log2"] != nil, "Missing log2 includes explicit reason")

        // Lens-level Apple Log exposure (when 1080p lacks Log, 4K has Log -> still shown with auto-switch note)
        let autoLogCaps = CaptureCapabilityRules.compatibleProfiles(
            hasSRGB: true, hasVideoHDR: true, hasHLG: true, hasAppleLog: false, hasAppleLog2: false,
            lensHasLog: true, lensHasLog2: true, lensHasHLG: true, lensHasVideoHDR: true,
            lowestLatency: false, contextLabel: "Main 1080p@30"
        )
        check(autoLogCaps.profiles.contains(.log) && autoLogCaps.profiles.contains(.log2),
              "Apple Log / Log 2 stay visible when lens supports them on another mode")
        check(autoLogCaps.notes["log"]?.contains("Auto-switches") == true, "Auto-switch note present")
        check(CaptureCapabilityRules.needsRec709Conversion(.hdr)
              && CaptureCapabilityRules.needsRec709Conversion(.hlg)
              && CaptureCapabilityRules.needsRec709Conversion(.log)
              && CaptureCapabilityRules.needsRec709Conversion(.log2)
              && !CaptureCapabilityRules.needsRec709Conversion(.srgb),
              "needsRec709Conversion covers HDR, HLG, Log, Log 2")

        let seq: [ColorProfile] = [.srgb, .hdr, .srgb, .log, .log2, .srgb, .hlg, .hdr, .log, .srgb]
        for round in 0..<4 {
            for target in seq {
                let r = CaptureCapabilityRules.selectEffectiveProfile(wanted: target, available: caps.profiles)
                check(caps.profiles.contains(r.effective), "Round \(round) \(target.rawValue) resolves to valid profile")
                if target == .log2 {
                    check(r.didFallback && r.effective == .log, "log2 cleanly falls back to log when unavailable")
                }
            }
        }

        // 6. Startup default fallback chain: Back Main 4K30 Cinematic -> 1080p30 Cin -> 4K30 Std -> 1080p30 Std
        let d1 = CaptureCapabilityRules.resolveStartupDefault(
            cinematicModes: [(1920, 1080, [30]), (3840, 2160, [24, 30])],
            standardModes: [(1920, 1080, [30, 60]), (3840, 2160, [30, 60])]
        )
        check(d1 == .init(width: 3840, height: 2160, fps: 30, cinematic: true), "Prefers Back 4K30 Cinematic")
        let d2 = CaptureCapabilityRules.resolveStartupDefault(
            cinematicModes: [(1920, 1080, [30])],
            standardModes: [(3840, 2160, [30, 60])]
        )
        check(d2 == .init(width: 1920, height: 1080, fps: 30, cinematic: true), "Falls back to 1080p30 Cinematic")
        let d3 = CaptureCapabilityRules.resolveStartupDefault(
            cinematicModes: [],
            standardModes: [(1920, 1080, [30]), (3840, 2160, [30, 60])]
        )
        check(d3 == .init(width: 3840, height: 2160, fps: 30, cinematic: false), "Falls back to 4K30 Standard")

        // 7. Verified Apple Log & HLG -> Rec.709 conversion (must NOT crush middle gray dark!)
        let (hR, _, _) = CaptureCapabilityRules.convertToRec709(r: 0.50, g: 0.50, b: 0.50, profile: .hlg)
        check(hR > 0.52 && hR < 0.64, "HLG 0.50 maps bright (~0.57 sRGB)")
        let (lR, _, _) = CaptureCapabilityRules.convertToRec709(r: 0.4883, g: 0.4883, b: 0.4883, profile: .log)
        check(lR > 0.42 && lR < 0.50, "Apple Log 18% gray maps cleanly (~0.46 sRGB)")
        let (sR, _, _) = CaptureCapabilityRules.convertToRec709(r: 0.50, g: 0.50, b: 0.50, profile: .hdr)
        check(abs(sR - 0.50) < 0.005, "StandardHDR preserves mid-gray untouched")

        print("CloudeCam iOS capability tests: \(passed) passed, \(failed) failed")
        if failed > 0 { exit(1) }
    }
}
