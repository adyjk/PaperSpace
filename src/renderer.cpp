#include "renderer.h"

#include <cstdint>
#include <cstring>
#include <vector>
#include <d3dcompiler.h>

using namespace DirectX;

namespace ps {

namespace {

const char* const kShaderSrc = R"(
cbuffer Camera : register(b0) { row_major float4x4 gViewProj; };

// One shared light rig for backdrop / cards / cube / glass bead (128 bytes).
cbuffer SceneLight : register(b2) {
    float4 gSunDir;    // xyz = key light dir (camera space, toward light), w = key intensity
    float4 gSunColor;  // rgb = key linear radiance, w = angular radius (rad)
    float4 gSkyTop;    // rgb = ceiling / sky irradiance (linear), w = sky strength
    float4 gSkyBot;    // rgb = floor / wall bounce irradiance (linear), w = bounce strength
    float4 gEnvRot0;   // camera space -> world space 3x3 (rows), locks environment to the world
    float4 gEnvRot1;
    float4 gEnvRot2;
    float4 gAmbient;   // x = envStrength (0 furnace / 1 lit room), y = mip bias, z/w = reserved
};

struct VSIn {
    float3 pos   : POSITION;
    float2 uv    : TEXCOORD0;
    float4 color : COLOR0;
    float3 nrm   : NORMAL;
};
struct VSOut {
    float4 pos   : SV_POSITION;
    float2 uv    : TEXCOORD0;
    float4 color : COLOR0;
    float3 nrm   : NORMAL;
};

VSOut VSMain(VSIn i) {
    VSOut o;
    o.pos   = mul(float4(i.pos, 1.0f), gViewProj);
    o.uv    = i.uv;
    o.color = i.color;
    o.nrm   = i.nrm;
    return o;
}

Texture2D    gTex     : register(t0);
SamplerState gSamp    : register(s0);
TextureCube  gEnvCube : register(t1);
SamplerState gEnvSamp : register(s1);

float3 ToWorld(float3 v) {
    return float3(dot(gEnvRot0.xyz, v), dot(gEnvRot1.xyz, v), dot(gEnvRot2.xyz, v));
}
float3 ToLinear(float3 c) { return pow(max(c, 0.0), 2.2); }
float3 ToSRGB(float3 c)   { return pow(saturate(c), 1.0 / 2.2); }

// Single environment source baked from the actual room + card wall (6x64x64 RGBA16F).
float3 SampleEnv(float3 Rw) {
    return gEnvCube.SampleLevel(gEnvSamp, normalize(Rw), gAmbient.y).rgb;
}
float3 SampleEnvCam(float3 Rc) { return SampleEnv(ToWorld(Rc)); }

float4 PSMain(VSOut i) : SV_TARGET {
    float3 albedo = ToLinear(gTex.Sample(gSamp, i.uv).rgb * i.color.rgb);
    float3 nW = normalize(i.nrm);
    float3 sunW = ToWorld(gSunDir.xyz);
    float ndl = saturate(dot(nW, sunW));
    // Hemisphere irradiance + single key light, shared with bead and backdrop.
    float3 irrad = gSkyTop.rgb * gSkyTop.w * (0.5 + 0.5 * nW.y)
                 + gSkyBot.rgb * gSkyBot.w * (0.5 - 0.5 * nW.y)
                 + gSunColor.rgb * gSunDir.w * ndl * 0.35;
    return float4(ToSRGB(albedo * lerp(0.02, irrad, gAmbient.x)), 1.0f);
}

// Room backdrop samples the same environment probe as the glass reflection.
// Camera rotations now reveal different parts of the room (A1).
float4 PSBackdrop(VSOut i) : SV_TARGET {
    float2 p = i.uv * 2.0 - 1.0;
    float3 Rc = normalize(float3(p.x * 0.72, -p.y * 0.55, 0.85));
    float3 c = SampleEnvCam(Rc) * gAmbient.x + 0.02 * gAmbient.x;
    return float4(ToSRGB(c), 1.0f);
}

cbuffer OrbParams : register(b1) {
    float4 gOrbTint;    // rgb = owner color (only tints the bands / rim, never the deep sky)
    float4 gOrbParam;   // y = halo mode (0/1), z = pulse, w = anim time (glitter twinkle)
    float4 gOrbRot0;    // 3x3 bead roll orientation, camera space (rows)
    float4 gOrbRot1;
    float4 gOrbRot2;
};

// Camera-space direction -> bead body space (only the embedded galaxy rotates with rolling)
float3 BeadSpace(float3 v) {
    return float3(dot(gOrbRot0.xyz, v), dot(gOrbRot1.xyz, v), dot(gOrbRot2.xyz, v));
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

    float bd = (lat - 0.26) * 5.2;
    float wd = (lat + 0.52) * 16.0;   // narrow orange/violet ribbon, deep navy elsewhere
    float blueBand = exp(-bd * bd);
    float warmBand = exp(-wd * wd);
    float hue = 0.5 + 0.5 * sin(lon * 2.2 + w1 * 3.0 + 0.6);
    float3 warm = lerp(float3(1.00, 0.18, 0.05), float3(0.50, 0.10, 0.60), smoothstep(0.35, 0.75, hue));
    float3 col = float3(0.02, 0.26, 1.00) * blueBand * 2.00 * tint
               + warm * warmBand * 1.60;

    float field = fbm3(q * 2.6 + float3(w1, w2, w1 - w2) * 3.0 + 1.3);
    float thr = smoothstep(0.014, 0.0, abs(field - 0.44)) * 0.26
              + smoothstep(0.012, 0.0, abs(field - 0.62)) * 0.20;
    col += float3(0.06, 0.30, 1.00) * thr * tint;

    float3 nA = normalize(float3( 0.22, 0.80, 0.55));
    float3 nB = normalize(float3(-0.48, 0.58, 0.65));
    float arcs = smoothstep(0.016, 0.0, abs(dot(q, nA) - 0.12)) * 0.85
               + smoothstep(0.013, 0.0, abs(dot(q, nB) + 0.08)) * 0.65;
    col += float3(1.00, 0.58, 0.16) * arcs * (0.55 + 0.70 * warmBand);
    return col;
}

// Silver mica specks + sparse gold flakes suspended in the glass.
// Each flake has its own random normal: it flashes only when that normal aligns with
// the half vector (view + key light), so camera motion changes the sparkle (A6).
float3 Glitter(float3 q, float3 V, float anim) {
    float3 g = q * 52.0 + 5.7;
    float3 cell = floor(g);
    float3 h = hash33(cell);
    if (h.z > 0.88) return 0.0;
    float3 d = g - (cell + 0.15 + 0.70 * h);
    float size = lerp(0.16, 0.42, h.x * h.x);
    float speck = smoothstep(size, 0.0, length(d));
    float3 nf = normalize(2.0 * hash33(cell + 3.1) - 1.0);
    float3 H = normalize(gSunDir.xyz + V);
    float lit = pow(saturate(dot(nf, H)), 24.0);
    float twinkle = 0.40 + 0.60 * pow(0.5 + 0.5 * sin(anim * (1.3 + 3.2 * h.y) + h.x * 6.283), 3.0);
    float3 col = lerp(float3(0.92, 0.96, 1.00), float3(1.00, 0.80, 0.36), step(0.92, h.y));
    return col * speck * (0.38 + 2.80 * lit) * twinkle;
}

float4 PSOrb(VSOut i) : SV_TARGET {
    float2 p = i.uv * 2.0 - 1.0;
    float r2 = dot(p, p);
    if (r2 > 1.0) discard;

    if (gOrbParam.y > 0.5) {
        float glow = pow(max(0.0, 1.0 - r2), 2.8);
        float3 haloCol = lerp(float3(0.16, 0.32, 0.82), gOrbTint.rgb, 0.55);
        return float4(ToSRGB(haloCol), glow * (0.24 + 0.10 * gOrbParam.z));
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

    // 2. Beer-Lambert absorption in deep navy solid glass (target surface tone ~#0a1a3a).
    // k in units of 1/bead-radius; chord length is in [0,2] radii.
    const float3 kAbsorb = float3(1.62, 1.14, 0.74);
    float3 absorbIn  = exp(-kAbsorb * pathLen);
    float3 absorbOut = exp(-kAbsorb * pathLen * 0.5);
    float3 deep = float3(0.0007, 0.0045, 0.032);

    // Interior follows physical rolling only (no idle spin); two depths give real parallax
    const float tilt = 0.42, ct = cos(tilt), st = sin(tilt);
    float3 qIn = BeadSpace(normalize(-T1));
    qIn = float3(qIn.x, qIn.y * ct - qIn.z * st, qIn.y * st + qIn.z * ct);
    float3 qOut = BeadSpace(T2s);
    qOut = float3(qOut.x, qOut.y * ct - qOut.z * st, qOut.y * st + qOut.z * ct);

    // Interior is lit by the one shared scene light rig (not self-emissive).
    // envStrength = 0 reproduces the 493C furnace frame: interior black, specular discs remain.
    float envStrength = gAmbient.x;
    float envWrap = saturate(0.5 + 0.5 * dot(N, normalize(gSunDir.xyz)));
    float envLight = envStrength * envWrap;

    float3 tint = lerp(float3(0.85, 0.94, 1.0), gOrbTint.rgb, 0.10);
    float3 fil = Filaments(qIn, tint) * 0.68 * absorbIn + Filaments(qOut, tint) * 0.46 * absorbOut;
    float3 glit = Glitter(qIn, V, gOrbParam.w) * 0.68 * absorbIn
                + Glitter(qOut, V, gOrbParam.w + 1.7) * 0.46 * absorbOut;

    float3 col = (deep + fil * 1.20 + glit * 2.20) * envLight;
    // TIR surfaces reflect internally; they must not transmit the room behind the bead.
    col += SampleEnvCam(T2s) * 0.0 * envStrength * (1.0 - tir);

    // Dark rim; bright edges come from compressed filaments and the room caustic below
    float rimDark = smoothstep(0.52, 0.98, r2);
    col *= (1.0 - 0.45 * rimDark) * (1.0 - 0.40 * tir);

    // Thick-glass edge refraction of the room light: kept until P1 probe replaces it,
    // now driven by the shared environment probe and camera rotation (A8).
    float rimBand = smoothstep(0.68, 0.93, r2) * (1.0 - smoothstep(0.97, 1.0, r2));
    float rightCaustic = smoothstep(0.25, 0.90, p.x) * smoothstep(-0.60, 0.40, p.y);
    float leftWarm = smoothstep(0.25, 0.90, -p.x) * smoothstep(-0.50, 0.40, p.y);
    float3 rightEnv = SampleEnvCam(normalize(float3( 0.85, 0.12, 0.50)));
    float3 leftEnv  = SampleEnvCam(normalize(float3(-0.85, 0.10, 0.50)));
    col += (rightEnv * float3(0.85, 2.80, 2.10) * rightCaustic * 1.30
          + leftEnv  * float3(1.10, 1.20, 1.30) * leftWarm * 0.32) * rimBand * envStrength;

    // Environment reflection only (no artificial point-light discs on the bead).
    float3 R = reflect(I, N);
    float F = 0.04 + 0.96 * pow(1.0 - NoV, 5.0);
    col += SampleEnvCam(R) * F * envStrength * 0.3;

    float edge = smoothstep(1.0, 0.94, r2);
    return float4(ToSRGB(col), edge);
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
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT,    0, offsetof(Vertex, x),  D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,       0, offsetof(Vertex, u),  D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"COLOR",    0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, offsetof(Vertex, r),  D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"NORMAL",   0, DXGI_FORMAT_R32G32B32_FLOAT,    0, offsetof(Vertex, nx), D3D11_INPUT_PER_VERTEX_DATA, 0},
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
    obd.ByteWidth      = sizeof(float) * 20;  // 5 x float4 (tint + param + roll 3x3)
    obd.Usage          = D3D11_USAGE_DYNAMIC;
    obd.BindFlags      = D3D11_BIND_CONSTANT_BUFFER;
    obd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    hr = device_->CreateBuffer(&obd, nullptr, &orbCb_);
    if (FAILED(hr)) { LogHr(L"CreateBuffer(OrbCB)", hr); return false; }

    D3D11_BUFFER_DESC scbd{};
    scbd.ByteWidth      = sizeof(float) * 32; // 128B: one shared light rig (b2)
    scbd.Usage          = D3D11_USAGE_DYNAMIC;
    scbd.BindFlags      = D3D11_BIND_CONSTANT_BUFFER;
    scbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    hr = device_->CreateBuffer(&scbd, nullptr, &sceneCb_);
    if (FAILED(hr)) { LogHr(L"CreateBuffer(SceneCB)", hr); return false; }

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
    hwnd_   = hwnd;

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

    // 本机实测：CreateSwapChainForHwnd 偶发返回 DXGI_ERROR_INVALID_CALL(0x887A0001)，
    // 隔一会儿重试即可成功（此前只试一次 → 弹框退出，用户只能再双击一次）。
    for (int attempt = 1; attempt <= 3; ++attempt) {
        hr = factory->CreateSwapChainForHwnd(device_.Get(), hwnd, &scd, nullptr, nullptr, &swapChain_);
        if (SUCCEEDED(hr)) break;
        Logf(L"[perf] CreateSwapChainForHwnd attempt=%d failed hr=0x%08X", attempt,
             static_cast<unsigned>(hr));
        swapChain_.Reset();
        Sleep(static_cast<DWORD>(120 * attempt));
    }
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
    if (!CreateEnvProbe()) return false;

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

namespace {

uint16_t FloatToHalf(float f) {
    uint32_t x;
    memcpy(&x, &f, sizeof(x));
    const uint32_t sign = (x >> 16) & 0x8000u;
    const uint32_t expRaw = (x >> 23) & 0xffu;
    if (expRaw == 0) return static_cast<uint16_t>(sign);
    const int exp = static_cast<int>(expRaw) - 127 + 15;
    if (exp >= 31) return static_cast<uint16_t>(sign | 0x7c00u);
    if (exp <= 0) return static_cast<uint16_t>(sign);
    return static_cast<uint16_t>(sign | (exp << 10) | ((x & 0x7fffffu) >> 13));
}

}  // namespace

// 6 x 64 x 64 RGBA16F environment probe: the single source of truth for backdrop
// and glass reflections. Baked from the shared light rig + card wall at ~1 Hz.
bool Renderer::CreateEnvProbe() {
    D3D11_TEXTURE2D_DESC td{};
    td.Width       = 64;
    td.Height      = 64;
    td.ArraySize   = 6;
    td.MipLevels   = 1;
    td.Format      = DXGI_FORMAT_R16G16B16A16_FLOAT;
    td.SampleDesc.Count = 1;
    td.Usage       = D3D11_USAGE_DEFAULT;
    td.BindFlags   = D3D11_BIND_SHADER_RESOURCE;
    td.MiscFlags   = D3D11_RESOURCE_MISC_TEXTURECUBE;
    HRESULT hr = device_->CreateTexture2D(&td, nullptr, &envCubeTex_);
    if (FAILED(hr)) { LogHr(L"CreateTexture2D(envCube)", hr); return false; }
    D3D11_SHADER_RESOURCE_VIEW_DESC svd{};
    svd.Format = td.Format;
    svd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE;
    svd.TextureCube.MipLevels = 1;
    hr = device_->CreateShaderResourceView(envCubeTex_.Get(), &svd, &envCubeSrv_);
    if (FAILED(hr)) { LogHr(L"CreateShaderResourceView(envCube)", hr); return false; }
    return true;
}

void Renderer::SetSceneLight(const SceneLightData& light) {
    memcpy(sceneLight_, light.data, sizeof(sceneLight_));
    D3D11_MAPPED_SUBRESOURCE m{};
    if (SUCCEEDED(context_->Map(sceneCb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        memcpy(m.pData, light.data, sizeof(sceneLight_));
        context_->Unmap(sceneCb_.Get(), 0);
    }
    const ULONGLONG now = GetTickCount64();
    if (lastProbeBake_ == 0 || now - lastProbeBake_ > 1000) {
        BakeEnvProbe();
        lastProbeBake_ = now;
    }
}

void Renderer::SetProbeCards(const float dirs[kMaxProbeCards][4], const float cols[kMaxProbeCards][4]) {
    // 调用方每帧都会提交同一份卡片墙数据；只有内容真的变了才请求重烘焙。
    // （此前无条件 lastProbeBake_ = 0，导致 "~1 Hz 烘焙" 变成每帧烘焙 64x64x6 + 每帧一条 [probe] 日志。）
    if (probeCardsValid_ &&
        memcmp(probeDirs_, dirs, sizeof(probeDirs_)) == 0 &&
        memcmp(probeCols_, cols, sizeof(probeCols_)) == 0) {
        return;
    }
    memcpy(probeDirs_, dirs, sizeof(probeDirs_));
    memcpy(probeCols_, cols, sizeof(probeCols_));
    probeCardsValid_ = true;
    lastProbeBake_ = 0;   // layout changed -> bake on the next SetSceneLight
}

void Renderer::BakeEnvProbe() {
    if (!envCubeTex_) return;
    // 环境探针只保留房间环境光 + 卡片墙的真实窗口色块；不再烘焙虚假的太阳/主光斑，
    // 避免对着空白背景时出现莫名其妙的亮斑。
    const float* skyTop = sceneLight_ + 8;
    const float* skyBot = sceneLight_ + 12;
    const float envStrength = sceneLight_[28];

    constexpr int N = 64;
    constexpr size_t facePx = static_cast<size_t>(N) * N;
    std::vector<uint16_t> pixels(facePx * 6 * 4, FloatToHalf(0.0f));

    for (int face = 0; face < 6; ++face) {
        for (int y = 0; y < N; ++y) {
            for (int x = 0; x < N; ++x) {
                const float u = (x + 0.5f) / N * 2.0f - 1.0f;
                const float v = (y + 0.5f) / N * 2.0f - 1.0f;
                float d[3];
                switch (face) {
                case 0: d[0] =  1.0f; d[1] = -v;    d[2] = -u;    break; // +X
                case 1: d[0] = -1.0f; d[1] = -v;    d[2] =  u;    break; // -X
                case 2: d[0] =  u;    d[1] =  1.0f; d[2] =  v;    break; // +Y
                case 3: d[0] =  u;    d[1] = -1.0f; d[2] = -v;    break; // -Y
                case 4: d[0] =  u;    d[1] = -v;    d[2] =  1.0f; break; // +Z
                default:d[0] = -u;    d[1] = -v;    d[2] = -1.0f; break; // -Z
                }
                const float inv = 1.0f / sqrtf(d[0]*d[0] + d[1]*d[1] + d[2]*d[2]);
                d[0] *= inv; d[1] *= inv; d[2] *= inv;

                // Room walls are dim (matches the reference dark studio); the shared
                // sky/key radiance is scaled here while card patches stay bright.
                const float kRoomScale = 0.10f;
                float rgb[3] = {
                    (skyTop[0] * skyTop[3] * (0.5f + 0.5f * d[1]) +
                     skyBot[0] * skyBot[3] * (0.5f - 0.5f * d[1])) * kRoomScale,
                    (skyTop[1] * skyTop[3] * (0.5f + 0.5f * d[1]) +
                     skyBot[1] * skyBot[3] * (0.5f - 0.5f * d[1])) * kRoomScale,
                    (skyTop[2] * skyTop[3] * (0.5f + 0.5f * d[1]) +
                     skyBot[2] * skyBot[3] * (0.5f - 0.5f * d[1])) * kRoomScale
                };
                // Card wall: bright direction patches from the actual open windows.
                for (int i = 0; i < kMaxProbeCards; ++i) {
                    if (probeCols_[i][3] < 0.5f) continue;
                    const float cd = d[0]*probeDirs_[i][0] + d[1]*probeDirs_[i][1] + d[2]*probeDirs_[i][2];
                    if (cd <= 0.55f) continue;
                    const float w = powf((cd - 0.55f) / 0.45f, 2.0f) * probeDirs_[i][3] * 0.65f;
                    for (int c = 0; c < 3; ++c) rgb[c] += probeCols_[i][c] * w;
                }
                for (int c = 0; c < 3; ++c) rgb[c] *= envStrength;

                uint16_t* o = &pixels[(face * facePx + static_cast<size_t>(y) * N + x) * 4];
                o[0] = FloatToHalf(rgb[0]);
                o[1] = FloatToHalf(rgb[1]);
                o[2] = FloatToHalf(rgb[2]);
                o[3] = FloatToHalf(1.0f);
            }
        }
    }
    // A cubemap is a 6-slice texture array: UpdateSubresource writes ONE subresource
    // per call (face index = D3D11CalcSubresource(0, face, 1) since MipLevels = 1).
    for (int face = 0; face < 6; ++face) {
        context_->UpdateSubresource(envCubeTex_.Get(), D3D11CalcSubresource(0, face, 1),
                                    nullptr, &pixels[face * facePx * 4],
                                    sizeof(uint16_t) * 4 * N, sizeof(uint16_t) * 4 * facePx);
    }
    Logf(L"[probe] env=%.2f skyTop=%.2f first=%.3f", envStrength, skyTop[3],
         skyTop[0] * skyTop[3] * 0.5f + skyBot[0] * skyBot[3] * 0.5f);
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
    envCubeSrv_.Reset();
    envCubeTex_.Reset();
    vb_.Reset();
    orbCb_.Reset();
    sceneCb_.Reset();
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

void Renderer::DrawRayCursor(float ndcX, float ndcY, float heightPx, bool confined) {
    if (!device_ || !context_ || !ps_) return;
    XMFLOAT4X4 ident;
    XMStoreFloat4x4(&ident, XMMatrixIdentity());
    UploadMatrix(ident);                                   // 顶点直接给 NDC
    context_->OMSetDepthStencilState(dsNone_.Get(), 0);    // 光标永远画在最上层
    context_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);

    // 经典箭头轮廓，热点(尖端)在 (0,0)，x 向右、y 向下，按像素高度缩放
    const float k = heightPx / 21.0f;
    static const float px[7] = {0.0f, 0.0f, 4.2f, 7.6f, 10.8f, 7.4f, 12.5f};
    static const float py[7] = {0.0f, 17.0f, 13.2f, 20.5f, 19.0f, 11.8f, 11.8f};
    const float fx = 1.0f / (static_cast<float>(width_) * 0.5f);
    const float fy = 1.0f / (static_cast<float>(height_) * 0.5f);
    auto point = [&](int i, float scale) -> XMFLOAT3 {
        return {ndcX + px[i] * k * scale * fx, ndcY - py[i] * k * scale * fy, 0.0f};
    };
    auto drawPoly = [&](float scale, const float rgba[4]) {
        const XMFLOAT3 a = point(0, scale);
        for (int i = 1; i + 1 < 7; ++i) {
            const XMFLOAT3 tri[4] = {a, point(i, scale), point(i + 1, scale), point(i + 1, scale)};
            DrawQuad(tri, nullptr, rgba);
        }
    };
    const float outline[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    const float fill[4] = {1.0f, confined ? 0.72f : 1.0f, confined ? 0.20f : 1.0f, 1.0f};
    drawPoly(1.28f, outline);   // 黑描边
    drawPoly(1.0f, fill);       // 白箭头（锁定窗口时变橙色提示）
}

void Renderer::DrawHudQuad(ID3D11ShaderResourceView* srv, const XMFLOAT3 corners[4], const float rgba[4]) {
    if (!device_ || !context_ || !ps_) return;
    XMFLOAT4X4 ident;
    XMStoreFloat4x4(&ident, XMMatrixIdentity());
    UploadMatrix(ident);                                   // 顶点直接是 NDC
    context_->OMSetDepthStencilState(dsNone_.Get(), 0);    // 永远最上层
    context_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
    context_->PSSetShader(ps_.Get(), nullptr, 0);
    DrawQuad(corners, srv, rgba);
    UploadMatrix(viewProj_);                               // 恢复相机矩阵给后续绘制
    context_->OMSetDepthStencilState(dsDepth_.Get(), 0);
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
    ID3D11Buffer* sceneCb = sceneCb_.Get();
    context_->PSSetConstantBuffers(2, 1, &sceneCb);
    ID3D11SamplerState* samps[2] = {sampler_.Get(), sampler_.Get()};
    context_->PSSetSamplers(0, 2, samps);
    ID3D11ShaderResourceView* envSrv[1] = {envCubeSrv_.Get()};
    context_->PSSetShaderResources(1, 1, envSrv);

    // 场景背景保持纯黑：只清屏，不再绘制房间环境光渐变；卡片/魔方/珠子继续用主着色器与场景光。
    context_->PSSetShader(ps_.Get(), nullptr, 0);
    context_->OMSetDepthStencilState(dsDepth_.Get(), 0);
}

void Renderer::SetDepthTest(bool on) {
    if (!context_) return;
    context_->OMSetDepthStencilState(on ? dsDepth_.Get() : dsNone_.Get(), 0);
}

void Renderer::DrawQuad(const XMFLOAT3 corners[4], ID3D11ShaderResourceView* srv, const float rgba[4],
                        const XMFLOAT3& normal) {
    static const float kU[4] = {0.0f, 1.0f, 1.0f, 0.0f};
    static const float kV[4] = {0.0f, 0.0f, 1.0f, 1.0f};
    static const int   kIdx[6] = {0, 1, 2, 0, 2, 3};
    const float nx = normal.x, ny = normal.y, nz = normal.z;

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context_->Map(vb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return;
    auto* verts = static_cast<Vertex*>(mapped.pData);
    for (int i = 0; i < 6; ++i) {
        const int c = kIdx[i];
        Vertex& v = verts[i];
        v.x = corners[c].x; v.y = corners[c].y; v.z = corners[c].z;
        v.u = kU[c]; v.v = kV[c];
        v.r = rgba[0]; v.g = rgba[1]; v.b = rgba[2]; v.a = rgba[3];
        v.nx = nx; v.ny = ny; v.nz = nz; v.pad = 0.0f;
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
                            float pulse, float animTime, bool halo) {
    const float params[20] = {
        rgba[0], rgba[1], rgba[2], 1.0f,
        0.0f, halo ? 1.0f : 0.0f, pulse, animTime,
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
        v.nx = 0.0f; v.ny = 0.0f; v.nz = 1.0f; v.pad = 0.0f;
    }
    context_->Unmap(vb_.Get(), 0);

    const UINT stride = sizeof(Vertex), offset = 0;
    ID3D11Buffer* vb = vb_.Get();
    context_->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
    context_->OMSetBlendState(blendAlpha_.Get(), nullptr, 0xFFFFFFFF);
    // Halo does not occlude; the glass body participates in depth so cards can occlude it (A2).
    context_->OMSetDepthStencilState(halo ? dsNone_.Get() : dsDepth_.Get(), 0);
    context_->PSSetShader(orbPs_.Get(), nullptr, 0);
    context_->Draw(6, 0);
    context_->PSSetShader(ps_.Get(), nullptr, 0);
    context_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
    context_->OMSetDepthStencilState(dsDepth_.Get(), 0);
}

bool Renderer::SelfCheckCardPipeline(const wchar_t* phase, int cardId, HWND cardHwnd, bool forceBackdrop) {
    if (!device_ || !context_ || !ps_) return false;
    constexpr int W = 16, H = 8;
    uint32_t src[W * H];
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) src[y * W + x] = (x < W / 2) ? 0xFFFF0000u : 0xFF00FF00u; // BGRA: 左红右绿
    }
    ID3D11ShaderResourceView* testSrv = CreateBgraSrv(src, W, H, W * 4);
    if (!testSrv) return false;
    bool pass = false;
    bool loggedFail = false;

    D3D11_TEXTURE2D_DESC rtd{};
    rtd.Width = W; rtd.Height = H; rtd.MipLevels = rtd.ArraySize = 1;
    rtd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    rtd.SampleDesc.Count = 1; rtd.Usage = D3D11_USAGE_DEFAULT;
    rtd.BindFlags = D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> rtTex;
    HRESULT hr = device_->CreateTexture2D(&rtd, nullptr, &rtTex);
    if (SUCCEEDED(hr)) {
        D3D11_TEXTURE2D_DESC sd = rtd;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.BindFlags = 0;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> stg;
        hr = device_->CreateTexture2D(&sd, nullptr, &stg);
        ComPtr<ID3D11RenderTargetView> rt;
        if (SUCCEEDED(hr)) hr = device_->CreateRenderTargetView(rtTex.Get(), nullptr, &rt);
        if (SUCCEEDED(hr)) {
            // 测试光：只保证 PSMain 输出足够亮；真实帧的光照立即恢复。
            SceneLightData tl{};
            float* d = tl.data;
            d[4] = d[5] = d[6] = 1.0f; d[7] = 0.0f;        // sun color + radius
            d[8] = d[9] = d[10] = 1.0f; d[11] = 1.0f;      // sky top
            d[12] = d[13] = d[14] = 1.0f; d[15] = 1.0f;    // sky bottom
            d[28] = 1.0f;                                  // ambient.x = envStrength
            D3D11_MAPPED_SUBRESOURCE sm{};
            if (SUCCEEDED(context_->Map(sceneCb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &sm))) {
                memcpy(sm.pData, tl.data, sizeof(tl.data));
                context_->Unmap(sceneCb_.Get(), 0);
            }

            ID3D11RenderTargetView* rtv = rt.Get();
            context_->OMSetRenderTargets(1, &rtv, nullptr);
            const float clear[4] = {0.0f, 0.0f, 0.0f, 1.0f};
            context_->ClearRenderTargetView(rt.Get(), clear);
            D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(W), static_cast<float>(H), 0.0f, 1.0f};
            context_->RSSetViewports(1, &vp);
            context_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
            context_->OMSetDepthStencilState(dsNone_.Get(), 0);
            context_->RSSetState(raster_.Get());
            context_->IASetInputLayout(layout_.Get());
            context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            ID3D11VertexShader* vs = vs_.Get();
            context_->VSSetShader(vs, nullptr, 0);
            ID3D11PixelShader* ps = forceBackdrop ? backdropPs_.Get() : ps_.Get();
            context_->PSSetShader(ps, nullptr, 0);
            ID3D11Buffer* cb = cb_.Get();
            context_->VSSetConstantBuffers(0, 1, &cb);
            ID3D11Buffer* sceneCb = sceneCb_.Get();
            context_->PSSetConstantBuffers(2, 1, &sceneCb);
            ID3D11SamplerState* samps[2] = {sampler_.Get(), sampler_.Get()};
            context_->PSSetSamplers(0, 2, samps);
            ID3D11ShaderResourceView* env[1] = {envCubeSrv_.Get()};
            context_->PSSetShaderResources(1, 1, env);
            XMFLOAT4X4 ident;
            XMStoreFloat4x4(&ident, XMMatrixIdentity());
            UploadMatrix(ident);

            const XMFLOAT3 quad[4] = {{-1.0f, 1.0f, 0.5f}, {1.0f, 1.0f, 0.5f},
                                      {1.0f, -1.0f, 0.5f}, {-1.0f, -1.0f, 0.5f}};
            const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
            DrawQuad(quad, testSrv, white, XMFLOAT3(0.0f, 1.0f, 0.0f));

            context_->CopyResource(stg.Get(), rtTex.Get());
            D3D11_MAPPED_SUBRESOURCE map{};
            hr = context_->Map(stg.Get(), 0, D3D11_MAP_READ, 0, &map);
            if (SUCCEEDED(hr)) {
                double leftR = 0, leftG = 0, rightR = 0, rightG = 0;
                double sum = 0, sum2 = 0; int n = 0;
                for (int y = 1; y < H - 1; ++y) {
                    const auto* row = static_cast<const uint8_t*>(map.pData) + y * map.RowPitch;
                    for (int x = 1; x < W - 1; ++x) {
                        const uint8_t B = row[x * 4 + 0], G = row[x * 4 + 1], R = row[x * 4 + 2];
                        sum += R + G + B; sum2 += double(R) * R + double(G) * G + double(B) * B; n += 3;
                        if (x < W / 2) { leftR += R; leftG += G; }
                        else { rightR += R; rightG += G; }
                    }
                }
                context_->Unmap(stg.Get(), 0);
                const double mean = n ? sum / n : 0.0;
                const double var = n ? (sum2 / n - mean * mean) : 0.0;
                const double leftRG = leftR - leftG;    // 红通道应明显高于绿
                const double rightGR = rightG - rightR; // 绿通道应明显高于红
                static unsigned long long sCheckSeq = 0;
                const unsigned long long seq = ++sCheckSeq;
                const bool ok = (leftRG > 40.0 * 36.0) && (rightGR > 40.0 * 36.0);
                pass = ok;
                if (ok) {
                    Logf(L"[selfcheck] CARD_OK{card_id=%d, hwnd=%p, phase=%ls, seq=%llu, got_mean=%.2f, got_var=%.2f, left_rg=%.1f, right_gr=%.1f}",
                         cardId, cardHwnd, phase, seq, mean, var, leftRG / 36.0, rightGR / 36.0);
                    if (hwnd_) SetWindowTextW(hwnd_, L"PaperSpace Shell");
                } else {
                    loggedFail = true;
                    Logf(L"[selfcheck] CARD_BLANK{card_id=%d, hwnd=%p, expected=red-left/green-right, got_mean=%.2f, got_var=%.2f, frame=%llu, phase=%ls, left_rg=%.1f, right_gr=%.1f}",
                         cardId, cardHwnd, mean, var, seq, phase, leftRG / 36.0, rightGR / 36.0);
                    if (hwnd_) SetWindowTextW(hwnd_, L"PaperSpace Shell - CARD_BLANK");
                }
            }
            // 还原主循环下一帧会重新设置的状态（BeginFrame/SetSceneLight 也会再设）
            D3D11_MAPPED_SUBRESOURCE rm{};
            if (SUCCEEDED(context_->Map(sceneCb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &rm))) {
                memcpy(rm.pData, sceneLight_, sizeof(sceneLight_));
                context_->Unmap(sceneCb_.Get(), 0);
            }
            ID3D11RenderTargetView* noneRtv = nullptr;
            context_->OMSetRenderTargets(1, &noneRtv, nullptr);
            ID3D11ShaderResourceView* noneSrv = nullptr;
            context_->PSSetShaderResources(0, 1, &noneSrv);
            context_->PSSetShader(ps_.Get(), nullptr, 0);
        }
    }
    if (!pass && !loggedFail) {
        Logf(L"[selfcheck] CARD_BLANK{card_id=%d, hwnd=%p, expected=red-left/green-right, got_mean=0.00, got_var=0.00, frame=0, phase=%ls, reason=readback_or_setup_failed, hr=0x%08X}",
             cardId, cardHwnd, phase, static_cast<unsigned>(hr));
        if (hwnd_) SetWindowTextW(hwnd_, L"PaperSpace Shell - CARD_BLANK");
    }
    testSrv->Release();
    return pass;
}

bool Renderer::CaptureBackBuffer(std::vector<uint8_t>& bgra, UINT& outW, UINT& outH) {
    if (!swapChain_ || !device_ || !context_) return false;
    ComPtr<ID3D11Texture2D> back;
    HRESULT hr = swapChain_->GetBuffer(0, IID_PPV_ARGS(&back));
    if (FAILED(hr) || !back) { LogHr(L"CaptureBackBuffer GetBuffer", hr); return false; }

    D3D11_TEXTURE2D_DESC d{};
    back->GetDesc(&d);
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
    hr = device_->CreateTexture2D(&sd, nullptr, &staging);
    if (FAILED(hr) || !staging) { LogHr(L"CaptureBackBuffer CreateTexture2D", hr); return false; }
    context_->CopyResource(staging.Get(), back.Get());

    D3D11_MAPPED_SUBRESOURCE mapped{};
    hr = context_->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr)) { LogHr(L"CaptureBackBuffer Map", hr); return false; }

    const size_t rowBytes = static_cast<size_t>(outW) * 4;
    bgra.resize(rowBytes * outH);
    for (UINT y = 0; y < outH; ++y) {
        std::memcpy(bgra.data() + static_cast<size_t>(y) * rowBytes,
                    static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch,
                    rowBytes);
    }
    context_->Unmap(staging.Get(), 0);
    return true;
}

void Renderer::EndFrame() {
    ID3D11ShaderResourceView* none[2] = {nullptr, nullptr};
    context_->PSSetShaderResources(0, 2, none);

    LARGE_INTEGER t0, t1, freq;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);
    const HRESULT hr = swapChain_->Present(1, 0);  // vsync
    QueryPerformanceCounter(&t1);
    const double presentMs =
        double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(freq.QuadPart);

    ++presentFrames_;
    presentAccumMs_ += presentMs;
    if (presentMs > presentMaxMs_) presentMaxMs_ = presentMs;

    static int failLogged = 0;
    if (FAILED(hr)) {
        if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
            // 设备真的没了：只报一次，并把原因（TDR/驱动升级/物理移除）记下来，供事后取证。
            if (!deviceLost_) {
                deviceLost_ = true;
                Logf(L"[perf] DEVICE_LOST present_hr=0x%08X removed_reason=0x%08X",
                     static_cast<unsigned>(hr),
                     device_ ? static_cast<unsigned>(device_->GetDeviceRemovedReason()) : 0u);
            }
        } else if (failLogged < 8) {
            ++failLogged;
            LogHr(L"Present", hr);
        }
    }

    // 每 3 s 一行：把"整帧卡 2 秒"拆成 present 段 vs 其余段，并暴露 vsync 长阻塞。
    const ULONGLONG nowMs = GetTickCount64();
    if (lastPerfLogMs_ == 0) lastPerfLogMs_ = nowMs;
    if (nowMs - lastPerfLogMs_ >= 3000) {
        const double avg = presentFrames_ ? presentAccumMs_ / double(presentFrames_) : 0.0;
        Logf(L"[perf] presents=%llu present_avg=%.1fms present_max=%.1fms window=%.1fs lost=%d",
             static_cast<unsigned long long>(presentFrames_), avg, presentMaxMs_,
             double(nowMs - lastPerfLogMs_) / 1000.0, deviceLost_ ? 1 : 0);
        lastPerfLogMs_ = nowMs;
        presentAccumMs_ = 0.0;
        presentMaxMs_ = 0.0;
        presentFrames_ = 0;
    }
}

}  // namespace ps