#include "screenshot.h"

#include <shlobj.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstring>
#include <cwctype>
#include <cstdio>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace ps {

std::wstring SafeFilenamePart(const std::wstring& text) {
    std::wstring out;
    const size_t maxLen = 40;
    for (wchar_t ch : text) {
        if (ch < 0x20 || ch == L'<' || ch == L'>' || ch == L':' || ch == L'"' ||
            ch == L'/' || ch == L'\\' || ch == L'|' || ch == L'?' || ch == L'*')
            ch = L'_';
        if (out.size() >= maxLen) break;
        out.push_back(ch);
    }
    // 去掉首尾空格和点，避免 Windows 非法文件名
    while (!out.empty() && (out.back() == L' ' || out.back() == L'.')) out.pop_back();
    while (!out.empty() && (out.front() == L' ' || out.front() == L'.')) out.erase(out.begin());
    if (out.empty()) out = L"window";
    return out;
}

std::wstring ScreenshotDirectory() {
    PWSTR pictures = nullptr;
    std::wstring dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Pictures, 0, nullptr, &pictures)) && pictures) {
        dir = pictures;
        CoTaskMemFree(pictures);
        dir += L"\\PaperSpace";
    } else {
        wchar_t tmp[MAX_PATH]{};
        const DWORD n = GetTempPathW(MAX_PATH, tmp);
        dir.assign(tmp, n);
        if (!dir.empty() && dir.back() != L'\\') dir.push_back(L'\\');
        dir += L"PaperSpace";
    }
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

std::wstring MakeScreenshotPath(const std::wstring& safePrefix) {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t stamp[64]{};
    swprintf_s(stamp, L"%04u%02u%02u_%02u%02u%02u_%03u",
               st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    std::wstring path = ScreenshotDirectory();
    path += L"\\";
    path += safePrefix.empty() ? L"shot" : safePrefix;
    path += L"_";
    path += stamp;
    path += L".png";
    return path;
}

bool SaveBgraToPng(const std::wstring& path, const uint8_t* bgra, UINT width, UINT height, UINT pitch) {
    if (!bgra || width == 0 || height == 0 || pitch < width * 4) return false;

    ComPtr<IWICImagingFactory> factory;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&factory));
    if (FAILED(hr) || !factory) return false;

    ComPtr<IWICStream> stream;
    hr = factory->CreateStream(&stream);
    if (FAILED(hr)) return false;
    hr = stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE);
    if (FAILED(hr)) return false;

    ComPtr<IWICBitmapEncoder> encoder;
    hr = factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder);
    if (FAILED(hr)) return false;
    hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
    if (FAILED(hr)) return false;

    ComPtr<IWICBitmapFrameEncode> frame;
    hr = encoder->CreateNewFrame(&frame, nullptr);
    if (FAILED(hr)) return false;
    hr = frame->Initialize(nullptr);
    if (FAILED(hr)) return false;
    hr = frame->SetSize(width, height);
    if (FAILED(hr)) return false;

    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    hr = frame->SetPixelFormat(&fmt);
    if (FAILED(hr)) return false;
    // PNG 编码器对 32bppBGRA 直接支持；若驱动换格式则退回 24bppBGR（丢弃 alpha）
    if (fmt != GUID_WICPixelFormat32bppBGRA) {
        if (fmt != GUID_WICPixelFormat24bppBGR) return false;
        std::vector<uint8_t> bgr(static_cast<size_t>(width) * 3 * height);
        for (UINT y = 0; y < height; ++y) {
            const uint8_t* src = bgra + static_cast<size_t>(y) * pitch;
            uint8_t* dst = bgr.data() + static_cast<size_t>(y) * width * 3;
            for (UINT x = 0; x < width; ++x) {
                dst[x * 3 + 0] = src[x * 4 + 0];
                dst[x * 3 + 1] = src[x * 4 + 1];
                dst[x * 3 + 2] = src[x * 4 + 2];
            }
        }
        hr = frame->WritePixels(height, width * 3, static_cast<UINT>(bgr.size()), bgr.data());
    } else {
        hr = frame->WritePixels(height, pitch, static_cast<UINT>(static_cast<size_t>(pitch) * height),
                                const_cast<BYTE*>(reinterpret_cast<const BYTE*>(bgra)));
    }
    if (FAILED(hr)) return false;

    hr = frame->Commit();
    if (FAILED(hr)) return false;
    hr = encoder->Commit();
    return SUCCEEDED(hr);
}

bool CopyBgraToClipboard(HWND owner, const uint8_t* bgra, UINT width, UINT height, UINT pitch) {
    if (!bgra || width == 0 || height == 0 || pitch < width * 4) return false;
    if (!OpenClipboard(owner)) return false;
    EmptyClipboard();

    const SIZE_T rowBytes = static_cast<SIZE_T>(width) * 4;
    const SIZE_T total = sizeof(BITMAPINFOHEADER) + rowBytes * height;
    HGLOBAL hmem = GlobalAlloc(GMEM_MOVEABLE, total);
    bool ok = false;
    if (hmem) {
        auto* bi = static_cast<BITMAPINFOHEADER*>(GlobalLock(hmem));
        if (bi) {
            std::memset(bi, 0, sizeof(BITMAPINFOHEADER));
            bi->biSize = sizeof(BITMAPINFOHEADER);
            bi->biWidth = static_cast<LONG>(width);
            bi->biHeight = static_cast<LONG>(height);   // CF_DIB：正高度 = bottom-up
            bi->biPlanes = 1;
            bi->biBitCount = 32;
            bi->biCompression = BI_RGB;
            bi->biSizeImage = static_cast<DWORD>(rowBytes * height);
            uint8_t* dst = reinterpret_cast<uint8_t*>(bi + 1);
            for (UINT y = 0; y < height; ++y) {
                std::memcpy(dst + static_cast<size_t>(height - 1 - y) * rowBytes,
                            bgra + static_cast<size_t>(y) * pitch, rowBytes);
            }
            GlobalUnlock(hmem);
            if (SetClipboardData(CF_DIB, hmem)) {
                ok = true;
            } else {
                GlobalFree(hmem);
            }
        } else {
            GlobalFree(hmem);
        }
    }
    CloseClipboard();
    return ok;
}

}  // namespace ps