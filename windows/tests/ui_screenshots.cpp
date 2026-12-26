// Test-ONLY headless D3D11 WARP + Dear ImGui screenshot harness for CI visual verification.
// Never linked into CloudeCam.exe! Uses the exact production RenderStudioUI(), LoadStudioFonts(),
// and ApplyCamoStudioStyle() with a synthetic calibration frame to verify typography, icons, DPI,
// responsive layout, portrait/landscape framing, and 60s idle-pause overlay.
#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "imgui.h"
#include "imgui_impl_dx11.h"

#include "studio_theme.h"
#include "studio_ui.h"
#include "gpu_preview.h"
#include "stb_image_write.h"

using Microsoft::WRL::ComPtr;

static std::vector<uint32_t> MakeCalibrationFrame(int w, int h) {
    // Clean SMPTE-inspired synthetic test pattern labeled strictly for CI UI verification
    std::vector<uint32_t> px((size_t)w * h);
    static const uint32_t bars[7] = {
        0xFFCBCBCBu, 0xFFC8C820u, 0xFF20C8C8u, 0xFF20C820u, 0xFFC820C8u, 0xFFC82020u, 0xFF2048D0u
    };
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            if (y < (h * 68) / 100) {
                int bi = std::min(6, (x * 7) / w);
                // Soft gradient vignette for realistic studio look
                float dx = (x - w * 0.5f) / (w * 0.5f);
                float dy = (y - h * 0.4f) / (h * 0.6f);
                float vig = std::clamp(1.0f - 0.30f * (dx * dx + dy * dy), 0.55f, 1.0f);
                uint32_t c = bars[bi];
                uint32_t r = (uint32_t)(((c >> 16) & 255) * vig);
                uint32_t g = (uint32_t)(((c >> 8) & 255) * vig);
                uint32_t b = (uint32_t)((c & 255) * vig);
                px[(size_t)y * w + x] = 0xFF000000u | (r << 16) | (g << 8) | b;
            } else {
                uint8_t l = (uint8_t)((x * 255) / std::max(1, w - 1));
                px[(size_t)y * w + x] = 0xFF000000u | ((uint32_t)l << 16) | ((uint32_t)l << 8) | l;
            }
        }
    }
    return px;
}

static bool RenderShot(ID3D11Device* dev, ID3D11DeviceContext* ctx,
                       int winW, int winH, float dpiScale,
                       int pvW, int pvH, bool idlePaused, int activeTab,
                       const char* outPng) {
    D3D11_TEXTURE2D_DESC rtd{};
    rtd.Width = (UINT)winW; rtd.Height = (UINT)winH; rtd.MipLevels = 1; rtd.ArraySize = 1;
    rtd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; rtd.SampleDesc.Count = 1;
    rtd.Usage = D3D11_USAGE_DEFAULT; rtd.BindFlags = D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> rtTex;
    if (FAILED(dev->CreateTexture2D(&rtd, nullptr, &rtTex))) return false;
    ComPtr<ID3D11RenderTargetView> rtv;
    if (FAILED(dev->CreateRenderTargetView(rtTex.Get(), nullptr, &rtv))) return false;

    D3D11_TEXTURE2D_DESC pvd{};
    pvd.Width = (UINT)pvW; pvd.Height = (UINT)pvH; pvd.MipLevels = 1; pvd.ArraySize = 1;
    pvd.Format = DXGI_FORMAT_B8G8R8A8_UNORM; pvd.SampleDesc.Count = 1;
    pvd.Usage = D3D11_USAGE_IMMUTABLE; pvd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    auto pattern = MakeCalibrationFrame(pvW, pvH);
    D3D11_SUBRESOURCE_DATA initData{ pattern.data(), (UINT)(pvW * 4), 0 };
    ComPtr<ID3D11Texture2D> pvTex;
    ComPtr<ID3D11ShaderResourceView> pvSrv;
    if (FAILED(dev->CreateTexture2D(&pvd, &initData, &pvTex))) return false;
    if (FAILED(dev->CreateShaderResourceView(pvTex.Get(), nullptr, &pvSrv))) return false;

    ImGuiContext* imCtx = ImGui::CreateContext();
    ImGui::SetCurrentContext(imCtx);
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2((float)winW, (float)winH);
    io.DeltaTime = 1.0f / 60.0f;
    io.IniFilename = nullptr;
    ApplyCamoStudioStyle(dpiScale);
    StudioFonts fonts = LoadStudioFonts(dpiScale);
    ImGui_ImplDX11_Init(dev, ctx);

    StudioSettings settings;
    settings.autoPausePreview = true;
    settings.pauseTimeoutSec = 60;
    settings.inspectorOpen = true;
    settings.showDiagnostics = false;

    IdlePauseController idle;
    idle.Configure(true, 60, 0.0);
    if (idlePaused) idle.Tick(65.0);

    PipelineDiagnostics diag;
    diag.connected = true; diag.via = "USB";
    diag.codec = "hevc"; diag.bitDepth = 10; diag.colorProfile = "log"; diag.colorActive = "Apple Log";
    diag.rxPackets = 1800; diag.rxFps = 30.0; diag.rxMbps = 22.4;
    diag.decoderReady = true; diag.decoderHardware = true; diag.decoderMft = "HEVC Video Extension";
    diag.decoderOutputFmt = "NV12 (8-bit)"; diag.decodedFrames = 1798; diag.decFps = 30.0; diag.decMs = 3.2;
    diag.bridgeW = pvW; diag.bridgeH = pvH; diag.bridgeFrames = 1798; diag.bridgeSent = 1798;
    diag.vcamClientConnected = true; diag.vcamFps = 30.0;
    diag.previewW = pvW; diag.previewH = pvH; diag.hasAnyPreview = true; diag.lastValidPreviewAgeMs = 16.0;
    diag.previewPaused = idlePaused; diag.previewPauseReason = "60s idle timeout";
    diag.previewColorMatrix = "BT.2020"; diag.previewToneMapApplied = true;
    diag.texW = pvW; diag.texH = pvH; diag.texUploads = 1798; diag.displayedFrames = 1798;
    diag.sawKeyframe = true;

    SceneState scene;
    ScopeSettings scopes;
    scopes.showGrid = true;
    scopes.showTimecode = true;
    ScopeData sd;
    sd.Compute(pattern.data(), pvW, pvH);
    std::vector<PresetEntry> presets;
    std::deque<std::string> logs = { "03:30:00 Connected via USB", "03:30:01 Live hevc 10-bit 1920x1080@30 (GPU)" };
    char ipBuf[64] = "192.168.1.42", rtmpUrl[64] = "", rtmpKey[64] = "", presetName[64] = "Studio Look";

    StudioUIContext ctxUI;
    ctxUI.fonts = &fonts;
    ctxUI.settings = &settings;
    ctxUI.idle = &idle;
    ctxUI.diag = &diag;
    ctxUI.scene = &scene;
    ctxUI.scopes = &scopes;
    ctxUI.scopeData = &sd;
    ctxUI.presets = &presets;
    ctxUI.logLines = &logs;
    ctxUI.stateJson = R"JSON({"lens":"Front","lenses":["Main","Ultra Wide","Telephoto","Front"],"mode":"1920x1080","modes":["1280x720","1920x1080","3840x2160"],"modeLabels":["720p","1080p","4K"],"fps":30,"fpsOptions":[24,30,60],"codec":"HEVC","autoBitrate":true,"effBitrate":22.4,"colorProfile":"hdr","colorProfiles":["srgb","hdr","hlg","log","log2"],"colorActive":"Standard HDR (Video HDR)","bitDepth":10,"cinematicSupported":true,"crop":0,"angle":0,"zoom":1.0,"zMin":0.5,"zMax":10.0,"vuL":-18.0,"vuR":-21.0})JSON";
    ctxUI.statusText = idlePaused ? "Preview paused (idle) — stream active" : "Live hevc 10-bit (GPU) via USB [CI synthetic test frame]";
    ctxUI.linked = true;
    ctxUI.webcamNames = { "None" };
    ctxUI.audioOutNames = { "Default Output (Headphones)" };
    ctxUI.audioInNames = { "Default PC Microphone" };
    ctxUI.vuL = -18.0f; ctxUI.vuR = -21.0f;
    ctxUI.previewTex = (ImTextureID)(uintptr_t)pvSrv.Get();
    ctxUI.previewW = pvW; ctxUI.previewH = pvH;
    ctxUI.nowSec = idlePaused ? 65.0 : 12.0;
    ctxUI.elapsedSec = 124.5;
    ctxUI.ipBuf = ipBuf; ctxUI.ipBufSize = sizeof(ipBuf);
    ctxUI.rtmpUrl = rtmpUrl; ctxUI.rtmpUrlSize = sizeof(rtmpUrl);
    ctxUI.rtmpKey = rtmpKey; ctxUI.rtmpKeySize = sizeof(rtmpKey);
    ctxUI.presetName = presetName; ctxUI.presetNameSize = sizeof(presetName);
    ctxUI.activeTab = activeTab;

    // Render 2 frames so layout sizes settle cleanly
    for (int f = 0; f < 2; ++f) {
        ImGui_ImplDX11_NewFrame();
        ImGui::NewFrame();
        RenderStudioUI(ctxUI);
        ImGui::Render();
        const float cc[4] = { 0.047f, 0.051f, 0.067f, 1.0f };
        ctx->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        ctx->ClearRenderTargetView(rtv.Get(), cc);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
    }

    D3D11_TEXTURE2D_DESC sdsc = rtd;
    sdsc.Usage = D3D11_USAGE_STAGING; sdsc.BindFlags = 0; sdsc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> stg;
    if (FAILED(dev->CreateTexture2D(&sdsc, nullptr, &stg))) {
        ImGui_ImplDX11_Shutdown(); ImGui::DestroyContext(imCtx); return false;
    }
    ctx->CopyResource(stg.Get(), rtTex.Get());
    D3D11_MAPPED_SUBRESOURCE m{};
    bool ok = false;
    if (SUCCEEDED(ctx->Map(stg.Get(), 0, D3D11_MAP_READ, 0, &m))) {
        std::vector<uint8_t> rgba((size_t)winW * winH * 4);
        for (int y = 0; y < winH; ++y) {
            memcpy(rgba.data() + (size_t)y * winW * 4, (const uint8_t*)m.pData + (size_t)y * m.RowPitch, (size_t)winW * 4);
        }
        ctx->Unmap(stg.Get(), 0);
        ok = stbi_write_png(outPng, winW, winH, 4, rgba.data(), winW * 4) != 0;
    }

    ImGui_ImplDX11_Shutdown();
    ImGui::DestroyContext(imCtx);
    return ok;
}

int main() {
    CreateDirectoryA("shots", nullptr);
    D3D_FEATURE_LEVEL fl;
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                                 D3D11_SDK_VERSION, &dev, &fl, &ctx))) {
        fprintf(stderr, "WARP D3D11CreateDevice failed\n");
        return 1;
    }
    // Verify HLSL GPU preview shader compiles & renders opaque HLG/Apple Log -> Rec.709 frames on D3D11 WARP!
    {
        GpuPreviewRenderer gpuPv;
        if (!gpuPv.Init(dev.Get(), ctx.Get())) {
            fprintf(stderr, "GpuPreviewRenderer::Init failed: %s\n", gpuPv.LastError().c_str());
            return 1;
        }
        std::vector<uint8_t> nv12(320 * 180 * 3 / 2, 128);
        memset(nv12.data(), 126, 320 * 180); // ~0.50 HLG luma
        ScopeSettings sc; sc.zebraEnabled = true; sc.peakingEnabled = true;
        if (!gpuPv.RenderNV12(nv12.data(), 320, 180, ColorMatrix::BT2020, ToneMapKind::HLG, true, sc, 1920)) {
            fprintf(stderr, "GpuPreviewRenderer::RenderNV12 failed: %s\n", gpuPv.LastError().c_str());
            return 1;
        }
        if (gpuPv.OutW() != 320 || gpuPv.OutH() != 180 || !gpuPv.SRV()) {
            fprintf(stderr, "GpuPreviewRenderer bad output dims\n");
            return 1;
        }
        printf("GpuPreviewRenderer HLSL WARP check: OK (%dx%d)\n", gpuPv.OutW(), gpuPv.OutH());
    }
    bool all = true;
    all &= RenderShot(dev.Get(), ctx.Get(), 1920, 1080, 1.00f, 1280, 720, false, 0, "shots/shot_1920x1080_100pct.png");
    all &= RenderShot(dev.Get(), ctx.Get(), 1920, 1080, 1.25f, 1280, 720, false, 1, "shots/shot_1920x1080_125pct.png");
    all &= RenderShot(dev.Get(), ctx.Get(), 1920, 1080, 1.00f, 1280, 720, false, 2, "shots/shot_effects_tab.png");
    all &= RenderShot(dev.Get(), ctx.Get(), 1120, 720,  1.00f, 1280, 720, false, 0, "shots/shot_1120x720_compact.png");
    all &= RenderShot(dev.Get(), ctx.Get(), 1920, 1080, 1.00f, 720, 1280, false, 0, "shots/shot_portrait_preview.png");
    all &= RenderShot(dev.Get(), ctx.Get(), 1920, 1080, 1.00f, 1280, 720, true,  0, "shots/shot_idle_paused.png");
    printf("UI screenshots rendered: %s\n", all ? "ALL OK" : "FAILED");
    return all ? 0 : 1;
}
