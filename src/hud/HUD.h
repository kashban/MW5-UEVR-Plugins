#pragma once

#include <PluginExtension.h>
#include <MW5.h>
#include <atomic>
#include <mutex>
#include "WidgetRenderData.h"

class Renderer;

class HUD final : public PluginExtension {
public:
    static inline HUD* Instance;

    HUD();
    virtual ~HUD() override;

private:
    Renderer*                           Renderer          = nullptr;
    API::UObject*                       Pawn              = nullptr;
    FPrimitiveComponentId               TargetBoxId       = {};
    float*                              CurrentZoomLevel  = nullptr;
    float*                              Brightness        = nullptr;
    float                               CurrentBrightness = 1.0f;
    HUDWidgetRenderData                 HUDWidgets[4]{};
    std::vector<MarkerWidgetRenderData> MarkerWidgets[3]{};
    float                               ZoomLevel[3]{};
    bool                                InMech[3]{};
    bool                                CurrentlyInMech      = false;

    API::UObject* MechView   = nullptr;
    API::UObject* HUDManager = nullptr;

    // Shared between the game thread and the render thread
    std::mutex SharedMutex;
    vec3       AimOrigin{};
    vec3       AimDirection{};
    uint64_t   AimTime = 0;
    vec3       LeadPosition{};
    uint64_t   LeadTime = 0;
    mat4       ZoomView{};
    mat4       ZoomProjection{};
    uint64_t   ZoomViewTime = 0;

    // Render thread only, keeps both eyes on the same position
    bool LatchedLeadVisible = false;
    vec3 LatchedLeadPosition{};

    // Game thread only
    API::UObject* LastLookActor     = nullptr;
    vec4          OriginalColors[3] = {vec4(1.0f), vec4(1.0f), vec4(1.0f)};
    bool          CrosshairIsRed    = false;
    uint64_t      LastAimLogTime    = 0;
    uint32_t      LookUpdateCount   = 0;
    bool          LeadMarkerLogged  = false;

    static inline BP_FUNC ProjectWorldToScreen_Original = nullptr;

    using UpdateLookAtActorFn = void(__fastcall *)(API::UObject* mechView, bool force);
    static inline FunctionHook<UpdateLookAtActorFn> UpdateLookAtActor{"UMechViewComponent::UpdateLookAtActor"};

    static void  MechViewComponent_UpdateLookAtActor(API::UObject* mechView, bool force);
    static void* OnProjectWorldToScreen(API::UObject* context, FFrame* frame, void* result);

    void                 OnLookActorUpdated(float aimAngle, bool redirected);
    int32_t              GetAttitudeToPlayer(API::UObject* actor) const;
    void                 SetCrosshairHostile(bool hostile);
    LeadMarkerRenderData GetLeadMarker(const FSceneView* view, bool firstEye);

    void Reset();

    virtual void OnInitialize() override;

    bool OnNewPawn(API::UObject* activePawn);

    bool TryGetWidget3DRenderData(const char* name, WidgetType type, API::UObject* component, bool logFailures = true);

    static int32_t SCanvas_OnPaint(SCanvas* self,
                                   void*    args,
                                   void*    allottedGeometry,
                                   void*    myCullingRect,
                                   void*    outDrawElements,
                                   int32_t  layerId,
                                   void*    inWidgetStyle,
                                   bool     bParentEnabled);

    static void FRendererModule_BeginRenderingViewFamily(FRendererModule* self, FCanvas* canvas, FSceneViewFamily* viewFamily);

    static void FWidget3DSceneProxy_GetDynamicMeshElements(FWidget3DSceneProxy*             self,
                                                           const TArray<const FSceneView*>& views,
                                                           const FSceneViewFamily&          viewFamily,
                                                           uint32_t                         visibilityMap,
                                                           void*                            collector);

    static bool FWidget3DSceneProxy_CanBeOccluded(FWidget3DSceneProxy* self);

    static void ProcessHUDWidget(const FWidget3DSceneProxy* proxy, const TArray<const FSceneView*>& views, uint32_t frameIndex, HUDWidgetRenderData* widget);

    static void ProcessMarkerWidget(FWidget3DSceneProxy*                 proxy,
                                    const TArray<const FSceneView*>&     views,
                                    bool                           isZoomCamera,
                                    float                                zoomLevel,
                                    FPrimitiveComponentId                targetBoxId,
                                    std::vector<MarkerWidgetRenderData>& markers);

    static mat4 GetModelMatrix(const mat4& localToWorld, int32_t sizeX, int32_t sizeY, float zoomScale);

    bool ValidateMech();

    static void PostProcessMotionBlur_AddMotionBlurVelocityPass(FRDGBuilder*                graphBuilder,
                                                                const FViewInfo&            view,
                                                                const FMotionBlurViewports& viewports,
                                                                FRDGTexture*                colorTexture,
                                                                FRDGTexture*                depthTexture,
                                                                FRDGTexture*                velocityTexture,
                                                                FRDGTexture**               velocityFlatTextureOutput,
                                                                FRDGTexture**               velocityTileTextureOutput);

    static void FMotionBlurFilterPS_TRDGLambdaPass_ExecuteImpl(FMotionBlurFilterPS::TRDGLambdaPass* self, FRHICommandList* rhiCmdList);
};
