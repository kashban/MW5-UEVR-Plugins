#pragma once
#include <d3d11.h>
#include <MW5.h>
#include <wrl/client.h>
using Microsoft::WRL::ComPtr;

enum class WidgetType : uint8_t {
    TorsoCrosshair,
    ArmsCrosshair,
    ArmsTargetCrosshair,
    HeadCrosshair,
    Count
};

struct HUDWidgetRenderData {
    FPrimitiveComponentId            ComponentId{};
    ComPtr<ID3D11Texture2D>          Texture;
    ComPtr<ID3D11ShaderResourceView> SRV;
    int32_t                          RenderTargetSizeX = 0;
    int32_t                          RenderTargetSizeY = 0;
    mat4                             MVPs[3][2]{};
    bool                             RequestDraw[3][2]{};
    WidgetType                       Type;
};

// World-space marker drawn by the renderer itself, there is no widget texture behind it
struct LeadMarkerRenderData {
    bool Visible = false;
    vec3 WorldPosition{};
    mat4 View{}; // World to view space
    mat4 Projection{};
    mat4 ZoomView{};
    mat4 ZoomProjection{};
    bool HasZoomView = false;
};

struct MarkerWidgetRenderData {
    FPrimitiveComponentId            ComponentId{};
    ComPtr<ID3D11Texture2D>          Texture;
    ComPtr<ID3D11ShaderResourceView> SRV;
    int32_t                          RenderTargetSizeX = 0;
    int32_t                          RenderTargetSizeY = 0;
    mat4                             MVPs[2]{};
};
