#include "HUD.h"
#include "Renderer.h"
#include "Offsets.h"
#include <RE.h>
#include <glm/gtx/quaternion.hpp>

// Data older than this is treated as gone
static constexpr uint64_t STALE_MS = 200;

HUD::HUD() {
    Instance                  = this;
    PluginExtension::Instance = this;
    Name                      = "HUD";
    Version                   = "2.1.0";
    VersionInt                = 210;
    VersionCheckFnName        = L"OnFetchHUDPluginData";
    VersionPropertyName       = L"HUDVersion";
    Renderer                  = new ::Renderer();
}

HUD::~HUD() {
    FWidget3DSceneProxy::GetDynamicMeshElements.Uninstall();
    FWidget3DSceneProxy::CanBeOccluded.Uninstall();
    FMotionBlurFilterPS::TRDGLambdaPass::ExecuteImpl.Uninstall();
    PostProcessMotionBlur::AddMotionBlurVelocityPass.Uninstall();
    FRendererModule::BeginRenderingViewFamily.Uninstall();
    SCanvas::OnPaint.Uninstall();
    if (UpdateLookAtActor.Installed)
        UpdateLookAtActor.Uninstall();
}

void HUD::OnInitialize() {
    Offsets::FindAll();
    PostProcessMotionBlur::AddMotionBlurVelocityPass.DetourOffset(Offsets::AddMotionBlurVelocityPass_Offset, &PostProcessMotionBlur_AddMotionBlurVelocityPass);
    FMotionBlurFilterPS::TRDGLambdaPass::ExecuteImpl.DetourOffset(Offsets::ExecuteImpl_Offset, &FMotionBlurFilterPS_TRDGLambdaPass_ExecuteImpl);
    FRendererModule::BeginRenderingViewFamily.DetourOffset(Offsets::FRendererModule_BeginRenderingViewFamily_Offset, &FRendererModule_BeginRenderingViewFamily);
    SCanvas::OnPaint.DetourOffset(Offsets::SCanvas_OnPaint_Offset, &SCanvas_OnPaint);

    if (Offsets::UpdateLookAtActor_Offset)
        UpdateLookAtActor.DetourOffset(Offsets::UpdateLookAtActor_Offset, &MechViewComponent_UpdateLookAtActor);

    if (const auto gameplayStatics = API::get()->find_uobject<API::UClass>(L"Class /Script/Engine.GameplayStatics"))
        AddEventHook(gameplayStatics, L"ProjectWorldToScreen", &OnProjectWorldToScreen, &ProjectWorldToScreen_Original);
    else
        LogError("Failed to find GameplayStatics class, lead marker stays in 2D");
}

// The game looks for the actor the player is aiming at along its camera component. In VR that is not where the torso crosshair is seen,
// so point the camera transform along the line from the player's eyes through the crosshair for the duration of the trace.
void HUD::MechViewComponent_UpdateLookAtActor(API::UObject* mechView, const bool force) {
    auto* self = Instance;
    if (!self->CurrentlyInMech || !mechView || mechView != self->MechView) {
        UpdateLookAtActor.OriginalFn(mechView, force);
        return;
    }

    vec3 origin, direction;
    bool valid;
    {
        std::scoped_lock lock(self->SharedMutex);
        origin    = self->AimOrigin;
        direction = self->AimDirection;
        valid     = self->AimTime != 0 && GetTickCount64() - self->AimTime < STALE_MS;
    }

    // Same component the native function reads its transform from
    auto* camera = *(USceneComponent**)((uintptr_t)mechView + 0x208);
    float angle  = 0.0f;

    if (valid && camera) {
        auto&      transform   = camera->ComponentToWorld;
        const quat rotation    = transform.Rotation;
        const vec3 translation = transform.Translation;
        angle                  = degrees(acos(clamp(dot(normalize(rotation * vec3(1, 0, 0)), direction), -1.0f, 1.0f)));

        transform.Rotation    = glm::rotation(vec3(1, 0, 0), direction);
        transform.Translation = origin;
        UpdateLookAtActor.OriginalFn(mechView, force);
        transform.Rotation    = rotation;
        transform.Translation = translation;
    } else {
        UpdateLookAtActor.OriginalFn(mechView, force);
    }

    self->OnLookActorUpdated(angle, valid && camera);
}

void HUD::OnLookActorUpdated(const float aimAngle, const bool redirected) {
    LookUpdateCount++;

    const auto actorPtr = MechView->get_property_data<API::UObject*>(L"CurrentLookAtActor");
    if (!actorPtr)
        return;

    const auto actor   = *actorPtr;
    const bool changed = actor != LastLookActor;
    const auto now     = GetTickCount64();

    if (changed) {
        LastLookActor      = actor;
        const int attitude = actor ? GetAttitudeToPlayer(actor) : -1;
        // Buildings and props of the enemy faction are hostile as well, only react to mechs, vehicles and turrets
        static const auto pawnClass = API::get()->find_uobject<API::UClass>(L"Class /Script/Engine.Pawn");
        const bool        isPawn    = actor && pawnClass && actor->is_a(pawnClass);
        SetCrosshairHostile(attitude == 2 && isPawn);
        LogInfo("Look actor: %s, attitude %d (0 friendly, 1 neutral, 2 hostile), pawn %d, camera/crosshair angle %.2f, redirected %d",
                actor ? WideToNarrow(actor->get_fname()->to_string().c_str()).c_str() : "none", attitude, (int)isPawn, aimAngle, (int)redirected);
    }

    if (now - LastAimLogTime > 15000) {
        LogInfo("Look check: %u updates, camera/crosshair angle %.2f, redirected %d", LookUpdateCount, aimAngle, (int)redirected);
        LastAimLogTime  = now;
        LookUpdateCount = 0;
    }
}

int32_t HUD::GetAttitudeToPlayer(API::UObject* actor) const {
    static const auto utils = API::get()->find_uobject<API::UClass>(L"Class /Script/MechWarrior.MWBlueprintUtils");
    static const auto fn    = utils ? utils->find_function(L"GetAttitudeToPlayer") : nullptr;
    if (!fn)
        return -1;

    struct {
        API::UObject* WorldContext;
        API::UObject* Actor;
        uint8_t       ReturnValue;
        uint8_t       Pad[15];
    } params{Pawn, actor, 1, {}};

    utils->get_class_default_object()->process_event(fn, &params);
    return params.ReturnValue;
}

// The crosshair the player sees consists of three widgets: the short diagonal lines (torso), the circle with the scale (arms target) and the
// center dot (arms). Color all of them, the diagonal lines alone are hardly noticeable.
void HUD::SetCrosshairHostile(const bool hostile) {
    if (hostile == CrosshairIsRed || !HUDManager)
        return;

    static constexpr const wchar_t* images[3][2] = {{L"VR_TorsoCrosshair_Widget", L"TorsoCrossHair"},
                                                    {L"VR_ArmsTargetCrosshair_Widget", L"ArmsTargetCrosshair"},
                                                    {L"VR_ArmsCrosshair_Widget", L"ArmsCrosshair"}};

    // The overlay shader multiplies the color, a full red would be tone mapped to pink
    const vec4 red = vec4(0.35f, 0.0f, 0.0f, 1.0f);

    for (int i = 0; i < 3; i++) {
        const auto widget = HUDManager->get_property_data<API::UObject*>(images[i][0]);
        if (!widget || !*widget)
            continue;
        const auto image = (*widget)->get_property_data<API::UObject*>(images[i][1]);
        if (!image || !*image)
            continue;
        const auto color = (*image)->get_property_data<vec4>(L"ColorAndOpacity");
        if (!color)
            continue;

        vec4 newColor;
        if (hostile) {
            if (*color != red)
                OriginalColors[i] = *color;
            newColor = red;
        } else {
            // The HUD theme may have been applied in the meantime, keep its color then
            newColor = *color == red ? OriginalColors[i] : *color;
        }

        (*image)->call_function(L"SetColorAndOpacity", &newColor);
    }

    CrosshairIsRed = hostile;
}

// YetAnotherMechlab's targeting computer (NAV_TC_Actor) projects the lead position to a flat screen widget, which has the wrong depth in VR.
// Take the world position it passes in, draw it ourselves at the correct depth and hide the flat widget.
void* HUD::OnProjectWorldToScreen(API::UObject* context, FFrame* frame, void* const result) {
    const uint8_t* code = frame->Code;
    void*          ret  = ProjectWorldToScreen_Original(context, frame, result);

    auto* self = Instance;
    if (!self->CurrentlyInMech || !self->Pawn || !frame->Node || !frame->Object || !frame->Locals || !code)
        return ret;

    // Parameters are (local variable PlayerController, local variable WorldPosition, ...), each is a zero opcode followed by the property
    if (code[0] != 0 || code[9] != 0)
        return ret;

    if (wcscmp(frame->Node->get_fname()->to_string().c_str(), L"ExecuteUbergraph_NAV_TC_Actor") != 0)
        return ret;

    const auto mech = frame->Object->get_property_data<API::UObject*>(L"Mechreff");
    if (!mech || *mech != self->Pawn)
        return ret;

    const auto property = *(API::FProperty* const*)(code + 10);
    const vec3 position = *(const vec3*)(frame->Locals + property->get_offset());
    {
        std::scoped_lock lock(self->SharedMutex);
        self->LeadPosition = position;
        self->LeadTime     = GetTickCount64();
    }

    if (!self->LeadMarkerLogged) {
        self->LeadMarkerLogged = true;
        self->LogInfo("Lead marker: world position %.0f %.0f %.0f", position.x, position.y, position.z);
    }

    // Only hide the flat one once ours has been drawn
    if (self->Renderer->LeadMarkerDrawn) {
        const auto widget = frame->Object->get_property_data<API::UObject*>(L"shootme");
        if (widget && *widget) {
            const auto visibility = (*widget)->get_property_data<uint8_t>(L"Visibility");
            if (visibility && *visibility != 2) {
                uint8_t params[16] = {2}; // ESlateVisibility::Hidden
                (*widget)->call_function(L"SetVisibility", params);
                self->LogInfo("Lead marker: flat widget hidden");
            }
        }
    }

    return ret;
}

LeadMarkerRenderData HUD::GetLeadMarker(const FSceneView* view, const bool firstEye) {
    LeadMarkerRenderData data;
    std::scoped_lock     lock(SharedMutex);
    const auto           now = GetTickCount64();

    if (firstEye) {
        LatchedLeadVisible  = LeadTime != 0 && now - LeadTime < STALE_MS;
        LatchedLeadPosition = LeadPosition;
    }

    const auto& matrices = view->ViewMatrices;
    data.Visible         = LatchedLeadVisible;
    data.WorldPosition   = LatchedLeadPosition;
    data.View            = matrices.TranslatedViewMatrix * translate(mat4(1), matrices.PreViewTranslation);
    data.Projection      = matrices.ProjectionNoAAMatrix;
    data.HasZoomView     = ZoomViewTime != 0 && now - ZoomViewTime < STALE_MS;
    data.ZoomView        = ZoomView;
    data.ZoomProjection  = ZoomProjection;
    return data;
}

int32_t HUD::SCanvas_OnPaint(SCanvas* self,
                             void*    args,
                             void*    allottedGeometry,
                             void*    myCullingRect,
                             void*    outDrawElements,
                             int32_t  layerId,
                             void*    inWidgetStyle,
                             bool     bParentEnabled) {
    if (Instance->CurrentlyInMech)
        return layerId;

    // If we are outside the mech we will want these markers, esp for the star map view
    return SCanvas::OnPaint.OriginalFn(self, args, allottedGeometry, myCullingRect, outDrawElements, layerId, inWidgetStyle, bParentEnabled);
}

void HUD::FRendererModule_BeginRenderingViewFamily(FRendererModule* self, FCanvas* canvas, FSceneViewFamily* viewFamily) {
    FRendererModule::BeginRenderingViewFamily.OriginalFn(self, canvas, viewFamily);

    const uint32_t frameIndex = viewFamily->FrameNumber % 3;

    // This is on the game thread, read the current values for this frame here to avoid threading issues from reading on the render thread
    Instance->CurrentlyInMech       = Instance->ValidateMech();
    Instance->InMech[frameIndex]    = Instance->CurrentlyInMech;
    Instance->ZoomLevel[frameIndex] = Instance->CurrentlyInMech && Instance->CurrentZoomLevel ? *Instance->CurrentZoomLevel : 1.0f;
    Instance->CurrentBrightness     = Instance->CurrentlyInMech && Instance->Brightness ? *Instance->Brightness : 1.0f;
}

void HUD::Reset() {
    CurrentlyInMech   = false;
    Pawn              = nullptr;
    TargetBoxId       = {};
    Brightness        = nullptr;
    CurrentZoomLevel  = nullptr;
    CurrentBrightness = 1.0f;
    MechView          = nullptr;
    HUDManager        = nullptr;
    LastLookActor     = nullptr;
    CrosshairIsRed    = false;
    LeadMarkerLogged  = false;
    {
        std::scoped_lock lock(SharedMutex);
        AimTime      = 0;
        LeadTime     = 0;
        ZoomViewTime = 0;
    }

    for (auto& w : HUDWidgets) {
        w.ComponentId       = FPrimitiveComponentId{};
        w.Texture           = nullptr;
        w.SRV               = nullptr;
        w.RenderTargetSizeX = 0;
        w.RenderTargetSizeY = 0;
        std::memset(w.MVPs, 0, sizeof(w.MVPs));
        std::memset(w.RequestDraw, 0, sizeof(w.RequestDraw));
    }

    for (auto& vec : MarkerWidgets) {
        vec.clear();
    }

    for (auto& z : ZoomLevel) {
        z = 1.0f;
    }

    for (auto& im : InMech) {
        im = false;
    }
}

bool HUD::OnNewPawn(API::UObject* activePawn) {
    if (Pawn)
        Reset();

    Pawn = activePawn;
    if (!activePawn)
        return false;

    API::UObject* mechView,* mechMesh = nullptr;

    bool success = TryGetProperty(Pawn, L"MechViewComponent", mechView) &&
                   TryGetProperty(Pawn, L"MechMeshComponent", mechMesh);

    if (!success) {
        LogInfo("Failed to get Mech references - probably not in a Mech");
        return false;
    }

    API::UObject* cockpit,* mechCockpit,* torsoCrosshair,* armsCrosshair,* armsTargetCrosshair,* headCrosshair,* targetBox,* hudManager = nullptr;

    success = TryGetProperty(mechMesh, L"FirstPersonCockpitComponent", cockpit) &&
              TryGetProperty(cockpit, L"ChildActor", mechCockpit) &&
              TryGetProperty(mechCockpit, L"VR_TorsoCrosshair", torsoCrosshair) &&
              TryGetProperty(mechCockpit, L"VR_ArmsCrosshair", armsCrosshair) &&
              TryGetProperty(mechCockpit, L"VR_ArmsTargetCrosshair", armsTargetCrosshair) &&
              TryGetProperty(mechCockpit, L"VR_HeadCrosshair", headCrosshair) &&
              TryGetProperty(mechCockpit, L"VR_TargetBox", targetBox) &&
              TryGetProperty(mechCockpit, L"VR_HUDManager", hudManager) &&
              TryGetPropertyStruct(hudManager, L"Brightness", Brightness) &&
              TryGetPropertyStruct(hudManager, L"ZoomLevel", CurrentZoomLevel);

    if (!success) {
        LogInfo("Failed to get Mech HUD references, retrying next frame...");
        Pawn = nullptr;
        Reset();
        return false;
    }

    success = TryGetWidget3DRenderData("VR_TorsoCrosshair", WidgetType::TorsoCrosshair, torsoCrosshair) &&
              TryGetWidget3DRenderData("VR_ArmsCrosshair", WidgetType::ArmsCrosshair, armsCrosshair) &&
              TryGetWidget3DRenderData("VR_ArmsTargetCrosshair", WidgetType::ArmsTargetCrosshair, armsTargetCrosshair) &&
              TryGetWidget3DRenderData("VR_HeadCrosshair", WidgetType::HeadCrosshair, headCrosshair);

    if (!success) {
        LogInfo("Failed to get Mech HUD data, retrying next frame...");
        Pawn = nullptr;
        Reset();
        return false;
    }

    TargetBoxId = ((UPrimitiveComponent*)targetBox)->ComponentId;
    MechView    = mechView;
    HUDManager  = hudManager;

    LogInfo("Mech HUD references acquired");
    return true;
}

bool HUD::TryGetWidget3DRenderData(const char* name, WidgetType type, API::UObject* component, const bool logFailures) {
    auto widget = &HUDWidgets[(int)type];

    widget->Type                   = type;
    const auto* primitiveComponent = (UPrimitiveComponent*)component;
    widget->ComponentId            = primitiveComponent->ComponentId;

    if (!FWidget3DSceneProxy::GetDynamicMeshElements.Installed) {
        auto* proxy = (FWidget3DSceneProxy*)primitiveComponent->SceneProxy;
        if (!proxy) {
            if (logFailures)
                LogError("Failed to get %s Widget3DSceneProxy, retrying next frame...", name);
            return false;
        }
        // Using the first Widget3DSceneProxy we find to detour the GetDynamicMeshElements vfunc globally
        FWidget3DSceneProxy::GetDynamicMeshElements.DetourFromInstance(proxy, &FWidget3DSceneProxy_GetDynamicMeshElements);
        // Also detour CanBeOccluded to always return false to avoid hud markers disappearing when occluded
        FWidget3DSceneProxy::CanBeOccluded.DetourFromInstance(proxy, &FWidget3DSceneProxy_CanBeOccluded);
    }

    return true;
}

// This is called when the Widget3DSceneProxy is asked to render
// We use it to capture the MVP matrices of the widgets and flag them for rendering in our injected post-process pass
// The original function is not called or the widgets will be drawn twice - once normally and once in post-processing
void HUD::FWidget3DSceneProxy_GetDynamicMeshElements(FWidget3DSceneProxy*             self,
                                                     const TArray<const FSceneView*>& views,
                                                     const FSceneViewFamily&          viewFamily,
                                                     uint32_t                         visibilityMap,
                                                     void*                            collector) {
    if (!self || views.Count == 0)
        return;

    // Using frameIndex to implement a simple ring buffer to avoid GPU/CPU sync issues
    // Sometimes this can be called multiple times before the post process pass runs so the FrameNumber modulo keeps them in sync
    const uint32_t frameIndex = viewFamily.FrameNumber % 3;

    if (self->BlendMode == EWidgetBlendMode::Opaque || !Instance->InMech[frameIndex]) {
        // Either we are out of mech or this is a screen, render as normal
        FWidget3DSceneProxy::GetDynamicMeshElements.OriginalFn(self, views, viewFamily, visibilityMap, collector);
        return;
    }

    auto&                widgets = Instance->HUDWidgets;
    HUDWidgetRenderData* widget  = nullptr;
    // Find which widget this is - match the render proxy component ID to our stored ones
    for (auto& w : widgets) {
        if (w.ComponentId.PrimIdValue == self->PrimitiveComponentId.PrimIdValue) {
            widget = &w;
            break;
        }
    }

    const auto view         = views.Data[0];
    const bool isZoomCamera = views.Count == 1 && view->bIsSceneCapture;
    const bool isMainPass   = views.Count == 2 || view->StereoPass == eSSP_FULL && !isZoomCamera;

    if (isZoomCamera) {
        const auto&      matrices = view->ViewMatrices;
        std::scoped_lock lock(Instance->SharedMutex);
        Instance->ZoomView       = matrices.TranslatedViewMatrix * translate(mat4(1), matrices.PreViewTranslation);
        Instance->ZoomProjection = matrices.ProjectionNoAAMatrix;
        Instance->ZoomViewTime   = GetTickCount64();
    }

    if (widget) {
        // HUD widget, only render in the main pass
        if (isMainPass)
            ProcessHUDWidget(self, views, frameIndex, widget);
    } else if (isMainPass || isZoomCamera) // Marker widget, only render if it's either the main pass or zoom camera, internal logic will skip as needed
        ProcessMarkerWidget(self, views, isZoomCamera, Instance->ZoomLevel[frameIndex], Instance->TargetBoxId, Instance->MarkerWidgets[frameIndex]);
}

bool HUD::FWidget3DSceneProxy_CanBeOccluded(FWidget3DSceneProxy*) {
    // The widget component has a material that cannot be changed without recreating the component due to unreal bugs
    // Unfortunately the material has depth testing enabled which will cause it to skip rendering if occluded by parts of the cockpit
    // This hook makes the widget component behave as if it has depth testing disabled so it always gets rendered if it passes frustum culling
    return false;
}

void HUD::ProcessHUDWidget(const FWidget3DSceneProxy*       proxy,
                           const TArray<const FSceneView*>& views,
                           const uint32_t                   frameIndex,
                           HUDWidgetRenderData*             widget) {
    widget->Texture = nullptr;
    widget->SRV     = nullptr;

    if (!proxy || !proxy->RenderTarget || !proxy->RenderTarget->Resource || !proxy->RenderTarget->Resource->Texture2DRHI)
        return;

    const ComPtr<ID3D11Texture2D>          tex = proxy->RenderTarget->Resource->Texture2DRHI->GetNativeResource();
    const ComPtr<ID3D11ShaderResourceView> srv = proxy->RenderTarget->Resource->Texture2DRHI->GetNativeShaderResourceView();

    if (!tex || !srv)
        return;

    widget->Texture           = tex;
    widget->SRV               = srv;
    widget->RenderTargetSizeX = proxy->RenderTarget->SizeX;
    widget->RenderTargetSizeY = proxy->RenderTarget->SizeY;


    const auto& m = GetModelMatrix(proxy->LocalToWorld, widget->RenderTargetSizeX, widget->RenderTargetSizeY, 1.0f);

    if (widget->Type == WidgetType::TorsoCrosshair) {
        // Remember where the player sees the crosshair, used on the game thread to find the actor behind it
        vec3 eyes(0.0f);
        for (auto eye = 0; eye < views.Count; eye++)
            eyes -= views.Data[eye]->ViewMatrices.PreViewTranslation;
        eyes /= (float)views.Count;

        const vec3 toCrosshair = vec3(proxy->LocalToWorld[3]) - eyes;
        if (const float distance = length(toCrosshair); distance > 1.0f) {
            std::scoped_lock lock(Instance->SharedMutex);
            Instance->AimOrigin    = eyes;
            Instance->AimDirection = toCrosshair / distance;
            Instance->AimTime      = GetTickCount64();
        }
    }

    // Cache the required data for our post-process pass
    for (auto eye = 0; eye < views.Count; eye++) {
        const auto& matrices = views.Data[eye]->ViewMatrices;

        widget->MVPs[frameIndex][eye] = matrices.ProjectionNoAAMatrix *
                                        matrices.TranslatedViewMatrix *
                                        translate(mat4(1), matrices.PreViewTranslation) * m;

        widget->RequestDraw[frameIndex][eye] = true;
    }
}

void HUD::ProcessMarkerWidget(FWidget3DSceneProxy*                 proxy,
                              const TArray<const FSceneView*>&     views,
                              const bool                           isZoomCamera,
                              const float                          zoomLevel,
                              const FPrimitiveComponentId          targetBoxId,
                              std::vector<MarkerWidgetRenderData>& markers) {
    if (zoomLevel > 1.02f && !isZoomCamera || zoomLevel <= 1.02f && isZoomCamera) {
        // If there is no zoom camera, render markers normally
        // If the camera is active and at zoom 1.0 the markers will continue rendering in the main camera
        // Otherwise if the camera is active and zoomed in we skip rendering the normal camera's markers, they will be rendered into the zoom camera overlay instead
        return;
    }

    if (!proxy || !proxy->RenderTarget || !proxy->RenderTarget->Resource || !proxy->RenderTarget->Resource->Texture2DRHI)
        return;

    const ComPtr<ID3D11Texture2D>          tex = proxy->RenderTarget->Resource->Texture2DRHI->GetNativeResource();
    const ComPtr<ID3D11ShaderResourceView> srv = proxy->RenderTarget->Resource->Texture2DRHI->GetNativeShaderResourceView();

    if (!tex || !srv)
        return;

    MarkerWidgetRenderData widget;
    widget.ComponentId       = proxy->PrimitiveComponentId;
    widget.Texture           = tex;
    widget.SRV               = srv;
    widget.RenderTargetSizeX = proxy->RenderTarget->SizeX;
    widget.RenderTargetSizeY = proxy->RenderTarget->SizeY;

    // Ignore zoom level for the target box - scaling this is already handled in blueprints
    const float zoomScale = targetBoxId.PrimIdValue == widget.ComponentId.PrimIdValue ? 1.0f : 1.0f / zoomLevel;

    const auto& m = GetModelMatrix(proxy->LocalToWorld, widget.RenderTargetSizeX, widget.RenderTargetSizeY, zoomScale);
    for (auto eye = 0; eye < views.Count; eye++) {
        const auto& matrices = views.Data[eye]->ViewMatrices;
        widget.MVPs[eye]     = matrices.ProjectionNoAAMatrix *
                               matrices.TranslatedViewMatrix *
                               translate(mat4(1), matrices.PreViewTranslation) * m;
    }

    markers.push_back(widget);
}

mat4 HUD::GetModelMatrix(const mat4& localToWorld, const int32_t sizeX, const int32_t sizeY, const float zoomScale) {
    // This gives the same result as the original function would have done and scales the widget based on scale & size
    const float scaleMult  = (float)sizeX / 2.0f;
    const float scaleRatio = (float)sizeY / (float)sizeX;

    auto scale = vec3{1, 1, 1} * zoomScale;
    scale      *= scaleMult;
    scale.y    *= scaleRatio;

    auto m = localToWorld;
    m      = rotate(m, glm::half_pi<float>(), vec3(0, 1, 0));
    m      = rotate(m, glm::half_pi<float>(), vec3(0, 0, 1));
    m[0]   *= scale.x;
    m[1]   *= scale.y;
    m[2]   *= scale.z;
    return m;
}

void HUD::PostProcessMotionBlur_AddMotionBlurVelocityPass(FRDGBuilder*,
                                                          const FViewInfo&,
                                                          const FMotionBlurViewports&,
                                                          FRDGTexture*,
                                                          FRDGTexture*,
                                                          FRDGTexture*,
                                                          FRDGTexture**,
                                                          FRDGTexture**) {
    // Skip this, it's part of motion blur which we don't want to use
}

void HUD::FMotionBlurFilterPS_TRDGLambdaPass_ExecuteImpl(FMotionBlurFilterPS::TRDGLambdaPass* self, FRHICommandList*) {
    const auto& lambda       = self->ExecuteLambda;
    const auto  view         = lambda.View;
    const auto& params       = lambda.PixelShaderParameters;
    const auto  pass         = view->StereoPass;
    const auto  frameNumber  = lambda.View->Family->FrameNumber;
    const auto& viewport     = params->Filter.Color;
    const auto  sceneColor   = params->Filter.ColorTexture;
    const auto& renderTarget = params->RenderTargets.Outputs[0].Texture;
    const float zoomLevel    = Instance->ZoomLevel[frameNumber % 3];
    const bool  inMech       = Instance->InMech[frameNumber % 3] && Instance->CurrentlyInMech;
    const bool  firstEye     = pass != eSSP_RIGHT_EYE && pass != eSSP_RIGHT_EYE_SIDE;
    const auto  leadMarker   = Instance->GetLeadMarker(view, firstEye);
    Instance->Renderer->RenderHUD(Instance->HUDWidgets, Instance->MarkerWidgets, Instance->CurrentBrightness, zoomLevel, pass, frameNumber, viewport, sceneColor, renderTarget,
                                  inMech, leadMarker);
}

bool HUD::ValidateMech() {
    if (const auto activePawn = API::get()->get_local_pawn(0)) {
        if (activePawn != Pawn)
            return OnNewPawn(activePawn);
        return CurrentlyInMech;
    }

    // We have no active pawn, reset state if we had one before
    if (Pawn != nullptr)
        Reset();

    return false;
}

// ReSharper disable once CppInconsistentNaming
std::unique_ptr<HUD> g_plugin{new HUD()}; // NOLINT(misc-use-internal-linkage)
