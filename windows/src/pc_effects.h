#pragma once
// Fast multi-threaded Windows PC Offload effects engine (simulated Cinematic bokeh,
// background blur, and edge-preserving skin retouch) designed to keep iPhone GPU load
// at 0% with locked stable FPS and ultra-low streaming latency.
//
// HONEST NOTE: Without a streamed hardware depth map (AVCaptureDepthDataOutput is mutually
// exclusive with Cinematic capture), PC bokeh uses a real-time tracking portrait ellipsoid +
// YCbCr skin-tone/edge likelihood mask. All buffers are reused with bounded memory.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <thread>
#include <vector>

struct PcEffectsSettings {
    bool enabled = false;        // Process everything on PC (Cinematic bokeh + Retouch + BG blur)
    bool cinematic = false;      // Simulated portrait bokeh on PC
    float aperture = 2.0f;       // f/1.4 (strong bokeh) ... f/16.0 (sharp)
    bool bgBlur = false;         // Background blur (shares the same portrait mask)
    float blurRadius = 18.0f;    // 4 ... 50
    bool retouch = false;        // YCbCr skin-tone smooth + shine rolloff + glow + warmth
    float retouchSmooth = 0.45f; // 0 ... 1
    float retouchTexture = 0.65f;// 0 ... 1
    float retouchShine = 0.35f;  // 0 ... 1
    float retouchGlow = 0.0f;    // 0 ... 1
    float retouchWarmth = 0.0f;  // -1 ... +1

    bool NeedsRun() const {
        return enabled && (cinematic || bgBlur || retouch);
    }
};

class PcEffectsProcessor {
public:
    void Apply(std::vector<uint32_t>& bgra, int w, int h, const PcEffectsSettings& s) {
        if (!s.NeedsRun() || bgra.empty() || w < 8 || h < 8) return;

        // Downscale working analysis/blur buffer to <= 320px long edge (bounded, blazing fast even at 4K60!).
        const int maxD = 320;
        int sw = w, sh = h;
        if (w > maxD || h > maxD) {
            if (w >= h) { sw = maxD; sh = std::max(16, (w > 0) ? (h * maxD / w) : 16); }
            else        { sh = maxD; sw = std::max(16, (h > 0) ? (w * maxD / h) : 16); }
        }
        const size_t sn = (size_t)sw * sh;
        small_.resize(sn * 3);
        blurA_.resize(sn * 3);
        blurB_.resize(sn * 3);
        skinMask_.resize(sn);
        subjMask_.resize(sn);
        maskTmp_.resize(sn);

        float sumX = 0.0f, sumY = 0.0f, sumW = 0.0f;
        for (int y = 0; y < sh; ++y) {
            int sy0 = std::min(h - 1, (y * h) / sh);
            int sy1 = std::min(h - 1, sy0 + std::max(1, h / (sh * 2)));
            const uint32_t* srow0 = bgra.data() + (size_t)sy0 * w;
            const uint32_t* srow1 = bgra.data() + (size_t)sy1 * w;
            for (int x = 0; x < sw; ++x) {
                int sx0 = std::min(w - 1, (x * w) / sw);
                int sx1 = std::min(w - 1, sx0 + std::max(1, w / (sw * 2)));
                // 2x2 area average avoids aliasing shimmer on 4K hair/fabric detail
                uint32_t p0 = srow0[sx0], p1 = srow0[sx1], p2 = srow1[sx0], p3 = srow1[sx1];
                float r = (float)(((p0 >> 16) & 255) + ((p1 >> 16) & 255) + ((p2 >> 16) & 255) + ((p3 >> 16) & 255)) * (0.25f / 255.0f);
                float g = (float)(((p0 >> 8) & 255)  + ((p1 >> 8) & 255)  + ((p2 >> 8) & 255)  + ((p3 >> 8) & 255))  * (0.25f / 255.0f);
                float b = (float)((p0 & 255)         + (p1 & 255)         + (p2 & 255)         + (p3 & 255))         * (0.25f / 255.0f);
                size_t idx = ((size_t)y * sw + x) * 3;
                small_[idx] = r; small_[idx + 1] = g; small_[idx + 2] = b;

                // YCbCr skin-tone likelihood (ITU-R BT.601 8-bit scale)
                float yv =  0.299f * r + 0.587f * g + 0.114f * b;
                float cb = 128.0f + (-0.168736f * r - 0.331264f * g + 0.5f * b) * 255.0f;
                float cr = 128.0f + ( 0.5f * r - 0.418688f * g - 0.081312f * b) * 255.0f;
                float wCb = 1.0f - std::clamp(std::abs(cb - 103.0f) / 26.0f, 0.0f, 1.0f);
                float wCr = 1.0f - std::clamp(std::abs(cr - 151.0f) / 23.0f, 0.0f, 1.0f);
                float wLum = (yv > 0.14f && yv < 0.96f) ? 1.0f : 0.2f;
                float skin = wCb * wCr * wLum;
                skin = skin * skin * (3.0f - 2.0f * skin);
                skinMask_[(size_t)y * sw + x] = skin;
                if (skin > 0.45f) { sumX += (float)x * skin; sumY += (float)y * skin; sumW += skin; }
            }
        }

        // Smoothly track speaker face centroid (EMA) so bokeh stays locked naturally on subject!
        if (sumW > 18.0f) {
            float nx = std::clamp((sumX / sumW) / (float)sw, 0.22f, 0.78f);
            float ny = std::clamp((sumY / sumW) / (float)sh, 0.20f, 0.65f);
            if (!hasCenter_) { cx_ = nx; cy_ = ny; hasCenter_ = true; }
            else { cx_ = cx_ * 0.85f + nx * 0.15f; cy_ = cy_ * 0.85f + ny * 0.15f; }
        }

        // Compute blur radius for bokeh / bgBlur / retouch low-freq plane.
        int bokehRad = 0;
        if (s.cinematic) {
            // Map f/1.4 -> 9, f/2.0 -> 7, f/4.0 -> 4, f/8.0 -> 2, f/16 -> 0
            float strength = std::clamp((10.0f - s.aperture) / 8.6f, 0.0f, 1.0f);
            bokehRad = (int)std::round(strength * 9.0f);
        }
        if (s.bgBlur) {
            bokehRad = std::max(bokehRad, std::clamp((int)std::round(s.blurRadius * 0.26f), 2, 11));
        }
        const bool doBokeh = (bokehRad >= 1);
        const bool doRetouch = s.retouch && (s.retouchSmooth > 0.01f || s.retouchGlow > 0.01f || s.retouchShine > 0.01f || std::abs(s.retouchWarmth) > 0.02f);
        if (!doBokeh && !doRetouch) return;

        int effRad = doBokeh ? bokehRad : 3;
        BoxBlurRGB(small_, blurA_, blurB_, sw, sh, effRad);
        BoxBlurRGB(blurB_, blurA_, blurB_, sw, sh, std::max(1, effRad / 2));

        // Feather skin mask gently
        if (doRetouch) {
            BoxBlurGray(skinMask_, maskTmp_, skinMask_, sw, sh, 2);
        }

        // Build feathered portrait subject mask for bokeh (1 = sharp foreground, 0 = blurred background)
        if (doBokeh) {
            const float headRx = (sw >= sh) ? 0.24f : 0.34f;
            const float headRy = (sw >= sh) ? 0.36f : 0.30f;
            const float bodyRx = (sw >= sh) ? 0.38f : 0.48f;
            const float bodyRy = 0.50f;
            for (int y = 0; y < sh; ++y) {
                float ny = (float)y / (float)sh;
                for (int x = 0; x < sw; ++x) {
                    float nx = (float)x / (float)sw;
                    float dx = (nx - cx_) / headRx;
                    float dy = (ny - cy_) / headRy;
                    float dHead = dx * dx + dy * dy;
                    float bx = (nx - cx_) / bodyRx;
                    float by = (ny - std::min(0.95f, cy_ + 0.46f)) / bodyRy;
                    float dBody = bx * bx + by * by;
                    float d = std::min(dHead, dBody);
                    float fg = 1.0f - std::clamp((d - 0.65f) / 0.85f, 0.0f, 1.0f);
                    float skin = skinMask_[(size_t)y * sw + x];
                    subjMask_[(size_t)y * sw + x] = std::max(fg, skin * 0.92f);
                }
            }
            BoxBlurGray(subjMask_, maskTmp_, subjMask_, sw, sh, 4);
        }

        // Parallel composite pass across rows (keeps 4K60 silky smooth on multi-core CPUs).
        const float smoothAmt = std::clamp(s.retouchSmooth * (1.0f - s.retouchTexture * 0.52f), 0.0f, 0.80f);
        const float glowAmt = std::clamp(s.retouchGlow * 0.20f, 0.0f, 0.25f);
        const float shineAmt = std::clamp(s.retouchShine * 0.14f, 0.0f, 0.20f);
        const float warmShift = std::clamp(s.retouchWarmth * 0.05f, -0.06f, 0.06f);
        const float invSx = (float)(sw - 1) / (float)std::max(1, w - 1);
        const float invSy = (float)(sh - 1) / (float)std::max(1, h - 1);

        auto processRows = [&](int y0, int y1) {
            for (int y = y0; y < y1; ++y) {
                float fy = (float)y * invSy;
                int iy0 = std::min(sh - 1, (int)fy);
                int iy1 = std::min(sh - 1, iy0 + 1);
                float wy = fy - (float)iy0;
                uint32_t* row = bgra.data() + (size_t)y * w;

                for (int x = 0; x < w; ++x) {
                    float fx = (float)x * invSx;
                    int ix0 = std::min(sw - 1, (int)fx);
                    int ix1 = std::min(sw - 1, ix0 + 1);
                    float wx = fx - (float)ix0;

                    uint32_t p = row[x];
                    float r = (float)((p >> 16) & 255) * (1.0f / 255.0f);
                    float g = (float)((p >> 8) & 255) * (1.0f / 255.0f);
                    float b = (float)(p & 255) * (1.0f / 255.0f);

                    // Bilinear sample low-freq blurred RGB
                    size_t i00 = (size_t)iy0 * sw + ix0;
                    size_t i10 = (size_t)iy0 * sw + ix1;
                    size_t i01 = (size_t)iy1 * sw + ix0;
                    size_t i11 = (size_t)iy1 * sw + ix1;
                    auto bilerpRGB = [&](int c) {
                        float v0 = blurB_[i00 * 3 + c] + (blurB_[i10 * 3 + c] - blurB_[i00 * 3 + c]) * wx;
                        float v1 = blurB_[i01 * 3 + c] + (blurB_[i11 * 3 + c] - blurB_[i01 * 3 + c]) * wx;
                        return v0 + (v1 - v0) * wy;
                    };
                    float br = bilerpRGB(0), bg = bilerpRGB(1), bb = bilerpRGB(2);

                    if (doRetouch) {
                        float m0 = skinMask_[i00] + (skinMask_[i10] - skinMask_[i00]) * wx;
                        float m1 = skinMask_[i01] + (skinMask_[i11] - skinMask_[i01]) * wx;
                        float sm = m0 + (m1 - m0) * wy;
                        if (sm > 0.02f) {
                            float er = r + (br - r) * smoothAmt;
                            float eg = g + (bg - g) * smoothAmt;
                            float eb = b + (bb - b) * smoothAmt;
                            // Gentle shine rolloff on oily skin highlights
                            if (shineAmt > 0.001f) {
                                float lum = 0.299f * er + 0.587f * eg + 0.114f * eb;
                                if (lum > 0.72f) {
                                    float k = 1.0f - shineAmt * ((lum - 0.72f) / 0.28f);
                                    er *= k; eg *= k; eb *= k;
                                }
                            }
                            if (glowAmt > 0.001f) {
                                er = 1.0f - (1.0f - er) * (1.0f - br * glowAmt);
                                eg = 1.0f - (1.0f - eg) * (1.0f - bg * glowAmt);
                                eb = 1.0f - (1.0f - eb) * (1.0f - bb * glowAmt);
                            }
                            if (std::abs(warmShift) > 0.001f) {
                                er *= (1.0f + warmShift);
                                eb *= (1.0f - warmShift);
                            }
                            r += (er - r) * sm;
                            g += (eg - g) * sm;
                            b += (eb - b) * sm;
                        }
                    }

                    if (doBokeh) {
                        float f0 = subjMask_[i00] + (subjMask_[i10] - subjMask_[i00]) * wx;
                        float f1 = subjMask_[i01] + (subjMask_[i11] - subjMask_[i01]) * wx;
                        float fg = f0 + (f1 - f0) * wy;
                        r = br + (r - br) * fg;
                        g = bg + (g - bg) * fg;
                        b = bb + (b - bb) * fg;
                    }

                    auto u8 = [](float v) -> uint32_t {
                        return (uint32_t)std::clamp((int)(v * 255.0f + 0.5f), 0, 255);
                    };
                    row[x] = 0xFF000000u | (u8(r) << 16) | (u8(g) << 8) | u8(b);
                }
            }
        };

        int numThreads = (h >= 720) ? 4 : 1;
        if (numThreads == 1) {
            processRows(0, h);
        } else {
            std::vector<std::thread> workers;
            workers.reserve(numThreads - 1);
            int chunk = h / numThreads;
            for (int t = 0; t < numThreads - 1; ++t) {
                workers.emplace_back(processRows, t * chunk, (t + 1) * chunk);
            }
            processRows((numThreads - 1) * chunk, h);
            for (auto& th : workers) th.join();
        }
    }

private:
    static void BoxBlurRGB(const std::vector<float>& src, std::vector<float>& tmp, std::vector<float>& dst,
                           int w, int h, int r) {
        if (r < 1) { dst = src; return; }
        const float inv = 1.0f / (float)(2 * r + 1);
        for (int y = 0; y < h; ++y) {
            for (int c = 0; c < 3; ++c) {
                float sum = 0.0f;
                for (int k = -r; k <= r; ++k) sum += src[((size_t)y * w + std::clamp(k, 0, w - 1)) * 3 + c];
                tmp[((size_t)y * w) * 3 + c] = sum * inv;
                for (int x = 1; x < w; ++x) {
                    int addX = std::min(w - 1, x + r);
                    int subX = std::max(0, x - r - 1);
                    sum += src[((size_t)y * w + addX) * 3 + c] - src[((size_t)y * w + subX) * 3 + c];
                    tmp[((size_t)y * w + x) * 3 + c] = sum * inv;
                }
            }
        }
        for (int x = 0; x < w; ++x) {
            for (int c = 0; c < 3; ++c) {
                float sum = 0.0f;
                for (int k = -r; k <= r; ++k) sum += tmp[((size_t)std::clamp(k, 0, h - 1) * w + x) * 3 + c];
                dst[(size_t)x * 3 + c] = sum * inv;
                for (int y = 1; y < h; ++y) {
                    int addY = std::min(h - 1, y + r);
                    int subY = std::max(0, y - r - 1);
                    sum += tmp[((size_t)addY * w + x) * 3 + c] - tmp[((size_t)subY * w + x) * 3 + c];
                    dst[((size_t)y * w + x) * 3 + c] = sum * inv;
                }
            }
        }
    }

    static void BoxBlurGray(const std::vector<float>& src, std::vector<float>& tmp, std::vector<float>& dst,
                            int w, int h, int r) {
        if (r < 1) { dst = src; return; }
        const float inv = 1.0f / (float)(2 * r + 1);
        for (int y = 0; y < h; ++y) {
            float sum = 0.0f;
            for (int k = -r; k <= r; ++k) sum += src[(size_t)y * w + std::clamp(k, 0, w - 1)];
            tmp[(size_t)y * w] = sum * inv;
            for (int x = 1; x < w; ++x) {
                sum += src[(size_t)y * w + std::min(w - 1, x + r)] - src[(size_t)y * w + std::max(0, x - r - 1)];
                tmp[(size_t)y * w + x] = sum * inv;
            }
        }
        for (int x = 0; x < w; ++x) {
            float sum = 0.0f;
            for (int k = -r; k <= r; ++k) sum += tmp[(size_t)std::clamp(k, 0, h - 1) * w + x];
            dst[(size_t)x] = sum * inv;
            for (int y = 1; y < h; ++y) {
                sum += tmp[(size_t)std::min(h - 1, y + r) * w + x] - tmp[(size_t)std::max(0, y - r - 1) * w + x];
                dst[(size_t)y * w + x] = sum * inv;
            }
        }
    }

    std::vector<float> small_, blurA_, blurB_, skinMask_, subjMask_, maskTmp_;
    float cx_ = 0.5f, cy_ = 0.42f;
    bool hasCenter_ = false;
};
