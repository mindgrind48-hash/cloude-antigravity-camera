#pragma once
// Camo Studio-style Scene, Overlay, Privacy Card, PC LUT / Tone-Map, and Presets engine.
#include <windows.h>
#include <shlobj.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>
#include "stb_image.h"
#include "json_mini.h"

struct Lut3D {
    int size = 0;
    std::vector<float> rgb; // size^3 * 3
    std::string name;

    bool LoadCube(const std::string& path) {
        std::ifstream f(js::Utf8ToWide(path));
        if (!f) return false;
        int n = 0;
        std::vector<float> vals;
        std::string line;
        while (std::getline(f, line)) {
            auto hash = line.find('#');
            if (hash != std::string::npos) line.resize(hash);
            std::istringstream iss(line);
            std::string tok;
            if (!(iss >> tok)) continue;
            if (tok == "LUT_3D_SIZE") { iss >> n; vals.reserve((size_t)n * n * n * 3); continue; }
            if (isalpha((unsigned char)tok[0])) continue;
            float r = (float)atof(tok.c_str()), g = 0, b = 0;
            if (iss >> g >> b) { vals.push_back(r); vals.push_back(g); vals.push_back(b); }
        }
        if (n < 2 || vals.size() != (size_t)n * n * n * 3) return false;
        size = n; rgb.swap(vals);
        auto slash = path.find_last_of("\\/");
        name = (slash == std::string::npos) ? path : path.substr(slash + 1);
        return true;
    }

    void Clear() { size = 0; rgb.clear(); name.clear(); }

    void Sample(float r, float g, float b, float& or_, float& og, float& ob) const {
        if (size < 2) { or_ = r; og = g; ob = b; return; }
        float s = (float)(size - 1);
        int ri = std::max(0, std::min(size - 1, (int)(r * s + 0.5f)));
        int gi = std::max(0, std::min(size - 1, (int)(g * s + 0.5f)));
        int bi = std::max(0, std::min(size - 1, (int)(b * s + 0.5f)));
        size_t idx = ((size_t)(bi * size + gi) * size + ri) * 3;
        or_ = rgb[idx]; og = rgb[idx + 1]; ob = rgb[idx + 2];
    }
};

enum OverlayKind { OVL_TEXT = 0, OVL_LOWER_THIRD = 1, OVL_IMAGE = 2 };

struct OverlayItem {
    OverlayKind kind = OVL_TEXT;
    bool visible = true;
    std::string label = "Text";
    std::string text = "CloudeCam Studio";
    std::string subtext = "Live from iPhone";
    std::string imagePath;
    float x = 0.08f, y = 0.80f;  // normalized top-left [0..1]
    float scale = 1.0f;          // 0.3 ... 2.5
    float opacity = 0.95f;
    float color[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    float bgColor[4] = {0.06f, 0.07f, 0.10f, 0.78f};

    // Cached rendered BGRA sprite (premultiplied-friendly alpha in A byte)
    std::vector<uint32_t> cache;
    int cw = 0, ch = 0;
    std::string cacheKey;

    bool EnsureSprite() {
        char keyBuf[512];
        snprintf(keyBuf, sizeof(keyBuf), "%d|%s|%s|%s|%.2f|%02x%02x%02x|%02x%02x%02x%02x",
                 (int)kind, text.c_str(), subtext.c_str(), imagePath.c_str(), scale,
                 (int)(color[0]*255), (int)(color[1]*255), (int)(color[2]*255),
                 (int)(bgColor[0]*255), (int)(bgColor[1]*255), (int)(bgColor[2]*255), (int)(bgColor[3]*255));
        if (cacheKey == keyBuf && !cache.empty()) return true;
        cacheKey = keyBuf;
        cache.clear(); cw = ch = 0;

        if (kind == OVL_IMAGE) {
            if (imagePath.empty()) return false;
            int iw = 0, ih = 0, ic = 0;
            FILE* fp = _wfopen(js::Utf8ToWide(imagePath).c_str(), L"rb");
            if (!fp) return false;
            unsigned char* data = stbi_load_from_file(fp, &iw, &ih, &ic, 4);
            fclose(fp);
            if (!data || iw <= 0 || ih <= 0) return false;
            float maxW = 240.0f * scale;
            float sc = (iw > maxW) ? (maxW / iw) : scale;
            cw = std::max(4, (int)(iw * sc));
            ch = std::max(4, (int)(ih * sc));
            cache.resize((size_t)cw * ch);
            for (int y = 0; y < ch; ++y) {
                int sy = std::min(ih - 1, (y * ih) / ch);
                for (int x = 0; x < cw; ++x) {
                    int sx = std::min(iw - 1, (x * iw) / cw);
                    const unsigned char* p = data + ((size_t)sy * iw + sx) * 4;
                    cache[(size_t)y * cw + x] = ((uint32_t)p[3] << 24) | ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];
                }
            }
            stbi_image_free(data);
            return true;
        }

        // Render razor-sharp Unicode text / Lower-Third banner using GDI DIB
        int fontPx = (int)std::max(14.0f, 26.0f * scale);
        int subPx = (int)std::max(10.0f, 16.0f * scale);
        cw = (int)(kind == OVL_LOWER_THIRD ? std::max(260.0f, 380.0f * scale) : std::max(160.0f, 340.0f * scale));
        ch = (int)(kind == OVL_LOWER_THIRD ? (fontPx + subPx + 26) : (fontPx + 18));
        cw = std::min(960, cw); ch = std::min(240, ch);

        HDC mem = CreateCompatibleDC(nullptr);
        BITMAPINFO bi{};
        bi.bmiHeader = { sizeof(BITMAPINFOHEADER), cw, -ch, 1, 32, BI_RGB };
        void* bits = nullptr;
        HBITMAP bmp = CreateDIBSection(mem, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!bmp || !bits) { if (bmp) DeleteObject(bmp); DeleteDC(mem); return false; }
        HGDIOBJ oldB = SelectObject(mem, bmp);
        memset(bits, 0, (size_t)cw * ch * 4);

        HFONT f1 = CreateFontW(-fontPx, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe UI");
        HFONT f2 = CreateFontW(-subPx, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe UI");
        SetBkMode(mem, TRANSPARENT);
        SetTextColor(mem, RGB((int)(color[0]*255), (int)(color[1]*255), (int)(color[2]*255)));

        // Draw text onto black mask; non-black pixels get full alpha over optional banner
        RECT r1{ kind == OVL_LOWER_THIRD ? 16 : 8, 6, cw - 8, 6 + fontPx + 6 };
        SelectObject(mem, f1);
        std::wstring wt = js::Utf8ToWide(text);
        DrawTextW(mem, wt.c_str(), -1, &r1, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        if (kind == OVL_LOWER_THIRD && !subtext.empty()) {
            RECT r2{ 16, fontPx + 10, cw - 8, ch - 4 };
            SelectObject(mem, f2);
            std::wstring ws = js::Utf8ToWide(subtext);
            DrawTextW(mem, ws.c_str(), -1, &r2, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        }

        cache.resize((size_t)cw * ch);
        const uint32_t* src = reinterpret_cast<const uint32_t*>(bits);
        uint8_t brA = (uint8_t)(bgColor[3] * 255);
        uint8_t brR = (uint8_t)(bgColor[0] * 255), brG = (uint8_t)(bgColor[1] * 255), brB = (uint8_t)(bgColor[2] * 255);
        uint32_t bgPx = ((uint32_t)brA << 24) | ((uint32_t)brR << 16) | ((uint32_t)brG << 8) | brB;
        uint32_t barPx = 0xFF3898FFu; // crisp lower-third left accent bar

        for (int y = 0; y < ch; ++y) {
            for (int x = 0; x < cw; ++x) {
                uint32_t t = src[(size_t)y * cw + x];
                int tr = (t >> 16) & 255, tg = (t >> 8) & 255, tb = t & 255;
                int lum = std::max(tr, std::max(tg, tb));
                if (lum > 18) {
                    cache[(size_t)y * cw + x] = ((uint32_t)std::min(255, lum + 30) << 24) | (t & 0xFFFFFFu);
                } else if (kind == OVL_LOWER_THIRD) {
                    cache[(size_t)y * cw + x] = (x < 5) ? barPx : bgPx;
                } else {
                    cache[(size_t)y * cw + x] = 0;
                }
            }
        }
        DeleteObject(f1); DeleteObject(f2);
        SelectObject(mem, oldB); DeleteObject(bmp); DeleteDC(mem);
        return true;
    }
};

struct PcColorSettings {
    bool enabled = false;        // PC-side grading (useful when phone streams Raw Passthrough Log!)
    bool toneMapLog = false;     // Convert HDR / HLG / Apple Log / Log 2 -> Rec.709 on PC
    std::string activeProfile = "srgb";
    float exposure = 0.0f;       // -2 ... +2
    float contrast = 1.0f;       // 0.5 ... 1.8
    float saturation = 1.0f;     // 0 ... 2.0
    float warmth = 0.0f;         // -1 ... +1
    float vignette = 0.0f;       // 0 ... 1.0
    float lutIntensity = 1.0f;   // 0 ... 1.0
    Lut3D lut;
};

struct SceneState {
    bool privacyCard = false;
    std::string privacyTitle = "Be Right Back";
    float privacyBg[3] = {0.06f, 0.06f, 0.09f};
    bool pipEnabled = false;
    float pipX = 0.72f, pipY = 0.70f, pipScale = 0.24f;
    std::vector<OverlayItem> overlays;
    PcColorSettings color;
    OverlayItem privacyCache;

    bool NeedsCompose() const {
        if (privacyCard || pipEnabled || color.enabled || color.toneMapLog || color.lut.size >= 2) return true;
        for (const auto& o : overlays) if (o.visible) return true;
        return false;
    }

    void Apply(std::vector<uint32_t>& bgra, int w, int h,
               const uint32_t* pipPx = nullptr, int pipW = 0, int pipH = 0) {
        if (bgra.empty() || w < 2 || h < 2) return;

        if (privacyCard) {
            uint32_t bg = 0xFF000000u |
                          ((uint32_t)(privacyBg[0] * 255) << 16) |
                          ((uint32_t)(privacyBg[1] * 255) << 8) |
                          (uint32_t)(privacyBg[2] * 255);
            std::fill(bgra.begin(), bgra.end(), bg);
            privacyCache.kind = OVL_TEXT;
            privacyCache.text = privacyTitle;
            privacyCache.scale = 1.4f;
            if (privacyCache.EnsureSprite()) {
                BlendSprite(bgra.data(), w, h, privacyCache.cache.data(), privacyCache.cw, privacyCache.ch,
                            (w - privacyCache.cw) / 2, (h - privacyCache.ch) / 2, 1.0f);
            }
            return;
        }

        // PC-side Apple Log tone-map / color grade / 3D LUT
        if (color.enabled || color.toneMapLog || color.lut.size >= 2) {
            float expMul = std::pow(2.0f, color.exposure);
            bool hasLut = (color.lut.size >= 2 && color.lutIntensity > 0.01f);
            float cx = w * 0.5f, cy = h * 0.5f;
            float invMax = 1.0f / std::max(1.0f, cx * cx + cy * cy);
            for (int y = 0; y < h; ++y) {
                uint32_t* row = bgra.data() + (size_t)y * w;
                float dy = (y - cy);
                for (int x = 0; x < w; ++x) {
                    uint32_t p = row[x];
                    float r = ((p >> 16) & 255) / 255.0f;
                    float g = ((p >> 8) & 255) / 255.0f;
                    float b = (p & 255) / 255.0f;

                    if (color.toneMapLog) {
                        // Accurate HDR / HLG / Apple Log -> Rec.709 conversion for Virtual Cam & MP4 recording
                        if (color.activeProfile == "hlg" || color.activeProfile == "dv") {
                            auto hlgLin = [](float e) {
                                e = std::clamp(e, 0.0f, 1.0f);
                                return (e <= 0.5f) ? (e * e / 3.0f) : ((std::exp((e - 0.55991073f) / 0.17883277f) + 0.28466892f) / 12.0f);
                            };
                            auto lin709 = [](float l) {
                                l = std::max(0.0f, l);
                                l = std::min(1.0f, l / (1.0f + 0.35f * l));
                                return (l < 0.018f) ? (4.5f * l) : (1.099f * std::pow(l, 0.45f) - 0.099f);
                            };
                            float lr = hlgLin(r) * 1.85f, lg = hlgLin(g) * 1.85f, lb = hlgLin(b) * 1.85f;
                            r = lin709( 1.6605f * lr - 0.5876f * lg - 0.0728f * lb);
                            g = lin709(-0.1246f * lr + 1.1329f * lg - 0.0083f * lb);
                            b = lin709(-0.0182f * lr - 0.1006f * lg + 1.1187f * lb);
                        } else if (color.activeProfile == "hdr") {
                            auto shoulder = [](float v) {
                                v = std::clamp(v, 0.0f, 1.0f);
                                float s = v / (0.82f + 0.18f * v);
                                return std::clamp(s * (0.94f + 0.06f * s), 0.0f, 1.0f);
                            };
                            r = shoulder(r); g = shoulder(g); b = shoulder(b);
                        } else {
                            auto logCurve = [](float v) {
                                v = std::max(0.0f, std::min(1.0f, (v - 0.06f) / 0.86f));
                                return v * v * (3.0f - 2.0f * v);
                            };
                            r = logCurve(r); g = logCurve(g); b = logCurve(b);
                            float lum = r * 0.2627f + g * 0.6780f + b * 0.0593f;
                            r = lum + (r - lum) * 1.24f; g = lum + (g - lum) * 1.24f; b = lum + (b - lum) * 1.24f;
                        }
                    }
                    if (hasLut) {
                        float lr, lg, lb;
                        color.lut.Sample(std::clamp(r, 0.0f, 1.0f), std::clamp(g, 0.0f, 1.0f), std::clamp(b, 0.0f, 1.0f), lr, lg, lb);
                        float t = color.lutIntensity;
                        r = r + (lr - r) * t; g = g + (lg - g) * t; b = b + (lb - b) * t;
                    }
                    if (color.enabled) {
                        r *= expMul; g *= expMul; b *= expMul;
                        r += color.warmth * 0.08f; b -= color.warmth * 0.08f;
                        r = (r - 0.5f) * color.contrast + 0.5f;
                        g = (g - 0.5f) * color.contrast + 0.5f;
                        b = (b - 0.5f) * color.contrast + 0.5f;
                        float l = r * 0.299f + g * 0.587f + b * 0.114f;
                        r = l + (r - l) * color.saturation;
                        g = l + (g - l) * color.saturation;
                        b = l + (b - l) * color.saturation;
                        if (color.vignette > 0.01f) {
                            float dx = (x - cx);
                            float vf = 1.0f - color.vignette * 0.65f * ((dx * dx + dy * dy) * invMax);
                            vf = std::max(0.0f, vf);
                            r *= vf; g *= vf; b *= vf;
                        }
                    }
                    auto u8 = [](float v) -> uint32_t { return (uint32_t)std::max(0.0f, std::min(255.0f, v * 255.0f)); };
                    row[x] = 0xFF000000u | (u8(r) << 16) | (u8(g) << 8) | u8(b);
                }
            }
        }

        // Picture-in-Picture secondary PC webcam
        if (pipEnabled && pipPx && pipW >= 2 && pipH >= 2) {
            int pw = std::max(40, (int)(w * pipScale));
            int ph = std::max(30, (pw * pipH) / pipW);
            int ox = (int)(pipX * w), oy = (int)(pipY * h);
            for (int y = 0; y < ph; ++y) {
                int dy = oy + y; if (dy < 0 || dy >= h) continue;
                int sy = (y * pipH) / ph;
                for (int x = 0; x < pw; ++x) {
                    int dx = ox + x; if (dx < 0 || dx >= w) continue;
                    bool border = (x < 2 || y < 2 || x >= pw - 2 || y >= ph - 2);
                    if (border) { bgra[(size_t)dy * w + dx] = 0xFFFFFFFFu; continue; }
                    int sx = (x * pipW) / pw;
                    bgra[(size_t)dy * w + dx] = pipPx[(size_t)sy * pipW + sx] | 0xFF000000u;
                }
            }
        }

        // Text / Lower-Thirds / Image Logo overlays
        for (auto& o : overlays) {
            if (!o.visible) continue;
            if (!o.EnsureSprite()) continue;
            int ox = (int)(o.x * w);
            int oy = (int)(o.y * h);
            BlendSprite(bgra.data(), w, h, o.cache.data(), o.cw, o.ch, ox, oy, o.opacity);
        }
    }

    static void BlendSprite(uint32_t* dst, int dw, int dh, const uint32_t* src, int sw, int sh, int ox, int oy, float opacity) {
        for (int y = 0; y < sh; ++y) {
            int dy = oy + y; if (dy < 0 || dy >= dh) continue;
            uint32_t* drow = dst + (size_t)dy * dw;
            const uint32_t* srow = src + (size_t)y * sw;
            for (int x = 0; x < sw; ++x) {
                int dx = ox + x; if (dx < 0 || dx >= dw) continue;
                uint32_t sp = srow[x];
                int sa = (int)(((sp >> 24) & 255) * opacity);
                if (sa == 0) continue;
                uint32_t dp = drow[dx];
                int inv = 255 - sa;
                int r = (((sp >> 16) & 255) * sa + ((dp >> 16) & 255) * inv) >> 8;
                int g = (((sp >> 8) & 255) * sa + ((dp >> 8) & 255) * inv) >> 8;
                int b = ((sp & 255) * sa + (dp & 255) * inv) >> 8;
                drow[dx] = 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
            }
        }
    }
};

struct PresetEntry {
    std::string name;
    std::string json; // phone remote settings JSON array/object
};

inline std::wstring PresetsPath() {
    wchar_t dir[MAX_PATH] = {};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, 0, dir))) {
        std::wstring d = std::wstring(dir) + L"\\CloudeCam";
        CreateDirectoryW(d.c_str(), nullptr);
        return d + L"\\presets.txt";
    }
    return L"presets.txt";
}

inline std::vector<PresetEntry> LoadUserPresets() {
    std::vector<PresetEntry> out;
    std::ifstream f(PresetsPath());
    std::string line;
    while (std::getline(f, line)) {
        auto tab = line.find('\t');
        if (tab != std::string::npos) out.push_back({ line.substr(0, tab), line.substr(tab + 1) });
    }
    return out;
}

inline void SaveUserPresets(const std::vector<PresetEntry>& list) {
    std::ofstream f(PresetsPath(), std::ios::trunc);
    for (const auto& p : list) f << p.name << "\t" << p.json << "\n";
}
