#pragma once
// Single verified color-conversion engine shared by VcamBridge (preview + NV12 decode)
// and SceneState/overlays (Virtual Cam + MP4 recording).
// Matches ios/CloudeCam/Protocol.swift (CaptureCapabilityRules.convertToRec709) verbatim.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>

enum class ColorMatrix { BT709, BT2020 };
enum class ToneMapKind { None, StandardHDR, HLG, AppleLog, AppleLog2 };

inline ColorMatrix ColorMatrixForProfile(const std::string& profile) {
    if (profile == "hlg" || profile == "dv" || profile == "log" || profile == "log2") {
        return ColorMatrix::BT2020;
    }
    return ColorMatrix::BT709;
}

inline ToneMapKind ToneMapKindForProfile(const std::string& profile) {
    if (profile == "log2")                      return ToneMapKind::AppleLog2;
    if (profile == "log")                       return ToneMapKind::AppleLog;
    if (profile == "hlg" || profile == "dv")    return ToneMapKind::HLG;
    if (profile == "hdr")                       return ToneMapKind::StandardHDR;
    return ToneMapKind::None;
}

/// Official Apple Log Profile White Paper (Sept 2023) inverse OETF: Apple Log [0..1] -> scene linear.
inline float AppleLogToLinear(float p) {
    constexpr float R0    = -0.05641088f;
    constexpr float Rt    =  0.01f;
    constexpr float c     = 47.28711236f;
    constexpr float beta  =  0.00964052f;
    constexpr float gamma =  0.08550479f;
    constexpr float delta =  0.69336945f;
    constexpr float Pt    = c * (Rt - R0) * (Rt - R0); // 0.20855532f
    if (p >= Pt) {
        return std::max(0.0f, std::pow(2.0f, (p - delta) / gamma) - beta);
    }
    if (p >= 0.0f) {
        return std::max(0.0f, std::sqrt(p / c) + R0);
    }
    return 0.0f;
}

/// ITU-R BT.2100 HLG inverse OETF: HLG [0..1] -> scene linear [0..1].
inline float HlgToLinear(float e) {
    e = std::clamp(e, 0.0f, 1.0f);
    if (e <= 0.5f) return (e * e) / 3.0f;
    constexpr float a = 0.17883277f;
    constexpr float b = 0.28466892f;
    constexpr float c = 0.55991073f;
    return (std::exp((e - c) / a) + b) / 12.0f;
}

/// Piecewise soft highlight shoulder: linear up to knee so shadows and 18% middle gray are NEVER darkened.
inline float SoftShoulder(float lin, float knee = 0.65f, float roll = 1.15f) {
    float x = std::max(0.0f, lin);
    if (x <= knee) return x;
    return std::min(1.0f, knee + (1.0f - knee) * (1.0f - std::exp(-(x - knee) / roll)));
}

inline float LinearToSRGB(float lin) {
    float x = std::clamp(lin, 0.0f, 1.0f);
    return (x <= 0.0031308f) ? (12.92f * x) : (1.055f * std::pow(x, 1.0f / 2.4f) - 0.055f);
}

inline float LinearToRec709(float l) {
    return LinearToSRGB(SoftShoulder(l, 0.65f, 1.0f));
}

/// Soft gamut-preserving BT.2020 -> BT.709 matrix (desaturates toward luma instead of neon clipping).
inline void Bt2020To709Soft(float r, float g, float b, float& r7, float& g7, float& b7) {
    r7 =  1.6605f * r - 0.5876f * g - 0.0728f * b;
    g7 = -0.1246f * r + 1.1329f * g - 0.0083f * b;
    b7 = -0.0182f * r - 0.1006f * g + 1.1187f * b;
    float minC = std::min(r7, std::min(g7, b7));
    if (minC < 0.0f) {
        float luma = std::max(0.0f, 0.2126f * r + 0.7152f * g + 0.0722f * b);
        float denom = std::max(1e-5f, luma - minC);
        float t = std::clamp(luma / denom, 0.0f, 1.0f);
        r7 = luma + (r7 - luma) * t;
        g7 = luma + (g7 - luma) * t;
        b7 = luma + (b7 - luma) * t;
    }
    r7 = std::max(0.0f, r7);
    g7 = std::max(0.0f, g7);
    b7 = std::max(0.0f, b7);
}

/// Unified HDR / HLG / Apple Log / Log 2 -> Rec.709/sRGB display conversion (no dark mid-gray crush!).
inline void ApplyRec709Conversion(float& r, float& g, float& b, ToneMapKind kind) {
    switch (kind) {
    case ToneMapKind::AppleLog:
    case ToneMapKind::AppleLog2: {
        float lr = AppleLogToLinear(r);
        float lg = AppleLogToLinear(g);
        float lb = AppleLogToLinear(b);
        float r7 = lr, g7 = lg, b7 = lb;
        if (kind == ToneMapKind::AppleLog) {
            Bt2020To709Soft(lr, lg, lb, r7, g7, b7);
        }
        r = LinearToSRGB(SoftShoulder(r7, 0.65f, 1.25f));
        g = LinearToSRGB(SoftShoulder(g7, 0.65f, 1.25f));
        b = LinearToSRGB(SoftShoulder(b7, 0.65f, 1.25f));
        break;
    }
    case ToneMapKind::HLG: {
        // Maps 18% scene gray (~0.38 HLG) -> ~0.17 linear -> ~0.45 sRGB;
        // HLG 0.50 -> ~0.57 sRGB; diffuse white 0.75 -> ~0.87 sRGB!
        constexpr float gain = 3.5f;
        float lr = HlgToLinear(r) * gain;
        float lg = HlgToLinear(g) * gain;
        float lb = HlgToLinear(b) * gain;
        float r7, g7, b7;
        Bt2020To709Soft(lr, lg, lb, r7, g7, b7);
        r = LinearToSRGB(SoftShoulder(r7, 0.65f, 1.0f));
        g = LinearToSRGB(SoftShoulder(g7, 0.65f, 1.0f));
        b = LinearToSRGB(SoftShoulder(b7, 0.65f, 1.0f));
        break;
    }
    case ToneMapKind::StandardHDR: {
        // Non-Log Video HDR: leave shadows and midtones untouched; gentle highlight rolloff above 0.75 only.
        auto roll = [](float v) {
            float x = std::clamp(v, 0.0f, 1.0f);
            if (x <= 0.75f) return x;
            static const float kNorm = 1.0f - std::exp(-0.25f / 0.35f);
            return 0.75f + 0.25f * (1.0f - std::exp(-(x - 0.75f) / 0.35f)) / kNorm;
        };
        r = roll(r); g = roll(g); b = roll(b);
        break;
    }
    case ToneMapKind::None:
        break;
    }
}
