// CloudeCam for Windows: receives HEVC/H.264 from the iPhone (USB via usbmuxd, or Wi-Fi),
// decodes it and feeds the Cloude Camera (Media Foundation virtual camera, Windows 11).
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <shellapi.h>
#include <uxtheme.h>
#include <dwmapi.h>
#include <windns.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfvirtualcamera.h>
#include <atomic>
#include <string>
#include <thread>
#include <vector>
#include <mutex>
#include <algorithm>
#include <deque>
#include <fstream>
#include <ctime>
#include <chrono>
#include "common.h"
#include "usbmux.h"
#include "decoder.h"
#include "bridge.h"
#include "lan_scan.h"
#include "softcam_out.h"
#include "controls.h"

namespace {

// ---- Unified pure-dark palette (only fonts, checkmarks, chevron & active slider/thumb are white) ----
constexpr COLORREF kBg        = RGB(16, 16, 20);
constexpr COLORREF kPanel     = RGB(24, 24, 30);
constexpr COLORREF kEditBg    = RGB(20, 20, 26);
constexpr COLORREF kCtrl      = RGB(36, 36, 44);
constexpr COLORREF kCtrlHover = RGB(48, 48, 60);
constexpr COLORREF kCtrlPress = RGB(28, 28, 36);
constexpr COLORREF kPopup     = RGB(28, 28, 36);
constexpr COLORREF kSel       = RGB(54, 54, 68);
constexpr COLORREF kBorder    = RGB(64, 64, 78);
constexpr COLORREF kTrack     = RGB(56, 56, 68);
constexpr COLORREF kText      = RGB(242, 242, 246);
constexpr COLORREF kTextDim   = RGB(112, 112, 126);
constexpr COLORREF kHeading   = RGB(180, 198, 224);

HWND g_hwnd, g_ipEdit, g_status, g_logEdit;
std::deque<std::wstring> g_log;
std::atomic<bool> g_run{true};
std::atomic<bool> g_wifiRequested{false};
std::mutex g_mutex;
std::string g_wifiHost;
std::wstring g_statusText = L"Starting...";
VcamBridge g_bridge;
SoftcamOut g_softcam;
ComPtr<IMFVirtualCamera> g_vcam;

constexpr int ID_CONNECT = 101;
constexpr UINT WM_STATUS = WM_APP + 1;
constexpr UINT WM_STATE = WM_APP + 2;
constexpr UINT WM_LINK = WM_APP + 3;
RECT g_pv{};
double g_sc = 1.0;
HWND g_panel, g_title, g_ipLabel, g_ipBtn;
HFONT g_font, g_fontBold, g_fontTitle, g_fontMono;
HBRUSH g_bgBrush, g_panelBrush, g_editBrush, g_ctrlBrush, g_popupBrush, g_borderBrush, g_trackBrush;
inline int S(int v) { return (int)(v * g_sc + 0.5); }
int g_panelContentH = 0, g_panelScroll = 0;
HWND g_phoneStatus;
std::string g_stateJson;
std::atomic<SOCKET> g_sock{INVALID_SOCKET};
std::mutex g_sendMutex;
std::atomic<int> g_angle{0};
std::atomic<bool> g_mirror{false};
HWND g_stats;
std::atomic<uint64_t> g_rxPackets{0}, g_rxBytes{0}, g_decoded{0}, g_decodeN{0}, g_decodeUs{0};

// ---- Undocumented UxTheme dark mode helpers (needed so scrollbars & popup frames go dark) ----
using AllowDarkModeForWindowFn = bool (WINAPI*)(HWND, bool);
using SetPreferredAppModeFn = int (WINAPI*)(int);
using FlushMenuThemesFn = void (WINAPI*)();
using RefreshImmersiveColorPolicyStateFn = void (WINAPI*)();
AllowDarkModeForWindowFn g_allowDark = nullptr;

void InitAppDarkMode() {
    HMODULE h = LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!h) return;
    if (auto fn = (SetPreferredAppModeFn)GetProcAddress(h, MAKEINTRESOURCEA(135))) fn(2); // ForceDark
    if (auto fn = (RefreshImmersiveColorPolicyStateFn)GetProcAddress(h, MAKEINTRESOURCEA(104))) fn();
    if (auto fn = (FlushMenuThemesFn)GetProcAddress(h, MAKEINTRESOURCEA(136))) fn();
    g_allowDark = (AllowDarkModeForWindowFn)GetProcAddress(h, MAKEINTRESOURCEA(133));
}

void ApplyDarkThemeWindow(HWND h, const wchar_t* theme = L"DarkMode_Explorer") {
    if (!h) return;
    if (g_allowDark) g_allowDark(h, true);
    SetWindowTheme(h, theme, nullptr);
}

// ---- Custom owner-draw / subclass rendering helpers ----
void FillBorderedRect(HDC dc, const RECT& r, HBRUSH fill, COLORREF border) {
    FillRect(dc, &r, fill);
    HPEN pen = CreatePen(PS_SOLID, 1, border);
    HGDIOBJ oldP = SelectObject(dc, pen);
    HGDIOBJ oldB = SelectObject(dc, GetStockObject(NULL_BRUSH));
    Rectangle(dc, r.left, r.top, r.right, r.bottom);
    SelectObject(dc, oldB);
    SelectObject(dc, oldP);
    DeleteObject(pen);
}

LRESULT CALLBACK ButtonHoverSubProc(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR ref) {
    bool hovered = (ref != 0);
    if (m == WM_MOUSEMOVE && !hovered) {
        SetWindowSubclass(h, ButtonHoverSubProc, 1, 1);
        TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, h, 0 };
        TrackMouseEvent(&tme);
        InvalidateRect(h, nullptr, FALSE);
    } else if (m == WM_MOUSELEAVE) {
        SetWindowSubclass(h, ButtonHoverSubProc, 1, 0);
        InvalidateRect(h, nullptr, FALSE);
    } else if (m == WM_ERASEBKGND) {
        return 1;
    } else if (m == WM_NCDESTROY) {
        RemoveWindowSubclass(h, ButtonHoverSubProc, 1);
    }
    return DefSubclassProc(h, m, w, l);
}

void DrawDarkButton(const DRAWITEMSTRUCT* dis) {
    HDC dc = dis->hDC;
    RECT rc = dis->rcItem;
    bool disabled = (dis->itemState & ODS_DISABLED) != 0;
    bool pressed = (dis->itemState & ODS_SELECTED) != 0;
    DWORD_PTR ref = 0;
    GetWindowSubclass(dis->hwndItem, ButtonHoverSubProc, 1, &ref);
    bool hovered = (ref != 0) && !disabled;

    COLORREF bg = disabled ? kPanel : (pressed ? kCtrlPress : (hovered ? kCtrlHover : kCtrl));
    COLORREF bd = (dis->itemState & ODS_FOCUS) && !disabled ? kText : kBorder;
    HBRUSH br = CreateSolidBrush(bg);
    FillBorderedRect(dc, rc, br, bd);
    DeleteObject(br);

    wchar_t text[128] = {};
    GetWindowTextW(dis->hwndItem, text, 128);
    HGDIOBJ oldF = SelectObject(dc, g_font);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, disabled ? kTextDim : kText);
    DrawTextW(dc, text, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    SelectObject(dc, oldF);
}

// Fully custom dark checkbox (eliminates white Win32 frame & black text on all builds).
LRESULT CALLBACK CheckSubProc(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR) {
    switch (m) {
    case WM_ERASEBKGND:
        return 1;
    case WM_ENABLE:
    case BM_SETCHECK:
    case WM_SETFOCUS:
    case WM_KILLFOCUS: {
        LRESULT r = DefSubclassProc(h, m, w, l);
        InvalidateRect(h, nullptr, FALSE);
        return r;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT rc; GetClientRect(h, &rc);
        FillRect(dc, &rc, g_panelBrush);

        bool enabled = IsWindowEnabled(h) != FALSE;
        bool checked = SendMessageW(h, BM_GETCHECK, 0, 0) == BST_CHECKED;
        bool focused = (GetFocus() == h);

        int boxSz = S(16);
        int by = (rc.bottom - boxSz) / 2;
        RECT box{ 0, by, boxSz, by + boxSz };
        FillBorderedRect(dc, box, g_ctrlBrush, focused ? kText : (checked && enabled ? kText : kBorder));

        if (checked) {
            HPEN pen = CreatePen(PS_SOLID, std::max(2, S(2)), enabled ? kText : kTextDim);
            HGDIOBJ oldP = SelectObject(dc, pen);
            MoveToEx(dc, box.left + S(3), box.top + boxSz / 2, nullptr);
            LineTo(dc, box.left + boxSz / 2 - S(1), box.bottom - S(4));
            LineTo(dc, box.right - S(3), box.top + S(4));
            SelectObject(dc, oldP);
            DeleteObject(pen);
        }

        wchar_t txt[256] = {};
        GetWindowTextW(h, txt, 256);
        RECT tr{ boxSz + S(8), 0, rc.right, rc.bottom };
        HGDIOBJ oldF = SelectObject(dc, g_font);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, enabled ? kText : kTextDim);
        DrawTextW(dc, txt, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        SelectObject(dc, oldF);

        EndPaint(h, &ps);
        return 0;
    }
    case WM_NCDESTROY:
        RemoveWindowSubclass(h, CheckSubProc, 1);
        break;
    }
    return DefSubclassProc(h, m, w, l);
}

// Fully custom closed-box painting for owner-drawn ComboBoxes (eliminates white box/border/arrow on Win11).
LRESULT CALLBACK ComboSubProc(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR ref) {
    bool hovered = (ref != 0);
    switch (m) {
    case WM_ERASEBKGND:
        return 1;
    case WM_MOUSEMOVE:
        if (!hovered) {
            SetWindowSubclass(h, ComboSubProc, 1, 1);
            TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, h, 0 };
            TrackMouseEvent(&tme);
            InvalidateRect(h, nullptr, FALSE);
        }
        break;
    case WM_MOUSELEAVE:
        SetWindowSubclass(h, ComboSubProc, 1, 0);
        InvalidateRect(h, nullptr, FALSE);
        break;
    case WM_ENABLE:
    case WM_SETFOCUS:
    case WM_KILLFOCUS: {
        LRESULT r = DefSubclassProc(h, m, w, l);
        InvalidateRect(h, nullptr, FALSE);
        return r;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT rc; GetClientRect(h, &rc);
        bool enabled = IsWindowEnabled(h) != FALSE;
        bool focused = (GetFocus() == h);
        bool dropped = SendMessageW(h, CB_GETDROPPEDSTATE, 0, 0) != 0;

        COLORREF bg = !enabled ? kPanel : ((hovered || dropped) ? kCtrlHover : kCtrl);
        HBRUSH br = CreateSolidBrush(bg);
        FillBorderedRect(dc, rc, br, (focused || dropped) && enabled ? kText : kBorder);
        DeleteObject(br);

        int sel = (int)SendMessageW(h, CB_GETCURSEL, 0, 0);
        if (sel >= 0) {
            int len = (int)SendMessageW(h, CB_GETLBTEXTLEN, sel, 0);
            if (len > 0) {
                std::wstring txt((size_t)len + 1, L'\0');
                SendMessageW(h, CB_GETLBTEXT, sel, (LPARAM)txt.data());
                txt.resize((size_t)len);
                RECT tr{ S(8), 0, rc.right - S(24), rc.bottom };
                HGDIOBJ oldF = SelectObject(dc, g_font);
                SetBkMode(dc, TRANSPARENT);
                SetTextColor(dc, enabled ? kText : kTextDim);
                DrawTextW(dc, txt.c_str(), -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
                SelectObject(dc, oldF);
            }
        }

        // Crisp white chevron arrow
        int cx = rc.right - S(13);
        int cy = (rc.top + rc.bottom) / 2;
        HPEN pen = CreatePen(PS_SOLID, std::max(1, S(1)), enabled ? kText : kTextDim);
        HGDIOBJ oldP = SelectObject(dc, pen);
        MoveToEx(dc, cx - S(4), cy - S(2), nullptr);
        LineTo(dc, cx, cy + S(2));
        LineTo(dc, cx + S(5), cy - S(3));
        SelectObject(dc, oldP);
        DeleteObject(pen);

        EndPaint(h, &ps);
        return 0;
    }
    case WM_NCDESTROY:
        RemoveWindowSubclass(h, ComboSubProc, 1);
        break;
    }
    return DefSubclassProc(h, m, w, l);
}

void DrawDarkComboItem(const DRAWITEMSTRUCT* dis) {
    HDC dc = dis->hDC;
    RECT rc = dis->rcItem;
    bool selected = (dis->itemState & ODS_SELECTED) != 0;
    bool disabled = (dis->itemState & ODS_DISABLED) != 0;
    bool isEdit = (dis->itemState & ODS_COMBOBOXEDIT) != 0;

    HBRUSH br = CreateSolidBrush(selected ? kSel : (isEdit ? kCtrl : kPopup));
    FillRect(dc, &rc, br);
    DeleteObject(br);

    if (dis->itemID != (UINT)-1) {
        int len = (int)SendMessageW(dis->hwndItem, CB_GETLBTEXTLEN, dis->itemID, 0);
        if (len > 0) {
            std::wstring txt((size_t)len + 1, L'\0');
            SendMessageW(dis->hwndItem, CB_GETLBTEXT, dis->itemID, (LPARAM)txt.data());
            txt.resize((size_t)len);
            RECT tr = rc;
            tr.left += S(8);
            tr.right -= S(8);
            HGDIOBJ oldF = SelectObject(dc, g_font);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, disabled ? kTextDim : kText);
            DrawTextW(dc, txt.c_str(), -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
            SelectObject(dc, oldF);
        }
    }
}

LRESULT HandleTrackbarCustomDraw(NMCUSTOMDRAW* cd) {
    HWND tb = cd->hdr.hwndFrom;
    if (cd->dwDrawStage == CDDS_PREPAINT) {
        RECT full; GetClientRect(tb, &full);
        FillRect(cd->hdc, &full, g_panelBrush);
        return CDRF_NOTIFYITEMDRAW;
    }
    if (cd->dwDrawStage == CDDS_ITEMPREPAINT) {
        bool enabled = IsWindowEnabled(tb) != FALSE;
        if (cd->dwItemSpec == TBCD_TICS) return CDRF_SKIPDEFAULT;
        if (cd->dwItemSpec == TBCD_CHANNEL) {
            RECT ch; SendMessageW(tb, TBM_GETCHANNELRECT, 0, (LPARAM)&ch);
            RECT th; SendMessageW(tb, TBM_GETTHUMBRECT, 0, (LPARAM)&th);
            int cy = (ch.top + ch.bottom) / 2;
            int hh = std::max(2, S(2));
            RECT track{ ch.left, cy - hh, ch.right, cy + hh };
            FillRect(cd->hdc, &track, g_trackBrush);
            int tx = (th.left + th.right) / 2;
            RECT active{ ch.left, cy - hh, std::max(ch.left, std::min(ch.right, (LONG)tx)), cy + hh };
            HBRUSH actBr = CreateSolidBrush(enabled ? kText : kTextDim);
            FillRect(cd->hdc, &active, actBr);
            DeleteObject(actBr);
            return CDRF_SKIPDEFAULT;
        }
        if (cd->dwItemSpec == TBCD_THUMB) {
            RECT r = cd->rc;
            int cx = (r.left + r.right) / 2;
            int cy = (r.top + r.bottom) / 2;
            int rad = S(6);
            HBRUSH tbBr = CreateSolidBrush(enabled ? kText : kTextDim);
            HPEN pen = CreatePen(PS_SOLID, 1, enabled ? kText : kBorder);
            HGDIOBJ oldB = SelectObject(cd->hdc, tbBr);
            HGDIOBJ oldP = SelectObject(cd->hdc, pen);
            Ellipse(cd->hdc, cx - rad, cy - rad, cx + rad, cy + rad);
            SelectObject(cd->hdc, oldP);
            SelectObject(cd->hdc, oldB);
            DeleteObject(pen);
            DeleteObject(tbBr);
            return CDRF_SKIPDEFAULT;
        }
    }
    return CDRF_DODEFAULT;
}

void DrawEditFrame(HDC dc, HWND child, HWND parent) {
    if (!child) return;
    RECT r; GetWindowRect(child, &r);
    MapWindowPoints(HWND_DESKTOP, parent, (LPPOINT)&r, 2);
    InflateRect(&r, 1, 1);
    HPEN pen = CreatePen(PS_SOLID, 1, kBorder);
    HGDIOBJ oldP = SelectObject(dc, pen);
    HGDIOBJ oldB = SelectObject(dc, GetStockObject(NULL_BRUSH));
    Rectangle(dc, r.left, r.top, r.right, r.bottom);
    SelectObject(dc, oldB);
    SelectObject(dc, oldP);
    DeleteObject(pen);
}

void SetStatus(const std::wstring& s) {
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        if (s != g_statusText) {
            g_statusText = s;
            time_t t = time(nullptr); tm lt{}; localtime_s(&lt, &t);
            wchar_t ts[16]; wcsftime(ts, 16, L"%H:%M:%S ", &lt);
            g_log.push_back(std::wstring(ts) + s);
            if (g_log.size() > 300) g_log.pop_front();
            wchar_t tmp[MAX_PATH]; GetTempPathW(MAX_PATH, tmp);
            std::wofstream f(std::wstring(tmp) + L"CloudeCam.log", std::ios::app);
            f << g_log.back() << L"\n";
        }
    }
    if (g_hwnd) PostMessage(g_hwnd, WM_STATUS, 0, 0);
}

// ---- Wi-Fi auto-discovery (Bonjour / DNS-SD: _cloudecam._tcp) ----
std::string g_foundHost;
uint16_t g_foundPort = 0;

VOID WINAPI ResolveCb(DWORD status, PVOID, PDNS_SERVICE_INSTANCE inst) {
    if (status == ERROR_SUCCESS && inst && inst->ip4Address) {
        IN_ADDR a; a.S_un.S_addr = *inst->ip4Address;
        char ip[INET_ADDRSTRLEN] = {};
        inet_ntop(AF_INET, &a, ip, sizeof(ip));
        std::lock_guard<std::mutex> lk(g_mutex);
        g_foundHost = ip;
        g_foundPort = inst->wPort;
    }
    if (inst) DnsServiceFreeInstance(inst);
}

VOID WINAPI BrowseCb(DWORD, PVOID, PDNS_RECORD rec) {
    for (PDNS_RECORD r = rec; r; r = r->pNext) {
        if (r->wType != DNS_TYPE_PTR || !r->Data.PTR.pNameHost || r->dwTtl == 0) continue;
        DNS_SERVICE_RESOLVE_REQUEST rr{};
        rr.Version = DNS_QUERY_REQUEST_VERSION1;
        rr.InterfaceIndex = 0;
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
    req.InterfaceIndex = 0;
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

bool SendControl(SOCKET s, const char* json) {
    std::lock_guard<std::mutex> lk(g_sendMutex);
    PacketHeader h{ PT_CONTROL, 0, 0, (uint32_t)strlen(json) };
    return send(s, (const char*)&h, sizeof(h), 0) == sizeof(h) && send(s, json, (int)h.length, 0) == (int)h.length;
}

void SendToPhone(const std::string& json) {
    SOCKET s = g_sock.load();
    if (s != INVALID_SOCKET) SendControl(s, json.c_str());
}

void RunSession(SOCKET s, const std::wstring& via) {
    VideoDecoder dec;
    g_sock.store(s);
    if (g_hwnd) PostMessage(g_hwnd, WM_LINK, 1, 0);
    SetStatus(L"Connected via " + via + L" - waiting for video");
    SendControl(s, "{\"cmd\":\"keyframe\"}");
    SendControl(s, "{\"cmd\":\"state\"}");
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
            int w = atoi(ctl::Raw(j, "width").c_str()); if (w <= 0) w = 1920;
            int hh = atoi(ctl::Raw(j, "height").c_str()); if (hh <= 0) hh = 1080;
            int fps = atoi(ctl::Raw(j, "fps").c_str()); if (fps <= 0) fps = 30;
            std::string codec = ctl::Raw(j, "codec"); if (codec.empty()) codec = "h264";
            if (!dec.Init(codec, w, hh, fps)) {
                if (codec == "hevc") {
                    SetStatus(L"HEVC decoder missing - falling back to H.264 (install HEVC Video Extensions for best quality)");
                    SendControl(s, "{\"cmd\":\"codec\",\"value\":\"h264\"}");
                    continue;
                }
                SetStatus(L"Decoder init failed");
                break;
            }
            SetStatus(L"Streaming " + ctl::Utf8ToWide(codec) + L" " + std::to_wstring(w) + L"x" +
                      std::to_wstring(hh) + L"@" + std::to_wstring(fps) +
                      (dec.Accelerated() ? L" (GPU decode)" : L" (CPU decode)") + L" via " + via);
            SendControl(s, "{\"cmd\":\"keyframe\"}");
        } else if (h.type == PT_STATE) {
            { std::lock_guard<std::mutex> lk(g_mutex); g_stateJson.assign((char*)payload.data(), payload.size()); }
            if (g_hwnd) PostMessage(g_hwnd, WM_STATE, 0, 0);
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
            if (!ok && ++fails > 30) { SendControl(s, "{\"cmd\":\"keyframe\"}"); fails = 0; }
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
        std::wstring via;
        std::wstring diag;
        // 1) USB through Apple's usbmuxd
        if (!usbmux::DaemonReachable()) {
            diag = L"USB: Apple Devices / iTunes service not running (install Apple Devices from the Microsoft Store). ";
        } else {
            auto ids = usbmux::ListDevices();
            if (ids.empty()) diag = L"USB: no iPhone detected (unlock it and tap Trust). ";
            for (int id : ids) {
                s = usbmux::Connect(id, kPhonePort);
                if (s != INVALID_SOCKET) { via = L"USB"; break; }
                diag = L"USB: iPhone found but the app isn't answering (open CloudeCam on the phone). ";
            }
        }
        // 2) Wi-Fi: prefer explicit manual IP when requested, else auto-discovered phone, else LAN scan.
        if (s == INVALID_SOCKET) {
            std::string host; uint16_t port = kPhonePort;
            {
                std::lock_guard<std::mutex> lk(g_mutex);
                if (g_wifiRequested && !g_wifiHost.empty()) {
                    host = g_wifiHost;
                    port = kPhonePort;
                } else if (!g_foundHost.empty()) {
                    host = g_foundHost;
                    if (g_foundPort) port = g_foundPort;
                }
            }
            if (host.empty()) {
                static int tick = 0;
                if ((tick++ % 3) == 0) {
                    SetStatus(L"Scanning the Wi-Fi network for the phone app...");
                    host = ScanLanForPhone(kPhonePort);
                    if (!host.empty()) SetStatus(L"Found phone on Wi-Fi at " + ctl::Utf8ToWide(host));
                }
            }
            if (!host.empty()) {
                addrinfo hints{}, *res = nullptr;
                hints.ai_family = AF_INET; hints.ai_socktype = SOCK_STREAM;
                if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res) == 0 && res) {
                    SOCKET t = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
                    if (t != INVALID_SOCKET && connect(t, res->ai_addr, (int)res->ai_addrlen) == 0) {
                        s = t; via = L"Wi-Fi";
                    } else {
                        if (t != INVALID_SOCKET) closesocket(t);
                        diag += L"Wi-Fi: couldn't connect to " + ctl::Utf8ToWide(host) + L". ";
                    }
                    freeaddrinfo(res);
                }
            } else {
                diag += L"Wi-Fi: no phone found yet (same network, app open). ";
            }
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
        if (g_hwnd) PostMessage(g_hwnd, WM_LINK, 0, 0);
        if (g_run) {
            SetStatus(L"Disconnected (no data from phone for 8s, or phone app closed) - reconnecting");
            Sleep(500);
        }
    }
    MFShutdown();
    CoUninitialize();
    WSACleanup();
}

bool IsRegistered() {
    HKEY k;
    std::wstring path = L"Software\\Classes\\CLSID\\" CLOUDECAM_CLSID_STR L"\\InprocServer32";
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, path.c_str(), 0, KEY_READ | KEY_WOW64_64KEY, &k) != ERROR_SUCCESS) return false;
    RegCloseKey(k);
    return true;
}

std::wstring ExeDir() {
    wchar_t p[MAX_PATH];
    GetModuleFileNameW(nullptr, p, MAX_PATH);
    std::wstring s(p);
    return s.substr(0, s.find_last_of(L'\\'));
}

bool InstallCameraDriver() {
    std::wstring src = ExeDir() + L"\\cloudecam_vcam.dll";
    std::wstring args = L"/c mkdir \"%ProgramFiles%\\CloudeCam\" 2>nul & copy /y \"" + src +
                        L"\" \"%ProgramFiles%\\CloudeCam\\cloudecam_vcam.dll\" & "
                        L"regsvr32 /s \"%ProgramFiles%\\CloudeCam\\cloudecam_vcam.dll\" & "
                        L"if exist \"" + ExeDir() + L"\\softcam.dll\" ( copy /y \"" + ExeDir() + L"\\softcam.dll\" \"%ProgramFiles%\\CloudeCam\\softcam.dll\" & "
                        L"regsvr32 /s \"%ProgramFiles%\\CloudeCam\\softcam.dll\" )";
    SHELLEXECUTEINFOW sei{ sizeof(sei) };
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.lpVerb = L"runas";
    sei.lpFile = L"cmd.exe";
    sei.lpParameters = args.c_str();
    sei.nShow = SW_HIDE;
    if (!ShellExecuteExW(&sei)) return false;
    WaitForSingleObject(sei.hProcess, 20000);
    CloseHandle(sei.hProcess);
    return IsRegistered();
}

bool StartVirtualCamera() {
    HRESULT hr = MFCreateVirtualCamera(MFVirtualCameraType_SoftwareCameraSource,
                                       MFVirtualCameraLifetime_Session, MFVirtualCameraAccess_CurrentUser,
                                       L"Cloude Camera", CLOUDECAM_CLSID_STR, nullptr, 0, &g_vcam);
    if (FAILED(hr)) return false;
    return SUCCEEDED(g_vcam->Start(nullptr));
}

void UpdatePanelScroll() {
    RECT rc; GetClientRect(g_panel, &rc);
    SCROLLINFO si{ sizeof(si), SIF_RANGE | SIF_PAGE | SIF_POS, 0, std::max(0, g_panelContentH - 1), (UINT)rc.bottom, g_panelScroll };
    SetScrollInfo(g_panel, SB_VERT, &si, TRUE);
}

void ScrollPanelTo(int pos) {
    RECT rc; GetClientRect(g_panel, &rc);
    int maxPos = std::max(0, g_panelContentH - (int)rc.bottom);
    pos = std::max(0, std::min(pos, maxPos));
    int dy = g_panelScroll - pos;
    if (dy) {
        g_panelScroll = pos;
        ScrollWindowEx(g_panel, 0, dy, nullptr, nullptr, nullptr, nullptr, SW_SCROLLCHILDREN | SW_INVALIDATE | SW_ERASE);
    }
    UpdatePanelScroll();
}

LRESULT CALLBACK PanelProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_COMMAND: case WM_HSCROLL:
        return SendMessageW(g_hwnd, m, w, l);
    case WM_MEASUREITEM: {
        auto* mi = (MEASUREITEMSTRUCT*)l;
        if (mi->CtlType == ODT_COMBOBOX) { mi->itemHeight = S(24); return TRUE; }
        break;
    }
    case WM_DRAWITEM: {
        auto* dis = (DRAWITEMSTRUCT*)l;
        if (dis->CtlType == ODT_COMBOBOX) { DrawDarkComboItem(dis); return TRUE; }
        if (dis->CtlType == ODT_BUTTON) { DrawDarkButton(dis); return TRUE; }
        break;
    }
    case WM_NOTIFY: {
        auto* hdr = (NMHDR*)l;
        if (hdr->code == NM_CUSTOMDRAW) {
            wchar_t cls[32] = {}; GetClassNameW(hdr->hwndFrom, cls, 32);
            if (!_wcsicmp(cls, TRACKBAR_CLASSW)) return HandleTrackbarCustomDraw((NMCUSTOMDRAW*)l);
        }
        break;
    }
    case WM_ERASEBKGND: {
        RECT r; GetClientRect(h, &r);
        FillRect((HDC)w, &r, g_panelBrush);
        return 1;
    }
    case WM_CTLCOLORLISTBOX: {
        HDC dc = (HDC)w;
        SetBkColor(dc, kPopup);
        SetTextColor(dc, kText);
        return (LRESULT)g_popupBrush;
    }
    case WM_CTLCOLOREDIT: {
        HDC dc = (HDC)w;
        SetBkColor(dc, kEditBg);
        SetTextColor(dc, kText);
        return (LRESULT)g_editBrush;
    }
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORBTN: {
        HDC dc = (HDC)w;
        bool head = false;
        for (HWND hd : ctl::g_headings) if (hd == (HWND)l) head = true;
        SetBkColor(dc, kPanel);
        SetTextColor(dc, head ? kHeading : kText);
        return (LRESULT)g_panelBrush;
    }
    case WM_VSCROLL: {
        SCROLLINFO si{ sizeof(si), SIF_ALL }; GetScrollInfo(h, SB_VERT, &si);
        int pos = si.nPos;
        switch (LOWORD(w)) {
        case SB_LINEUP: pos -= S(30); break;
        case SB_LINEDOWN: pos += S(30); break;
        case SB_PAGEUP: pos -= (int)si.nPage; break;
        case SB_PAGEDOWN: pos += (int)si.nPage; break;
        case SB_THUMBTRACK: pos = si.nTrackPos; break;
        }
        ScrollPanelTo(pos);
        return 0;
    }
    case WM_MOUSEWHEEL:
        ScrollPanelTo(g_panelScroll - GET_WHEEL_DELTA_WPARAM(w) / 120 * S(60));
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

void Layout(HWND hwnd) {
    RECT rc; GetClientRect(hwnd, &rc);
    const int cw = rc.right, ch = rc.bottom;
    const int mg = S(18), panelW = S(416);
    const int leftW = std::max(S(320), cw - panelW - 2 * mg);
    MoveWindow(g_panel, cw - panelW, 0, panelW, ch, TRUE);
    UpdatePanelScroll();
    MoveWindow(g_title, mg, S(12), leftW, S(32), TRUE);
    MoveWindow(g_status, mg, S(46), leftW, S(24), TRUE);
    const int top = S(78);
    const int below = S(26) + S(66) + S(36) + S(90) + S(24);
    const int pvH = std::max(S(150), std::min(leftW * 9 / 16, ch - top - below));
    g_pv = { mg, top, mg + leftW, top + pvH };
    int y = top + pvH + S(10);
    MoveWindow(g_stats, mg, y, leftW, S(24), TRUE); y += S(28);
    MoveWindow(g_phoneStatus, mg, y, leftW, S(64), TRUE); y += S(68);
    MoveWindow(g_ipLabel, mg, y + S(4), S(210), S(22), TRUE);
    MoveWindow(g_ipEdit, mg + S(214), y + S(1), S(156), S(24), TRUE);
    MoveWindow(g_ipBtn, mg + S(380), y, S(124), S(26), TRUE);
    y += S(38);
    MoveWindow(g_logEdit, mg, y, leftW, std::max(S(60), ch - y - mg), TRUE);
    InvalidateRect(hwnd, nullptr, TRUE);
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE: {
        HINSTANCE inst = GetModuleHandleW(nullptr);
        g_sc = GetDpiForWindow(hwnd) / 96.0;
        auto mkfont = [&](int px, int weight, const wchar_t* face) {
            return CreateFontW(-S(px), 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, face);
        };
        g_font = mkfont(14, FW_NORMAL, L"Segoe UI");
        g_fontBold = mkfont(14, FW_SEMIBOLD, L"Segoe UI");
        g_fontTitle = mkfont(24, FW_SEMIBOLD, L"Segoe UI");
        g_fontMono = mkfont(13, FW_NORMAL, L"Consolas");

        g_bgBrush     = CreateSolidBrush(kBg);
        g_panelBrush  = CreateSolidBrush(kPanel);
        g_editBrush   = CreateSolidBrush(kEditBg);
        g_ctrlBrush   = CreateSolidBrush(kCtrl);
        g_popupBrush  = CreateSolidBrush(kPopup);
        g_borderBrush = CreateSolidBrush(kBorder);
        g_trackBrush  = CreateSolidBrush(kTrack);

        auto st = [&](const wchar_t* t) { return CreateWindowW(L"STATIC", t, WS_CHILD | WS_VISIBLE, 0, 0, 10, 10, hwnd, nullptr, inst, nullptr); };
        g_title = st(L"CloudeCam");
        g_status = st(L"");
        g_stats = st(L"");
        g_phoneStatus = st(L"");
        g_ipLabel = st(L"Manual IP (only if auto fails)");
        g_ipEdit = CreateWindowW(L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, 0, 0, 10, 10, hwnd, nullptr, inst, nullptr);
        g_ipBtn = CreateWindowW(L"BUTTON", L"Connect Wi-Fi", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW, 0, 0, 10, 10, hwnd, (HMENU)ID_CONNECT, inst, nullptr);
        g_logEdit = CreateWindowW(L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL,
                                  0, 0, 10, 10, hwnd, nullptr, inst, nullptr);

        g_panel = CreateWindowExW(0, L"CloudeCamPanel", L"", WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_CLIPCHILDREN,
                                  0, 0, S(416), 100, hwnd, nullptr, inst, nullptr);
        ctl::g_send = [](const std::string& j) { SendToPhone(j); };
        g_panelContentH = ctl::Create(g_panel, inst, g_sc, S(416) - GetSystemMetrics(SM_CXVSCROLL));

        EnumChildWindows(hwnd, [](HWND c, LPARAM l) -> BOOL { SendMessageW(c, WM_SETFONT, l, TRUE); return TRUE; }, (LPARAM)g_font);
        SendMessageW(g_title, WM_SETFONT, (WPARAM)g_fontTitle, TRUE);
        SendMessageW(g_status, WM_SETFONT, (WPARAM)g_fontBold, TRUE);
        SendMessageW(g_logEdit, WM_SETFONT, (WPARAM)g_fontMono, TRUE);
        for (HWND hd : ctl::g_headings) SendMessageW(hd, WM_SETFONT, (WPARAM)g_fontBold, TRUE);

        // Dark title bar (Win10/Win11) + caption color (Win11)
        BOOL dark = TRUE;
        DwmSetWindowAttribute(hwnd, 20, &dark, sizeof(dark));
        DwmSetWindowAttribute(hwnd, 19, &dark, sizeof(dark));
        COLORREF cap = kBg, capTxt = kText;
        DwmSetWindowAttribute(hwnd, 35, &cap, sizeof(cap));
        DwmSetWindowAttribute(hwnd, 36, &capTxt, sizeof(capTxt));

        ApplyDarkThemeWindow(g_panel, L"DarkMode_Explorer");
        ApplyDarkThemeWindow(g_logEdit, L"DarkMode_Explorer");
        ApplyDarkThemeWindow(g_ipEdit, L"DarkMode_CFD");
        SetWindowSubclass(g_ipBtn, ButtonHoverSubProc, 1, 0);

        auto hookPanelChild = [](HWND c, LPARAM) -> BOOL {
            wchar_t cls[32] = {}; GetClassNameW(c, cls, 32);
            if (!_wcsicmp(cls, L"ComboBox")) {
                ApplyDarkThemeWindow(c, L"DarkMode_CFD");
                COMBOBOXINFO cbi{ sizeof(cbi) };
                if (GetComboBoxInfo(c, &cbi) && cbi.hwndList) {
                    ApplyDarkThemeWindow(cbi.hwndList, L"DarkMode_Explorer");
                }
                SetWindowSubclass(c, ComboSubProc, 1, 0);
            } else if (!_wcsicmp(cls, L"Button")) {
                LONG_PTR style = GetWindowLongPtrW(c, GWL_STYLE);
                if ((style & BS_TYPEMASK) == BS_OWNERDRAW) {
                    SetWindowSubclass(c, ButtonHoverSubProc, 1, 0);
                } else {
                    SetWindowSubclass(c, CheckSubProc, 1, 0);
                }
            }
            return TRUE;
        };
        EnumChildWindows(g_panel, hookPanelChild, 0);

        Layout(hwnd);
        SetTimer(hwnd, 1, 66, nullptr);
        return 0;
    }
    case WM_DRAWITEM: {
        auto* dis = (DRAWITEMSTRUCT*)lp;
        if (dis->CtlType == ODT_BUTTON) { DrawDarkButton(dis); return TRUE; }
        if (dis->CtlType == ODT_COMBOBOX) { DrawDarkComboItem(dis); return TRUE; }
        break;
    }
    case WM_SIZE:
        if (g_panel && wp != SIZE_MINIMIZED) Layout(hwnd);
        return 0;
    case WM_GETMINMAXINFO: {
        auto* mm = (MINMAXINFO*)lp;
        mm->ptMinTrackSize.x = S(1000); mm->ptMinTrackSize.y = S(640);
        return 0;
    }
    case WM_ERASEBKGND: {
        RECT r; GetClientRect(hwnd, &r);
        FillRect((HDC)wp, &r, g_bgBrush);
        return 1;
    }
    case WM_CTLCOLOREDIT: {
        HDC dc = (HDC)wp;
        SetBkColor(dc, kEditBg);
        SetTextColor(dc, kText);
        return (LRESULT)g_editBrush;
    }
    case WM_CTLCOLORLISTBOX: {
        HDC dc = (HDC)wp;
        SetBkColor(dc, kPopup);
        SetTextColor(dc, kText);
        return (LRESULT)g_popupBrush;
    }
    case WM_CTLCOLORSTATIC: {
        HDC dc = (HDC)wp;
        if ((HWND)lp == g_logEdit) {
            SetBkColor(dc, kEditBg);
            SetTextColor(dc, kText);
            return (LRESULT)g_editBrush;
        }
        SetBkColor(dc, kBg);
        SetTextColor(dc, (HWND)lp == g_title ? kHeading : kText);
        return (LRESULT)g_bgBrush;
    }
    case WM_COMMAND:
        if (LOWORD(wp) == ID_CONNECT) {
            wchar_t buf[128] = {};
            GetWindowTextW(g_ipEdit, buf, 128);
            std::wstring w(buf);
            while (!w.empty() && iswspace(w.front())) w.erase(w.begin());
            while (!w.empty() && iswspace(w.back())) w.pop_back();
            {
                std::lock_guard<std::mutex> lk(g_mutex);
                g_wifiHost = ctl::WideToUtf8(w);
            }
            g_wifiRequested = !w.empty();
            if (!w.empty()) {
                SetStatus(L"Connecting to manual IP " + w + L"...");
            }
        } else if (LOWORD(wp) >= ctl::kZoomBase && LOWORD(wp) <= ctl::kResetId) {
            ctl::OnButton(LOWORD(wp));
        } else if (LOWORD(wp) >= ctl::kBaseId && LOWORD(wp) < ctl::kZoomBase) {
            ctl::OnCommand(LOWORD(wp), HIWORD(wp));
        }
        return 0;
    case WM_HSCROLL:
        ctl::OnScroll((HWND)lp, LOWORD(wp));
        return 0;
    case WM_LINK:
        ctl::SetEnabled(wp != 0);
        if (!wp) SetWindowTextW(g_phoneStatus, L"");
        return 0;
    case WM_STATE: {
        std::string j;
        { std::lock_guard<std::mutex> lk(g_mutex); j = g_stateJson; }
        ctl::Update(j);
        g_angle.store(atoi(ctl::Raw(j, "angle").c_str()) & 3);
        g_mirror.store(ctl::Raw(j, "mirror") == "true");
        std::string nt = ctl::Raw(j, "note");
        std::wstring w = L"Phone: " + ctl::Utf8ToWide(ctl::Raw(j, "status"));
        w += L"\r\ncapture " + ctl::Utf8ToWide(ctl::Raw(j, "capFps")) +
             L" fps, encode " + ctl::Utf8ToWide(ctl::Raw(j, "encFps")) +
             L" fps, dropped " + ctl::Utf8ToWide(ctl::Raw(j, "dropped")) +
             L"/s, stream " + ctl::Utf8ToWide(ctl::Raw(j, "encW")) + L"x" + ctl::Utf8ToWide(ctl::Raw(j, "encH")) +
             L"  |  stab: " + ctl::Utf8ToWide(ctl::Raw(j, "stabActive")) +
             L"  |  HDR " + (ctl::Raw(j, "hdrActive") == "true" ? L"on" : L"off") +
             L", low-light " + (ctl::Raw(j, "lowLightActive") == "true" ? L"active" : L"idle");
        if (!nt.empty()) w += L"\r\nNOTE: " + ctl::Utf8ToWide(nt);
        SetWindowTextW(g_phoneStatus, w.c_str());
        return 0;
    }
    case WM_LBUTTONDOWN: {
        int mx = GET_X_LPARAM(lp), my = GET_Y_LPARAM(lp);
        std::vector<uint32_t> px; int pw = 0, ph = 0;
        const int PW = g_pv.right - g_pv.left, PH = g_pv.bottom - g_pv.top;
        if (g_sock.load() != INVALID_SOCKET && g_bridge.GetPreview(px, pw, ph) && pw > 0 && ph > 0) {
            double sc = std::min((double)PW / pw, (double)PH / ph);
            double dw = pw * sc, dh = ph * sc, ox = g_pv.left + (PW - dw) / 2, oy = g_pv.top + (PH - dh) / 2;
            double x = (mx - ox) / dw, y = (my - oy) / dh;
            if (x >= 0 && x <= 1 && y >= 0 && y <= 1) {
                if (g_mirror.load()) x = 1 - x;
                double u = x, v = y;
                int ang = g_angle.load();
                if (ang == 1) { x = v; y = 1 - u; }
                else if (ang == 2) { x = 1 - u; y = 1 - v; }
                else if (ang == 3) { x = 1 - v; y = u; }
                char b[128]; snprintf(b, sizeof(b), "{\"cmd\":\"focus\",\"x\":%.4f,\"y\":%.4f}", x, y);
                SendToPhone(b);
            }
        }
        return 0;
    }
    case WM_STATUS: {
        std::wstring t, all;
        { std::lock_guard<std::mutex> lk(g_mutex); t = g_statusText; for (auto& l : g_log) all += l + L"\r\n"; }
        SetWindowTextW(g_status, t.c_str());
        SetWindowTextW(g_logEdit, all.c_str());
        SendMessage(g_logEdit, EM_LINESCROLL, 0, 100000);
        return 0;
    }
    case WM_TIMER: {
        static DWORD t0 = GetTickCount(); static uint64_t p0 = 0, b0 = 0, d0 = 0, s0 = 0;
        DWORD now = GetTickCount();
        if (now - t0 >= 1000) {
            double dt = (now - t0) / 1000.0;
            uint64_t p = g_rxPackets, b = g_rxBytes, d = g_decoded, s = g_bridge.Sent();
            uint64_t dn = g_decodeN.exchange(0), du = g_decodeUs.exchange(0);
            wchar_t buf[320];
            swprintf(buf, 320, L"PC: receive %.0f fps  %.1f Mbps  |  decode %.0f fps (%.1f ms/frame)  |  virtual cam %.0f fps  |  %s",
                     (p - p0) / dt, (b - b0) * 8.0 / dt / 1e6, (d - d0) / dt, dn ? du / 1000.0 / dn : 0.0, (s - s0) / dt,
                     g_sock.load() != INVALID_SOCKET ? L"linked" : L"no phone");
            SetWindowTextW(g_stats, buf);
            p0 = p; b0 = b; d0 = d; s0 = s; t0 = now;
        }
        InvalidateRect(hwnd, &g_pv, FALSE);
        return 0;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps; HDC dc = BeginPaint(hwnd, &ps);
        DrawEditFrame(dc, g_ipEdit, hwnd);
        DrawEditFrame(dc, g_logEdit, hwnd);
        const int PW = g_pv.right - g_pv.left, PH = g_pv.bottom - g_pv.top;
        if (PW > 0 && PH > 0) {
            std::vector<uint32_t> px; int pw = 0, ph = 0;
            HDC mem = CreateCompatibleDC(dc);
            HBITMAP bmp = CreateCompatibleBitmap(dc, PW, PH);
            HGDIOBJ old = SelectObject(mem, bmp);
            RECT area{ 0, 0, PW, PH };
            FillRect(mem, &area, (HBRUSH)GetStockObject(BLACK_BRUSH));
            if (g_bridge.GetPreview(px, pw, ph)) {
                double sc = std::min((double)PW / pw, (double)PH / ph);
                int dw = (int)(pw * sc), dh = (int)(ph * sc);
                BITMAPINFO bi{}; bi.bmiHeader = { sizeof(BITMAPINFOHEADER), pw, -ph, 1, 32, BI_RGB };
                SetStretchBltMode(mem, HALFTONE);
                StretchDIBits(mem, (PW - dw) / 2, (PH - dh) / 2, dw, dh, 0, 0, pw, ph, px.data(), &bi, DIB_RGB_COLORS, SRCCOPY);
            }
            BitBlt(dc, g_pv.left, g_pv.top, PW, PH, mem, 0, 0, SRCCOPY);
            SelectObject(mem, old); DeleteObject(bmp); DeleteDC(mem);
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_DESTROY: {
        g_run = false;
        SOCKET s = g_sock.exchange(INVALID_SOCKET);
        if (s != INVALID_SOCKET) { shutdown(s, SD_BOTH); closesocket(s); }
        for (HBRUSH b : { g_bgBrush, g_panelBrush, g_editBrush, g_ctrlBrush, g_popupBrush, g_borderBrush, g_trackBrush })
            if (b) DeleteObject(b);
        for (HFONT f : { g_font, g_fontBold, g_fontTitle, g_fontMono })
            if (f) DeleteObject(f);
        PostQuitMessage(0);
        return 0;
    }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    WSADATA wsa; WSAStartup(MAKEWORD(2, 2), &wsa);
    MFStartup(MF_VERSION);
    InitAppDarkMode();

    const bool softcamShipped = GetFileAttributesW((ExeDir() + L"\\softcam.dll").c_str()) != INVALID_FILE_ATTRIBUTES;
    if ((!IsRegistered() || (softcamShipped && !SoftcamOut::Installed())) && !InstallCameraDriver())
        MessageBoxW(nullptr, L"Could not register the CloudeCam camera (admin approval is required once).", L"CloudeCam", MB_ICONWARNING);

    WNDCLASSW wc{};
    wc.lpfnWndProc = WndProc; wc.hInstance = inst; wc.lpszClassName = L"CloudeCamWnd";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW); wc.hbrBackground = nullptr;
    wc.hIcon = LoadIcon(nullptr, IDI_APPLICATION);
    RegisterClassW(&wc);
    WNDCLASSW pc{};
    pc.lpfnWndProc = PanelProc; pc.hInstance = inst; pc.lpszClassName = L"CloudeCamPanel";
    pc.hCursor = LoadCursor(nullptr, IDC_ARROW); pc.hbrBackground = nullptr;
    RegisterClassW(&pc);

    g_sc = GetDpiForSystem() / 96.0;
    g_hwnd = CreateWindowW(L"CloudeCamWnd", L"CloudeCam - iPhone camera", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                           CW_USEDEFAULT, CW_USEDEFAULT, S(1420), S(860), nullptr, nullptr, inst, nullptr);
    ShowWindow(g_hwnd, show);

    g_bridge.Start();
    if (SoftcamOut::Installed()) g_softcam.Start(&g_bridge);
    if (!StartVirtualCamera()) SetStatus(L"Virtual camera failed to start (needs Windows 11 and the registered DLL)");
    std::thread net(NetworkThread);

    MSG m;
    while (GetMessage(&m, nullptr, 0, 0)) { TranslateMessage(&m); DispatchMessage(&m); }

    g_run = false;
    if (g_vcam) { g_vcam->Remove(); g_vcam.Reset(); }
    g_softcam.Stop();
    g_bridge.Stop();
    if (net.joinable()) net.join();
    return 0;
}
