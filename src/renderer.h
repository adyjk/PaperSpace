#pragma once

#include <windows.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <DirectXMath.h>

#include <wrl/client.h>
#include <cstdint>
#include <vector>

#include "common.h"

namespace ps {

// D3D11 设备 + flip-model swapchain + 卡片 quad 管线。
// 抓帧(CapturePool) 复用这里的 Device()，WGC 帧纹理零拷贝采样。
class Renderer {
public:
    bool Init(HWND hwnd, UINT width, UINT height);
    void Shutdown();

    // 每帧统一场景光（32 float = 8 x float4，见 renderer.cpp SceneLight cbuffer）
    // 背景、卡片、魔方、珠子共用这一套光源与环境强度；同时驱动环境探针脏刷新。
    struct SceneLightData {
        float data[32];
    };
    void SetSceneLight(const SceneLightData& light);
    // 提交卡片墙的探针信息（世界方向 xyz + 平均色 rgb），供环境探针烘焙：
    // dirs[i] = (方向 xyz, 半径权重 w)，cols[i] = (rgb, 有效标记 0/1)
    static constexpr int kMaxProbeCards = 8;
    void SetProbeCards(const float dirs[kMaxProbeCards][4], const float cols[kMaxProbeCards][4]);

    // 每帧绘制前调用：上传 view*proj（行主序 4x4）
    void SetViewProj(const DirectX::XMMATRIX& viewProj);
    void BeginFrame(const float clearRgba[4]);
    // 弹层小卡永远画在最上层：绘制前关闭深度测试，画完恢复，保证“看得见 = 点得中”。
    void SetDepthTest(bool on);
    // 画一张卡片。corners 顺序：左上、右上、右下、左下（世界坐标，单位米）。
    // srv 非空：采样该纹理并乘 rgba；srv 为空：纯色填充。normal 为世界空间法线（用于统一光照）。
    void DrawQuad(const DirectX::XMFLOAT3 corners[4], ID3D11ShaderResourceView* srv, const float rgba[4],
                  const DirectX::XMFLOAT3& normal = DirectX::XMFLOAT3(0.0f, 0.0f, 1.0f));
    // 宇宙玻璃珠（模型实体）：物理菲涅尔 / 环境柔光箱反射 / 球面折射 + 内部星河 + 呼吸光晕
    // corners 顺序同 DrawQuad：左上、右上、右下、左下；roll 为 3x3 滚动姿态（相机空间，行主序 3 个 float4）
    // 珠内星河由 roll 变换，环境反射不随滚动变化
    void DrawGlassOrb(const DirectX::XMFLOAT3 corners[4], const float rgba[4], const DirectX::XMFLOAT4 roll[3],
                      float pulse, float animTime, bool halo);
    // 屏幕中心十字准星（NDC 空间，必须在 EndFrame 前、最后调用；会改写 CB 为 identity）
    void DrawCrosshair(float halfLenPx, float thicknessPx);
    // 射线模式卡片内虚拟光标箭头：尖端锚在 NDC (ndcX, ndcY)，heightPx 为物理像素高度，永远画在最上层
    void DrawRayCursor(float ndcX, float ndcY, float heightPx, bool confined = false);
    void EndFrame();
    // 截取当前帧 backbuffer（必须在 Present 之前调用），输出 top-down BGRA 紧密行。
    bool CaptureBackBuffer(std::vector<uint8_t>& bgra, UINT& outW, UINT& outH);

    ID3D11Device*        Device()  const { return device_.Get(); }
    ID3D11DeviceContext* Context() const { return context_.Get(); }
    UINT WidthPx()  const { return width_; }
    UINT HeightPx() const { return height_; }
    // Present 返回 DEVICE_REMOVED/DEVICE_RESET 后置位；调用方可据此退出或重建（当前只打日志不阻塞）。
    bool DeviceLost() const { return deviceLost_; }
    // 用 CPU 端 BGRA 像素（top-down，pitch = 每行字节数）建一张 immutable 纹理并返回 SRV（调用方 Release）
    ID3D11ShaderResourceView* CreateBgraSrv(const void* bgra, int w, int h, int pitch);

    // 选4 壳底部常驻提示：NDC 叠层 quad（不受相机矩阵/深度/灯光影响，永远贴在最上层）。
    void DrawHudQuad(ID3D11ShaderResourceView* srv, const DirectX::XMFLOAT3 corners[4], const float rgba[4]);

    // 自检 A（ps-stability-2-selfcheck）：左红右绿的已知测试纹理走同一条 VSMain/PSMain/DrawQuad
    // 离屏渲染并回读。PSBackdrop 错绑/画成灰板时左红右绿判据必失败。
    // 返回 true=PASS；false=CARD_BLANK（同时写 [selfcheck] 日志）。
    bool SelfCheckCardPipeline(const wchar_t* phase, int cardId, HWND hwnd, bool forceBackdrop = false);

private:
    struct Vertex {
        float x, y, z;
        float u, v;
        float r, g, b, a;
        float nx, ny, nz, pad;   // 世界空间法线，供统一光照
    };
    bool CreatePipeline();
    bool CreateEnvProbe();
    void BakeEnvProbe();
    void UploadMatrix(const DirectX::XMFLOAT4X4& m);

    ComPtr<ID3D11Device>           device_;
    ComPtr<ID3D11DeviceContext>    context_;
    ComPtr<IDXGISwapChain1>        swapChain_;
    ComPtr<ID3D11RenderTargetView> rtv_;
    ComPtr<ID3D11Texture2D>        depthTex_;
    ComPtr<ID3D11DepthStencilView> dsv_;
    ComPtr<ID3D11DepthStencilState> dsDepth_;   // LESS_EQUAL + 写深度（卡片/魔方）
    ComPtr<ID3D11DepthStencilState> dsNone_;    // 关闭深度（准星）

    ComPtr<ID3D11VertexShader>     vs_;
    ComPtr<ID3D11PixelShader>      ps_;
    ComPtr<ID3D11PixelShader>      orbPs_;     // 玻璃珠专用像素着色器
    ComPtr<ID3D11PixelShader>      backdropPs_;// 场景环境光背景
    ComPtr<ID3D11InputLayout>      layout_;
    ComPtr<ID3D11SamplerState>     sampler_;
    ComPtr<ID3D11RasterizerState>  raster_;
    ComPtr<ID3D11BlendState>       blendAlpha_;
    ComPtr<ID3D11Buffer>           cb_;        // b0: row_major float4x4 viewProj
    ComPtr<ID3D11Buffer>           orbCb_;     // b1: tint + param + roll 3x3 (5 x float4)
    ComPtr<ID3D11Buffer>           sceneCb_;   // b2: 128B 统一场景光
    ComPtr<ID3D11Buffer>           vb_;        // 动态，每 quad 6 顶点
    ComPtr<ID3D11Texture2D>        whiteTex_;
    ComPtr<ID3D11ShaderResourceView> whiteSrv_;
    ComPtr<ID3D11Texture2D>        envCubeTex_;  // 6x64x64 RGBA16F 环境探针
    ComPtr<ID3D11ShaderResourceView> envCubeSrv_;

    DirectX::XMFLOAT4X4 viewProj_{};   // 缓存，供 BeginFrame 画完环境背景后恢复
    HWND hwnd_ = nullptr;              // 壳窗口（仅供自检失败时改标题提示）
    float sceneLight_[32]{};           // 统一场景光缓存
    float probeDirs_[kMaxProbeCards][4]{};
    float probeCols_[kMaxProbeCards][4]{};
    bool  probeCardsValid_ = false;    // 首次提交之前不比较（全 0 探针也要烘焙一次）
    ULONGLONG lastProbeBake_ = 0;
    // Present 计时（每 3 s 一行 [perf]）：定位"整帧卡 2 秒"到底卡在呈现还是在渲染。
    double    presentAccumMs_ = 0.0;
    double    presentMaxMs_ = 0.0;
    uint64_t  presentFrames_ = 0;
    ULONGLONG lastPerfLogMs_ = 0;
    bool      deviceLost_ = false;
    UINT width_  = 0;
    UINT height_ = 0;
};

}  // namespace ps