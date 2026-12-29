#pragma once

#include <windows.h>
#include <wrl/client.h>

#include <cstdarg>
#include <cstdio>
#include <cwchar>
#include <deque>
#include <mutex>
#include <string>
#include <string_view>

namespace ps {

template <class T>
using ComPtr = Microsoft::WRL::ComPtr<T>;

// ---------------------------------------------------------------------------
// Logging: OutputDebugString + 追加写 exe 同目录的 paperspace.log
// 同时保留最近 12 行原文，供看门狗卡死时落盘（selfcheck B）。
// ---------------------------------------------------------------------------
inline std::mutex& LogMutex() { static std::mutex m; return m; }
inline std::deque<std::wstring>& LogRing() { static std::deque<std::wstring> r; return r; }

inline std::wstring RecentLogLines() {
    std::lock_guard<std::mutex> lk(LogMutex());
    std::wstring out;
    for (const auto& s : LogRing()) { out += s; out += L"\n"; }
    return out;
}

inline std::wstring TimestampPrefix() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t buf[32];
    swprintf_s(buf, L"%02u:%02u:%02u.%03u ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    return buf;
}

inline void LogLine(std::wstring_view msg) {
    std::wstring line(msg.begin(), msg.end());
    std::lock_guard<std::mutex> lk(LogMutex());
    {
        auto& ring = LogRing();
        ring.push_back(line);
        if (ring.size() > 12) ring.pop_front();
    }
    // 行首时间戳：出问题（未响应/被 Windows 关掉）时能和事件查看器、watchdog_*.log 的时间对齐。
    std::wstring nl = TimestampPrefix();
    nl += line;
    nl.push_back(L'\n');
    OutputDebugStringW(nl.c_str());

    static FILE* file = nullptr;
    static bool tried = false;
    if (!tried) {
        tried = true;
        wchar_t exePath[MAX_PATH] = {};
        if (GetModuleFileNameW(nullptr, exePath, MAX_PATH)) {
            std::wstring path(exePath);
            const auto slash = path.find_last_of(L'\\');
            if (slash != std::wstring::npos) {
                path.resize(slash + 1);
                path += L"paperspace.log";
                // 无上限追加会涨到几百 MB（实测 207 MB / 333 万行）；超过 64 MB 时滚成 .1
                WIN32_FILE_ATTRIBUTE_DATA fad{};
                if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad) &&
                    fad.nFileSizeHigh == 0 && fad.nFileSizeLow > (64u << 20)) {
                    MoveFileExW(path.c_str(), (path + L".1").c_str(), MOVEFILE_REPLACE_EXISTING);
                }
                // _SH_DENYNO: 允许进程运行时从外部读取日志
                file = _wfsopen(path.c_str(), L"a, ccs=UTF-8", _SH_DENYNO);
            }
        }
    }
    if (file) {
        fputws(nl.c_str(), file);
        fflush(file);
    }
}

inline void Logf(const wchar_t* fmt, ...) {
    wchar_t buf[1024];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(buf, _countof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);
    LogLine(buf);
}

// 把 HRESULT 转成可读文本用于日志
inline void LogHr(const wchar_t* what, HRESULT hr) {
    Logf(L"%s failed: hr=0x%08X", what, static_cast<unsigned>(hr));
}

}  // namespace ps