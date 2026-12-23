#include "renderer.h"

#include <d3dcompiler.h>

using namespace DirectX;

namespace ps {

namespace {

const char* const kShaderSrc = R"(
cbuffer Camera : register(b0) { row_major float4x4 gViewProj; };

struct VSIn {
    float3 pos   : POSITION;
    float2 uv    : TEXCOORD0;
    float4 color : COLOR0;
};
struct VSOut {
    float4 pos   : SV_POSITION;
    float2 uv    : TEXCOORD0;
    float4 color : COLOR0;
};

VSOut VSMain(VSIn i) {
    VSOut o;
    o.pos   = mul(float4(i.pos, 1.0f), gViewProj);
    o.uv    = i.uv;
    o.color = i.color;
    return o;
}

Texture2D    gTex  : register(t0);
SamplerState gSamp : register(s0);

float4 PSMain(VSOut i) : SV_TARGET {
    float3 c = gTex.Sample(gSamp, i.uv).rgb * i.color.rgb;
    return float4(c, 1.0f);
}
)";

}  // namespace

bool Renderer::CreatePipeline() {
    ComPtr<ID3DBlob> vsBlob, psBlob, err;

    HRESULT hr = D3DCompile(kShaderSrc, strlen(kShaderSrc), "paperspace.hlsl", nullptr, nullptr,
                            "VSMain", "vs_5_0", 0, 0, &vsBlob, &err);
    if (FAILED(hr)) {
        Logf(L"VS compile failed hr=0x%08X: %S", static_cast<unsigned>(hr),
             err ? static_cast<const char*>(err->GetBufferPointer()) : "");
        return false;
    }
    hr = D3DCompile(kShaderSrc, strlen(kShaderSrc), "paperspace.hlsl", nullptr, nullptr,
                    "PSMain", "ps_5_0", 0, 0, &psBlob, &err);
    if (FAILED(hr)) {
        Logf(L"PS compile failed hr=0x%08X: %S", static_cast<unsigned>(hr),
             err ? static_cast<const char*>(err->GetBufferPointer()) : "");
        return false;
    }

    hr = device_->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &vs_);
    if (FAILED(hr)) { LogHr(L"CreateVertexShader", hr); return false; }
    hr = device_->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &ps_);
    if (FAILED(hr)) { LogHr(L"CreatePixelShader", hr); return false; }

    const D3D11_INPUT_ELEMENT_DESC il[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT,    0, offsetof(Vertex, x), D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,       0, offsetof(Vertex, u), D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"COLOR",    0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, offsetof(Vertex, r), D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    hr = device_->CreateInputLayout(il, _countof(il), vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), &layout_);
    if (FAILED(hr)) { LogHr(L"CreateInputLayout", hr); return false; }

    D3D11_SAMPLER_DESC sd{};
    sd.Filter         = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU       = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD         = D3D11_FLOAT32_MAX;
    hr = device_->CreateSamplerState(&sd, &sampler_);
    if (FAILED(hr)) { LogHr(L"CreateSamplerState", hr); return false; }

    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode        = D3D11_FILL_SOLID;
    rd.CullMode        = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    hr = device_->CreateRasterizerState(&rd, &raster_);
    if (FAILED(hr)) { LogHr(L"CreateRasterizerState", hr); return false; }

    D3D11_BUFFER_DESC cbd{};
    cbd.ByteWidth      = sizeof(XMFLOAT4X4);   // 64 bytes，16 对齐
    cbd.Usage          = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags      = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    hr = device_->CreateBuffer(&cbd, nullptr, &cb_);
    if (FAILED(hr)) { LogHr(L"CreateBuffer(CB)", hr); return false; }

    D3D11_BUFFER_DESC vbd{};
    vbd.ByteWidth = sizeof(Vertex) * 6;
    vbd.Usage     = D3D11_USAGE_DYNAMIC;
    vbd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    vbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    hr = device_->CreateBuffer(&vbd, nullptr, &vb_);
    if (FAILED(hr)) { LogHr(L"CreateBuffer(VB)", hr); return false; }

    // 1x1 白色纹理：纯色 quad 采样它再乘顶点色
    const uint32_t white = 0xFFFFFFFFu;
    D3D11_SUBRESOURCE_DATA init{&white, sizeof(uint32_t), 0};
    D3D11_TEXTURE2D_DESC td{};
    td.Width = td.Height = 1;
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    hr = device_->CreateTexture2D(&td, &init, &whiteTex_);
    if (FAILED(hr)) { LogHr(L"CreateTexture2D(white)", hr); return false; }
    hr = device_->CreateShaderResourceView(whiteTex_.Get(), nullptr, &whiteSrv_);
    if (FAILED(hr)) { LogHr(L"CreateShaderResourceView(white)", hr); return false; }

    return true;
}

bool Renderer::Init(HWND hwnd, UINT width, UINT height) {
    width_  = width;
    height_ = height;

    const UINT createFlags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;

    D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL got = D3D_FEATURE_LEVEL_11_0;

    HRESULT hr = D3D11CreateDevice(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, createFlags,
        levels, _countof(levels), D3D11_SDK_VERSION,
        &device_, &got, &context_);
    if (FAILED(hr)) {
        LogHr(L"D3D11CreateDevice", hr);
        return false;
    }

    ComPtr<IDXGIDevice>  dxgiDevice;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactory2> factory;
    hr = device_.As(&dxgiDevice);
    if (SUCCEEDED(hr)) hr = dxgiDevice->GetAdapter(&adapter);
    if (SUCCEEDED(hr)) hr = adapter->GetParent(IID_PPV_ARGS(&factory));
    if (FAILED(hr)) {
        LogHr(L"DXGI factory", hr);
        return false;
    }

    DXGI_SWAP_CHAIN_DESC1 scd{};
    scd.Width              = width;
    scd.Height             = height;
    scd.Format             = DXGI_FORMAT_B8G8R8A8_UNORM;
    scd.SampleDesc.Count   = 1;
    scd.BufferUsage        = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.BufferCount        = 2;
    scd.Scaling            = DXGI_SCALING_STRETCH;
    scd.SwapEffect         = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    scd.AlphaMode          = DXGI_ALPHA_MODE_IGNORE;

    hr = factory->CreateSwapChainForHwnd(device_.Get(), hwnd, &scd, nullptr, nullptr, &swapChain_);
    if (FAILED(hr)) {
        LogHr(L"CreateSwapChainForHwnd", hr);
        return false;
    }
    factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);

    ComPtr<ID3D11Texture2D> backBuffer;
    hr = swapChain_->GetBuffer(0, IID_PPV_ARGS(&backBuffer));
    if (SUCCEEDED(hr)) hr = device_->CreateRenderTargetView(backBuffer.Get(), nullptr, &rtv_);
    if (FAILED(hr)) {
        LogHr(L"CreateRenderTargetView", hr);
        return false;
    }

    if (!CreatePipeline()) return false;

    // 深度缓冲（D32_FLOAT）：让魔方 27 个小立方体和卡片能按真实前后遮挡
    D3D11_TEXTURE2D_DESC dtd{};
    dtd.Width = width;
    dtd.Height = height;
    dtd.MipLevels = dtd.ArraySize = 1;
    dtd.Format = DXGI_FORMAT_D32_FLOAT;
    dtd.SampleDesc.Count = 1;
    dtd.Usage = D3D11_USAGE_DEFAULT;
    dtd.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    hr = device_->CreateTexture2D(&dtd, nullptr, &depthTex_);
    if (FAILED(hr)) { LogHr(L"CreateTexture2D(depth)", hr); return false; }
    hr = device_->CreateDepthStencilView(depthTex_.Get(), nullptr, &dsv_);
    if (FAILED(hr)) { LogHr(L"CreateDepthStencilView", hr); return false; }

    D3D11_DEPTH_STENCIL_DESC dsd{};
    dsd.DepthEnable = TRUE;
    dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    dsd.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
    hr = device_->CreateDepthStencilState(&dsd, &dsDepth_);
    if (FAILED(hr)) { LogHr(L"CreateDepthStencilState(depth)", hr); return false; }
    dsd.DepthEnable = FALSE;
    dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    hr = device_->CreateDepthStencilState(&dsd, &dsNone_);
    if (FAILED(hr)) { LogHr(L"CreateDepthStencilState(none)", hr); return false; }

    Logf(L"Renderer ready: %ux%u, FL %u.%u", width, height,
         (unsigned)(got >> 12), (unsigned)((got >> 8) & 0xF));
    return true;
}

ID3D11ShaderResourceView* Renderer::CreateBgraSrv(const void* bgra, int w, int h, int pitch) {
    if (!device_ || !bgra || w <= 0 || h <= 0) return nullptr;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = static_cast<UINT>(w);
    td.Height = static_cast<UINT>(h);
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{bgra, static_cast<UINT>(pitch), 0};
    ComPtr<ID3D11Texture2D> tex;
    HRESULT hr = device_->CreateTexture2D(&td, &init, &tex);
    if (FAILED(hr)) { LogHr(L"CreateTexture2D(bgra)", hr); return nullptr; }
    ID3D11ShaderResourceView* srv = nullptr;
    hr = device_->CreateShaderResourceView(tex.Get(), nullptr, &srv);
    if (FAILED(hr)) { LogHr(L"CreateShaderResourceView(bgra)", hr); return nullptr; }
    return srv;
}

void Renderer::Shutdown() {
    whiteSrv_.Reset();
    whiteTex_.Reset();
    vb_.Reset();
    cb_.Reset();
    raster_.Reset();
    sampler_.Reset();
    layout_.Reset();
    ps_.Reset();
    vs_.Reset();
    dsNone_.Reset();
    dsDepth_.Reset();
    dsv_.Reset();
    depthTex_.Reset();
    rtv_.Reset();
    swapChain_.Reset();
    context_.Reset();
    device_.Reset();
}

void Renderer::UploadMatrix(const XMFLOAT4X4& m) {
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (SUCCEEDED(context_->Map(cb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        memcpy(mapped.pData, &m, sizeof(m));
        context_->Unmap(cb_.Get(), 0);
    }
}

void Renderer::SetViewProj(const XMMATRIX& viewProj) {
    XMFLOAT4X4 m;
    XMStoreFloat4x4(&m, viewProj);
    UploadMatrix(m);
}

void Renderer::DrawCrosshair(float halfLenPx, float thicknessPx) {
    XMFLOAT4X4 ident;
    XMStoreFloat4x4(&ident, XMMatrixIdentity());
    UploadMatrix(ident);   // 顶点直接给 NDC
    context_->OMSetDepthStencilState(dsNone_.Get(), 0);   // 准星永远画在最上层

    const float fx = 1.0f / (static_cast<float>(width_) * 0.5f);
    const float fy = 1.0f / (static_cast<float>(height_) * 0.5f);
    const float lx = halfLenPx * fx, ly = halfLenPx * fy;
    const float tx = thicknessPx * fx, ty = thicknessPx * fy;
    const float rgba[4] = {0.85f, 0.92f, 1.0f, 1.0f};

    const XMFLOAT3 hbar[4] = {{-lx, ty, 0.0f}, {lx, ty, 0.0f}, {lx, -ty, 0.0f}, {-lx, -ty, 0.0f}};
    const XMFLOAT3 vbar[4] = {{-tx, ly, 0.0f}, {tx, ly, 0.0f}, {tx, -ly, 0.0f}, {-tx, -ly, 0.0f}};
    DrawQuad(hbar, nullptr, rgba);
    DrawQuad(vbar, nullptr, rgba);
}

void Renderer::BeginFrame(const float clearRgba[4]) {
    const float clear[4] = {clearRgba[0], clearRgba[1], clearRgba[2], clearRgba[3]};
    ID3D11RenderTargetView* rtv = rtv_.Get();
    context_->OMSetRenderTargets(1, &rtv, dsv_.Get());
    context_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);   // 不透明
    context_->OMSetDepthStencilState(dsDepth_.Get(), 0);       // 深度测试 + 写深度

    D3D11_VIEWPORT vp{};
    vp.TopLeftX = 0.0f;
    vp.TopLeftY = 0.0f;
    vp.Width    = static_cast<float>(width_);
    vp.Height   = static_cast<float>(height_);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    context_->RSSetViewports(1, &vp);
    context_->RSSetState(raster_.Get());

    context_->ClearRenderTargetView(rtv_.Get(), clear);
    context_->ClearDepthStencilView(dsv_.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0);

    context_->IASetInputLayout(layout_.Get());
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->VSSetShader(vs_.Get(), nullptr, 0);
    context_->PSSetShader(ps_.Get(), nullptr, 0);
    ID3D11Buffer* cb = cb_.Get();
    context_->VSSetConstantBuffers(0, 1, &cb);
    ID3D11SamplerState* samp = sampler_.Get();
    context_->PSSetSamplers(0, 1, &samp);
}

void Renderer::DrawQuad(const XMFLOAT3 corners[4], ID3D11ShaderResourceView* srv, const float rgba[4]) {
    static const float kU[4] = {0.0f, 1.0f, 1.0f, 0.0f};
    static const float kV[4] = {0.0f, 0.0f, 1.0f, 1.0f};
    static const int   kIdx[6] = {0, 1, 2, 0, 2, 3};

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context_->Map(vb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return;
    auto* verts = static_cast<Vertex*>(mapped.pData);
    for (int i = 0; i < 6; ++i) {
        const int c = kIdx[i];
        Vertex& v = verts[i];
        v.x = corners[c].x; v.y = corners[c].y; v.z = corners[c].z;
        v.u = kU[c]; v.v = kV[c];
        v.r = rgba[0]; v.g = rgba[1]; v.b = rgba[2]; v.a = rgba[3];
    }
    context_->Unmap(vb_.Get(), 0);

    const UINT stride = sizeof(Vertex), offset = 0;
    ID3D11Buffer* vb = vb_.Get();
    context_->IASetVertexBuffers(0, 1, &vb, &stride, &offset);

    ID3D11ShaderResourceView* view = srv ? srv : whiteSrv_.Get();
    context_->PSSetShaderResources(0, 1, &view);
    context_->Draw(6, 0);
}

void Renderer::EndFrame() {
    ID3D11ShaderResourceView* none[1] = {nullptr};
    context_->PSSetShaderResources(0, 1, none);
    swapChain_->Present(1, 0);  // vsync
}

}  // namespace ps