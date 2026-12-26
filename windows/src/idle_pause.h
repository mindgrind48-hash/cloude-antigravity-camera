#pragma once
// Independent desktop-side automatic preview pause controller (default: ON, 60s idle).
// Pausing preview ONLY suspends local preview conversion/rendering; streaming, decode,
// virtual camera, audio, and recording remain completely uninterrupted.
#include <windows.h>
#include <shlobj.h>
#include <algorithm>
#include <cstdio>
#include <fstream>
#include <string>

struct StudioSettings {
    bool autoPausePreview = true;
    int pauseTimeoutSec = 60;       // 30 / 60 / 90 / 120 / Custom (5..3600)
    bool previewToneMapLog = true;  // Preview-only Log -> Rec.709 curve
    int previewMaxDim = 1920;       // 640 / 960 / 1280 / 1920 / 3840 (GPU HLSL = zero latency cost!)
    bool inspectorOpen = true;
    bool showDiagnostics = false;
};

inline std::wstring StudioSettingsPath() {
    wchar_t dir[MAX_PATH] = {};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, 0, dir))) {
        std::wstring d = std::wstring(dir) + L"\\CloudeCam";
        CreateDirectoryW(d.c_str(), nullptr);
        return d + L"\\studio_settings.ini";
    }
    return L"studio_settings.ini";
}

inline StudioSettings LoadStudioSettings(const std::wstring& path = StudioSettingsPath()) {
    StudioSettings s;
    std::ifstream f(path);
    std::string line;
    while (std::getline(f, line)) {
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq);
        std::string v = line.substr(eq + 1);
        int iv = atoi(v.c_str());
        if (k == "autoPausePreview") s.autoPausePreview = (iv != 0);
        else if (k == "pauseTimeoutSec") s.pauseTimeoutSec = std::clamp(iv, 5, 3600);
        else if (k == "previewToneMapLog") s.previewToneMapLog = (iv != 0);
        else if (k == "previewMaxDim") s.previewMaxDim = std::clamp(iv, 480, 3840);
        else if (k == "inspectorOpen") s.inspectorOpen = (iv != 0);
    }
    return s;
}

inline void SaveStudioSettings(const StudioSettings& s, const std::wstring& path = StudioSettingsPath()) {
    std::ofstream f(path, std::ios::trunc);
    if (!f) return;
    f << "autoPausePreview=" << (s.autoPausePreview ? 1 : 0) << "\n";
    f << "pauseTimeoutSec=" << std::clamp(s.pauseTimeoutSec, 5, 3600) << "\n";
    f << "previewToneMapLog=" << (s.previewToneMapLog ? 1 : 0) << "\n";
    f << "previewMaxDim=" << std::clamp(s.previewMaxDim, 480, 3840) << "\n";
    f << "inspectorOpen=" << (s.inspectorOpen ? 1 : 0) << "\n";
}

class IdlePauseController {
public:
    bool enabled = true;
    int timeoutSec = 60;

    void Reset(double nowSec) {
        initialized_ = true;
        lastInputSec_ = nowSec;
        idlePaused_ = false;
        manualPaused_ = false;
        hasMouse_ = false;
    }

    void Configure(bool enable, int timeoutSeconds, double nowSec) {
        enabled = enable;
        timeoutSec = std::clamp(timeoutSeconds, 5, 3600);
        if (!enabled) idlePaused_ = false;
        if (!initialized_) { initialized_ = true; lastInputSec_ = nowSec; }
    }

    /// Returns true if preview resumed from idle pause on this event.
    bool NotifyInteraction(double nowSec) {
        initialized_ = true;
        lastInputSec_ = nowSec;
        if (idlePaused_) {
            idlePaused_ = false;
            return true;
        }
        return false;
    }

    /// Ignores zero-delta mouse jitter reported by some drivers/remote desktops.
    bool NotifyMouseMove(int x, int y, double nowSec) {
        if (hasMouse_ && x == lastMouseX_ && y == lastMouseY_) return false;
        hasMouse_ = true;
        lastMouseX_ = x;
        lastMouseY_ = y;
        return NotifyInteraction(nowSec);
    }

    /// User-requested manual pause/resume (overrides idle until clicked again).
    void SetManualPause(bool pause, double nowSec) {
        manualPaused_ = pause;
        if (!pause) {
            idlePaused_ = false;
            lastInputSec_ = nowSec;
        }
    }

    bool IsManualPaused() const { return manualPaused_; }
    bool IsIdlePaused() const { return idlePaused_; }
    bool IsPaused() const { return manualPaused_ || idlePaused_; }

    /// Evaluates idle timeout. Returns true if state changed this tick.
    bool Tick(double nowSec) {
        if (!initialized_) { initialized_ = true; lastInputSec_ = nowSec; return false; }
        if (!enabled || manualPaused_) {
            if (idlePaused_) { idlePaused_ = false; return true; }
            return false;
        }
        if (!idlePaused_ && (nowSec - lastInputSec_) >= (double)timeoutSec) {
            idlePaused_ = true;
            return true;
        }
        return false;
    }

    double IdleElapsedSec(double nowSec) const {
        if (!initialized_) return 0.0;
        return std::max(0.0, nowSec - lastInputSec_);
    }

    double RemainingSec(double nowSec) const {
        if (!enabled || manualPaused_ || idlePaused_) return 0.0;
        return std::max(0.0, (double)timeoutSec - IdleElapsedSec(nowSec));
    }

    const char* OverlayMessage() const {
        if (manualPaused_) return "Preview paused manually. Click Resume Preview to display live video.";
        return "Preview paused to save resources. Move your mouse or interact to resume.";
    }

private:
    bool initialized_ = false;
    double lastInputSec_ = 0.0;
    bool idlePaused_ = false;
    bool manualPaused_ = false;
    bool hasMouse_ = false;
    int lastMouseX_ = 0, lastMouseY_ = 0;
};
