// Automated Windows C++ regression tests for CloudeCam Studio repaired subsystems.
#include <winsock2.h>
#include <windows.h>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "json_mini.h"
#include "bridge.h"
#include "idle_pause.h"
#include "diagnostics.h"
#include "nv12scale.h"
#include "overlays.h"
#include "scopes.h"

static int g_passed = 0;
static int g_failed = 0;

#define CHECK(cond, msg) do { \
    if (!(cond)) { fprintf(stderr, "FAIL: %s (line %d)\n", msg, __LINE__); g_failed++; return; } \
    g_passed++; \
} while (0)

static VcamBridge::Frame MakeSolidNv12(uint32_t w, uint32_t h, uint8_t yVal, uint8_t uVal, uint8_t vVal) {
    VcamBridge::Frame f;
    f.w = w; f.h = h;
    f.size = (size_t)w * h * 3 / 2;
    f.cap = f.size;
    f.data.reset(new uint8_t[f.size]);
    memset(f.data.get(), yVal, (size_t)w * h);
    uint8_t* uv = f.data.get() + (size_t)w * h;
    for (size_t i = 0; i < (size_t)w * h / 2; i += 2) {
        uv[i] = uVal; uv[i + 1] = vVal;
    }
    return f;
}

static void TestPreviewAlphaAndAspects() {
    VcamBridge b;
    b.SetColorProfile("srgb");
    b.SetPreviewMaxDim(1280);

    // 1. Landscape 1920x1080 -> 1280x720, EVERY pixel alpha MUST be 0xFF!
    auto f16 = MakeSolidNv12(1920, 1080, 180, 128, 128);
    b.BuildPreview(f16);
    std::vector<uint32_t> px; int pw = 0, ph = 0;
    CHECK(b.GetPreview(px, pw, ph), "GetPreview returns landscape frame");
    CHECK(pw == 1280 && ph == 720, "Landscape scaled to 1280x720");
    bool allOpaque = true;
    for (uint32_t p : px) if ((p >> 24) != 0xFF) { allOpaque = false; break; }
    CHECK(allOpaque, "Every preview pixel has opaque alpha 0xFF");

    // 2. Portrait 1080x1920 -> 720x1280
    auto f9 = MakeSolidNv12(1080, 1920, 120, 128, 128);
    b.BuildPreview(f9);
    CHECK(b.GetPreview(px, pw, ph), "GetPreview returns portrait frame");
    CHECK(pw == 720 && ph == 1280, "Portrait scaled to 720x1280");

    // 3. Square 1080x1080 -> 1080x1080
    auto f1 = MakeSolidNv12(1080, 1080, 200, 128, 128);
    b.BuildPreview(f1);
    CHECK(b.GetPreview(px, pw, ph) && pw == 1080 && ph == 1080, "Square frame preserved");

    // 4. 4:3 (1440x1080) & 3:4 (1080x1440)
    auto f43 = MakeSolidNv12(1440, 1080, 128, 128, 128);
    b.BuildPreview(f43);
    CHECK(b.GetPreview(px, pw, ph) && pw == 1280 && ph == 960, "4:3 frame preserved");
    auto f34 = MakeSolidNv12(1080, 1440, 128, 128, 128);
    b.BuildPreview(f34);
    CHECK(b.GetPreview(px, pw, ph) && pw == 960 && ph == 1280, "3:4 frame preserved");
}

static void TestColorMatricesAndToneMap() {
    uint32_t r709, g709, b709, r2020, g2020, b2020;
    // Saturated red-ish chroma sample should differ cleanly between BT.709 and BT.2020
    YuvToRgbLimited(128, 90, 210, ColorMatrix::BT709, false, r709, g709, b709);
    YuvToRgbLimited(128, 90, 210, ColorMatrix::BT2020, false, r2020, g2020, b2020);
    CHECK(r709 != r2020 || g709 != g2020, "BT.709 and BT.2020 matrices produce distinct RGB");

    uint32_t rm, gm, bm, rt, gt, bt;
    YuvToRgbLimited(128, 128, 128, ColorMatrix::BT2020, false, rm, gm, bm);
    YuvToRgbLimited(128, 128, 128, ColorMatrix::BT2020, true, rt, gt, bt);
    CHECK(rt <= 255 && gt <= 255 && bt <= 255, "Tone-mapped Apple Log stays within 8-bit bounds");
    CHECK(ColorMatrixForProfile("log2") == ColorMatrix::BT2020, "log2 selects BT.2020 matrix");
    CHECK(ColorMatrixForProfile("hlg") == ColorMatrix::BT2020, "hlg selects BT.2020 matrix");
    CHECK(ColorMatrixForProfile("hdr") == ColorMatrix::BT709, "hdr selects BT.709 matrix");
    CHECK(ColorMatrixForProfile("srgb") == ColorMatrix::BT709, "srgb selects BT.709 matrix");

    // True HLG / StandardHDR / AppleLog -> Rec.709 conversions
    CHECK(ToneMapKindForProfile("hdr") == ToneMapKind::StandardHDR, "hdr uses StandardHDR rolloff");
    CHECK(ToneMapKindForProfile("hlg") == ToneMapKind::HLG, "hlg uses BT.2100 HLG->709");
    CHECK(ToneMapKindForProfile("log") == ToneMapKind::AppleLog, "log uses AppleLog->709");
    CHECK(ToneMapKindForProfile("srgb") == ToneMapKind::None, "srgb requires no tone map");
    // Verify official HLG & Apple Log mid-gray brightness (MUST NOT crush dark!)
    uint32_t rh, gh, bh;
    YuvToRgbLimited(180, 110, 150, ColorMatrix::BT2020, true, rh, gh, bh, ToneMapKind::HLG);
    CHECK(rh <= 255 && gh <= 255 && bh <= 255, "HLG->Rec.709 stays within 8-bit bounds");

    float hr = 0.50f, hg = 0.50f, hb = 0.50f;
    ApplyRec709Conversion(hr, hg, hb, ToneMapKind::HLG);
    CHECK(hr > 0.52f && hr < 0.64f, "HLG 0.50 stays bright (~0.57 sRGB), NOT crushed dark");

    float hw = 0.75f, hwg = 0.75f, hwb = 0.75f;
    ApplyRec709Conversion(hw, hwg, hwb, ToneMapKind::HLG);
    CHECK(hw > 0.80f && hw < 0.94f, "HLG 0.75 diffuse white maps cleanly (~0.87 sRGB)");

    float lr = 0.4883f, lg = 0.4883f, lb = 0.4883f;
    ApplyRec709Conversion(lr, lg, lb, ToneMapKind::AppleLog);
    CHECK(lr > 0.42f && lr < 0.50f, "Apple Log 18% gray (0.4883) maps cleanly (~0.46 sRGB)");

    float lbk = 0.1505f, lbkg = 0.1505f, lbkb = 0.1505f;
    ApplyRec709Conversion(lbk, lbkg, lbkb, ToneMapKind::AppleLog);
    CHECK(lbk < 0.05f, "Apple Log black (0.1505) maps cleanly to black");

    float sr = 0.50f, sg = 0.50f, sb = 0.50f;
    ApplyRec709Conversion(sr, sg, sb, ToneMapKind::StandardHDR);
    CHECK(fabs(sr - 0.50f) < 0.005f, "StandardHDR leaves mid-gray untouched");

    // Soft BT.2020->BT.709 gamut map keeps extreme chroma non-negative without neon spikes
    float gr, gg, gb;
    Bt2020To709Soft(0.8f, 0.05f, 0.05f, gr, gg, gb);
    CHECK(gr >= 0.0f && gg >= 0.0f && gb >= 0.0f, "Soft gamut map stays non-negative");

    uint32_t rs, gs, bs;
    YuvToRgbLimited(220, 128, 128, ColorMatrix::BT709, true, rs, gs, bs, ToneMapKind::StandardHDR);
    CHECK(rs <= 255 && gs <= 255 && bs <= 255, "StandardHDR->Rec.709 stays within 8-bit bounds");
}

static void TestBridgeDecouplingAndPreviewPause() {
    VcamBridge b;
    auto f = MakeSolidNv12(1920, 1080, 140, 128, 128);

    // Pause preview BEFORE pushing decoded frames
    b.SetPreviewEnabled(false);
    b.Push(f.data.get(), 1920, 1080, 1920, 1080, 100);
    CHECK(b.Frames() == 1, "Decoded frame counter increments while preview paused");
    uint64_t seq = 0;
    auto raw = b.LatestRaw(seq);
    CHECK(raw && raw->w == 1920 && raw->h == 1080, "LatestRaw keeps full-res 1920x1080 while paused");
    auto out = b.Latest(seq);
    CHECK(out && out->w == 1920 && out->h == 1080, "Virtual camera output keeps full-res while paused");
    CHECK(!b.HasPreview(), "BuildPreview skipped while preview paused");

    // Push composed 640x360 BGRA must NOT clobber latestRaw_ or decodedFrames_!
    std::vector<uint32_t> smallFrame(640 * 360, 0xFF336699u);
    b.SetComposeActive(true);
    b.PushBGRA(smallFrame.data(), 640, 360, 200, false);
    CHECK(b.Frames() == 1, "PushBGRA does not corrupt decodedFrames_ counter");
    raw = b.LatestRaw(seq);
    CHECK(raw && raw->w == 1920 && raw->h == 1080, "LatestRaw still 1920x1080 after PushBGRA");
    out = b.Latest(seq);
    CHECK(out && out->w == 640 && out->h == 360, "Latest output updated to composed frame");

    // Resume preview rebuilds immediately without waiting for reconnect
    b.SetComposeActive(false);
    b.SetPreviewEnabled(true);
    CHECK(b.ForceRebuildPreview(), "ForceRebuildPreview succeeds on resume");
    std::vector<uint32_t> px; int pw = 0, ph = 0;
    CHECK(b.GetPreview(px, pw, ph) && pw == 1280 && ph == 720, "Resumed preview shows latest frame immediately");
}

static void TestIdlePauseController() {
    IdlePauseController idle;
    idle.Configure(true, 60, 100.0);
    CHECK(!idle.IsPaused(), "Active initially");
    CHECK(!idle.Tick(159.9), "Does not pause before 60s");
    CHECK(!idle.IsPaused(), "Still active at 59.9s");
    CHECK(idle.Tick(160.0), "Transitions to paused at 60.0s");
    CHECK(idle.IsPaused() && idle.IsIdlePaused(), "Idle paused state set");
    CHECK(std::string(idle.OverlayMessage()).find("Preview paused to save resources") != std::string::npos,
          "Overlay message matches spec");

    // Duplicate mouse coordinates must NOT resume (driver jitter guard)
    idle.NotifyMouseMove(50, 50, 161.0); // first move records & resumes
    CHECK(!idle.IsPaused(), "First mouse move resumes");
    CHECK(idle.Tick(222.0) && idle.IsPaused(), "Re-pauses after 60s idle");
    CHECK(!idle.NotifyMouseMove(50, 50, 223.0), "Zero-delta mouse jitter ignored");
    CHECK(idle.IsPaused(), "Remains paused on zero-delta jitter");
    CHECK(idle.NotifyMouseMove(51, 50, 224.0), "Real mouse movement resumes");
    CHECK(!idle.IsPaused(), "Resumed after real movement");

    // Disable toggle prevents auto-pause
    idle.Configure(false, 30, 300.0);
    idle.Tick(999.0);
    CHECK(!idle.IsPaused(), "Disabled auto-pause never pauses");

    // Manual pause overrides enabled=false
    idle.SetManualPause(true, 1000.0);
    CHECK(idle.IsPaused() && idle.IsManualPaused(), "Manual pause active");
    idle.SetManualPause(false, 1005.0);
    CHECK(!idle.IsPaused(), "Manual resume clears pause");

    // Zero timestamp at startup MUST still trigger idle pause at 60s
    IdlePauseController idleZero;
    idleZero.Configure(true, 60, 0.0);
    CHECK(idleZero.Tick(60.0) && idleZero.IsIdlePaused(), "Idle pause works when initialized at t=0.0");
}

static void TestJsonParser() {
    std::string j = R"({"codec":"hevc","bitDepth":10,"rawPass":true,"colorProfiles":["srgb","hdr","hlg","log2"],"nested":{"x":1},"note":"a \"quoted\" string"})";
    CHECK(js::Raw(j, "codec") == "hevc", "String extraction");
    CHECK(js::Int(j, "bitDepth") == 10, "Int extraction");
    CHECK(js::Bool(j, "rawPass") == true, "Bool extraction");
    auto arr = js::Arr(js::Raw(j, "colorProfiles"));
    CHECK(arr.size() == 4 && arr[1] == "hdr" && arr[3] == "log2", "Array extraction");
    CHECK(js::Raw(j, "note") == "a \"quoted\" string", "Escaped quotes decoded");
    CHECK(js::Raw(j, "x").empty(), "Nested key not leaked to top level");
}

static void TestDiagnosticsStates() {
    PipelineDiagnostics d;
    CHECK(d.OverallState() == PipelineState::WaitingForPhone, "Disconnected -> WaitingForPhone");
    d.connected = true;
    CHECK(d.OverallState() == PipelineState::ConnectedWaitingVideo, "Connected no packets -> WaitingVideo");
    d.decoderInitPending = true;
    CHECK(d.OverallState() == PipelineState::InitializingDecoder, "Init pending -> InitializingDecoder");
    d.decoderInitPending = false; d.decoderError = "Missing MFT";
    CHECK(d.OverallState() == PipelineState::DecoderError, "Decoder error reported");
    d.decoderError.clear(); d.decoderReady = true; d.rxPackets = 1;
    CHECK(d.OverallState() == PipelineState::WaitingForKeyframe, "No keyframe -> WaitingForKeyframe");
    d.sawKeyframe = true; d.decodedFrames = 1;
    CHECK(d.OverallState() == PipelineState::ReceivingFrames, "Frames decoded no preview -> ReceivingFrames");
    d.hasAnyPreview = true; d.lastValidPreviewAgeMs = 16.0; d.displayedFrames = 1;
    CHECK(d.OverallState() == PipelineState::Live, "Displayed fresh preview -> Live");
    d.previewPaused = true;
    CHECK(d.OverallState() == PipelineState::PreviewPausedIdle, "Paused -> PreviewPausedIdle");
    d.rendererError = "Map failed";
    CHECK(d.OverallState() == PipelineState::PreviewError, "Renderer error overrides idle");
}

static void TestScopesAndNv12Scale() {
    std::vector<uint32_t> src(64 * 36, 0xFF808080u), dst(64 * 36, 0);
    for (int i = 0; i < 64; ++i) src[i] = 0xFFFAFAFAu; // top white row triggers zebra & peaking
    ScopeSettings sc; sc.zebraEnabled = true; sc.zebraPct = 90; sc.peakingEnabled = true; sc.falseColor = true;
    ApplyPreviewAssist(src.data(), dst.data(), 64, 36, sc);
    bool opaque = true;
    for (uint32_t p : dst) if ((p >> 24) != 0xFF) { opaque = false; break; }
    CHECK(opaque, "ApplyPreviewAssist outputs opaque alpha 0xFF");

    ScopeData sd; sd.Compute(src.data(), 64, 36);
    CHECK(sd.valid, "ScopeData computes histogram and waveform");

    auto fitSrc = MakeSolidNv12(1080, 1920, 200, 128, 128);
    std::vector<uint8_t> fitDst(1920 * 1080 * 3 / 2, 0);
    Nv12FitScale(fitSrc.data.get(), 1080, 1920, fitDst.data(), 1920, 1080);
    CHECK(fitDst[0] == 16 && fitDst[540 * 1920 + 960] == 200, "Nv12FitScale letterboxes portrait cleanly");
}

static void TestCubeLut() {
    const std::string path = "test_identity.cube";
    {
        std::ofstream f(path);
        f << "LUT_3D_SIZE 2\n";
        for (int b = 0; b < 2; ++b)
            for (int g = 0; g < 2; ++g)
                for (int r = 0; r < 2; ++r)
                    f << r << " " << g << " " << b << "\n";
    }
    Lut3D lut;
    CHECK(lut.LoadCube(path), "Lut3D loads 2x2x2 cube");
    float or_, og, ob;
    lut.Sample(1.0f, 0.0f, 1.0f, or_, og, ob);
    CHECK(fabs(or_ - 1.0f) < 0.01f && fabs(og) < 0.01f && fabs(ob - 1.0f) < 0.01f, "Lut3D sample matches identity");
    DeleteFileA(path.c_str());
}

static void TestPcOffloadEffects() {
    PcEffectsProcessor fx;
    PcEffectsSettings s;
    s.enabled = true; s.cinematic = true; s.aperture = 1.8f; s.retouch = true; s.retouchSmooth = 0.6f; s.retouchGlow = 0.25f; s.retouchWarmth = 0.2f;
    CHECK(s.NeedsRun(), "PC Offload effects report active when enabled");
    std::vector<uint32_t> frame(640 * 360, 0xFF3344AAu);
    // Warm skin-colored oval center + sharp corner checkerboard to verify blur & opaque alpha
    for (int y = 0; y < 360; ++y) {
        for (int x = 0; x < 640; ++x) {
            if (x < 160 && y < 120) frame[(size_t)y * 640 + x] = (((x >> 3) + (y >> 3)) & 1) ? 0xFFFFFFFFu : 0xFF000000u;
            int dx = x - 320, dy = y - 160;
            if (dx * dx + dy * dy < 60 * 60) frame[(size_t)y * 640 + x] = 0xFFCC9977u;
        }
    }
    fx.Apply(frame, 640, 360, s);
    bool opaque = true;
    for (uint32_t p : frame) if ((p >> 24) != 0xFF) { opaque = false; break; }
    CHECK(opaque, "PC Offload bokeh + retouch preserves 0xFF opaque alpha");
    // Background checkerboard pixel should be blurred away from pure 0 or 255!
    uint32_t bgPx = frame[10 * 640 + 10];
    uint32_t bgR = (bgPx >> 16) & 255;
    CHECK(bgR > 15 && bgR < 240, "PC Offload blurs background cleanly");
}

int main() {
    TestPreviewAlphaAndAspects();
    TestColorMatricesAndToneMap();
    TestBridgeDecouplingAndPreviewPause();
    TestIdlePauseController();
    TestJsonParser();
    TestDiagnosticsStates();
    TestScopesAndNv12Scale();
    TestCubeLut();
    TestPcOffloadEffects();
    printf("CloudeCam Windows tests: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
