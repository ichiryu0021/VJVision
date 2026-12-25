// UTF-8 <-> filesystem path helpers. All strings stored in the DB / QML /
// JSON are UTF-8. On Windows, std::filesystem's narrow-string API uses the
// ANSI codepage and mangles non-ASCII paths, so always cross through
// u8path()/u8string() or explicit wide conversion.
//
// macOS port (VJVision 3.0): the Win32 branch below is byte-for-byte the
// original behaviour; POSIX builds get equivalent UTF-8 helpers built on
// std::filesystem plus a small stdio opener so callers do not need
// _wfopen_s / wide strings.
#pragma once
#include <filesystem>
#include <string>

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cstdio>
#include <cstring>

namespace vj::pathutil {

inline std::wstring utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

inline std::string wideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(),
                                nullptr, 0, nullptr, nullptr);
    std::string s(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(),
                        s.data(), n, nullptr, nullptr);
    return s;
}

inline std::filesystem::path fromUtf8(const std::string& s) {
    return std::filesystem::u8path(s);
}

inline std::string toUtf8(const std::filesystem::path& p) {
    return wideToUtf8(p.wstring());
}

// Open a UTF-8 path with stdio (Windows: wide path, original _wfopen_s
// semantics). Returns nullptr on failure.
inline FILE* fopenUtf8(const std::string& path, const char* mode) {
    std::wstring wmode(mode, mode + std::strlen(mode));
    FILE* f = nullptr;
    if (_wfopen_s(&f, utf8ToWide(path).c_str(), wmode.c_str()) != 0) return nullptr;
    return f;
}

} // namespace vj::pathutil

#else // !_WIN32  (macOS / POSIX)

#include <cstdio>
#include <cstring>

namespace vj::pathutil {

// POSIX wchar_t is UTF-32; these two exist so shared code keeps building
// unchanged, though the macOS call sites use narrow UTF-8 paths directly.
inline std::wstring utf8ToWide(const std::string& s) {
    std::wstring out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        unsigned char c = (unsigned char)s[i];
        unsigned int cp = 0;
        size_t extra = 0;
        if (c < 0x80) { cp = c; extra = 0; }
        else if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; extra = 1; }
        else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; extra = 2; }
        else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; extra = 3; }
        else { out.push_back((wchar_t)0xFFFD); ++i; continue; }
        if (i + extra >= s.size()) { out.push_back((wchar_t)0xFFFD); break; }
        bool ok = true;
        for (size_t k = 1; k <= extra; ++k) {
            unsigned char cc = (unsigned char)s[i + k];
            if ((cc & 0xC0) != 0x80) { ok = false; break; }
            cp = (cp << 6) | (cc & 0x3F);
        }
        if (!ok) { out.push_back((wchar_t)0xFFFD); ++i; continue; }
        out.push_back((wchar_t)cp);
        i += extra + 1;
    }
    return out;
}

inline std::string wideToUtf8(const std::wstring& w) {
    std::string out;
    out.reserve(w.size());
    for (wchar_t wc : w) {
        unsigned int cp = (unsigned int)wc;
        if (cp < 0x80) out.push_back((char)cp);
        else if (cp < 0x800) {
            out.push_back((char)(0xC0 | (cp >> 6)));
            out.push_back((char)(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back((char)(0xE0 | (cp >> 12)));
            out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back((char)(0x80 | (cp & 0x3F)));
        } else {
            out.push_back((char)(0xF0 | (cp >> 18)));
            out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back((char)(0x80 | (cp & 0x3F)));
        }
    }
    return out;
}

inline std::filesystem::path fromUtf8(const std::string& s) {
    return std::filesystem::path(s);
}

inline std::string toUtf8(const std::filesystem::path& p) {
    return p.u8string();
}

// Open a UTF-8 path with stdio (POSIX paths are byte strings, so fopen is
// already UTF-8 clean).
inline FILE* fopenUtf8(const std::string& path, const char* mode) {
    return std::fopen(path.c_str(), mode);
}

} // namespace vj::pathutil

#endif // _WIN32
