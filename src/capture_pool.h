#pragma once

#include <windows.h>
#include <d3d11_1.h>

#include <memory>
#include <vector>

#include "common.h"
#include "window_watcher.h"

namespace ps {

// 每个可抓窗口一条 WGC 会话（FreeThreaded 帧池，复用 Renderer 的 ID3D11Device，零拷贝）。
// 抓帧回调在线程池线程写入 latest 纹理；渲染线程用 Latest() 取 SRV（AddRef 过）。
class CapturePool {
public:
    CapturePool();
    ~CapturePool();
    CapturePool(const CapturePool&) = delete;
    CapturePool& operator=(const CapturePool&) = delete;

    bool Init(ID3D11Device* device, ID3D11DeviceContext* context);
    void Sync(const std::vector<WindowInfo>& windows);
    // 每帧调用（渲染线程）：窗口拖拽/缩放结束后内容尺寸稳定满 kResizeSettleMs 才重建帧池，
    // 避免拖动期间每帧 Recreate 丢帧定格。
    void Tick();
    // 返回 AddRef 过的 SRV；无帧/无会话返回 nullptr。调用方负责 Release。
    ID3D11ShaderResourceView* Latest(HWND hwnd, UINT* outW, UINT* outH);
    // 截取当前最新 WGC 帧的 CPU 像素（top-down BGRA 紧密行），用于窗口原始分辨率截图。
    bool CaptureLatestBgra(HWND hwnd, std::vector<BYTE>& bgra, UINT& outW, UINT& outH);
    void LogStats() const;
    void Shutdown();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// 一次性抓取主显示器当前桌面合成画面（top-down BGRA）。
// 抓之前临时对 shell 设置 WDA_EXCLUDEFROMCAPTURE，让 PaperSpace 3D 壳从 WGC 显示器捕获里消失，
// 抓完恢复原显示亲和性；用于 F12 的“全屏桌面”截图（菜单/任务栏/剪贴板都能入镜）。
bool CapturePrimaryMonitorBgra(HWND shell, ID3D11Device* device, ID3D11DeviceContext* context,
                               std::vector<BYTE>& bgra, UINT& outW, UINT& outH);

}  // namespace ps