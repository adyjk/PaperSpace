#include "capture_pool.h"

#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

#include <chrono>
#include <condition_variable>
#include <algorithm>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <unordered_map>

namespace WGC   = winrt::Windows::Graphics::Capture;
namespace WGD   = winrt::Windows::Graphics::DirectX;
namespace WGD3D = winrt::Windows::Graphics::DirectX::Direct3D11;

namespace ps {

namespace {

constexpr auto kPixelFormat = WGD::DirectXPixelFormat::B8G8R8A8UIntNormalized;
constexpr int  kPoolBuffers = 2;
// 帧池在 kPoolBuffers 张纹理之间轮转，所以 SRV 不能只记“上一张”，要按纹理指针缓存；
// 缓存只对同一个帧池有效，Recreate 后必须清空（换了新纹理）。
constexpr double kResizeSettleMs = 300.0;   // 尺寸稳定这么久才重建帧池（拖拽去抖）

struct Entry {
    HWND          hwnd = nullptr;
    std::wstring  title;
    ID3D11Device* d3dDevice = nullptr;    // 非拥有；与 Renderer 同一设备

    WGC::GraphicsCaptureItem        item{nullptr};
    WGC::Direct3D11CaptureFramePool pool{nullptr};
    WGC::GraphicsCaptureSession     session{nullptr};
    WGD3D::IDirect3DDevice          device{nullptr};
    winrt::event_token              token{};
    bool                            tokenValid = false;
    winrt::Windows::Graphics::SizeInt32                  poolSize{0, 0};
    bool                            failed = false;
    ULONGLONG                       failedAtMs = 0;   // 失败时刻：冷却后允许重试（此前失败条目永久不重试）
    // 弹层（菜单/剪贴板）是静态画面：抓到第一帧就复制成冻结纹理并停掉 WGC 会话，资源开销趋近于零
    bool                            staticPopup = false;
    bool                            staticDone = false;
    ComPtr<ID3D11Texture2D>          frozenTex;
    ComPtr<ID3D11ShaderResourceView> frozenSrv;

    // 其它虚拟桌面（cloaked）窗口没有 WGC 活帧，改用 PrintWindow 定时抓一张静态图。
    // 实测（2026-12-29）：PrintWindow(PW_RENDERFULLCONTENT) 对 cloaked 的 Edge/夸克窗口能拿到真实画面
    // （平均亮度 166~241、标准差 39~105），但两帧完全相同 —— 真正的"静态卡"，不是活帧。
    bool                             gdiStatic = false;
    ComPtr<ID3D11Texture2D>          gdiTex;
    ComPtr<ID3D11ShaderResourceView> gdiSrv;
    UINT                             gdiW = 0, gdiH = 0;
    ULONGLONG                        gdiNextMs = 0;
    // 其它虚拟桌面的窗口先试 WGC：如果浏览器启动时关了 Windows 遮挡检测
    // （Chromium --disable-features=CalculateNativeWinOcclusion），cloaked 状态下照样出帧，
    // 就能拿到活帧；到 deadline 还是一帧没有，才降级成 GDI 静态。
    bool                             otherDesktopTry = false;
    bool                             gdiGrabInFlight = false;   // 已把抓帧请求丢给工作线程
    int                              gdiFailStreak = 0;        // 连续抓帧/上传失败次数，用于指数退避（成功即清零）
    uint32_t                         phaseOffsetMs = 0;        // 首轮相位偏移：把 25 张卡的到期时刻摊开，避免挤在同一帧
    bool                             phaseInit = false;        // 相位是否已经分配过（只偏一次，之后一律 +2000）
    uint64_t                         framesAtStart = 0;         // 建会话时的帧数（判断"真在出帧"还是只闪了一帧）

    // 以下由 mtx 保护
    mutable std::mutex               mtx;
    ComPtr<ID3D11Texture2D>          srvTex;   // 当前展示帧对应的纹理（持引用，保证指针有效）
    ComPtr<ID3D11ShaderResourceView> srv;
    std::unordered_map<ID3D11Texture2D*, ComPtr<ID3D11ShaderResourceView>> srvCache;   // 按帧池纹理缓存 SRV
    winrt::Windows::Graphics::SizeInt32 pendingSize{0, 0};   // 待重建的新内容尺寸（去抖用）
    uint64_t                         pendingSinceQpc = 0;
    UINT                             width = 0;
    UINT                             height = 0;
    uint64_t                         frames = 0;
    uint64_t                         lastFrameQpc = 0;
    uint64_t                         srvCreates = 0;   // 累计 CreateShaderResourceView 次数（验证缓存生效）
};

void OnFrameArrived(const std::shared_ptr<Entry>& e, const WGC::Direct3D11CaptureFramePool& sender) {
    try {
        auto frame = sender.TryGetNextFrame();
        if (!frame) return;

        const winrt::Windows::Graphics::SizeInt32 contentSize = frame.ContentSize();

        // 尺寸和帧池不一致：说明窗口正在拖拽/缩放。只记 pending，尺寸变化就重新计时；
        // 稳定满 kResizeSettleMs 后由 Tick() 统一 Recreate，期间继续展示最后一帧好帧（不再每帧重建丢帧）。
        //
        // 弹层（staticPopup）例外：Win11 XAML 菜单是动态布局的，item.Size() 在窗口刚创建时
        // 往往还是旧值/0，实际尺寸要等布局完成才稳定。若按普通路径走，这第一帧会被丢弃，
        // 而冻结分支在尺寸检查之后，永远等不到"尺寸一致"的帧 → srv 始终为空 → 卡渲染成空白。
        // 实测症状：[stats] frames=1 srv=0，卡片是空的。
        // 所以弹层不走丢弃路径：直接按帧的实际尺寸建纹理冻结。
        {
            std::lock_guard<std::mutex> lock(e->mtx);
            if (!e->staticPopup && contentSize.Width > 0 && contentSize.Height > 0 &&
                (contentSize.Width != e->poolSize.Width || contentSize.Height != e->poolSize.Height)) {
                LARGE_INTEGER qpc;
                QueryPerformanceCounter(&qpc);
                if (e->pendingSize.Width != contentSize.Width || e->pendingSize.Height != contentSize.Height) {
                    e->pendingSize = contentSize;
                    e->pendingSinceQpc = static_cast<uint64_t>(qpc.QuadPart);
                }
                frame.Close();
                return;
            }
            e->pendingSize = {0, 0};
            e->pendingSinceQpc = 0;
        }

        ComPtr<ID3D11Texture2D> tex;
        {
            auto surface = frame.Surface();
            auto access = surface.as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
            winrt::check_hresult(access->GetInterface(IID_PPV_ARGS(&tex)));
        }
        frame.Close();  // 纹理已 AddRef，frame 可关
        if (!tex) return;

        std::lock_guard<std::mutex> lock(e->mtx);
        // 弹层不因尺寸不匹配丢帧（见上）；主卡仍按原逻辑丢弃"期间 Tick 已重建"的帧
        if (!e->staticPopup &&
            (contentSize.Width != e->poolSize.Width || contentSize.Height != e->poolSize.Height)) {
            return;
        }

        // 弹层静图：只保留第一帧（复制到自己的 DEFAULT 纹理），随后由 Tick 关掉 WGC 会话
        if (e->staticPopup && !e->staticDone) {
            D3D11_TEXTURE2D_DESC src{};
            tex->GetDesc(&src);
            D3D11_TEXTURE2D_DESC dd{};
            dd.Width = src.Width;
            dd.Height = src.Height;
            dd.MipLevels = 1;
            dd.ArraySize = 1;
            dd.Format = src.Format;
            dd.SampleDesc = src.SampleDesc;
            dd.Usage = D3D11_USAGE_DEFAULT;
            dd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            ComPtr<ID3D11Texture2D> copy;
            HRESULT hr = e->d3dDevice->CreateTexture2D(&dd, nullptr, &copy);
            if (FAILED(hr) || !copy) { LogHr(L"CreateTexture2D(popup frozen)", hr); return; }
            ComPtr<ID3D11DeviceContext> ctx;
            e->d3dDevice->GetImmediateContext(&ctx);
            if (!ctx) return;
            ctx->CopyResource(copy.Get(), tex.Get());
            ComPtr<ID3D11ShaderResourceView> fsrv;
            hr = e->d3dDevice->CreateShaderResourceView(copy.Get(), nullptr, &fsrv);
            if (FAILED(hr) || !fsrv) { LogHr(L"CreateShaderResourceView(popup frozen)", hr); return; }
            e->frozenTex = std::move(copy);
            e->frozenSrv = std::move(fsrv);
            e->srv = e->frozenSrv;
            e->srvTex = e->frozenTex;
            e->width = src.Width;
            e->height = src.Height;
            e->staticDone = true;
            LARGE_INTEGER qpc;
            QueryPerformanceCounter(&qpc);
            e->lastFrameQpc = static_cast<uint64_t>(qpc.QuadPart);
            e->frames++;
            Logf(L"[capture] hwnd=%p popup static frame kept %ux%u (will stop WGC session)", e->hwnd,
                 e->width, e->height);
            return;
        }
        if (e->staticPopup) return;   // 冻结后不再吃后续帧

        auto it = e->srvCache.find(tex.Get());
        if (it == e->srvCache.end()) {
            if (e->srvCache.size() >= 8) e->srvCache.clear();   // 兜底：正常情况下只有 2 张（kPoolBuffers）
            D3D11_TEXTURE2D_DESC d{};
            tex->GetDesc(&d);
            ComPtr<ID3D11ShaderResourceView> srv;
            HRESULT hr = e->d3dDevice->CreateShaderResourceView(tex.Get(), nullptr, &srv);
            if (FAILED(hr)) {
                LogHr(L"CreateShaderResourceView(frame)", hr);
                return;
            }
            it = e->srvCache.emplace(tex.Get(), std::move(srv)).first;
            e->srvCreates++;
            e->width = d.Width;
            e->height = d.Height;
        }
        e->srv = it->second;
        e->srvTex = tex;
        LARGE_INTEGER qpc;
        QueryPerformanceCounter(&qpc);
        e->lastFrameQpc = static_cast<uint64_t>(qpc.QuadPart);
        e->frames++;
    } catch (const winrt::hresult_error& ex) {
        Logf(L"[capture] hwnd=%p FrameArrived hresult=0x%08X", e->hwnd,
             static_cast<unsigned>(ex.code().value));
    } catch (...) {
        Logf(L"[capture] hwnd=%p FrameArrived unknown exception", e->hwnd);
    }
}

std::shared_ptr<Entry> StartEntry(HWND hwnd, const std::wstring& title, ID3D11Device* d3dDev,
                                  const WGD3D::IDirect3DDevice& winrtDev, bool staticPopup) {
    auto e = std::make_shared<Entry>();
    e->hwnd = hwnd;
    e->title = title;
    e->d3dDevice = d3dDev;
    e->device = winrtDev;
    e->staticPopup = staticPopup;

    try {
        auto interop = winrt::get_activation_factory<WGC::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
        winrt::check_hresult(interop->CreateForWindow(
            hwnd, winrt::guid_of<WGC::GraphicsCaptureItem>(), winrt::put_abi(e->item)));
        if (!e->item) {
            Logf(L"[capture] hwnd=%p (%s): CreateForWindow returned null item", hwnd, title.c_str());
            e->failed = true;
            e->failedAtMs = GetTickCount64();
            return e;
        }

        e->poolSize = e->item.Size();
        if (e->poolSize.Width <= 0 || e->poolSize.Height <= 0) {
            Logf(L"[capture] hwnd=%p (%s): empty item size %dx%d", hwnd, title.c_str(),
                 e->poolSize.Width, e->poolSize.Height);
            e->failed = true;
            e->failedAtMs = GetTickCount64();
            return e;
        }

        e->pool = WGC::Direct3D11CaptureFramePool::CreateFreeThreaded(
            winrtDev, kPixelFormat, kPoolBuffers, e->poolSize);

        std::weak_ptr<Entry> weak = e;
        e->token = e->pool.FrameArrived([weak](const WGC::Direct3D11CaptureFramePool& sender,
                                               const winrt::Windows::Foundation::IInspectable&) {
            if (auto self = weak.lock()) OnFrameArrived(self, sender);
        });
        e->tokenValid = true;

        e->session = e->pool.CreateCaptureSession(e->item);
        e->session.IsCursorCaptureEnabled(false);
        try {
            if (WGC::GraphicsCaptureSession::IsSupported()) e->session.IsBorderRequired(false);
        } catch (const winrt::hresult_error&) {
            // 旧系统无此属性，忽略
        }
        e->session.StartCapture();
        Logf(L"[capture] started hwnd=%p %dx%d \"%s\"", hwnd, e->poolSize.Width, e->poolSize.Height,
             title.c_str());
        return e;
    } catch (const winrt::hresult_error& ex) {
        Logf(L"[capture] start FAILED hwnd=%p (%s) hr=0x%08X msg=%s", hwnd, title.c_str(),
             static_cast<unsigned>(ex.code().value), ex.message().c_str());
        e->failed = true;
        e->failedAtMs = GetTickCount64();
        return e;
    } catch (...) {
        Logf(L"[capture] start FAILED hwnd=%p (%s) unknown", hwnd, title.c_str());
        e->failed = true;
        e->failedAtMs = GetTickCount64();
        return e;
    }
}

void StopEntry(const std::shared_ptr<Entry>& e) {
    try {
        if (e->pool && e->tokenValid) e->pool.FrameArrived(e->token);
        e->tokenValid = false;
        if (e->session) e->session.Close();
        if (e->pool) e->pool.Close();
    } catch (const winrt::hresult_error& ex) {
        Logf(L"[capture] stop hwnd=%p hr=0x%08X", e->hwnd, static_cast<unsigned>(ex.code().value));
    } catch (...) {
    }
    std::lock_guard<std::mutex> lock(e->mtx);
    e->srv.Reset();
    e->srvTex.Reset();
    e->srvCache.clear();
    e->pendingSize = {0, 0};
    e->pendingSinceQpc = 0;
    e->session = nullptr;
    e->pool = nullptr;
    e->item = nullptr;
}

}  // namespace

// 其它虚拟桌面（cloaked）窗口的静态抓帧，分两步：
//   1) PrintWindowToBgra —— 纯 GDI，**放在工作线程**跑（PrintWindow 会阻塞到目标窗口响应，
//      实测在 Steam / 资源管理器这种窗口上能卡住主线程几秒，主循环直接 LOOP_STALL）。
//   2) GdiUpload —— 主线程把拿到的像素 UpdateSubresource 进纹理（很便宜）。
bool PrintWindowToBgra(HWND hwnd, std::vector<BYTE>& out, UINT& w, UINT& h) {
    RECT r{};
    if (!hwnd || !GetWindowRect(hwnd, &r)) return false;
    w = static_cast<UINT>(std::max<LONG>(32, r.right - r.left));
    h = static_cast<UINT>(std::max<LONG>(24, r.bottom - r.top));

    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = static_cast<LONG>(w);
    bi.bmiHeader.biHeight = -static_cast<LONG>(h);   // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HDC screen = GetDC(nullptr);
    if (!screen) return false;
    HBITMAP dib = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    HDC mem = CreateCompatibleDC(screen);
    HGDIOBJ oldSel = nullptr;
    bool printed = false;
    if (dib && mem && bits) {
        oldSel = SelectObject(mem, dib);
        printed = PrintWindow(hwnd, mem, 2 /*PW_RENDERFULLCONTENT*/) != FALSE;
    }
    if (printed && bits) out.assign(static_cast<BYTE*>(bits), static_cast<BYTE*>(bits) + w * h * 4);

    if (oldSel) SelectObject(mem, oldSel);
    if (mem) DeleteDC(mem);
    if (dib) DeleteObject(dib);
    ReleaseDC(nullptr, screen);
    return printed;
}

bool GdiUpload(Entry& e, ID3D11Device* dev, ID3D11DeviceContext* ctx, const std::vector<BYTE>& buf, UINT w, UINT h) {
    if (!dev || !ctx || buf.size() < static_cast<size_t>(w) * h * 4) return false;
    if (!e.gdiTex || e.gdiW != w || e.gdiH != h) {
        e.gdiSrv.Reset();
        e.gdiTex.Reset();
        D3D11_TEXTURE2D_DESC d{};
        d.Width = w;
        d.Height = h;
        d.MipLevels = 1;
        d.ArraySize = 1;
        d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(dev->CreateTexture2D(&d, nullptr, &e.gdiTex)) ||
            FAILED(dev->CreateShaderResourceView(e.gdiTex.Get(), nullptr, &e.gdiSrv)))
            return false;
        e.gdiW = w;
        e.gdiH = h;
    }
    ctx->UpdateSubresource(e.gdiTex.Get(), 0, nullptr, buf.data(), w * 4, 0);
    e.srv = e.gdiSrv;
    e.width = w;
    e.height = h;
    e.frames++;
    LARGE_INTEGER qpc;
    QueryPerformanceCounter(&qpc);
    e.lastFrameQpc = static_cast<uint64_t>(qpc.QuadPart);
    return true;
}
struct CapturePool::Impl {
    ID3D11Device*          device = nullptr;   // 非拥有
    ID3D11DeviceContext*   context = nullptr;  // 非拥有
    WGD3D::IDirect3DDevice winrtDevice{nullptr};
    std::map<HWND, std::shared_ptr<Entry>> entries;

    // PrintWindow 抓帧工作线程（PrintWindow 会阻塞到目标窗口响应，绝不能跑在主循环上）
    std::mutex                             grabMx;
    std::vector<HWND>                      grabQueue;
    uint32_t                               gdiPhaseSeq = 0;   // 相位分配用的序号（只在新建 GDI 条目的首次入队时自增）
    // 打点：抓帧耗时与队列峰值，每 3 秒打一行 [cap] 日志
    ULONGLONG                              statWindowStart = 0;
    uint32_t                               statGrabs = 0;      // 尝试次数（含失败）
    uint32_t                               statFails = 0;      // 其中失败次数（PrintWindow 返回 FALSE / 窗口失效）
    uint32_t                               statGrabMaxMs = 0;
    uint32_t                               statUploadMaxMs = 0; // GdiUpload（主线程 UpdateSubresource）最慢一次
    uint32_t                               statQueuePeak = 0;
    std::map<HWND, std::vector<BYTE>>       grabDone;
    std::map<HWND, std::pair<UINT, UINT>>   grabDoneSize;
    std::atomic<bool>                      grabStop{false};
    std::thread                            grabThread;
};

CapturePool::CapturePool() : impl_(std::make_unique<Impl>()) {}
CapturePool::~CapturePool() { Shutdown(); }

bool CapturePool::Init(ID3D11Device* device, ID3D11DeviceContext* context) {
    impl_->device = device;
    impl_->context = context;

    ComPtr<IDXGIDevice> dxgi;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgi)))) return false;
    winrt::com_ptr<IInspectable> insp;
    HRESULT hr = CreateDirect3D11DeviceFromDXGIDevice(dxgi.Get(), insp.put());
    if (FAILED(hr)) {
        LogHr(L"CreateDirect3D11DeviceFromDXGIDevice", hr);
        return false;
    }
    impl_->winrtDevice = insp.as<WGD3D::IDirect3DDevice>();

    // GDI 静态抓帧工作线程：一次只做一个 PrintWindow，结果放 grabDone 等主线程取
    impl_->grabThread = std::thread([impl = impl_.get()] {
        while (!impl->grabStop.load()) {
            HWND h = nullptr;
            {
                std::lock_guard<std::mutex> lk(impl->grabMx);
                if (!impl->grabQueue.empty()) {
                    h = impl->grabQueue.front();
                    impl->grabQueue.erase(impl->grabQueue.begin());
                }
            }
            if (!h) {
                Sleep(20);
                continue;
            }
            if (!IsWindow(h)) {
                // 窗口在入队和处理之间被销毁/暂时失效（Sync 的 erase 有时滞，hwnd 也可能被复用）。
                // 这里 continue 不投回执，主线程 have 永远 false、gdiGrabInFlight 永不复位，
                // 又变成"卡片永久冻结"——和 PrintWindow 失败是同一个洞的两个口子，必须一起堵。
                // 若条目已经不在了，这条回执没人取，留在 grabDone 里也无害（hwnd 复用时会被覆盖）。
                std::lock_guard<std::mutex> lk(impl->grabMx);
                impl->grabDone[h] = std::vector<BYTE>();
                impl->grabDoneSize[h] = std::make_pair(0u, 0u);
                impl->statGrabs++;                 // 尝试次数（含失败）
                impl->statFails++;                 // 失败次数：avg 看的是成功率，不能混
                continue;
            }
            const ULONGLONG t0 = GetTickCount64();
            std::vector<BYTE> px;
            UINT w = 0, hh = 0;
            bool failed = false;
            if (PrintWindowToBgra(h, px, w, hh)) {
                std::lock_guard<std::mutex> lk(impl->grabMx);
                impl->grabDone[h] = std::move(px);
                impl->grabDoneSize[h] = std::make_pair(w, hh);
            } else {
                // 失败也必须投递一个 0×0 的回执：否则主线程的 have 永远为 false，
                // gdiGrabInFlight 永不复位，这张卡就永久冻结在最后一帧（日志里只表现为"不再刷新"）。
                std::lock_guard<std::mutex> lk(impl->grabMx);
                impl->grabDone[h] = std::vector<BYTE>();
                impl->grabDoneSize[h] = std::make_pair(0u, 0u);
                failed = true;
            }
            {
                const uint32_t dt = static_cast<uint32_t>(GetTickCount64() - t0);
                std::lock_guard<std::mutex> lk(impl->grabMx);
                impl->statGrabs++;                 // 尝试次数（含失败）
                if (failed) impl->statFails++;     // 失败次数：avg 看的是成功率，不能混
                if (dt > impl->statGrabMaxMs) impl->statGrabMaxMs = dt;
            }
        }
    });

    return impl_->winrtDevice != nullptr;
}

void CapturePool::Sync(const std::vector<WindowInfo>& windows) {
    if (!impl_->device) return;

    std::set<HWND> wanted;
    for (const auto& w : windows) {
        if (w.capturable || w.otherDesktop) wanted.insert(w.hwnd);
    }

    // 关闭已消失 / 不再可抓的会话
    const ULONGLONG nowMs = GetTickCount64();
    for (auto it = impl_->entries.begin(); it != impl_->entries.end();) {
        const bool gone = !wanted.count(it->first);
        // 启动失败的条目（窗口还没建好/尺寸为 0 等）冷却 5 s 后重试：此前会永久停留在 failed，卡片一直空白。
        const bool retry = it->second->failed && nowMs - it->second->failedAtMs >= 5000;
        if (gone || retry) {
            StopEntry(it->second);
            Logf(L"[capture] stopped hwnd=%p \"%s\" (frames=%llu, reason=%ls)", it->first,
                 it->second->title.c_str(), static_cast<unsigned long long>(it->second->frames),
                 gone ? L"gone" : L"retry_failed");
            it = impl_->entries.erase(it);
        } else {
            ++it;
        }
    }

    // 新窗口开会话
    for (const auto& w : windows) {
        if (!w.capturable && !w.otherDesktop) continue;
        auto exist = impl_->entries.find(w.hwnd);
        if (exist != impl_->entries.end()) {
            exist->second->title = w.title;
            // 刚被隐形（本帧才发现）：WGC 会话已经在空转、surface 被 DWM 清掉了，
            // 直接挂上"300 ms 后降级成 GDI 静态"的开关，让 Tick() 走 PrintWindow。
            if (w.concealed && !exist->second->gdiStatic) {
                // 只挂一次开关：每帧重置 deadline 的话 Tick() 永远等不到降级时机。
                if (!exist->second->otherDesktopTry) {
                    exist->second->otherDesktopTry = true;
                    exist->second->gdiNextMs = GetTickCount64();   // 立即到期，下一帧 Tick() 就降级
                    std::lock_guard<std::mutex> lk(exist->second->mtx);
                    exist->second->framesAtStart = exist->second->frames;
                    Logf(L"[capture] hwnd=%p now concealed -> switch to gdi-static", w.hwnd);
                }
                continue;
            }
            // 只有"已降级成 GDI 静态"的条目遇到窗口回到本桌面时才需要重建回 WGC；
            // 还在试 WGC 的条目不用来回换（否则每次扫描都会重启会话）。
            if (!exist->second->gdiStatic || w.otherDesktop || w.concealed) {
                if (w.otherDesktop) exist->second->otherDesktopTry = true;
                continue;
            }
            Logf(L"[capture] hwnd=%p back on current desktop, rebuild as WGC", w.hwnd);
            StopEntry(exist->second);
            impl_->entries.erase(exist);
        }
        if (w.concealed) {
            // 被 --desk 隐形的窗口（空裁剪区）：DWM 不再合成它，WGC 会在头几帧后停住且不再更新 surface，
            // 卡片纹理就停在空白上。而 PrintWindow(PW_RENDERFULLCONTENT) 对隐形窗口仍能抓完整画面
            // （实测非黑 100%），所以这里按"必然拿不到活帧"处理：开 WGC 只等 300 ms 拿首帧做过渡，
            // 立刻降级成 GDI 静态（Tick() 里每 2 s PrintWindow 一次，隐形窗口内容本来就是静止的）。
            auto e = StartEntry(w.hwnd, w.title, impl_->device, impl_->winrtDevice, w.isPopup);
            e->otherDesktopTry = true;
            e->gdiNextMs = GetTickCount64() + 300;
            {
                std::lock_guard<std::mutex> lk(e->mtx);
                e->framesAtStart = e->frames;
            }
            Logf(L"[capture] concealed hwnd=%p \"%ls\" -> gdi-static", w.hwnd, w.title.substr(0, 30).c_str());
            impl_->entries[w.hwnd] = std::move(e);
            continue;
        }
        if (w.otherDesktop) {
            // 别的虚拟桌面：先照常开 WGC 试 4 s（浏览器若关掉了遮挡检测，cloaked 也能出活帧）；
            // 一帧没有再由 Tick() 降级成 GDI 静态抓帧。
            auto e = StartEntry(w.hwnd, w.title, impl_->device, impl_->winrtDevice, w.isPopup);
            e->otherDesktopTry = true;
            e->gdiNextMs = GetTickCount64() + 4000;   // 降级 deadline
            {
                std::lock_guard<std::mutex> lk(e->mtx);
                e->framesAtStart = e->frames;
            }
            Logf(L"[capture] other-desktop hwnd=%p \"%ls\" try WGC first", w.hwnd, w.title.substr(0, 30).c_str());
            impl_->entries[w.hwnd] = std::move(e);
            continue;
        }
        auto e = StartEntry(w.hwnd, w.title, impl_->device, impl_->winrtDevice, w.isPopup);
        impl_->entries[w.hwnd] = std::move(e);
    }
}

void CapturePool::Tick() {
    if (impl_->entries.empty()) return;
    {
        // 每 3 秒打一行抓帧打点：gdi 抓了多少张、单张最慢多少、队列峰值多少。
        // 验收口径：queue_peak 应长期 ≤8（硬上限）且多数时间 0–2；avg=grabs*3000/窗口内秒数。
        const ULONGLONG nowMs = GetTickCount64();
        if (impl_->statWindowStart == 0) impl_->statWindowStart = nowMs;
        if (nowMs - impl_->statWindowStart >= 3000) {
            const double secs = static_cast<double>(nowMs - impl_->statWindowStart) / 1000.0;
            // stuck：已入队但到期时刻都过了还没回执的卡数。正常运行应恒为 0，
            // 一旦 >0 就说明某张卡又冻结了（P0b 回归的唯一硬判据）。
            // gdiGrabInFlight / gdiNextMs 只由主线程（本函数）改写，这里无需加锁。
            uint32_t stuck = 0, gdiCards = 0;
            for (auto& kv : impl_->entries) {
                const auto& e = kv.second;
                if (!e->gdiStatic) continue;
                ++gdiCards;
                if (e->gdiGrabInFlight && nowMs >= e->gdiNextMs) ++stuck;
            }
            std::lock_guard<std::mutex> lk(impl_->grabMx);
            // tries=尝试次数（含失败），ok=成功张数/秒（验收口径看这个），fails=失败次数，
            // max=PrintWindow 最慢，upmax=GdiUpload 最慢（主线程尖刺），stuck 见上。
            const uint32_t okGrabs = impl_->statGrabs - impl_->statFails;
            Logf(L"[cap] gdi_tries=%u ok=%u fails=%u ok/s=%.1f max=%ums upmax=%ums queue_peak=%u cards=%u stuck=%u",
                 impl_->statGrabs, okGrabs, impl_->statFails, okGrabs / (secs > 0 ? secs : 1.0),
                 impl_->statGrabMaxMs, impl_->statUploadMaxMs, impl_->statQueuePeak, gdiCards, stuck);
            impl_->statWindowStart = nowMs;
            impl_->statGrabs = 0;
            impl_->statFails = 0;
            impl_->statGrabMaxMs = 0;
            impl_->statUploadMaxMs = 0;
            impl_->statQueuePeak = 0;
        }
    }
    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    for (auto& [hwnd, e] : impl_->entries) {
        // 其它桌面的窗口：WGC 试满 4 s 看有没有帧，没帧就降级成 GDI 静态
        if (e->otherDesktopTry && !e->gdiStatic) {
            std::lock_guard<std::mutex> lock(e->mtx);
            const ULONGLONG nowMs = GetTickCount64();
            if (nowMs < e->gdiNextMs) continue;
            // 只有"持续出帧"才算真活；只闪了 1 帧（cloaked 窗口给一张首帧后停渲染）必须降级
            if (e->frames > e->framesAtStart + 4) {
                e->otherDesktopTry = false;
                Logf(L"[capture] hwnd=%p other-desktop WGC live (frames=%llu)", hwnd,
                     static_cast<unsigned long long>(e->frames));
                continue;
            }
            if (e->pool && e->tokenValid) e->pool.FrameArrived(e->token);
            e->tokenValid = false;
            if (e->session) e->session.Close();
            if (e->pool) e->pool.Close();
            e->session = nullptr;
            e->pool = nullptr;
            e->item = nullptr;
            e->srvCache.clear();
            e->gdiStatic = true;
            e->otherDesktopTry = false;
            e->gdiNextMs = 0;
            Logf(L"[capture] hwnd=%p other-desktop WGC no frames, fallback to gdi-static", hwnd);
            continue;
        }
        // 别的虚拟桌面的静态卡：抓帧请求丢给工作线程，主线程只负责上传纹理
        if (e->gdiStatic) {
            std::lock_guard<std::mutex> lock(e->mtx);
            std::vector<BYTE> px;
            UINT pw = 0, ph = 0;
            bool have = false;
            {
                std::lock_guard<std::mutex> lk(impl_->grabMx);
                auto itD = impl_->grabDone.find(hwnd);
                if (itD != impl_->grabDone.end()) {
                    px.swap(itD->second);
                    auto itS = impl_->grabDoneSize.find(hwnd);
                    if (itS != impl_->grabDoneSize.end()) {
                        pw = itS->second.first;
                        ph = itS->second.second;
                        impl_->grabDoneSize.erase(itS);
                    }
                    impl_->grabDone.erase(itD);
                    have = true;
                }
            }
            const ULONGLONG nowMs = GetTickCount64();
            if (have) {
                e->gdiGrabInFlight = false;
                const ULONGLONG u0 = GetTickCount64();
                const bool uploaded = (pw && ph && GdiUpload(*e, impl_->device, impl_->context, px, pw, ph));
                {
                    // 上传（UpdateSubresource 31.6MiB/张）在主线程，慢上传会直接顶住整个帧循环，
                    // 所以它必须单独打点，不能被 PrintWindow 的 max 掩盖掉。
                    const uint32_t udt = static_cast<uint32_t>(GetTickCount64() - u0);
                    std::lock_guard<std::mutex> lk(impl_->grabMx);
                    if (udt > impl_->statUploadMaxMs) impl_->statUploadMaxMs = udt;
                }
                if (uploaded) {
                    e->failed = false;
                    e->gdiFailStreak = 0;
                } else {
                    // 0×0 回执 = 抓帧失败。不复位 inFlight 就是原来那个"永久冻结"的 bug；
                    // 但复位之后若仍按 2 秒节奏重试，长期失败的窗口会一直占掉 8 个队列位子之一，
                    // 所以这里做指数退避，序列 4→8→16→32→60s 封顶，一旦抓到就回到 2 秒。
                    // （sh 上限必须取 5：4 只能到 32s，60000 那个截断永远用不上。）
                    // 注意：不能复用 failed/failedAtMs，因为清理段（429-436）会 StopEntry+erase，
                    // GDI 条目被删要重走 concealed→300ms WGC→GDI，卡片会闪一下。
                    ++e->gdiFailStreak;
                    const unsigned sh = e->gdiFailStreak < 5 ? static_cast<unsigned>(e->gdiFailStreak) : 5u;
                    const ULONGLONG backoff = (2000ull << sh) > 60000ull ? 60000ull : (2000ull << sh);
                    e->gdiNextMs = nowMs + backoff;
                    if (e->gdiFailStreak == 1 || e->gdiFailStreak % 10 == 0)
                        Logf(L"[cap] printwindow failed hwnd=%p streak=%d backoff=%llums", hwnd,
                             e->gdiFailStreak, static_cast<unsigned long long>(backoff));
                }
            }
            if (!e->gdiGrabInFlight && nowMs >= e->gdiNextMs) {
                std::lock_guard<std::mutex> lk(impl_->grabMx);
                // 去重：条目被 erase 后重建时，队列里可能还残留同一个 hwnd 的旧请求，
                // 再入队就会抓两次、两条回执只消费一条，剩下那条会在下一次 Tick 被当成本次结果，
                // 把 inFlight 提前复位（回执错配）。入队前先查一遍最省事，且不需要工作线程去摸 entries。
                const bool dup = std::find(impl_->grabQueue.begin(), impl_->grabQueue.end(), hwnd) != impl_->grabQueue.end();
                if (!dup && impl_->grabQueue.size() < 8) {
                    impl_->grabQueue.push_back(hwnd);
                    if (impl_->grabQueue.size() > impl_->statQueuePeak)
                        impl_->statQueuePeak = static_cast<uint32_t>(impl_->grabQueue.size());
                    e->gdiGrabInFlight = true;
                    if (!e->phaseInit) {
                        // 首轮把 25 张卡的到期时刻均匀摊在一个 2 秒周期里（每张 80ms 一档），
                        // 否则它们会在同一帧集体到期，队列瞬时打满、尾部要排队等 8×T。
                        // 只偏一次：之后一律 +2000，周期恒为 2 秒，不会越拖越长。
                        e->phaseInit = true;
                        e->phaseOffsetMs = (impl_->gdiPhaseSeq++ % 25u) * 80u;
                        e->gdiNextMs = nowMs + 80 + e->phaseOffsetMs;
                    } else {
                        e->gdiNextMs = nowMs + 2000;
                    }
                }
            }
            continue;
        }
        // pendingSize 只在主线程（本函数）和回调线程里改，回调里改的时候持 mtx；这里先无锁粗读，再锁内复核
        std::lock_guard<std::mutex> lock(e->mtx);
        // 弹层静图已抓到：关掉 WGC 会话和帧池，只留冻结纹理，之后零开销
        if (e->staticPopup && e->staticDone && (e->session || e->pool)) {
            try {
                if (e->pool && e->tokenValid) e->pool.FrameArrived(e->token);
                e->tokenValid = false;
                if (e->session) e->session.Close();
                if (e->pool) e->pool.Close();
            } catch (...) {
            }
            e->session = nullptr;
            e->pool = nullptr;
            e->item = nullptr;
            e->srvCache.clear();
            Logf(L"[capture] hwnd=%p popup static capture session stopped", hwnd);
            continue;
        }
        if (e->pendingSize.Width <= 0 || e->pendingSize.Height <= 0) continue;
        const double settledMs =
            double(static_cast<int64_t>(now.QuadPart) - static_cast<int64_t>(e->pendingSinceQpc)) * 1000.0 /
            double(freq.QuadPart);
        if (settledMs < kResizeSettleMs) continue;
        if (!e->session || !e->pool) { e->pendingSize = {0, 0}; continue; }
        const auto ps = e->pendingSize;
        const auto old = e->poolSize;
        e->pendingSize = {0, 0};
        e->pendingSinceQpc = 0;
        try {
            e->pool.Recreate(e->device, kPixelFormat, kPoolBuffers, ps);
            e->poolSize = ps;
            // 帧池换了一批纹理：旧 SRV 作废
            e->srv.Reset();
            e->srvTex.Reset();
            e->srvCache.clear();
            Logf(L"[capture] hwnd=%p resize settled (%dx%d -> %dx%d), recreate pool", hwnd, old.Width,
                 old.Height, ps.Width, ps.Height);
        } catch (const winrt::hresult_error& ex) {
            Logf(L"[capture] hwnd=%p Recreate hresult=0x%08X", hwnd, static_cast<unsigned>(ex.code().value));
        } catch (...) {
            Logf(L"[capture] hwnd=%p Recreate unknown exception", hwnd);
        }
    }
}

ID3D11ShaderResourceView* CapturePool::Latest(HWND hwnd, UINT* outW, UINT* outH) {
    auto it = impl_->entries.find(hwnd);
    if (it == impl_->entries.end()) return nullptr;
    Entry& e = *it->second;
    std::lock_guard<std::mutex> lock(e.mtx);
    if (!e.srv) return nullptr;
    if (outW) *outW = e.width;
    if (outH) *outH = e.height;
    e.srv.Get()->AddRef();
    return e.srv.Get();
}

bool CapturePool::CaptureLatestBgra(HWND hwnd, std::vector<BYTE>& bgra, UINT& outW, UINT& outH) {
    auto it = impl_->entries.find(hwnd);
    if (it == impl_->entries.end()) return false;
    Entry& e = *it->second;
    std::lock_guard<std::mutex> lock(e.mtx);
    if (!e.srvTex || !impl_->device || !impl_->context) return false;

    D3D11_TEXTURE2D_DESC d{};
    e.srvTex->GetDesc(&d);
    outW = d.Width;
    outH = d.Height;
    if (outW == 0 || outH == 0) return false;

    D3D11_TEXTURE2D_DESC sd = d;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    sd.MiscFlags = 0;
    sd.ArraySize = 1;
    sd.MipLevels = 1;
    sd.SampleDesc.Count = 1;
    sd.SampleDesc.Quality = 0;

    ComPtr<ID3D11Texture2D> staging;
    HRESULT hr = impl_->device->CreateTexture2D(&sd, nullptr, &staging);
    if (FAILED(hr) || !staging) { LogHr(L"CaptureLatestBgra CreateTexture2D", hr); return false; }
    impl_->context->CopyResource(staging.Get(), e.srvTex.Get());

    D3D11_MAPPED_SUBRESOURCE mapped{};
    hr = impl_->context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr)) { LogHr(L"CaptureLatestBgra Map", hr); return false; }

    const size_t rowBytes = static_cast<size_t>(outW) * 4;
    bgra.resize(rowBytes * outH);
    for (UINT y = 0; y < outH; ++y) {
        std::memcpy(bgra.data() + static_cast<size_t>(y) * rowBytes,
                    static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch,
                    rowBytes);
    }
    impl_->context->Unmap(staging.Get(), 0);
    return true;
}

void CapturePool::LogStats() const {
    LARGE_INTEGER qpc, freq;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&qpc);
    Logf(L"[stats] entries=%zu", impl_->entries.size());
    for (const auto& [hwnd, e] : impl_->entries) {
        std::lock_guard<std::mutex> lock(e->mtx);
        const double sinceMs = e->lastFrameQpc
            ? double(static_cast<int64_t>(qpc.QuadPart - e->lastFrameQpc)) * 1000.0 / double(freq.QuadPart)
            : -1.0;
        Logf(L"[stats]   hwnd=%p %ux%u frames=%llu srv=%llu cache=%zu last=%.0fms ago failed=%d \"%s\"", hwnd, e->width,
             e->height, static_cast<unsigned long long>(e->frames), static_cast<unsigned long long>(e->srvCreates),
             e->srvCache.size(), sinceMs, e->failed ? 1 : 0, e->title.c_str());
    }
}

void CapturePool::Shutdown() {
    impl_->grabStop.store(true);
    if (impl_->grabThread.joinable()) impl_->grabThread.join();
    for (auto& [hwnd, e] : impl_->entries) StopEntry(e);
    impl_->entries.clear();
    impl_->winrtDevice = nullptr;
    impl_->device = nullptr;
    impl_->context = nullptr;
}

#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif

bool CapturePrimaryMonitorBgra(HWND shell, ID3D11Device* device, ID3D11DeviceContext* context,
                               std::vector<BYTE>& bgra, UINT& outW, UINT& outH) {
    if (!device || !context) return false;

    ComPtr<IDXGIDevice> dxgi;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgi)))) return false;
    winrt::com_ptr<IInspectable> insp;
    HRESULT hr = CreateDirect3D11DeviceFromDXGIDevice(dxgi.Get(), insp.put());
    if (FAILED(hr)) { LogHr(L"CaptureMonitor CreateDirect3D11Device", hr); return false; }
    WGD3D::IDirect3DDevice winrtDev = insp.as<WGD3D::IDirect3DDevice>();
    if (!winrtDev) return false;

    HMONITOR mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    if (!mon) mon = MonitorFromWindow(shell, MONITOR_DEFAULTTOPRIMARY);
    if (!mon) return false;

    DWORD prevAffinity = WDA_NONE;
    bool affinityChanged = false;
    if (shell && IsWindow(shell)) {
        GetWindowDisplayAffinity(shell, &prevAffinity);
        if (!SetWindowDisplayAffinity(shell, WDA_EXCLUDEFROMCAPTURE)) {
            Logf(L"[shot] SetWindowDisplayAffinity(WDA_EXCLUDEFROMCAPTURE) failed err=%lu", GetLastError());
        } else {
            affinityChanged = true;
            Sleep(120);   // 给 DWM 一帧时间把 3D 壳从合成捕获中排除
        }
    }

    bool ok = false;
    WGC::Direct3D11CaptureFramePool pool{nullptr};
    WGC::GraphicsCaptureSession session{nullptr};
    WGC::GraphicsCaptureItem item{nullptr};
    try {
        auto interop = winrt::get_activation_factory<WGC::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
        winrt::check_hresult(interop->CreateForMonitor(
            mon, winrt::guid_of<WGC::GraphicsCaptureItem>(), winrt::put_abi(item)));
        if (!item) throw winrt::hresult_error(E_FAIL, L"CreateForMonitor returned null item");

        const auto size = item.Size();
        if (size.Width <= 0 || size.Height <= 0) throw winrt::hresult_error(E_FAIL, L"empty monitor size");
        pool = WGC::Direct3D11CaptureFramePool::CreateFreeThreaded(winrtDev, kPixelFormat, 2, size);

        std::mutex mtx;
        std::condition_variable cv;
        int gotFrames = 0;
        ComPtr<ID3D11Texture2D> frozen;
        UINT fw = 0, fh = 0;
        winrt::event_token token = pool.FrameArrived([&](const WGC::Direct3D11CaptureFramePool& sender,
                                                           const winrt::Windows::Foundation::IInspectable&) {
            try {
                auto frame = sender.TryGetNextFrame();
                if (!frame) return;
                ComPtr<ID3D11Texture2D> tex;
                {
                    auto surface = frame.Surface();
                    auto access = surface.as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
                    winrt::check_hresult(access->GetInterface(IID_PPV_ARGS(&tex)));
                }
                frame.Close();
                if (!tex) return;
                D3D11_TEXTURE2D_DESC src{};
                tex->GetDesc(&src);
                D3D11_TEXTURE2D_DESC dd{};
                dd.Width = src.Width; dd.Height = src.Height;
                dd.MipLevels = 1; dd.ArraySize = 1; dd.Format = src.Format;
                dd.SampleDesc = src.SampleDesc;
                dd.Usage = D3D11_USAGE_DEFAULT;
                dd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                ComPtr<ID3D11Texture2D> copy;
                if (FAILED(device->CreateTexture2D(&dd, nullptr, &copy)) || !copy) return;
                ComPtr<ID3D11DeviceContext> ctx;
                device->GetImmediateContext(&ctx);
                if (!ctx) return;
                ctx->CopyResource(copy.Get(), tex.Get());
                {
                    std::lock_guard<std::mutex> lock(mtx);
                    frozen = std::move(copy);
                    fw = src.Width; fh = src.Height;
                    ++gotFrames;
                }
                cv.notify_all();
            } catch (...) {
            }
        });
        session = pool.CreateCaptureSession(item);
        try { session.IsCursorCaptureEnabled(true); } catch (...) {}
        try {
            if (WGC::GraphicsCaptureSession::IsSupported()) session.IsBorderRequired(false);
        } catch (...) {}
        session.StartCapture();

        {
            std::unique_lock<std::mutex> lock(mtx);
            cv.wait_for(lock, std::chrono::milliseconds(1500), [&] { return gotFrames >= 1; });
        }
        if (session) session.Close();
        try { if (pool) pool.FrameArrived(token); } catch (...) {}
        if (pool) pool.Close();

        ComPtr<ID3D11Texture2D> tex;
        {
            std::lock_guard<std::mutex> lock(mtx);
            tex = frozen;
        }
        if (tex && fw > 0 && fh > 0) {
            D3D11_TEXTURE2D_DESC d{};
            tex->GetDesc(&d);
            D3D11_TEXTURE2D_DESC sd = d;
            sd.Usage = D3D11_USAGE_STAGING;
            sd.BindFlags = 0;
            sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            sd.MiscFlags = 0;
            sd.ArraySize = 1; sd.MipLevels = 1;
            sd.SampleDesc.Count = 1; sd.SampleDesc.Quality = 0;
            ComPtr<ID3D11Texture2D> staging;
            hr = device->CreateTexture2D(&sd, nullptr, &staging);
            if (SUCCEEDED(hr) && staging) {
                context->CopyResource(staging.Get(), tex.Get());
                D3D11_MAPPED_SUBRESOURCE mapped{};
                hr = context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped);
                if (SUCCEEDED(hr)) {
                    const UINT w = fw, h = fh;
                    const size_t rowBytes = static_cast<size_t>(w) * 4;
                    bgra.resize(rowBytes * h);
                    for (UINT y = 0; y < h; ++y) {
                        std::memcpy(bgra.data() + static_cast<size_t>(y) * rowBytes,
                                    static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch,
                                    rowBytes);
                    }
                    context->Unmap(staging.Get(), 0);
                    outW = w; outH = h;
                    ok = true;
                }
            }
        }
        if (!ok) Logf(L"[shot] monitor capture got no frame (got=%d)", gotFrames);
    } catch (const winrt::hresult_error& ex) {
        Logf(L"[shot] monitor capture failed hr=0x%08X msg=%s", static_cast<unsigned>(ex.code().value),
             ex.message().c_str());
        try { if (session) session.Close(); if (pool) pool.Close(); } catch (...) {}
    } catch (...) {
        Logf(L"[shot] monitor capture failed unknown");
        try { if (session) session.Close(); if (pool) pool.Close(); } catch (...) {}
    }

    if (affinityChanged && shell && IsWindow(shell)) {
        SetWindowDisplayAffinity(shell, prevAffinity ? prevAffinity : WDA_NONE);
    }
    return ok;
}

}  // namespace ps