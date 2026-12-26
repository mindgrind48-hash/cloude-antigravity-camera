#pragma once
// 7-stage video pipeline diagnostics + bounded rotating file logger.
#include <windows.h>
#include <shlobj.h>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <deque>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>

enum class PipelineState {
    WaitingForPhone = 0,
    ConnectedWaitingVideo,
    InitializingDecoder,
    DecoderError,
    WaitingForKeyframe,
    ReceivingFrames,
    PreviewError,
    PreviewPausedIdle,
    Live
};

inline const char* PipelineStateLabel(PipelineState st) {
    switch (st) {
    case PipelineState::WaitingForPhone:       return "Waiting for iPhone";
    case PipelineState::ConnectedWaitingVideo: return "Connected, waiting for video";
    case PipelineState::InitializingDecoder:   return "Initializing decoder";
    case PipelineState::DecoderError:          return "Decoder error";
    case PipelineState::WaitingForKeyframe:    return "Waiting for keyframe";
    case PipelineState::ReceivingFrames:       return "Receiving frames";
    case PipelineState::PreviewError:          return "Preview rendering error";
    case PipelineState::PreviewPausedIdle:     return "Preview paused (idle)";
    case PipelineState::Live:                  return "Live";
    }
    return "Unknown";
}

struct PipelineDiagnostics {
    // 1. Capture (reported by phone STATE)
    int capFps = 0;
    int capW = 0, capH = 0;

    // 2. Encoder (reported by phone HELLO / STATE)
    std::string codec;
    int bitDepth = 8;
    std::string colorProfile = "srgb";
    std::string colorActive = "Standard SDR";
    bool rawPass = false;
    double effBitrateMbps = 0.0;
    int encFps = 0;
    int droppedFps = 0;

    // 3. Transport
    bool connected = false;
    std::string via;
    uint64_t rxPackets = 0;
    uint64_t rxBytes = 0;
    double rxFps = 0.0;
    double rxMbps = 0.0;
    std::string transportError;

    // 4. Decoder
    bool decoderReady = false;
    bool decoderInitPending = false;
    bool decoderHardware = false;
    std::string decoderMft;
    std::string decoderOutputFmt;
    uint64_t decodedFrames = 0;
    double decFps = 0.0;
    double decMs = 0.0;
    std::string decoderError;

    // 5. Bridge (full-res NV12)
    uint64_t bridgeFrames = 0;
    uint64_t bridgeSent = 0;
    int bridgeW = 0, bridgeH = 0;
    bool vcamClientConnected = false;
    double vcamFps = 0.0;

    // 6. Preview
    int previewW = 0, previewH = 0;
    double lastValidPreviewAgeMs = -1.0;
    bool previewPaused = false;
    std::string previewPauseReason;
    std::string previewColorMatrix = "BT.709";
    bool previewToneMapApplied = false;
    std::string previewError;

    // 7. Renderer (D3D11)
    int texW = 0, texH = 0;
    uint64_t texUploads = 0;
    uint64_t displayedFrames = 0;
    std::string rendererError;

    bool sawKeyframe = false;
    bool hasAnyPreview = false;

    PipelineState OverallState() const {
        if (!connected) return PipelineState::WaitingForPhone;
        if (!rendererError.empty() || !previewError.empty()) return PipelineState::PreviewError;
        if (!decoderError.empty()) return PipelineState::DecoderError;
        if (decoderInitPending) return PipelineState::InitializingDecoder;
        if (previewPaused) return PipelineState::PreviewPausedIdle;
        if (rxPackets == 0) return PipelineState::ConnectedWaitingVideo;
        if (!decoderReady) return PipelineState::InitializingDecoder;
        if (decodedFrames == 0 && !sawKeyframe) return PipelineState::WaitingForKeyframe;
        if (hasAnyPreview && lastValidPreviewAgeMs >= 0.0 && lastValidPreviewAgeMs < 2000.0 && displayedFrames > 0) {
            return PipelineState::Live;
        }
        return PipelineState::ReceivingFrames;
    }

    std::string FormatReport() const {
        std::ostringstream os;
        os << "State: " << PipelineStateLabel(OverallState()) << "\n";
        os << "[1. Capture]   " << capW << "x" << capH << " @ " << capFps << " fps\n";
        os << "[2. Encoder]   " << (codec.empty() ? "-" : codec) << " " << bitDepth << "-bit"
           << " | " << colorProfile << " (" << colorActive << ")"
           << (rawPass ? " [RAW]" : "") << " | " << effBitrateMbps << " Mbps"
           << " | " << encFps << " fps (drop " << droppedFps << ")\n";
        os << "[3. Transport] " << (connected ? ("Connected via " + via) : "Disconnected")
           << " | pkts=" << rxPackets << " bytes=" << rxBytes
           << " | " << rxFps << " fps / " << rxMbps << " Mbps"
           << (transportError.empty() ? "" : (" | ERR: " + transportError)) << "\n";
        os << "[4. Decoder]   " << (decoderReady ? "Ready" : "Not ready")
           << " | " << (decoderHardware ? "GPU (DXVA)" : "CPU")
           << " | MFT=" << (decoderMft.empty() ? "-" : decoderMft)
           << " | Out=" << (decoderOutputFmt.empty() ? "-" : decoderOutputFmt)
           << " | decoded=" << decodedFrames << " (" << decFps << " fps, " << decMs << " ms)"
           << (decoderError.empty() ? "" : (" | ERR: " + decoderError)) << "\n";
        os << "[5. Bridge]    " << bridgeW << "x" << bridgeH
           << " | frames=" << bridgeFrames << " sent=" << bridgeSent
           << " | vCam=" << (vcamClientConnected ? "Consumer connected" : "Idle")
           << " (" << vcamFps << " fps, 8-bit NV12)\n";
        os << "[6. Preview]   " << previewW << "x" << previewH
           << " | matrix=" << previewColorMatrix
           << (previewToneMapApplied ? " + LogToneMap" : "")
           << " | lastValidAge=" << (lastValidPreviewAgeMs < 0 ? std::string("none") : (std::to_string((int)lastValidPreviewAgeMs) + " ms"))
           << (previewPaused ? (" | PAUSED: " + previewPauseReason) : "")
           << (previewError.empty() ? "" : (" | ERR: " + previewError)) << "\n";
        os << "[7. Renderer]  tex=" << texW << "x" << texH
           << " | uploads=" << texUploads << " displayed=" << displayedFrames
           << (rendererError.empty() ? "" : (" | ERR: " + rendererError)) << "\n";
        return os.str();
    }
};

class DiagnosticLog {
public:
    void Append(const std::string& msg) {
        std::lock_guard<std::mutex> lk(mu_);
        time_t t = time(nullptr); tm lt{}; localtime_s(&lt, &t);
        char ts[24]; strftime(ts, sizeof(ts), "%H:%M:%S ", &lt);
        std::string line = std::string(ts) + msg;
        lines_.push_back(line);
        while (lines_.size() > 300) lines_.pop_front();
        WriteFileLine(line);
    }

    std::deque<std::string> Snapshot() const {
        std::lock_guard<std::mutex> lk(mu_);
        return lines_;
    }

private:
    static std::wstring LogFilePath() {
        wchar_t dir[MAX_PATH] = {};
        if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, dir))) {
            std::wstring d = std::wstring(dir) + L"\\CloudeCam";
            CreateDirectoryW(d.c_str(), nullptr);
            return d + L"\\CloudeCam.log";
        }
        return L"CloudeCam.log";
    }

    void WriteFileLine(const std::string& line) {
        if (logPath_.empty()) logPath_ = LogFilePath();
        // Bound file size to ~2 MB
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (GetFileAttributesExW(logPath_.c_str(), GetFileExInfoStandard, &fad)) {
            uint64_t sz = ((uint64_t)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
            if (sz > 2ull * 1024ull * 1024ull) {
                std::ofstream trunc(logPath_, std::ios::trunc);
                trunc << "--- Log rotated (>2MB) ---\n";
            }
        }
        std::ofstream f(logPath_, std::ios::app);
        if (f) f << line << "\n";
    }

    mutable std::mutex mu_;
    std::deque<std::string> lines_;
    std::wstring logPath_;
};
