#pragma once
// Blackmagic-style monitoring scopes & guides (preview-only overlays: never burned into virtual cam/recording).
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>
#include "imgui.h"

struct ScopeSettings {
    bool showHistogram = false;
    bool showWaveform = false;
    bool showGrid = false;
    bool showCrosshair = false;
    bool showSafeArea = false;
    bool showTimecode = true;
    int guideAspect = 0;         // 0 Off, 1 16:9, 2 9:16, 3 2.39:1, 4 4:3, 5 1:1
    float desqueeze = 1.0f;      // 1.0, 1.33, 1.5, 1.55, 2.0 (anamorphic de-squeeze)

    bool zebraEnabled = false;
    float zebraPct = 90.0f;      // 70 ... 100 %
    bool peakingEnabled = false;
    int peakingColor = 1;        // 0 Red, 1 Green, 2 Blue, 3 White
    float peakingThresh = 32.0f; // 10 ... 90
    bool falseColor = false;
};

struct ScopeData {
    float histR[256]{};
    float histG[256]{};
    float histB[256]{};
    float histY[256]{};
    // Compact 128 x 64 waveform density buffer
    uint8_t wave[64][128]{};
    bool valid = false;

    void Compute(const uint32_t* bgra, int w, int h) {
        memset(histR, 0, sizeof(histR));
        memset(histG, 0, sizeof(histG));
        memset(histB, 0, sizeof(histB));
        memset(histY, 0, sizeof(histY));
        memset(wave, 0, sizeof(wave));
        if (!bgra || w < 2 || h < 2) { valid = false; return; }
        int stepY = std::max(1, h / 180);
        int stepX = std::max(1, w / 256);
        float maxH = 1.0f;
        for (int y = 0; y < h; y += stepY) {
            const uint32_t* row = bgra + (size_t)y * w;
            for (int x = 0; x < w; x += stepX) {
                uint32_t p = row[x];
                int r = (p >> 16) & 255, g = (p >> 8) & 255, b = p & 255;
                int l = (r * 77 + g * 150 + b * 29) >> 8;
                histR[r] += 1; histG[g] += 1; histB[b] += 1; histY[l] += 1;
                maxH = std::max(maxH, histY[l]);
                int wx = (x * 127) / std::max(1, w - 1);
                int wy = 63 - ((l * 63) / 255);
                if (wave[wy][wx] < 250) wave[wy][wx] += 4;
            }
        }
        float inv = 1.0f / maxH;
        for (int i = 0; i < 256; ++i) {
            histR[i] = std::min(1.0f, histR[i] * inv);
            histG[i] = std::min(1.0f, histG[i] * inv);
            histB[i] = std::min(1.0f, histB[i] * inv);
            histY[i] = std::min(1.0f, histY[i] * inv);
        }
        valid = true;
    }
};

/// Applies preview-only exposure/focus assist filters (false color, zebra stripes, focus peaking).
inline void ApplyPreviewAssist(const uint32_t* src, uint32_t* dst, int w, int h, const ScopeSettings& sc) {
    if (!sc.falseColor && !sc.zebraEnabled && !sc.peakingEnabled) {
        memcpy(dst, src, (size_t)w * h * 4);
        return;
    }
    int zThresh = (int)(sc.zebraPct * 2.55f);
    uint32_t pkCol = (sc.peakingColor == 0) ? 0xFFFF3030u :
                     (sc.peakingColor == 1) ? 0xFF30FF60u :
                     (sc.peakingColor == 2) ? 0xFF38A8FFu : 0xFFFFFFFFu;
    int pkT = (int)sc.peakingThresh;

    for (int y = 0; y < h; ++y) {
        const uint32_t* row = src + (size_t)y * w;
        uint32_t* out = dst + (size_t)y * w;
        for (int x = 0; x < w; ++x) {
            uint32_t p = row[x];
            int r = (p >> 16) & 255, g = (p >> 8) & 255, b = p & 255;
            int l = (r * 77 + g * 150 + b * 29) >> 8;

            if (sc.falseColor) {
                // Classic Blackmagic/ARRI IRE false color bands
                if (l < 14)       p = 0xFF4A0080u; // crushed black (purple)
                else if (l < 38)  p = 0xFF0040D0u; // deep shadow (blue)
                else if (l < 76)  p = 0xFF00B8B8u; // shadow (cyan)
                else if (l < 118) p = 0xFF40B040u; // middle gray (green)
                else if (l < 158) p = 0xFF969696u; // neutral mid
                else if (l < 192) p = 0xFFF090B8u; // skin tone (pink)
                else if (l < 228) p = 0xFFF0E030u; // bright highlight (yellow)
                else              p = 0xFFFF2828u; // clipped (red)
            }
            if (sc.zebraEnabled && l >= zThresh && (((x + y) >> 3) & 1) == 0) {
                p = 0xFFFFFFFFu;
            }
            if (sc.peakingEnabled && x > 0 && x + 1 < w && y > 0 && y + 1 < h) {
                auto lum = [&](int ox, int oy) {
                    uint32_t q = src[(size_t)oy * w + ox];
                    return (int)(((q >> 16) & 255) * 77 + ((q >> 8) & 255) * 150 + (q & 255) * 29) >> 8;
                };
                int gx = std::abs(lum(x + 1, y) - lum(x - 1, y));
                int gy = std::abs(lum(x, y + 1) - lum(x, y - 1));
                if (gx + gy > pkT) p = pkCol;
            }
            out[x] = p | 0xFF000000u;
        }
    }
}

inline void DrawScopesPanels(const ScopeData& sd, const ScopeSettings& sc) {
    if (!sd.valid) return;
    if (sc.showHistogram) {
        ImVec2 sz(ImGui::GetContentRegionAvail().x, 90.0f);
        ImVec2 p0 = ImGui::GetCursorScreenPos();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(p0, ImVec2(p0.x + sz.x, p0.y + sz.y), IM_COL32(14, 14, 18, 235), 6.0f);
        dl->AddRect(p0, ImVec2(p0.x + sz.x, p0.y + sz.y), IM_COL32(60, 60, 74, 255), 6.0f);
        auto plot = [&](const float* bins, ImU32 col) {
            for (int i = 0; i < 255; ++i) {
                float x0 = p0.x + (i / 255.0f) * sz.x;
                float x1 = p0.x + ((i + 1) / 255.0f) * sz.x;
                float y0 = p0.y + sz.y - 4 - bins[i] * (sz.y - 10);
                float y1 = p0.y + sz.y - 4 - bins[i + 1] * (sz.y - 10);
                dl->AddLine(ImVec2(x0, y0), ImVec2(x1, y1), col, 1.5f);
            }
        };
        plot(sd.histR, IM_COL32(255, 80, 80, 180));
        plot(sd.histG, IM_COL32(80, 230, 110, 180));
        plot(sd.histB, IM_COL32(90, 155, 255, 180));
        plot(sd.histY, IM_COL32(240, 240, 245, 210));
        dl->AddText(ImVec2(p0.x + 6, p0.y + 3), IM_COL32(180, 180, 195, 220), "Histogram (RGB + Luma)");
        ImGui::Dummy(sz);
    }
    if (sc.showWaveform) {
        ImVec2 sz(ImGui::GetContentRegionAvail().x, 96.0f);
        ImVec2 p0 = ImGui::GetCursorScreenPos();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(p0, ImVec2(p0.x + sz.x, p0.y + sz.y), IM_COL32(14, 14, 18, 235), 6.0f);
        dl->AddRect(p0, ImVec2(p0.x + sz.x, p0.y + sz.y), IM_COL32(60, 60, 74, 255), 6.0f);
        float cw = sz.x / 128.0f, ch = sz.y / 64.0f;
        for (int y = 0; y < 64; ++y) {
            for (int x = 0; x < 128; ++x) {
                uint8_t v = sd.wave[y][x];
                if (v < 3) continue;
                dl->AddRectFilled(
                    ImVec2(p0.x + x * cw, p0.y + y * ch),
                    ImVec2(p0.x + (x + 1) * cw, p0.y + (y + 1) * ch),
                    IM_COL32(120, 245, 165, std::min(255, (int)v * 3))
                );
            }
        }
        dl->AddText(ImVec2(p0.x + 6, p0.y + 3), IM_COL32(180, 180, 195, 220), "Waveform (IRE)");
        ImGui::Dummy(sz);
    }
}

inline void DrawGuidesOverPreview(ImDrawList* dl, ImVec2 p0, ImVec2 p1, const ScopeSettings& sc, double elapsedSec) {
    float w = p1.x - p0.x, h = p1.y - p0.y;
    if (w < 10 || h < 10) return;
    if (sc.showGrid) {
        for (int i = 1; i <= 2; ++i) {
            float x = p0.x + w * i / 3.0f, y = p0.y + h * i / 3.0f;
            dl->AddLine(ImVec2(x, p0.y), ImVec2(x, p1.y), IM_COL32(255, 255, 255, 110), 1.0f);
            dl->AddLine(ImVec2(p0.x, y), ImVec2(p1.x, y), IM_COL32(255, 255, 255, 110), 1.0f);
        }
    }
    if (sc.showSafeArea) {
        dl->AddRect(ImVec2(p0.x + w * 0.05f, p0.y + h * 0.05f), ImVec2(p1.x - w * 0.05f, p1.y - h * 0.05f), IM_COL32(255, 255, 255, 90), 0, 0, 1.0f);
        dl->AddRect(ImVec2(p0.x + w * 0.10f, p0.y + h * 0.10f), ImVec2(p1.x - w * 0.10f, p1.y - h * 0.10f), IM_COL32(255, 255, 255, 65), 0, 0, 1.0f);
    }
    if (sc.showCrosshair) {
        float cx = (p0.x + p1.x) * 0.5f, cy = (p0.y + p1.y) * 0.5f;
        dl->AddLine(ImVec2(cx - 12, cy), ImVec2(cx + 12, cy), IM_COL32(255, 255, 255, 175), 1.5f);
        dl->AddLine(ImVec2(cx, cy - 12), ImVec2(cx, cy + 12), IM_COL32(255, 255, 255, 175), 1.5f);
    }
    if (sc.guideAspect > 0) {
        static const float kRatios[] = {0, 16.0f / 9.0f, 9.0f / 16.0f, 2.39f, 4.0f / 3.0f, 1.0f};
        float r = kRatios[std::min(sc.guideAspect, 5)];
        float gw = std::min(w, h * r), gh = gw / r;
        float gx = p0.x + (w - gw) * 0.5f, gy = p0.y + (h - gh) * 0.5f;
        dl->AddRect(ImVec2(gx, gy), ImVec2(gx + gw, gy + gh), IM_COL32(255, 215, 70, 200), 0, 0, 1.5f);
    }
    if (sc.showTimecode) {
        int tot = (int)elapsedSec;
        int hh = tot / 3600, mm = (tot / 60) % 60, ss = tot % 60, ff = (int)((elapsedSec - tot) * 30) % 30;
        char tc[32]; snprintf(tc, sizeof(tc), "%02d:%02d:%02d:%02d", hh, mm, ss, ff);
        ImVec2 tp(p0.x + 12, p1.y - 26);
        dl->AddRectFilled(ImVec2(tp.x - 5, tp.y - 2), ImVec2(tp.x + 92, tp.y + 18), IM_COL32(0, 0, 0, 165), 4.0f);
        dl->AddText(tp, IM_COL32(245, 245, 250, 235), tc);
    }
}
