#pragma once
#include "imgui.h"

namespace ui {

/// Inline circular (i) button showing crisp PROS & CONS tooltip on hover/click.
inline void InfoTip(const char* title, const char* pros, const char* cons, const char* note = nullptr) {
    ImGui::SameLine();
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.75f, 0.80f, 0.90f, 0.90f));
    ImGui::TextDisabled("(i)");
    ImGui::PopStyleColor();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNone)) {
        ImGui::BeginTooltip();
        ImGui::PushTextWrapPos(320.0f);
        ImGui::TextColored(ImVec4(1.0f, 1.0f, 1.0f, 1.0f), "%s", title);
        ImGui::Separator();
        if (pros && *pros) {
            ImGui::TextColored(ImVec4(0.45f, 0.92f, 0.58f, 1.0f), "PROS:");
            ImGui::TextUnformatted(pros);
        }
        if (cons && *cons) {
            ImGui::Spacing();
            ImGui::TextColored(ImVec4(1.0f, 0.72f, 0.35f, 1.0f), "CONS:");
            ImGui::TextUnformatted(cons);
        }
        if (note && *note) {
            ImGui::Spacing();
            ImGui::TextDisabled("%s", note);
        }
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
}

}  // namespace ui
