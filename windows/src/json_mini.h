#pragma once
#include <windows.h>
#include <string>
#include <vector>
#include <cctype>
#include <cstdio>
#include <cstdlib>

namespace js {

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

inline std::string Escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default: out += (char)c; break;
        }
    }
    return out;
}

inline std::string DecodeString(const std::string& j, size_t startQuote, size_t* endPos = nullptr) {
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
                    else if (cp < 0x800) { out += (char)(0xC0 | (cp >> 6)); out += (char)(0x80 | (cp & 0x3F)); }
                    else { out += (char)(0xE0 | (cp >> 12)); out += (char)(0x80 | ((cp >> 6) & 0x3F)); out += (char)(0x80 | (cp & 0x3F)); }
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
        std::string curKey = DecodeString(j, i, &keyEnd);
        i = keyEnd + 1;
        while (i < j.size() && (isspace((unsigned char)j[i]) || j[i] == ':')) ++i;
        if (i >= j.size()) break;
        size_t valStart = i;
        if (j[i] == '"') {
            size_t endQ = i;
            std::string dec = DecodeString(j, i, &endQ);
            i = endQ + 1;
            if (depth == 1 && curKey == key) return dec;
        } else if (j[i] == '[' || j[i] == '{') {
            char openC = j[i], closeC = (openC == '[') ? ']' : '}';
            int d = 0; bool inStr = false;
            for (; i < j.size(); ++i) {
                if (inStr) { if (j[i] == '\\') { ++i; continue; } if (j[i] == '"') inStr = false; }
                else { if (j[i] == '"') inStr = true; else if (j[i] == openC) ++d; else if (j[i] == closeC && --d == 0) { ++i; break; } }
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
            v.push_back(DecodeString(raw, i, &endQ));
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

inline bool Bool(const std::string& j, const char* k, bool def = false) {
    auto r = Raw(j, k);
    if (r == "true" || r == "1") return true;
    if (r == "false" || r == "0") return false;
    return def;
}
inline int Int(const std::string& j, const char* k, int def = 0) {
    auto r = Raw(j, k);
    return r.empty() ? def : atoi(r.c_str());
}
inline float Float(const std::string& j, const char* k, float def = 0.0f) {
    auto r = Raw(j, k);
    return r.empty() ? def : (float)atof(r.c_str());
}

}  // namespace js
