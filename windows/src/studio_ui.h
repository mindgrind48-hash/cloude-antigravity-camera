#pragma once
// Shared Camo Studio-inspired Dear ImGui UI renderer used by CloudeCam.exe
// (and by the headless CI screenshot verification target so screenshots match production UI verbatim).
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <deque>
#include <functional>
#include <string>
#include <vector>
#include "imgui.h"
#include "json_mini.h"
#include "info_tips.h"
#include "ui_icons.h"
#include "studio_theme.h"
#include "idle_pause.h"
#include "diagnostics.h"
#include "overlays.h"
#include "scopes.h"

struct StudioUIContext {
    StudioFonts* fonts = nullptr;
    StudioSettings* settings = nullptr;
    IdlePauseController* idle = nullptr;
    PipelineDiagnostics* diag = nullptr;
    SceneState* scene = nullptr;
    ScopeSettings* scopes = nullptr;
    ScopeData* scopeData = nullptr;
    std::vector<PresetEntry>* presets = nullptr;
    std::deque<std::string>* logLines = nullptr;

    std::string stateJson;
    std::string statusText;
    std::string recordStatus;
    bool linked = false;
    bool recording = false;
    double recordingElapsed = 0.0;
    bool rtmpActive = false;
    bool useWebcamFallback = false;
    int selectedWebcam = 0;
    std::vector<std::string> webcamNames;

    int selectedAudioOut = 0;
    std::vector<std::string> audioOutNames;
    int selectedAudioIn = 0;
    std::vector<std::string> audioInNames;
    bool liveListen = false;
    float monitorVol = 0.8f;
    int audioBufMs = 30;
    float phoneVol = 1.0f;
    float noiseGateDb = -55.0f;
    bool mixPcMic = false;
    bool mixLoopback = false;
    float vuL = -60.0f;
    float vuR = -60.0f;
    uint64_t audioRxPackets = 0;

    ImTextureID previewTex = 0;
    int previewW = 0;
    int previewH = 0;
    double nowSec = 0.0;
    double elapsedSec = 0.0;

    char* ipBuf = nullptr; size_t ipBufSize = 0;
    char* rtmpUrl = nullptr; size_t rtmpUrlSize = 0;
    char* rtmpKey = nullptr; size_t rtmpKeySize = 0;
    char* presetName = nullptr; size_t presetNameSize = 0;

    int activeTab = 0; // 0..6
    int dragOverlayIdx = -1;
    bool draggingPip = false;
    ImVec2 dragOffset{0, 0};

    // Callbacks (real production hooks in main.cpp)
    std::function<void(const std::string&)> sendRaw;
    std::function<void(const char*, const std::string&)> sendSet;
    std::function<void()> onSnapshot;
    std::function<void(bool)> onToggleRecord;
    std::function<void(bool)> onToggleRtmp;
    std::function<void(bool)> onPhoneRecord;
    std::function<void(int)> onWebcamSelect;
    std::function<void()> onAudioRestart;
    std::function<void()> onAudioRefresh;
    std::function<void()> onAudioParamsChanged;
    std::function<void(const std::string&)> onConnectWifi;
    std::function<void()> onSaveSettings;
    std::function<void()> onSavePresets;
    std::function<std::string(const wchar_t*)> pickFile;
    std::function<void(bool)> onManualPause;
    std::function<void(const std::string&)> copyClipboard;
    std::function<void(int)> onPreviewMaxDimChanged;
    std::function<void(bool)> onPreviewToneMapChanged;
};

inline void DrawVuMeterScaled(const char* label, float db, float uiScale) {
    float frac = std::clamp((db + 60.0f) / 60.0f, 0.0f, 1.0f);
    ImVec4 col = (db > -3.0f) ? ImVec4(0.94f, 0.27f, 0.27f, 1.0f) :
                 (db > -12.0f) ? ImVec4(0.96f, 0.78f, 0.20f, 1.0f) : ImVec4(0.24f, 0.84f, 0.48f, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_PlotHistogram, col);
    char txt[40]; snprintf(txt, sizeof(txt), "%s  %.0f dB", label, db);
    ImGui::ProgressBar(frac, ImVec2(-1.0f, 22.0f * uiScale), txt);
    ImGui::PopStyleColor();
}

inline void DrawSectionHeading(const char* title, StudioFonts* fonts) {
    ImGui::Spacing();
    if (fonts && fonts->heading) ImGui::PushFont(fonts->heading);
    ImGui::TextColored(ImVec4(0.95f, 0.96f, 0.99f, 1.0f), "%s", title);
    if (fonts && fonts->heading) ImGui::PopFont();
    ImGui::Separator();
}

inline ImVec4 StateColor(PipelineState st) {
    switch (st) {
    case PipelineState::Live:                  return ImVec4(0.22f, 0.84f, 0.48f, 1.0f);
    case PipelineState::PreviewPausedIdle:     return ImVec4(0.36f, 0.65f, 0.98f, 1.0f);
    case PipelineState::DecoderError:
    case PipelineState::PreviewError:          return ImVec4(0.94f, 0.30f, 0.30f, 1.0f);
    case PipelineState::ConnectedWaitingVideo:
    case PipelineState::InitializingDecoder:
    case PipelineState::WaitingForKeyframe:
    case PipelineState::ReceivingFrames:       return ImVec4(0.96f, 0.72f, 0.22f, 1.0f);
    default:                                   return ImVec4(0.65f, 0.68f, 0.76f, 1.0f);
    }
}

inline void DrawTabButtonRow(StudioUIContext& u, float uiScale) {
    struct TabDef { const char* name; icons::Kind icon; };
    static const TabDef tabs[7] = {
        { "Camera",  icons::Kind::Camera  },
        { "Color",   icons::Kind::Color   },
        { "Effects", icons::Kind::Effects },
        { "Audio",   icons::Kind::Audio   },
        { "Scenes",  icons::Kind::Scenes  },
        { "Scopes",  icons::Kind::Scopes  },
        { "Record",  icons::Kind::Record  }
    };
    float avail = ImGui::GetContentRegionAvail().x;
    float gap = 4.0f * uiScale;
    float bw = std::max(28.0f * uiScale, (avail - gap * 6.0f) / 7.0f);
    float bh = 50.0f * uiScale;
    ImDrawList* dl = ImGui::GetWindowDrawList();

    for (int i = 0; i < 7; ++i) {
        if (i > 0) ImGui::SameLine(0.0f, gap);
        bool sel = (u.activeTab == i);
        if (sel) {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.18f, 0.36f, 0.74f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.22f, 0.42f, 0.84f, 1.0f));
        } else {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.11f, 0.12f, 0.16f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.17f, 0.19f, 0.25f, 1.0f));
        }
        char id[32]; snprintf(id, sizeof(id), "##tab_%d", i);
        if (ImGui::Button(id, ImVec2(bw, bh))) u.activeTab = i;
        ImGui::PopStyleColor(2);

        ImVec2 rMin = ImGui::GetItemRectMin();
        ImVec2 rMax = ImGui::GetItemRectMax();
        float cx = (rMin.x + rMax.x) * 0.5f;
        ImU32 fg = sel ? IM_COL32(255, 255, 255, 255) : IM_COL32(190, 198, 214, 230);
        bool showLbl = (bw >= 44.0f * uiScale);
        icons::Draw(dl, tabs[i].icon, ImVec2(cx, showLbl ? (rMin.y + bh * 0.35f) : ((rMin.y + rMax.y) * 0.5f)), 18.0f * uiScale, fg);
        if (showLbl) {
            ImVec2 tsz = ImGui::CalcTextSize(tabs[i].name);
            if (tsz.x <= bw - 4.0f * uiScale) {
                dl->AddText(ImVec2(cx - tsz.x * 0.5f, rMax.y - tsz.y - 5.0f * uiScale), fg, tabs[i].name);
            } else {
                char shortLbl[5]; snprintf(shortLbl, sizeof(shortLbl), "%.3s", tabs[i].name);
                ImVec2 ssz = ImGui::CalcTextSize(shortLbl);
                dl->AddText(ImVec2(cx - ssz.x * 0.5f, rMax.y - ssz.y - 5.0f * uiScale), fg, shortLbl);
            }
        }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", tabs[i].name);
    }
    ImGui::Separator();
}

inline void DrawDiagnosticsPanel(StudioUIContext& u, float uiScale) {
    if (!u.diag) return;
    DrawSectionHeading("Pipeline Diagnostics", u.fonts);
    if (u.fonts && u.fonts->mono) ImGui::PushFont(u.fonts->mono);

    auto row = [&](const char* stage, const std::string& val, bool isErr = false) {
        ImGui::TextColored(ImVec4(0.58f, 0.68f, 0.88f, 1.0f), "%-11s", stage);
        ImGui::SameLine();
        if (isErr) ImGui::TextColored(ImVec4(0.96f, 0.35f, 0.35f, 1.0f), "%s", val.c_str());
        else ImGui::TextWrapped("%s", val.c_str());
    };

    const auto& d = *u.diag;
    char b[256];
    snprintf(b, sizeof(b), "%dx%d @ %d fps", d.capW, d.capH, d.capFps);
    row("1. Capture", b);
    snprintf(b, sizeof(b), "%s %d-bit | %s (%s)%s | %.1f Mbps | %d fps (drop %d)",
             d.codec.empty() ? "-" : d.codec.c_str(), d.bitDepth, d.colorProfile.c_str(),
             d.colorActive.c_str(), d.rawPass ? " [RAW]" : "", d.effBitrateMbps, d.encFps, d.droppedFps);
    row("2. Encoder", b);
    snprintf(b, sizeof(b), "%s | pkts=%llu | %.1f fps / %.2f Mbps%s%s",
             d.connected ? (std::string("Connected via ") + d.via).c_str() : "Disconnected",
             (unsigned long long)d.rxPackets, d.rxFps, d.rxMbps,
             d.transportError.empty() ? "" : " | ERR: ", d.transportError.c_str());
    row("3. Transp.", b, !d.transportError.empty());
    snprintf(b, sizeof(b), "%s | %s | %s | %s | %llu frames (%.1f fps, %.2f ms)%s%s",
             d.decoderReady ? "Ready" : "Off", d.decoderHardware ? "GPU" : "CPU",
             d.decoderMft.empty() ? "-" : d.decoderMft.c_str(),
             d.decoderOutputFmt.empty() ? "-" : d.decoderOutputFmt.c_str(),
             (unsigned long long)d.decodedFrames, d.decFps, d.decMs,
             d.decoderError.empty() ? "" : " | ERR: ", d.decoderError.c_str());
    row("4. Decoder", b, !d.decoderError.empty());
    snprintf(b, sizeof(b), "%dx%d | dec=%llu sent=%llu | vCam=%s (%.0f fps, 8-bit NV12)",
             d.bridgeW, d.bridgeH, (unsigned long long)d.bridgeFrames, (unsigned long long)d.bridgeSent,
             d.vcamClientConnected ? "Linked" : "Idle", d.vcamFps);
    row("5. Bridge", b);
    snprintf(b, sizeof(b), "%dx%d | %s%s | age=%s%s%s",
             d.previewW, d.previewH, d.previewColorMatrix.c_str(),
             d.previewToneMapApplied ? "+TM" : "",
             d.lastValidPreviewAgeMs < 0 ? "none" : (std::to_string((int)d.lastValidPreviewAgeMs) + "ms").c_str(),
             d.previewPaused ? " | PAUSED" : "",
             d.previewError.empty() ? "" : (" | ERR: " + d.previewError).c_str());
    row("6. Preview", b, !d.previewError.empty());
    snprintf(b, sizeof(b), "tex=%dx%d | uploads=%llu displayed=%llu%s%s",
             d.texW, d.texH, (unsigned long long)d.texUploads, (unsigned long long)d.displayedFrames,
             d.rendererError.empty() ? "" : " | ERR: ", d.rendererError.c_str());
    row("7. Render", b, !d.rendererError.empty());

    if (u.fonts && u.fonts->mono) ImGui::PopFont();
    if (ImGui::Button("Copy Diagnostic Report") && u.copyClipboard) {
        u.copyClipboard(d.FormatReport());
    }
    if (u.logLines) {
        ImGui::SameLine();
        ImGui::TextDisabled("Log: %d entries (CloudeCam.log)", (int)u.logLines->size());
        ImGui::BeginChild("DiagLog", ImVec2(-1, 130.0f * uiScale), true);
        if (u.fonts && u.fonts->mono) ImGui::PushFont(u.fonts->mono);
        for (const auto& l : *u.logLines) ImGui::TextUnformatted(l.c_str());
        if (u.fonts && u.fonts->mono) ImGui::PopFont();
        ImGui::EndChild();
    }
}

inline bool CleanSliderFloat(const char* label, float* v, float vMin, float vMax, const char* fmt = "%.2f", float uiScale = 1.0f) {
    char valTxt[64];
    snprintf(valTxt, sizeof(valTxt), fmt, *v);
    ImGui::TextUnformatted(label);
    ImGui::SameLine(0.0f, 0.0f);
    ImVec2 vsz = ImGui::CalcTextSize(valTxt);
    float curX = ImGui::GetCursorPosX();
    float avail = ImGui::GetContentRegionAvail().x;
    float targetX = curX + std::max(10.0f * uiScale, avail - vsz.x - 4.0f * uiScale);
    ImGui::SetCursorPosX(targetX);
    ImGui::TextColored(ImVec4(0.68f, 0.78f, 0.96f, 1.0f), "%s", valTxt);
    ImGui::SetNextItemWidth(-4.0f * uiScale);
    std::string id = std::string("##sld_") + label;
    return ImGui::SliderFloat(id.c_str(), v, vMin, vMax, "");
}

inline void DrawInspectorBody(StudioUIContext& u, float uiScale) {
    const std::string& stJson = u.stateJson;
    const bool linked = u.linked;
    auto sendSet = [&](const char* k, const std::string& v) { if (u.sendSet) u.sendSet(k, v); };
    auto sendRaw = [&](const std::string& j) { if (u.sendRaw) u.sendRaw(j); };

    DrawTabButtonRow(u, uiScale);

    ImGui::BeginChild("InspectorScroll", ImVec2(0, 0), false);
    ImGui::PushItemWidth(std::max(100.0f * uiScale, ImGui::GetContentRegionAvail().x * 0.54f));

    // ===================== 1. CAMERA =====================
    if (u.activeTab == 0) {
        DrawSectionHeading("iPhone Camera", u.fonts);
        ImGui::BeginDisabled(!linked);

        bool pcOff = js::Bool(stJson, "pcOffload", false);
        if (ImGui::Checkbox("Process Everything on PC (Stable FPS)", &pcOff)) {
            sendSet("pcOffload", pcOff ? "true" : "false");
            if (u.scene) u.scene->pcEffects.enabled = pcOff;
        }
        ui::InfoTip("Process Everything on PC",
                    "Phone drops ALL GPU effects & Apple Cinematic lookahead for locked 30/60/120 fps, minimal heat & lowest delay. PC runs simulated portrait Cinematic bokeh (f/1.4-f/16), skin retouch, BG blur, Rec.709 & grading!",
                    "PC bokeh uses real-time tracking portrait/skin simulation (not Apple's LiDAR/TrueDepth depth map). Slightly higher PC CPU usage.", nullptr, uiScale);

        if (pcOff || (u.scene && u.scene->pcEffects.enabled)) {
            ImGui::TextColored(ImVec4(0.36f, 0.86f, 0.56f, 1.0f),
                               "PC Offload active — phone GPU at 0%% effects load.");
        }
        float renMs = js::Float(stJson, "renderMs", 0.0f);
        if (linked && !pcOff && renMs > 0.05f) {
            ImGui::TextDisabled("iPhone GPU effect time: %.1f ms/frame", renMs);
        }

        bool lowLat = js::Bool(stJson, "lowestLatency");
        if (ImGui::Checkbox("Lowest Latency Mode", &lowLat)) sendSet("lowestLatency", lowLat ? "true" : "false");
        ui::InfoTip("Lowest Latency Mode",
                    "Lowest possible glass-to-glass delay (8-bit sRGB, stab off, zero effects, zero frame delay).",
                    "Disables 10-bit Log/HDR, face retouch, background blur, and stabilization.", nullptr, uiScale);

        auto lenses = js::Arr(js::Raw(stJson, "lenses"));
        std::string curLens = js::Raw(stJson, "lens");
        if (!lenses.empty() && ImGui::BeginCombo("Lens", curLens.c_str())) {
            for (auto& l : lenses) {
                if (ImGui::Selectable(l.c_str(), l == curLens)) sendSet("lens", "\"" + l + "\"");
            }
            ImGui::EndCombo();
        }

        auto modes = js::Arr(js::Raw(stJson, "modes"));
        auto mLabels = js::Arr(js::Raw(stJson, "modeLabels"));
        std::string curMode = js::Raw(stJson, "mode");
        std::string curML = curMode;
        for (size_t i = 0; i < modes.size(); ++i) if (modes[i] == curMode && i < mLabels.size()) curML = mLabels[i] + "  " + modes[i];
        if (!modes.empty() && ImGui::BeginCombo("Resolution", curML.c_str())) {
            for (size_t i = 0; i < modes.size(); ++i) {
                std::string lbl = (i < mLabels.size() ? mLabels[i] + "  " : "") + modes[i];
                if (ImGui::Selectable(lbl.c_str(), modes[i] == curMode)) sendSet("mode", "\"" + modes[i] + "\"");
            }
            ImGui::EndCombo();
        }

        auto fpsOpts = js::Arr(js::Raw(stJson, "fpsOptions"));
        std::string curFps = js::Raw(stJson, "fps");
        if (!fpsOpts.empty() && ImGui::BeginCombo("Frame rate", (curFps + " fps").c_str())) {
            for (auto& f : fpsOpts) if (ImGui::Selectable((f + " fps").c_str(), f == curFps)) sendSet("fps", f);
            ImGui::EndCombo();
        }

        const char* codecs[] = {"HEVC", "H.264"};
        std::string curCodec = js::Raw(stJson, "codec");
        if (ImGui::BeginCombo("Codec", curCodec.empty() ? "HEVC" : curCodec.c_str())) {
            for (auto* c : codecs) if (ImGui::Selectable(c, curCodec == c)) sendSet("codec", std::string("\"") + c + "\"");
            ImGui::EndCombo();
        }
        ui::InfoTip("HEVC vs H.264",
                    "HEVC gives better quality per Mbps and enables 10-bit Log / HLG Main10 streaming.",
                    "Requires HEVC Video Extensions on Windows if hardware decoder is missing.", nullptr, uiScale);

        bool autoBr = js::Bool(stJson, "autoBitrate", true);
        if (ImGui::Checkbox("Auto bitrate", &autoBr)) sendSet("autoBitrate", autoBr ? "true" : "false");
        float effBr = js::Float(stJson, "effBitrate", 30.0f);
        if (!autoBr) {
            float br = js::Float(stJson, "bitrate", 30.0f);
            if (ImGui::SliderFloat("Bitrate (Mbps)", &br, 4, 200, "%.0f")) sendSet("bitrate", std::to_string((int)br));
        } else {
            ImGui::SameLine(); ImGui::TextDisabled("(%.0f Mbps active)", effBr);
        }

        static const char* crops[] = {"16:9 Wide", "9:16 Tall", "1:1 Square", "4:3 Wide", "3:4 Tall"};
        int crop = std::clamp(js::Int(stJson, "crop"), 0, 4);
        if (ImGui::Combo("Framing / Crop", &crop, crops, 5)) sendSet("crop", std::to_string(crop));
        ui::InfoTip("Square-Sensor / Framing Crop",
                    "16:9 Wide always outputs landscape (w > h); 9:16 Tall always outputs portrait (h > w). Uses native square-sensor crop when available, auto-corrects axis flips, and falls back to clean center-crop in Cinematic mode.",
                    "Switching dynamic ratio on some formats briefly re-initializes the stream.", nullptr, uiScale);

        static const char* rots[] = {"Auto (Horizon)", "0 deg", "90 deg", "180 deg", "270 deg"};
        int ang = std::clamp(js::Int(stJson, "angle"), 0, 4);
        if (ImGui::Combo("Rotate", &ang, rots, 5)) sendSet("angle", std::to_string(ang));
        ui::InfoTip("Auto (Horizon) Rotation",
                    "Uses Apple RotationCoordinator so portrait/landscape framing stays upright automatically.",
                    "Choose a manual angle if mounted inverted on an overhead arm.", nullptr, uiScale);

        bool mirror = js::Bool(stJson, "mirror");
        if (ImGui::Checkbox("Mirror", &mirror)) sendSet("mirror", mirror ? "true" : "false");
        ImGui::SameLine();
        bool cs = js::Bool(stJson, "centerStage");
        if (ImGui::Checkbox("Center Stage", &cs)) sendSet("centerStage", cs ? "true" : "false");
        ui::InfoTip("Center Stage", "Keeps you centered automatically as you move.",
                    "Overrides manual crop framing on the front camera.", nullptr, uiScale);

        ImGui::Spacing();
        bool cinSup = js::Bool(stJson, "cinematicSupported", true);
        bool cin = js::Bool(stJson, "cinematic");
        ImGui::BeginDisabled(!cinSup && !cin);
        if (ImGui::Checkbox("Cinematic Video (default f/2.0)", &cin)) sendSet("cinematic", cin ? "true" : "false");
        ImGui::EndDisabled();
        ui::InfoTip("Cinematic Video",
                    "Real-time depth bokeh and tap-to-rack focus tracking with f/2.0 default aperture (clamped to device limits).",
                    "Slightly higher latency; uses center-crop fallback when Apple restricts dynamic crop in Cinematic mode.",
                    cinSup ? nullptr : "Current lens/mode reports no Cinematic video capture support.", uiScale);
        if (js::Bool(stJson, "cinematicActive")) {
            float apMin = js::Float(stJson, "apMin", 1.4f), apMax = js::Float(stJson, "apMax", 16.0f);
            float ap = js::Float(stJson, "aperture", 2.0f);
            if (ImGui::SliderFloat("Aperture", &ap, apMin, apMax, "f/%.1f")) sendSet("aperture", std::to_string(ap));
        }

        static const char* stabs[] = {"Off (lowest latency)", "Low Latency", "Standard", "Cinematic", "Cinematic Ext.", "Cin. Ext. Enh.", "Preview Opt.", "Auto"};
        int stab = std::clamp(js::Int(stJson, "stab"), 0, 7);
        if (ImGui::Combo("Stabilization", &stab, stabs, 8)) sendSet("stab", std::to_string(stab));

        float zMin = js::Float(stJson, "zMin", 0.5f), zMax = js::Float(stJson, "zMax", 10.0f);
        float z = js::Float(stJson, "zoom", 1.0f);
        if (CleanSliderFloat("Zoom", &z, zMin, zMax, "%.2fx", uiScale)) sendSet("zoom", std::to_string(z));
        for (float zp : {0.5f, 1.0f, 2.0f, 3.0f, 5.0f}) {
            char b[16]; snprintf(b, sizeof(b), zp < 1 ? "0.5x" : "%.0fx", zp);
            if (ImGui::Button(b, ImVec2(48.0f * uiScale, 0))) sendSet("zoom", std::to_string(std::clamp(zp, zMin, zMax)));
            if (zp < 5.0f) ImGui::SameLine(0.0f, 6.0f * uiScale);
        }

        DrawSectionHeading("Exposure, Focus & Hardware", u.fonts);
        float torch = js::Float(stJson, "torchPct", 0);
        if (CleanSliderFloat("Flash / Torch", &torch, 0, 100, "%.0f%%", uiScale)) sendSet("torchPct", std::to_string(torch));
        bool ll = js::Bool(stJson, "lowLight", true);
        if (ImGui::Checkbox("Low-light boost", &ll)) sendSet("lowLight", ll ? "true" : "false");
        bool llAct = js::Bool(stJson, "lowLightActive");
        int curFpsVal = js::Int(stJson, "fps", 30);
        ui::InfoTip("Low-Light Boost",
                    "ON by default. Automatically brightens dark rooms cleanly at 24–30 fps by extending sensor exposure time when ambient light drops.",
                    "Automatically goes to standby above 30 fps (60/120 fps shutters are too short); can add slight motion blur in very dark scenes.",
                    llAct ? "Status: ACTIVE right now." : (curFpsVal > 30 ? "Status: Standby (frame rate > 30 fps)." : "Status: Standby (bright scene or unsupported lens)."),
                    uiScale);
        bool lAE = js::Bool(stJson, "lockExposure");
        if (ImGui::Checkbox("Lock AE", &lAE)) sendSet("lockExposure", lAE ? "true" : "false");
        ImGui::SameLine();
        bool lAF = js::Bool(stJson, "lockFocus");
        if (ImGui::Checkbox("Lock AF", &lAF)) sendSet("lockFocus", lAF ? "true" : "false");

        float ev = js::Float(stJson, "ev", 0);
        if (CleanSliderFloat("Exposure (EV)", &ev, -3, 3, "%+.1f EV", uiScale)) sendSet("ev", std::to_string(ev));
        bool mExp = js::Bool(stJson, "manualExp");
        if (ImGui::Checkbox("Manual Exposure", &mExp)) sendSet("manualExp", mExp ? "true" : "false");
        if (mExp) {
            float iso = js::Float(stJson, "iso", 200), sh = js::Float(stJson, "shutter", 60);
            if (ImGui::SliderFloat("ISO", &iso, 25, 3200, "%.0f")) sendSet("iso", std::to_string((int)iso));
            if (ImGui::SliderFloat("Shutter", &sh, 30, 1000, "1/%.0f")) sendSet("shutter", std::to_string((int)sh));
        }
        bool mFoc = js::Bool(stJson, "manualFocus");
        if (ImGui::Checkbox("Manual Focus", &mFoc)) sendSet("manualFocus", mFoc ? "true" : "false");
        if (mFoc) {
            float fp = js::Float(stJson, "focus", 0.5f);
            if (ImGui::SliderFloat("Focus Pos", &fp, 0, 1, "%.2f")) sendSet("focus", std::to_string(fp));
        }
        bool mWB = js::Bool(stJson, "manualWB");
        if (ImGui::Checkbox("Manual White Balance", &mWB)) sendSet("manualWB", mWB ? "true" : "false");
        if (mWB) {
            float kv = js::Float(stJson, "kelvin", 5000);
            if (ImGui::SliderFloat("Kelvin", &kv, 2500, 8000, "%.0f K")) sendSet("kelvin", std::to_string((int)kv));
        }

        ImGui::Spacing();
        bool dim = js::Bool(stJson, "dim");
        if (ImGui::Checkbox("Blank iPhone screen now", &dim)) sendSet("dim", dim ? "true" : "false");
        bool autoDim = js::Bool(stJson, "autoDim", true);
        if (ImGui::Checkbox("Auto blank iPhone (1 min)", &autoDim)) sendSet("autoDim", autoDim ? "true" : "false");
        ui::InfoTip("iPhone OLED Auto Blank",
                    "Blanks only the iPhone display after 1 min while connected — saves battery & GPU without ending capture or stream.",
                    "Independent from the PC Preview Pause setting below.", nullptr, uiScale);
        ImGui::EndDisabled();

        // PC Preview Pause settings (always accessible even when phone is offline!)
        if (u.settings && u.idle) {
            DrawSectionHeading("PC Preview & Performance", u.fonts);
            if (ImGui::Checkbox("Automatic Preview Pause", &u.settings->autoPausePreview)) {
                u.idle->Configure(u.settings->autoPausePreview, u.settings->pauseTimeoutSec, u.nowSec);
                if (u.onSaveSettings) u.onSaveSettings();
            }
            ui::InfoTip("Automatic PC Preview Pause",
                        "Suspends only local preview conversion & rendering after idle timeout to save GPU/CPU.",
                        "Never disconnects the iPhone, stops decode, interrupts recording, or pauses the virtual camera.",
                        "Move your mouse, press a key, or touch the window to resume instantly.", uiScale);
            if (u.settings->autoPausePreview) {
                static const int kPresets[] = { 30, 60, 90, 120 };
                for (int p : kPresets) {
                    char lb[16]; snprintf(lb, sizeof(lb), "%ds", p);
                    bool sel = (u.settings->pauseTimeoutSec == p);
                    if (sel) ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.20f, 0.42f, 0.86f, 1.0f));
                    if (ImGui::Button(lb, ImVec2(52.0f * uiScale, 0))) {
                        u.settings->pauseTimeoutSec = p;
                        u.idle->Configure(true, p, u.nowSec);
                        if (u.onSaveSettings) u.onSaveSettings();
                    }
                    if (sel) ImGui::PopStyleColor();
                    ImGui::SameLine(0.0f, 6.0f * uiScale);
                }
                ImGui::NewLine();
                int custom = u.settings->pauseTimeoutSec;
                if (ImGui::SliderInt("Idle Timeout (s)", &custom, 5, 600, "%d sec")) {
                    u.settings->pauseTimeoutSec = custom;
                    u.idle->Configure(u.settings->autoPausePreview, custom, u.nowSec);
                    if (u.onSaveSettings) u.onSaveSettings();
                }
                if (!u.idle->IsPaused()) {
                    ImGui::TextDisabled("Preview pauses in %.0fs of inactivity", u.idle->RemainingSec(u.nowSec));
                }
            }
            static const int kDims[] = { 640, 960, 1280, 1920, 3840 };
            static const char* kDimLbls[] = { "640px", "960px", "1280px (HD)", "1920px (Full HD)", "Native 4K (GPU)" };
            int dIdx = 3;
            for (int i = 0; i < 5; ++i) if (u.settings->previewMaxDim == kDims[i]) dIdx = i;
            if (ImGui::Combo("Preview Max Res", &dIdx, kDimLbls, 5)) {
                u.settings->previewMaxDim = kDims[dIdx];
                if (u.onPreviewMaxDimChanged) u.onPreviewMaxDimChanged(kDims[dIdx]);
                if (u.onSaveSettings) u.onSaveSettings();
            }
            ui::InfoTip("GPU Hardware Preview Scaling",
                        "NV12->RGB, BT.2020/BT.709 matrix & Rec.709 conversion now run completely on your GPU (D3D11 HLSL) in <0.1 ms — preview resolution no longer adds streaming latency!",
                        "4K preview uses slightly more GPU texture memory.", nullptr, uiScale);
        }

        DrawSectionHeading("PC Webcam Fallback", u.fonts);
        std::string wcCur = (u.selectedWebcam >= 0 && u.selectedWebcam < (int)u.webcamNames.size())
            ? u.webcamNames[u.selectedWebcam] : "None";
        if (ImGui::BeginCombo("Fallback Source", wcCur.c_str())) {
            for (int i = 0; i < (int)u.webcamNames.size(); ++i) {
                if (ImGui::Selectable(u.webcamNames[i].c_str(), i == u.selectedWebcam)) {
                    if (u.onWebcamSelect) u.onWebcamSelect(i);
                }
            }
            ImGui::EndCombo();
        }
        ImGui::Checkbox("Use PC webcam when phone offline", &u.useWebcamFallback);
    }

    // ===================== 2. COLOR, HDR/LOG & RETOUCH =====================
    else if (u.activeTab == 1) {
        DrawSectionHeading("Color Profile & HDR", u.fonts);
        ImGui::BeginDisabled(!linked);
        static const char* cpIds[]   = { "srgb", "hdr", "hlg", "log", "log2" };
        static const char* cpNames[] = {
            "Standard SDR (sRGB 8-bit)",
            "Standard HDR (Video HDR, non-Log)",
            "HDR (HLG BT.2020 10-bit)",
            "Apple Log (10-bit)",
            "Apple Log 2 (10-bit)"
        };
        auto availProfiles = js::Arr(js::Raw(stJson, "colorProfiles"));
        std::string curCp = js::Raw(stJson, "colorProfile");
        if (curCp == "dv") curCp = "hlg";
        int cpIdx = 0;
        for (int i = 0; i < 5; ++i) if (curCp == cpIds[i]) cpIdx = i;

        std::string noteMap = js::Raw(stJson, "colorProfileNotes");
        if (ImGui::BeginCombo("Color Profile", cpNames[cpIdx])) {
            for (int i = 0; i < 5; ++i) {
                bool supported = availProfiles.empty() ||
                    std::find(availProfiles.begin(), availProfiles.end(), cpIds[i]) != availProfiles.end();
                std::string reason = noteMap.empty() ? "" : js::Raw(noteMap, cpIds[i]);
                ImGui::BeginDisabled(!supported);
                if (ImGui::Selectable(cpNames[i], i == cpIdx) && supported) {
                    sendSet("colorProfile", std::string("\"") + cpIds[i] + "\"");
                }
                ImGui::EndDisabled();
                if (!supported && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                    ImGui::SetTooltip("%s", reason.empty() ? "Not supported on current lens/resolution/FPS/Cinematic mode." : reason.c_str());
                }
            }
            ImGui::EndCombo();
        }
        ui::InfoTip("Honest Color Profiles & Bit Depth",
                    "Standard HDR enables non-Log Video HDR (EDR) where supported. HLG BT.2020 and Apple Log/Log 2 capture genuine 10-bit HEVC Main10 streams.",
                    "Plain HLG is NOT labeled Dolby Vision 8.4 because VideoToolbox live streams lack Dolby RPU metadata. Windows virtual camera (cloudecam_vcam.dll) outputs 8-bit NV12.",
                    "Incompatible profiles for the current lens, resolution, FPS, or Cinematic mode are disabled.", uiScale);

        std::string activeClr = js::Raw(stJson, "colorActive");
        int bitDepth = js::Int(stJson, "bitDepth", 8);
        ImGui::TextDisabled("Stream: %d-bit (%s)  |  vCam: 8-bit NV12",
                            bitDepth, activeClr.empty() ? "sRGB" : activeClr.c_str());

        std::string colorDbg = js::Raw(stJson, "colorDebug");
        if (!colorDbg.empty()) {
            ImGui::TextDisabled("Sensor: %s", colorDbg.c_str());
        }

        bool rawPass = js::Bool(stJson, "rawPass");
        if (ImGui::Checkbox("Raw Passthrough (grade elsewhere)", &rawPass)) sendSet("rawPass", rawPass ? "true" : "false");
        ui::InfoTip("Raw Passthrough vs Native Grade",
                    "Sends untouched 10-bit HDR/Log video directly to PC/editor without phone-side LUTs, retouch, or blur.",
                    "Capture/encoder 10-bit depth stays active whenever a 10-bit profile is chosen, even with Raw Passthrough OFF.", nullptr, uiScale);

        bool phoneTM = js::Bool(stJson, "toneMappedOnPhone", false);
        bool tmPhone = js::Bool(stJson, "toneMapLog", false);
        if (ImGui::Checkbox("iPhone: Send HDR / Log as Rec.709", &tmPhone)) sendSet("toneMapLog", tmPhone ? "true" : "false");
        ui::InfoTip("Convert HDR / Log -> Rec.709 on iPhone",
                    "Converts HLG, Standard HDR, Apple Log, and Log 2 into ready-to-use Rec.709 video directly on iPhone using official curves. PC auto-skips double conversion.",
                    "Outputs 8-bit Rec.709 instead of raw 10-bit Log/HDR. Turn OFF if grading raw 10-bit on PC.", nullptr, uiScale);
        ImGui::EndDisabled();

        if (phoneTM) {
            ImGui::TextColored(ImVec4(0.45f, 0.85f, 0.62f, 1.0f),
                               "iPhone is already sending Rec.709 (PC skips double-conversion).");
        }

        if (u.scene) {
            bool pcRec709 = u.scene->color.toneMapLog;
            ImGui::BeginDisabled(phoneTM);
            if (ImGui::Button(pcRec709 ? "PC Convert HDR/Log -> Rec.709: ON" : "Convert HDR / Log -> Rec.709 (PC)", ImVec2(-1, 34.0f * uiScale))) {
                u.scene->color.toneMapLog = !pcRec709;
                if (u.settings) {
                    u.settings->previewToneMapLog = u.scene->color.toneMapLog;
                    if (u.onPreviewToneMapChanged) u.onPreviewToneMapChanged(u.settings->previewToneMapLog);
                    if (u.onSaveSettings) u.onSaveSettings();
                }
            }
            ImGui::EndDisabled();
            ui::InfoTip("PC One-Click HDR / Log -> Rec.709",
                        "Uses official Apple Log (Sept 2023) & BT.2100 HLG curves with soft gamut & highlight shoulder (never crushes mid-gray dark!). Applies to Preview, Virtual Camera, AND MP4 recording.",
                        "Uses CPU on full-res frames when active for Virtual Camera/Recording.", nullptr, uiScale);
        }

        if (u.settings) {
            ImGui::BeginDisabled(phoneTM);
            if (ImGui::Checkbox("PC Preview Only: HDR / Log -> Rec.709", &u.settings->previewToneMapLog)) {
                if (u.onPreviewToneMapChanged) u.onPreviewToneMapChanged(u.settings->previewToneMapLog);
                if (u.onSaveSettings) u.onSaveSettings();
            }
            ImGui::EndDisabled();
            ui::InfoTip("Preview-Only Tone Mapping",
                        "Gives flat Apple Log / HLG / HDR footage natural Rec.709 contrast ONLY in the PC preview window.",
                        "Does NOT alter the encoded stream, recording, or virtual camera output.", nullptr, uiScale);
        }

        DrawSectionHeading("iPhone Image Adjustments", u.fonts);
        ImGui::BeginDisabled(!linked || js::Bool(stJson, "lowestLatency") || js::Bool(stJson, "rawPass"));
        float bri = js::Float(stJson, "bright", 0), con = js::Float(stJson, "contrast", 1);
        float sat = js::Float(stJson, "sat", 1), shp = js::Float(stJson, "sharp", 0), vig = js::Float(stJson, "vignette", 0);
        if (CleanSliderFloat("Brightness", &bri, -0.5f, 0.5f, "%+.2f", uiScale)) sendSet("bright", std::to_string(bri));
        if (CleanSliderFloat("Contrast", &con, 0.5f, 1.8f, "%.2f", uiScale)) sendSet("contrast", std::to_string(con));
        if (CleanSliderFloat("Saturation", &sat, 0.0f, 2.0f, "%.2f", uiScale)) sendSet("sat", std::to_string(sat));
        if (CleanSliderFloat("Sharpness", &shp, 0.0f, 2.0f, "%.2f", uiScale)) sendSet("sharp", std::to_string(shp));
        if (CleanSliderFloat("Vignette", &vig, 0.0f, 2.0f, "%.2f", uiScale)) sendSet("vignette", std::to_string(vig));
        ImGui::EndDisabled();

        if (u.scene) {
            DrawSectionHeading("PC Grade & .cube LUT", u.fonts);
            ImGui::Checkbox("PC Grade Enabled", &u.scene->color.enabled);
            ImGui::SameLine();
            ImGui::BeginDisabled(phoneTM);
            ImGui::Checkbox("PC Log -> Rec.709", &u.scene->color.toneMapLog);
            ImGui::EndDisabled();
            if (ImGui::Button("Load .cube LUT...") && u.pickFile) {
                std::string p = u.pickFile(L"Cube LUT (*.cube)\0*.cube\0All Files\0*.*\0");
                if (!p.empty()) u.scene->color.lut.LoadCube(p);
            }
            if (u.scene->color.lut.size >= 2) {
                ImGui::SameLine();
                if (ImGui::Button("Clear LUT")) u.scene->color.lut.Clear();
                ImGui::TextDisabled("Active LUT: %s (%d^3)", u.scene->color.lut.name.c_str(), u.scene->color.lut.size);
                ImGui::SliderFloat("LUT Intensity", &u.scene->color.lutIntensity, 0, 1);
            }
            if (u.scene->color.enabled) {
                ImGui::SliderFloat("PC Exposure (EV)", &u.scene->color.exposure, -2, 2);
                ImGui::SliderFloat("PC Contrast", &u.scene->color.contrast, 0.5f, 1.8f);
                ImGui::SliderFloat("PC Saturation", &u.scene->color.saturation, 0, 2);
                ImGui::SliderFloat("PC Warmth", &u.scene->color.warmth, -1, 1);
                ImGui::SliderFloat("PC Vignette", &u.scene->color.vignette, 0, 1);
            }
        }
    }

    // ===================== 3. EFFECTS (RETOUCH & BACKGROUND) =====================
    else if (u.activeTab == 2) {
        bool pcOffHere = (u.scene && u.scene->pcEffects.enabled) || js::Bool(stJson, "pcOffload", false);
        bool blocked = !pcOffHere && (js::Bool(stJson, "lowestLatency") || js::Bool(stJson, "rawPass"));
        if (pcOffHere && u.scene) {
            u.scene->pcEffects.enabled = true;
            ImGui::TextColored(ImVec4(0.36f, 0.86f, 0.56f, 1.0f),
                               "PC Offload ON: Bokeh, Retouch & Blur run on your PC (0%% phone GPU load!).");
            DrawSectionHeading("PC Cinematic Bokeh (Offload)", u.fonts);
            ImGui::Checkbox("PC Simulated Cinematic Bokeh", &u.scene->pcEffects.cinematic);
            if (u.scene->pcEffects.cinematic) {
                CleanSliderFloat("PC Aperture", &u.scene->pcEffects.aperture, 1.4f, 16.0f, "f/%.1f", uiScale);
            }
            ui::InfoTip("PC Simulated Cinematic Bokeh",
                        "Real-time tracking portrait ellipsoid + skin/edge mask bokeh running multi-threaded on your PC.",
                        "Simulated software bokeh (not hardware TrueDepth/LiDAR depth map).", nullptr, uiScale);
            DrawSectionHeading("PC Face Retouch & Background", u.fonts);
            ImGui::Checkbox("PC Skin Retouch", &u.scene->pcEffects.retouch);
            if (u.scene->pcEffects.retouch) {
                CleanSliderFloat("Skin Smooth", &u.scene->pcEffects.retouchSmooth, 0, 1, "%.2f", uiScale);
                CleanSliderFloat("Pore Texture", &u.scene->pcEffects.retouchTexture, 0, 1, "%.2f", uiScale);
                CleanSliderFloat("Shine Control", &u.scene->pcEffects.retouchShine, 0, 1, "%.2f", uiScale);
                CleanSliderFloat("Soft-Skin Glow", &u.scene->pcEffects.retouchGlow, 0, 1, "%.2f", uiScale);
                CleanSliderFloat("Skin Warmth", &u.scene->pcEffects.retouchWarmth, -1, 1, "%+.2f", uiScale);
            }
            ImGui::Checkbox("PC Background Blur", &u.scene->pcEffects.bgBlur);
            if (u.scene->pcEffects.bgBlur) {
                CleanSliderFloat("PC Blur Radius", &u.scene->pcEffects.blurRadius, 4, 50, "%.0f", uiScale);
            }
        } else {
            if (blocked) {
                ImGui::TextColored(ImVec4(0.96f, 0.72f, 0.22f, 1.0f),
                                   js::Bool(stJson, "lowestLatency")
                                       ? "Bypassed while Lowest Latency Mode is ON."
                                       : "Bypassed while Raw Passthrough is ON (grade elsewhere).");
            }
            DrawSectionHeading("Pro Face Retouch", u.fonts);
            ImGui::BeginDisabled(!linked || blocked);
            bool rt = js::Bool(stJson, "retouch");
            if (ImGui::Checkbox("Frequency-Separation Retouch", &rt)) sendSet("retouch", rt ? "true" : "false");
            ui::InfoTip("Frequency-Separation Retouch",
                        "Zero-stall async Metal pipeline on SDR, Standard HDR, HLG BT.2020 & Apple Log without red shifts.",
                        "Uses extra iPhone GPU; toggle 'Process Everything on PC' in Camera to offload.", nullptr, uiScale);
            if (rt) {
                float rs = js::Float(stJson, "retouchSmooth", 0.45f), tx = js::Float(stJson, "retouchTexture", 0.65f);
                float sh = js::Float(stJson, "retouchShine", 0.35f), ue = js::Float(stJson, "retouchUnderEye", 0.25f);
                float ec = js::Float(stJson, "retouchEye", 0.35f), tt = js::Float(stJson, "retouchTeeth", 0.25f);
                float gl = js::Float(stJson, "retouchGlow", 0.0f), wm = js::Float(stJson, "retouchWarmth", 0.0f);
                if (CleanSliderFloat("Skin Smooth", &rs, 0, 1, "%.2f", uiScale)) sendSet("retouchSmooth", std::to_string(rs));
                if (CleanSliderFloat("Pore Texture", &tx, 0, 1, "%.2f", uiScale)) sendSet("retouchTexture", std::to_string(tx));
                if (CleanSliderFloat("Shine Control", &sh, 0, 1, "%.2f", uiScale)) sendSet("retouchShine", std::to_string(sh));
                if (CleanSliderFloat("Under-Eye Lift", &ue, 0, 1, "%.2f", uiScale)) sendSet("retouchUnderEye", std::to_string(ue));
                if (CleanSliderFloat("Eye Clarity", &ec, 0, 1, "%.2f", uiScale)) sendSet("retouchEye", std::to_string(ec));
                if (CleanSliderFloat("Teeth Brighten", &tt, 0, 1, "%.2f", uiScale)) sendSet("retouchTeeth", std::to_string(tt));
                if (CleanSliderFloat("Soft-Skin Glow", &gl, 0, 1, "%.2f", uiScale)) sendSet("retouchGlow", std::to_string(gl));
                if (CleanSliderFloat("Skin Warmth", &wm, -1, 1, "%+.2f", uiScale)) sendSet("retouchWarmth", std::to_string(wm));
                ImGui::TextDisabled("Async mailbox + cached Metal filters (zero createCGImage stalls).");
            }

            DrawSectionHeading("Background Replacement & Blur", u.fonts);
            static const char* bgs[] = {"Off", "Blur", "Replace", "Green key", "Blue key"};
            std::string curBg = js::Raw(stJson, "bg");
            int bgIdx = 0; for (int i = 0; i < 5; ++i) if (curBg == bgs[i]) bgIdx = i;
            if (ImGui::Combo("Background", &bgIdx, bgs, 5)) sendSet("bg", std::string("\"") + bgs[bgIdx] + "\"");
            if (bgIdx == 1) {
                float bl = js::Float(stJson, "blur", 18);
                if (ImGui::SliderFloat("Blur radius", &bl, 4, 50)) sendSet("blur", std::to_string(bl));
            }
            ImGui::EndDisabled();
        }
    }

    // ===================== 4. AUDIO & MIC =====================
    else if (u.activeTab == 3) {
        DrawSectionHeading("iPhone Microphone", u.fonts);
        ImGui::BeginDisabled(!linked);
        bool aEn = js::Bool(stJson, "audioEnabled", true);
        bool aMt = js::Bool(stJson, "audioMuted");
        if (ImGui::Checkbox("Stream iPhone Mic", &aEn)) sendSet("audioEnabled", aEn ? "true" : "false");
        ImGui::SameLine();
        if (ImGui::Checkbox("Mute Mic", &aMt)) sendSet("audioMuted", aMt ? "true" : "false");
        std::string aStat = js::Raw(stJson, "audioStatus");
        bool aRun = js::Bool(stJson, "audioRunning", false);
        int aTx = js::Int(stJson, "audioPackets", 0);
        if (!aStat.empty() || u.audioRxPackets > 0) {
            ImGui::TextColored(aRun ? ImVec4(0.36f, 0.86f, 0.56f, 1.0f) : ImVec4(0.96f, 0.68f, 0.24f, 1.0f),
                               "%s", aStat.empty() ? (aRun ? "Mic live" : "Mic idle") : aStat.c_str());
            ImGui::TextDisabled("Phone pkts: %d  |  PC received: %llu", aTx, (unsigned long long)u.audioRxPackets);
        }

        auto mUIDs = js::Arr(js::Raw(stJson, "micUIDs"));
        auto mNames = js::Arr(js::Raw(stJson, "micNames"));
        std::string curUID = js::Raw(stJson, "micUID");
        std::string curMicName = "System Default";
        for (size_t i = 0; i < mUIDs.size(); ++i) if (mUIDs[i] == curUID && i < mNames.size()) curMicName = mNames[i];
        if (ImGui::BeginCombo("Microphone", curMicName.c_str())) {
            if (ImGui::Selectable("System Default", curUID.empty())) sendSet("micUID", "\"\"");
            for (size_t i = 0; i < mUIDs.size(); ++i) {
                std::string lbl = i < mNames.size() ? mNames[i] : mUIDs[i];
                if (ImGui::Selectable(lbl.c_str(), mUIDs[i] == curUID)) sendSet("micUID", "\"" + js::Escape(mUIDs[i]) + "\"");
            }
            ImGui::EndCombo();
        }
        auto mSrc = js::Arr(js::Raw(stJson, "micSources"));
        if (!mSrc.empty()) {
            std::string cs = js::Raw(stJson, "micSource");
            if (ImGui::BeginCombo("Capsule", cs.empty() ? "Default" : cs.c_str())) {
                for (auto& s : mSrc) if (ImGui::Selectable(s.c_str(), s == cs)) sendSet("micSource", "\"" + js::Escape(s) + "\"");
                ImGui::EndCombo();
            }
        }
        auto mPol = js::Arr(js::Raw(stJson, "micPolars"));
        if (!mPol.empty()) {
            std::string cp = js::Raw(stJson, "micPolar");
            if (ImGui::BeginCombo("Polar Pattern", cp.empty() ? "Default" : cp.c_str())) {
                for (auto& s : mPol) if (ImGui::Selectable(s.c_str(), s == cp)) sendSet("micPolar", "\"" + js::Escape(s) + "\"");
                ImGui::EndCombo();
            }
        }
        int rateIdx = js::Int(stJson, "audioRate", 48000) < 46000 ? 0 : 1;
        static const char* rates[] = {"44.1 kHz", "48 kHz"};
        if (ImGui::Combo("Sample Rate", &rateIdx, rates, 2)) sendSet("audioRate", rateIdx == 0 ? "44100" : "48000");
        int chIdx = std::clamp(js::Int(stJson, "audioChMode"), 0, 2);
        static const char* chs[] = {"Mono", "Stereo", "Dual Mono"};
        if (ImGui::Combo("Channels", &chIdx, chs, 3)) sendSet("audioChMode", std::to_string(chIdx));
        float aGain = js::Float(stJson, "audioGain", 1.0f);
        if (ImGui::SliderFloat("iPhone Gain", &aGain, 0, 4, "%.2fx")) sendSet("audioGain", std::to_string(aGain));
        bool hpf = js::Bool(stJson, "audioHPF");
        if (ImGui::Checkbox("80 Hz High-Pass", &hpf)) sendSet("audioHPF", hpf ? "true" : "false");
        ImGui::SameLine();
        bool vi = js::Bool(stJson, "audioVoiceIso");
        if (ImGui::Checkbox("Voice Isolation", &vi)) sendSet("audioVoiceIso", vi ? "true" : "false");
        ImGui::EndDisabled();

        DrawSectionHeading("Live VU Meters", u.fonts);
        DrawVuMeterScaled("L", u.vuL, uiScale);
        DrawVuMeterScaled("R", u.vuR, uiScale);

        DrawSectionHeading("PC Live Listen & Mixer", u.fonts);
        if (ImGui::Checkbox("Live Listen (monitor on PC)", &u.liveListen)) {
            if (u.onAudioParamsChanged) u.onAudioParamsChanged();
        }
        ui::InfoTip("Live Listen Monitoring",
                    "Monitor your iPhone mic through headphones or route into VB-Cable for Zoom/Discord/OBS.",
                    "Use headphones to avoid speaker feedback loops.", nullptr, uiScale);
        if (!u.audioOutNames.empty() && ImGui::BeginCombo("Output Device", u.audioOutNames[std::clamp(u.selectedAudioOut, 0, (int)u.audioOutNames.size() - 1)].c_str())) {
            for (int i = 0; i < (int)u.audioOutNames.size(); ++i) {
                if (ImGui::Selectable(u.audioOutNames[i].c_str(), i == u.selectedAudioOut)) {
                    u.selectedAudioOut = i;
                    if (u.onAudioRestart) u.onAudioRestart();
                }
            }
            ImGui::EndCombo();
        }
        if (ImGui::SliderFloat("Monitor Volume", &u.monitorVol, 0, 2, "%.2f") && u.onAudioParamsChanged) u.onAudioParamsChanged();
        if (ImGui::SliderInt("Listen Buffer (ms)", &u.audioBufMs, 10, 120) && u.onAudioRestart) u.onAudioRestart();
        if (ImGui::SliderFloat("Phone Volume", &u.phoneVol, 0, 2, "%.2f") && u.onAudioParamsChanged) u.onAudioParamsChanged();
        if (ImGui::SliderFloat("Noise Gate", &u.noiseGateDb, -70, -20, "%.0f dB") && u.onAudioParamsChanged) u.onAudioParamsChanged();
        if (ImGui::Checkbox("Mix PC Microphone", &u.mixPcMic) && u.onAudioParamsChanged) u.onAudioParamsChanged();
        if (u.mixPcMic && !u.audioInNames.empty() && ImGui::BeginCombo("PC Mic", u.audioInNames[std::clamp(u.selectedAudioIn, 0, (int)u.audioInNames.size() - 1)].c_str())) {
            for (int i = 0; i < (int)u.audioInNames.size(); ++i) {
                if (ImGui::Selectable(u.audioInNames[i].c_str(), i == u.selectedAudioIn)) {
                    u.selectedAudioIn = i;
                    if (u.onAudioParamsChanged) u.onAudioParamsChanged();
                }
            }
            ImGui::EndCombo();
        }
        if (ImGui::Checkbox("Mix System Audio (recording)", &u.mixLoopback) && u.onAudioParamsChanged) u.onAudioParamsChanged();
        if (ImGui::Button("Refresh Audio Devices") && u.onAudioRefresh) u.onAudioRefresh();
    }

    // ===================== 5. SCENES, OVERLAYS & PRESETS =====================
    else if (u.activeTab == 4 && u.scene) {
        DrawSectionHeading("Factory Studio Presets", u.fonts);
        auto applyBatch = [&](const std::vector<std::pair<const char*, const char*>>& kvs) {
            for (auto& kv : kvs) sendSet(kv.first, kv.second);
        };
        ImGui::BeginDisabled(!linked);
        if (ImGui::Button("Back 4K30 Cinematic f/2.0 (Default)", ImVec2(-1, 32.0f * uiScale)))
            applyBatch({{"lowestLatency","false"},{"lens","\"Main\""},{"mode","\"3840x2160\""},{"fps","30"},{"cinematic","true"},{"aperture","2.0"},{"colorProfile","\"srgb\""},{"rawPass","false"}});
        if (ImGui::Button("Lowest Latency Call", ImVec2(-1, 32.0f * uiScale)))
            applyBatch({{"lowestLatency","true"},{"colorProfile","\"srgb\""},{"stab","0"},{"crop","0"},{"cinematic","false"},{"retouch","false"}});
        if (ImGui::Button("Standard HDR (Video HDR, non-Log)", ImVec2(-1, 32.0f * uiScale)))
            applyBatch({{"lowestLatency","false"},{"colorProfile","\"hdr\""},{"rawPass","false"}});
        if (ImGui::Button("Apple Log 2 Raw (Resolve)", ImVec2(-1, 32.0f * uiScale)))
            applyBatch({{"lowestLatency","false"},{"cinematic","false"},{"colorProfile","\"log2\""},{"rawPass","true"},{"codec","\"HEVC\""}});
        if (ImGui::Button("Portrait Retouch Studio", ImVec2(-1, 32.0f * uiScale)))
            applyBatch({{"lowestLatency","false"},{"rawPass","false"},{"retouch","true"},{"retouchSmooth","0.45"},{"retouchTexture","0.7"},{"retouchEye","0.35"}});
        if (ImGui::Button("9:16 Tall Creator", ImVec2(-1, 32.0f * uiScale)))
            applyBatch({{"lens","\"Front\""},{"crop","1"},{"angle","0"},{"cinematic","false"}});
        if (ImGui::Button("Reset All Defaults", ImVec2(-1, 32.0f * uiScale))) sendRaw("{\"cmd\":\"reset\"}");
        ImGui::EndDisabled();

        if (u.presets && u.presetName) {
            DrawSectionHeading("Saved User Presets", u.fonts);
            ImGui::InputText("Preset Name", u.presetName, u.presetNameSize);
            if (ImGui::Button("Save Current State", ImVec2(-1, 32.0f * uiScale)) && linked) {
                u.presets->push_back({ u.presetName, stJson });
                if (u.onSavePresets) u.onSavePresets();
            }
            int delP = -1;
            for (int i = 0; i < (int)u.presets->size(); ++i) {
                ImGui::PushID(i);
                if (ImGui::Button((*u.presets)[i].name.c_str(), ImVec2(-64.0f * uiScale, 30.0f * uiScale)) && linked) {
                    const auto& j = (*u.presets)[i].json;
                    for (const char* k : {"colorProfile","rawPass","lens","cinematic","crop","angle","mirror","stab","zoom","ev","retouch","retouchSmooth","retouchTexture","bright","contrast","sat","sharp"}) {
                        std::string v = js::Raw(j, k);
                        if (v.empty()) continue;
                        bool isStr = (std::string(k) == "colorProfile" || std::string(k) == "lens");
                        sendSet(k, isStr ? ("\"" + v + "\"") : v);
                    }
                }
                ImGui::SameLine();
                if (ImGui::Button("Del", ImVec2(54.0f * uiScale, 30.0f * uiScale))) delP = i;
                ImGui::PopID();
            }
            if (delP >= 0) {
                u.presets->erase(u.presets->begin() + delP);
                if (u.onSavePresets) u.onSavePresets();
            }
        }
        DrawSectionHeading("Privacy & Picture-in-Picture", u.fonts);
        ImGui::Checkbox("Privacy Screen Card", &u.scene->privacyCard);
        if (u.scene->privacyCard) {
            char tb[128]; strncpy_s(tb, u.scene->privacyTitle.c_str(), _TRUNCATE);
            if (ImGui::InputText("Message", tb, sizeof(tb))) u.scene->privacyTitle = tb;
            ImGui::ColorEdit3("BG Color", u.scene->privacyBg);
        }
        ImGui::Checkbox("Picture-in-Picture (PC Webcam)", &u.scene->pipEnabled);
        if (u.scene->pipEnabled) {
            ImGui::SliderFloat("PIP Size", &u.scene->pipScale, 0.12f, 0.50f);
            ImGui::SliderFloat("PIP X", &u.scene->pipX, 0.0f, 0.9f);
            ImGui::SliderFloat("PIP Y", &u.scene->pipY, 0.0f, 0.9f);
        }

        DrawSectionHeading("Overlays (drag on preview)", u.fonts);
        if (ImGui::Button("+ Text")) {
            OverlayItem o; o.kind = OVL_TEXT; o.label = "Text"; o.text = "CloudeCam Studio"; o.y = 0.08f;
            u.scene->overlays.push_back(o);
        }
        ImGui::SameLine();
        if (ImGui::Button("+ Lower-Third")) {
            OverlayItem o; o.kind = OVL_LOWER_THIRD; o.label = "Lower-Third"; o.text = "Your Name"; o.subtext = "Live Host";
            u.scene->overlays.push_back(o);
        }
        ImGui::SameLine();
        if (ImGui::Button("+ Logo") && u.pickFile) {
            std::string p = u.pickFile(L"Images (*.png;*.jpg)\0*.png;*.jpg;*.jpeg\0All\0*.*\0");
            if (!p.empty()) {
                OverlayItem o; o.kind = OVL_IMAGE; o.label = "Logo"; o.imagePath = p; o.x = 0.78f; o.y = 0.05f; o.scale = 0.7f;
                u.scene->overlays.push_back(o);
            }
        }
        int removeIdx = -1;
        for (int i = 0; i < (int)u.scene->overlays.size(); ++i) {
            auto& o = u.scene->overlays[i];
            ImGui::PushID(i);
            if (ImGui::CollapsingHeader(o.label.c_str(), ImGuiTreeNodeFlags_DefaultOpen)) {
                ImGui::Checkbox("Visible", &o.visible);
                ImGui::SameLine();
                if (ImGui::Button("Delete")) removeIdx = i;
                if (o.kind != OVL_IMAGE) {
                    char tb[128]; strncpy_s(tb, o.text.c_str(), _TRUNCATE);
                    if (ImGui::InputText("Title", tb, sizeof(tb))) o.text = tb;
                    if (o.kind == OVL_LOWER_THIRD) {
                        char sb[128]; strncpy_s(sb, o.subtext.c_str(), _TRUNCATE);
                        if (ImGui::InputText("Subtitle", sb, sizeof(sb))) o.subtext = sb;
                        ImGui::ColorEdit4("Banner BG", o.bgColor);
                    }
                    ImGui::ColorEdit3("Text Color", o.color);
                }
                ImGui::SliderFloat("Scale", &o.scale, 0.3f, 2.5f);
                ImGui::SliderFloat("Opacity", &o.opacity, 0.1f, 1.0f);
                ImGui::SliderFloat("Pos X", &o.x, 0, 0.95f);
                ImGui::SliderFloat("Pos Y", &o.y, 0, 0.95f);
            }
            ImGui::PopID();
        }
        if (removeIdx >= 0) u.scene->overlays.erase(u.scene->overlays.begin() + removeIdx);
    }

    // ===================== 6. SCOPES & GUIDES =====================
    else if (u.activeTab == 5 && u.scopes && u.scopeData) {
        DrawSectionHeading("Monitoring Scopes", u.fonts);
        ImGui::Checkbox("RGB + Luma Histogram", &u.scopes->showHistogram);
        ImGui::Checkbox("Waveform Monitor (IRE)", &u.scopes->showWaveform);
        DrawScopesPanels(*u.scopeData, *u.scopes, uiScale);

        DrawSectionHeading("Exposure & Focus Assist", u.fonts);
        ImGui::Checkbox("Focus Peaking", &u.scopes->peakingEnabled);
        if (u.scopes->peakingEnabled) {
            static const char* pCols[] = {"Red", "Green", "Blue", "White"};
            ImGui::Combo("Peaking Color", &u.scopes->peakingColor, pCols, 4);
            ImGui::SliderFloat("Peaking Threshold", &u.scopes->peakingThresh, 12, 90);
        }
        ImGui::Checkbox("Zebra Stripes", &u.scopes->zebraEnabled);
        if (u.scopes->zebraEnabled) ImGui::SliderFloat("Zebra Level", &u.scopes->zebraPct, 70, 100, "%.0f%%");
        ImGui::Checkbox("False Color (IRE Map)", &u.scopes->falseColor);
        ui::InfoTip("False Color",
                    "Purple=black, Blue=shadows, Green=mid gray, Pink=skin, Yellow=bright, Red=clipped.",
                    "Preview-only assist; never affects virtual camera or recordings.", nullptr, uiScale);

        DrawSectionHeading("Frame Guides & Anamorphic", u.fonts);
        ImGui::Checkbox("Rule of Thirds Grid", &u.scopes->showGrid);
        ImGui::Checkbox("Crosshair", &u.scopes->showCrosshair);
        ImGui::Checkbox("Safe Areas (80/90%)", &u.scopes->showSafeArea);
        ImGui::Checkbox("Timecode", &u.scopes->showTimecode);
        static const char* guides[] = {"Off", "16:9", "9:16", "2.39:1", "4:3", "1:1"};
        ImGui::Combo("Frame Guide", &u.scopes->guideAspect, guides, 6);
        static const float dsVals[] = {1.0f, 1.33f, 1.5f, 1.55f, 2.0f};
        static const char* dsNames[] = {"1.0x (Off)", "1.33x", "1.5x", "1.55x", "2.0x"};
        int dsIdx = 0; for (int i = 0; i < 5; ++i) if (fabs(u.scopes->desqueeze - dsVals[i]) < 0.05f) dsIdx = i;
        if (ImGui::Combo("Anamorphic De-squeeze", &dsIdx, dsNames, 5)) u.scopes->desqueeze = dsVals[dsIdx];
    }

    // ===================== 7. RECORD, STREAM & CONNECT =====================
    else if (u.activeTab == 6) {
        DrawSectionHeading("Local PC Recording (MP4)", u.fonts);
        if (!u.recording) {
            if (ImGui::Button("Start PC Recording", ImVec2(-1, 38.0f * uiScale)) && u.onToggleRecord) u.onToggleRecord(true);
        } else {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.76f, 0.16f, 0.16f, 1.0f));
            if (ImGui::Button("Stop PC Recording", ImVec2(-1, 38.0f * uiScale)) && u.onToggleRecord) u.onToggleRecord(false);
            ImGui::PopStyleColor();
            ImGui::TextColored(ImVec4(1.0f, 0.36f, 0.36f, 1.0f), "REC  %.1fs  (continues if preview pauses)", u.recordingElapsed);
        }
        if (ImGui::Button("Save Full-Res PNG Snapshot", ImVec2(-1, 34.0f * uiScale)) && u.onSnapshot) u.onSnapshot();
        if (!u.recordStatus.empty()) ImGui::TextWrapped("%s", u.recordStatus.c_str());

        DrawSectionHeading("iPhone Local Recording (.mov)", u.fonts);
        ImGui::BeginDisabled(!linked);
        bool iRec = js::Bool(stJson, "localRec");
        if (ImGui::Button(iRec ? "Stop iPhone Record" : "Start iPhone Record", ImVec2(-1, 34.0f * uiScale)) && u.onPhoneRecord) {
            u.onPhoneRecord(!iRec);
        }
        ImGui::EndDisabled();
        std::string iNote = js::Raw(stJson, "localRecNote");
        if (!iNote.empty()) ImGui::TextDisabled("%s", iNote.c_str());

        DrawSectionHeading("RTMP Live Stream (ffmpeg)", u.fonts);
        if (u.rtmpUrl) ImGui::InputText("RTMP URL", u.rtmpUrl, u.rtmpUrlSize);
        if (u.rtmpKey) ImGui::InputText("Stream Key", u.rtmpKey, u.rtmpKeySize, ImGuiInputTextFlags_Password);
        if (!u.rtmpActive) {
            if (ImGui::Button("Go Live (RTMP)", ImVec2(-1, 34.0f * uiScale)) && u.onToggleRtmp) u.onToggleRtmp(true);
        } else {
            if (ImGui::Button("Stop RTMP", ImVec2(-1, 34.0f * uiScale)) && u.onToggleRtmp) u.onToggleRtmp(false);
        }

        DrawSectionHeading("Manual Wi-Fi Connection", u.fonts);
        if (u.ipBuf) ImGui::InputText("Phone IP", u.ipBuf, u.ipBufSize);
        if (ImGui::Button("Connect Wi-Fi IP") && u.ipBuf && u.onConnectWifi) {
            u.onConnectWifi(u.ipBuf);
        }

        DrawDiagnosticsPanel(u, uiScale);
    }

    ImGui::PopItemWidth();
    ImGui::EndChild();
}

inline void RenderStudioUI(StudioUIContext& u) {
    const float uiScale = u.fonts ? u.fonts->scale : 1.0f;
    ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->Pos);
    ImGui::SetNextWindowSize(vp->Size);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8.0f * uiScale, 8.0f * uiScale));
    ImGui::Begin("CloudeCamRoot", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                 ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoSavedSettings |
                 ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

    PipelineState pState = u.diag ? u.diag->OverallState() : (u.linked ? PipelineState::Live : PipelineState::WaitingForPhone);
    const bool paused = u.idle && u.idle->IsPaused();

    // ==================== TOP STUDIO BAR ====================
    const float topH = 56.0f * uiScale;
    ImGui::BeginChild("TopBar", ImVec2(0, topH), true, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    {
        ImVec2 barMin = ImGui::GetWindowPos();
        float cy = barMin.y + topH * 0.5f;
        ImDrawList* dl = ImGui::GetWindowDrawList();

        // Brand mark + aperture icon
        ImGui::SetCursorPosX(12.0f * uiScale);
        ImVec2 icCenter(barMin.x + 25.0f * uiScale, cy);
        icons::Draw(dl, icons::Kind::Aperture, icCenter, 24.0f * uiScale, IM_COL32(72, 148, 255, 255));
        float titleH = (u.fonts && u.fonts->title) ? (21.0f * uiScale) : ImGui::GetTextLineHeight();
        ImGui::SetCursorPos(ImVec2(44.0f * uiScale, (topH - titleH) * 0.5f));
        if (u.fonts && u.fonts->title) ImGui::PushFont(u.fonts->title);
        ImGui::TextColored(ImVec4(0.97f, 0.98f, 1.0f, 1.0f), "CloudeCam");
        if (u.fonts && u.fonts->title) ImGui::PopFont();
        ImGui::SameLine(0.0f, 6.0f * uiScale);
        ImGui::SetCursorPosY((topH - ImGui::GetTextLineHeight()) * 0.5f + 1.0f * uiScale);
        ImGui::TextColored(ImVec4(0.55f, 0.65f, 0.85f, 1.0f), "Studio");

        // Connection / Pipeline State Pill
        ImGui::SameLine(0.0f, 16.0f * uiScale);
        ImVec4 sc = StateColor(pState);
        const char* stLbl = PipelineStateLabel(pState);
        ImVec2 pillTxtSz = ImGui::CalcTextSize(stLbl);
        ImVec2 pPos = ImGui::GetCursorScreenPos();
        float pillW = pillTxtSz.x + 28.0f * uiScale;
        float pillH = 28.0f * uiScale;
        float pillY = cy - pillH * 0.5f;
        dl->AddRectFilled(ImVec2(pPos.x, pillY), ImVec2(pPos.x + pillW, pillY + pillH),
                          ImGui::ColorConvertFloat4ToU32(ImVec4(sc.x * 0.22f, sc.y * 0.22f, sc.z * 0.22f, 0.95f)), pillH * 0.5f);
        dl->AddRect(ImVec2(pPos.x, pillY), ImVec2(pPos.x + pillW, pillY + pillH),
                    ImGui::ColorConvertFloat4ToU32(ImVec4(sc.x, sc.y, sc.z, 0.60f)), pillH * 0.5f, 0, 1.0f);
        dl->AddCircleFilled(ImVec2(pPos.x + 12.0f * uiScale, cy), 4.5f * uiScale, ImGui::ColorConvertFloat4ToU32(sc));
        dl->AddText(ImVec2(pPos.x + 21.0f * uiScale, cy - pillTxtSz.y * 0.5f), IM_COL32(244, 246, 252, 255), stLbl);
        ImGui::Dummy(ImVec2(pillW, pillH));

        // Right-aligned action cluster
        float btnH = 36.0f * uiScale;
        bool showFullLabels = (vp->Size.x >= 1340.0f * uiScale);
        float w709  = showFullLabels ? 86.0f * uiScale : 44.0f * uiScale;
        float wSnap = showFullLabels ? 88.0f * uiScale : 44.0f * uiScale;
        float wRec  = showFullLabels ? 84.0f * uiScale : 44.0f * uiScale;
        float wPriv = showFullLabels ? 92.0f * uiScale : 44.0f * uiScale;
        float wPaus = showFullLabels ? 94.0f * uiScale : 44.0f * uiScale;
        float wDiag = 44.0f * uiScale;
        float wInsp = 44.0f * uiScale;
        float gap = 6.0f * uiScale;
        float rightClusterW = w709 + wSnap + wRec + wPriv + wPaus + wDiag + wInsp + gap * 6.0f + 12.0f * uiScale;

        // Compact telemetry (only if room remains)
        float curX = ImGui::GetCursorPosX();
        float availBeforeRight = vp->Size.x - 16.0f * uiScale - rightClusterW;
        if (u.diag && availBeforeRight - (pPos.x - barMin.x + pillW) > 220.0f * uiScale) {
            ImGui::SameLine(0.0f, 14.0f * uiScale);
            if (u.fonts && u.fonts->mono) ImGui::PushFont(u.fonts->mono);
            ImGui::SetCursorPosY((topH - ImGui::GetTextLineHeight()) * 0.5f);
            ImGui::TextDisabled("%.0f fps | %.1f Mbps | %.1f ms | vCam %.0f",
                                u.diag->rxFps, u.diag->rxMbps, u.diag->decMs, u.diag->vcamFps);
            if (u.fonts && u.fonts->mono) ImGui::PopFont();
        }
        (void)curX;

        ImGui::SetCursorPos(ImVec2(std::max(10.0f, availBeforeRight), (topH - btnH) * 0.5f));
        bool tbPhoneTM = js::Bool(u.stateJson, "toneMappedOnPhone", false);
        bool r709On = !tbPhoneTM && u.scene && u.scene->color.toneMapLog;
        ImGui::BeginDisabled(tbPhoneTM);
        if (icons::IconButton("tb_709", icons::Kind::Color, showFullLabels ? "709" : "",
                              uiScale, ImVec2(w709, btnH), r709On, ImVec4(0.16f, 0.52f, 0.42f, 1.0f)) && u.scene) {
            u.scene->color.toneMapLog = !r709On;
            if (u.settings) {
                u.settings->previewToneMapLog = u.scene->color.toneMapLog;
                if (u.onPreviewToneMapChanged) u.onPreviewToneMapChanged(u.settings->previewToneMapLog);
                if (u.onSaveSettings) u.onSaveSettings();
            }
        }
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            ImGui::SetTooltip(tbPhoneTM
                ? "iPhone is already converting HDR/Log -> Rec.709 (PC double-conversion skipped)"
                : "One-Click HDR / HLG / Apple Log -> Rec.709 (Preview + Virtual Cam + Record)");

        ImGui::SameLine(0.0f, gap);
        if (icons::IconButton("tb_snap", icons::Kind::Snap, showFullLabels ? "Snap" : "", uiScale, ImVec2(wSnap, btnH)) && u.onSnapshot) {
            u.onSnapshot();
        }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Save Full-Res PNG Snapshot");

        ImGui::SameLine(0.0f, gap);
        if (icons::IconButton("tb_rec", icons::Kind::Record, showFullLabels ? (u.recording ? "Stop" : "Rec") : "",
                              uiScale, ImVec2(wRec, btnH), u.recording, ImVec4(0.82f, 0.17f, 0.17f, 1.0f)) && u.onToggleRecord) {
            u.onToggleRecord(!u.recording);
        }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip(u.recording ? "Stop Local MP4 Recording" : "Start Local MP4 Recording");

        ImGui::SameLine(0.0f, gap);
        bool priv = u.scene && u.scene->privacyCard;
        if (icons::IconButton("tb_priv", icons::Kind::Privacy, showFullLabels ? "Privacy" : "",
                              uiScale, ImVec2(wPriv, btnH), priv, ImVec4(0.62f, 0.36f, 0.08f, 1.0f)) && u.scene) {
            u.scene->privacyCard = !u.scene->privacyCard;
        }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Toggle Privacy Screen Card");

        ImGui::SameLine(0.0f, gap);
        if (icons::IconButton("tb_pause", paused ? icons::Kind::Play : icons::Kind::Pause,
                              showFullLabels ? (paused ? "Resume" : "Pause") : "",
                              uiScale, ImVec2(wPaus, btnH), paused, ImVec4(0.18f, 0.42f, 0.78f, 1.0f))) {
            if (u.onManualPause) u.onManualPause(!paused);
        }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Pause/Resume Local Preview Only (stream, vCam & recording keep running)");

        ImGui::SameLine(0.0f, gap);
        bool showDiag = u.settings && u.settings->showDiagnostics;
        if (icons::IconButton("tb_diag", icons::Kind::Diag, "", uiScale, ImVec2(wDiag, btnH), showDiag) && u.settings) {
            u.settings->showDiagnostics = !u.settings->showDiagnostics;
        }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Toggle 7-Stage Pipeline Diagnostics");

        ImGui::SameLine(0.0f, gap);
        bool showInsp = !u.settings || u.settings->inspectorOpen;
        if (icons::IconButton("tb_insp", icons::Kind::Inspector, "", uiScale, ImVec2(wInsp, btnH), showInsp) && u.settings) {
            u.settings->inspectorOpen = !u.settings->inspectorOpen;
            if (u.onSaveSettings) u.onSaveSettings();
        }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Show/Hide Inspector Panel");
    }
    ImGui::EndChild();

    // ==================== MAIN SPLIT: PREVIEW CANVAS | INSPECTOR ====================
    const float botH = 34.0f * uiScale;
    const float gapMain = 8.0f * uiScale;
    const bool showInsp = !u.settings || u.settings->inspectorOpen;
    const float availW = ImGui::GetContentRegionAvail().x;
    const float availH = std::max(120.0f, ImGui::GetContentRegionAvail().y - botH - 8.0f * uiScale);
    float inspW = 0.0f;
    if (showInsp) {
        inspW = std::clamp(availW * 0.30f, 330.0f * uiScale, 460.0f * uiScale);
        if (availW < 780.0f * uiScale) inspW = std::min(inspW, availW * 0.46f);
    }
    float canvasW = showInsp ? std::max(200.0f, availW - inspW - gapMain) : availW;

    // Preview Canvas (with optional collapsible Diagnostics drawer below it)
    const bool showDiagDrawer = u.settings && u.settings->showDiagnostics;
    float diagH = showDiagDrawer ? std::min(270.0f * uiScale, availH * 0.42f) : 0.0f;
    float pvCanvasH = showDiagDrawer ? (availH - diagH - 6.0f * uiScale) : availH;

    ImGui::BeginGroup();
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.025f, 0.027f, 0.036f, 1.0f));
    ImGui::BeginChild("CanvasPane", ImVec2(canvasW, pvCanvasH), true, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    {
        ImVec2 cPos = ImGui::GetCursorScreenPos();
        ImVec2 cSz = ImGui::GetContentRegionAvail();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(cPos, ImVec2(cPos.x + cSz.x, cPos.y + cSz.y), IM_COL32(7, 8, 11, 255));

        if (paused) {
            // Subtle dim backdrop showing last frame faintly if available + clean idle pause card
            if (u.previewTex && u.previewW > 0 && u.previewH > 0) {
                float dispW = u.previewW * (u.scopes ? u.scopes->desqueeze : 1.0f);
                float dispH = (float)u.previewH;
                float sc = std::min(cSz.x / dispW, cSz.y / dispH);
                float dw = dispW * sc, dh = dispH * sc;
                ImVec2 p0(cPos.x + (cSz.x - dw) * 0.5f, cPos.y + (cSz.y - dh) * 0.5f);
                ImVec2 p1(p0.x + dw, p0.y + dh);
                dl->AddImage(u.previewTex, p0, p1, ImVec2(0, 0), ImVec2(1, 1), IM_COL32(90, 96, 112, 160));
                dl->AddRectFilled(p0, p1, IM_COL32(7, 8, 12, 175));
            }
            float cardW = std::min(cSz.x - 40.0f * uiScale, 520.0f * uiScale);
            float cardH = 152.0f * uiScale;
            ImVec2 cp0(cPos.x + (cSz.x - cardW) * 0.5f, cPos.y + (cSz.y - cardH) * 0.5f);
            ImVec2 cp1(cp0.x + cardW, cp0.y + cardH);
            dl->AddRectFilled(cp0, cp1, IM_COL32(20, 23, 32, 240), 12.0f * uiScale);
            dl->AddRect(cp0, cp1, IM_COL32(70, 115, 195, 165), 12.0f * uiScale, 0, 1.5f);
            icons::Draw(dl, icons::Kind::MonitorOff, ImVec2((cp0.x + cp1.x) * 0.5f, cp0.y + 40.0f * uiScale), 34.0f * uiScale, IM_COL32(110, 175, 255, 255));
            const char* msg = u.idle->OverlayMessage();
            ImVec2 msz = ImGui::CalcTextSize(msg, nullptr, false, cardW - 36.0f * uiScale);
            dl->AddText(nullptr, 0.0f, ImVec2(cp0.x + (cardW - msz.x) * 0.5f, cp0.y + 72.0f * uiScale),
                        IM_COL32(236, 240, 248, 255), msg, nullptr, cardW - 36.0f * uiScale);
            const char* sub = "Streaming, virtual camera, audio, and recording remain active.";
            ImVec2 ssz = ImGui::CalcTextSize(sub, nullptr, false, cardW - 36.0f * uiScale);
            dl->AddText(nullptr, 0.0f, ImVec2(cp0.x + (cardW - ssz.x) * 0.5f, cp0.y + 114.0f * uiScale),
                        IM_COL32(148, 160, 184, 230), sub, nullptr, cardW - 36.0f * uiScale);
        } else if (u.previewTex && u.previewW > 0 && u.previewH > 0) {
            float dispW = u.previewW * (u.scopes ? u.scopes->desqueeze : 1.0f);
            float dispH = (float)u.previewH;
            float sc = std::min(cSz.x / dispW, cSz.y / dispH);
            float dw = dispW * sc, dh = dispH * sc;
            ImVec2 p0(cPos.x + (cSz.x - dw) * 0.5f, cPos.y + (cSz.y - dh) * 0.5f);
            ImVec2 p1(p0.x + dw, p0.y + dh);
            dl->AddImage(u.previewTex, p0, p1);
            dl->AddRect(p0, p1, IM_COL32(55, 62, 82, 180), 0.0f, 0, 1.0f);
            if (u.scopes) DrawGuidesOverPreview(dl, p0, p1, *u.scopes, u.elapsedSec, uiScale);

            // Overlay / PIP drag or tap-to-focus on live preview
            ImGui::SetCursorScreenPos(p0);
            ImGui::InvisibleButton("PreviewHit", ImVec2(dw, dh));
            ImVec2 mp = ImGui::GetIO().MousePos;
            float nx = (mp.x - p0.x) / std::max(1.0f, dw);
            float ny = (mp.y - p0.y) / std::max(1.0f, dh);
            if (ImGui::IsItemActivated() && u.scene) {
                u.dragOverlayIdx = -1; u.draggingPip = false;
                for (int i = (int)u.scene->overlays.size() - 1; i >= 0; --i) {
                    auto& o = u.scene->overlays[i];
                    if (!o.visible || o.cw <= 0) continue;
                    float ow = (float)o.cw / std::max(1, u.previewW), oh = (float)o.ch / std::max(1, u.previewH);
                    if (nx >= o.x && nx <= o.x + ow && ny >= o.y && ny <= o.y + oh) {
                        u.dragOverlayIdx = i; u.dragOffset = ImVec2(nx - o.x, ny - o.y); break;
                    }
                }
                if (u.dragOverlayIdx < 0 && u.scene->pipEnabled && nx >= u.scene->pipX && nx <= u.scene->pipX + u.scene->pipScale && ny >= u.scene->pipY) {
                    u.draggingPip = true; u.dragOffset = ImVec2(nx - u.scene->pipX, ny - u.scene->pipY);
                }
                if (u.dragOverlayIdx < 0 && !u.draggingPip && u.linked && u.sendRaw) {
                    float x = nx, y = ny;
                    if (js::Bool(u.stateJson, "mirror")) x = 1.0f - x;
                    int ang = js::Int(u.stateJson, "effAngle", 0) & 3;
                    float cu = x, cv = y;
                    if (ang == 1) { x = cv; y = 1.0f - cu; }
                    else if (ang == 2) { x = 1.0f - cu; y = 1.0f - cv; }
                    else if (ang == 3) { x = 1.0f - cv; y = cu; }
                    char b[128]; snprintf(b, sizeof(b), "{\"cmd\":\"focus\",\"x\":%.4f,\"y\":%.4f}", x, y);
                    u.sendRaw(b);
                }
            }
            if (ImGui::IsMouseDragging(0) && u.scene) {
                if (u.dragOverlayIdx >= 0 && u.dragOverlayIdx < (int)u.scene->overlays.size()) {
                    auto& o = u.scene->overlays[u.dragOverlayIdx];
                    o.x = std::clamp(nx - u.dragOffset.x, 0.0f, 0.95f);
                    o.y = std::clamp(ny - u.dragOffset.y, 0.0f, 0.95f);
                } else if (u.draggingPip) {
                    u.scene->pipX = std::clamp(nx - u.dragOffset.x, 0.0f, 0.90f);
                    u.scene->pipY = std::clamp(ny - u.dragOffset.y, 0.0f, 0.90f);
                }
            }
            if (ImGui::IsMouseReleased(0)) { u.dragOverlayIdx = -1; u.draggingPip = false; }

            // Subtle resolution + color badge top-left
            if (u.diag) {
                char badge[96];
                snprintf(badge, sizeof(badge), "%dx%d  %s  %d-bit%s",
                         u.diag->bridgeW > 0 ? u.diag->bridgeW : u.previewW,
                         u.diag->bridgeH > 0 ? u.diag->bridgeH : u.previewH,
                         u.diag->codec.empty() ? "LIVE" : u.diag->codec.c_str(),
                         u.diag->bitDepth,
                         u.diag->previewToneMapApplied ? "  TM" : "");
                ImVec2 bsz = ImGui::CalcTextSize(badge);
                ImVec2 bp0(p0.x + 12.0f * uiScale, p0.y + 12.0f * uiScale);
                dl->AddRectFilled(bp0, ImVec2(bp0.x + bsz.x + 16.0f * uiScale, bp0.y + bsz.y + 8.0f * uiScale),
                                  IM_COL32(8, 10, 15, 190), 6.0f * uiScale);
                dl->AddText(ImVec2(bp0.x + 8.0f * uiScale, bp0.y + 4.0f * uiScale), IM_COL32(238, 242, 250, 240), badge);
            }
        } else {
            // Honest diagnostic empty / waiting / error state card
            bool isErr = (pState == PipelineState::DecoderError || pState == PipelineState::PreviewError);
            float cardW = std::min(cSz.x - 40.0f * uiScale, 520.0f * uiScale);
            float cardH = 165.0f * uiScale;
            ImVec2 cp0(cPos.x + (cSz.x - cardW) * 0.5f, cPos.y + (cSz.y - cardH) * 0.5f);
            ImVec2 cp1(cp0.x + cardW, cp0.y + cardH);
            dl->AddRectFilled(cp0, cp1, IM_COL32(18, 20, 28, 238), 12.0f * uiScale);
            dl->AddRect(cp0, cp1, isErr ? IM_COL32(220, 75, 75, 190) : IM_COL32(55, 62, 82, 200), 12.0f * uiScale, 0, 1.5f);
            icons::Draw(dl, isErr ? icons::Kind::Alert : icons::Kind::Phone,
                        ImVec2((cp0.x + cp1.x) * 0.5f, cp0.y + 42.0f * uiScale), 34.0f * uiScale,
                        isErr ? IM_COL32(245, 92, 92, 255) : IM_COL32(115, 165, 245, 255));
            const char* head = PipelineStateLabel(pState);
            ImVec2 hsz = ImGui::CalcTextSize(head);
            dl->AddText(ImVec2(cp0.x + (cardW - hsz.x) * 0.5f, cp0.y + 72.0f * uiScale), IM_COL32(242, 245, 252, 255), head);

            std::string detail = u.statusText;
            if (isErr && u.diag) {
                detail = !u.diag->decoderError.empty() ? u.diag->decoderError :
                         (!u.diag->previewError.empty() ? u.diag->previewError : u.diag->rendererError);
            } else if (!u.linked) {
                detail = "Open CloudeCam on your iPhone (USB via Apple Devices or same Wi-Fi), or choose a PC webcam fallback in Camera.";
            }
            ImVec2 dsz = ImGui::CalcTextSize(detail.c_str(), nullptr, false, cardW - 40.0f * uiScale);
            dl->AddText(nullptr, 0.0f, ImVec2(cp0.x + (cardW - dsz.x) * 0.5f, cp0.y + 102.0f * uiScale),
                        IM_COL32(160, 170, 192, 240), detail.c_str(), nullptr, cardW - 40.0f * uiScale);
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();

    if (showDiagDrawer) {
        ImGui::BeginChild("DiagDrawer", ImVec2(canvasW, diagH), true);
        DrawDiagnosticsPanel(u, uiScale);
        ImGui::EndChild();
    }
    ImGui::EndGroup();

    if (showInsp) {
        ImGui::SameLine(0.0f, gapMain);
        ImGui::BeginChild("InspectorPane", ImVec2(inspW, availH), true, ImGuiWindowFlags_NoScrollbar);
        DrawInspectorBody(u, uiScale);
        ImGui::EndChild();
    }

    // ==================== BOTTOM STATUS BAR ====================
    ImGui::BeginChild("BottomBar", ImVec2(0, botH), true, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    std::string note = js::Raw(u.stateJson, "note");
    ImGui::SetCursorPosY((botH - ImGui::GetTextLineHeight()) * 0.5f - 1.0f);
    ImGui::TextDisabled("%s%s%s", u.statusText.c_str(), note.empty() ? "" : "   |   ", note.c_str());
    if (u.idle && u.settings && u.settings->autoPausePreview && !u.idle->IsPaused()) {
        char idleTxt[48]; snprintf(idleTxt, sizeof(idleTxt), "Idle pause in %.0fs", u.idle->RemainingSec(u.nowSec));
        ImVec2 isz = ImGui::CalcTextSize(idleTxt);
        ImGui::SameLine(std::max(10.0f, ImGui::GetWindowWidth() - isz.x - 16.0f * uiScale));
        ImGui::TextDisabled("%s", idleTxt);
    }
    ImGui::EndChild();

    ImGui::End();
    ImGui::PopStyleVar();
}
