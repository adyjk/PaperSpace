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

cbuffer OrbParams : register(b1) {
    float4 gOrbTint;    // rgb = owner color (only tints nebula / rim, never the deep sky)
    float4 gOrbParam;   // x = spin angle, y = halo mode (0/1), z = pulse, w = unused
    float4 gOrbKey;     // xyz = key softbox direction (camera space), w = radiance
    float4 gOrbFill;    // xyz = fill strip direction (camera space), w = radiance
};

// Analytic studio environment seen in the spherical glass reflection.
// R is a reflection direction in camera space (+y up, +z toward camera).
float3 SampleStudio(float3 R) {
    // Soft studio ambient: bright ceiling, dark floor; gives the sphere real volume.
    float3 amb = lerp(float3(0.004, 0.008, 0.020), float3(0.08, 0.12, 0.20),
                      saturate(0.5 + 0.5 * R.y));

    // Key: tall narrow softbox -> curves into a soft elongated arc along the sphere
    float3 k = normalize(gOrbKey.xyz);
    float3 kup = abs(k.y) > 0.95 ? float3(1.0, 0.0, 0.0) : float3(0.0, 1.0, 0.0);
    float3 ku = normalize(cross(kup, k));
    float3 kv = cross(k, ku);
    float2 sp = float2(dot(R, ku), dot(R, kv));
    float box = exp(-sp.x * sp.x / (2.0 * 0.075 * 0.075))
              * smoothstep(0.42, 0.10, abs(sp.y))
              * smoothstep(0.35, 0.85, dot(R, k));

    // Fill: weaker, thinner cool strip
    float3 f = normalize(gOrbFill.xyz);
    float3 fup = abs(f.y) > 0.95 ? float3(1.0, 0.0, 0.0) : float3(0.0, 1.0, 0.0);
    float3 fu = normalize(cross(fup, f));
    float3 fv = cross(f, fu);
    float2 fp = float2(dot(R, fu), dot(R, fv));
    float strip = exp(-fp.x * fp.x / (2.0 * 0.045 * 0.045))
                * smoothstep(0.30, 0.08, abs(fp.y))
                * smoothstep(0.45, 0.88, dot(R, f));

    return amb
         + float3(1.00, 0.97, 0.92) * box * gOrbKey.w
         + float3(0.75, 0.86, 1.00) * strip * gOrbFill.w;
}

float3 hash33(float3 p) {
    p = frac(p * float3(0.1031, 0.1030, 0.0973));
    p += dot(p, p.yxz + 33.33);
    return frac((p.xxy + p.yxx) * p.zyx);
}

float vnoise(float3 x) {
    float3 i = floor(x), f = frac(x);
    f = f * f * (3.0 - 2.0 * f);
    float n000 = hash33(i + float3(0.0, 0.0, 0.0)).x;
    float n100 = hash33(i + float3(1.0, 0.0, 0.0)).x;
    float n010 = hash33(i + float3(0.0, 1.0, 0.0)).x;
    float n110 = hash33(i + float3(1.0, 1.0, 0.0)).x;
    float n001 = hash33(i + float3(0.0, 0.0, 1.0)).x;
    float n101 = hash33(i + float3(1.0, 0.0, 1.0)).x;
    float n011 = hash33(i + float3(0.0, 1.0, 1.0)).x;
    float n111 = hash33(i + float3(1.0, 1.0, 1.0)).x;
    return lerp(lerp(lerp(n000, n100, f.x), lerp(n010, n110, f.x), f.y),
                lerp(lerp(n001, n101, f.x), lerp(n011, n111, f.x), f.y), f.z);
}

float fbm3(float3 p) {
    float v = 0.0, a = 0.5;
    for (int k = 0; k < 4; ++k) {
        v += a * vnoise(p);
        p = p * 2.03 + 11.7;
        a *= 0.5;
    }
    return v;
}

// 3D cell starfield embedded inside the glass bead
float starLayer(float3 p, float scale, float density, float radius, float3 seed) {
    float3 g = p * scale + seed;
    float3 cell = floor(g);
    float3 h = hash33(cell);
    if (h.z > density) return 0.0;
    float3 d = g - (cell + 0.15 + 0.70 * h);
    return smoothstep(radius, 0.0, length(d)) * (0.45 + 0.55 * h.x);
}

float brightStar(float3 p, float scale, float density, float3 seed) {
    float3 g = p * scale + seed;
    float3 cell = floor(g);
    float3 h = hash33(cell + 17.3);
    if (h.z > density) return 0.0;
    float3 d = g - (cell + 0.20 + 0.60 * h);
    float r = length(d);
    float core = smoothstep(0.10, 0.0, r);
    float spikes = (smoothstep(0.030, 0.0, abs(d.x)) + smoothstep(0.030, 0.0, abs(d.y)))
                 * smoothstep(0.42, 0.0, r) * 0.18;
    return core + spikes;
}

float4 PSOrb(VSOut i) : SV_TARGET {
    float2 p = i.uv * 2.0 - 1.0;
    float r2 = dot(p, p);
    if (r2 > 1.0) discard;

    if (gOrbParam.y > 0.5) {
        float glow = pow(max(0.0, 1.0 - r2), 2.8);
        float3 haloCol = lerp(float3(0.16, 0.32, 0.82), gOrbTint.rgb, 0.55);
        return float4(haloCol, glow * (0.24 + 0.10 * gOrbParam.z));
    }

    float z = sqrt(max(0.0, 1.0 - r2));
    float3 N = normalize(float3(p.x, -p.y, z));

    // Interior galaxy is seen through the refracting sphere, then rotates.
    float3 V = float3(0.0, 0.0, 1.0);
    float3 T = refract(-V, N, 1.0 / 1.52);       // air -> glass (n = 1.52)
    float3 qDir = normalize(lerp(N, -T, 0.55));  // lens-bent interior view ray
    float a = gOrbParam.x;
    float ca = cos(a), sa = sin(a);
    float3 q = float3(qDir.x * ca - qDir.z * sa, qDir.y, qDir.x * sa + qDir.z * ca);
    float tilt = 0.42, ct = cos(tilt), st = sin(tilt);
    q = float3(q.x, q.y * ct - q.z * st, q.y * st + q.z * ct);

    float3 axis = normalize(float3(0.34, 0.86, 0.38));
    float3 tang = normalize(cross(axis, float3(0.0, 0.0, 1.0)));
    float lat = dot(q, axis);
    float lon = dot(q, tang);
    float warp = (fbm3(q * 3.4 + 4.1) - 0.5) * 0.30
               + (fbm3(q * 7.8 + 9.3) - 0.5) * 0.10;
    float bandD = lat - 0.06 + warp;
    float band = exp(-bandD * bandD * 15.0);
    float bandWide = exp(-bandD * bandD * 4.5);
    float cloud = fbm3(q * 9.0 + 3.0);

    float hue = 0.5 + 0.5 * sin(lon * 3.1 + fbm3(q * 4.0) * 3.0 + 0.8);
    float3 neb = lerp(float3(0.08, 0.28, 0.92), float3(0.12, 0.72, 0.95), smoothstep(0.00, 0.45, hue));
    neb = lerp(neb, float3(0.55, 0.20, 0.88), smoothstep(0.45, 0.72, hue));
    neb = lerp(neb, float3(1.00, 0.38, 0.14), smoothstep(0.72, 0.92, hue));
    neb = lerp(neb, float3(1.00, 0.80, 0.32), smoothstep(0.92, 1.00, hue));

    // Drawn-glass orbital trails sweeping across the bead
    float3 nA = normalize(float3( 0.24, 0.82, 0.51));
    float3 nB = normalize(float3(-0.45, 0.62, 0.64));
    float3 nC = normalize(float3( 0.62, 0.28, 0.73));
    float arcs = smoothstep(0.010, 0.0, abs(dot(q, nA) - 0.14)) * 0.55
               + smoothstep(0.008, 0.0, abs(dot(q, nB) + 0.06)) * 0.42
               + smoothstep(0.007, 0.0, abs(dot(q, nC) - 0.22)) * 0.35;
    float3 arcCol = lerp(float3(0.75, 0.88, 1.0), float3(1.0, 0.82, 0.48), saturate(hue));

    float dust = starLayer(q, 46.0, 0.55, 0.20, float3(0.0, 0.0, 0.0))
               + starLayer(q, 78.0, 0.45, 0.18, float3(0.37, 0.11, 0.29)) * 0.70
               + starLayer(q, 118.0, 0.48, 0.16, float3(3.1, 1.9, 0.7)) * 0.55;
    float bigStars = brightStar(q, 15.0, 0.30, float3(1.7, 0.9, 2.3));
    float goldFoil = starLayer(q, 26.0, 0.16, 0.28, float3(2.7, 4.1, 1.3));
    dust *= 0.45 + 1.15 * bandWide;

    float3 deep = lerp(float3(0.006, 0.012, 0.040), float3(0.020, 0.038, 0.105),
                       saturate(0.5 + 0.5 * N.y));
    float3 tint = lerp(float3(0.75, 0.88, 1.0), gOrbTint.rgb, 0.40);
    float3 col = deep
               + neb * band * (0.72 + 0.48 * cloud) * tint
               + neb * bandWide * 0.10
               + arcCol * arcs * (0.20 + 0.80 * bandWide) * tint
               + float3(0.92, 0.96, 1.0) * dust * (0.45 + 1.05 * bandWide)
               + float3(1.0, 1.0, 1.0) * bigStars * 1.35
               + float3(1.0, 0.78, 0.34) * goldFoil * 1.10;

    // Physical glass: Schlick Fresnel (n=1.52 -> F0=0.04), front-surface
    // studio softbox reflection + dimmer inner-surface reflection. No painted circles.
    float NoV = max(dot(N, V), 0.0);
    float F = 0.04 + 0.96 * pow(1.0 - NoV, 5.0);
    float3 R = reflect(-V, N);
    float3 frontRefl = SampleStudio(R) * F;
    float3 backRefl  = SampleStudio(normalize(float3(-R.x * 0.55, R.y * 0.55, R.z))) * (F * 0.06);

    // Total internal reflection dark ring near the silhouette + mild dispersive rim
    float rimDark = smoothstep(0.74, 0.96, r2);
    col *= 1.0 - 0.32 * rimDark;
    col += frontRefl + backRefl
         + float3(0.35, 0.62, 1.0) * pow(1.0 - NoV, 4.0) * 0.32;

    float edge = smoothstep(1.0, 0.94, r2);
    return float4(col, edge);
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
    ComPtr<ID3DBlob> orbBlob;
    hr = D3DCompile(kShaderSrc, strlen(kShaderSrc), "paperspace.hlsl", nullptr, nullptr,
                    "PSOrb", "ps_5_0", 0, 0, &orbBlob, &err);
    if (FAILED(hr)) {
        Logf(L"PSOrb compile failed hr=0x%08X: %S", static_cast<unsigned>(hr),
             err ? static_cast<const char*>(err->GetBufferPointer()) : "");
        return false;
    }

    hr = device_->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &vs_);
    if (FAILED(hr)) { LogHr(L"CreateVertexShader", hr); return false; }
    hr = device_->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &ps_);
    if (FAILED(hr)) { LogHr(L"CreatePixelShader", hr); return false; }
    hr = device_->CreatePixelShader(orbBlob->GetBufferPointer(), orbBlob->GetBufferSize(), nullptr, &orbPs_);
    if (FAILED(hr)) { LogHr(L"CreatePixelShader(orb)", hr); return false; }

    D3D11_BLEND_DESC bd{};
    bd.RenderTarget[0].BlendEnable = TRUE;
    bd.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    hr = device_->CreateBlendState(&bd, &blendAlpha_);
    if (FAILED(hr)) { LogHr(L"CreateBlendState(alpha)", hr); return false; }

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

    D3D11_BUFFER_DESC obd{};
    obd.ByteWidth      = sizeof(float) * 16;  // 4 x float4 (tint + param + key + fill)
    obd.Usage          = D3D11_USAGE_DYNAMIC;
    obd.BindFlags      = D3D11_BIND_CONSTANT_BUFFER;
    obd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    hr = device_->CreateBuffer(&obd, nullptr, &orbCb_);
    if (FAILED(hr)) { LogHr(L"CreateBuffer(OrbCB)", hr); return false; }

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
    orbCb_.Reset();
    cb_.Reset();
    blendAlpha_.Reset();
    raster_.Reset();
    sampler_.Reset();
    layout_.Reset();
    orbPs_.Reset();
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

void Renderer::DrawGlassOrb(const XMFLOAT3 corners[4], const float rgba[4], float spin, float pulse, bool halo,
                            const float keyL[3], const float fillL[3]) {
    const float params[16] = {
        rgba[0], rgba[1], rgba[2], 1.0f,
        spin, halo ? 1.0f : 0.0f, pulse, 0.0f,
        keyL[0], keyL[1], keyL[2], 2.8f,    // key softbox radiance
        fillL[0], fillL[1], fillL[2], 1.0f  // fill strip radiance
    };
    D3D11_MAPPED_SUBRESOURCE cbMap{};
    if (FAILED(context_->Map(orbCb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &cbMap))) return;
    memcpy(cbMap.pData, params, sizeof(params));
    context_->Unmap(orbCb_.Get(), 0);
    ID3D11Buffer* orbCb = orbCb_.Get();
    context_->PSSetConstantBuffers(1, 1, &orbCb);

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
        v.r = rgba[0]; v.g = rgba[1]; v.b = rgba[2]; v.a = 1.0f;
    }
    context_->Unmap(vb_.Get(), 0);

    const UINT stride = sizeof(Vertex), offset = 0;
    ID3D11Buffer* vb = vb_.Get();
    context_->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
    context_->OMSetBlendState(blendAlpha_.Get(), nullptr, 0xFFFFFFFF);
    context_->OMSetDepthStencilState(dsNone_.Get(), 0);
    context_->PSSetShader(orbPs_.Get(), nullptr, 0);
    context_->Draw(6, 0);
    context_->PSSetShader(ps_.Get(), nullptr, 0);
    context_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
    context_->OMSetDepthStencilState(dsDepth_.Get(), 0);
}

void Renderer::EndFrame() {
    ID3D11ShaderResourceView* none[1] = {nullptr};
    context_->PSSetShaderResources(0, 1, none);
    swapChain_->Present(1, 0);  // vsync
}

}  // namespace ps