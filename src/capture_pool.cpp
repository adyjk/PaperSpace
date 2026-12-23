#include "capture_pool.h"

#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

#include <map>
#include <mutex>
#include <set>

namespace WGC   = winrt::Windows::Graphics::Capture;
namespace WGD   = winrt::Windows::Graphics::DirectX;
namespace WGD3D = winrt::Windows::Graphics::DirectX::Direct3D11;

namespace ps {

namespace {

constexpr auto kPixelFormat = WGD::DirectXPixelFormat::B8G8R8A8UIntNormalized;
constexpr int  kPoolBuffers = 2;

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

    // 以下由 mtx 保护
    mutable std::mutex               mtx;
    ComPtr<ID3D11Texture2D>          srvTex;   // SRV 对应的纹理（判断帧池是否换了缓冲）
    ComPtr<ID3D11ShaderResourceView> srv;
    UINT                             width = 0;
    UINT                             height = 0;
    uint64_t                         frames = 0;
    uint64_t                         lastFrameQpc = 0;
};

void OnFrameArrived(const std::shared_ptr<Entry>& e, const WGC::Direct3D11CaptureFramePool& sender) {
    try {
        auto frame = sender.TryGetNextFrame();
        if (!frame) return;

        const winrt::Windows::Graphics::SizeInt32 contentSize = frame.ContentSize();
        if (contentSize.Width != e->poolSize.Width || contentSize.Height != e->poolSize.Height) {
            // 帧池尺寸必须等于内容尺寸，否则重建
            if (contentSize.Width > 0 && contentSize.Height > 0) {
                Logf(L"[capture] hwnd=%p resize %dx%d -> %dx%d, recreate pool",
                     e->hwnd, e->poolSize.Width, e->poolSize.Height, contentSize.Width, contentSize.Height);
                e->pool.Recreate(e->device, kPixelFormat, kPoolBuffers, contentSize);
                e->poolSize = contentSize;
            }
            frame.Close();
            return;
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
        if (e->srvTex.Get() != tex.Get() || !e->srv) {
            D3D11_TEXTURE2D_DESC d{};
            tex->GetDesc(&d);
            ComPtr<ID3D11ShaderResourceView> srv;
            HRESULT hr = e->d3dDevice->CreateShaderResourceView(tex.Get(), nullptr, &srv);
            if (FAILED(hr)) {
                LogHr(L"CreateShaderResourceView(frame)", hr);
                return;
            }
            e->srv = srv;
            e->srvTex = tex;
            e->width = d.Width;
            e->height = d.Height;
        }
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
                                  const WGD3D::IDirect3DDevice& winrtDev) {
    auto e = std::make_shared<Entry>();
    e->hwnd = hwnd;
    e->title = title;
    e->d3dDevice = d3dDev;
    e->device = winrtDev;

    try {
        auto interop = winrt::get_activation_factory<WGC::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
        winrt::check_hresult(interop->CreateForWindow(
            hwnd, winrt::guid_of<WGC::GraphicsCaptureItem>(), winrt::put_abi(e->item)));
        if (!e->item) {
            Logf(L"[capture] hwnd=%p (%s): CreateForWindow returned null item", hwnd, title.c_str());
            e->failed = true;
            return e;
        }

        e->poolSize = e->item.Size();
        if (e->poolSize.Width <= 0 || e->poolSize.Height <= 0) {
            Logf(L"[capture] hwnd=%p (%s): empty item size %dx%d", hwnd, title.c_str(),
                 e->poolSize.Width, e->poolSize.Height);
            e->failed = true;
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
        return e;
    } catch (...) {
        Logf(L"[capture] start FAILED hwnd=%p (%s) unknown", hwnd, title.c_str());
        e->failed = true;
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
    e->session = nullptr;
    e->pool = nullptr;
    e->item = nullptr;
}

}  // namespace

struct CapturePool::Impl {
    ID3D11Device*          device = nullptr;   // 非拥有
    ID3D11DeviceContext*   context = nullptr;  // 非拥有
    WGD3D::IDirect3DDevice winrtDevice{nullptr};
    std::map<HWND, std::shared_ptr<Entry>> entries;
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
    return impl_->winrtDevice != nullptr;
}

void CapturePool::Sync(const std::vector<WindowInfo>& windows) {
    if (!impl_->device) return;

    std::set<HWND> wanted;
    for (const auto& w : windows) {
        if (w.capturable) wanted.insert(w.hwnd);
    }

    // 关闭已消失 / 不再可抓的会话
    for (auto it = impl_->entries.begin(); it != impl_->entries.end();) {
        if (!wanted.count(it->first)) {
            StopEntry(it->second);
            Logf(L"[capture] stopped hwnd=%p \"%s\" (frames=%llu)", it->first, it->second->title.c_str(),
                 static_cast<unsigned long long>(it->second->frames));
            it = impl_->entries.erase(it);
        } else {
            ++it;
        }
    }

    // 新窗口开会话
    for (const auto& w : windows) {
        if (!w.capturable) continue;
        if (impl_->entries.count(w.hwnd)) {
            impl_->entries[w.hwnd]->title = w.title;
            continue;
        }
        auto e = StartEntry(w.hwnd, w.title, impl_->device, impl_->winrtDevice);
        impl_->entries[w.hwnd] = std::move(e);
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
        Logf(L"[stats]   hwnd=%p %ux%u frames=%llu last=%.0fms ago failed=%d \"%s\"", hwnd, e->width,
             e->height, static_cast<unsigned long long>(e->frames), sinceMs, e->failed ? 1 : 0,
             e->title.c_str());
    }
}

void CapturePool::Shutdown() {
    for (auto& [hwnd, e] : impl_->entries) StopEntry(e);
    impl_->entries.clear();
    impl_->winrtDevice = nullptr;
    impl_->device = nullptr;
    impl_->context = nullptr;
}

}  // namespace ps