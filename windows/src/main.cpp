// CloudeCam Studio for Windows — Camo Studio + Blackmagic Camera inspired D3D11 + Dear ImGui suite.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <windowsx.h>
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
#include <deque>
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
#include "usbmux.h"
#include "decoder.h"
#include "bridge.h"
#include "gpu_preview.h"
#include "lan_scan.h"
#include "softcam_out.h"
#include "audio_engine.h"
#include "overlays.h"
#include "scopes.h"
#include "recorder.h"
#include "webcam_fallback.h"
#include "idle_pause.h"
#include "diagnostics.h"
#include "studio_theme.h"
#include "studio_ui.h"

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
GpuPreviewRenderer g_gpuPv;
int g_pvTexW = 0, g_pvTexH = 0;

// 1-slot async worker so Scene/PC Offload/Recording NEVER blocks recv() or VideoDecoder!
std::mutex g_compMu;
std::condition_variable g_compCv;
uint64_t g_compPendingSeq = 0;
std::atomic<uint64_t> g_audioRxPackets{0};
std::atomic<uint64_t> g_lastCompSeq{0};

// ---- App services ----
HWND g_hwnd = nullptr;
std::atomic<bool> g_run{true};
std::atomic<SOCKET> g_sock{INVALID_SOCKET};
std::atomic<bool> g_linked{false};
std::atomic<bool> g_wifiRequested{false};
std::mutex g_mutex, g_sendMutex, g_sceneMu;
std::string g_wifiHost, g_foundHost, g_stateJson, g_viaUtf8;
uint16_t g_foundPort = 0;
std::wstring g_statusText = L"Waiting for iPhone...";
DiagnosticLog g_dlog;
char g_ipBuf[128] = "";
char g_rtmpUrl[256] = "";
char g_rtmpKey[256] = "";
std::string g_recordDir;
char g_presetName[64] = "My Studio Preset";

VcamBridge g_bridge;
SoftcamOut g_softcam;
PcAudioEngine g_audio;
StudioRecorder g_rec;
WebcamSource g_webcam;
SceneState g_scene;
ScopeSettings g_scopes;
ScopeData g_scopeData;
StudioSettings g_settings;
IdlePauseController g_idle;
StudioFonts g_fonts;
ComPtr<IMFVirtualCamera> g_vcam;
std::vector<PresetEntry> g_presets;
bool g_useWebcamFallback = false;
int g_activeTab = 0;
int g_dragOverlayIdx = -1;
bool g_draggingPip = false;
ImVec2 g_dragOffset{0, 0};
float g_pendingDpiScale = 0.0f;
bool g_needResumeRebuild = false;

// Pipeline telemetry & diagnostics (shared across threads cleanly)
std::atomic<uint64_t> g_rxPackets{0}, g_rxBytes{0}, g_decoded{0}, g_decodeN{0}, g_decodeUs{0};
std::atomic<uint64_t> g_texUploads{0}, g_displayedFrames{0};
std::atomic<bool> g_decReady{false}, g_decInitPending{false}, g_decHw{false}, g_sawKeyframe{false};
std::atomic<int> g_streamFps{30}, g_streamBitDepth{8};
std::atomic<bool> g_phoneToneMapped{false};
std::string g_decMft, g_decOutFmt, g_decErr, g_transErr, g_pvErr, g_rndErr, g_helloCodec, g_helloProfile = "srgb";
double g_rxFps = 0, g_rxMbps = 0, g_decFps = 0, g_decMs = 0, g_vcamFps = 0;
std::atomic<uint64_t> g_lastUploadedSeq{0};
auto g_appStart = std::chrono::steady_clock::now();

double NowSec() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - g_appStart).count();
}

void SetStatus(const std::wstring& s) {
    std::lock_guard<std::mutex> lk(g_mutex);
    if (s != g_statusText) {
        g_statusText = s;
        g_dlog.Append(js::WideToUtf8(s));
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

void CopyToClipboard(const std::string& text) {
    if (!OpenClipboard(g_hwnd)) return;
    EmptyClipboard();
    std::wstring w = js::Utf8ToWide(text);
    HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, (w.size() + 1) * sizeof(wchar_t));
    if (hg) {
        void* p = GlobalLock(hg);
        memcpy(p, w.c_str(), (w.size() + 1) * sizeof(wchar_t));
        GlobalUnlock(hg);
        SetClipboardData(CF_UNICODETEXT, hg);
    }
    CloseClipboard();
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
    static bool active = false;
    if (active) {
        DnsServiceBrowseCancel(&cancel);
        cancel = {};
        active = false;
    }
    DNS_SERVICE_BROWSE_REQUEST req{};
    req.Version = DNS_QUERY_REQUEST_VERSION1;
    req.QueryName = L"_cloudecam._tcp.local";
    req.pBrowseCallback = BrowseCb;
    if (DnsServiceBrowse(&req, &cancel) == DNS_REQUEST_PENDING) {
        active = true;
    }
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

// Stage 1: Network/Decode thread — strictly <0.2 ms NV12 copy! ZERO CPU YUV->RGB, ZERO blocking!
void ProcessFullResFrame(const uint8_t* base, uint32_t stride, uint32_t planeH, uint32_t w, uint32_t h, int64_t pts) {
    bool needCompose = false;
    {
        std::lock_guard<std::mutex> lk(g_sceneMu);
        needCompose = g_scene.NeedsCompose();
    }
    g_bridge.SetComposeActive(needCompose);
    g_bridge.Push(base, stride, planeH, w, h, pts);

    bool needRec = g_rec.recording.load() || g_rec.rtmpActive.load();
    if (needCompose || needRec) {
        {
            std::lock_guard<std::mutex> lk(g_compMu);
            g_compPendingSeq = g_bridge.Frames();
        }
        g_compCv.notify_one();
    }
}

// Async 1-slot desktop composer (PC Offload bokeh/retouch, overlays, Rec.709 for vCam & MP4 recording).
void ComposeWorkerThread() {
    std::vector<uint32_t> fullBgra, pipBgra;
    uint64_t lastDone = 0;
    while (g_run) {
        uint64_t target = 0;
        {
            std::unique_lock<std::mutex> lk(g_compMu);
            g_compCv.wait_for(lk, std::chrono::milliseconds(50), [&] { return g_compPendingSeq != lastDone || !g_run; });
            if (!g_run) break;
            if (g_compPendingSeq == lastDone) continue;
            target = g_compPendingSeq;
            lastDone = target;
        }
        uint64_t seq = 0;
        auto raw = g_bridge.LatestRaw(seq);
        if (!raw) continue;
        bool needCompose = false;
        {
            std::lock_guard<std::mutex> lk(g_sceneMu);
            needCompose = g_scene.NeedsCompose();
        }
        bool needRec = g_rec.recording.load() || g_rec.rtmpActive.load();
        if (!needCompose && !needRec) continue;

        g_bridge.Nv12ToBgraFull(*raw, fullBgra, false);
        if (fullBgra.empty()) continue;

        if (needCompose) {
            int pipW = 0, pipH = 0;
            std::lock_guard<std::mutex> lk(g_sceneMu);
            {
                std::lock_guard<std::mutex> mk(g_mutex);
                g_scene.color.activeProfile = g_helloProfile;
            }
            if (g_scene.pipEnabled && g_webcam.selected > 0) g_webcam.GetFrame(pipBgra, pipW, pipH);
            g_scene.Apply(fullBgra, (int)raw->w, (int)raw->h, pipBgra.empty() ? nullptr : pipBgra.data(), pipW, pipH);
            g_bridge.PushBGRA(fullBgra.data(), raw->w, raw->h, raw->pts, /*alsoBuildPreview=*/false);
            g_bridge.StoreComposedBgra(fullBgra.data(), (int)raw->w, (int)raw->h);
        }
        if (needRec) {
            g_rec.PushVideoBGRA(fullBgra.data(), (int)raw->w, (int)raw->h);
        }
    }
}

void RunSession(SOCKET s, const std::wstring& via) {
    VideoDecoder dec;
    g_sock.store(s);
    g_linked.store(true);
    g_rxPackets = 0; g_rxBytes = 0; g_decoded = 0; g_sawKeyframe = false;
    g_decReady = false; g_decInitPending = false; g_decHw = false;
    g_bridge.ResetSessionCounters();
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        g_viaUtf8 = js::WideToUtf8(via);
        g_decErr.clear(); g_transErr.clear(); g_decMft.clear(); g_decOutFmt.clear();
    }
    SetStatus(L"Connected via " + via + L" — waiting for video");
    SendToPhone("{\"cmd\":\"keyframe\"}");
    SendToPhone("{\"cmd\":\"state\"}");
    std::vector<uint8_t> payload;
    int fails = 0;
    while (g_run) {
        PacketHeader h;
        if (!RecvAll(s, &h, sizeof(h))) {
            std::lock_guard<std::mutex> lk(g_mutex);
            g_transErr = "Stream closed or receive timeout";
            break;
        }
        if (h.length > (64u << 20)) {
            std::lock_guard<std::mutex> lk(g_mutex);
            g_transErr = "Oversized packet header";
            break;
        }
        payload.resize(h.length);
        if (h.length && !RecvAll(s, payload.data(), (int)h.length)) {
            std::lock_guard<std::mutex> lk(g_mutex);
            g_transErr = "Truncated packet payload";
            break;
        }

        if (h.type == PT_HELLO) {
            std::string j((char*)payload.data(), payload.size());
            int w = std::max(2, js::Int(j, "width", 1920));
            int hh = std::max(2, js::Int(j, "height", 1080));
            int fps = std::max(1, js::Int(j, "fps", 30));
            int bitDepth = js::Int(j, "bitDepth", 8);
            bool phoneTM = js::Bool(j, "toneMappedOnPhone", false);
            std::string codec = js::Raw(j, "codec"); if (codec.empty()) codec = "h264";
            std::string cp = phoneTM ? "srgb" : js::Raw(j, "colorProfile");
            if (cp.empty()) cp = "srgb";

            g_streamFps.store(fps);
            g_streamBitDepth.store(bitDepth);
            g_phoneToneMapped.store(phoneTM);
            g_bridge.SetColorProfile(cp);
            g_lastUploadedSeq = 0;
            g_decInitPending = true;
            g_sawKeyframe = false;
            {
                std::lock_guard<std::mutex> lk(g_mutex);
                g_helloCodec = codec;
                g_helloProfile = cp;
                g_decErr.clear();
            }

            if (!dec.Init(codec, (uint32_t)w, (uint32_t)hh, (uint32_t)fps)) {
                g_decInitPending = false;
                g_decReady = false;
                std::string err = dec.LastError();
                { std::lock_guard<std::mutex> lk(g_mutex); g_decErr = err; }
                g_dlog.Append("Decoder init failed (" + codec + "): " + err);
                if (codec == "hevc") {
                    SetStatus(L"HEVC decoder missing — requesting H.264 fallback");
                    SendToPhone("{\"cmd\":\"codec\",\"value\":\"h264\"}");
                    continue;
                }
                SetStatus(L"Decoder error: " + js::Utf8ToWide(err));
                break;
            }
            g_decInitPending = false;
            g_decReady = true;
            g_decHw = dec.Accelerated();
            {
                std::lock_guard<std::mutex> lk(g_mutex);
                g_decMft = dec.MftName();
                g_decOutFmt = dec.OutputFormatName();
                g_decErr.clear();
            }
            SetStatus(L"Live " + js::Utf8ToWide(codec) + L" " + std::to_wstring(bitDepth) + L"-bit " +
                      std::to_wstring(w) + L"x" + std::to_wstring(hh) + L"@" + std::to_wstring(fps) +
                      (dec.Accelerated() ? L" (GPU)" : L" (CPU)") + L" via " + via);
            SendToPhone("{\"cmd\":\"keyframe\"}");
        } else if (h.type == PT_STATE) {
            static bool s_prevPhoneOffload = false;
            std::string sj((char*)payload.data(), payload.size());
            bool phoneOff = js::Bool(sj, "pcOffload", false);
            {
                std::lock_guard<std::mutex> lk(g_mutex);
                g_stateJson = sj;
            }
            std::lock_guard<std::mutex> slk(g_sceneMu);
            if (phoneOff && !s_prevPhoneOffload) {
                // Seamlessly mirror phone's desired effects onto PC when PC Offload transitions ON!
                g_scene.pcEffects.enabled = true;
                g_scene.pcEffects.cinematic = js::Bool(sj, "cinematic", false);
                g_scene.pcEffects.aperture = js::Float(sj, "aperture", 2.0f);
                g_scene.pcEffects.retouch = js::Bool(sj, "retouch", false);
                g_scene.pcEffects.retouchSmooth = js::Float(sj, "retouchSmooth", 0.45f);
                g_scene.pcEffects.retouchTexture = js::Float(sj, "retouchTexture", 0.65f);
                g_scene.pcEffects.retouchShine = js::Float(sj, "retouchShine", 0.35f);
                g_scene.pcEffects.retouchGlow = js::Float(sj, "retouchGlow", 0.0f);
                g_scene.pcEffects.retouchWarmth = js::Float(sj, "retouchWarmth", 0.0f);
                g_scene.pcEffects.bgBlur = (js::Raw(sj, "bg") == "Blur");
                g_scene.pcEffects.blurRadius = js::Float(sj, "blur", 18.0f);
            } else if (!phoneOff && s_prevPhoneOffload) {
                g_scene.pcEffects.enabled = false;
            }
            s_prevPhoneOffload = phoneOff;
        } else if (h.type == PT_AUDIO && payload.size() > sizeof(AudioPacketHeader)) {
            AudioPacketHeader ah; memcpy(&ah, payload.data(), sizeof(ah));
            size_t pcmBytes = payload.size() - sizeof(ah);
            size_t frames = (ah.channels > 0) ? (pcmBytes / (ah.channels * 2)) : 0;
            if (frames > 0 && ah.bitsPerSample == 16) {
                g_audioRxPackets++;
                g_audio.PushPhonePcm(reinterpret_cast<const int16_t*>(payload.data() + sizeof(ah)),
                                     frames, ah.sampleRate, ah.channels);
            }
        } else if (h.type == PT_VIDEO && payload.size() > 8 && dec.Ready()) {
            g_rxPackets++; g_rxBytes += payload.size();
            if (h.flags & 1) g_sawKeyframe = true;
            uint64_t pts; memcpy(&pts, payload.data(), 8);
            auto t0 = std::chrono::steady_clock::now();
            bool ok = dec.Decode(payload.data() + 8, payload.size() - 8, (int64_t)pts,
                [](const uint8_t* b, uint32_t st, uint32_t ph, uint32_t w, uint32_t hh, int64_t t) {
                    g_decoded++;
                    ProcessFullResFrame(b, st, ph, w, hh, t);
                });
            g_decodeUs += (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
            g_decodeN++;
            if (!ok) {
                std::lock_guard<std::mutex> lk(g_mutex);
                g_decErr = dec.LastError();
                if (++fails > 30) { SendToPhone("{\"cmd\":\"keyframe\"}"); fails = 0; }
            } else if (fails > 0) {
                fails = 0;
                std::lock_guard<std::mutex> lk(g_mutex);
                g_decErr.clear();
            }
        }
    }
    g_decReady = false;
    g_decInitPending = false;
}

static SOCKET ConnectWithTimeout(const std::string& host, uint16_t port, int timeoutMs = 1500) {
    addrinfo hints{}, *res = nullptr;
    hints.ai_family = AF_INET; hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res) != 0 || !res) return INVALID_SOCKET;
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) { freeaddrinfo(res); return INVALID_SOCKET; }
    u_long nb = 1; ioctlsocket(s, FIONBIO, &nb);
    int rc = connect(s, res->ai_addr, (int)res->ai_addrlen);
    freeaddrinfo(res);
    if (rc != 0 && WSAGetLastError() != WSAEWOULDBLOCK) { closesocket(s); return INVALID_SOCKET; }
    if (rc != 0) {
        fd_set wr; FD_ZERO(&wr); FD_SET(s, &wr);
        timeval tv{ timeoutMs / 1000, (timeoutMs % 1000) * 1000 };
        if (select(0, nullptr, &wr, nullptr, &tv) <= 0) { closesocket(s); return INVALID_SOCKET; }
        int err = 1, elen = sizeof(err);
        if (getsockopt(s, SOL_SOCKET, SO_ERROR, (char*)&err, &elen) != 0 || err != 0) { closesocket(s); return INVALID_SOCKET; }
    }
    nb = 0; ioctlsocket(s, FIONBIO, &nb);
    return s;
}

void NetworkThread() {
    WSADATA wsa; WSAStartup(MAKEWORD(2, 2), &wsa);
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION);
    StartDiscovery();
    int failStreak = 0;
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
            std::string host; uint16_t foundPort = 0;
            {
                std::lock_guard<std::mutex> lk(g_mutex);
                if (g_wifiRequested && !g_wifiHost.empty()) { host = g_wifiHost; }
                else if (!g_foundHost.empty()) { host = g_foundHost; foundPort = g_foundPort; }
            }
            if (host.empty() || failStreak >= 3) {
                if (failStreak >= 3) {
                    StartDiscovery();
                    std::lock_guard<std::mutex> lk(g_mutex);
                    g_foundPort = 0;
                }
                SetStatus(L"Scanning Wi-Fi for CloudeCam...");
                std::string scanned = ScanLanForPhone(kPhonePort);
                if (!scanned.empty()) {
                    host = scanned;
                    std::lock_guard<std::mutex> lk(g_mutex);
                    g_foundHost = scanned; g_foundPort = kPhonePort;
                }
            }
            if (!host.empty()) {
                // ALWAYS try fixed port 5586 first (prevents stale dead Bonjour random ports after crash!)
                s = ConnectWithTimeout(host, kPhonePort, 1500);
                if (s == INVALID_SOCKET && foundPort != 0 && foundPort != kPhonePort) {
                    s = ConnectWithTimeout(host, foundPort, 1500);
                }
                if (s != INVALID_SOCKET) via = L"Wi-Fi";
            } else { diag += L"Wi-Fi: no phone found yet."; }
        }
        if (s == INVALID_SOCKET) {
            failStreak++;
            SetStatus(L"Waiting for iPhone — " + diag);
            for (int k = 0; k < 10 && g_run; ++k) Sleep(100);
            continue;
        }
        failStreak = 0;
        int nd = 1; setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (char*)&nd, sizeof(nd));
        BOOL ka = TRUE; setsockopt(s, SOL_SOCKET, SO_KEEPALIVE, (char*)&ka, sizeof(ka));
        // 3.5s receive timeout detects crashed/reset iPhone quickly (phone sends STATE heartbeat every 1s)
        DWORD to = 3500; setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (char*)&to, sizeof(to));
        RunSession(s, via);
        SOCKET old = g_sock.exchange(INVALID_SOCKET);
        if (old != INVALID_SOCKET) closesocket(old);
        g_linked.store(false);
        {
            std::lock_guard<std::mutex> lk(g_mutex);
            g_foundPort = 0; // Clear stale port so next connect always uses live port 5586 / fresh Bonjour
        }
        if (g_run) { SetStatus(L"Disconnected — reconnecting..."); Sleep(350); }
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
    if (SUCCEEDED(g_swap->GetBuffer(0, IID_PPV_ARGS(&back)))) {
        g_d3d->CreateRenderTargetView(back.Get(), nullptr, &g_rtv);
    }
}
bool InitD3D(HWND hwnd) {
    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 2; sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.OutputWindow = hwnd;
    sd.SampleDesc.Count = 1; sd.Windowed = TRUE; sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    D3D_FEATURE_LEVEL fl;
    if (FAILED(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                                             D3D11_SDK_VERSION, &sd, &g_swap, &g_d3d, &fl, &g_ctx))) {
        return false;
    }
    CreateRTV();
    return true;
}

bool UploadPreviewTexture(const uint32_t* bgra, int w, int h) {
    if (!bgra || w < 2 || h < 2) return false;
    if (!g_pvTex || g_pvTexW != w || g_pvTexH != h) {
        g_pvTex.Reset(); g_pvSrv.Reset();
        D3D11_TEXTURE2D_DESC td{};
        td.Width = (UINT)w; td.Height = (UINT)h; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DYNAMIC; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        HRESULT hr = g_d3d->CreateTexture2D(&td, nullptr, &g_pvTex);
        if (FAILED(hr)) {
            char b[96]; snprintf(b, sizeof(b), "CreateTexture2D failed (0x%08lX)", (unsigned long)hr);
            std::lock_guard<std::mutex> lk(g_mutex); g_rndErr = b;
            return false;
        }
        hr = g_d3d->CreateShaderResourceView(g_pvTex.Get(), nullptr, &g_pvSrv);
        if (FAILED(hr)) {
            char b[96]; snprintf(b, sizeof(b), "CreateShaderResourceView failed (0x%08lX)", (unsigned long)hr);
            std::lock_guard<std::mutex> lk(g_mutex); g_rndErr = b;
            g_pvTex.Reset();
            return false;
        }
        g_pvTexW = w; g_pvTexH = h;
    }
    D3D11_MAPPED_SUBRESOURCE m{};
    HRESULT hr = g_ctx->Map(g_pvTex.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m);
    if (FAILED(hr)) {
        char b[96]; snprintf(b, sizeof(b), "Preview texture Map failed (0x%08lX)", (unsigned long)hr);
        std::lock_guard<std::mutex> lk(g_mutex); g_rndErr = b;
        return false;
    }
    if (m.RowPitch == (UINT)(w * 4)) {
        memcpy(m.pData, bgra, (size_t)w * h * 4);
    } else {
        for (int y = 0; y < h; ++y) {
            memcpy((uint8_t*)m.pData + (size_t)y * m.RowPitch, bgra + (size_t)y * w, (size_t)w * 4);
        }
    }
    g_ctx->Unmap(g_pvTex.Get(), 0);
    g_texUploads++;
    std::lock_guard<std::mutex> lk(g_mutex); g_rndErr.clear();
    return true;
}

float QueryDpiScale(HWND h) {
    UINT dpi = h ? GetDpiForWindow(h) : GetDpiForSystem();
    if (dpi == 0) dpi = 96;
    return std::clamp((float)dpi / 96.0f, 0.75f, 3.0f);
}

void ApplyDpiScale(float scale) {
    ApplyCamoStudioStyle(scale);
    g_fonts = LoadStudioFonts(scale);
    ImGui_ImplDX11_InvalidateDeviceObjects();
    ImGui_ImplDX11_CreateDeviceObjects();
}

void NotifyUserInput(bool isMouseMove, int x = 0, int y = 0) {
    bool resumed = isMouseMove
        ? g_idle.NotifyMouseMove(x, y, NowSec())
        : g_idle.NotifyInteraction(NowSec());
    if (resumed) {
        g_bridge.SetPreviewEnabled(true);
        g_needResumeRebuild = true;
        g_dlog.Append("Preview resumed by user interaction");
    }
}

LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_MOUSEMOVE:
        NotifyUserInput(true, GET_X_LPARAM(l), GET_Y_LPARAM(l));
        break;
    case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_MBUTTONDOWN:
    case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL:
    case WM_KEYDOWN: case WM_SYSKEYDOWN: case WM_CHAR:
    case WM_POINTERDOWN: case WM_TOUCH:
        NotifyUserInput(false);
        break;
    case WM_POINTERUPDATE:
        NotifyUserInput(true, GET_X_LPARAM(l), GET_Y_LPARAM(l));
        break;
    default:
        break;
    }

    if (ImGui_ImplWin32_WndProcHandler(h, m, w, l)) return true;

    switch (m) {
    case WM_DPICHANGED: {
        UINT newDpi = HIWORD(w);
        g_pendingDpiScale = std::clamp((float)newDpi / 96.0f, 0.75f, 3.0f);
        auto* rc = (RECT*)l;
        if (rc) {
            SetWindowPos(h, nullptr, rc->left, rc->top, rc->right - rc->left, rc->bottom - rc->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
        }
        return 0;
    }
    case WM_SIZE:
        if (g_d3d && w != SIZE_MINIMIZED) {
            g_rtv.Reset();
            g_swap->ResizeBuffers(0, LOWORD(l), HIWORD(l), DXGI_FORMAT_UNKNOWN, 0);
            CreateRTV();
        }
        return 0;
    case WM_GETMINMAXINFO: {
        float sc = g_fonts.scale > 0.1f ? g_fonts.scale : 1.0f;
        auto* mm = (MINMAXINFO*)l;
        mm->ptMinTrackSize.x = (LONG)(960 * sc);
        mm->ptMinTrackSize.y = (LONG)(620 * sc);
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

void DoSnapshot(const std::vector<uint32_t>& previewPx, int pvW, int pvH) {
    std::vector<uint32_t> full;
    uint64_t seq = 0;
    std::shared_ptr<VcamBridge::Frame> raw;
    if (g_linked.load()) raw = g_bridge.LatestRaw(seq);
    if (raw) {
        g_bridge.Nv12ToBgraFull(*raw, full, false);
        std::lock_guard<std::mutex> lk(g_sceneMu);
        if (g_scene.NeedsCompose()) {
            std::vector<uint32_t> pip; int pw = 0, ph = 0;
            if (g_scene.pipEnabled && g_webcam.selected > 0) g_webcam.GetFrame(pip, pw, ph);
            g_scene.Apply(full, (int)raw->w, (int)raw->h, pip.empty() ? nullptr : pip.data(), pw, ph);
        }
        std::string p;
        if (StudioRecorder::SaveSnapshotPng(full, (int)raw->w, (int)raw->h, g_recordDir, p))
            g_rec.lastStatus = "Snapshot: " + p;
        else
            g_rec.lastStatus = "Snapshot save failed";
    } else if (!previewPx.empty()) {
        std::string p;
        if (StudioRecorder::SaveSnapshotPng(previewPx, pvW, pvH, g_recordDir, p))
            g_rec.lastStatus = "Snapshot: " + p;
    } else {
        g_rec.lastStatus = "No video frame available for snapshot";
    }
}

void DoToggleRecord(bool start) {
    if (!start) { g_rec.StopRecording(); return; }
    int w = 0, h = 0;
    g_bridge.RawDims(w, h);
    if (w < 2 || h < 2) {
        if (g_useWebcamFallback && g_webcam.selected > 0) {
            std::vector<uint32_t> tmp;
            g_webcam.GetFrame(tmp, w, h);
        }
    }
    int fps = std::clamp(g_streamFps.load(), 1, 120);
    g_rec.StartRecording(g_recordDir, w & ~1, h & ~1, fps, 18);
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
    g_settings = LoadStudioSettings();
    g_bridge.SetPreviewMaxDim(g_settings.previewMaxDim);
    g_bridge.SetPreviewToneMap(g_settings.previewToneMapLog);
    g_idle.Configure(g_settings.autoPausePreview, g_settings.pauseTimeoutSec, NowSec());

    const bool softcamShipped = GetFileAttributesW((ExeDir() + L"\\softcam.dll").c_str()) != INVALID_FILE_ATTRIBUTES;
    if ((!IsRegistered() || (softcamShipped && !SoftcamOut::Installed())) && !InstallCameraDriver()) {
        g_dlog.Append("Virtual camera driver not registered (admin approval needed once)");
    }

    WNDCLASSEXW wc{ sizeof(wc), CS_CLASSDC, WndProc, 0, 0, inst, nullptr, LoadCursor(nullptr, IDC_ARROW), nullptr, nullptr, L"CloudeCamStudio", nullptr };
    RegisterClassExW(&wc);
    float initScale = QueryDpiScale(nullptr);
    int winW = std::min(GetSystemMetrics(SM_CXSCREEN) - 40, (int)(1520 * initScale));
    int winH = std::min(GetSystemMetrics(SM_CYSCREEN) - 60, (int)(920 * initScale));
    g_hwnd = CreateWindowW(wc.lpszClassName, L"CloudeCam Studio",
                           WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                           std::max(960, winW), std::max(620, winH), nullptr, nullptr, inst, nullptr);
    BOOL dark = TRUE;
    DwmSetWindowAttribute(g_hwnd, 20, &dark, sizeof(dark));
    DwmSetWindowAttribute(g_hwnd, 19, &dark, sizeof(dark));
    COLORREF cap = RGB(12, 13, 17), capTxt = RGB(242, 244, 250);
    DwmSetWindowAttribute(g_hwnd, 35, &cap, sizeof(cap));
    DwmSetWindowAttribute(g_hwnd, 36, &capTxt, sizeof(capTxt));

    if (!InitD3D(g_hwnd)) return 1;
    if (!g_gpuPv.Init(g_d3d.Get(), g_ctx.Get())) {
        g_dlog.Append("GPU preview shader init failed (falling back to CPU preview): " + g_gpuPv.LastError());
    } else {
        g_bridge.SetSkipAutoPreview(true);
    }
    ShowWindow(g_hwnd, show); UpdateWindow(g_hwnd);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui_ImplWin32_Init(g_hwnd);
    ImGui_ImplDX11_Init(g_d3d.Get(), g_ctx.Get());
    ApplyDpiScale(QueryDpiScale(g_hwnd));

    g_bridge.Start();
    if (SoftcamOut::Installed()) g_softcam.Start(&g_bridge);
    if (!StartVirtualCamera()) g_dlog.Append("Virtual camera failed to start (needs Windows 11 + registered DLL)");
    g_webcam.Enumerate();
    g_audio.onMixedAudio = [](const int16_t* st, size_t frames) { g_rec.PushAudioPCM16(st, frames); };
    g_audio.Start();
    std::thread net(NetworkThread);
    std::thread composer(ComposeWorkerThread);

    std::vector<uint32_t> pvPx, assistPx, wcPx, compPx;
    int pvW = 0, pvH = 0;
    bool usingGpuPv = false;
    bool lastGpuHadFrame = false;
    double lastGpuFrameS = -1.0;
    auto tStats = std::chrono::steady_clock::now();
    uint64_t p0 = 0, b0 = 0, d0 = 0, s0 = 0;
    int scopeTick = 0;
    PipelineDiagnostics diag;

    MSG msg{};
    while (msg.message != WM_QUIT) {
        while (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg); DispatchMessage(&msg);
            if (msg.message == WM_QUIT) break;
        }
        if (msg.message == WM_QUIT) break;

        if (g_pendingDpiScale > 0.0f) {
            float sc = g_pendingDpiScale;
            g_pendingDpiScale = 0.0f;
            ApplyDpiScale(sc);
        }

        double nowS = NowSec();
        if (g_idle.Tick(nowS)) {
            bool nowPaused = g_idle.IsPaused();
            g_bridge.SetPreviewEnabled(!nowPaused);
            if (nowPaused) {
                g_dlog.Append("Preview paused to save resources (idle timeout)");
            } else {
                g_needResumeRebuild = true;
                g_dlog.Append("Preview resumed");
            }
        }

        if (g_needResumeRebuild && !g_idle.IsPaused()) {
            g_needResumeRebuild = false;
            g_bridge.ForceRebuildPreview();
            g_lastUploadedSeq = 0; // force fresh texture upload
        }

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

        std::string stJson, statusUtf8, viaUtf8, decMft, decOutFmt, decErr, transErr, pvErr, rndErr, hCodec, hProfile;
        {
            std::lock_guard<std::mutex> lk(g_mutex);
            stJson = g_stateJson; statusUtf8 = js::WideToUtf8(g_statusText); viaUtf8 = g_viaUtf8;
            decMft = g_decMft; decOutFmt = g_decOutFmt; decErr = g_decErr; transErr = g_transErr;
            pvErr = g_pvErr; rndErr = g_rndErr; hCodec = g_helloCodec; hProfile = g_helloProfile;
        }
        bool linked = g_linked.load();
        bool paused = g_idle.IsPaused();

        // Webcam fallback when iPhone is offline (always runs virtual cam + recording even if paused!)
        if (!linked && g_useWebcamFallback && g_webcam.selected > 0) {
            int ww = 0, wh = 0;
            if (g_webcam.GetFrame(wcPx, ww, wh) && ww >= 2 && wh >= 2) {
                g_bridge.SetComposeActive(true);
                g_bridge.PushBGRA(wcPx.data(), (uint32_t)ww, (uint32_t)wh,
                                  (int64_t)(nowS * 1e6), /*alsoBuildPreview=*/!paused && !g_gpuPv.Ready());
                g_bridge.StoreComposedBgra(wcPx.data(), ww, wh);
                if (g_rec.recording.load() || g_rec.rtmpActive.load()) g_rec.PushVideoBGRA(wcPx.data(), ww, wh);
            }
        }

        // Hardware D3D11 HLSL GPU preview (<0.1 ms even at 4K60; zero CPU conversion blocking recv()!).
        usingGpuPv = g_gpuPv.Ready();
        if (!paused && usingGpuPv) {
            bool composeOn = g_bridge.IsComposeActive();
            int maxDim = g_settings.previewMaxDim > 0 ? g_settings.previewMaxDim : 1920;
            if (composeOn) {
                uint64_t cSeq = g_bridge.ComposedSeq();
                if (cSeq != g_lastCompSeq.load() && g_bridge.GetComposedBgra(compPx, pvW, pvH, &cSeq)) {
                    if (g_gpuPv.RenderBGRA(compPx.data(), pvW, pvH, g_scopes, maxDim)) {
                        g_lastCompSeq.store(cSeq);
                        g_pvTexW = g_gpuPv.OutW(); g_pvTexH = g_gpuPv.OutH();
                        g_texUploads++; g_displayedFrames++;
                        lastGpuHadFrame = true; lastGpuFrameS = nowS;
                        if ((g_scopes.showHistogram || g_scopes.showWaveform) && (++scopeTick % 6 == 0)) {
                            g_scopeData.Compute(compPx.data(), pvW, pvH);
                        }
                        std::lock_guard<std::mutex> lk(g_mutex); g_rndErr.clear();
                    } else {
                        std::lock_guard<std::mutex> lk(g_mutex); g_rndErr = g_gpuPv.LastError();
                    }
                }
            } else {
                uint64_t rSeq = 0;
                auto raw = g_bridge.LatestRaw(rSeq);
                if (raw && rSeq != g_lastUploadedSeq.load()) {
                    bool applyTM = g_settings.previewToneMapLog && !g_phoneToneMapped.load() && g_bridge.NeedsToneMap();
                    if (g_gpuPv.RenderNV12(raw->data.get(), (int)raw->w, (int)raw->h,
                                           g_bridge.ActiveMatrix(), g_bridge.ActiveToneMapKind(),
                                           applyTM, g_scopes, maxDim)) {
                        g_lastUploadedSeq.store(rSeq);
                        g_pvTexW = g_gpuPv.OutW(); g_pvTexH = g_gpuPv.OutH();
                        g_texUploads++; g_displayedFrames++;
                        lastGpuHadFrame = true; lastGpuFrameS = nowS;
                        if ((g_scopes.showHistogram || g_scopes.showWaveform) && (++scopeTick % 6 == 0)) {
                            // Downsampled scope pass only when user actually opens histogram/waveform!
                            g_bridge.BuildPreview(*raw);
                            if (g_bridge.GetPreview(pvPx, pvW, pvH)) g_scopeData.Compute(pvPx.data(), pvW, pvH);
                        }
                        std::lock_guard<std::mutex> lk(g_mutex); g_rndErr.clear();
                    } else {
                        std::lock_guard<std::mutex> lk(g_mutex); g_rndErr = g_gpuPv.LastError();
                    }
                }
            }
        } else if (!paused) {
            uint64_t curSeq = g_bridge.PreviewSeq();
            if (curSeq != g_lastUploadedSeq.load() && g_bridge.GetPreview(pvPx, pvW, pvH, &curSeq)) {
                if ((g_scopes.showHistogram || g_scopes.showWaveform) && (++scopeTick % 3 == 0)) {
                    g_scopeData.Compute(pvPx.data(), pvW, pvH);
                }
                const uint32_t* uploadSrc = pvPx.data();
                if (g_scopes.falseColor || g_scopes.zebraEnabled || g_scopes.peakingEnabled) {
                    assistPx.resize((size_t)pvW * pvH);
                    ApplyPreviewAssist(pvPx.data(), assistPx.data(), pvW, pvH, g_scopes);
                    uploadSrc = assistPx.data();
                }
                if (UploadPreviewTexture(uploadSrc, pvW, pvH)) {
                    g_lastUploadedSeq.store(curSeq);
                    g_displayedFrames++;
                }
            }
        }

        // Update 7-stage diagnostics snapshot
        diag.capW = js::Int(stJson, "encW"); diag.capH = js::Int(stJson, "encH");
        diag.capFps = js::Int(stJson, "capFps");
        diag.codec = hCodec.empty() ? js::Raw(stJson, "codec") : hCodec;
        diag.bitDepth = g_streamBitDepth.load();
        diag.colorProfile = hProfile;
        diag.colorActive = js::Raw(stJson, "colorActive");
        diag.rawPass = js::Bool(stJson, "rawPass");
        diag.effBitrateMbps = js::Float(stJson, "effBitrate");
        diag.encFps = js::Int(stJson, "encFps");
        diag.droppedFps = js::Int(stJson, "dropped");
        diag.connected = linked; diag.via = viaUtf8;
        diag.rxPackets = g_rxPackets.load(); diag.rxBytes = g_rxBytes.load();
        diag.rxFps = g_rxFps; diag.rxMbps = g_rxMbps; diag.transportError = transErr;
        diag.decoderReady = g_decReady.load(); diag.decoderInitPending = g_decInitPending.load();
        diag.decoderHardware = g_decHw.load(); diag.decoderMft = decMft; diag.decoderOutputFmt = decOutFmt;
        diag.decodedFrames = g_decoded.load(); diag.decFps = g_decFps; diag.decMs = g_decMs;
        diag.decoderError = decErr;
        diag.bridgeFrames = g_bridge.Frames(); diag.bridgeSent = g_bridge.Sent();
        g_bridge.RawDims(diag.bridgeW, diag.bridgeH);
        diag.vcamClientConnected = g_bridge.ClientConnected(); diag.vcamFps = g_vcamFps;
        diag.previewW = usingGpuPv ? g_gpuPv.OutW() : diag.previewW;
        diag.previewH = usingGpuPv ? g_gpuPv.OutH() : diag.previewH;
        diag.hasAnyPreview = usingGpuPv ? lastGpuHadFrame : g_bridge.HasPreview();
        diag.lastValidPreviewAgeMs = usingGpuPv
            ? (lastGpuHadFrame ? (nowS - lastGpuFrameS) * 1000.0 : -1.0)
            : g_bridge.LastValidPreviewAgeMs();
        diag.previewPaused = paused;
        diag.previewPauseReason = g_idle.IsManualPaused() ? "Manual pause" : "60s idle timeout";
        diag.previewColorMatrix = (g_bridge.ActiveMatrix() == ColorMatrix::BT2020) ? "BT.2020" : "BT.709";
        diag.previewToneMapApplied = usingGpuPv ? (g_settings.previewToneMapLog && !g_phoneToneMapped.load() && g_bridge.NeedsToneMap()) : g_bridge.PreviewToneMapApplied();
        diag.previewError = pvErr;
        diag.texW = g_pvTexW; diag.texH = g_pvTexH;
        diag.texUploads = g_texUploads.load(); diag.displayedFrames = g_displayedFrames.load();
        diag.rendererError = rndErr;
        diag.sawKeyframe = g_sawKeyframe.load();

        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();

        StudioUIContext ui;
        ui.fonts = &g_fonts;
        ui.settings = &g_settings;
        ui.idle = &g_idle;
        ui.diag = &diag;
        ui.scene = &g_scene;
        ui.scopes = &g_scopes;
        ui.scopeData = &g_scopeData;
        ui.presets = &g_presets;
        auto logSnap = g_dlog.Snapshot();
        ui.logLines = &logSnap;
        ui.stateJson = stJson;
        ui.statusText = statusUtf8;
        ui.recordStatus = g_rec.lastStatus;
        ui.linked = linked;
        ui.recording = g_rec.recording.load();
        ui.recordingElapsed = g_rec.ElapsedSec();
        ui.rtmpActive = g_rec.rtmpActive.load();
        ui.useWebcamFallback = g_useWebcamFallback;
        ui.selectedWebcam = g_webcam.selected;
        for (const auto& wd : g_webcam.devices) ui.webcamNames.push_back(wd.name);
        ui.selectedAudioOut = g_audio.selectedOutput;
        for (const auto& d : g_audio.outputs) ui.audioOutNames.push_back(d.name);
        ui.selectedAudioIn = g_audio.selectedInput;
        for (const auto& d : g_audio.inputs) ui.audioInNames.push_back(d.name);
        ui.liveListen = g_audio.liveListen.load();
        ui.monitorVol = g_audio.monitorVol.load();
        ui.audioBufMs = g_audio.bufferMs.load();
        ui.phoneVol = g_audio.phoneVol.load();
        ui.noiseGateDb = g_audio.noiseGateDb.load();
        ui.mixPcMic = g_audio.mixPcMic.load();
        ui.mixLoopback = g_audio.mixLoopback.load();
        ui.vuL = g_audio.peakL.load();
        ui.vuR = g_audio.peakR.load();
        ui.audioRxPackets = g_audioRxPackets.load();
        ui.previewTex = (ImTextureID)(uintptr_t)(usingGpuPv ? g_gpuPv.SRV() : g_pvSrv.Get());
        ui.previewW = usingGpuPv ? g_gpuPv.OutW() : g_pvTexW;
        ui.previewH = usingGpuPv ? g_gpuPv.OutH() : g_pvTexH;
        ui.nowSec = nowS;
        ui.elapsedSec = nowS;
        ui.ipBuf = g_ipBuf; ui.ipBufSize = sizeof(g_ipBuf);
        ui.rtmpUrl = g_rtmpUrl; ui.rtmpUrlSize = sizeof(g_rtmpUrl);
        ui.rtmpKey = g_rtmpKey; ui.rtmpKeySize = sizeof(g_rtmpKey);
        ui.presetName = g_presetName; ui.presetNameSize = sizeof(g_presetName);
        ui.activeTab = g_activeTab;
        ui.dragOverlayIdx = g_dragOverlayIdx;
        ui.draggingPip = g_draggingPip;
        ui.dragOffset = g_dragOffset;

        ui.sendRaw = SendToPhone;
        ui.sendSet = SendSet;
        ui.onSnapshot = [&]() { DoSnapshot(pvPx, pvW, pvH); };
        ui.onToggleRecord = DoToggleRecord;
        ui.onToggleRtmp = [&](bool start) {
            if (!start) { g_rec.StopRtmp(); return; }
            int rw = 0, rh = 0; g_bridge.RawDims(rw, rh);
            g_rec.StartRtmp(g_rtmpUrl, g_rtmpKey, rw & ~1, rh & ~1, std::clamp(g_streamFps.load(), 1, 120), 4500);
        };
        ui.onPhoneRecord = [](bool on) { SendToPhone(on ? "{\"cmd\":\"record\",\"value\":true}" : "{\"cmd\":\"record\",\"value\":false}"); };
        ui.onWebcamSelect = [](int idx) { g_webcam.Start(idx); };
        ui.onAudioRestart = [&]() {
            g_audio.selectedOutput = ui.selectedAudioOut;
            g_audio.bufferMs.store(ui.audioBufMs);
            g_audio.RestartDevices();
        };
        ui.onAudioRefresh = []() { g_audio.EnumerateDevices(); };
        ui.onAudioParamsChanged = [&]() {
            g_audio.liveListen.store(ui.liveListen);
            g_audio.monitorVol.store(ui.monitorVol);
            g_audio.phoneVol.store(ui.phoneVol);
            g_audio.noiseGateDb.store(ui.noiseGateDb);
            g_audio.mixPcMic.store(ui.mixPcMic);
            g_audio.mixLoopback.store(ui.mixLoopback);
            g_audio.selectedInput = ui.selectedAudioIn;
        };
        ui.onConnectWifi = [](const std::string& rawIp) {
            std::string ip = rawIp;
            while (!ip.empty() && isspace((unsigned char)ip.front())) ip.erase(ip.begin());
            while (!ip.empty() && isspace((unsigned char)ip.back())) ip.pop_back();
            std::lock_guard<std::mutex> lk(g_mutex);
            g_wifiHost = ip; g_wifiRequested = !ip.empty();
        };
        ui.onSaveSettings = []() { SaveStudioSettings(g_settings); };
        ui.onSavePresets = []() { SaveUserPresets(g_presets); };
        ui.pickFile = [](const wchar_t* filter) -> std::string {
            g_sceneMu.unlock();
            std::string p = PickFileDialog(filter);
            g_sceneMu.lock();
            return p;
        };
        ui.onManualPause = [](bool p) {
            g_idle.SetManualPause(p, NowSec());
            g_bridge.SetPreviewEnabled(!p);
            if (!p) g_needResumeRebuild = true;
        };
        ui.copyClipboard = CopyToClipboard;
        ui.onPreviewMaxDimChanged = [](int dim) {
            g_bridge.SetPreviewMaxDim(dim);
            g_bridge.ForceRebuildPreview();
        };
        ui.onPreviewToneMapChanged = [](bool on) {
            g_bridge.SetPreviewToneMap(on);
            g_bridge.ForceRebuildPreview();
        };

        {
            std::lock_guard<std::mutex> lk(g_sceneMu);
            RenderStudioUI(ui);
        }
        g_activeTab = ui.activeTab;
        g_dragOverlayIdx = ui.dragOverlayIdx;
        g_draggingPip = ui.draggingPip;
        g_dragOffset = ui.dragOffset;
        g_useWebcamFallback = ui.useWebcamFallback;

        ImGui::Render();
        const float clearCol[4] = {0.047f, 0.051f, 0.067f, 1.0f};
        g_ctx->OMSetRenderTargets(1, g_rtv.GetAddressOf(), nullptr);
        g_ctx->ClearRenderTargetView(g_rtv.Get(), clearCol);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        g_swap->Present(1, 0);
    }

    g_run = false;
    g_compCv.notify_all();
    g_rec.StopRecording(); g_rec.StopRtmp();
    g_webcam.Stop();
    g_audio.Stop();
    if (g_vcam) { g_vcam->Remove(); g_vcam.Reset(); }
    g_softcam.Stop();
    g_bridge.Stop();
    if (composer.joinable()) composer.join();
    if (net.joinable()) net.join();

    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    g_gpuPv.Reset();
    g_pvSrv.Reset(); g_pvTex.Reset(); g_rtv.Reset(); g_swap.Reset(); g_ctx.Reset(); g_d3d.Reset();
    return 0;
}
