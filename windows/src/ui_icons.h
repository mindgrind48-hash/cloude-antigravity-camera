#pragma once
// Crisp DPI-independent vector icons drawn with ImDrawList (zero missing glyph boxes at 100%-200% DPI).
#include <algorithm>
#include <cmath>
#include <string>
#include "imgui.h"

namespace icons {

enum class Kind {
    Aperture,
    Camera,
    Color,
    Effects,
    Audio,
    Scenes,
    Scopes,
    Record,
    Presets,
    Snap,
    Privacy,
    Pause,
    Play,
    Inspector,
    Diag,
    Info,
    Alert,
    MonitorOff,
    Phone
};

inline void Draw(ImDrawList* dl, Kind k, ImVec2 center, float size, ImU32 col) {
    const float r = size * 0.44f;
    const float t = (size >= 20.0f) ? 1.85f : 1.55f;
    const float cx = center.x, cy = center.y;

    switch (k) {
    case Kind::Aperture: {
        dl->AddCircle(center, r, col, 24, t);
        dl->AddCircle(center, r * 0.34f, col, 16, t);
        for (int i = 0; i < 6; ++i) {
            float a = i * (3.1415926f / 3.0f);
            float a2 = a + 0.85f;
            dl->AddLine(ImVec2(cx + std::cos(a) * r * 0.34f, cy + std::sin(a) * r * 0.34f),
                        ImVec2(cx + std::cos(a2) * r * 0.96f, cy + std::sin(a2) * r * 0.96f), col, t * 0.8f);
        }
        break;
    }
    case Kind::Camera: {
        float w = r * 1.45f, h = r * 1.05f;
        dl->AddRect(ImVec2(cx - w, cy - h * 0.7f), ImVec2(cx + w * 0.45f, cy + h * 0.8f), col, r * 0.28f, 0, t);
        ImVec2 tri[3] = {
            ImVec2(cx + w * 0.45f, cy - h * 0.20f),
            ImVec2(cx + w * 1.02f, cy - h * 0.58f),
            ImVec2(cx + w * 1.02f, cy + h * 0.65f)
        };
        ImVec2 quad[4] = {
            tri[0], tri[1], tri[2],
            ImVec2(cx + w * 0.45f, cy + h * 0.30f)
        };
        dl->AddPolyline(quad, 4, col, ImDrawFlags_Closed, t);
        break;
    }
    case Kind::Color: {
        dl->AddCircle(center, r, col, 24, t);
        dl->AddCircleFilled(ImVec2(cx - r * 0.34f, cy - r * 0.24f), r * 0.17f, col);
        dl->AddCircleFilled(ImVec2(cx + r * 0.28f, cy - r * 0.28f), r * 0.17f, col);
        dl->AddCircleFilled(ImVec2(cx - r * 0.26f, cy + r * 0.34f), r * 0.17f, col);
        dl->AddCircleFilled(ImVec2(cx + r * 0.34f, cy + r * 0.22f), r * 0.17f, col);
        break;
    }
    case Kind::Effects: {
        // 4-point sparkle + small accent star (Retouch / BG Effects)
        ImVec2 star[8] = {
            ImVec2(cx, cy - r), ImVec2(cx + r * 0.24f, cy - r * 0.24f),
            ImVec2(cx + r, cy), ImVec2(cx + r * 0.24f, cy + r * 0.24f),
            ImVec2(cx, cy + r), ImVec2(cx - r * 0.24f, cy + r * 0.24f),
            ImVec2(cx - r, cy), ImVec2(cx - r * 0.24f, cy - r * 0.24f)
        };
        dl->AddPolyline(star, 8, col, ImDrawFlags_Closed, t * 0.9f);
        break;
    }
    case Kind::Audio: {
        dl->AddRect(ImVec2(cx - r * 0.36f, cy - r * 0.92f), ImVec2(cx + r * 0.36f, cy + r * 0.20f), col, r * 0.36f, 0, t);
        dl->PathArcTo(ImVec2(cx, cy - r * 0.05f), r * 0.68f, 0.0f, 3.1415926f, 16);
        dl->PathStroke(col, 0, t);
        dl->AddLine(ImVec2(cx, cy + r * 0.63f), ImVec2(cx, cy + r * 0.98f), col, t);
        dl->AddLine(ImVec2(cx - r * 0.42f, cy + r * 0.98f), ImVec2(cx + r * 0.42f, cy + r * 0.98f), col, t);
        break;
    }
    case Kind::Scenes: {
        float w = r * 0.95f;
        for (int i = -1; i <= 1; ++i) {
            float oy = i * r * 0.44f;
            ImVec2 pts[4] = {
                ImVec2(cx, cy + oy - r * 0.30f),
                ImVec2(cx + w, cy + oy),
                ImVec2(cx, cy + oy + r * 0.30f),
                ImVec2(cx - w, cy + oy)
            };
            dl->AddPolyline(pts, 4, col, ImDrawFlags_Closed, t * 0.9f);
        }
        break;
    }
    case Kind::Scopes: {
        ImVec2 pts[6] = {
            ImVec2(cx - r, cy + r * 0.1f),
            ImVec2(cx - r * 0.48f, cy + r * 0.1f),
            ImVec2(cx - r * 0.20f, cy - r * 0.78f),
            ImVec2(cx + r * 0.18f, cy + r * 0.78f),
            ImVec2(cx + r * 0.48f, cy + r * 0.1f),
            ImVec2(cx + r, cy + r * 0.1f)
        };
        dl->AddPolyline(pts, 6, col, 0, t);
        break;
    }
    case Kind::Record: {
        dl->AddCircle(center, r, col, 24, t);
        dl->AddCircleFilled(center, r * 0.50f, col);
        break;
    }
    case Kind::Presets: {
        for (int i = -1; i <= 1; ++i) {
            float y = cy + i * r * 0.58f;
            dl->AddLine(ImVec2(cx - r, y), ImVec2(cx + r, y), col, t * 0.9f);
            float kx = cx + ((i == 0) ? r * 0.32f : (i < 0 ? -r * 0.35f : -r * 0.10f));
            dl->AddCircleFilled(ImVec2(kx, y), r * 0.22f, col);
        }
        break;
    }
    case Kind::Snap: {
        dl->AddRect(ImVec2(cx - r, cy - r * 0.65f), ImVec2(cx + r, cy + r * 0.80f), col, r * 0.22f, 0, t);
        dl->AddLine(ImVec2(cx - r * 0.40f, cy - r * 0.65f), ImVec2(cx - r * 0.22f, cy - r * 0.95f), col, t);
        dl->AddLine(ImVec2(cx - r * 0.22f, cy - r * 0.95f), ImVec2(cx + r * 0.22f, cy - r * 0.95f), col, t);
        dl->AddLine(ImVec2(cx + r * 0.22f, cy - r * 0.95f), ImVec2(cx + r * 0.40f, cy - r * 0.65f), col, t);
        dl->AddCircle(ImVec2(cx, cy + r * 0.08f), r * 0.36f, col, 20, t);
        break;
    }
    case Kind::Privacy: {
        ImVec2 pts[5] = {
            ImVec2(cx, cy - r * 0.95f),
            ImVec2(cx + r * 0.82f, cy - r * 0.55f),
            ImVec2(cx + r * 0.68f, cy + r * 0.32f),
            ImVec2(cx, cy + r * 0.98f),
            ImVec2(cx - r * 0.68f, cy + r * 0.32f)
        };
        ImVec2 poly[6] = { pts[0], pts[1], pts[2], pts[3], pts[4], ImVec2(cx - r * 0.82f, cy - r * 0.55f) };
        dl->AddPolyline(poly, 6, col, ImDrawFlags_Closed, t);
        break;
    }
    case Kind::Pause: {
        dl->AddRectFilled(ImVec2(cx - r * 0.58f, cy - r * 0.72f), ImVec2(cx - r * 0.16f, cy + r * 0.72f), col, 1.5f);
        dl->AddRectFilled(ImVec2(cx + r * 0.16f, cy - r * 0.72f), ImVec2(cx + r * 0.58f, cy + r * 0.72f), col, 1.5f);
        break;
    }
    case Kind::Play: {
        ImVec2 tri[3] = {
            ImVec2(cx - r * 0.45f, cy - r * 0.75f),
            ImVec2(cx + r * 0.72f, cy),
            ImVec2(cx - r * 0.45f, cy + r * 0.75f)
        };
        dl->AddTriangleFilled(tri[0], tri[1], tri[2], col);
        break;
    }
    case Kind::Inspector: {
        dl->AddRect(ImVec2(cx - r, cy - r * 0.78f), ImVec2(cx + r, cy + r * 0.78f), col, r * 0.22f, 0, t);
        dl->AddLine(ImVec2(cx + r * 0.26f, cy - r * 0.78f), ImVec2(cx + r * 0.26f, cy + r * 0.78f), col, t);
        break;
    }
    case Kind::Diag: {
        dl->AddCircle(center, r, col, 24, t);
        dl->AddLine(ImVec2(cx - r * 0.55f, cy + r * 0.15f), ImVec2(cx - r * 0.20f, cy - r * 0.25f), col, t);
        dl->AddLine(ImVec2(cx - r * 0.20f, cy - r * 0.25f), ImVec2(cx + r * 0.15f, cy + r * 0.35f), col, t);
        dl->AddLine(ImVec2(cx + r * 0.15f, cy + r * 0.35f), ImVec2(cx + r * 0.52f, cy - r * 0.15f), col, t);
        break;
    }
    case Kind::Info: {
        dl->AddCircle(center, r, col, 20, t * 0.9f);
        dl->AddCircleFilled(ImVec2(cx, cy - r * 0.38f), r * 0.12f, col);
        dl->AddLine(ImVec2(cx, cy - r * 0.06f), ImVec2(cx, cy + r * 0.48f), col, t);
        break;
    }
    case Kind::Alert: {
        ImVec2 tri[3] = {
            ImVec2(cx, cy - r * 0.90f),
            ImVec2(cx + r * 0.96f, cy + r * 0.78f),
            ImVec2(cx - r * 0.96f, cy + r * 0.78f)
        };
        dl->AddPolyline(tri, 3, col, ImDrawFlags_Closed, t);
        dl->AddLine(ImVec2(cx, cy - r * 0.28f), ImVec2(cx, cy + r * 0.25f), col, t);
        dl->AddCircleFilled(ImVec2(cx, cy + r * 0.52f), r * 0.11f, col);
        break;
    }
    case Kind::MonitorOff: {
        dl->AddRect(ImVec2(cx - r, cy - r * 0.68f), ImVec2(cx + r, cy + r * 0.52f), col, r * 0.18f, 0, t);
        dl->AddLine(ImVec2(cx - r * 0.42f, cy + r * 0.85f), ImVec2(cx + r * 0.42f, cy + r * 0.85f), col, t);
        dl->AddLine(ImVec2(cx, cy + r * 0.52f), ImVec2(cx, cy + r * 0.85f), col, t);
        dl->AddLine(ImVec2(cx - r * 0.90f, cy - r * 0.85f), ImVec2(cx + r * 0.90f, cy + r * 0.75f), col, t);
        break;
    }
    case Kind::Phone: {
        dl->AddRect(ImVec2(cx - r * 0.58f, cy - r * 0.95f), ImVec2(cx + r * 0.58f, cy + r * 0.95f), col, r * 0.22f, 0, t);
        dl->AddLine(ImVec2(cx - r * 0.18f, cy - r * 0.72f), ImVec2(cx + r * 0.18f, cy - r * 0.72f), col, t * 0.8f);
        dl->AddCircleFilled(ImVec2(cx, cy + r * 0.68f), r * 0.10f, col);
        break;
    }
    }
}

/// Draw an icon+text button sized comfortably for desktop DPI scaling.
inline bool IconButton(const char* id, Kind icon, const char* label, float uiScale,
                       ImVec2 size = ImVec2(0, 0), bool active = false,
                       ImVec4 activeCol = ImVec4(0.20f, 0.42f, 0.86f, 1.0f)) {
    const float iconSz = 18.0f * uiScale;
    const float padX = 12.0f * uiScale;
    const float gap = (label && *label) ? (7.0f * uiScale) : 0.0f;
    ImVec2 textSz = (label && *label) ? ImGui::CalcTextSize(label) : ImVec2(0, 0);
    float w = (size.x > 0) ? size.x : (padX * 2.0f + iconSz + gap + textSz.x);
    float h = (size.y > 0) ? size.y : std::max(34.0f * uiScale, textSz.y + 12.0f * uiScale);

    if (active) {
        ImGui::PushStyleColor(ImGuiCol_Button, activeCol);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(activeCol.x * 1.12f, activeCol.y * 1.12f, activeCol.z * 1.12f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(activeCol.x * 0.92f, activeCol.y * 0.92f, activeCol.z * 0.92f, 1.0f));
    }
    bool pressed = ImGui::Button((std::string("##") + id).c_str(), ImVec2(w, h));
    if (active) ImGui::PopStyleColor(3);

    ImVec2 rMin = ImGui::GetItemRectMin();
    ImVec2 rMax = ImGui::GetItemRectMax();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImU32 fg = active ? IM_COL32(255, 255, 255, 255) : ImGui::GetColorU32(ImGuiCol_Text);
    float contentW = iconSz + gap + textSz.x;
    float startX = rMin.x + ((rMax.x - rMin.x) - contentW) * 0.5f;
    float cy = (rMin.y + rMax.y) * 0.5f;
    Draw(dl, icon, ImVec2(startX + iconSz * 0.5f, cy), iconSz, fg);
    if (label && *label) {
        dl->AddText(ImVec2(startX + iconSz + gap, cy - textSz.y * 0.5f), fg, label);
    }
    return pressed;
}

}  // namespace icons
