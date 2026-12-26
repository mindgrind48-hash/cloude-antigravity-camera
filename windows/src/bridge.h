#pragma once
// Serves decoded NV12 frames (native resolution, tightly packed) to the virtual camera source
// over loopback TCP. Decouples raw decoded frames (`latest_`) from composed virtual-camera
// output (`output_`) and from local BGRA preview (`preview_`).
#include <winsock2.h>
#include <ws2tcpip.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "common.h"
#include "color_convert.h"

inline void YuvToRgbLimited(int yy, int u, int v, ColorMatrix cm, bool applyToneMap,
                            uint32_t& outR, uint32_t& outG, uint32_t& outB,
                            ToneMapKind kind = ToneMapKind::AppleLog) {
    // Limited-range Y in [16..235], U/V in [16..240]
    float yf = (float)(yy - 16) * (1.0f / 219.0f);
    float uf = (float)(u - 128) * (1.0f / 224.0f);
    float vf = (float)(v - 128) * (1.0f / 224.0f);
    float r, g, b;
    if (cm == ColorMatrix::BT2020) {
        r = yf + 1.4746f * vf;
        g = yf - 0.16455f * uf - 0.57135f * vf;
        b = yf + 1.8814f * uf;
    } else {
        r = yf + 1.5748f * vf;
        g = yf - 0.1873f * uf - 0.4681f * vf;
        b = yf + 1.8556f * uf;
    }
    if (applyToneMap && kind != ToneMapKind::None) {
        ApplyRec709Conversion(r, g, b, kind);
    }
    auto u8 = [](float x) -> uint32_t {
        return (uint32_t)std::clamp((int)(x * 255.0f + 0.5f), 0, 255);
    };
    outR = u8(r); outG = u8(g); outB = u8(b);
}

class VcamBridge {
public:
    struct Frame {
        std::unique_ptr<uint8_t[]> data;
        size_t cap = 0, size = 0;
        uint32_t w = 0, h = 0;
        int64_t pts = 0;
    };

    ~VcamBridge() { Stop(); }

    void Start() {
        running_ = true;
        thread_ = std::thread([this] { Run(); });
    }

    void Stop() {
        if (!running_.exchange(false)) return;
        cv_.notify_all();
        SOCKET ls = listen_.exchange(INVALID_SOCKET);
        if (ls != INVALID_SOCKET) closesocket(ls);
        if (thread_.joinable()) thread_.join();
    }

    bool ClientConnected() const { return connected_; }

    void SetPreviewEnabled(bool en) { previewEnabled_.store(en); }
    bool IsPreviewEnabled() const { return previewEnabled_.load(); }
    void SetSkipAutoPreview(bool skip) { skipAutoPreview_.store(skip); }

    void SetPreviewMaxDim(int maxDim) {
        previewMaxDim_.store(std::clamp(maxDim, 480, 3840));
    }
    int PreviewMaxDim() const { return previewMaxDim_.load(); }

    void SetColorProfile(const std::string& profile) {
        std::lock_guard<std::mutex> lk(cfgMu_);
        colorProfile_ = profile.empty() ? "srgb" : profile;
        matrix_ = ColorMatrixForProfile(colorProfile_);
    }

    void SetPreviewToneMap(bool on) { previewToneMap_.store(on); }
    bool PreviewToneMap() const { return previewToneMap_.load(); }

    void SetComposeActive(bool active) { composeActive_.store(active); }
    bool IsComposeActive() const { return composeActive_.load(); }

    ColorMatrix ActiveMatrix() const {
        std::lock_guard<std::mutex> lk(cfgMu_);
        return matrix_;
    }

    bool IsLogProfile() const {
        std::lock_guard<std::mutex> lk(cfgMu_);
        return colorProfile_ == "log" || colorProfile_ == "log2";
    }

    ToneMapKind ActiveToneMapKind() const {
        std::lock_guard<std::mutex> lk(cfgMu_);
        return ToneMapKindForProfile(colorProfile_);
    }

    bool NeedsToneMap() const {
        return ActiveToneMapKind() != ToneMapKind::None;
    }

    /// Push native decoded full-res NV12 frame from decoder.
    /// Does NOT stop updating when local preview is paused.
    void Push(const uint8_t* base, uint32_t stride, uint32_t planeH, uint32_t w, uint32_t h, int64_t pts) {
        if (!base || w < 2 || h < 2 || (w & 1) || (h & 1) || w > 7680 || h > 7680) return;
        const size_t need = (size_t)w * h * 3 / 2;
        std::shared_ptr<Frame> f;
        {
            std::lock_guard<std::mutex> lk(poolMu_);
            for (auto& p : pool_) {
                if (p.use_count() == 1 && p->cap >= need) { f = p; break; }
            }
            if (!f) {
                f = std::make_shared<Frame>();
                f->data.reset(new uint8_t[need]);
                f->cap = need;
                if (pool_.size() < 8) pool_.push_back(f);
            }
        }
        f->size = need; f->w = w; f->h = h; f->pts = pts;
        for (uint32_t y = 0; y < h; ++y) {
            memcpy(f->data.get() + (size_t)y * w, base + (size_t)y * stride, w);
        }
        const uint8_t* uv = base + (size_t)stride * planeH;
        uint8_t* duv = f->data.get() + (size_t)w * h;
        for (uint32_t y = 0; y < h / 2; ++y) {
            memcpy(duv + (size_t)y * w, uv + (size_t)y * stride, w);
        }
        {
            std::lock_guard<std::mutex> lk(m_);
            latestRaw_ = f;
            rawW_.store((int)w);
            rawH_.store((int)h);
            decodedFrames_++;
            if (!composeActive_.load()) {
                latestOut_ = f;
                outFrames_++;
            }
        }
        cv_.notify_all();

        // Build CPU preview ONLY when preview is active AND GPU shader renderer isn't handling it.
        if (previewEnabled_.load() && !composeActive_.load() && !skipAutoPreview_.load()) {
            auto now = std::chrono::steady_clock::now();
            if (now - lastPreview_ >= std::chrono::milliseconds(16)) {
                lastPreview_ = now;
                BuildPreview(*f);
            }
        }
    }

    /// Push a composed full-res BGRA frame (overlays, privacy card, PC LUT, or webcam fallback)
    /// into virtual-camera output (`latestOut_`) WITHOUT clobbering `latestRaw_` or `decodedFrames_`.
    void PushBGRA(const uint32_t* bgra, uint32_t w, uint32_t h, int64_t pts, bool alsoBuildPreview = false) {
        if (!bgra || w < 2 || h < 2 || (w & 1) || (h & 1) || w > 7680 || h > 7680) return;
        const size_t need = (size_t)w * h * 3 / 2;
        std::shared_ptr<Frame> f;
        {
            std::lock_guard<std::mutex> lk(poolMu_);
            for (auto& p : outPool_) {
                if (p.use_count() == 1 && p->cap >= need) { f = p; break; }
            }
            if (!f) {
                f = std::make_shared<Frame>();
                f->data.reset(new uint8_t[need]);
                f->cap = need;
                if (outPool_.size() < 6) outPool_.push_back(f);
            }
        }
        f->size = need; f->w = w; f->h = h; f->pts = pts;
        uint8_t* Y = f->data.get();
        uint8_t* UV = Y + (size_t)w * h;
        ColorMatrix cm = ActiveMatrix();
        for (uint32_t y = 0; y < h; ++y) {
            const uint32_t* row = bgra + (size_t)y * w;
            uint8_t* yRow = Y + (size_t)y * w;
            for (uint32_t x = 0; x < w; ++x) {
                uint32_t p = row[x];
                float r = ((p >> 16) & 255) / 255.0f;
                float g = ((p >> 8) & 255) / 255.0f;
                float b = (p & 255) / 255.0f;
                float yv = (cm == ColorMatrix::BT2020)
                    ? (0.2627f * r + 0.6780f * g + 0.0593f * b)
                    : (0.2126f * r + 0.7152f * g + 0.0722f * b);
                yRow[x] = (uint8_t)std::clamp((int)(16.0f + yv * 219.0f + 0.5f), 16, 235);
            }
            if ((y & 1) == 0) {
                uint8_t* uvRow = UV + (size_t)(y / 2) * w;
                for (uint32_t x = 0; x < w; x += 2) {
                    uint32_t p = row[x];
                    float r = ((p >> 16) & 255) / 255.0f;
                    float g = ((p >> 8) & 255) / 255.0f;
                    float b = (p & 255) / 255.0f;
                    float yv = (cm == ColorMatrix::BT2020)
                        ? (0.2627f * r + 0.6780f * g + 0.0593f * b)
                        : (0.2126f * r + 0.7152f * g + 0.0722f * b);
                    float u = (cm == ColorMatrix::BT2020) ? ((b - yv) / 1.8814f) : ((b - yv) / 1.8556f);
                    float v = (cm == ColorMatrix::BT2020) ? ((r - yv) / 1.4746f) : ((r - yv) / 1.5748f);
                    uvRow[x] = (uint8_t)std::clamp((int)(128.0f + u * 224.0f + 0.5f), 16, 240);
                    uvRow[x + 1] = (uint8_t)std::clamp((int)(128.0f + v * 224.0f + 0.5f), 16, 240);
                }
            }
        }
        {
            std::lock_guard<std::mutex> lk(m_);
            latestOut_ = f;
            outFrames_++;
        }
        cv_.notify_all();
        if (alsoBuildPreview && previewEnabled_.load() && !skipAutoPreview_.load()) {
            UpdatePreviewFromBGRA(bgra, (int)w, (int)h, false);
        }
    }

    /// Update preview directly from already-composed BGRA (guaranteed opaque alpha 0xFF).
    void UpdatePreviewFromBGRA(const uint32_t* bgra, int sw, int sh, bool alreadyToneMapped) {
        if (!bgra || sw < 2 || sh < 2 || !previewEnabled_.load()) return;
        int maxD = previewMaxDim_.load();
        int pw = sw, ph = sh;
        if (sw > maxD || sh > maxD) {
            if (sw >= sh) {
                pw = maxD & ~1;
                ph = (int)((uint64_t)pw * sh / sw) & ~1;
            } else {
                ph = maxD & ~1;
                pw = (int)((uint64_t)ph * sw / sh) & ~1;
            }
        }
        pw = std::max(2, pw); ph = std::max(2, ph);
        std::vector<uint32_t> out((size_t)pw * ph);
        for (int y = 0; y < ph; ++y) {
            int sy = std::min(sh - 1, (int)((uint64_t)y * sh / ph));
            const uint32_t* srow = bgra + (size_t)sy * sw;
            uint32_t* drow = out.data() + (size_t)y * pw;
            for (int x = 0; x < pw; ++x) {
                int sx = std::min(sw - 1, (int)((uint64_t)x * sw / pw));
                drow[x] = srow[sx] | 0xFF000000u; // CRITICAL: opaque alpha for D3D11/ImGui
            }
        }
        std::lock_guard<std::mutex> lk(pm_);
        preview_.swap(out);
        pw_ = pw; ph_ = ph;
        previewToneMapped_ = alreadyToneMapped;
        previewSeq_++;
        lastValidPreviewTp_ = std::chrono::steady_clock::now();
        hasPreview_ = true;
    }

    /// Converts a full-resolution NV12 frame into opaque BGRA (alpha = 0xFF).
    void Nv12ToBgraFull(const Frame& f, std::vector<uint32_t>& out, bool applyRec709ToneMap = false) const {
        if (f.w < 2 || f.h < 2) { out.clear(); return; }
        out.resize((size_t)f.w * f.h);
        const uint8_t* Y = f.data.get();
        const uint8_t* UV = Y + (size_t)f.w * f.h;
        const ColorMatrix cm = ActiveMatrix();
        const ToneMapKind tk = ActiveToneMapKind();
        const bool tm = applyRec709ToneMap && tk != ToneMapKind::None;
        for (uint32_t y = 0; y < f.h; ++y) {
            const uint8_t* yRow = Y + (size_t)y * f.w;
            const uint8_t* uvRow = UV + (size_t)(y >> 1) * f.w;
            uint32_t* dRow = out.data() + (size_t)y * f.w;
            for (uint32_t x = 0; x < f.w; ++x) {
                uint32_t uvIdx = x & ~1u;
                uint32_t r, g, b;
                YuvToRgbLimited(yRow[x], uvRow[uvIdx], uvRow[uvIdx + 1], cm, tm, r, g, b, tk);
                dRow[x] = 0xFF000000u | (r << 16) | (g << 8) | b;
            }
        }
    }

    /// Rebuild preview immediately from latest frame (used on resume from 60s idle pause).
    bool ForceRebuildPreview() {
        std::shared_ptr<Frame> f;
        {
            std::lock_guard<std::mutex> lk(m_);
            f = composeActive_.load() ? latestOut_ : latestRaw_;
        }
        if (!f) return false;
        BuildPreview(*f);
        return true;
    }

    /// Directly build preview from an NV12 frame (also useful in unit tests).
    void BuildPreview(const Frame& f) {
        if (f.w < 2 || f.h < 2) return;
        const int maxD = previewMaxDim_.load();
        int pw = (int)f.w, ph = (int)f.h;
        if (pw > maxD || ph > maxD) {
            if (f.w >= f.h) {
                pw = maxD & ~1;
                ph = (int)((uint64_t)pw * f.h / f.w) & ~1;
            } else {
                ph = maxD & ~1;
                pw = (int)((uint64_t)ph * f.w / f.h) & ~1;
            }
        }
        pw = std::max(2, pw);
        ph = std::max(2, ph);

        const ColorMatrix cm = ActiveMatrix();
        const ToneMapKind tk = ActiveToneMapKind();
        const bool tm = previewToneMap_.load() && tk != ToneMapKind::None;
        std::vector<uint32_t> out((size_t)pw * ph);
        const uint8_t* Y = f.data.get();
        const uint8_t* UV = Y + (size_t)f.w * f.h;
        const uint32_t maxSx = f.w - 1;
        const uint32_t maxSy = f.h - 1;
        const uint32_t maxCx = (f.w / 2) - 1;
        const uint32_t maxCy = (f.h / 2) - 1;

        for (int y = 0; y < ph; ++y) {
            float fy = ((y + 0.5f) * (float)f.h / (float)ph) - 0.5f;
            fy = std::clamp(fy, 0.0f, (float)maxSy);
            uint32_t y0 = (uint32_t)fy;
            uint32_t y1 = std::min(y0 + 1, maxSy);
            float wy = fy - (float)y0;

            float fcy = ((y + 0.5f) * (float)(f.h / 2) / (float)ph) - 0.5f;
            fcy = std::clamp(fcy, 0.0f, (float)maxCy);
            uint32_t cy0 = (uint32_t)fcy;
            uint32_t cy1 = std::min(cy0 + 1, maxCy);
            float wcy = fcy - (float)cy0;

            const uint8_t* yRow0 = Y + (size_t)y0 * f.w;
            const uint8_t* yRow1 = Y + (size_t)y1 * f.w;
            const uint8_t* uvRow0 = UV + (size_t)cy0 * f.w;
            const uint8_t* uvRow1 = UV + (size_t)cy1 * f.w;
            uint32_t* dstRow = out.data() + (size_t)y * pw;

            for (int x = 0; x < pw; ++x) {
                float fx = ((x + 0.5f) * (float)f.w / (float)pw) - 0.5f;
                fx = std::clamp(fx, 0.0f, (float)maxSx);
                uint32_t x0 = (uint32_t)fx;
                uint32_t x1 = std::min(x0 + 1, maxSx);
                float wx = fx - (float)x0;

                float yt = yRow0[x0] + (yRow0[x1] - yRow0[x0]) * wx;
                float yb = yRow1[x0] + (yRow1[x1] - yRow1[x0]) * wx;
                int yy = (int)(yt + (yb - yt) * wy + 0.5f);

                float fcx = ((x + 0.5f) * (float)(f.w / 2) / (float)pw) - 0.5f;
                fcx = std::clamp(fcx, 0.0f, (float)maxCx);
                uint32_t cx0 = (uint32_t)fcx;
                uint32_t cx1 = std::min(cx0 + 1, maxCx);
                float wcx = fcx - (float)cx0;

                float ut = uvRow0[cx0 * 2] + (uvRow0[cx1 * 2] - uvRow0[cx0 * 2]) * wcx;
                float ub = uvRow1[cx0 * 2] + (uvRow1[cx1 * 2] - uvRow1[cx0 * 2]) * wcx;
                int u = (int)(ut + (ub - ut) * wcy + 0.5f);

                float vt = uvRow0[cx0 * 2 + 1] + (uvRow0[cx1 * 2 + 1] - uvRow0[cx0 * 2 + 1]) * wcx;
                float vb = uvRow1[cx0 * 2 + 1] + (uvRow1[cx1 * 2 + 1] - uvRow1[cx0 * 2 + 1]) * wcx;
                int v = (int)(vt + (vb - vt) * wcy + 0.5f);

                uint32_t r, g, b;
                YuvToRgbLimited(yy, u, v, cm, tm, r, g, b, tk);
                // CRITICAL FIX: Alpha MUST be 0xFF! D3D11 + ImGui blends DXGI_FORMAT_B8G8R8A8_UNORM
                // with SRC_ALPHA/INV_SRC_ALPHA; alpha=0 made the entire preview invisible.
                dstRow[x] = 0xFF000000u | (r << 16) | (g << 8) | b;
            }
        }
        std::lock_guard<std::mutex> lk(pm_);
        preview_.swap(out);
        pw_ = pw; ph_ = ph;
        previewToneMapped_ = tm;
        previewSeq_++;
        lastValidPreviewTp_ = std::chrono::steady_clock::now();
        hasPreview_ = true;
    }

    /// Latest output frame for virtual camera consumers (SoftcamOut / MF VCam).
    std::shared_ptr<Frame> Latest(uint64_t& seq) {
        std::lock_guard<std::mutex> lk(m_);
        seq = outFrames_;
        return latestOut_;
    }

    /// Latest untouched decoded full-res NV12 frame from the iPhone decoder.
    std::shared_ptr<Frame> LatestRaw(uint64_t& seq) {
        std::lock_guard<std::mutex> lk(m_);
        seq = decodedFrames_;
        return latestRaw_;
    }

    bool GetPreview(std::vector<uint32_t>& out, int& pw, int& ph, uint64_t* outSeq = nullptr) {
        std::lock_guard<std::mutex> lk(pm_);
        if (preview_.empty()) return false;
        out = preview_; pw = pw_; ph = ph_;
        if (outSeq) *outSeq = previewSeq_;
        return true;
    }

    /// Store composed BGRA snapshot for GPU shader upload (avoids CPU resize/memcpy on recv thread!).
    void StoreComposedBgra(const uint32_t* bgra, int w, int h) {
        if (!bgra || w < 2 || h < 2) return;
        std::lock_guard<std::mutex> lk(compMu_);
        compBgra_.assign(bgra, bgra + (size_t)w * h);
        compW_ = w; compH_ = h; compSeq_++;
    }

    bool GetComposedBgra(std::vector<uint32_t>& out, int& w, int& h, uint64_t* outSeq = nullptr) const {
        std::lock_guard<std::mutex> lk(compMu_);
        if (compBgra_.empty()) return false;
        out = compBgra_; w = compW_; h = compH_;
        if (outSeq) *outSeq = compSeq_;
        return true;
    }

    uint64_t ComposedSeq() const {
        std::lock_guard<std::mutex> lk(compMu_);
        return compSeq_;
    }

    uint64_t PreviewSeq() const {
        std::lock_guard<std::mutex> lk(pm_);
        return previewSeq_;
    }

    bool HasPreview() const {
        std::lock_guard<std::mutex> lk(pm_);
        return hasPreview_;
    }

    bool PreviewToneMapApplied() const {
        std::lock_guard<std::mutex> lk(pm_);
        return previewToneMapped_;
    }

    double LastValidPreviewAgeMs() const {
        std::lock_guard<std::mutex> lk(pm_);
        if (!hasPreview_) return -1.0;
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - lastValidPreviewTp_).count();
    }

    void PreviewDims(int& pw, int& ph) const {
        std::lock_guard<std::mutex> lk(pm_);
        pw = pw_; ph = ph_;
    }

    void RawDims(int& w, int& h) const {
        w = rawW_.load(); h = rawH_.load();
    }

    uint64_t Frames() const { return decodedFrames_.load(); }
    uint64_t OutFrames() const { return outFrames_.load(); }
    uint64_t Sent() const { return sent_.load(); }

    void ResetSessionCounters() {
        std::lock_guard<std::mutex> lk(m_);
        latestRaw_.reset();
        rawW_.store(0); rawH_.store(0);
    }

private:
    void Run() {
        SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (ls == INVALID_SOCKET) return;
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(kVcamPort);
        inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        BOOL reuse = TRUE;
        setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, (char*)&reuse, sizeof(reuse));
        if (bind(ls, (sockaddr*)&a, sizeof(a)) != 0 || listen(ls, 1) != 0) { closesocket(ls); return; }
        listen_.store(ls);

        while (running_) {
            SOCKET c = accept(ls, nullptr, nullptr);
            if (c == INVALID_SOCKET) break;
            int nodelay = 1;
            setsockopt(c, IPPROTO_TCP, TCP_NODELAY, (char*)&nodelay, sizeof(nodelay));
            connected_ = true;
            Serve(c);
            connected_ = false;
            closesocket(c);
        }
    }

    void Serve(SOCKET c) {
        uint64_t lastSeq = 0;
        while (running_) {
            std::shared_ptr<Frame> f;
            {
                std::unique_lock<std::mutex> lk(m_);
                cv_.wait_for(lk, std::chrono::milliseconds(200), [&] { return outFrames_.load() != lastSeq || !running_; });
                if (outFrames_.load() == lastSeq || !latestOut_) continue;
                lastSeq = outFrames_.load();
                f = latestOut_;
            }
            VcamFrameHeader h = { kVcamMagic, f->w, f->h, 0, (uint64_t)f->pts };
            if (!SendAll(c, (const char*)&h, sizeof(h)) || !SendAll(c, (const char*)f->data.get(), (int)f->size)) return;
            sent_++;
        }
    }

    static bool SendAll(SOCKET s, const char* p, int len) {
        while (len > 0) {
            int n = send(s, p, len, 0);
            if (n <= 0) return false;
            p += n; len -= n;
        }
        return true;
    }

    std::atomic<bool> running_{false};
    std::atomic<bool> connected_{false};
    std::atomic<bool> previewEnabled_{true};
    std::atomic<bool> skipAutoPreview_{false};
    std::atomic<bool> composeActive_{false};
    std::atomic<bool> previewToneMap_{true};
    std::atomic<int> previewMaxDim_{1280};
    std::atomic<int> rawW_{0}, rawH_{0};
    std::atomic<SOCKET> listen_{INVALID_SOCKET};
    std::thread thread_;

    mutable std::mutex cfgMu_;
    std::string colorProfile_ = "srgb";
    ColorMatrix matrix_ = ColorMatrix::BT709;

    std::mutex poolMu_;
    std::vector<std::shared_ptr<Frame>> pool_;
    std::vector<std::shared_ptr<Frame>> outPool_;

    std::mutex m_;
    std::condition_variable cv_;
    std::shared_ptr<Frame> latestRaw_;
    std::shared_ptr<Frame> latestOut_;

    mutable std::mutex pm_;
    std::vector<uint32_t> preview_;
    int pw_ = 0, ph_ = 0;
    uint64_t previewSeq_ = 0;

    mutable std::mutex compMu_;
    std::vector<uint32_t> compBgra_;
    int compW_ = 0, compH_ = 0;
    uint64_t compSeq_ = 0;
    bool hasPreview_ = false;
    bool previewToneMapped_ = false;
    std::chrono::steady_clock::time_point lastValidPreviewTp_{};
    std::chrono::steady_clock::time_point lastPreview_{};

    std::atomic<uint64_t> decodedFrames_{0};
    std::atomic<uint64_t> outFrames_{0};
    std::atomic<uint64_t> sent_{0};
};
