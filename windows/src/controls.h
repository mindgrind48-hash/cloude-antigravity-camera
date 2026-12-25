#pragma once
// PC-side mirror of every iPhone control. The phone sends a JSON state snapshot (packet type 4);
// the UI here reflects it and sends {"cmd":"set","key":..,"value":..} back when the user changes something.
#include <windows.h>
#include <commctrl.h>
#include <functional>
#include <string>
#include <vector>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>

namespace ctl {

inline std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    if (n <= 0) return std::wstring(s.begin(), s.end());
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

inline std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return "";
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

inline std::string DecodeJsonString(const std::string& j, size_t startQuote, size_t* endPos = nullptr) {
    std::string out;
    size_t i = startQuote + 1;
    for (; i < j.size() && j[i] != '"'; ++i) {
        if (j[i] == '\\' && i + 1 < j.size()) {
            char e = j[++i];
            switch (e) {
            case 'n': out += '\n'; break;
            case 'r': out += '\r'; break;
            case 't': out += '\t'; break;
            case 'b': out += '\b'; break;
            case 'f': out += '\f'; break;
            case 'u':
                if (i + 4 < j.size()) {
                    unsigned cp = 0;
                    for (int k = 1; k <= 4; ++k) {
                        char c = j[i + k];
                        cp <<= 4;
                        if (c >= '0' && c <= '9') cp |= (unsigned)(c - '0');
                        else if (c >= 'a' && c <= 'f') cp |= (unsigned)(c - 'a' + 10);
                        else if (c >= 'A' && c <= 'F') cp |= (unsigned)(c - 'A' + 10);
                    }
                    i += 4;
                    if (cp < 0x80) out += (char)cp;
                    else if (cp < 0x800) {
                        out += (char)(0xC0 | (cp >> 6));
                        out += (char)(0x80 | (cp & 0x3F));
                    } else {
                        out += (char)(0xE0 | (cp >> 12));
                        out += (char)(0x80 | ((cp >> 6) & 0x3F));
                        out += (char)(0x80 | (cp & 0x3F));
                    }
                }
                break;
            default: out += e; break;
            }
        } else {
            out += j[i];
        }
    }
    if (endPos) *endPos = i;
    return out;
}

// ---- top-level JSON field lookup (ignores keys occurring inside string values) ----
inline std::string Raw(const std::string& j, const char* key) {
    size_t i = 0;
    while (i < j.size() && isspace((unsigned char)j[i])) ++i;
    if (i >= j.size() || j[i] != '{') return "";
    ++i;
    int depth = 1;
    while (i < j.size() && depth > 0) {
        while (i < j.size() && (isspace((unsigned char)j[i]) || j[i] == ',')) ++i;
        if (i >= j.size()) break;
        if (j[i] == '}') { --depth; ++i; continue; }
        if (j[i] != '"') { ++i; continue; }

        size_t keyEnd = i;
        std::string curKey = DecodeJsonString(j, i, &keyEnd);
        i = keyEnd + 1;
        while (i < j.size() && (isspace((unsigned char)j[i]) || j[i] == ':')) ++i;
        if (i >= j.size()) break;

        size_t valStart = i;
        std::string decoded;
        if (j[i] == '"') {
            size_t endQ = i;
            decoded = DecodeJsonString(j, i, &endQ);
            i = endQ + 1;
            if (depth == 1 && curKey == key) return decoded;
        } else if (j[i] == '[' || j[i] == '{') {
            char openC = j[i], closeC = (openC == '[') ? ']' : '}';
            int d = 0; bool inStr = false;
            for (; i < j.size(); ++i) {
                if (inStr) {
                    if (j[i] == '\\') { ++i; continue; }
                    if (j[i] == '"') inStr = false;
                } else {
                    if (j[i] == '"') inStr = true;
                    else if (j[i] == openC) ++d;
                    else if (j[i] == closeC && --d == 0) { ++i; break; }
                }
            }
            if (depth == 1 && curKey == key) return j.substr(valStart, i - valStart);
        } else {
            size_t e = j.find_first_of(",}", i);
            size_t endIdx = (e == std::string::npos) ? j.size() : e;
            std::string prim = j.substr(valStart, endIdx - valStart);
            while (!prim.empty() && isspace((unsigned char)prim.back())) prim.pop_back();
            i = endIdx;
            if (depth == 1 && curKey == key) return prim;
        }
    }
    return "";
}

inline std::vector<std::string> Arr(const std::string& raw) {
    std::vector<std::string> v;
    if (raw.size() < 2 || raw.front() != '[') return v;
    size_t i = 1;
    while (i < raw.size()) {
        while (i < raw.size() && (isspace((unsigned char)raw[i]) || raw[i] == ',')) ++i;
        if (i >= raw.size() || raw[i] == ']') break;
        if (raw[i] == '"') {
            size_t endQ = i;
            v.push_back(DecodeJsonString(raw, i, &endQ));
            i = endQ + 1;
        } else {
            size_t e = raw.find_first_of(",]", i);
            size_t endIdx = (e == std::string::npos) ? raw.size() : e;
            std::string item = raw.substr(i, endIdx - i);
            while (!item.empty() && isspace((unsigned char)item.back())) item.pop_back();
            if (!item.empty()) v.push_back(item);
            i = endIdx;
        }
    }
    return v;
}

enum Kind { CHECK, COMBO, SLIDER };

struct Item {
    Kind kind;
    const char* key;
    const wchar_t* label;
    double lo = 0, hi = 1;
    const char* loKey = nullptr;
    const char* hiKey = nullptr;
    const char* optsKey = nullptr;
    const char* labelsKey = nullptr;
    std::vector<std::string> fixed;
    bool sendIndex = false;
    int col = 0;
    HWND h = nullptr, val = nullptr;
    std::vector<std::string> values;
    double curLo = 0, curHi = 1;
    DWORD lastSend = 0;
};

inline std::vector<Item>& Items() {
    static std::vector<Item> v = [] {
        std::vector<Item> t;
        auto chk = [&](const char* k, const wchar_t* l, int col) { Item i{CHECK, k, l}; i.col = col; t.push_back(i); };
        auto sld = [&](const char* k, const wchar_t* l, double lo, double hi, int col, const char* lk = nullptr, const char* hk = nullptr) {
            Item i{SLIDER, k, l}; i.lo = lo; i.hi = hi; i.loKey = lk; i.hiKey = hk; i.col = col; t.push_back(i); };
        auto cmb = [&](const char* k, const wchar_t* l, int col, const char* opts, const char* labels, std::vector<std::string> fixed, bool idx) {
            Item i{COMBO, k, l}; i.optsKey = opts; i.labelsKey = labels; i.fixed = fixed; i.sendIndex = idx; i.col = col; t.push_back(i); };
        // column 0: camera
        cmb("lens", L"Lens", 0, "lenses", nullptr, {}, false);
        chk("cinematic", L"Cinematic video (background blur)", 0);
        cmb("mode", L"Resolution", 0, "modes", "modeLabels", {}, false);
        cmb("fps", L"Frame rate", 0, "fpsOptions", nullptr, {}, false);
        cmb("codec", L"Codec", 0, nullptr, nullptr, {"HEVC", "H.264"}, false);
        chk("autoBitrate", L"Auto bitrate", 0);
        sld("bitrate", L"Bitrate (Mbps)", 4, 200, 0);
        cmb("stab", L"Stabilization", 0, nullptr, nullptr, {"Off (lowest latency)", "Low Latency", "Standard", "Cinematic", "Cinematic Extended", "Cinematic Ext. Enhanced", "Preview Optimized", "Auto"}, true);
        sld("zoom", L"Zoom", 0.5, 10, 0, "zMin", "zMax");
        sld("aperture", L"Aperture (f/)", 1.4, 16, 0, "apMin", "apMax");
        sld("torchPct", L"Flash brightness %", 0, 100, 0);
        chk("lowLight", L"Low-light boost", 0);
        chk("hdr", L"Video HDR", 0);
        chk("centerStage", L"Center Stage (front)", 0);
        cmb("angle", L"Rotate picture", 0, nullptr, nullptr, {"0° (normal)", "90°", "180°", "270°"}, true);
        cmb("crop", L"Front crop", 0, nullptr, nullptr, {"16:9 wide", "9:16 tall", "1:1 square", "4:3", "3:4"}, true);
        chk("mirror", L"Mirror", 0);
        // column 1: exposure + look
        sld("ev", L"Exposure comp. (EV)", -3, 3, 1);
        chk("manualExp", L"Manual exposure", 1);
        sld("iso", L"ISO", 25, 3200, 1);
        sld("shutter", L"Shutter 1/x", 30, 1000, 1);
        chk("manualFocus", L"Manual focus", 1);
        sld("focus", L"Focus position", 0, 1, 1);
        chk("manualWB", L"Manual white balance", 1);
        sld("kelvin", L"White balance (K)", 2500, 8000, 1);
        cmb("bg", L"Background", 1, nullptr, nullptr, {"Off", "Blur", "Replace", "Green key"}, false);
        sld("blur", L"Background blur", 4, 50, 1);
        sld("bright", L"Brightness", -0.5, 0.5, 1);
        sld("sat", L"Saturation", 0, 2, 1);
        sld("contrast", L"Contrast", 0.5, 1.8, 1);
        sld("sharp", L"Sharpness", 0, 2, 1);
        chk("lockExposure", L"Lock exposure (AE)", 1);
        chk("lockFocus", L"Lock focus (AF)", 1);
        chk("dim", L"Blank phone screen now", 1);
        chk("autoDim", L"Auto blank after 1 min (PC linked)", 1);
        return t;
    }();
    return v;
}

inline std::function<void(const std::string&)> g_send;
constexpr int kBaseId = 3000;

inline std::string Num(double d) { char b[64]; snprintf(b, sizeof(b), "%.4g", d); return b; }

inline void Send(const Item& it, const std::string& jsonValue) {
    if (g_send) g_send(std::string("{\"cmd\":\"set\",\"key\":\"") + it.key + "\",\"value\":" + jsonValue + "}");
}

inline std::vector<HWND> g_headings;
constexpr int kZoomBase = 4001;
constexpr int kResetId = 4010;
inline constexpr double kZoomPresets[5] = { 0.5, 1, 2, 3, 5 };
inline HWND g_extra[6] = {};

// Builds the whole control list as one scrollable column. Returns the content height (px).
inline int Create(HWND panel, HINSTANCE inst, double sc, int panelW) {
    INITCOMMONCONTROLSEX ic{ sizeof(ic), ICC_BAR_CLASSES };
    InitCommonControlsEx(&ic);
    auto S = [&](int v) { return (int)(v * sc + 0.5); };
    const int pad = S(18), labelW = S(136), ctlX = pad + labelW, valW = S(52);
    int y = S(14), idx = 0, lastCol = -1;
    for (auto& it : Items()) {
        if (it.col != lastCol) {
            lastCol = it.col;
            if (it.col == 1) y += S(10);
            HWND hd = CreateWindowW(L"STATIC", it.col == 0 ? L"CAMERA" : L"EXPOSURE, FOCUS & LOOK", WS_CHILD | WS_VISIBLE, pad, y, panelW - 2 * pad, S(22), panel, nullptr, inst, nullptr);
            g_headings.push_back(hd);
            y += S(30);
        }
        HMENU id = (HMENU)(INT_PTR)(kBaseId + idx++);
        if (it.kind == CHECK) {
            it.h = CreateWindowW(L"BUTTON", it.label, WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, pad, y, panelW - 2 * pad, S(24), panel, id, inst, nullptr);
        } else if (it.kind == COMBO) {
            CreateWindowW(L"STATIC", it.label, WS_CHILD | WS_VISIBLE, pad, y + S(4), labelW, S(22), panel, nullptr, inst, nullptr);
            // Owner-drawn ComboBox guarantees zero white background/border artifacts on any Windows 10/11 build.
            it.h = CreateWindowW(L"COMBOBOX", L"", WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | CBS_OWNERDRAWFIXED | CBS_HASSTRINGS | WS_VSCROLL,
                                 ctlX, y, panelW - ctlX - pad, S(300), panel, id, inst, nullptr);
            SendMessageW(it.h, CB_SETITEMHEIGHT, (WPARAM)-1, S(22));
            SendMessageW(it.h, CB_SETITEMHEIGHT, 0, S(24));
            for (auto& f : it.fixed) {
                it.values.push_back(f);
                std::wstring w = Utf8ToWide(f);
                SendMessageW(it.h, CB_ADDSTRING, 0, (LPARAM)w.c_str());
            }
        } else {
            CreateWindowW(L"STATIC", it.label, WS_CHILD | WS_VISIBLE, pad, y + S(4), labelW, S(22), panel, nullptr, inst, nullptr);
            it.h = CreateWindowW(TRACKBAR_CLASSW, L"", WS_CHILD | WS_VISIBLE | TBS_HORZ | TBS_NOTICKS, ctlX, y, panelW - ctlX - pad - valW, S(26), panel, id, inst, nullptr);
            SendMessageW(it.h, TBM_SETRANGE, TRUE, MAKELONG(0, 1000));
            it.val = CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_RIGHT, panelW - pad - valW, y + S(4), valW, S(22), panel, nullptr, inst, nullptr);
            it.curLo = it.lo; it.curHi = it.hi;
        }
        EnableWindow(it.h, FALSE);
        y += S(32);
        if (std::string(it.key) == "zoom") {
            const wchar_t* names[5] = { L"0.5x", L"1x", L"2x", L"3x", L"5x" };
            int bw = (panelW - ctlX - pad - S(4) * 4) / 5;
            for (int i = 0; i < 5; ++i)
                g_extra[i] = CreateWindowW(L"BUTTON", names[i], WS_CHILD | WS_VISIBLE | WS_DISABLED | BS_OWNERDRAW, ctlX + i * (bw + S(4)), y, bw, S(26), panel, (HMENU)(INT_PTR)(kZoomBase + i), inst, nullptr);
            y += S(34);
        }
    }
    y += S(8);
    g_extra[5] = CreateWindowW(L"BUTTON", L"Reset all adjustments", WS_CHILD | WS_VISIBLE | WS_DISABLED | BS_OWNERDRAW, pad, y, panelW - 2 * pad, S(32), panel, (HMENU)(INT_PTR)kResetId, inst, nullptr);
    y += S(32) + S(24);
    return y;
}

inline void OnButton(int id) {
    if (!g_send) return;
    if (id >= kZoomBase && id < kZoomBase + 5) {
        SetFocus(nullptr);
        g_send(std::string("{\"cmd\":\"set\",\"key\":\"zoom\",\"value\":") + Num(kZoomPresets[id - kZoomBase]) + "}");
    } else if (id == kResetId) {
        SetFocus(nullptr);
        g_send("{\"cmd\":\"reset\"}");
    }
}

inline void SetEnabled(bool on) {
    for (auto& it : Items()) {
        if (it.h) { EnableWindow(it.h, on); InvalidateRect(it.h, nullptr, TRUE); }
        if (it.val) InvalidateRect(it.val, nullptr, TRUE);
    }
    for (HWND h : g_extra) if (h) { EnableWindow(h, on); InvalidateRect(h, nullptr, TRUE); }
}

inline void Update(const std::string& j) {
    for (auto& it : Items()) {
        if (!it.h) continue;
        bool focused = GetFocus() == it.h;
        std::string raw = Raw(j, it.key);
        if (it.kind == CHECK) {
            if (!raw.empty() && !focused) {
                LRESULT want = (raw == "true") ? BST_CHECKED : BST_UNCHECKED;
                if (SendMessageW(it.h, BM_GETCHECK, 0, 0) != want) {
                    SendMessageW(it.h, BM_SETCHECK, want, 0);
                    InvalidateRect(it.h, nullptr, TRUE);
                }
            }
        } else if (it.kind == COMBO) {
            if (it.optsKey) {
                auto opts = Arr(Raw(j, it.optsKey));
                auto lbl = it.labelsKey ? Arr(Raw(j, it.labelsKey)) : std::vector<std::string>();
                if (opts != it.values && !opts.empty()) {
                    it.values = opts;
                    SendMessageW(it.h, CB_RESETCONTENT, 0, 0);
                    for (size_t i = 0; i < opts.size(); ++i) {
                        std::string t = (it.labelsKey && i < lbl.size()) ? (lbl[i] + "  " + opts[i]) : opts[i];
                        std::wstring w = Utf8ToWide(t);
                        SendMessageW(it.h, CB_ADDSTRING, 0, (LPARAM)w.c_str());
                    }
                }
            }
            if (!raw.empty() && !focused) {
                int sel = -1;
                if (it.sendIndex) sel = atoi(raw.c_str());
                else for (size_t i = 0; i < it.values.size(); ++i) {
                    if (it.values[i] == raw || (atof(it.values[i].c_str()) == atof(raw.c_str()) && isdigit((unsigned char)raw[0]) && isdigit((unsigned char)it.values[i][0]))) {
                        sel = (int)i; break;
                    }
                }
                if (sel >= 0 && SendMessageW(it.h, CB_GETCURSEL, 0, 0) != sel) {
                    SendMessageW(it.h, CB_SETCURSEL, sel, 0);
                    InvalidateRect(it.h, nullptr, TRUE);
                }
            }
        } else {
            if (it.loKey && it.hiKey) {
                double lo = atof(Raw(j, it.loKey).c_str()), hi = atof(Raw(j, it.hiKey).c_str());
                if (hi > lo) { it.curLo = lo; it.curHi = hi; }
            }
            if (!raw.empty() && !focused) {
                double v = atof(raw.c_str());
                double f = (it.curHi > it.curLo) ? (v - it.curLo) / (it.curHi - it.curLo) : 0;
                int pos = (int)(std::max(0.0, std::min(1.0, f)) * 1000);
                if (SendMessageW(it.h, TBM_GETPOS, 0, 0) != pos) {
                    SendMessageW(it.h, TBM_SETPOS, TRUE, (LPARAM)pos);
                }
                wchar_t b[32]; swprintf(b, 32, L"%.4g", v);
                SetWindowTextW(it.val, b);
            }
        }
    }
}

inline Item* ById(int id) {
    int i = id - kBaseId;
    auto& v = Items();
    return (i >= 0 && i < (int)v.size()) ? &v[i] : nullptr;
}

inline void OnCommand(int id, int code) {
    Item* it = ById(id);
    if (!it) return;
    if (it->kind == CHECK && code == BN_CLICKED) {
        Send(*it, SendMessageW(it->h, BM_GETCHECK, 0, 0) == BST_CHECKED ? "true" : "false");
        InvalidateRect(it->h, nullptr, TRUE);
    } else if (it->kind == COMBO && code == CBN_SELCHANGE) {
        int sel = (int)SendMessageW(it->h, CB_GETCURSEL, 0, 0);
        if (sel < 0 || sel >= (int)it->values.size()) return;
        const std::string& v = it->values[sel];
        if (it->sendIndex) Send(*it, std::to_string(sel));
        else if (!v.empty() && isdigit((unsigned char)v[0]) && v.find('x') == std::string::npos) Send(*it, v);
        else Send(*it, "\"" + v + "\"");
        InvalidateRect(it->h, nullptr, TRUE);
    }
}

inline bool OnScroll(HWND h, int code) {
    for (auto& it : Items()) {
        if (it.h != h) continue;
        DWORD now = GetTickCount();
        if (code != TB_ENDTRACK && now - it.lastSend < 50) return true;
        it.lastSend = now;
        double f = SendMessageW(h, TBM_GETPOS, 0, 0) / 1000.0;
        double v = it.curLo + (it.curHi - it.curLo) * f;
        if (it.curHi - it.curLo > 100) v = (double)(long)(v + 0.5);
        Send(it, Num(v));
        wchar_t b[32]; swprintf(b, 32, L"%.4g", v);
        SetWindowTextW(it.val, b);
        InvalidateRect(h, nullptr, FALSE);
        return true;
    }
    return false;
}

}  // namespace ctl
