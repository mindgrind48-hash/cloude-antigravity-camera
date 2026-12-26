#pragma once
#include <string>
#include "imgui.h"
#include "ui_icons.h"

namespace ui {

/// Clickable + hoverable circular (i) button showing crisp PROS & CONS card.
inline void InfoTip(const char* title, const char* pros, const char* cons, const char* note = nullptr, float uiScale = 1.0f) {
    ImGui::SameLine(0.0f, 6.0f * uiScale);
    const float sz = 20.0f * uiScale;
    ImVec2 p = ImGui::GetCursorScreenPos();
    std::string id = std::string("##info_") + (title ? title : "tip");
    std::string popId = id + "_pop";
    bool clicked = ImGui::InvisibleButton(id.c_str(), ImVec2(sz, sz));
    bool hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNone);
    ImU32 col = hovered ? IM_COL32(120, 175, 255, 255) : IM_COL32(165, 175, 198, 220);
    icons::Draw(ImGui::GetWindowDrawList(), icons::Kind::Info,
                ImVec2(p.x + sz * 0.5f, p.y + sz * 0.5f), 17.0f * uiScale, col);

    if (clicked) ImGui::OpenPopup(popId.c_str());

    auto drawBody = [&]() {
        ImGui::PushTextWrapPos(340.0f * uiScale);
        ImGui::TextColored(ImVec4(1.0f, 1.0f, 1.0f, 1.0f), "%s", title ? title : "Info");
        ImGui::Separator();
        if (pros && *pros) {
            ImGui::TextColored(ImVec4(0.38f, 0.90f, 0.56f, 1.0f), "PROS");
            ImGui::TextUnformatted(pros);
        }
        if (cons && *cons) {
            ImGui::Spacing();
            ImGui::TextColored(ImVec4(1.0f, 0.72f, 0.34f, 1.0f), "CONS");
            ImGui::TextUnformatted(cons);
        }
        if (note && *note) {
            ImGui::Spacing();
            ImGui::TextDisabled("%s", note);
        }
        ImGui::PopTextWrapPos();
    };

    if (ImGui::BeginPopup(popId.c_str())) {
        drawBody();
        ImGui::Spacing();
        if (ImGui::Button("Close")) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    } else if (hovered) {
        ImGui::BeginTooltip();
        drawBody();
        ImGui::EndTooltip();
    }
}

}  // namespace ui
