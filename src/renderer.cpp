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
    // Subtle room ambient light on the cards: soft ceiling falloff + warm floor bounce,
    // kept under 5% so captured window content stays readable.
    float y = 1.0 - i.uv.y;
    float amb = 0.965 + 0.045 * y + 0.015 * (1.0 - abs(i.uv.x * 2.0 - 1.0));
    return float4(c * amb, 1.0f);
}

// Room environment backdrop: cool overhead light, deep wall, warm floor bounce.
float4 PSBackdrop(VSOut i) : SV_TARGET {
    float y = 1.0 - i.uv.y;   // 0 = bottom, 1 = top
    float3 bot = float3(0.105, 0.098, 0.108);
    float3 mid = float3(0.072, 0.088, 0.122);
    float3 top = float3(0.135, 0.160, 0.205);
    float3 c = y < 0.55 ? lerp(bot, mid, smoothstep(0.0, 0.55, y))
                        : lerp(mid, top, smoothstep(0.55, 1.0, y));
    float2 d = (float2(i.uv.x, -i.uv.y) - float2(0.5, -0.08)) * float2(1.0, 1.35);
    c += float3(0.045, 0.055, 0.070) * exp(-dot(d, d) * 3.2);
    return float4(c, 1.0f);
}

cbuffer OrbParams : register(b1) {
    float4 gOrbTint;    // rgb = owner color (only tints the bands / rim, never the deep sky)
    float4 gOrbParam;   // y = halo mode (0/1), z = pulse, w = anim time (glitter twinkle)
    float4 gOrbKey;     // xyz = key point-light direction (camera space), w = scene ambient strength
    float4 gOrbFill;    // xyz = fill point-light direction (camera space), w = unused
    float4 gOrbRot0;    // 3x3 bead roll orientation, camera space (rows)
    float4 gOrbRot1;
    float4 gOrbRot2;
};

// Camera-space direction -> bead body space (only the embedded galaxy rotates with rolling)
float3 BeadSpace(float3 v) {
    return float3(dot(gOrbRot0.xyz, v), dot(gOrbRot1.xyz, v), dot(gOrbRot2.xyz, v));
}

// Room environment reflected by the glass: cool ceiling, warm floor bounce, side window.
// Matches the PaperSpace 3D scene ambient backdrop.
float3 SampleAmbient(float3 R) {
    float3 base = lerp(float3(0.008, 0.012, 0.024), float3(0.045, 0.060, 0.085),
                       saturate(0.5 + 0.5 * R.y));
    float warm = smoothstep(0.25, 0.95, -R.y) * 0.045;
    float side = smoothstep(0.35, 0.95, abs(R.x)) * smoothstep(-0.2, 0.6, R.z) * 0.05;
    return base + float3(0.08, 0.06, 0.05) * warm + float3(0.04, 0.10, 0.09) * side;
}

// Analytic point-light specular disc: small and hard, only the core clips to white.
// radius ~0.15-0.18 rad, feather ~0.025 rad -> ~11% of bead diameter, matching the reference frame.
float3 SpecPoint(float3 R, float3 L, float radius, float feather, float3 radiance) {
    float ang = acos(saturate(dot(R, normalize(L))));
    float core = 1.0 - smoothstep(radius - feather, radius + feather, ang);
    return radiance * core;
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
    float core = smoothstep(0.09, 0.0, r);
    float bloom = exp(-r * r * 14.0) * 0.35;   // high-threshold halo: only bright stars bleed
    float spikes = (smoothstep(0.025, 0.0, abs(d.x)) + smoothstep(0.025, 0.0, abs(d.y)))
                 * smoothstep(0.36, 0.0, r) * step(0.55, h.x) * 0.35;
    return core + bloom + spikes;
}

// Drawn-glass ribbons: broad cobalt-blue and orange-red/violet bands swept by two
// domain-warped fbm fields, plus thin iso-contour threads and golden arcs.
// Refraction along the sphere chord compresses and stretches them into rim arcs.
float3 Filaments(float3 q, float3 tint) {
    float w1 = (fbm3(q * 1.55 + 2.3) - 0.5) * 0.42;
    float w2 = (fbm3(q * 3.10 + float3(w1 * 2.4, -w1 * 1.8, w1 * 2.0) + 7.1) - 0.5) * 0.16;
    float3 axis = normalize(float3(0.28, 0.88, 0.38));
    float3 tang = normalize(cross(axis, float3(0.0, 0.0, 1.0)));
    float lat = dot(q, axis) + w1 + w2;
    float lon = dot(q, tang);

    float bd = (lat - 0.26) * 6.0;
    float wd = (lat + 0.12) * 6.5;
    float blueBand = exp(-bd * bd);
    float warmBand = exp(-wd * wd);
    float hue = 0.5 + 0.5 * sin(lon * 2.2 + w1 * 3.0 + 0.6);
    float3 warm = lerp(float3(1.00, 0.30, 0.12), float3(0.66, 0.18, 0.76), smoothstep(0.35, 0.75, hue));
    float3 col = float3(0.08, 0.34, 1.00) * blueBand * 1.15 * tint
               + warm * warmBand * 1.55;

    float field = fbm3(q * 2.6 + float3(w1, w2, w1 - w2) * 3.0 + 1.3);
    float thr = smoothstep(0.014, 0.0, abs(field - 0.44)) * 0.26
              + smoothstep(0.012, 0.0, abs(field - 0.62)) * 0.20;
    col += float3(0.72, 0.88, 1.00) * thr * tint;

    float3 nA = normalize(float3( 0.22, 0.80, 0.55));
    float3 nB = normalize(float3(-0.48, 0.58, 0.65));
    float arcs = smoothstep(0.012, 0.0, abs(dot(q, nA) - 0.12)) * 0.85
               + smoothstep(0.010, 0.0, abs(dot(q, nB) + 0.08)) * 0.65;
    col += float3(1.00, 0.85, 0.42) * arcs * (0.45 + 0.55 * warmBand);
    return col;
}

// Thousands of silver mica specks + sparse gold flakes suspended in the glass;
// illumination comes from the room light (not self-emissive) and twinkles per speck.
float3 Glitter(float3 q, float3 N, float anim) {
    float3 g = q * 30.0 + 5.7;    // ~27000 cells, ~23000 specks at density 0.85
    float3 cell = floor(g);
    float3 h = hash33(cell);
    if (h.z > 0.85) return 0.0;
    float3 d = g - (cell + 0.15 + 0.70 * h);
    float size = lerp(0.09, 0.30, h.x * h.x);
    float speck = smoothstep(size, 0.0, length(d));
    float lit = pow(saturate(dot(N, normalize(float3(-0.20, 0.70, 0.68)))), 1.0);
    float twinkle = 0.40 + 0.60 * pow(0.5 + 0.5 * sin(anim * (1.3 + 3.2 * h.y) + h.x * 6.283), 3.0);
    float3 col = lerp(float3(0.92, 0.96, 1.00), float3(1.00, 0.80, 0.36), step(0.82, h.y));
    return col * speck * (0.30 + 1.30 * lit) * twinkle;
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
    float3 V = float3(0.0, 0.0, 1.0);
    float3 I = -V;
    float NoV = saturate(dot(N, V));

    // 1. Two refractions: air -> glass -> air along the sphere chord
    const float nGlass = 1.52;
    float3 T1 = refract(I, N, 1.0 / nGlass);
    float cosI = saturate(-dot(N, T1));
    float pathLen = 2.0 * cosI;             // chord length inside the sphere
    float3 P2 = N + T1 * pathLen;           // exit point on the unit sphere
    float3 T2 = refract(T1, -P2, nGlass);   // glass -> air (zero on TIR)
    float sinOut = nGlass * sqrt(max(0.0, 1.0 - cosI * cosI));
    float tir = smoothstep(0.96, 1.04, sinOut);   // total internal reflection band
    float3 T2s = length(T2) > 0.001 ? normalize(T2) : normalize(reflect(T1, -P2));

    // 2. Beer-Lambert absorption in deep navy solid glass (surface tone ~#0a1a3a)
    float3 absorb = exp(-float3(0.50, 0.30, 0.12) * pathLen);
    float3 deep = float3(0.003, 0.009, 0.032);

    // Interior follows physical rolling only (no idle spin); two depths give real parallax
    const float tilt = 0.42, ct = cos(tilt), st = sin(tilt);
    float3 qIn = BeadSpace(normalize(-T1));
    qIn = float3(qIn.x, qIn.y * ct - qIn.z * st, qIn.y * st + qIn.z * ct);
    float3 qOut = BeadSpace(T2s);
    qOut = float3(qOut.x, qOut.y * ct - qOut.z * st, qOut.y * st + qOut.z * ct);

    // Interior is lit by the room environment, not self-emissive: inside the dark furnace
    // it goes nearly black while the two specular discs remain (as in the source video).
    float envStrength = gOrbKey.w;
    float envWrap = saturate(0.5 + 0.5 * dot(N, normalize(float3(-0.50, 0.45, 0.74))));
    float envLight = envStrength * (0.14 + 0.86 * envWrap);

    float3 tint = lerp(float3(0.85, 0.94, 1.0), gOrbTint.rgb, 0.26);
    float3 fil = Filaments(qIn, tint) * 0.68 + Filaments(qOut, tint) * 0.46;
    float3 glit = Glitter(qIn, N, gOrbParam.w) * 0.68
                + Glitter(qOut, N, gOrbParam.w + 1.7) * 0.46;

    float3 col = (deep + fil * absorb * 1.55 + glit * absorb * 4.20) * envLight;
    col += SampleAmbient(T2s) * 0.30 * envStrength;

    // Dark rim; bright edges come from compressed filaments and the room caustic below
    float rimDark = smoothstep(0.52, 0.98, r2);
    col *= (1.0 - 0.45 * rimDark) * (1.0 - 0.40 * tir);

    // Thick-glass edge refraction of the room light: fixed cyan-green caustic on the right,
    // warm bounce on the left; never spins with the bead interior.
    float rimBand = smoothstep(0.68, 0.93, r2) * (1.0 - smoothstep(0.97, 1.0, r2));
    float rightCaustic = smoothstep(0.25, 0.90, p.x) * smoothstep(-0.60, 0.40, p.y);
    float leftWarm = smoothstep(0.25, 0.90, -p.x) * smoothstep(-0.50, 0.40, p.y);
    col += (float3(0.18, 0.68, 0.50) * rightCaustic * 0.55
          + float3(0.62, 0.48, 0.20) * leftWarm * 0.22) * rimBand * envStrength;

    // Two small hard point-light discs: both near-white (lower one with a faint cyan edge)
    float3 R = reflect(I, N);
    float F = 0.04 + 0.96 * pow(1.0 - NoV, 5.0);
    col += SampleAmbient(R) * F;
    col += SpecPoint(R, gOrbKey.xyz,  0.180, 0.026, float3(1.00, 0.99, 0.97) * 1.55)
         + SpecPoint(R, gOrbFill.xyz, 0.145, 0.022, float3(0.92, 1.00, 0.96) * 1.45);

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
    ComPtr<ID3DBlob> backdropBlob;
    hr = D3DCompile(kShaderSrc, strlen(kShaderSrc), "paperspace.hlsl", nullptr, nullptr,
                    "PSBackdrop", "ps_5_0", 0, 0, &backdropBlob, &err);
    if (FAILED(hr)) {
        Logf(L"PSBackdrop compile failed hr=0x%08X: %S", static_cast<unsigned>(hr),
             err ? static_cast<const char*>(err->GetBufferPointer()) : "");
        return false;
    }

    hr = device_->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &vs_);
    if (FAILED(hr)) { LogHr(L"CreateVertexShader", hr); return false; }
    hr = device_->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &ps_);
    if (FAILED(hr)) { LogHr(L"CreatePixelShader", hr); return false; }
    hr = device_->CreatePixelShader(orbBlob->GetBufferPointer(), orbBlob->GetBufferSize(), nullptr, &orbPs_);
    if (FAILED(hr)) { LogHr(L"CreatePixelShader(orb)", hr); return false; }
    hr = device_->CreatePixelShader(backdropBlob->GetBufferPointer(), backdropBlob->GetBufferSize(), nullptr, &backdropPs_);
    if (FAILED(hr)) { LogHr(L"CreatePixelShader(backdrop)", hr); return false; }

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
    obd.ByteWidth      = sizeof(float) * 28;  // 7 x float4 (tint + param + key + fill + roll 3x3)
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
    backdropPs_.Reset();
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
    XMStoreFloat4x4(&viewProj_, viewProj);
    UploadMatrix(viewProj_);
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

    // Scene ambient light: room gradient backdrop in NDC, no depth write, then restore viewProj.
    XMFLOAT4X4 id;
    XMStoreFloat4x4(&id, XMMatrixIdentity());
    UploadMatrix(id);
    context_->PSSetShader(backdropPs_.Get(), nullptr, 0);
    const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    const XMFLOAT3 full[4] = {{-1.0f, 1.0f, 0.5f}, {1.0f, 1.0f, 0.5f},
                              {1.0f, -1.0f, 0.5f}, {-1.0f, -1.0f, 0.5f}};
    DrawQuad(full, nullptr, white);   // restores ps_ / blend / depth state
    UploadMatrix(viewProj_);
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

void Renderer::DrawGlassOrb(const XMFLOAT3 corners[4], const float rgba[4], const XMFLOAT4 roll[3],
                            float pulse, float animTime, bool halo, const float keyL[3], const float fillL[3]) {
    const float params[28] = {
        rgba[0], rgba[1], rgba[2], 1.0f,
        0.0f, halo ? 1.0f : 0.0f, pulse, animTime,
        keyL[0], keyL[1], keyL[2], 1.0f,    // key light dir + scene ambient strength
        fillL[0], fillL[1], fillL[2], 0.0f, // fill light dir
        roll[0].x, roll[0].y, roll[0].z, 0.0f,
        roll[1].x, roll[1].y, roll[1].z, 0.0f,
        roll[2].x, roll[2].y, roll[2].z, 0.0f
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