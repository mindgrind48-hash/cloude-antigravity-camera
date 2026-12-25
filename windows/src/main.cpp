// CloudeCam Studio for Windows — Camo Studio + Blackmagic Camera inspired D3D11 + Dear ImGui suite.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <dwmapi.h>
#include <windns.h>
#include <d3d11.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfvirtualcamera.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <deque>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "imgui.h"
#include "imgui_impl_win32.h"
#include "imgui_impl_dx11.h"

#include "common.h"
#include "json_mini.h"
#include "info_tips.h"
#include "usbmux.h"
#include "decoder.h"
#include "bridge.h"
#include "lan_scan.h"
#include "softcam_out.h"
#include "audio_engine.h"
#include "overlays.h"
#include "scopes.h"
#include "recorder.h"
#include "webcam_fallback.h"

using Microsoft::WRL::ComPtr;
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace {

// ---- D3D11 state ----
ComPtr<ID3D11Device> g_d3d;
ComPtr<ID3D11DeviceContext> g_ctx;
ComPtr<IDXGISwapChain> g_swap;
ComPtr<ID3D11RenderTargetView> g_rtv;
ComPtr<ID3D11Texture2D> g_pvTex;
ComPtr<ID3D11ShaderResourceView> g_pvSrv;
int g_pvTexW = 0, g_pvTexH = 0;

// ---- App services ----
HWND g_hwnd = nullptr;
std::atomic<bool> g_run{true};
std::atomic<SOCKET> g_sock{INVALID_SOCKET};
std::atomic<bool> g_linked{false};
std::atomic<bool> g_wifiRequested{false};
std::mutex g_mutex, g_sendMutex;
std::string g_wifiHost, g_foundHost, g_stateJson;
uint16_t g_foundPort = 0;
std::wstring g_statusText = L"Searching for iPhone...";
std::deque<std::string> g_log;
char g_ipBuf[128] = "";
char g_rtmpUrl[256] = "";
char g_rtmpKey[256] = "";
std::string g_recordDir;

VcamBridge g_bridge;
SoftcamOut g_softcam;
PcAudioEngine g_audio;
StudioRecorder g_rec;
WebcamSource g_webcam;
SceneState g_scene;
ScopeSettings g_scopes;
ScopeData g_scopeData;
ComPtr<IMFVirtualCamera> g_vcam;
std::vector<PresetEntry> g_presets;
char g_presetName[64] = "My Studio Preset";
bool g_useWebcamFallback = false;
int g_dragOverlayIdx = -1;
bool g_draggingPip = false;
ImVec2 g_dragOffset{0, 0};

// Telemetry
std::atomic<uint64_t> g_rxPackets{0}, g_rxBytes{0}, g_decoded{0}, g_decodeN{0}, g_decodeUs{0};
double g_rxFps = 0, g_rxMbps = 0, g_decFps = 0, g_decMs = 0, g_vcamFps = 0;
auto g_appStart = std::chrono::steady_clock::now();

void SetStatus(const std::wstring& s) {
    std::lock_guard<std::mutex> lk(g_mutex);
    if (s != g_statusText) {
        g_statusText = s;
        time_t t = time(nullptr); tm lt{}; localtime_s(&lt, &t);
        char ts[16]; strftime(ts, sizeof(ts), "%H:%M:%S ", &lt);
        g_log.push_back(std::string(ts) + js::WideToUtf8(s));
        if (g_log.size() > 250) g_log.pop_front();
    }
}

void SendToPhone(const std::string& json) {
    SOCKET s = g_sock.load();
    if (s == INVALID_SOCKET) return;
    std::lock_guard<std::mutex> lk(g_sendMutex);
    PacketHeader h{ PT_CONTROL, 0, 0, (uint32_t)json.size() };
    send(s, (const char*)&h, sizeof(h), 0);
    send(s, json.data(), (int)h.length, 0);
}

void SendSet(const char* key, const std::string& valJson) {
    SendToPhone(std::string("{\"cmd\":\"set\",\"key\":\"") + key + "\",\"value\":" + valJson + "}");
}

std::string PickFileDialog(const wchar_t* filter) {
    wchar_t buf[MAX_PATH] = {};
    OPENFILENAMEW ofn{ sizeof(ofn) };
    ofn.hwndOwner = g_hwnd;
    ofn.lpstrFilter = filter;
    ofn.lpstrFile = buf;
    ofn.nMaxFile = MAX_PATH;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    return GetOpenFileNameW(&ofn) ? js::WideToUtf8(buf) : "";
}

// ---- Bonjour discovery ----
VOID WINAPI ResolveCb(DWORD status, PVOID, PDNS_SERVICE_INSTANCE inst) {
    if (status == ERROR_SUCCESS && inst && inst->ip4Address) {
        IN_ADDR a; a.S_un.S_addr = *inst->ip4Address;
        char ip[INET_ADDRSTRLEN] = {};
        inet_ntop(AF_INET, &a, ip, sizeof(ip));
        std::lock_guard<std::mutex> lk(g_mutex);
        g_foundHost = ip; g_foundPort = inst->wPort;
    }
    if (inst) DnsServiceFreeInstance(inst);
}
VOID WINAPI BrowseCb(DWORD, PVOID, PDNS_RECORD rec) {
    for (PDNS_RECORD r = rec; r; r = r->pNext) {
        if (r->wType != DNS_TYPE_PTR || !r->Data.PTR.pNameHost || r->dwTtl == 0) continue;
        DNS_SERVICE_RESOLVE_REQUEST rr{};
        rr.Version = DNS_QUERY_REQUEST_VERSION1;
        rr.QueryName = r->Data.PTR.pNameHost;
        rr.pResolveCompletionCallback = ResolveCb;
        auto* cancel = new DNS_SERVICE_CANCEL{};
        DnsServiceResolve(&rr, cancel);
    }
    if (rec) DnsRecordListFree(rec, DnsFreeRecordList);
}
void StartDiscovery() {
    static DNS_SERVICE_CANCEL cancel{};
    DNS_SERVICE_BROWSE_REQUEST req{};
    req.Version = DNS_QUERY_REQUEST_VERSION1;
    req.QueryName = L"_cloudecam._tcp.local";
    req.pBrowseCallback = BrowseCb;
    DnsServiceBrowse(&req, &cancel);
}

bool RecvAll(SOCKET s, void* buf, int len) {
    char* p = (char*)buf;
    while (len > 0) {
        int n = recv(s, p, len, 0);
        if (n <= 0) return false;
        p += n; len -= n;
    }
    return true;
}

void RunSession(SOCKET s, const std::wstring& via) {
    VideoDecoder dec;
    g_sock.store(s);
    g_linked.store(true);
    SetStatus(L"Connected via " + via + L" - waiting for video");
    SendToPhone("{\"cmd\":\"keyframe\"}");
    SendToPhone("{\"cmd\":\"state\"}");
    std::vector<uint8_t> payload;
    int fails = 0;
    while (g_run) {
        PacketHeader h;
        if (!RecvAll(s, &h, sizeof(h))) break;
        if (h.length > (64u << 20)) break;
        payload.resize(h.length);
        if (h.length && !RecvAll(s, payload.data(), (int)h.length)) break;

        if (h.type == PT_HELLO) {
            std::string j((char*)payload.data(), payload.size());
            int w = std::max(2, js::Int(j, "width", 1920));
            int hh = std::max(2, js::Int(j, "height", 1080));
            int fps = std::max(1, js::Int(j, "fps", 30));
            std::string codec = js::Raw(j, "codec"); if (codec.empty()) codec = "h264";
            if (!dec.Init(codec, w, hh, fps)) {
                if (codec == "hevc") {
                    SetStatus(L"HEVC decoder missing - falling back to H.264");
                    SendToPhone("{\"cmd\":\"codec\",\"value\":\"h264\"}");
                    continue;
                }
                SetStatus(L"Decoder init failed");
                break;
            }
            SetStatus(L"Streaming " + js::Utf8ToWide(codec) + L" " + std::to_wstring(w) + L"x" + std::to_wstring(hh) +
                      L"@" + std::to_wstring(fps) + (dec.Accelerated() ? L" (GPU)" : L" (CPU)") + L" via " + via);
            SendToPhone("{\"cmd\":\"keyframe\"}");
        } else if (h.type == PT_STATE) {
            std::lock_guard<std::mutex> lk(g_mutex);
            g_stateJson.assign((char*)payload.data(), payload.size());
        } else if (h.type == PT_AUDIO && payload.size() > sizeof(AudioPacketHeader)) {
            AudioPacketHeader ah; memcpy(&ah, payload.data(), sizeof(ah));
            size_t pcmBytes = payload.size() - sizeof(ah);
            size_t frames = (ah.channels > 0) ? (pcmBytes / (ah.channels * 2)) : 0;
            if (frames > 0 && ah.bitsPerSample == 16) {
                g_audio.PushPhonePcm(reinterpret_cast<const int16_t*>(payload.data() + sizeof(ah)), frames, ah.sampleRate, ah.channels);
            }
        } else if (h.type == PT_VIDEO && payload.size() > 8 && dec.Ready()) {
            g_rxPackets++; g_rxBytes += payload.size();
            uint64_t pts; memcpy(&pts, payload.data(), 8);
            auto t0 = std::chrono::steady_clock::now();
            bool ok = dec.Decode(payload.data() + 8, payload.size() - 8, (int64_t)pts,
                [](const uint8_t* b, uint32_t st, uint32_t ph, uint32_t w, uint32_t hh, int64_t t) {
                    g_decoded++;
                    g_bridge.Push(b, st, ph, w, hh, t);
                });
            g_decodeUs += (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
            g_decodeN++;
            if (!ok && ++fails > 30) { SendToPhone("{\"cmd\":\"keyframe\"}"); fails = 0; }
        }
    }
}

void NetworkThread() {
    WSADATA wsa; WSAStartup(MAKEWORD(2, 2), &wsa);
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION);
    StartDiscovery();
    while (g_run) {
        SOCKET s = INVALID_SOCKET;
        std::wstring via, diag;
        if (!usbmux::DaemonReachable()) {
            diag = L"USB: Apple Devices service not running. ";
        } else {
            auto ids = usbmux::ListDevices();
            if (ids.empty()) diag = L"USB: no iPhone detected. ";
            for (int id : ids) {
                s = usbmux::Connect(id, kPhonePort);
                if (s != INVALID_SOCKET) { via = L"USB"; break; }
                diag = L"USB: iPhone found, open CloudeCam app. ";
            }
        }
        if (s == INVALID_SOCKET) {
            std::string host; uint16_t port = kPhonePort;
            {
                std::lock_guard<std::mutex> lk(g_mutex);
                if (g_wifiRequested && !g_wifiHost.empty()) { host = g_wifiHost; port = kPhonePort; }
                else if (!g_foundHost.empty()) { host = g_foundHost; if (g_foundPort) port = g_foundPort; }
            }
            if (host.empty()) {
                static int tick = 0;
                if ((tick++ % 3) == 0) {
                    SetStatus(L"Scanning Wi-Fi for CloudeCam...");
                    host = ScanLanForPhone(kPhonePort);
                }
            }
            if (!host.empty()) {
                addrinfo hints{}, *res = nullptr;
                hints.ai_family = AF_INET; hints.ai_socktype = SOCK_STREAM;
                if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res) == 0 && res) {
                    SOCKET t = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
                    if (t != INVALID_SOCKET && connect(t, res->ai_addr, (int)res->ai_addrlen) == 0) { s = t; via = L"Wi-Fi"; }
                    else if (t != INVALID_SOCKET) closesocket(t);
                    freeaddrinfo(res);
                }
            } else { diag += L"Wi-Fi: no phone found yet."; }
        }
        if (s == INVALID_SOCKET) {
            SetStatus(L"Searching... " + diag);
            for (int k = 0; k < 15 && g_run; ++k) Sleep(100);
            continue;
        }
        int nd = 1; setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (char*)&nd, sizeof(nd));
        DWORD to = 8000; setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (char*)&to, sizeof(to));
        RunSession(s, via);
        SOCKET old = g_sock.exchange(INVALID_SOCKET);
        if (old != INVALID_SOCKET) closesocket(old);
        g_linked.store(false);
        if (g_run) { SetStatus(L"Disconnected - reconnecting..."); Sleep(500); }
    }
    MFShutdown(); CoUninitialize(); WSACleanup();
}

bool IsRegistered() {
    HKEY k;
    std::wstring path = L"Software\\Classes\\CLSID\\" CLOUDECAM_CLSID_STR L"\\InprocServer32";
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, path.c_str(), 0, KEY_READ | KEY_WOW64_64KEY, &k) != ERROR_SUCCESS) return false;
    RegCloseKey(k); return true;
}
std::wstring ExeDir() {
    wchar_t p[MAX_PATH]; GetModuleFileNameW(nullptr, p, MAX_PATH);
    std::wstring s(p); return s.substr(0, s.find_last_of(L'\\'));
}
bool InstallCameraDriver() {
    std::wstring src = ExeDir() + L"\\cloudecam_vcam.dll";
    std::wstring args = L"/c mkdir \"%ProgramFiles%\\CloudeCam\" 2>nul & copy /y \"" + src +
                        L"\" \"%ProgramFiles%\\CloudeCam\\cloudecam_vcam.dll\" & "
                        L"regsvr32 /s \"%ProgramFiles%\\CloudeCam\\cloudecam_vcam.dll\" & "
                        L"if exist \"" + ExeDir() + L"\\softcam.dll\" ( copy /y \"" + ExeDir() + L"\\softcam.dll\" \"%ProgramFiles%\\CloudeCam\\softcam.dll\" & "
                        L"regsvr32 /s \"%ProgramFiles%\\CloudeCam\\softcam.dll\" )";
    SHELLEXECUTEINFOW sei{ sizeof(sei) };
    sei.fMask = SEE_MASK_NOCLOSEPROCESS; sei.lpVerb = L"runas"; sei.lpFile = L"cmd.exe";
    sei.lpParameters = args.c_str(); sei.nShow = SW_HIDE;
    if (!ShellExecuteExW(&sei)) return false;
    WaitForSingleObject(sei.hProcess, 20000); CloseHandle(sei.hProcess);
    return IsRegistered();
}
bool StartVirtualCamera() {
    HRESULT hr = MFCreateVirtualCamera(MFVirtualCameraType_SoftwareCameraSource,
                                       MFVirtualCameraLifetime_Session, MFVirtualCameraAccess_CurrentUser,
                                       L"Cloude Camera", CLOUDECAM_CLSID_STR, nullptr, 0, &g_vcam);
    return SUCCEEDED(hr) && SUCCEEDED(g_vcam->Start(nullptr));
}

// ---- D3D11 helpers ----
void CreateRTV() {
    ComPtr<ID3D11Texture2D> back;
    g_swap->GetBuffer(0, IID_PPV_ARGS(&back));
    g_d3d->CreateRenderTargetView(back.Get(), nullptr, &g_rtv);
}
bool InitD3D(HWND hwnd) {
    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 2; sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.OutputWindow = hwnd;
    sd.SampleDesc.Count = 1; sd.Windowed = TRUE; sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    D3D_FEATURE_LEVEL fl;
    if (FAILED(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                                             D3D11_SDK_VERSION, &sd, &g_swap, &g_d3d, &fl, &g_ctx))) return false;
    CreateRTV();
    return true;
}
void UploadPreviewTexture(const uint32_t* bgra, int w, int h) {
    if (!bgra || w < 2 || h < 2) return;
    if (!g_pvTex || g_pvTexW != w || g_pvTexH != h) {
        g_pvTex.Reset(); g_pvSrv.Reset();
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DYNAMIC; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(g_d3d->CreateTexture2D(&td, nullptr, &g_pvTex))) return;
        g_d3d->CreateShaderResourceView(g_pvTex.Get(), nullptr, &g_pvSrv);
        g_pvTexW = w; g_pvTexH = h;
    }
    D3D11_MAPPED_SUBRESOURCE m{};
    if (SUCCEEDED(g_ctx->Map(g_pvTex.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        for (int y = 0; y < h; ++y) {
            memcpy((uint8_t*)m.pData + (size_t)y * m.RowPitch, bgra + (size_t)y * w, (size_t)w * 4);
        }
        g_ctx->Unmap(g_pvTex.Get(), 0);
    }
}

void ApplyCamoStudioTheme() {
    ImGui::StyleColorsDark();
    ImGuiStyle& st = ImGui::GetStyle();
    st.WindowRounding = 0.0f; st.ChildRounding = 8.0f; st.FrameRounding = 6.0f;
    st.GrabRounding = 6.0f; st.PopupRounding = 8.0f; st.ScrollbarRounding = 8.0f;
    st.TabRounding = 6.0f; st.FramePadding = ImVec2(9, 5); st.ItemSpacing = ImVec2(8, 7);
    st.WindowBorderSize = 0.0f; st.ChildBorderSize = 1.0f; st.FrameBorderSize = 1.0f;
    ImVec4* c = st.Colors;
    c[ImGuiCol_WindowBg]         = ImVec4(0.06f, 0.06f, 0.08f, 1.0f);
    c[ImGuiCol_ChildBg]          = ImVec4(0.10f, 0.10f, 0.13f, 1.0f);
    c[ImGuiCol_PopupBg]          = ImVec4(0.11f, 0.11f, 0.15f, 0.98f);
    c[ImGuiCol_Border]           = ImVec4(0.22f, 0.22f, 0.28f, 1.0f);
    c[ImGuiCol_FrameBg]          = ImVec4(0.15f, 0.15f, 0.19f, 1.0f);
    c[ImGuiCol_FrameBgHovered]   = ImVec4(0.20f, 0.20f, 0.26f, 1.0f);
    c[ImGuiCol_FrameBgActive]    = ImVec4(0.24f, 0.24f, 0.31f, 1.0f);
    c[ImGuiCol_Button]           = ImVec4(0.16f, 0.16f, 0.21f, 1.0f);
    c[ImGuiCol_ButtonHovered]    = ImVec4(0.23f, 0.23f, 0.30f, 1.0f);
    c[ImGuiCol_ButtonActive]     = ImVec4(0.30f, 0.30f, 0.38f, 1.0f);
    c[ImGuiCol_SliderGrab]       = ImVec4(0.95f, 0.95f, 0.98f, 1.0f);
    c[ImGuiCol_SliderGrabActive] = ImVec4(1.00f, 1.00f, 1.00f, 1.0f);
    c[ImGuiCol_CheckMark]        = ImVec4(0.95f, 0.95f, 0.98f, 1.0f);
    c[ImGuiCol_Text]             = ImVec4(0.95f, 0.95f, 0.97f, 1.0f);
    c[ImGuiCol_TextDisabled]     = ImVec4(0.50f, 0.50f, 0.58f, 1.0f);
    c[ImGuiCol_Header]           = ImVec4(0.20f, 0.20f, 0.27f, 1.0f);
    c[ImGuiCol_HeaderHovered]    = ImVec4(0.26f, 0.26f, 0.34f, 1.0f);
    c[ImGuiCol_Tab]              = ImVec4(0.13f, 0.13f, 0.17f, 1.0f);
    c[ImGuiCol_TabHovered]       = ImVec4(0.22f, 0.22f, 0.29f, 1.0f);
    c[ImGuiCol_TabSelected]      = ImVec4(0.24f, 0.24f, 0.32f, 1.0f);
}

void DrawVuMeter(const char* label, float db) {
    float frac = std::clamp((db + 60.0f) / 60.0f, 0.0f, 1.0f);
    ImVec4 col = (db > -3.0f) ? ImVec4(0.95f, 0.28f, 0.28f, 1) :
                 (db > -12.0f) ? ImVec4(0.96f, 0.80f, 0.22f, 1) : ImVec4(0.28f, 0.86f, 0.45f, 1);
    ImGui::PushStyleColor(ImGuiCol_PlotHistogram, col);
    char txt[32]; snprintf(txt, sizeof(txt), "%s %.0f dB", label, db);
    ImGui::ProgressBar(frac, ImVec2(-1, 14), txt);
    ImGui::PopStyleColor();
}

LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (ImGui_ImplWin32_WndProcHandler(h, m, w, l)) return true;
    switch (m) {
    case WM_SIZE:
        if (g_d3d && w != SIZE_MINIMIZED) {
            g_rtv.Reset();
            g_swap->ResizeBuffers(0, LOWORD(l), HIWORD(l), DXGI_FORMAT_UNKNOWN, 0);
            CreateRTV();
        }
        return 0;
    case WM_GETMINMAXINFO: {
        auto* mm = (MINMAXINFO*)l;
        mm->ptMinTrackSize.x = 1080; mm->ptMinTrackSize.y = 660;
        return 0;
    }
    case WM_DESTROY:
        g_run = false;
        if (SOCKET s = g_sock.exchange(INVALID_SOCKET); s != INVALID_SOCKET) { shutdown(s, SD_BOTH); closesocket(s); }
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

void DrawInspector(const std::string& stJson, bool linked, const std::vector<uint32_t>& curFrame, int curW, int curH) {
    if (!ImGui::BeginTabBar("InspectorTabs", ImGuiTabBarFlags_FittingPolicyScroll)) return;

    // ===================== 1. CAMERA =====================
    if (ImGui::BeginTabItem("Camera")) {
        ImGui::BeginDisabled(!linked);

        bool lowLat = js::Bool(stJson, "lowestLatency");
        if (ImGui::Checkbox("Lowest Latency Mode", &lowLat)) SendSet("lowestLatency", lowLat ? "true" : "false");
        ui::InfoTip("Lowest Latency Mode",
                    "Minimum delay for live calls/gaming (8-bit sRGB, stab off, zero effects, zero frame delay).",
                    "Turns off 10-bit Log/HDR, face retouch, background blur, and stabilization.");

        auto lenses = js::Arr(js::Raw(stJson, "lenses"));
        std::string curLens = js::Raw(stJson, "lens");
        if (!lenses.empty() && ImGui::BeginCombo("Lens", curLens.c_str())) {
            for (auto& l : lenses) {
                if (ImGui::Selectable(l.c_str(), l == curLens)) SendSet("lens", "\"" + l + "\"");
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
                if (ImGui::Selectable(lbl.c_str(), modes[i] == curMode)) SendSet("mode", "\"" + modes[i] + "\"");
            }
            ImGui::EndCombo();
        }

        auto fpsOpts = js::Arr(js::Raw(stJson, "fpsOptions"));
        std::string curFps = js::Raw(stJson, "fps");
        if (!fpsOpts.empty() && ImGui::BeginCombo("Frame rate", curFps.c_str())) {
            for (auto& f : fpsOpts) if (ImGui::Selectable((f + " fps").c_str(), f == curFps)) SendSet("fps", f);
            ImGui::EndCombo();
        }

        const char* codecs[] = {"HEVC", "H.264"};
        std::string curCodec = js::Raw(stJson, "codec");
        if (ImGui::BeginCombo("Codec", curCodec.empty() ? "HEVC" : curCodec.c_str())) {
            for (auto* c : codecs) if (ImGui::Selectable(c, curCodec == c)) SendSet("codec", std::string("\"") + c + "\"");
            ImGui::EndCombo();
        }
        ui::InfoTip("HEVC vs H.264", "HEVC is sharper at lower bitrate and supports 10-bit Log/HDR.",
                    "Requires Microsoft Store HEVC Video Extensions on Windows if GPU lacks built-in decode.");

        bool autoBr = js::Bool(stJson, "autoBitrate", true);
        if (ImGui::Checkbox("Auto bitrate", &autoBr)) SendSet("autoBitrate", autoBr ? "true" : "false");
        float effBr = js::Float(stJson, "effBitrate", 30.0f);
        if (!autoBr) {
            float br = js::Float(stJson, "bitrate", 30.0f);
            if (ImGui::SliderFloat("Bitrate (Mbps)", &br, 4, 200, "%.0f")) SendSet("bitrate", std::to_string((int)br));
        } else {
            ImGui::TextDisabled("Active bitrate: %.0f Mbps", effBr);
        }

        static const char* crops[] = {"16:9 wide", "9:16 tall", "1:1 square", "4:3", "3:4"};
        int crop = std::clamp(js::Int(stJson, "crop"), 0, 4);
        if (ImGui::Combo("Frame crop", &crop, crops, 5)) SendSet("crop", std::to_string(crop));
        ui::InfoTip("Square-sensor / Smart Crop",
                    "On iPhone 17 Pro Max front camera, natively crops 16:9 / 9:16 / 1:1 / 4:3 / 3:4 from the square sensor. Rear & Cinematic use clean center-crop.",
                    "Non-16:9 formats may change stream resolution briefly while re-initializing.");

        static const char* rots[] = {"Auto (Horizon)", "0°", "90°", "180°", "270°"};
        int ang = std::clamp(js::Int(stJson, "angle"), 0, 4);
        if (ImGui::Combo("Rotate", &ang, rots, 5)) SendSet("angle", std::to_string(ang));
        ui::InfoTip("Auto (Horizon) Rotation",
                    "Uses Apple RotationCoordinator so holding the phone upright keeps 16:9 and 9:16 upright on PC.",
                    "Pick a manual angle if your phone is mounted upside down or on an overhead rig.");

        bool mirror = js::Bool(stJson, "mirror");
        if (ImGui::Checkbox("Mirror", &mirror)) SendSet("mirror", mirror ? "true" : "false");
        ImGui::SameLine();
        bool cs = js::Bool(stJson, "centerStage");
        if (ImGui::Checkbox("Center Stage", &cs)) SendSet("centerStage", cs ? "true" : "false");
        ui::InfoTip("Center Stage Auto-Framing", "Keeps you centered automatically as you move.",
                    "Overrides manual crop framing on front camera.");

        ImGui::Separator();
        bool cin = js::Bool(stJson, "cinematic");
        if (ImGui::Checkbox("Cinematic Video (default f/2.0)", &cin)) SendSet("cinematic", cin ? "true" : "false");
        ui::InfoTip("Cinematic Video", "Real-time depth bokeh and tap-to-rack focus tracking.",
                    "Adds slight latency; non-16:9 frames use clean center-crop.");
        if (js::Bool(stJson, "cinematicActive")) {
            float apMin = js::Float(stJson, "apMin", 1.4f), apMax = js::Float(stJson, "apMax", 16.0f);
            float ap = js::Float(stJson, "aperture", 2.0f);
            if (ImGui::SliderFloat("Aperture (f/)", &ap, apMin, apMax, "f/%.1f")) SendSet("aperture", std::to_string(ap));
        }

        static const char* stabs[] = {"Off (lowest latency)", "Low Latency", "Standard", "Cinematic", "Cinematic Extended", "Cin. Ext. Enhanced", "Preview Optimized", "Auto"};
        int stab = std::clamp(js::Int(stJson, "stab"), 0, 7);
        if (ImGui::Combo("Stabilization", &stab, stabs, 8)) SendSet("stab", std::to_string(stab));

        float zMin = js::Float(stJson, "zMin", 0.5f), zMax = js::Float(stJson, "zMax", 10.0f);
        float z = js::Float(stJson, "zoom", 1.0f);
        if (ImGui::SliderFloat("Zoom", &z, zMin, zMax, "%.2fx")) SendSet("zoom", std::to_string(z));
        for (float zp : {0.5f, 1.0f, 2.0f, 3.0f, 5.0f}) {
            char b[16]; snprintf(b, sizeof(b), zp < 1 ? "0.5x" : "%.0fx", zp);
            if (ImGui::SmallButton(b)) SendSet("zoom", std::to_string(std::clamp(zp, zMin, zMax)));
            ImGui::SameLine();
        }
        ImGui::NewLine();

        float torch = js::Float(stJson, "torchPct", 0);
        if (ImGui::SliderFloat("Flash / Torch", &torch, 0, 100, "%.0f%%")) SendSet("torchPct", std::to_string(torch));
        bool ll = js::Bool(stJson, "lowLight", true);
        if (ImGui::Checkbox("Low-light boost", &ll)) SendSet("lowLight", ll ? "true" : "false");
        ImGui::SameLine();
        bool lAE = js::Bool(stJson, "lockExposure");
        if (ImGui::Checkbox("Lock AE", &lAE)) SendSet("lockExposure", lAE ? "true" : "false");
        ImGui::SameLine();
        bool lAF = js::Bool(stJson, "lockFocus");
        if (ImGui::Checkbox("Lock AF", &lAF)) SendSet("lockFocus", lAF ? "true" : "false");

        float ev = js::Float(stJson, "ev", 0);
        if (ImGui::SliderFloat("Exposure (EV)", &ev, -3, 3, "%+.1f")) SendSet("ev", std::to_string(ev));
        bool mExp = js::Bool(stJson, "manualExp");
        if (ImGui::Checkbox("Manual Exposure", &mExp)) SendSet("manualExp", mExp ? "true" : "false");
        if (mExp) {
            float iso = js::Float(stJson, "iso", 200);
            float sh = js::Float(stJson, "shutter", 60);
            if (ImGui::SliderFloat("ISO", &iso, 25, 3200, "%.0f")) SendSet("iso", std::to_string((int)iso));
            if (ImGui::SliderFloat("Shutter (1/x)", &sh, 30, 1000, "1/%.0f")) SendSet("shutter", std::to_string((int)sh));
        }
        bool mFoc = js::Bool(stJson, "manualFocus");
        if (ImGui::Checkbox("Manual Focus", &mFoc)) SendSet("manualFocus", mFoc ? "true" : "false");
        if (mFoc) {
            float fp = js::Float(stJson, "focus", 0.5f);
            if (ImGui::SliderFloat("Focus Pos", &fp, 0, 1, "%.2f")) SendSet("focus", std::to_string(fp));
        }
        bool mWB = js::Bool(stJson, "manualWB");
        if (ImGui::Checkbox("Manual White Balance", &mWB)) SendSet("manualWB", mWB ? "true" : "false");
        if (mWB) {
            float kv = js::Float(stJson, "kelvin", 5000);
            if (ImGui::SliderFloat("Kelvin", &kv, 2500, 8000, "%.0f K")) SendSet("kelvin", std::to_string((int)kv));
        }

        ImGui::Separator();
        bool dim = js::Bool(stJson, "dim");
        if (ImGui::Checkbox("Blank phone screen now", &dim)) SendSet("dim", dim ? "true" : "false");
        bool autoDim = js::Bool(stJson, "autoDim", true);
        if (ImGui::Checkbox("Auto blank after 1 min (PC linked)", &autoDim)) SendSet("autoDim", autoDim ? "true" : "false");
        ui::InfoTip("GPU-Saving Auto Blank",
                    "Turns OLED screen black and destroys the phone preview layer after 1 minute of streaming — saves ~5-10% GPU & battery.",
                    "Never blanks while disconnected/setting up. Tap phone screen to wake.");

        ImGui::EndDisabled();

        ImGui::Separator();
        ImGui::Text("PC Webcam Fallback");
        if (ImGui::BeginCombo("Source", g_webcam.devices.empty() ? "None" : g_webcam.devices[g_webcam.selected].name.c_str())) {
            for (int i = 0; i < (int)g_webcam.devices.size(); ++i) {
                if (ImGui::Selectable(g_webcam.devices[i].name.c_str(), i == g_webcam.selected)) g_webcam.Start(i);
            }
            ImGui::EndCombo();
        }
        ImGui::Checkbox("Use PC webcam when phone offline", &g_useWebcamFallback);
        ImGui::EndTabItem();
    }

    // ===================== 2. COLOR, HDR/LOG & RETOUCH =====================
    if (ImGui::BeginTabItem("Color")) {
        ImGui::BeginDisabled(!linked);
        static const char* cpIds[] = {"srgb", "hlg", "dv", "log", "log2"};
        static const char* cpNames[] = {"Standard (sRGB 8-bit)", "HDR (HLG BT.2020 10-bit)", "Dolby Vision 8.4 (10-bit)", "Apple Log (10-bit)", "Apple Log 2 (10-bit)"};
        std::string curCp = js::Raw(stJson, "colorProfile");
        int cpIdx = 0;
        for (int i = 0; i < 5; ++i) if (curCp == cpIds[i]) cpIdx = i;
        if (ImGui::Combo("Color Profile", &cpIdx, cpNames, 5)) SendSet("colorProfile", std::string("\"") + cpIds[cpIdx] + "\"");
        ui::InfoTip("Color Profiles",
                    "HLG / Dolby Vision 8.4 preserve bright HDR highlights. Apple Log / Log 2 capture max dynamic range for DaVinci Resolve / Premiere grading.",
                    "Requires HEVC Main10 and higher bitrate; raw Log looks flat until graded or LUT'd.",
                    "Active on phone: iPhone 15 Pro+ for Apple Log, iPhone 17 Pro+ for Apple Log 2.");

        bool rawPass = js::Bool(stJson, "rawPass");
        if (ImGui::Checkbox("Raw Passthrough (grade elsewhere)", &rawPass)) SendSet("rawPass", rawPass ? "true" : "false");
        ui::InfoTip("Raw vs Native Grade",
                    "Raw sends untouched 10-bit HDR/Log straight to PC/editor with zero compression loss from LUTs/filters.",
                    "Disables phone-side LUTs, retouch, and background blur. Turn off for instant call-ready look.");

        bool tmPhone = js::Bool(stJson, "toneMapLog", true);
        if (ImGui::Checkbox("iPhone Log -> Rec.709 curve", &tmPhone)) SendSet("toneMapLog", tmPhone ? "true" : "false");

        ImGui::SeparatorText("Phone Image & Background");
        float bri = js::Float(stJson, "bright", 0), con = js::Float(stJson, "contrast", 1);
        float sat = js::Float(stJson, "sat", 1), shp = js::Float(stJson, "sharp", 0), vig = js::Float(stJson, "vignette", 0);
        if (ImGui::SliderFloat("Brightness", &bri, -0.5f, 0.5f)) SendSet("bright", std::to_string(bri));
        if (ImGui::SliderFloat("Contrast", &con, 0.5f, 1.8f)) SendSet("contrast", std::to_string(con));
        if (ImGui::SliderFloat("Saturation", &sat, 0.0f, 2.0f)) SendSet("sat", std::to_string(sat));
        if (ImGui::SliderFloat("Sharpness", &shp, 0.0f, 2.0f)) SendSet("sharp", std::to_string(shp));
        if (ImGui::SliderFloat("Vignette", &vig, 0.0f, 2.0f)) SendSet("vignette", std::to_string(vig));

        ImGui::SeparatorText("Pro Face Retouch (Freq. Separation)");
        bool rt = js::Bool(stJson, "retouch");
        if (ImGui::Checkbox("Enable Pro Face Retouch", &rt)) SendSet("retouch", rt ? "true" : "false");
        ui::InfoTip("Frequency-Separation Retouch",
                    "Uses Vision face landmarks to smooth ONLY skin while keeping eyes, brows, lashes, lips, teeth & pore micro-texture crisp.",
                    "Uses extra iPhone GPU; disabled automatically in Lowest Latency or Raw Passthrough modes.");
        if (rt) {
            float rs = js::Float(stJson, "retouchSmooth", 0.45f), tx = js::Float(stJson, "retouchTexture", 0.65f);
            float sh = js::Float(stJson, "retouchShine", 0.35f), ue = js::Float(stJson, "retouchUnderEye", 0.25f);
            float ec = js::Float(stJson, "retouchEye", 0.35f), tt = js::Float(stJson, "retouchTeeth", 0.25f);
            if (ImGui::SliderFloat("Skin Smooth", &rs, 0, 1)) SendSet("retouchSmooth", std::to_string(rs));
            if (ImGui::SliderFloat("Pore Texture Keep", &tx, 0, 1)) SendSet("retouchTexture", std::to_string(tx));
            if (ImGui::SliderFloat("Oil / Shine Control", &sh, 0, 1)) SendSet("retouchShine", std::to_string(sh));
            if (ImGui::SliderFloat("Under-Eye Lift", &ue, 0, 1)) SendSet("retouchUnderEye", std::to_string(ue));
            if (ImGui::SliderFloat("Eye Clarity", &ec, 0, 1)) SendSet("retouchEye", std::to_string(ec));
            if (ImGui::SliderFloat("Teeth Brighten", &tt, 0, 1)) SendSet("retouchTeeth", std::to_string(tt));
        }

        ImGui::SeparatorText("Background & Chroma Key");
        static const char* bgs[] = {"Off", "Blur", "Replace", "Green key", "Blue key"};
        std::string curBg = js::Raw(stJson, "bg");
        int bgIdx = 0; for (int i = 0; i < 5; ++i) if (curBg == bgs[i]) bgIdx = i;
        if (ImGui::Combo("Background", &bgIdx, bgs, 5)) SendSet("bg", std::string("\"") + bgs[bgIdx] + "\"");
        if (bgIdx == 1) {
            float bl = js::Float(stJson, "blur", 18);
            if (ImGui::SliderFloat("Blur radius", &bl, 4, 50)) SendSet("blur", std::to_string(bl));
        }
        ImGui::EndDisabled();

        ImGui::SeparatorText("PC-Side Color Grade & .cube LUT");
        ImGui::Checkbox("PC Grade Enabled", &g_scene.color.enabled);
        ImGui::SameLine();
        ImGui::Checkbox("PC Log -> Rec.709", &g_scene.color.toneMapLog);
        ui::InfoTip("PC-Side LUT / Grading",
                    "Let iPhone stream untouched Raw Apple Log while previewing/sending a graded Rec.709 look to Zoom/OBS.",
                    "Uses CPU per preview frame at high resolution.");
        if (ImGui::Button("Load .cube LUT...")) {
            std::string p = PickFileDialog(L"Cube LUT (*.cube)\0*.cube\0All Files\0*.*\0");
            if (!p.empty()) g_scene.color.lut.LoadCube(p);
        }
        if (g_scene.color.lut.size >= 2) {
            ImGui::SameLine();
            if (ImGui::Button("Clear LUT")) g_scene.color.lut.Clear();
            ImGui::TextDisabled("Active LUT: %s (%d³)", g_scene.color.lut.name.c_str(), g_scene.color.lut.size);
            ImGui::SliderFloat("LUT Intensity", &g_scene.color.lutIntensity, 0, 1);
        }
        if (g_scene.color.enabled) {
            ImGui::SliderFloat("PC Exposure (EV)", &g_scene.color.exposure, -2, 2);
            ImGui::SliderFloat("PC Contrast", &g_scene.color.contrast, 0.5f, 1.8f);
            ImGui::SliderFloat("PC Saturation", &g_scene.color.saturation, 0, 2);
            ImGui::SliderFloat("PC Warmth", &g_scene.color.warmth, -1, 1);
            ImGui::SliderFloat("PC Vignette", &g_scene.color.vignette, 0, 1);
        }
        ImGui::EndTabItem();
    }

    // ===================== 3. AUDIO & MIC =====================
    if (ImGui::BeginTabItem("Audio")) {
        ImGui::SeparatorText("iPhone Microphone (Blackmagic Controls)");
        ImGui::BeginDisabled(!linked);
        bool aEn = js::Bool(stJson, "audioEnabled", true);
        bool aMt = js::Bool(stJson, "audioMuted");
        if (ImGui::Checkbox("Stream iPhone Mic", &aEn)) SendSet("audioEnabled", aEn ? "true" : "false");
        ImGui::SameLine();
        if (ImGui::Checkbox("Mute Mic", &aMt)) SendSet("audioMuted", aMt ? "true" : "false");

        auto mUIDs = js::Arr(js::Raw(stJson, "micUIDs"));
        auto mNames = js::Arr(js::Raw(stJson, "micNames"));
        std::string curUID = js::Raw(stJson, "micUID");
        std::string curMicName = "System Default";
        for (size_t i = 0; i < mUIDs.size(); ++i) if (mUIDs[i] == curUID && i < mNames.size()) curMicName = mNames[i];
        if (ImGui::BeginCombo("iPhone Mic", curMicName.c_str())) {
            if (ImGui::Selectable("System Default", curUID.empty())) SendSet("micUID", "\"\"");
            for (size_t i = 0; i < mUIDs.size(); ++i) {
                std::string lbl = i < mNames.size() ? mNames[i] : mUIDs[i];
                if (ImGui::Selectable(lbl.c_str(), mUIDs[i] == curUID)) SendSet("micUID", "\"" + js::Escape(mUIDs[i]) + "\"");
            }
            ImGui::EndCombo();
        }
        ui::InfoTip("External & Built-in Mics",
                    "Pick any built-in mic (Bottom/Front/Back), USB-C/Lightning interface, wireless lav, or Bluetooth mic attached to the iPhone.",
                    "Bluetooth HFP mics lower sample rate and quality compared to USB-C/built-in mics.");

        auto mSrc = js::Arr(js::Raw(stJson, "micSources"));
        if (!mSrc.empty()) {
            std::string cs = js::Raw(stJson, "micSource");
            if (ImGui::BeginCombo("Capsule", cs.empty() ? "Default" : cs.c_str())) {
                for (auto& s : mSrc) if (ImGui::Selectable(s.c_str(), s == cs)) SendSet("micSource", "\"" + js::Escape(s) + "\"");
                ImGui::EndCombo();
            }
        }
        auto mPol = js::Arr(js::Raw(stJson, "micPolars"));
        if (!mPol.empty()) {
            std::string cp = js::Raw(stJson, "micPolar");
            if (ImGui::BeginCombo("Polar Pattern", cp.empty() ? "Default" : cp.c_str())) {
                for (auto& s : mPol) if (ImGui::Selectable(s.c_str(), s == cp)) SendSet("micPolar", "\"" + js::Escape(s) + "\"");
                ImGui::EndCombo();
            }
        }
        int rateIdx = js::Int(stJson, "audioRate", 48000) < 46000 ? 0 : 1;
        static const char* rates[] = {"44.1 kHz", "48 kHz"};
        if (ImGui::Combo("Sample Rate", &rateIdx, rates, 2)) SendSet("audioRate", rateIdx == 0 ? "44100" : "48000");

        int chIdx = std::clamp(js::Int(stJson, "audioChMode"), 0, 2);
        static const char* chs[] = {"Mono", "Stereo", "Dual Mono"};
        if (ImGui::Combo("Channels", &chIdx, chs, 3)) SendSet("audioChMode", std::to_string(chIdx));

        float aGain = js::Float(stJson, "audioGain", 1.0f);
        if (ImGui::SliderFloat("iPhone Gain", &aGain, 0, 4, "%.2fx")) SendSet("audioGain", std::to_string(aGain));
        bool hpf = js::Bool(stJson, "audioHPF");
        if (ImGui::Checkbox("80 Hz High-Pass", &hpf)) SendSet("audioHPF", hpf ? "true" : "false");
        ImGui::SameLine();
        bool vi = js::Bool(stJson, "audioVoiceIso");
        if (ImGui::Checkbox("Voice Isolation", &vi)) SendSet("audioVoiceIso", vi ? "true" : "false");
        ImGui::EndDisabled();

        ImGui::SeparatorText("Live VU Meters");
        DrawVuMeter("L", g_audio.peakL.load());
        DrawVuMeter("R", g_audio.peakR.load());

        ImGui::SeparatorText("PC Live Listen & Mixer");
        bool ll = g_audio.liveListen.load();
        if (ImGui::Checkbox("Live Listen (monitor on PC)", &ll)) g_audio.liveListen.store(ll);
        ui::InfoTip("Live Listen Monitoring",
                    "Hear your iPhone microphone live in your headphones (or route to VB-Cable for Zoom/Discord/OBS!).",
                    "Use headphones to prevent speaker feedback loops.");
        if (!g_audio.outputs.empty() && ImGui::BeginCombo("Output Device", g_audio.outputs[g_audio.selectedOutput].name.c_str())) {
            for (int i = 0; i < (int)g_audio.outputs.size(); ++i) {
                if (ImGui::Selectable(g_audio.outputs[i].name.c_str(), i == g_audio.selectedOutput)) {
                    g_audio.selectedOutput = i; g_audio.RestartDevices();
                }
            }
            ImGui::EndCombo();
        }
        float mv = g_audio.monitorVol.load();
        if (ImGui::SliderFloat("Monitor Volume", &mv, 0, 2, "%.2f")) g_audio.monitorVol.store(mv);
        int bms = g_audio.bufferMs.load();
        if (ImGui::SliderInt("Listen Buffer (ms)", &bms, 10, 120)) { g_audio.bufferMs.store(bms); g_audio.RestartDevices(); }
        float pv = g_audio.phoneVol.load();
        if (ImGui::SliderFloat("Phone Volume", &pv, 0, 2, "%.2f")) g_audio.phoneVol.store(pv);
        float ng = g_audio.noiseGateDb.load();
        if (ImGui::SliderFloat("Noise Gate (dB)", &ng, -70, -20, "%.0f dB")) g_audio.noiseGateDb.store(ng);

        bool mpc = g_audio.mixPcMic.load();
        if (ImGui::Checkbox("Mix PC Microphone", &mpc)) g_audio.mixPcMic.store(mpc);
        if (mpc && !g_audio.inputs.empty() && ImGui::BeginCombo("PC Mic", g_audio.inputs[g_audio.selectedInput].name.c_str())) {
            for (int i = 0; i < (int)g_audio.inputs.size(); ++i) {
                if (ImGui::Selectable(g_audio.inputs[i].name.c_str(), i == g_audio.selectedInput)) g_audio.selectedInput = i;
            }
            ImGui::EndCombo();
        }
        bool mlp = g_audio.mixLoopback.load();
        if (ImGui::Checkbox("Mix System Audio (into recordings)", &mlp)) g_audio.mixLoopback.store(mlp);
        if (ImGui::Button("Refresh Audio Devices")) g_audio.EnumerateDevices();
        ImGui::EndTabItem();
    }

    // ===================== 4. SCENES & OVERLAYS (CAMO STUDIO) =====================
    if (ImGui::BeginTabItem("Scenes")) {
        ImGui::Checkbox("Privacy Screen Card", &g_scene.privacyCard);
        if (g_scene.privacyCard) {
            char tb[128]; strncpy_s(tb, g_scene.privacyTitle.c_str(), _TRUNCATE);
            if (ImGui::InputText("Message", tb, sizeof(tb))) g_scene.privacyTitle = tb;
            ImGui::ColorEdit3("BG Color", g_scene.privacyBg);
        }
        ImGui::Separator();
        ImGui::Checkbox("Picture-in-Picture (PC Webcam)", &g_scene.pipEnabled);
        if (g_scene.pipEnabled) {
            ImGui::SliderFloat("PIP Size", &g_scene.pipScale, 0.12f, 0.50f);
            ImGui::SliderFloat("PIP X", &g_scene.pipX, 0.0f, 0.9f);
            ImGui::SliderFloat("PIP Y", &g_scene.pipY, 0.0f, 0.9f);
        }
        ImGui::SeparatorText("Overlays (drag directly on preview!)");
        if (ImGui::Button("+ Text")) {
            OverlayItem o; o.kind = OVL_TEXT; o.label = "Text"; o.text = "Hello World"; o.y = 0.08f;
            g_scene.overlays.push_back(o);
        }
        ImGui::SameLine();
        if (ImGui::Button("+ Lower-Third")) {
            OverlayItem o; o.kind = OVL_LOWER_THIRD; o.label = "Lower-Third"; o.text = "Your Name"; o.subtext = "Creator / Host";
            g_scene.overlays.push_back(o);
        }
        ImGui::SameLine();
        if (ImGui::Button("+ Logo/Image")) {
            std::string p = PickFileDialog(L"Images (*.png;*.jpg)\0*.png;*.jpg;*.jpeg\0All\0*.*\0");
            if (!p.empty()) {
                OverlayItem o; o.kind = OVL_IMAGE; o.label = "Logo"; o.imagePath = p; o.x = 0.78f; o.y = 0.05f; o.scale = 0.7f;
                g_scene.overlays.push_back(o);
            }
        }
        int removeIdx = -1;
        for (int i = 0; i < (int)g_scene.overlays.size(); ++i) {
            auto& o = g_scene.overlays[i];
            ImGui::PushID(i);
            if (ImGui::CollapsingHeader(o.label.c_str(), ImGuiTreeNodeFlags_DefaultOpen)) {
                ImGui::Checkbox("Visible", &o.visible);
                ImGui::SameLine();
                if (ImGui::SmallButton("Delete")) removeIdx = i;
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
        if (removeIdx >= 0) g_scene.overlays.erase(g_scene.overlays.begin() + removeIdx);
        ImGui::EndTabItem();
    }

    // ===================== 5. SCOPES & GUIDES (BLACKMAGIC) =====================
    if (ImGui::BeginTabItem("Scopes")) {
        ImGui::Checkbox("RGB + Luma Histogram", &g_scopes.showHistogram);
        ImGui::Checkbox("Waveform Monitor (IRE)", &g_scopes.showWaveform);
        DrawScopesPanels(g_scopeData, g_scopes);
        ImGui::SeparatorText("Exposure & Focus Assist (preview only)");
        ImGui::Checkbox("Focus Peaking", &g_scopes.peakingEnabled);
        if (g_scopes.peakingEnabled) {
            static const char* pCols[] = {"Red", "Green", "Blue", "White"};
            ImGui::Combo("Peaking Color", &g_scopes.peakingColor, pCols, 4);
            ImGui::SliderFloat("Peaking Sensitivity", &g_scopes.peakingThresh, 12, 90);
        }
        ImGui::Checkbox("Zebra Stripes", &g_scopes.zebraEnabled);
        if (g_scopes.zebraEnabled) ImGui::SliderFloat("Zebra Threshold", &g_scopes.zebraPct, 70, 100, "%.0f%%");
        ImGui::Checkbox("False Color (IRE Map)", &g_scopes.falseColor);
        ui::InfoTip("False Color",
                    "Shows exact exposure levels: Purple=black, Blue=shadows, Green=mid gray, Pink=skin tone, Yellow=bright, Red=clipped.",
                    "Preview-only assist; never affects virtual camera or recordings.");
        ImGui::SeparatorText("Guides & Anamorphic");
        ImGui::Checkbox("Rule of Thirds Grid", &g_scopes.showGrid);
        ImGui::Checkbox("Crosshair", &g_scopes.showCrosshair);
        ImGui::Checkbox("Safe Areas (80/90%)", &g_scopes.showSafeArea);
        ImGui::Checkbox("Timecode", &g_scopes.showTimecode);
        static const char* guides[] = {"Off", "16:9", "9:16", "2.39:1", "4:3", "1:1"};
        ImGui::Combo("Frame Guide", &g_scopes.guideAspect, guides, 6);
        static const float dsVals[] = {1.0f, 1.33f, 1.5f, 1.55f, 2.0f};
        static const char* dsNames[] = {"1.0x (Off)", "1.33x", "1.5x", "1.55x", "2.0x"};
        int dsIdx = 0; for (int i = 0; i < 5; ++i) if (fabs(g_scopes.desqueeze - dsVals[i]) < 0.05f) dsIdx = i;
        if (ImGui::Combo("Anamorphic De-squeeze", &dsIdx, dsNames, 5)) g_scopes.desqueeze = dsVals[dsIdx];
        ImGui::EndTabItem();
    }

    // ===================== 6. RECORD, STREAM & CONNECT =====================
    if (ImGui::BeginTabItem("Record")) {
        ImGui::SeparatorText("Local PC Recording (MP4 H.264 + AAC)");
        if (!g_rec.recording.load()) {
            if (ImGui::Button("Start PC Recording", ImVec2(-1, 32))) g_rec.StartRecording(g_recordDir, curW, curH, 30, 18);
        } else {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.75f, 0.16f, 0.16f, 1.0f));
            if (ImGui::Button("Stop PC Recording", ImVec2(-1, 32))) g_rec.StopRecording();
            ImGui::PopStyleColor();
            ImGui::TextColored(ImVec4(1, 0.35f, 0.35f, 1), "REC %.1fs", g_rec.ElapsedSec());
        }
        if (ImGui::Button("Save PNG Snapshot", ImVec2(-1, 28))) {
            std::string p;
            if (StudioRecorder::SaveSnapshotPng(curFrame, curW, curH, g_recordDir, p)) g_rec.lastStatus = "Snapshot: " + p;
        }
        if (!g_rec.lastStatus.empty()) ImGui::TextWrapped("%s", g_rec.lastStatus.c_str());

        ImGui::SeparatorText("iPhone Local Recording (.mov / Log / DV)");
        ImGui::BeginDisabled(!linked);
        bool iRec = js::Bool(stJson, "localRec");
        if (ImGui::Button(iRec ? "Stop iPhone Record" : "Start iPhone Record", ImVec2(-1, 28))) {
            SendToPhone(iRec ? "{\"cmd\":\"record\",\"value\":false}" : "{\"cmd\":\"record\",\"value\":true}");
        }
        ImGui::EndDisabled();
        std::string iNote = js::Raw(stJson, "localRecNote");
        if (!iNote.empty()) ImGui::TextDisabled("%s", iNote.c_str());

        ImGui::SeparatorText("RTMP Live Stream (via ffmpeg on PATH)");
        ImGui::InputText("RTMP URL", g_rtmpUrl, sizeof(g_rtmpUrl));
        ImGui::InputText("Stream Key", g_rtmpKey, sizeof(g_rtmpKey), ImGuiInputTextFlags_Password);
        if (!g_rec.rtmpActive.load()) {
            if (ImGui::Button("Go Live (RTMP)", ImVec2(-1, 28))) g_rec.StartRtmp(g_rtmpUrl, g_rtmpKey, curW, curH, 30, 4500);
        } else {
            if (ImGui::Button("Stop RTMP", ImVec2(-1, 28))) g_rec.StopRtmp();
        }

        ImGui::SeparatorText("Manual Wi-Fi Connection & Log");
        ImGui::InputText("Phone IP", g_ipBuf, sizeof(g_ipBuf));
        if (ImGui::Button("Connect Wi-Fi IP")) {
            std::string ip = g_ipBuf;
            while (!ip.empty() && isspace((unsigned char)ip.front())) ip.erase(ip.begin());
            while (!ip.empty() && isspace((unsigned char)ip.back())) ip.pop_back();
            std::lock_guard<std::mutex> lk(g_mutex);
            g_wifiHost = ip; g_wifiRequested = !ip.empty();
        }
        ImGui::BeginChild("LogBox", ImVec2(-1, 140), true);
        {
            std::lock_guard<std::mutex> lk(g_mutex);
            for (const auto& l : g_log) ImGui::TextUnformatted(l.c_str());
        }
        ImGui::EndChild();
        ImGui::EndTabItem();
    }

    // ===================== 7. PRESETS =====================
    if (ImGui::BeginTabItem("Presets")) {
        ImGui::SeparatorText("Factory Studio Presets");
        auto applyBatch = [](const std::vector<std::pair<const char*, const char*>>& kvs) {
            for (auto& kv : kvs) SendSet(kv.first, kv.second);
        };
        if (ImGui::Button("Lowest Latency Call", ImVec2(-1, 26)))
            applyBatch({{"lowestLatency","true"},{"colorProfile","\"srgb\""},{"stab","0"},{"crop","0"},{"cinematic","false"},{"retouch","false"}});
        if (ImGui::Button("Cinematic f/2.0 Look", ImVec2(-1, 26)))
            applyBatch({{"lowestLatency","false"},{"cinematic","true"},{"aperture","2.0"},{"colorProfile","\"srgb\""},{"rawPass","false"}});
        if (ImGui::Button("Apple Log 2 Raw (Resolve)", ImVec2(-1, 26)))
            applyBatch({{"lowestLatency","false"},{"cinematic","false"},{"colorProfile","\"log2\""},{"rawPass","true"},{"codec","\"HEVC\""}});
        if (ImGui::Button("Portrait Retouch Studio", ImVec2(-1, 26)))
            applyBatch({{"lowestLatency","false"},{"rawPass","false"},{"retouch","true"},{"retouchSmooth","0.45"},{"retouchTexture","0.7"},{"retouchEye","0.35"}});
        if (ImGui::Button("9:16 Vertical Creator", ImVec2(-1, 26)))
            applyBatch({{"lens","\"Front\""},{"crop","1"},{"angle","0"},{"cinematic","false"}});
        if (ImGui::Button("Reset All Defaults", ImVec2(-1, 28))) SendToPhone("{\"cmd\":\"reset\"}");

        ImGui::SeparatorText("Saved User Presets");
        ImGui::InputText("Preset Name", g_presetName, sizeof(g_presetName));
        if (ImGui::Button("Save Current State as Preset", ImVec2(-1, 26)) && linked) {
            g_presets.push_back({ g_presetName, stJson });
            SaveUserPresets(g_presets);
        }
        int delP = -1;
        for (int i = 0; i < (int)g_presets.size(); ++i) {
            ImGui::PushID(i);
            if (ImGui::Button(g_presets[i].name.c_str(), ImVec2(-60, 24)) && linked) {
                const auto& j = g_presets[i].json;
                for (const char* k : {"colorProfile","rawPass","lens","cinematic","crop","angle","mirror","stab","zoom","ev","retouch","retouchSmooth","retouchTexture","bright","contrast","sat","sharp"}) {
                    std::string v = js::Raw(j, k);
                    if (v.empty()) continue;
                    bool isStr = (std::string(k) == "colorProfile" || std::string(k) == "lens");
                    SendSet(k, isStr ? ("\"" + v + "\"") : v);
                }
            }
            ImGui::SameLine();
            if (ImGui::SmallButton("Del")) delP = i;
            ImGui::PopID();
        }
        if (delP >= 0) { g_presets.erase(g_presets.begin() + delP); SaveUserPresets(g_presets); }
        ImGui::EndTabItem();
    }

    ImGui::EndTabBar();
}

}  // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    WSADATA wsa; WSAStartup(MAKEWORD(2, 2), &wsa);
    MFStartup(MF_VERSION);

    wchar_t docs[MAX_PATH] = {};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_MYVIDEO, nullptr, 0, docs)))
        g_recordDir = js::WideToUtf8(std::wstring(docs) + L"\\CloudeCam");
    else
        g_recordDir = "CloudeCam_Recordings";
    g_presets = LoadUserPresets();

    const bool softcamShipped = GetFileAttributesW((ExeDir() + L"\\softcam.dll").c_str()) != INVALID_FILE_ATTRIBUTES;
    if ((!IsRegistered() || (softcamShipped && !SoftcamOut::Installed())) && !InstallCameraDriver()) {
        MessageBoxW(nullptr, L"Could not register Cloude Camera (admin approval is required once).", L"CloudeCam Studio", MB_ICONWARNING);
    }

    WNDCLASSEXW wc{ sizeof(wc), CS_CLASSDC, WndProc, 0, 0, inst, nullptr, LoadCursor(nullptr, IDC_ARROW), nullptr, nullptr, L"CloudeCamStudio", nullptr };
    RegisterClassExW(&wc);
    g_hwnd = CreateWindowW(wc.lpszClassName, L"CloudeCam Studio — iPhone Pro Camera",
                           WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 1460, 880, nullptr, nullptr, inst, nullptr);
    BOOL dark = TRUE;
    DwmSetWindowAttribute(g_hwnd, 20, &dark, sizeof(dark));
    DwmSetWindowAttribute(g_hwnd, 19, &dark, sizeof(dark));
    COLORREF cap = RGB(15, 15, 20), capTxt = RGB(242, 242, 246);
    DwmSetWindowAttribute(g_hwnd, 35, &cap, sizeof(cap));
    DwmSetWindowAttribute(g_hwnd, 36, &capTxt, sizeof(capTxt));

    if (!InitD3D(g_hwnd)) return 1;
    ShowWindow(g_hwnd, show); UpdateWindow(g_hwnd);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ApplyCamoStudioTheme();
    ImGui_ImplWin32_Init(g_hwnd);
    ImGui_ImplDX11_Init(g_d3d.Get(), g_ctx.Get());

    g_bridge.Start();
    if (SoftcamOut::Installed()) g_softcam.Start(&g_bridge);
    if (!StartVirtualCamera()) SetStatus(L"Virtual camera failed to start (needs Windows 11 + registered DLL)");
    g_webcam.Enumerate();
    g_audio.onMixedAudio = [](const int16_t* st, size_t frames) { g_rec.PushAudioPCM16(st, frames); };
    g_audio.Start();
    std::thread net(NetworkThread);

    std::vector<uint32_t> framePx, assistPx, pipPx;
    int fw = 0, fh = 0, pipW = 0, pipH = 0;
    auto tStats = std::chrono::steady_clock::now();
    uint64_t p0 = 0, b0 = 0, d0 = 0, s0 = 0;
    int scopeTick = 0;

    MSG msg{};
    while (msg.message != WM_QUIT) {
        while (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg); DispatchMessage(&msg);
            if (msg.message == WM_QUIT) break;
        }
        if (msg.message == WM_QUIT) break;

        // Telemetry @ 1Hz
        auto now = std::chrono::steady_clock::now();
        double dt = std::chrono::duration<double>(now - tStats).count();
        if (dt >= 1.0) {
            uint64_t p = g_rxPackets, b = g_rxBytes, d = g_decoded, s = g_bridge.Sent();
            uint64_t dn = g_decodeN.exchange(0), du = g_decodeUs.exchange(0);
            g_rxFps = (p - p0) / dt; g_rxMbps = (b - b0) * 8.0 / dt / 1e6;
            g_decFps = (d - d0) / dt; g_decMs = dn ? (du / 1000.0 / dn) : 0.0;
            g_vcamFps = (s - s0) / dt;
            p0 = p; b0 = b; d0 = d; s0 = s; tStats = now;
        }

        std::string stJson, statusUtf8;
        { std::lock_guard<std::mutex> lk(g_mutex); stJson = g_stateJson; statusUtf8 = js::WideToUtf8(g_statusText); }
        bool linked = g_linked.load();

        // Pull video frame (phone -> or PC webcam fallback)
        bool gotFrame = false;
        if (linked && g_bridge.GetPreview(framePx, fw, fh)) {
            gotFrame = true;
        } else if (g_useWebcamFallback && g_webcam.selected > 0 && g_webcam.GetFrame(framePx, fw, fh)) {
            gotFrame = true;
        }
        if (gotFrame) {
            if (g_scene.pipEnabled && g_webcam.selected > 0) g_webcam.GetFrame(pipPx, pipW, pipH);
            bool composed = g_scene.NeedsCompose();
            if (composed) {
                g_scene.Apply(framePx, fw, fh, pipPx.empty() ? nullptr : pipPx.data(), pipW, pipH);
                // Push composed scene to virtual camera when overlays/privacy/PC-grade/fallback are active
                g_bridge.PushBGRA(framePx.data(), (uint32_t)fw, (uint32_t)fh,
                                  std::chrono::duration_cast<std::chrono::microseconds>(now - g_appStart).count());
            }
            if (g_rec.recording.load() || g_rec.rtmpActive.load()) g_rec.PushVideoBGRA(framePx.data(), fw, fh);
            if ((g_scopes.showHistogram || g_scopes.showWaveform) && (++scopeTick % 3 == 0)) {
                g_scopeData.Compute(framePx.data(), fw, fh);
            }
            if (g_scopes.falseColor || g_scopes.zebraEnabled || g_scopes.peakingEnabled) {
                assistPx.resize((size_t)fw * fh);
                ApplyPreviewAssist(framePx.data(), assistPx.data(), fw, fh, g_scopes);
                UploadPreviewTexture(assistPx.data(), fw, fh);
            } else {
                UploadPreviewTexture(framePx.data(), fw, fh);
            }
        }

        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();

        ImGuiViewport* vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(vp->Pos);
        ImGui::SetNextWindowSize(vp->Size);
        ImGui::Begin("Root", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoSavedSettings);

        // ---- TOP STUDIO BAR ----
        ImGui::BeginChild("TopBar", ImVec2(0, 46), true);
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(ImVec4(1, 1, 1, 1), "CloudeCam Studio");
        ImGui::SameLine(0, 14);
        ImGui::TextColored(linked ? ImVec4(0.35f, 0.90f, 0.50f, 1) : ImVec4(0.98f, 0.65f, 0.25f, 1),
                           linked ? "● LIVE" : "● SEARCHING");
        ImGui::SameLine(0, 12);
        ImGui::TextDisabled("%.0f fps | %.1f Mbps | %.1f ms | vCam %.0f fps", g_rxFps, g_rxMbps, g_decMs, g_vcamFps);
        ImGui::SameLine(std::max(10.0f, ImGui::GetContentRegionAvail().x - 210.0f));
        if (ImGui::Button("Snap")) {
            std::string p;
            if (StudioRecorder::SaveSnapshotPng(framePx, fw, fh, g_recordDir, p)) g_rec.lastStatus = "Snapshot: " + p;
        }
        ImGui::SameLine();
        bool isRec = g_rec.recording.load();
        if (isRec) ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.80f, 0.15f, 0.15f, 1));
        if (ImGui::Button(isRec ? "STOP" : "REC")) {
            if (isRec) g_rec.StopRecording(); else g_rec.StartRecording(g_recordDir, fw & ~1, fh & ~1, 30, 18);
        }
        if (isRec) ImGui::PopStyleColor();
        ImGui::SameLine();
        if (ImGui::Button("Privacy")) g_scene.privacyCard = !g_scene.privacyCard;
        ImGui::EndChild();

        // ---- MAIN SPLIT: PREVIEW CANVAS | INSPECTOR ----
        const float inspW = 400.0f;
        float availW = ImGui::GetContentRegionAvail().x;
        float availH = ImGui::GetContentRegionAvail().y - 36.0f;

        ImGui::BeginChild("CanvasPane", ImVec2(availW - inspW - 8, availH), true, ImGuiWindowFlags_NoScrollbar);
        ImVec2 cPos = ImGui::GetCursorScreenPos();
        ImVec2 cSz = ImGui::GetContentRegionAvail();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(cPos, ImVec2(cPos.x + cSz.x, cPos.y + cSz.y), IM_COL32(6, 6, 8, 255));
        if (g_pvSrv && g_pvTexW > 0 && g_pvTexH > 0) {
            float dispW = g_pvTexW * g_scopes.desqueeze;
            float dispH = (float)g_pvTexH;
            float sc = std::min(cSz.x / dispW, cSz.y / dispH);
            float dw = dispW * sc, dh = dispH * sc;
            ImVec2 p0(cPos.x + (cSz.x - dw) * 0.5f, cPos.y + (cSz.y - dh) * 0.5f);
            ImVec2 p1(p0.x + dw, p0.y + dh);
            dl->AddImage((ImTextureID)(uintptr_t)g_pvSrv.Get(), p0, p1);
            double elapsed = std::chrono::duration<double>(now - g_appStart).count();
            DrawGuidesOverPreview(dl, p0, p1, g_scopes, elapsed);

            // Mouse interactions: drag overlay/PIP or click-to-focus!
            ImGui::SetCursorScreenPos(p0);
            ImGui::InvisibleButton("PreviewHit", ImVec2(dw, dh));
            ImVec2 mp = ImGui::GetIO().MousePos;
            float nx = (mp.x - p0.x) / std::max(1.0f, dw);
            float ny = (mp.y - p0.y) / std::max(1.0f, dh);
            if (ImGui::IsItemActivated()) {
                g_dragOverlayIdx = -1; g_draggingPip = false;
                for (int i = (int)g_scene.overlays.size() - 1; i >= 0; --i) {
                    auto& o = g_scene.overlays[i];
                    if (!o.visible || o.cw <= 0) continue;
                    float ow = (float)o.cw / std::max(1, g_pvTexW), oh = (float)o.ch / std::max(1, g_pvTexH);
                    if (nx >= o.x && nx <= o.x + ow && ny >= o.y && ny <= o.y + oh) {
                        g_dragOverlayIdx = i; g_dragOffset = ImVec2(nx - o.x, ny - o.y); break;
                    }
                }
                if (g_dragOverlayIdx < 0 && g_scene.pipEnabled && nx >= g_scene.pipX && nx <= g_scene.pipX + g_scene.pipScale && ny >= g_scene.pipY) {
                    g_draggingPip = true; g_dragOffset = ImVec2(nx - g_scene.pipX, ny - g_scene.pipY);
                }
                if (g_dragOverlayIdx < 0 && !g_draggingPip && linked) {
                    float x = nx, y = ny;
                    if (js::Bool(stJson, "mirror")) x = 1.0f - x;
                    // Use effAngle from phone's RotationCoordinator so tap-to-focus always matches!
                    int ang = js::Int(stJson, "effAngle", 0) & 3;
                    float u = x, v = y;
                    if (ang == 1) { x = v; y = 1.0f - u; }
                    else if (ang == 2) { x = 1.0f - u; y = 1.0f - v; }
                    else if (ang == 3) { x = 1.0f - v; y = u; }
                    char b[128]; snprintf(b, sizeof(b), "{\"cmd\":\"focus\",\"x\":%.4f,\"y\":%.4f}", x, y);
                    SendToPhone(b);
                }
            }
            if (ImGui::IsMouseDragging(0)) {
                if (g_dragOverlayIdx >= 0 && g_dragOverlayIdx < (int)g_scene.overlays.size()) {
                    auto& o = g_scene.overlays[g_dragOverlayIdx];
                    o.x = std::clamp(nx - g_dragOffset.x, 0.0f, 0.95f);
                    o.y = std::clamp(ny - g_dragOffset.y, 0.0f, 0.95f);
                } else if (g_draggingPip) {
                    g_scene.pipX = std::clamp(nx - g_dragOffset.x, 0.0f, 0.90f);
                    g_scene.pipY = std::clamp(ny - g_dragOffset.y, 0.0f, 0.90f);
                }
            }
            if (ImGui::IsMouseReleased(0)) { g_dragOverlayIdx = -1; g_draggingPip = false; }
        } else {
            const char* waitMsg = "Open CloudeCam on your iPhone (USB or same Wi-Fi), or pick a PC webcam fallback";
            ImVec2 ts = ImGui::CalcTextSize(waitMsg);
            dl->AddText(ImVec2(cPos.x + (cSz.x - ts.x) * 0.5f, cPos.y + (cSz.y - ts.y) * 0.5f), IM_COL32(160, 160, 178, 255), waitMsg);
        }
        ImGui::EndChild();

        ImGui::SameLine();
        ImGui::BeginChild("InspectorPane", ImVec2(inspW, availH), true);
        DrawInspector(stJson, linked, framePx, fw, fh);
        ImGui::EndChild();

        // ---- BOTTOM STATUS BAR ----
        ImGui::BeginChild("BottomBar", ImVec2(0, 28), true, ImGuiWindowFlags_NoScrollbar);
        std::string note = js::Raw(stJson, "note");
        ImGui::TextDisabled("%s   %s", statusUtf8.c_str(), note.empty() ? "" : ("|  " + note).c_str());
        ImGui::EndChild();

        ImGui::End();
        ImGui::Render();

        const float clearCol[4] = {0.06f, 0.06f, 0.08f, 1.0f};
        g_ctx->OMSetRenderTargets(1, g_rtv.GetAddressOf(), nullptr);
        g_ctx->ClearRenderTargetView(g_rtv.Get(), clearCol);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        g_swap->Present(1, 0);
    }

    g_run = false;
    g_rec.StopRecording(); g_rec.StopRtmp();
    g_webcam.Stop();
    g_audio.Stop();
    if (g_vcam) { g_vcam->Remove(); g_vcam.Reset(); }
    g_softcam.Stop();
    g_bridge.Stop();
    if (net.joinable()) net.join();

    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    g_pvSrv.Reset(); g_pvTex.Reset(); g_rtv.Reset(); g_swap.Reset(); g_ctx.Reset(); g_d3d.Reset();
    return 0;
}
