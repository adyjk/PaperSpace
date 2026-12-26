#pragma once

#include <windows.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <DirectXMath.h>

#include "common.h"

namespace ps {

// D3D11 设备 + flip-model swapchain + 卡片 quad 管线。
// 抓帧(CapturePool) 复用这里的 Device()，WGC 帧纹理零拷贝采样。
class Renderer {
public:
    bool Init(HWND hwnd, UINT width, UINT height);
    void Shutdown();

    // 每帧绘制前调用：上传 view*proj（行主序 4x4）
    void SetViewProj(const DirectX::XMMATRIX& viewProj);
    void BeginFrame(const float clearRgba[4]);
    // 画一张卡片。corners 顺序：左上、右上、右下、左下（世界坐标，单位米）。
    // srv 非空：采样该纹理并乘 rgba；srv 为空：纯色填充。
    void DrawQuad(const DirectX::XMFLOAT3 corners[4], ID3D11ShaderResourceView* srv, const float rgba[4]);
    // 宇宙玻璃珠（模型实体）：物理菲涅尔 / 环境柔光箱反射 / 球面折射 + 内部星河 + 呼吸光晕
    // corners 顺序同 DrawQuad：左上、右上、右下、左下；roll 为 3x3 滚动姿态（相机空间，行主序 3 个 float4）
    // 珠内星河由 roll 变换，光源/玻璃高光不随滚动变化
    // keyL / fillL 为世界空间光源方向在相机基 (right, up, towardCam) 下的分量
    void DrawGlassOrb(const DirectX::XMFLOAT3 corners[4], const float rgba[4], const DirectX::XMFLOAT4 roll[3],
                      float pulse, float animTime, bool halo, const float keyL[3], const float fillL[3]);
    // 屏幕中心十字准星（NDC 空间，必须在 EndFrame 前、最后调用；会改写 CB 为 identity）
    void DrawCrosshair(float halfLenPx, float thicknessPx);
    void EndFrame();

    ID3D11Device*        Device()  const { return device_.Get(); }
    ID3D11DeviceContext* Context() const { return context_.Get(); }
    UINT WidthPx()  const { return width_; }
    UINT HeightPx() const { return height_; }
    // 用 CPU 端 BGRA 像素（top-down，pitch = 每行字节数）建一张 immutable 纹理并返回 SRV（调用方 Release）
    ID3D11ShaderResourceView* CreateBgraSrv(const void* bgra, int w, int h, int pitch);

private:
    struct Vertex {
        float x, y, z;
        float u, v;
        float r, g, b, a;
    };
    bool CreatePipeline();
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
    ComPtr<ID3D11Buffer>           orbCb_;     // b1: tint + param + keyLight + fillLight + roll 3x3 (7 x float4)
    ComPtr<ID3D11Buffer>           vb_;        // 动态，每 quad 6 顶点
    ComPtr<ID3D11Texture2D>        whiteTex_;
    ComPtr<ID3D11ShaderResourceView> whiteSrv_;

    DirectX::XMFLOAT4X4 viewProj_{};   // 缓存，供 BeginFrame 画完环境背景后恢复
    UINT width_  = 0;
    UINT height_ = 0;
};

}  // namespace ps