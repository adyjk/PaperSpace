#pragma once

#include <windows.h>
#include <wrl/client.h>

#include <cstdarg>
#include <cstdio>
#include <cwchar>
#include <string>
#include <string_view>

namespace ps {

template <class T>
using ComPtr = Microsoft::WRL::ComPtr<T>;

// ---------------------------------------------------------------------------
// Logging: OutputDebugString + 追加写 exe 同目录的 paperspace.log
// ---------------------------------------------------------------------------
inline void LogLine(std::wstring_view msg) {
    std::wstring line(msg.begin(), msg.end());
    line.push_back(L'\n');
    OutputDebugStringW(line.c_str());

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
                // _SH_DENYNO: 允许进程运行时从外部读取日志
                file = _wfsopen(path.c_str(), L"a, ccs=UTF-8", _SH_DENYNO);
            }
        }
    }
    if (file) {
        fputws(line.c_str(), file);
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