#pragma once

#include <windows.h>

#include <cstdint>
#include <string>

namespace ps {

// 场景截图：保存 PNG 到 图片\PaperSpace\ 并写入剪贴板。
std::wstring ScreenshotDirectory();
std::wstring MakeScreenshotPath(const std::wstring& safePrefix);
std::wstring SafeFilenamePart(const std::wstring& text);

// bgra 为 top-down 紧密行（pitch 为每行字节数，通常 width*4）。
bool SaveBgraToPng(const std::wstring& path, const uint8_t* bgra, UINT width, UINT height, UINT pitch);
bool CopyBgraToClipboard(HWND owner, const uint8_t* bgra, UINT width, UINT height, UINT pitch);

}  // namespace ps