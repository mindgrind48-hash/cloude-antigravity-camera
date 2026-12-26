#pragma once
// Per-Monitor DPI V2 theme, Segoe UI font loader, and ImGuiStyle baseline scaler.
#include <windows.h>
#include <algorithm>
#include <string>
#include "imgui.h"

struct StudioFonts {
    ImFont* body = nullptr;     // ~15.5 logical px
    ImFont* heading = nullptr;  // ~19.0 logical px
    ImFont* title = nullptr;    // ~21.0 logical px
    ImFont* mono = nullptr;     // ~13.5 logical px
    float scale = 1.0f;
};

inline std::string WindowsFontPath(const char* filename) {
    char winDir[MAX_PATH] = "C:\\Windows";
    UINT n = GetWindowsDirectoryA(winDir, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return std::string("C:\\Windows\\Fonts\\") + filename;
    return std::string(winDir) + "\\Fonts\\" + filename;
}

inline bool FileExistsA(const std::string& p) {
    DWORD attr = GetFileAttributesA(p.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

inline void ApplyCamoStudioStyle(float dpiScale) {
    dpiScale = std::clamp(dpiScale, 0.75f, 3.0f);
    ImGui::StyleColorsDark();
    ImGuiStyle& st = ImGui::GetStyle();

    // Reset to clean unscaled baseline first, then apply exact DPI scale once.
    st.WindowRounding = 0.0f;
    st.ChildRounding = 10.0f;
    st.FrameRounding = 7.0f;
    st.GrabRounding = 7.0f;
    st.PopupRounding = 10.0f;
    st.ScrollbarRounding = 8.0f;
    st.TabRounding = 7.0f;
    st.WindowPadding = ImVec2(10.0f, 10.0f);
    st.FramePadding = ImVec2(11.0f, 7.0f);
    st.ItemSpacing = ImVec2(9.0f, 8.0f);
    st.ItemInnerSpacing = ImVec2(7.0f, 6.0f);
    st.ScrollbarSize = 13.0f;
    st.GrabMinSize = 14.0f;
    st.WindowBorderSize = 0.0f;
    st.ChildBorderSize = 1.0f;
    st.FrameBorderSize = 1.0f;
    st.PopupBorderSize = 1.0f;
    st.SeparatorTextBorderSize = 1.0f;
    st.SeparatorTextPadding = ImVec2(4.0f, 6.0f);

    // Refined Camo Studio-inspired neutral obsidian dark theme (zero harsh white boxes)
    ImVec4* c = st.Colors;
    c[ImGuiCol_WindowBg]             = ImVec4(0.047f, 0.051f, 0.067f, 1.00f); // #0C0D11
    c[ImGuiCol_ChildBg]              = ImVec4(0.078f, 0.086f, 0.114f, 1.00f); // #14161D
    c[ImGuiCol_PopupBg]              = ImVec4(0.094f, 0.102f, 0.137f, 0.99f);
    c[ImGuiCol_Border]               = ImVec4(0.173f, 0.188f, 0.251f, 1.00f); // #2C3040
    c[ImGuiCol_BorderShadow]         = ImVec4(0.000f, 0.000f, 0.000f, 0.00f);
    c[ImGuiCol_FrameBg]              = ImVec4(0.114f, 0.125f, 0.169f, 1.00f); // #1D202B
    c[ImGuiCol_FrameBgHovered]       = ImVec4(0.157f, 0.173f, 0.227f, 1.00f);
    c[ImGuiCol_FrameBgActive]        = ImVec4(0.192f, 0.212f, 0.282f, 1.00f);
    c[ImGuiCol_Button]               = ImVec4(0.125f, 0.137f, 0.184f, 1.00f);
    c[ImGuiCol_ButtonHovered]        = ImVec4(0.184f, 0.204f, 0.271f, 1.00f);
    c[ImGuiCol_ButtonActive]         = ImVec4(0.231f, 0.259f, 0.341f, 1.00f);
    c[ImGuiCol_Header]               = ImVec4(0.145f, 0.161f, 0.216f, 1.00f);
    c[ImGuiCol_HeaderHovered]        = ImVec4(0.200f, 0.224f, 0.302f, 1.00f);
    c[ImGuiCol_HeaderActive]         = ImVec4(0.239f, 0.271f, 0.361f, 1.00f);
    c[ImGuiCol_Separator]            = ImVec4(0.180f, 0.196f, 0.259f, 1.00f);
    c[ImGuiCol_SeparatorHovered]     = ImVec4(0.320f, 0.510f, 0.920f, 0.78f);
    c[ImGuiCol_SeparatorActive]      = ImVec4(0.320f, 0.510f, 0.920f, 1.00f);
    c[ImGuiCol_SliderGrab]           = ImVec4(0.920f, 0.940f, 0.980f, 1.00f);
    c[ImGuiCol_SliderGrabActive]     = ImVec4(0.340f, 0.580f, 1.000f, 1.00f);
    c[ImGuiCol_CheckMark]            = ImVec4(0.340f, 0.580f, 1.000f, 1.00f);
    c[ImGuiCol_Text]                 = ImVec4(0.945f, 0.953f, 0.973f, 1.00f);
    c[ImGuiCol_TextDisabled]         = ImVec4(0.565f, 0.592f, 0.667f, 1.00f);
    c[ImGuiCol_Tab]                  = ImVec4(0.098f, 0.110f, 0.145f, 1.00f);
    c[ImGuiCol_TabHovered]           = ImVec4(0.180f, 0.200f, 0.267f, 1.00f);
    c[ImGuiCol_TabSelected]          = ImVec4(0.208f, 0.388f, 0.780f, 1.00f);
    c[ImGuiCol_TabDimmed]            = ImVec4(0.086f, 0.094f, 0.125f, 1.00f);
    c[ImGuiCol_TabDimmedSelected]    = ImVec4(0.165f, 0.275f, 0.510f, 1.00f);
    c[ImGuiCol_ScrollbarBg]          = ImVec4(0.063f, 0.071f, 0.094f, 1.00f);
    c[ImGuiCol_ScrollbarGrab]        = ImVec4(0.220f, 0.239f, 0.314f, 1.00f);
    c[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.298f, 0.325f, 0.420f, 1.00f);
    c[ImGuiCol_ScrollbarGrabActive]  = ImVec4(0.369f, 0.400f, 0.514f, 1.00f);

    st.ScaleAllSizes(dpiScale);
}

inline StudioFonts LoadStudioFonts(float dpiScale) {
    dpiScale = std::clamp(dpiScale, 0.75f, 3.0f);
    ImGuiIO& io = ImGui::GetIO();
    io.Fonts->Clear();

    StudioFonts sf;
    sf.scale = dpiScale;

    ImFontConfig cfg;
    cfg.OversampleH = 2;
    cfg.OversampleV = 2;
    cfg.PixelSnapH = true;

    const std::string reg = WindowsFontPath("segoeui.ttf");
    const std::string semi = WindowsFontPath("seguisb.ttf");
    const std::string bold = WindowsFontPath("segoeuib.ttf");
    const std::string mono = WindowsFontPath("consola.ttf");

    const float bodyPx = 15.5f * dpiScale;
    const float headPx = 19.0f * dpiScale;
    const float titlePx = 21.0f * dpiScale;
    const float monoPx = 13.5f * dpiScale;

    if (FileExistsA(reg)) {
        sf.body = io.Fonts->AddFontFromFileTTF(reg.c_str(), bodyPx, &cfg);
    }
    if (!sf.body) {
        ImFontConfig defCfg;
        defCfg.SizePixels = bodyPx;
        sf.body = io.Fonts->AddFontDefault(&defCfg);
    }
    io.FontDefault = sf.body;

    if (FileExistsA(semi)) sf.heading = io.Fonts->AddFontFromFileTTF(semi.c_str(), headPx, &cfg);
    else if (FileExistsA(bold)) sf.heading = io.Fonts->AddFontFromFileTTF(bold.c_str(), headPx, &cfg);
    else sf.heading = sf.body;

    if (FileExistsA(bold)) sf.title = io.Fonts->AddFontFromFileTTF(bold.c_str(), titlePx, &cfg);
    else sf.title = sf.heading;

    if (FileExistsA(mono)) sf.mono = io.Fonts->AddFontFromFileTTF(mono.c_str(), monoPx, &cfg);
    else sf.mono = sf.body;

    io.Fonts->Build();
    return sf;
}
