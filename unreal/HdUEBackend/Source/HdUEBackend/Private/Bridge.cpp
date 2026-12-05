#include "CoreMinimal.h"
#if !WITH_EDITOR
#include "hdue/bridge.h"
#include "Lighting.h"
#include "EnvironmentBackground.h"
#include "SharedFrames.h"
#include "MegaLights/MegaLights.h"
#define UELIBRARY_DLL_EXPORT
#include "UELibraryAPI.h"
#undef UELIBRARY_DLL_EXPORT
#include "Scene.h"
#include "Message.h"
#include "VirtualTextureResidency.h"
#include "NativePicking.h"
#include "RenderUtils.h"
#include "ShaderPipelineCache.h"
#include "PipelineStateCache.h"
#include "Engine/Engine.h"
#include "Engine/GameViewportClient.h"
#include "Engine/TextureRenderTarget2D.h"
#include "Engine/World.h"
#include "UObject/UObjectIterator.h"
#include "Components/PrimitiveComponent.h"
#include "Components/ExponentialHeightFogComponent.h"
#include "Components/LocalFogVolumeComponent.h"
#include "Components/BoxComponent.h"
#include "Components/PostProcessComponent.h"
#include "Components/DecalComponent.h"
#include "Engine/CollisionProfile.h"
#include "Camera/CameraActor.h"
#include "Camera/CameraComponent.h"
#include "CameraCalibrationSubsystem.h"
#include "LensFileRendering.h"
#include "SphericalLensDistortionModelHandler.h"
#include "Components/SkyAtmosphereComponent.h"
#include "Components/SkyLightComponent.h"
#include "Components/VolumetricCloudComponent.h"
#include "GameFramework/Actor.h"
#include "CanvasTypes.h"
#include "ContentStreaming.h"
#include "Scalability.h"
#include "HAL/IConsoleManager.h"
#include "Misc/ConfigCacheIni.h"
#include "HAL/PlatformTLS.h"
#include "LegacyScreenPercentageDriver.h"
#if HDUE_WITH_DLSS
#include "DLSS.h"
#include "DLSSLibrary.h"
#endif
#include "Math/PerspectiveMatrix.h"
#include "Math/Float16Color.h"
#include "Misc/Paths.h"
#include "Async/ParallelFor.h"
#include "Engine/Texture2D.h"
#include "Engine/TextureCube.h"
#include "HAL/FileManager.h"
#include "ImageCoreUtils.h"
#undef LoadImage  // windows.h's LoadImageW macro would rename FImageUtils::LoadImage
#include "ImageUtils.h"
#include "Misc/ScopeLock.h"
#include "Modules/ModuleManager.h"
#include "RendererInterface.h"
#include "RenderingThread.h"
#include "RHIGPUReadback.h"
#include "RayTracingDefinitions.h"
#include "SceneManagement.h"
#include "SceneView.h"
#include "SceneViewExtension.h"
#include "SceneTexturesConfig.h"
#include "PostProcess/PostProcessInputs.h"
#include "ImagePixelData.h"
#include "ImageWriteStream.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/Material.h"
#include "MaterialDomain.h"
#include "UObject/StrongObjectPtr.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "ScreenPass.h"
#include "TextureResource.h"
#include "UObject/Package.h"
#include "Runtime/Launch/Resources/Version.h"
#include "Misc/CommandLine.h"
#include "Misc/CoreDelegates.h"
#include "Misc/FeedbackContext.h"
#include "Misc/OutputDeviceHelper.h"
#include "Misc/OutputDeviceRedirector.h"
#include "Misc/Parse.h"
#include <cstdio>

static_assert(ENGINE_MAJOR_VERSION == HDUE_ENGINE_MAJOR && ENGINE_MINOR_VERSION == HDUE_ENGINE_MINOR &&
                  ENGINE_PATCH_VERSION == HDUE_ENGINE_PATCH,
              "Use the pinned UE 5.8.4 source, not a different installed/source engine.");

namespace {
// UE's console echo for hosts that capture this process's stdout (husk's console, Houdini's Log Viewer), as UTF-8:
// every Error and Warning, each warning once, and PSO precache misses (UE logs them at Display, but each is a PSO
// compiled on the render thread). Other Display and Log lines are progress and stay in the log file, as a UE game
// shows its user none of them.
class FHdueConsoleEcho final : public FOutputDevice {
public:
    bool CanBeUsedOnAnyThread() const override { return true; }
    void Serialize(const TCHAR* V, ELogVerbosity::Type Verbosity, const FName& Category) override {
        Serialize(V, Verbosity, Category, -1.0);
    }
    void Serialize(const TCHAR* V, ELogVerbosity::Type Verbosity, const FName& Category, double Time) override {
        const auto Level = ELogVerbosity::Type(Verbosity & ELogVerbosity::VerbosityMask);
        if (Level == ELogVerbosity::NoLogging ||
            (Level > ELogVerbosity::Warning && !FCString::Strstr(V, TEXT("(PSOPrecacheState: Missed)"))))
            return;
        TUtf8StringBuilder<512> Line;
        FOutputDeviceHelper::AppendFormatLogLine(Line, Level, Category, V, GPrintLogTimes, Time);
        Line.AppendChar('\n');
        FScopeLock Lock(&Mutex);
        bool Seen = false;
        if (Level != ELogVerbosity::Error && Level != ELogVerbosity::Fatal) Warned.Add(V, &Seen);
        if (Seen) return;
        std::fwrite(Line.GetData(), 1, Line.Len(), stdout);
        std::fflush(stdout);
    }

private:
    FCriticalSection Mutex;
    TSet<FString> Warned;
};
// hdUE's interactive resolution, set like any console variable (unreal:cvar:r:HdUE:...).
TAutoConsoleVariable<int32> CVarInteractiveResolution(
    TEXT("r.HdUE.InteractiveResolution"), 1,
    TEXT("Interactive hosts: render realtime frames at r.HdUE.InteractiveScreenPercentage while requests keep coming "
         "(the camera moves)."));
TAutoConsoleVariable<float> CVarInteractiveScreenPercentage(
    TEXT("r.HdUE.InteractiveScreenPercentage"), 50.f,
    TEXT("Screen percentage of interactive realtime frames while moving (r.HdUE.InteractiveResolution)."));
TAutoConsoleVariable<int32> CVarDlssRayReconstruction(
    TEXT("r.HdUE.DLSS.RayReconstruction"), 0,
    TEXT("NVIDIA DLSS Ray Reconstruction with r.NGX.DLSS.Enable: switched through the DLSS plugin's EnableDLSSRR, "
         "which also turns off the denoisers it replaces and restores them."));
struct FReadbackJob {
    TAtomic<bool> Complete{false};
    TAtomic<bool> Failed{false};
    uint64 Generation = 0;
    uint32 Samples = 0;
    uint32 DrawIndex = 0;
    uint32 FullResIndex = 0;  // 0 for a reduced-resolution draw (camera moving); only full-resolution draws converge
    double Started = 0;
    HdueRenderRequest Request{};
    double RequestedAt = 0;
    bool Preparing = false;
    bool DepthEnabled = false;
    int32 Slot = -1;  // index into FSession::Readbacks / DepthReadbacks
    TAtomic<bool> DepthQueued{false};
    TArray<TArray<float>> Buffers;  // HDUE_AOV_BUFFERS: each pipe's RGBA, filled on the render thread
    bool Guides = false;  // a converging Path Tracer draw: also read back its albedo and normal (FSession::Guides)
    TAtomic<bool> GuidesQueued{false};
    // Depth and guide copies queued in the render graph whose pass has not run yet (AddJobCopyPass).
    TAtomic<int32> CopiesPending{0};
    bool MegaLightsActive = false;
    FTextureRHIRef Environment;
    float EnvironmentScale = 1;
    float ScreenFraction = 1;
    // Drawn in a debug view mode: UE shows those as an opaque image, and their scene colour alpha is not coverage
    // (without lighting, the deferred renderer's subsurface pass that clears it to 0 for opaque pixels never runs).
    bool Opaque = false;
    // configure_gpu_frames: the draw also goes to the shared ring (enabled set), into a slot the render thread picks.
    HdueGpuOptions Shared{};
    int32 SharedSlot = -1;
};
// Whether a draw completes its request: the Path Tracer's samples, or the realtime warmup at full resolution.
bool Converges(const FReadbackJob& Job) {
    return !Job.Preparing &&
           (Job.Request.mode == HDUE_PATH_TRACED ? Job.Samples >= Job.Request.samples_per_pixel
                                                 : Job.FullResIndex >= FMath::Max(1u, Job.Request.warmup_frames));
}
struct FSession {
    TUniquePtr<FHdueScene> Scene;
    HdueSession Handle = 0;
    uint32 Width = 0, Height = 0;
    UTextureRenderTarget2D* Target = nullptr;  // Rooted until DestroySession.
    FSceneViewStateInterface* ViewState = nullptr;
    HdueRenderRequest Request{};
    std::atomic<bool> HasRequest{false};  // read by the poll and copy calls on the host's threads
    bool CameraCut = true;
    uint32 Draws = 0, FullResDraws = 0;
    double LastReadback = 0;  // when the last draw was read back; intermediate draws skip it
    double RequestedAt = 0;
    // Readbacks in flight, oldest first. Interactive hosts keep up to three so frames overlap their GPU->CPU copies;
    // offline hosts one. Each uses a slot's staging buffers (Render Thread only; reused at the session's size).
    static constexpr int32 ReadbackSlots = 3;
    TArray<TSharedPtr<FReadbackJob, ESPMode::ThreadSafe>> InFlight;
    TUniquePtr<FRHIGPUTextureReadback> Readbacks[ReadbackSlots];
    TUniquePtr<FRHIGPUTextureReadback> DepthReadbacks[ReadbackSlots];
    FCriticalSection FrameMutex;
    HdueFrameInfo Frame{};
    TArray<float> Pixels;
    TArray<float> DepthPixels;
    TArray<float> SparePixels,
        SpareDepth;  // the previous frame's arrays, reused: a fresh 33 MB array page-faults on every frame
    bool DepthEnabled = false;
    HdueResidencyOptions ResidencyOptions{sizeof(HdueResidencyOptions), 0, 120.0};
    TSharedPtr<FHdueVirtualTextureResidency, ESPMode::ThreadSafe> Residency;
    TArray<const UTexture2D*> ResidencyTextures;  // the virtual textures Residency warms up
    bool Preparing = false;
    bool CompileWait = false;  // a draw of this request waited for PSOs or render proxies (RenderAndReadBack)
    bool RestartNext = false;  // the next Draw restarts the accumulation (RestartAccumulation) before its view
    uint64 ProxiesReady = 0;   // the request generation whose render proxies were all found created (PendingProxies)
    // unreal:debugView: UE's viewport view mode and its visualization (the FSceneView member that names it).
    EViewModeIndex DebugView = VMI_Lit;
    FName FSceneView::* DebugMember = nullptr;
    FName DebugName;
    bool DebugWireframe = false;  // the wireframe view: Unlit, every mesh drawn with M_HdUEWireframe (SetIdMode 3)
    TStrongObjectPtr<UMaterialInterface> DebugMaterial;
    bool MegaLightsActive = false;
    bool VideoMemoryWarned = false;                          // UE's over-budget warning was logged (Tick)
    bool DlssWarned = false;                                 // DLSS was requested where it cannot run (Draw)
    TStrongObjectPtr<UMaterialInstanceDynamic> AovMaterial;  // PP_HdUEAov, weights select HDUE_AOV_*.
    // set_post_process: beauty overrides; the materials stay referenced while they are blendables.
    FPostProcessSettings PostProcess;
    TArray<TStrongObjectPtr<UMaterialInterface>> PostProcessMaterials;
    // Texture properties set to an image file, by property: the file, its time and size when imported, and the texture.
    struct FPostProcessTexture {
        FString File;
        FDateTime Modified;
        int64 Size = -1;
        TStrongObjectPtr<UTexture> Texture;
    };
    TMap<FString, FPostProcessTexture> PostProcessTextures;
    // Scene components set_post_process places (HeightFog, SkyAtmosphere, VolumetricCloud; SkyLight follows
    // SkyAtmosphere): each one's actor and the property values it was built with.
    struct FSceneComponent {
        TWeakObjectPtr<AActor> Actor;
        TArray<TPair<FString, FString>> Values;
    };
    TMap<FString, FSceneComponent> SceneComponents;
    // UE's lens distortion (request lens_distortion): CameraCalibrationCore's spherical-model handler and the camera
    // actor its scene view extension keys the distortion on; LensOverscan is 0 without distortion.
    TStrongObjectPtr<USphericalLensDistortionModelHandler> LensHandler;
    TStrongObjectPtr<ACameraActor> LensCamera;
    float LensOverscan = 0;
    // upsert_local_fog_volume, upsert_post_process_volume and upsert_decal: the actors placed from prims, by id.
    TMap<FString, TWeakObjectPtr<AActor>> PlacedActors;
    // upsert_decal: each decal's material instance, which set_material_parameters also reaches by the decal's id.
    TMap<FString, TWeakObjectPtr<UMaterialInstanceDynamic>> DecalMaterials;
    bool Tonemapper = false;
    bool ToneCurve = true;  // tonemapper 2: Movie Render Queue's Disable Tone Curve
    float ExposureStops = 0;
    // AOV requests use their own view state and frame slot (hdue/bridge.h); Frame/Pixels/depth
    // and the beauty's Lumen or Path Tracer history belong to BeautyRequest.
    HdueRenderRequest BeautyRequest{};
    FSceneViewStateInterface* AovViewState = nullptr;
    HdueFrameInfo AovFrame{};
    TArray<float> AovPixels;
    // set_aov_buffers: the materials HDUE_AOV_BUFFERS renders, and the last BUFFERS frame's outputs.
    TArray<TStrongObjectPtr<UMaterialInterface>> BufferMaterials;
    TArray<TArray<float>> AovBuffers;
    // The converged Path Tracer beauty's albedo and normal (RGBA, as AovPixels): the buffers UE's Path Tracer
    // accumulates for its denoiser and hands post-process materials (PathTracingBufferTexture). Path-traced ALBEDO and
    // NORMAL requests with the same view answer from them (FrameMutex).
    TUniquePtr<FRHIGPUTextureReadback> GuideReadbacks[ReadbackSlots][2];
    TArray<float> Guides[2];
    HdueRenderRequest GuideRequest{};
    HdueFrameInfo GuideFrame{};
};
BEGIN_SHADER_PARAMETER_STRUCT(FHdueCopyPass, )
RDG_TEXTURE_ACCESS(Texture, ERHIAccess::CopySrc)
END_SHADER_PARAMETER_STRUCT()
// UE's AddEnqueueCopyPass (RenderGraphUtils.cpp), counted in the job until its pass runs: the graph runs its passes on
// tasks after the render thread has moved on, and until then the readback's IsReady reports the slot's previous copy,
// so a poll took that frame's depth and freed the slot for a draw whose copy then raced the pending one.
void AddJobCopyPass(FRDGBuilder& GraphBuilder, FRHIGPUTextureReadback* Readback, FRDGTextureRef Source,
                    const TSharedPtr<FReadbackJob, ESPMode::ThreadSafe>& Job) {
    auto* Parameters = GraphBuilder.AllocParameters<FHdueCopyPass>();
    Parameters->Texture = Source;
    ++Job->CopiesPending;
    GraphBuilder.AddPass(RDG_EVENT_NAME("HdueReadback(%s)", Source->Name), Parameters, ERDGPassFlags::Readback,
                         [Readback, Source, Job](FRDGAsyncTask, FRHICommandList& Commands) {
                             Readback->EnqueueCopy(Commands, Source->GetRHI());
                             --Job->CopiesPending;
                         });
}
// Attached only to hdUE's explicit view family. It receives the real scene
// depth after the Lumen or Path Tracer primary pass and before post processing.
class FHdueDepthCapture final : public FSceneViewExtensionBase {
    TSharedPtr<FSession, ESPMode::ThreadSafe> Session;
    TSharedPtr<FReadbackJob, ESPMode::ThreadSafe> Job;

public:
    FHdueDepthCapture(const FAutoRegister& AutoRegister, const TSharedPtr<FSession, ESPMode::ThreadSafe>& InSession,
                      const TSharedPtr<FReadbackJob, ESPMode::ThreadSafe>& InJob)
        : FSceneViewExtensionBase(AutoRegister), Session(InSession), Job(InJob) {}
    void SetupViewFamily(FSceneViewFamily&) override {}
    void SetupView(FSceneViewFamily&, FSceneView&) override {}
    void BeginRenderViewFamily(FSceneViewFamily&) override {}
    bool IsActiveThisFrame_Internal(const FSceneViewExtensionContext&) const override { return false; }
    void PreRenderViewFamily_RenderThread(FRDGBuilder&, FSceneViewFamily& Family) override {
        Job->MegaLightsActive = !Family.EngineShowFlags.PathTracing && MegaLights::IsEnabled(Family);
    }
    // The HDRI background goes in right after the base pass, so heterogeneous volumes and
    // translucency composite over it; deferred lighting leaves far-depth pixels alone.
    void PostRenderBasePassDeferred_RenderThread(
        FRDGBuilder& GraphBuilder, FSceneView& View, const FRenderTargetBindingSlots& RenderTargets,
        TRDGUniformBufferRef<FSceneTextureUniformParameters> SceneTextures) override {
        if (!Job->Environment.IsValid() || !SceneTextures) return;
        HdUEDrawEnvironment(GraphBuilder, View, RenderTargets.Output[0].GetTexture(),
                            SceneTextures->GetParameters()->SceneDepthTexture, Job->Environment.GetReference(),
                            Job->EnvironmentScale, Job->ScreenFraction);
    }
    void PrePostProcessPass_RenderThread(FRDGBuilder& GraphBuilder, const FSceneView& View,
                                         const FPostProcessingInputs& Inputs) override {
        if (const auto& Traced = Inputs.PathTracingResources;
            Job->Guides && Traced.bPostProcessEnabled && Traced.Albedo && Traced.Normal) {
            FRDGTexture* Textures[2] = {Traced.Albedo, Traced.Normal};
            for (int32 Index = 0; Index < 2; ++Index) {
                auto& Readback = Session->GuideReadbacks[Job->Slot][Index];
                if (!Readback) Readback = MakeUnique<FRHIGPUTextureReadback>(TEXT("HdueGuide"));
                AddJobCopyPass(GraphBuilder, Readback.Get(), Textures[Index], Job);
            }
            Job->GuidesQueued.Store(true);
        }
        if (!Inputs.SceneTextures) return;
        FRDGTextureRef Source = Inputs.SceneTextures->GetParameters()->SceneDepthTexture;
        if (!Source) return;
        if (Job->Shared.depth)
            HdueSharedFrames::WriteDepth(GraphBuilder, View, Source, Job->SharedSlot, Job->Request,
                                         Job->Shared.depth_scale, Job->ScreenFraction);
        if (!Job->DepthEnabled) return;
        const FIntPoint Size(Session->Width, Session->Height);
        auto Desc = FRDGTextureDesc::Create2D(Size, PF_R32_FLOAT, FClearValueBinding::None,
                                              TexCreate_ShaderResource | TexCreate_RenderTargetable);
        FRDGTextureRef Target = GraphBuilder.CreateTexture(Desc, TEXT("Hdue.DeviceDepth"));
        // The scene depth covers the render rectangle (see HdUEDrawEnvironment), resampled to the output size with
        // point sampling: averaging depths across an edge would invent surfaces.
        const FIntPoint RenderSize(FMath::CeilToInt(View.UnscaledViewRect.Width() * Job->ScreenFraction),
                                   FMath::CeilToInt(View.UnscaledViewRect.Height() * Job->ScreenFraction));
        AddDrawTexturePass(GraphBuilder, View, Source, Target, View.UnscaledViewRect.Min, RenderSize,
                           FIntPoint::ZeroValue, Size, TStaticSamplerState<SF_Point>::GetRHI());
        auto& Readback = Session->DepthReadbacks[Job->Slot];
        if (!Readback) Readback = MakeUnique<FRHIGPUTextureReadback>(TEXT("HdueDepth"));
        AddJobCopyPass(GraphBuilder, Readback.Get(), Target, Job);
        Job->DepthQueued.Store(true);
    }
};
struct FRuntime {
    uint32 Owner = 0;
    uint32 State = HDUE_STATE_COLD;
    bool EngineStarted = false;
    bool Interactive = false;  // HDUE_INIT_INTERACTIVE: a viewport (Houdini). Otherwise offline frames (husk).
    FString Error;
    UWorld* World = nullptr;
    std::atomic<bool> WorldReady{false};  // World and its Scene exist: GetStatus reads it from any thread
    uint64 NextSession = 1;
    uint64 NextFrame = 1;
    TSharedPtr<FSession, ESPMode::ThreadSafe> Session;
    FCriticalSection SessionLock;  // Session is replaced on the owner thread and copied by frame readers on any thread
};
FRuntime Runtime;
IRendererModule& Renderer() { return FModuleManager::GetModuleChecked<IRendererModule>(TEXT("Renderer")); }

HdueResult Fail(HdueResult Code, const TCHAR* Message) {
    Runtime.Error = Message;
    return Code;
}
HdueResult CheckOwner() {
    return Runtime.Owner && Runtime.Owner != FPlatformTLS::GetCurrentThreadId() ? HDUE_WRONG_THREAD : HDUE_OK;
}
HdueResult CheckReady() {
    if (CheckOwner() != HDUE_OK) return HDUE_WRONG_THREAD;
    return Runtime.State == HDUE_STATE_READY ? HDUE_OK : HDUE_INVALID_STATE;
}
#define HDUE_RETURN_UNLESS_READY() \
    if (const HdueResult Ready = CheckReady(); Ready != HDUE_OK) return Ready
template <class T>
bool Sized(const T* Value) {
    return Value && Value->struct_size == sizeof(T);
}
// Cached on the game thread: per-frame lookups made UE warn "Console object named ... shows many (500)
// FindConsoleObject() calls (consider caching e.g. using static)" (ConsoleManager.cpp). Variables never unregister.
IConsoleVariable* FindCVar(const TCHAR* Name) {
    static TMap<FString, IConsoleVariable*> Found;
    if (IConsoleVariable** CVar = Found.Find(Name)) return *CVar;
    IConsoleVariable* CVar = IConsoleManager::Get().FindConsoleVariable(Name);
    if (CVar) Found.Add(Name, CVar);  // a plugin's variable may register later
    return CVar;
}
int32 CVarInt(const TCHAR* Name) {
    const IConsoleVariable* CVar = FindCVar(Name);
    return CVar ? CVar->GetInt() : 0;
}
float CVarFloat(const TCHAR* Name) {
    const IConsoleVariable* CVar = FindCVar(Name);
    return CVar ? CVar->GetFloat() : 0.f;
}
void SetCVar(const TCHAR* Name, int32 Value) {
    if (IConsoleVariable* CVar = FindCVar(Name)) CVar->Set(Value, ECVF_SetByCode);
}
bool IsInteractive() { return Runtime.Interactive; }
// Finished frames are guarded by the session's FrameMutex, so any thread may read them: hosts that run UE on a thread
// of their own (hdUE in Houdini's UI) read frames from their UI thread. Null when not ready or not this session.
TSharedPtr<FSession, ESPMode::ThreadSafe> ReadableSession(HdueSession Handle) {
    if (Runtime.State != HDUE_STATE_READY) return nullptr;
    FScopeLock Lock(&Runtime.SessionLock);
    return Runtime.Session.IsValid() && Runtime.Session->Handle == Handle ? Runtime.Session : nullptr;
}
bool ValidSession(HdueSession Handle) { return Runtime.Session.IsValid() && Runtime.Session->Handle == Handle; }
bool HasRayTracing() {
#if RHI_RAYTRACING
    return IsRayTracingEnabled() && GRHISupportsRayTracing && GRHISupportsRayTracingShaders;
#else
    return false;
#endif
}
void ReleaseResidency(const TSharedPtr<FSession, ESPMode::ThreadSafe>& Session) {
    Session->Residency.Reset();  // queued Update commands hold their own reference
    Session->Preparing = false;
}

HdueResult HDUE_CALL GetStatus(HdueStatus* Status) {
    if (!Sized(Status)) return HDUE_INVALID_ARGUMENT;
    // Any thread: a read-only snapshot. Hosts that run UE on a thread of their own (hdUE in Houdini's UI) still read it
    // from the UI thread; requiring the owner thread made every such read fail ("Cannot read UE status").
    HdueStatus Result{};
    Result.struct_size = sizeof(Result);
    Result.state = Runtime.State;
    Result.world_ready = Runtime.WorldReady;  // not Runtime.World: Shutdown destroys it on the owner thread
    // Not GDynamicRHI alone: it is set before the RHI finishes initializing, when a host thread polling a booting UE
    // reached ray-tracing queries that assert on an uninitialized RHI.
    Result.rhi_ready = GDynamicRHI && GRHIGlobals.IsRHIInitialized && !GUsingNullRHI;
    Result.engine_major = ENGINE_MAJOR_VERSION;
    Result.engine_minor = ENGINE_MINOR_VERSION;
    Result.engine_patch = ENGINE_PATCH_VERSION;
    if (Result.rhi_ready) Result.dedicated_video_memory_bytes = GRHIGlobals.GpuInfo.DedicatedVideoMemory;
    Result.render_mode_mask = 1u << HDUE_REALTIME;
    // IsRayTracingEnabled ensures it runs on the game thread: other threads read the owner's last answer.
    static std::atomic<bool> RayTracing{false};
    if (Result.rhi_ready && CheckOwner() == HDUE_OK) RayTracing = HasRayTracing();
    if (Result.rhi_ready && RayTracing) Result.render_mode_mask |= 1u << HDUE_PATH_TRACED;
    if (CheckOwner() == HDUE_OK) {  // the error text is the UE thread's to read (other threads get the state only)
        HdueCopyMessage(Result.message, Runtime.Error);
    }
    *Status = Result;
    return HDUE_OK;
}

HdueResult HDUE_CALL Initialize(const HdueInitDesc* Desc) {
    if (!Sized(Desc) || !Desc->instance_handle || !Desc->window_handle || !Desc->project_path || !Desc->map_path)
        return HDUE_INVALID_ARGUMENT;
    if (Runtime.State != HDUE_STATE_COLD) return HDUE_INVALID_STATE;
    Runtime.Owner = FPlatformTLS::GetCurrentThreadId();
    Runtime.State = HDUE_STATE_STARTING;
    Runtime.Interactive = (Desc->flags & HDUE_INIT_INTERACTIVE) != 0;
    const FString Project = UTF8_TO_TCHAR(Desc->project_path);
    const FString Map = UTF8_TO_TCHAR(Desc->map_path);
    if (!FPaths::FileExists(Project) || Project.Contains(TEXT("\"")) || Map.Contains(TEXT("\""))) {
        Runtime.State = HDUE_STATE_FAILED;
        return Fail(HDUE_INVALID_ARGUMENT, TEXT("Project not found, or invalid project/map quoting."));
    }
    {
        // NaniteBuilder and the Lumen card builder delay-load embree4.dll (and its tbb12.dll) by name. Inside a host
        // process the executable's folder is the host's, so load them from this DLL's folder first (a tbb12 the host
        // already has, as Houdini does, is kept); later by-name loads then resolve to them. Backslashes: LoadLibraryExW
        // fails on FPaths'.
        HMODULE Self = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&Initialize), &Self);
        TArray<wchar_t> Path;
        Path.SetNumZeroed(32768);  // long install paths: MAX_PATH truncates
        if (Self && GetModuleFileNameW(Self, Path.GetData(), Path.Num())) {
            for (const TCHAR* Name : {TEXT("tbb12.dll"), TEXT("embree4.dll")}) {
                if (GetModuleHandleW(Name)) continue;
                FString Dll = FPaths::GetPath(FString(Path.GetData())) / Name;
                FPaths::MakePlatformFilename(Dll);
                if (!LoadLibraryExW(*Dll, nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS))
                    UE_LOG(LogTemp, Warning,
                           TEXT("hdUE: cannot load %s (error %u): no Nanite or Lumen cards for generated meshes."),
                           *Dll, GetLastError());
            }
        }
        // Embree needs a tbb12 at least as new as the one it was built with (scripts/check_shared_dlls.py checks the
        // package against Houdini's): log the one this process uses.
        if (HMODULE Tbb = GetModuleHandleW(L"tbb12.dll")) {
            using FVersion = int (*)();
            // Through void*: a direct FARPROC cast warns (C4191).
            const auto Version = reinterpret_cast<FVersion>(
                reinterpret_cast<void*>(GetProcAddress(Tbb, "TBB_runtime_interface_version")));
            GetModuleFileNameW(Tbb, Path.GetData(), Path.Num());
            UE_LOG(LogTemp, Log, TEXT("hdUE: tbb12 interface version %d from %s"), Version ? Version() : -1,
                   Path.GetData());
        }
    }
    // UE echoes every Display line to stdout (FFeedbackContextAnsi's wprintf, as UTF-16, or -stdout's
    // FOutputDeviceStdOutput), which husk's console and Houdini's Log Viewer showed. Unless -stdout asks for that
    // echo, GWarn becomes UE's base feedback context, which only forwards to GLog (as AutomationTest swaps GWarn for a
    // filter), and FHdueConsoleEcho prints what the host's user should see; the log file keeps every line.
    static bool EchoHooked = false;
    if (!EchoHooked) {
        EchoHooked = true;
        FCoreDelegates::OnOutputDevicesInit.AddLambda([] {
            if (FParse::Param(FCommandLine::Get(), TEXT("stdout"))) return;
            static FFeedbackContext Quiet;
            static FHdueConsoleEcho Echo;
            GWarn = &Quiet;
            GLog->AddOutputDevice(&Echo);
        });
    }
    FString Command = FString::Printf(TEXT("\"%s\" %s -game -windowed -d3d12 -unattended -nosplash -nosound "
                                           "-NoLoadingScreen -NoSplash -ResX=640 -ResY=360"),
                                      *Project, *Map);
    if (Desc->extra_arguments) Command += FString(TEXT(" ")) + UTF8_TO_TCHAR(Desc->extra_arguments);
    const int Code = UELibrary_InitW(reinterpret_cast<HINSTANCE>(Desc->instance_handle),
                                     reinterpret_cast<HWND>(Desc->window_handle), *Command);
    Runtime.EngineStarted = Code == 0;
    // UELibrary's return value alone does not validate LaunchWindowsStartup.
    if (Code != 0 || !GEngine || !GDynamicRHI || GUsingNullRHI) {
        Runtime.State = HDUE_STATE_FAILED;
        return Fail(HDUE_ENGINE_ERROR, TEXT("UELibrary did not initialize an Engine and a rendering RHI."));
    }
    for (const FWorldContext& Context : GEngine->GetWorldContexts()) {
        if (Context.WorldType == EWorldType::Game && Context.World()) {
            Runtime.World = Context.World();
            break;
        }
    }
    if (!Runtime.World || !Runtime.World->Scene) {
        Runtime.State = HDUE_STATE_FAILED;
        return Fail(HDUE_ENGINE_ERROR,
                    TEXT("No game World/Scene after UELibrary initialization. Cook and stage the test map first."));
    }
    Runtime.WorldReady = true;
    // Only the explicit offscreen view family should render our world.
    if (GEngine->GameViewport) GEngine->GameViewport->bDisableWorldRendering = true;
    // The renderer draws its warnings (Lumen pre-exposure, missing features, ...) into the frame unless these are off;
    // the OnScreenDebug show flag does not cover them.
    GAreScreenMessagesEnabled = false;
    GEngine->bSuppressMapWarnings = true;
    SetCVar(TEXT("t.IdleWhenNotForeground"), 0);
    if (!IsInteractive()) {
        // Offline hosts (husk) get Movie Render Queue's Game Overrides: Cinematic scalability (keeping the screen
        // percentage), fully loaded texture streaming (Draw waits for it) and no GPU timeout for long Path Tracer
        // dispatches. Lumen's surface cache updates every frame so bounce lighting converges within the warmup frames
        // (as Movie Render Graph's layer warm-ups raise its update rates, DeferredLayerWarmUpHelpers.cpp). Volumes use
        // the heterogeneous volume settings UE's docs recommend for cinematic renders in Movie Render Queue (shading
        // rate 1, 512 MB): at the defaults (4, 128 MB) the Path Tracer's voxel grids made volume edges blocky. The ray
        // tracing pipeline is created blocking, as UE creates it for the views Movie Render Queue marks offline
        // (RayTracingMaterialHitShaders.cpp): non-blocking, UE draws its opaque black fallback material until the hit
        // shaders are compiled, and a Realtime frame can converge before that. Set before any session, so authored
        // unreal:cvar:* values override them.
        // Each change is logged with UE's value before it, the default Test-RenderSettings.ps1 compares the generated
        // defaults with (a session's own log line only sees the profile's value).
        const auto Snapshot = [] {
            TMap<FString, FString> Values;
            IConsoleManager::Get().ForEachConsoleObjectThatStartsWith(
                FConsoleObjectVisitor::CreateLambda([&Values](const TCHAR* Name, IConsoleObject* Object) {
                    if (IConsoleVariable* Variable = Object->AsVariable()) Values.Add(Name, Variable->GetString());
                }),
                TEXT(""));
            return Values;
        };
        const TMap<FString, FString> Before = Snapshot();
        Scalability::FQualityLevels Levels = Scalability::GetQualityLevels();
        const float Resolution = Levels.ResolutionQuality;
        Levels.SetFromSingleQualityLevelRelativeToMax(0);
        Levels.ResolutionQuality = Resolution;
        Scalability::SetQualityLevels(Levels);
        for (const auto& [Name, Value] :
             {TPair<const TCHAR*, int32>{TEXT("r.Streaming.FullyLoadUsedTextures"), 1},
              {TEXT("r.Streaming.FramesForFullUpdate"), 0},
              {TEXT("r.Streaming.SyncStatesWhenBlocking"), 1},
              {TEXT("r.D3D12.GPUTimeout"), 0},
              {TEXT("r.RayTracing.NonBlockingPipelineCreation"), 0},
              {TEXT("r.LumenScene.Radiosity.UpdateFactor"), 2},
              {TEXT("r.LumenScene.DirectLighting.UpdateFactor"), 2},
              {TEXT("r.LumenScene.SurfaceCache.CardCapturesPerFrame"), 100000},
              {TEXT("r.LumenScene.SurfaceCache.CardCaptureFactor"), 4},
              {TEXT("r.HeterogeneousVolumes.FrustumGrid.ShadingRate"), 1},
              {TEXT("r.HeterogeneousVolumes.OrthoGrid.ShadingRate"), 1},
              {TEXT("r.HeterogeneousVolumes.FrustumGrid.MaxBottomLevelMemoryInMegabytes"), 512},
              {TEXT("r.HeterogeneousVolumes.OrthoGrid.MaxBottomLevelMemoryInMegabytes"), 512}})
            SetCVar(Name, Value);
        for (const auto& [Name, Value] : Snapshot())
            if (const FString* Old = Before.Find(Name); Old && *Old != Value)
                UE_LOG(LogTemp, Log, TEXT("hdUE: offline profile console variable %s = %s (was %s)"), *Name, *Value,
                       **Old);
    }
    Runtime.State = HDUE_STATE_READY;
    Runtime.Error.Empty();
    return HDUE_OK;
}

HdueResult HDUE_CALL DestroySession(HdueSession Handle) {
    HDUE_RETURN_UNLESS_READY();
    if (!ValidSession(Handle)) return HDUE_INVALID_ARGUMENT;
    const auto Session = Runtime.Session;
    ReleaseResidency(Session);
    for (auto& [Prefix, Component] : Session->SceneComponents)
        if (Component.Actor.IsValid()) Component.Actor->Destroy();
    for (const auto& Placed : Session->PlacedActors)
        if (Placed.Value.IsValid()) Placed.Value->Destroy();
    Session->Scene.Reset();
    // Render commands run in order: one flush drains the callbacks and the readback release before rooted UObjects
    // or the persistent view go. The first flush waits for the render graph's copy tasks, which still use the
    // readbacks after the render thread has moved past their graph (freeing them earlier crashed in EnqueueCopy).
    FlushRenderingCommands();
    ENQUEUE_RENDER_COMMAND(HdueReleaseReadback)([Session](FRHICommandListImmediate&) {
        for (auto& R : Session->Readbacks) R.Reset();
        for (auto& R : Session->DepthReadbacks) R.Reset();
        for (auto& Pair : Session->GuideReadbacks)
            for (auto& R : Pair) R.Reset();
    });
    FlushRenderingCommands();
    // After the flush: a queued frame's BeginFrame would otherwise create a new shared ring for this ended session.
    HdueSharedFrames::Reset();
    Session->InFlight.Reset();
    Session->ViewState->Destroy();
    Session->ViewState = nullptr;
    if (Session->AovViewState) {
        Session->AovViewState->Destroy();
        Session->AovViewState = nullptr;
    }
    Session->Target->RemoveFromRoot();
    Session->Target = nullptr;
    {
        FScopeLock Lock(&Runtime.SessionLock);
        Runtime.Session.Reset();
    }
    // The scene's static meshes, materials and textures go now, as UE frees the previous level before the next one
    // loads (UEngine::TrimMemory from LoadMap), not at the next periodic GC: Houdini recreates its renderer (a new
    // session) and syncs the stage into it at once, and NVIDIA's Da Vinci Workshop's meshes were held twice meanwhile.
    UEngine::TrimMemory();
    return HDUE_OK;
}

// The render target is a UTextureRenderTarget2D: its size is bounded by the RHI's largest 2D texture
// (GetMax2DTextureDimension: D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION, 16384, on D3D12). Larger images render in tiles.
HdueResult CheckResolution(uint32 Width, uint32 Height) {
    const uint32 Max = GetMax2DTextureDimension();
    if (Width && Height && Width <= Max && Height <= Max) return HDUE_OK;
    return Fail(
        HDUE_INVALID_ARGUMENT,
        *FString::Printf(TEXT("Resolution %u x %u is outside 1..%u, the largest texture this GPU's RHI renders; "
                              "render larger images in tiles (husk --tile-count)."),
                         Width, Height, Max));
}
HdueResult HDUE_CALL CreateSession(const HdueSessionDesc* Desc, HdueSession* Handle) {
    HDUE_RETURN_UNLESS_READY();
    if (!Sized(Desc) || !Handle) return HDUE_INVALID_ARGUMENT;
    if (const HdueResult Size = CheckResolution(Desc->width, Desc->height); Size != HDUE_OK) return Size;
    if (Runtime.Session) return Fail(HDUE_INVALID_STATE, TEXT("The initial backend supports one active session."));
    auto Session = MakeShared<FSession, ESPMode::ThreadSafe>();
    Session->Handle = Runtime.NextSession++;
    Session->Width = Desc->width;
    Session->Height = Desc->height;
    Session->Scene = MakeUnique<FHdueScene>(Runtime.World, Runtime.Interactive);
    Session->Target = NewObject<UTextureRenderTarget2D>(GetTransientPackage());
    Session->Target->AddToRoot();
    Session->Target->ClearColor = FLinearColor::Black;
    Session->Target->bAutoGenerateMips = false;
    Session->Target->InitCustomFormat(Desc->width, Desc->height, PF_FloatRGBA, true);
    Session->Target->UpdateResourceImmediate(true);
    Session->ViewState = Renderer().AllocateViewState(Runtime.World->GetFeatureLevel());
    *Handle = Session->Handle;
    {
        FScopeLock Lock(&Runtime.SessionLock);
        Runtime.Session = Session;
    }
    return HDUE_OK;
}

// HDUE_AOV_LIGHTING's HDUE_LIGHTING_* components; 0 for other requests.
uint32 LightingComponents(const HdueRenderRequest& Request) {
    return (Request.aov & 0xffu) == HDUE_AOV_LIGHTING ? Request.aov >> 8 & 0xffu : 0;
}

// Whether two requests render the same image: mode, camera, projection, lens and time.
bool SameView(const HdueRenderRequest& A, const HdueRenderRequest& B) {
    const auto Same = [](const auto& X, const auto& Y) { return !FMemory::Memcmp(&X, &Y, sizeof(X)); };
    return A.mode == B.mode && A.time_seconds == B.time_seconds && Same(A.eye, B.eye) && Same(A.target, B.target) &&
           Same(A.up, B.up) && A.horizontal_fov_degrees == B.horizontal_fov_degrees &&
           A.near_clip_cm == B.near_clip_cm && A.far_clip_cm == B.far_clip_cm &&
           Same(A.projection_scale, B.projection_scale) && Same(A.projection_offset, B.projection_offset) &&
           A.orthographic == B.orthographic && A.fstop == B.fstop && A.focus_distance_cm == B.focus_distance_cm &&
           A.focal_length_cm == B.focal_length_cm;
}

static void UpdateSkyCapture(FSession& Session);  // with set_post_process's scene components

// UE's lens distortion as a CineCamera with a Lens Distortion component applies it (CameraCalibrationCore): the
// spherical model's state, a camera actor with its overscan, and the distortion scene view extension's state for that
// actor. The view renders the overscanned frame and UE's upscale pass distorts it (LensDistortion.cpp).
static void UpdateLensDistortion(FSession& Session) {
    const auto& R = Session.Request;
    bool On = !R.orthographic;
    if (On) {
        On = false;
        for (float K : R.lens_distortion) On |= K != 0;
    }
    auto* Subsystem = GEngine ? GEngine->GetEngineSubsystem<UCameraCalibrationSubsystem>() : nullptr;
    if (!On || !Subsystem) {
        if (Subsystem && Session.LensCamera && Session.LensOverscan > 0)
            Subsystem->ClearLensDistortionSVEState(Session.LensCamera.Get());
        Session.LensOverscan = 0;
        return;
    }
    if (!Session.LensHandler)
        Session.LensHandler.Reset(NewObject<USphericalLensDistortionModelHandler>(GetTransientPackage()));
    if (!Session.LensCamera) Session.LensCamera.Reset(NewObject<ACameraActor>(GetTransientPackage()));
    FLensDistortionState State;
    State.DistortionInfo.Parameters = {R.lens_distortion[0], R.lens_distortion[1], R.lens_distortion[2],
                                       R.lens_distortion[3], R.lens_distortion[4]};
    // UE's normalized focal length is the focal length over the filmback: the projection's cot(half angle) / 2.
    const double Cot = 1 / FMath::Tan(FMath::DegreesToRadians(double(R.horizontal_fov_degrees)) * .5);
    State.FocalLengthInfo.FxFy =
        FVector2D(R.projection_scale[0] > 0 ? R.projection_scale[0] * .5 : Cot * .5,
                  R.projection_scale[1] > 0 ? R.projection_scale[1] * .5 : Cot * .5 * Session.Width / Session.Height);
    State.ImageCenter.PrincipalPoint = FVector2D(R.lens_principal_point[0], R.lens_principal_point[1]);
    Session.LensHandler->SetDistortionState(State);
    Session.LensOverscan = FMath::Max(1.f, Session.LensHandler->ComputeOverscanFactor());
    Session.LensCamera->GetCameraComponent()->Overscan = Session.LensOverscan - 1;
    FDisplacementMapBlendingParams Params;
    Params.States[0] = State;
    Subsystem->SetLensDistortionSVEState(Session.LensCamera.Get(), Params, Session.LensHandler.Get(),
                                         EDistortionRenderingMode::TemporalSuperResolution);
}

HdueResult HDUE_CALL RequestRender(HdueSession Handle, const HdueRenderRequest* Request) {
    HDUE_RETURN_UNLESS_READY();
    if (!ValidSession(Handle) || !Sized(Request)) return HDUE_INVALID_ARGUMENT;
    // Each rejection names its reason: a bare HDUE_INVALID_ARGUMENT left hosts with "request_render failed (-1)".
    const auto Invalid = [](const FString& Reason) { return Fail(HDUE_INVALID_ARGUMENT, *Reason); };
    if (!Request->generation || Request->mode > HDUE_PATH_TRACED)
        return Invalid(
            FString::Printf(TEXT("Invalid request (generation %llu, mode %u)."), Request->generation, Request->mode));
    if (Request->samples_per_pixel == 0 || Request->samples_per_pixel > 65536)
        return Invalid(FString::Printf(TEXT("Samples per pixel %u is outside 1..65536."), Request->samples_per_pixel));
    if (!Request->orthographic && (!FMath::IsFinite(Request->horizontal_fov_degrees) ||
                                   Request->horizontal_fov_degrees < 1 || Request->horizontal_fov_degrees > 170 ||
                                   !FMath::IsFinite(Request->near_clip_cm) || Request->near_clip_cm <= 0))
        return Invalid(FString::Printf(
            TEXT("Perspective camera: horizontal field of view %g degrees (needs 1..170) and near clip %g cm (needs > "
                 "0)."),
            Request->horizontal_fov_degrees, Request->near_clip_cm));
    if (Request->orthographic && (!FMath::IsFinite(Request->near_clip_cm) || !FMath::IsFinite(Request->far_clip_cm) ||
                                  Request->far_clip_cm <= Request->near_clip_cm ||
                                  !(Request->projection_scale[0] > 0) || !(Request->projection_scale[1] > 0)))
        return Invalid(FString::Printf(
            TEXT("Orthographic camera: clipping %g..%g cm and projection scale %g x %g (needs a finite range and a "
                 "positive scale)."),
            Request->near_clip_cm, Request->far_clip_cm, Request->projection_scale[0], Request->projection_scale[1]));
    if (!FMath::IsFinite(Request->projection_scale[0]) || !FMath::IsFinite(Request->projection_scale[1]) ||
        !FMath::IsFinite(Request->projection_offset[0]) || !FMath::IsFinite(Request->projection_offset[1]) ||
        !FMath::IsFinite(Request->fstop) || !FMath::IsFinite(Request->focus_distance_cm) ||
        !FMath::IsFinite(Request->focal_length_cm) || !FMath::IsFinite(Request->time_seconds))
        return Invalid(TEXT("Non-finite camera projection, lens or time."));
    if ((Request->aov & 0xffu) >= HDUE_AOV_COUNT ||
        (Request->aov > 0xffu && (Request->aov >> 16 || !LightingComponents(*Request))) ||
        Request->aov == HDUE_AOV_LIGHTING)
        return Invalid(FString::Printf(TEXT("Unknown AOV request 0x%x."), Request->aov));
    for (int32 Index = 0; Index < 3; ++Index) {
        if (!FMath::IsFinite(Request->eye[Index]) || !FMath::IsFinite(Request->target[Index]) ||
            !FMath::IsFinite(Request->up[Index]))
            return Invalid(TEXT("Non-finite camera position or orientation."));
    }
    const FVector Eye(Request->eye[0], Request->eye[1], Request->eye[2]);
    const FVector Target(Request->target[0], Request->target[1], Request->target[2]);
    const FVector Up(Request->up[0], Request->up[1], Request->up[2]);
    if (Eye.Equals(Target) || FVector::CrossProduct(Target - Eye, Up).IsNearlyZero())
        return Invalid(TEXT("Degenerate camera: its view direction is zero or parallel to its up vector."));
    if (Request->mode == HDUE_PATH_TRACED && !HasRayTracing())
        return Fail(HDUE_NOT_SUPPORTED,
                    TEXT("The Path Tracer needs hardware ray tracing (DXR), which UE did not enable on this GPU."));
    if (Request->aov == HDUE_AOV_BUFFERS && Runtime.Session->BufferMaterials.IsEmpty())
        return Fail(HDUE_INVALID_ARGUMENT, TEXT("HDUE_AOV_BUFFERS needs set_buffers first."));
    if (Request->aov != HDUE_AOV_COLOR && Request->aov < HDUE_AOV_BUFFERS &&
        !LoadObject<UMaterialInterface>(nullptr,
                                        Request->aov == HDUE_AOV_PRIM_ID || Request->aov == HDUE_AOV_INSTANCE_ID
                                            ? TEXT("/Game/HdUE/M_HdUEId.M_HdUEId")
                                            : TEXT("/Game/HdUE/PP_HdUEAov.PP_HdUEAov")))
        return Fail(HDUE_ENGINE_ERROR,
                    TEXT("hdUE AOV materials are missing; run Prepare-Content.ps1 and stage the runtime."));
    const auto Session = Runtime.Session;
    if (Request->generation <= Session->Request.generation) return HDUE_STALE_FRAME;
    // Path-traced ALBEDO and NORMAL (ABI 11) are the converged Path Tracer beauty's own buffers when it showed this
    // view (anti-aliased, with its depth of field); otherwise (motion-blurred sub-frames) the GBuffer's, as in
    // realtime.
    HdueRenderRequest Raster;
    if (Request->mode == HDUE_PATH_TRACED && (Request->aov == HDUE_AOV_ALBEDO || Request->aov == HDUE_AOV_NORMAL)) {
        FScopeLock Lock(&Session->FrameMutex);
        auto& Guide = Session->Guides[Request->aov == HDUE_AOV_NORMAL];
        if (Guide.Num() == int64(Session->Width) * Session->Height * 4 &&
            Session->GuideRequest.generation == Session->BeautyRequest.generation &&
            SameView(Session->GuideRequest, *Request)) {
            Session->Request = *Request;
            Session->HasRequest = true;
            Session->AovPixels = Guide;
            Session->AovFrame = Session->GuideFrame;
            Session->AovFrame.generation = Request->generation;
            Session->AovFrame.frame_id = Runtime.NextFrame++;
            return HDUE_OK;
        }
        Raster = *Request;
        Raster.mode = HDUE_REALTIME;
        Request = &Raster;
    }
    // Pending: the caller retries each tick. The reason is logged once per request generation.
    const auto Pending = [&](const TCHAR* Reason) {
        static uint64 Logged = 0;
        if (Logged != Request->generation) {
            Logged = Request->generation;
            UE_LOG(LogTemp, Log, TEXT("hdUE request %llu pending: %s"), Request->generation, Reason);
        }
        return HDUE_PENDING;
    };
    if (!Session->Scene->SurfaceReady()) return Pending(TEXT("surface effects"));
    if (!Session->Scene->Lighting->GetError().IsEmpty())
        return Fail(HDUE_ENGINE_ERROR, *Session->Scene->Lighting->GetError());
    if (!Session->Scene->Lighting->Ready()) return Pending(TEXT("lighting"));
    UpdateSkyCapture(*Session);  // a DomeLight added or removed since set_post_process
    FString AssetFailure;
    // Niagara Systems simulate to the request's time first: the world ticks until they settle, then the request
    // goes on (and the Path Tracer's world stops ticking again below).
    Session->Scene->Assets.SetTime(Request->time_seconds);
    if (Session->Scene->Assets.Loading(AssetFailure)) return Pending(TEXT("native assets"));
    // An interactive host renders without a failed asset; an offline render fails its frame rather than deliver a
    // picture missing it.
    if (!AssetFailure.IsEmpty() && !IsInteractive()) return Fail(HDUE_ENGINE_ERROR, *AssetFailure);
    if (!AssetFailure.IsEmpty()) {
        static FString Logged;  // once per distinct failure: requests come every frame
        if (Logged != AssetFailure) {
            Logged = AssetFailure;
            UE_LOG(LogTemp, Warning, TEXT("hdUE: native asset %s failed; rendering without it."), *AssetFailure);
        }
    }
    const auto Warmed = Session->Residency;  // kept below for a camera move whose textures are resident already
    ReleaseResidency(Session);
    // A moving realtime camera needs Lumen's persistent temporal history. Scene and light edits at the same time cancel
    // HasRequest and reset it: the request converges again, and a viewport stops drawing once it has (a kept history
    // held Lumen and the sky light on the old lighting through a whole warm-up). Mode changes reset it too, and every
    // Path Tracer request starts a fresh accumulation.
    const bool Aov = Request->aov != HDUE_AOV_COLOR;
    const auto& Previous = Session->BeautyRequest;
    // Settings changes (Lumen, samples, warmup, post) and time keep it too: rebuilding it blanked and reconverged the
    // image, where UE's own viewport changes instantly and plays Sequencer without camera cuts. Resetting it on every
    // time change froze Houdini's playback on the last image until it stopped.
    // Offline, the next frame of a sequence (a later time) keeps it whatever changed, as Movie Render Queue keeps it
    // through a shot (MoviePipelineRendering.cpp: a camera cut only at the shot's first sample) and Lumen follows
    // animated lights over its next frames.
    const bool NextFrame =
        !IsInteractive() && !Aov && Previous.generation && Request->time_seconds != Previous.time_seconds;
    const bool KeepHistory = (Session->HasRequest || NextFrame) && Previous.mode == HDUE_REALTIME &&
                             Request->mode == HDUE_REALTIME && Previous.aov == Request->aov;
    if (Aov) {
        // A lighting component starts from no history, as each Path Tracer beauty request does.
        // No flush: FSceneViewState::Destroy defers the delete to a render command (SceneOcclusion.cpp), after the
        // commands already queued with this state. A flush here stalled every edit's request on the render thread.
        if (Session->AovViewState && LightingComponents(*Request)) {
            Session->AovViewState->Destroy();
            Session->AovViewState = nullptr;
        }
        if (!Session->AovViewState)
            Session->AovViewState = Renderer().AllocateViewState(Runtime.World->GetFeatureLevel());
    } else if (!KeepHistory) {
        Session->ViewState->Destroy();
        Session->ViewState = Renderer().AllocateViewState(Runtime.World->GetFeatureLevel());
    }
    // The same AOV pass at a later time continues from it: the delegate renders the frame before for motion vectors,
    // so UE's velocity buffer holds the motion since then, as Movie Render Queue's does after its warm-up frames.
    const bool AovNextFrame = Aov && Session->HasRequest && Session->Request.aov == Request->aov &&
                              Request->time_seconds > Session->Request.time_seconds;
    Session->CameraCut = Aov ? !AovNextFrame : !KeepHistory;
    // That next frame continues the history as Movie Render Queue does after its warm-up: one draw (its default
    // temporal sample count). The warm-up frames run on a sequence's first frame.
    {
        FScopeLock Lock(&Session->FrameMutex);  // the poll and copy calls read them from the host's threads
        Session->Request = *Request;
        if (NextFrame && KeepHistory) Session->Request.warmup_frames = 1;
        if (!Aov) Session->BeautyRequest = *Request;
        Session->HasRequest = true;
    }
    UpdateLensDistortion(*Session);
    Session->Scene->UpdateCameraLights(Eye, Target, Up);
    Session->Draws = 0;
    Session->FullResDraws = 0;
    Session->RequestedAt = FPlatformTime::Seconds();
    Runtime.Error.Empty();
    if (Request->mode == HDUE_PATH_TRACED) {
        auto Textures = Session->Scene->GatherVirtualTextures();
        TArray<const UTexture2D*> Used;
        for (const auto& Texture : Textures) Used.Add(Texture.Get());
        // A camera move in an interactive host keeps the pages its last warm-up made resident, as UE's viewport Path
        // Tracer restarts its samples on a camera move without one (path-tracer-in-unreal-engine.md); offline
        // renders warm up for every request, as Movie Render Queue does. A scene edit releases the residency.
        if (IsInteractive() && Warmed && Warmed->Status().phase == HDUE_RESIDENCY_READY &&
            Used == Session->ResidencyTextures) {
            Session->Residency = Warmed;
            Warmed->Reuse(Request->generation);
        } else {
            Session->ResidencyTextures = MoveTemp(Used);
            Session->Residency = MakeShared<FHdueVirtualTextureResidency, ESPMode::ThreadSafe>(
                MoveTemp(Textures), Request->generation, Session->ResidencyOptions);
            Session->Preparing = Session->Residency->Status().phase != HDUE_RESIDENCY_READY;
        }
    }
    Runtime.World->SetShouldTick(Request->mode == HDUE_REALTIME);
    SetCVar(TEXT("r.PathTracing.SamplesPerPixel"), int32(Request->samples_per_pixel));
    SetCVar(TEXT("r.PathTracing.FrameIndependentTemporalSeed"), 0);
    SetCVar(TEXT("r.PathTracing.VisibleLights"), Session->Scene->Lighting->BackgroundVisible() ? 2 : 0);
    return HDUE_OK;
}

FEngineShowFlags ShowFlags(const FSession& Session, bool PathTracing, bool Aov, uint32 Components, float ScreenFraction,
                           EViewModeIndex ViewMode, bool Orthographic) {
    FEngineShowFlags Flags(ESFIM_Game);
    Flags.SetPathTracing(PathTracing);
    Flags.SetMegaLights(!PathTracing);
    Flags.SetScreenPercentage(ScreenFraction != 1.f);
    Flags.SetOnScreenDebug(false);  // UE draws warnings (e.g. exposure clipping) into the frame otherwise
    Flags.SetTonemapper(!Aov && Session.Tonemapper);
    Flags.SetEyeAdaptation(!Aov && Session.Tonemapper);  // off: exposure 1 whatever the settings
    Flags.SetRefraction(true);
    if (ViewMode != VMI_Lit) {
        ApplyViewMode(ViewMode, !Orthographic, Flags);
        EngineShowFlagOverride(ESFIM_Game, ViewMode, Flags, true);
        // As the ID frames below: the wireframe view swaps materials, which Lumen's surface cache must not capture.
        if (Session.DebugWireframe) {
            Flags.SetLumenGlobalIllumination(false);
            Flags.SetLumenReflections(false);
        }
    }
    if (Components) {
        // UE's Lighting Components show flags (the Path Tracer also reads Diffuse and Specular). Realtime has no volume
        // or emission split: emission stays in every component, and alone it is the image without diffuse and specular.
        Flags.SetDiffuse((Components & (HDUE_LIGHTING_DIFFUSE | HDUE_LIGHTING_INDIRECT_DIFFUSE)) != 0);
        Flags.SetSpecular((Components & (HDUE_LIGHTING_SPECULAR | HDUE_LIGHTING_INDIRECT_SPECULAR)) != 0);
        if (!PathTracing) Flags.SetDirectLighting((Components & (HDUE_LIGHTING_DIFFUSE | HDUE_LIGHTING_SPECULAR)) != 0);
    } else if (Aov) {
        Flags.SetAntiAliasing(false);
        Flags.SetTemporalAA(false);
        Flags.SetMotionBlur(false);
        Flags.SetBloom(false);
        Flags.SetDepthOfField(false);
        Flags.SetVignette(false);
        Flags.SetGrain(false);
        Flags.SetLensFlares(false);
        // Volumes composite into scene color and would overwrite surface channels and IDs.
        Flags.SetHeterogeneousVolumes(false);
        // ID frames switch materials to their ID emission (Scene.cpp SetIdMode), which Lumen's surface cache would
        // capture and the next beauty reuse; with neither Lumen feature, UE skips the Lumen scene update
        // (LumenSceneRendering.cpp BeginUpdateLumenSceneTasks).
        if (Session.Request.aov == HDUE_AOV_PRIM_ID || Session.Request.aov == HDUE_AOV_INSTANCE_ID) {
            Flags.SetLumenGlobalIllumination(false);
            Flags.SetLumenReflections(false);
        }
    }
    return Flags;
}

void ApplyPostProcess(FSceneView& View, const FSceneViewInitOptions& Options, FSession& Session, bool PathTracing,
                      bool Aov) {
    const auto& Request = Session.Request;
    const uint32 Components = LightingComponents(Request);
    Aov = Aov && !Components;  // a lighting component renders as the beauty
    View.StartFinalPostprocessSettings(Options.ViewOrigin);
    auto& Settings = View.FinalPostProcessSettings;
    // Manual exposure 1 unless authored: the tone curve keeps the linear image's middle grey, and frames do not depend
    // on auto exposure (two identical Sponza renders with it differed by 7%).
    Settings.AutoExposureMethod = AEM_Manual;
    Settings.AutoExposureBias = 0;
    // Post-process volumes blend over hdUE's defaults above. What the request decides (render mode, samples, lighting
    // components, the USD camera's depth of field) applies after them, and the render settings last: Movie Render
    // Queue blends a world's volumes before the camera's settings (MoviePipelineUtils.cpp, DoPostProcessBlend).
    if (!Aov) Runtime.World->AddPostProcessingSettings(Options.ViewOrigin, &View);
    Settings.bMegaLights = !PathTracing;
    Settings.DynamicGlobalIlluminationMethod =
        Request.lumen_enabled ? EDynamicGlobalIlluminationMethod::Lumen : EDynamicGlobalIlluminationMethod::None;
    Settings.ReflectionMethod = Request.lumen_enabled ? EReflectionMethod::Lumen : EReflectionMethod::None;
    Settings.PathTracingSamplesPerPixel = Request.samples_per_pixel;
    if (Components) {
        // The Path Tracer's Lighting Components (MRQ/MRG render layers use the same settings); realtime drops Lumen's
        // indirect diffuse or reflections.
        const auto Include = [&](uint32 Bit) { return (Components & Bit) != 0; };
        Settings.bOverride_PathTracingIncludeEmissive = Settings.bOverride_PathTracingIncludeDiffuse =
            Settings.bOverride_PathTracingIncludeIndirectDiffuse = Settings.bOverride_PathTracingIncludeSpecular =
                Settings.bOverride_PathTracingIncludeIndirectSpecular = Settings.bOverride_PathTracingIncludeVolume =
                    Settings.bOverride_PathTracingIncludeIndirectVolume = true;
        Settings.PathTracingIncludeEmissive = Include(HDUE_LIGHTING_EMISSIVE);
        Settings.PathTracingIncludeDiffuse = Include(HDUE_LIGHTING_DIFFUSE);
        Settings.PathTracingIncludeIndirectDiffuse = Include(HDUE_LIGHTING_INDIRECT_DIFFUSE);
        Settings.PathTracingIncludeSpecular = Include(HDUE_LIGHTING_SPECULAR);
        Settings.PathTracingIncludeIndirectSpecular = Include(HDUE_LIGHTING_INDIRECT_SPECULAR);
        Settings.PathTracingIncludeVolume = Include(HDUE_LIGHTING_VOLUME);
        Settings.PathTracingIncludeIndirectVolume = Include(HDUE_LIGHTING_INDIRECT_VOLUME);
        if (!Include(HDUE_LIGHTING_INDIRECT_DIFFUSE))
            Settings.DynamicGlobalIlluminationMethod = EDynamicGlobalIlluminationMethod::None;
        if (!Include(HDUE_LIGHTING_INDIRECT_SPECULAR)) Settings.ReflectionMethod = EReflectionMethod::None;
    }
    if (!Aov && !Request.orthographic && Request.fstop > 0 && Request.focus_distance_cm > 0 &&
        Request.focal_length_cm > 0) {
        // UE derives the focal length from the sensor height and vertical FOV (FPhysicalCocModel);
        // pick the sensor width that yields the USD camera's focal length.
        Settings.DepthOfFieldFstop = Request.fstop;
        Settings.DepthOfFieldFocalDistance = Request.focus_distance_cm;
        Settings.DepthOfFieldSensorWidth =
            float(20.0 * Request.focal_length_cm * Session.Width / Session.Height / Options.ProjectionMatrix.M[1][1]);
        Settings.DepthOfFieldSqueezeFactor = 1.f;
        Settings.PathTracingEnableReferenceDOF = true;
    } else {
        Settings.DepthOfFieldFocalDistance = 0.f;
        Settings.DepthOfFieldFstop = 0.f;
    }
    if (!Aov) {
        View.OverridePostProcessSettings(Session.PostProcess, 1.f);
        // DepthOfFieldEnabled (Lens > Depth of Field > Enabled) only switches off the raster DOF: the Path Tracer's
        // reference DOF reads the show flag, PathTracingEnableReferenceDOF and the focal distance (PathTracing.cpp).
        if (!Settings.DepthOfFieldEnabled) {
            Settings.PathTracingEnableReferenceDOF = false;
            Settings.DepthOfFieldFocalDistance = 0.f;
        }
        // Authored auto exposure reaches its target in each frame (UE forces it for negative speeds, as on camera
        // cuts), so offline warmup frames and a viewport that stops drawing once converged settle on it. Authored
        // speeds adapt the realtime viewport gradually, as in UE; the Path Tracer's frames carry no time to adapt over.
        Settings.AutoExposureBias += Session.ExposureStops;
        if (PathTracing || !IsInteractive() ||
            (!Session.PostProcess.bOverride_AutoExposureSpeedUp &&
             !Session.PostProcess.bOverride_AutoExposureSpeedDown))
            Settings.AutoExposureSpeedUp = Settings.AutoExposureSpeedDown = -1.f;
    } else {
        Settings.DynamicGlobalIlluminationMethod = EDynamicGlobalIlluminationMethod::None;
        Settings.ReflectionMethod = EReflectionMethod::None;
        if (!Session.AovMaterial.IsValid()) {
            auto* Parent = LoadObject<UMaterialInterface>(nullptr, TEXT("/Game/HdUE/PP_HdUEAov.PP_HdUEAov"));
            if (Parent) Session.AovMaterial.Reset(UMaterialInstanceDynamic::Create(Parent, Runtime.World));
        }
        if (auto* Material = Request.aov == HDUE_AOV_PRIM_ID || Request.aov >= HDUE_AOV_INSTANCE_ID
                                 ? nullptr
                                 : Session.AovMaterial.Get()) {
            for (uint32 Index = 1; Index < HDUE_AOV_COUNT; ++Index)
                Material->SetScalarParameterValue(*FString::Printf(TEXT("Aov%u"), Index),
                                                  Index == Request.aov ? 1.f : 0.f);
            FPostProcessSettings Blend;
            Blend.WeightedBlendables.Array.Add(FWeightedBlendable(1.f, Material));
            View.OverridePostProcessSettings(Blend, 1.f);
        }
    }
    if (View.Family->ViewMode != VMI_Lit && Session.DebugMaterial) {
        FPostProcessSettings Blend;
        Blend.WeightedBlendables.Array.Add(FWeightedBlendable(1.f, Session.DebugMaterial.Get()));
        View.OverridePostProcessSettings(Blend, 1.f);
    }
    View.EndFinalPostprocessSettings(Options);
    if (!Aov && Session.Tonemapper) {
        // Lumen caches lighting in float16 at a fixed pre-exposure that covers scene exposures within [EV - 12, EV +
        // 8]. Manual exposure puts the scene near -AutoExposureBias EV (auto exposure within five stops of it);
        // physically dim scenes (large bias) fell below the default window and their cached indirect lighting
        // underflowed to black. Centre the window on the exposure.
        static IConsoleVariable* PreExposure =
            IConsoleManager::Get().FindConsoleVariable(TEXT("r.EyeAdaptation.CachedLightingPreExposure"));
        const float Wanted = FMath::Clamp(2.f - Settings.AutoExposureBias, -16.f, 16.f);
        if (PreExposure && PreExposure->GetFloat() != Wanted) PreExposure->Set(Wanted, ECVF_SetByCode);
    }
}

// The camera's view of the session's request, with its post-process settings.
void AddView(FSceneViewFamily& Family, FSession& Session, bool PathTracing, bool Aov) {
    const auto& Request = Session.Request;
    FSceneViewInitOptions Options;
    Options.ViewFamily = &Family;
    Options.SceneViewStateInterface = Aov ? Session.AovViewState : Session.ViewState;
    Options.SetViewRectangle(FIntRect(0, 0, Session.Width, Session.Height));
    Options.ViewOrigin = FVector(Request.eye[0], Request.eye[1], Request.eye[2]);
    IStreamingManager::Get().AddViewInformation(
        Options.ViewOrigin, float(Session.Width),
        Request.orthographic
            ? float(Session.Width)
            : float(Session.Width) / FMath::Tan(FMath::DegreesToRadians(Request.horizontal_fov_degrees * .5f)),
        1.f, false, 1.f, nullptr, Runtime.World);
    const FVector Target(Request.target[0], Request.target[1], Request.target[2]);
    const FVector Up(Request.up[0], Request.up[1], Request.up[2]);
    Options.ViewRotationMatrix =
        FRotationMatrix::MakeFromXZ(Target - Options.ViewOrigin, Up).GetTransposed() *
        FMatrix(FPlane(0, 0, 1, 0), FPlane(1, 0, 0, 0), FPlane(0, 1, 0, 0), FPlane(0, 0, 0, 1));
    if (Request.orthographic) {
        // Reversed Z over the camera's clipping range: near maps to 1, far to 0.
        const double Range = double(Request.far_clip_cm) - Request.near_clip_cm;
        Options.ProjectionMatrix =
            FMatrix(FPlane(Request.projection_scale[0], 0, 0, 0), FPlane(0, Request.projection_scale[1], 0, 0),
                    FPlane(0, 0, -1 / Range, 0),
                    FPlane(Request.projection_offset[0], Request.projection_offset[1], Request.far_clip_cm / Range, 1));
    } else {
        Options.ProjectionMatrix =
            FReversedZPerspectiveMatrix(double(FMath::DegreesToRadians(Request.horizontal_fov_degrees) * 0.5),
                                        double(Session.Width), double(Session.Height), double(Request.near_clip_cm));
        // Hydra's conformed window and lens shift (aperture offsets).
        if (Request.projection_scale[0] > 0 && Request.projection_scale[1] > 0) {
            Options.ProjectionMatrix.M[0][0] = Request.projection_scale[0];
            Options.ProjectionMatrix.M[1][1] = Request.projection_scale[1];
        }
        Options.ProjectionMatrix.M[2][0] = Request.projection_offset[0];
        Options.ProjectionMatrix.M[2][1] = Request.projection_offset[1];
        if (Session.LensOverscan > 0) {
            // The distorted frame samples beyond the undistorted one: render the handler's overscan, as UE's camera
            // component widens its field of view for a Lens Distortion component; UE's upscale pass crops it back.
            for (int32 Axis = 0; Axis < 2; ++Axis) {
                Options.ProjectionMatrix.M[Axis][Axis] /= Session.LensOverscan;
                Options.ProjectionMatrix.M[2][Axis] /= Session.LensOverscan;
            }
            Options.ViewActor = Session.LensCamera.Get();
        }
    }
    Options.BackgroundColor = FLinearColor::Black;
    FSceneView* View = new FSceneView(Options);
    View->bIsGameView = true;
    View->bIsOfflineRender = PathTracing;
    // Each Path Tracer request draws its own random sequence (FrameIndependentTemporalSeed 0 counts samples from 0):
    // motion blur sub-frames are separate requests, and the same sequence in each left static areas at spp /
    // sub-frames.
    View->PathTracerSeedOffset = int32(Request.generation * Request.samples_per_pixel);
    View->bCameraCut = Session.CameraCut && Session.Draws == 0;
    if (Family.ViewMode != VMI_Lit) {
        // The material overrides UGameViewportClient::Draw sets for these view modes.
        const FEngineShowFlags& Flags = Family.EngineShowFlags;
        const FVector4f Brightness(GEngine->LightingOnlyBrightness.R, GEngine->LightingOnlyBrightness.G,
                                   GEngine->LightingOnlyBrightness.B, 0.f);
        if (Flags.OverrideDiffuseAndSpecular) {
            View->DiffuseOverrideParameter = Brightness;
            View->SpecularOverrideParameter = FVector4f(.1f, .1f, .1f, 0.f);
        } else if (Flags.LightingOnlyOverride) {
            View->DiffuseOverrideParameter = Brightness;
            View->SpecularOverrideParameter = FVector4f(0.f);
        } else if (Flags.ReflectionOverride) {
            View->DiffuseOverrideParameter = FVector4f(0.f);
            View->SpecularOverrideParameter = FVector4f(1.f, 1.f, 1.f, 0.f);
            View->NormalOverrideParameter = FVector4f(0.f, 0.f, 1.f, 0.f);
            View->RoughnessOverrideParameter = FVector2f(0.f);
        }
        if (Session.DebugMember) View->*Session.DebugMember = Session.DebugName;
    }
    // As UGameViewportClient::Draw: without the Diffuse or Specular show flag (a lighting component), the material's
    // diffuse or specular colour is zeroed.
    if (!Family.EngineShowFlags.Diffuse) View->DiffuseOverrideParameter = FVector4f(0.f, 0.f, 0.f, 0.f);
    if (!Family.EngineShowFlags.Specular) View->SpecularOverrideParameter = FVector4f(0.f, 0.f, 0.f, 0.f);
    ApplyPostProcess(*View, Options, Session, PathTracing, Aov);
    Family.Views.Add(View);
}

// Renders the family and queues what reads it back: the host's shared ring, and the CPU readback when a slot is free.
// Restarts the session's accumulation with new view states, so nothing drawn before (a warm-up, a frame missing meshes)
// becomes Path Tracer samples or realtime history.
void RestartAccumulation(FSession& Session) {
    FlushRenderingCommands();
    Session.ViewState->Destroy();
    Session.ViewState = Renderer().AllocateViewState(Runtime.World->GetFeatureLevel());
    if (Session.AovViewState && Session.Request.aov != HDUE_AOV_COLOR) {
        Session.AovViewState->Destroy();
        Session.AovViewState = Renderer().AllocateViewState(Runtime.World->GetFeatureLevel());
    }
    Session.Draws = 0;
    Session.FullResDraws = 0;
    Session.CameraCut = true;
}
// Registered primitives still waiting for their render proxy: with UE's r.PSOPrecache.ProxyCreationStrategy (1, delay
// until precached), a component whose PSOs compile gets its proxy only after they finish
// (UPrimitiveComponent::IsPSOPrecaching), when its render state is recreated at the end of a frame.
uint32 PendingProxies() {
    uint32 Count = 0;
    for (TObjectIterator<UPrimitiveComponent> It; It; ++It)
        if (It->GetWorld() == Runtime.World && It->IsRegistered() &&
            (It->IsPSOPrecaching() || It->IsRenderStateDirty()))
            ++Count;
    return Count;
}
#if HDUE_WITH_DLSS
// Why DLSS cannot run, from the plugin's own support query; nullptr where it can.
const TCHAR* HdueDlssUnavailable(const IDLSSModuleInterface* Dlss) {
    if (!Dlss) return TEXT("its plugin is not loaded");
    switch (Dlss->QueryDLSSSRSupport()) {
        case EDLSSSupport::Supported:
            return nullptr;
        case EDLSSSupport::NotSupportedIncompatibleHardware:
            return TEXT("this GPU has no DLSS");
        case EDLSSSupport::NotSupportedDriverOutOfDate:
            return TEXT("the NVIDIA driver is too old");
        case EDLSSSupport::NotSupportedOperatingSystemOutOfDate:
            return TEXT("Windows is too old");
        case EDLSSSupport::NotSupportedIncompatibleAPICaptureToolActive:
            return TEXT("a graphics capture tool is attached");
        default:
            return TEXT("NVIDIA NGX is off (r.NGX.Enable 0) or the GPU is not NVIDIA");
    }
}
#endif
void RenderAndReadBack(const TSharedPtr<FSession, ESPMode::ThreadSafe>& Session, FSceneViewFamily& Family,
                       FTextureRenderTargetResource* Resource, bool PathTracing, bool Aov, bool Moving,
                       float ScreenFraction) {
    const auto& Request = Session->Request;
    FCanvas Canvas(Resource, nullptr, Runtime.World, Runtime.World->GetFeatureLevel());
    // Offline frames (husk) wait for PSO compilation and for the render proxies UE delays meanwhile
    // (r.PSOPrecache.ProxyCreationStrategy 1): nothing else would stop a frame without those meshes from converging.
    // The draw that finds them done does not count either: the next Draw restarts the accumulation before its view, so
    // no sample drawn without them counts.
    // Interactive frames wait for the background mesh builds (FHdueScene::PendingConversions): until they swap in,
    // meshes draw a first pass without Lumen cards or nothing, and the viewport stops drawing once a frame converges.
    // They wait for the delayed render proxies too, and restart the same way: a native asset swapped in while its PSOs
    // compiled converged without it in usdview, and the viewport stopped drawing.
    const bool Offline = !IsInteractive();
    uint32 Compiling =
        Offline ? FShaderPipelineCache::NumPrecompilesRemaining() + PipelineStateCache::NumActivePrecacheRequests()
                : Session->Scene->PendingConversions();
    // Scanned until found done once per request: nothing registers components within one, and the scan walks every
    // primitive component on each of a Path Tracer frame's draws. Moving frames never converge: no scan for them.
    uint32 Proxies = 0;
    if (!Compiling && !Moving && Session->ProxiesReady != Request.generation)
        if (!(Proxies = PendingProxies())) Session->ProxiesReady = Request.generation;
    if (Proxies || (Offline && Compiling))
        Session->CompileWait = true;
    else if (Session->CompileWait && !Compiling) {
        Session->CompileWait = false;
        Session->RestartNext = true;
        Proxies = 1;
    }
    Compiling += Proxies;
    const auto Job = MakeShared<FReadbackJob, ESPMode::ThreadSafe>();
    Job->Generation = Request.generation;
    Job->DrawIndex = ++Session->Draws;
    Job->Opaque = Family.ViewMode != VMI_Lit;
    if (Compiling) {
        static uint64 Logged = 0;
        if (Logged != Request.generation) {
            Logged = Request.generation;
            UE_LOG(
                LogTemp, Log, TEXT("hdUE request %llu waits for %u %s"), Request.generation, Compiling,
                Offline || Proxies ? TEXT("PSO compilations or render proxies") : *Session->Scene->DescribePending());
        }
    }
    Job->FullResIndex = Moving || Compiling ? 0 : ++Session->FullResDraws;
    Job->Started = FPlatformTime::Seconds();
    Job->Request = Request;
    Job->RequestedAt = Session->RequestedAt;
    Job->Preparing = Session->Preparing || Compiling;
    // Reading back every warmup frame or sample serializes the GPU with a full-frame CPU copy. Read back the one that
    // should converge and, for the Path Tracer, the first draw (an immediate preview) and at most every 250 ms.
    const double Now = FPlatformTime::Seconds();
    // One readback at a time (they share Session->Readback); a draw that would converge while one is in flight is
    // followed by more draws until it can be read back.
    // Interactive hosts (Houdini's viewport) read back every draw they can, so navigation shows
    // frames at UE's rate rather than four progress images a second.
    int32 FreeSlot = -1;
    for (int32 Slot = 0; Slot < FSession::ReadbackSlots && FreeSlot < 0; ++Slot)
        if (!Session->InFlight.ContainsByPredicate([Slot](const auto& InFlight) { return InFlight->Slot == Slot; }))
            FreeSlot = Slot;
    const bool Room = FreeSlot >= 0 && Session->InFlight.Num() < (IsInteractive() ? FSession::ReadbackSlots : 1);
    // A host reading the shared ring (hdue/bridge.h) gets every draw from there: the readback then only gives CPU
    // consumers (Map, the Python viewer) the converged image.
    if (HdueGpuOptions Shared{}; !Aov && HdueSharedFrames::Enabled(Session->Handle, Shared)) Job->Shared = Shared;
    const bool Sharing = Job->Shared.enabled != 0;
    const bool Converging = PathTracing ? Job->DrawIndex >= Request.samples_per_pixel
                                        : Job->FullResIndex >= FMath::Max(1u, Request.warmup_frames);
    const bool ReadBack =
        Room &&
        (Sharing
             ? Converging
             : IsInteractive() || Session->Preparing ||
                   // Progress only for the Path Tracer (husk snapshots); an offline realtime frame converges in about a
                   // second, and each progress readback stalled it ~150 ms at 2560x1440.
                   (PathTracing && (Job->DrawIndex == 1 || Now - Session->LastReadback >= 0.25)) ||
                   Job->DrawIndex >= (PathTracing ? Request.samples_per_pixel : FMath::Max(1u, Request.warmup_frames)));
    Job->ScreenFraction = ScreenFraction;
    Job->DepthEnabled = Session->DepthEnabled && !Aov && ReadBack;
    Job->Guides = PathTracing && ReadBack && Converging;
    if (!PathTracing && !Aov && Session->Scene->Lighting->BackgroundVisible()) {
        Job->Environment = Session->Scene->Lighting->EnvironmentTexture();
        Job->EnvironmentScale = Session->Scene->Lighting->EnvironmentScale();
    }
    if (ReadBack) {
        Job->Slot = FreeSlot;
        Session->InFlight.Add(Job);
        Session->LastReadback = Now;
    }
    // HDUE_AOV_BUFFERS: Movie Render Queue's buffer visualization pipes (MoviePipelineDeferredPasses), every requested
    // buffer read back from this one render, 32-bit, on its converging draw.
    if (Request.aov == HDUE_AOV_BUFFERS && ReadBack && Converging) {
        auto& Settings = const_cast<FSceneView*>(Family.Views[0])->FinalPostProcessSettings;
        Job->Buffers.SetNum(Session->BufferMaterials.Num());
        for (int32 Index = 0; Index < Session->BufferMaterials.Num(); ++Index) {
            UMaterialInterface* Material = Session->BufferMaterials[Index].Get();
            Settings.BufferVisualizationOverviewMaterials.Add(Material);
            const auto Pipe = MakeShared<FImagePixelPipe, ESPMode::ThreadSafe>();
            Pipe->bIsExpecting32BitPixelData = true;
            Pipe->AddEndpoint([Job, Index](TUniquePtr<FImagePixelData>&& Data) {
                const void* Raw = nullptr;
                int64 Size = 0;
                if (Data->GetType() == EImagePixelType::Float32 && Data->GetRawData(Raw, Size))
                    Job->Buffers[Index] = TArray<float>(static_cast<const float*>(Raw), int32(Size / sizeof(float)));
            });
            Settings.BufferVisualizationPipes.Add(Material->GetFName(), Pipe);
        }
        Settings.bBufferVisualizationDumpRequired = true;
    }
    Family.ViewExtensions.Add(FSceneViewExtensions::NewExtension<FHdueDepthCapture>(Session, Job));
    if (Session->LensOverscan > 0)  // CameraCalibrationCore's extension sets the view's distortion LUT
        if (auto* Calibration = GEngine->GetEngineSubsystem<UCameraCalibrationSubsystem>();
            Calibration && Calibration->GetSceneViewExtension())
            Family.ViewExtensions.Add(Calibration->GetSceneViewExtension().ToSharedRef());
#if HDUE_WITH_DLSS
    // NVIDIA's DLSS replaces TSR when r.NGX.DLSS.Enable is set, as in UE. Its view extension only activates itself for
    // game and editor viewports, so the family takes it explicitly, as the plugin's Movie Render Queue support does
    // (MoviePipelineDLSSSetting.cpp); it then sets the family's temporal upscaler in BeginRenderViewFamily.
    // Ray Reconstruction goes through the plugin's own switch (UDLSSLibrary::EnableDLSSRR, what its Blueprint and
    // settings UIs call): it turns off the denoisers RR replaces and restores them. RR needs DLSS on, as there.
    if (const bool RayReconstruction =
            CVarDlssRayReconstruction.GetValueOnGameThread() && CVarInt(TEXT("r.NGX.DLSS.Enable"));
        RayReconstruction != UDLSSLibrary::IsDLSSRREnabled())
        UDLSSLibrary::EnableDLSSRR(RayReconstruction);
    if (!PathTracing && CVarInt(TEXT("r.NGX.DLSS.Enable")) && CVarInt(TEXT("r.TemporalAA.Upscaler"))) {
        const auto* Dlss = FModuleManager::GetModulePtr<IDLSSModuleInterface>(TEXT("DLSS"));
        if (Dlss && Dlss->QueryDLSSSRSupport() == EDLSSSupport::Supported) {
            if (const auto Extension = Dlss->GetDLSSUpscalerViewExtension())
                Family.ViewExtensions.Add(Extension.ToSharedRef());
        } else if (!Session->DlssWarned) {
            // UE then upscales with its own temporal upscaler (TSR), as a game whose DLSS is unsupported does. The
            // plugin logs why at startup (non-NVIDIA GPU, old driver, r.NGX.Enable 0); this says which render it hit.
            Session->DlssWarned = true;
            UE_LOG(LogTemp, Warning, TEXT("hdUE: NVIDIA DLSS is not available: %s. Unreal's TSR upscales instead."),
                   HdueDlssUnavailable(Dlss));
        }
    }
#endif
    // The engine's and plugins' active view extensions, set up as Movie Render Queue sets them up
    // (MoviePipelineImagePassBase.cpp): UE's Path Tracer denoisers (NNEDenoiser registers its denoiser from its view
    // extension, NNEDenoiserViewExtension.cpp) and any other plugin's pass run only through them.
    for (const auto& Extension :
         GEngine->ViewExtensions->GatherActiveExtensions(FSceneViewExtensionContext(Runtime.World->Scene)))
        Family.ViewExtensions.AddUnique(Extension);
    for (const auto& Extension : Family.ViewExtensions) Extension->SetupViewFamily(Family);
    for (const FSceneView* View : Family.Views)
        for (const auto& Extension : Family.ViewExtensions)
            Extension->SetupView(Family, *const_cast<FSceneView*>(View));
    if (Sharing) {
        const uint32 Width = Session->Width, Height = Session->Height;
        ENQUEUE_RENDER_COMMAND(HdueSharedSlot)([Job, Width, Height](FRHICommandListImmediate& Commands) {
            Job->SharedSlot = HdueSharedFrames::BeginFrame(Commands, Width, Height, Job->Shared.depth != 0);
        });
    }
    Renderer().BeginRenderingViewFamily(&Canvas, &Family);
    Canvas.Flush_GameThread();
    if (!ReadBack && !Sharing) return;
    const auto State = Aov ? Session->AovViewState : Session->ViewState;  // a lighting component accumulates there
    // The virtual texture warm-up's samples are discarded when it is ready (Tick): none are reported.
    const bool WarmUp = Session->Preparing;
    ENQUEUE_RENDER_COMMAND(HdueCopyColor)(
        [Session, Job, Resource, State, PathTracing, WarmUp, ReadBack](FRHICommandListImmediate& Commands) {
#if RHI_RAYTRACING
            Job->Samples = PathTracing && !WarmUp ? State->GetPathTracingSampleIndex() : 0;
#endif
            if (Job->Shared.enabled)
                HdueSharedFrames::WriteColor(Commands, Resource->GetRenderTargetTexture(), Job->SharedSlot,
                                             Job->Shared.color_scale, Job->Opaque, Job->Generation, Job->Samples,
                                             Converges(*Job));
            if (!ReadBack) return;
            auto& Readback = Session->Readbacks[Job->Slot];
            if (!Readback) Readback = MakeUnique<FRHIGPUTextureReadback>(TEXT("HdueColor"));
            Readback->EnqueueCopy(Commands, Resource->GetRenderTargetTexture());
            if (Job->DepthEnabled && !Job->DepthQueued.Load()) {
                Job->Failed.Store(true);
                Job->Complete.Store(true);
            }
        });
}

// A realtime frame's screen percentage as UE's game viewport resolves it (GameViewportClient.cpp,
// FStaticResolutionFractionHeuristic): r.ScreenPercentage when above 0, else UE's default for desktop views
// (r.ScreenPercentage.Default.Desktop.Mode: based on the display resolution, the [Rendering.AutoScreenPercentage]
// table, 100% up to 720 lines). With r.ScreenPercentage 0, offline hosts render at 100% as Movie Render Queue does, and
// so does a request for the full resolution (HDUE_REQUEST_FULL_RESOLUTION: Houdini's viewport sized by the render
// settings prim, a preview of the final image) or with DLSS on, whose quality modes accept only their own fractions.
float ViewFraction(const FSession& Session) {
    if (CVarFloat(TEXT("r.ScreenPercentage")) > 0.f) return FLegacyScreenPercentageDriver::GetCVarResolutionFraction();
    if (!IsInteractive() || (Session.Request.flags & HDUE_REQUEST_FULL_RESOLUTION) ||
        CVarInt(TEXT("r.NGX.DLSS.Enable")))
        return 1.f;
    FStaticResolutionFractionHeuristic Heuristic;
    Heuristic.Settings.PullRunTimeRenderingSettings(EViewStatusForScreenPercentage::Desktop);
    Heuristic.TotalDisplayedPixelCount = int32(FMath::Min<uint64>(uint64(Session.Width) * Session.Height, MAX_int32));
    return Heuristic.ResolveResolutionFraction();
}
void Draw(const TSharedPtr<FSession, ESPMode::ThreadSafe>& Session) {
    if (Session->RestartNext) {
        Session->RestartNext = false;
        RestartAccumulation(*Session);
    }
    const auto& Request = Session->Request;
    // GBuffer AOVs are rasterized without GI, path tracing or anything that alters values.
    // Lighting components render as the beauty (path traced too), into the AOV slot.
    const bool Aov = Request.aov != HDUE_AOV_COLOR;
    // While Preparing, the Path Tracer's draws are its virtual texture warm-up (FHdueVirtualTextureResidency).
    const bool PathTracing = Request.mode == HDUE_PATH_TRACED && (!Aov || LightingComponents(Request));
    // Debug views replace the realtime beauty only, as UE's viewport View Mode menu does.
    const bool DebugViews = !Aov && Request.mode == HDUE_REALTIME;
    FString IdError;
    if (!Session->Scene->SetIdMode(Request.aov == HDUE_AOV_PRIM_ID         ? 1
                                   : Request.aov == HDUE_AOV_INSTANCE_ID   ? 2
                                   : DebugViews && Session->DebugWireframe ? 3
                                                                           : 0,
                                   IdError))
        UE_LOG(LogTemp, Error, TEXT("hdUE: %s"), *IdError);
    // Interactive realtime navigation renders at r.HdUE.InteractiveScreenPercentage (50), upsampled by the
    // anti-aliasing method, until requests stop for 250 ms; realtime beauty frames otherwise use r.ScreenPercentage
    // (100).
    const bool Moving = IsInteractive() && CVarInteractiveResolution.GetValueOnGameThread() && !PathTracing && !Aov &&
                        FPlatformTime::Seconds() - Session->RequestedAt < 0.25;
    const float ScreenFraction =
        PathTracing || Aov ? 1.f
        : Moving           ? FMath::Clamp(CVarInteractiveScreenPercentage.GetValueOnGameThread() / 100.f, .1f, 1.f)
                           : ViewFraction(*Session);
    // Every readback slot busy: a frame drawn now could never be read back and would only queue GPU work ahead of the
    // frames that can (adding latency).
    if (IsInteractive() && Session->InFlight.Num() >= FSession::ReadbackSlots) return;
    if (Session->Preparing) {
        const auto Residency = Session->Residency;
        ENQUEUE_RENDER_COMMAND(HduePrepareResidency)(
            [Residency](FRHICommandListImmediate& Commands) { Residency->Update(Commands); });
    }
    const EViewModeIndex ViewMode = DebugViews ? Session->DebugView : VMI_Lit;
    auto* Resource = Session->Target->GameThread_GetRenderTargetResource();
    FSceneViewFamilyContext Family(
        FSceneViewFamily::ConstructionValues(Resource, Runtime.World->Scene,
                                             ShowFlags(*Session, PathTracing, Aov, LightingComponents(Request),
                                                       ScreenFraction, ViewMode, Request.orthographic != 0))
            .SetRealtimeUpdate(true)
            .SetResolveScene(true)
            .SetTime(FGameTime::CreateDilated(FPlatformTime::Seconds() - GStartTime, 1.0f / 60, Request.time_seconds,
                                              Request.mode == HDUE_PATH_TRACED ? 0.0f : 1.0f / 60)));
    // The tonemapper writes its tone curve as linear Rec.709, as UE does for float back buffers (SceneView.cpp) and
    // Movie Render Queue renders: into a float target it would otherwise apply gamma 2.2 and then sRGB, crushing the
    // shadows. Without the tone curve (Movie Render Queue's Disable Tone Curve, MoviePipelineRendering.cpp) the
    // tonemapper pass still grades, blooms and vignettes, and writes linear values.
    Family.SceneCaptureSource =
        Session->Tonemapper && !Session->ToneCurve && !Aov ? SCS_FinalColorHDR : SCS_FinalToneCurveHDR;
    Family.ViewMode = ViewMode;
    // As Movie Render Queue's renders (MoviePipelineImagePassBase.cpp): the virtual texture pages the feedback asks for
    // are produced in the frame that reads it, so the Path Tracer's warm-up settles in a few draws.
    Family.bOverrideVirtualTextureThrottle = PathTracing;
    // The warm-up's feedback from every pixel (Movie Render Queue's VirtualTextureFeedbackFactor override), not one per
    // r.VT.FeedbackFactor tile, so one draw requests every page the view samples.
    if (Session->Preparing) Family.VirtualTextureFeedbackFactor = 1;
    AddView(Family, *Session, PathTracing, Aov);
    // Moving frames keep full-resolution buffers (UE's dynamic resolution: the upper bound is the largest fraction);
    // other frames bound at their own fraction, as UE's game viewport does with r.ScreenPercentage. DLSS picks its
    // quality mode from this bound (DLAA at 1) and accepts only that mode's fractions (DLAA: 0.99 to 1; NGX fails the
    // frame otherwise), so with DLSS on moving frames bound at their own fraction too, as UE's dynamic resolution
    // clamps to the upscaler's range.
    const bool FullBuffers = Moving && !CVarInt(TEXT("r.NGX.DLSS.Enable"));
    Family.SetScreenPercentageInterface(
        new FLegacyScreenPercentageDriver(Family, ScreenFraction, FullBuffers ? 1.0f : ScreenFraction));
    if (!IsInteractive() && (!PathTracing || !Session->Draws)) {
        // Movie Render Queue's flush before each frame: the textures this view uses at full resolution, and pending
        // virtual texture tiles.
        IStreamingManager::Get().UpdateResourceStreaming(Runtime.World->GetDeltaSeconds(), true);
        IStreamingManager::Get().BlockTillAllRequestsFinished();
        if (UseVirtualTexturing(GMaxRHIShaderPlatform)) {
            ENQUEUE_RENDER_COMMAND(HdueLoadVirtualTextureTiles)(
                [Module = &Renderer(),
                 FeatureLevel = Runtime.World->GetFeatureLevel()](FRHICommandListImmediate& Commands) {
                    Module->LoadPendingVirtualTextureTiles(Commands, FeatureLevel);
                });
        }
    }
    // MegaLights traces a light sample buffer of the view size / r.MegaLights.DownsampleMode x
    // r.MegaLights.NumSamplesPerPixel (twice the view at Cinematic: full resolution, 2x2 samples). Past UE's largest
    // texture UE clamps it and lights only part of the image, so, as UE raises Lumen's screen probe downsampling for
    // such views (LumenScreenProbeGather.cpp), these frames trace at half resolution (2x2, UE's Epic level), which
    // keeps the buffer within the view.
    IConsoleVariable* Downsample = PathTracing ? nullptr : FindCVar(TEXT("r.MegaLights.DownsampleMode"));
    const int32 DownsampleWas = Downsample ? Downsample->GetInt() : 2;
    const int32 Samples = CVarInt(TEXT("r.MegaLights.NumSamplesPerPixel"));
    const uint32 Max = GetMax2DTextureDimension();
    const bool Overflows =
        DownsampleWas < 2 &&
        (FMath::DivideAndRoundUp(Session->Width, DownsampleWas ? 2u : 1u) * (Samples >= 2 ? 2u : 1u) > Max ||
         Session->Height * (Samples >= 4 ? 2u : 1u) > Max);
    if (Overflows) Downsample->Set(2, ECVF_SetByCode);
    RenderAndReadBack(Session, Family, Resource, PathTracing, Aov, Moving, ScreenFraction);
    if (Overflows) Downsample->Set(DownsampleWas, ECVF_SetByCode);
}

void PollReadback(const TSharedPtr<FSession, ESPMode::ThreadSafe>& Session,
                  const TSharedPtr<FReadbackJob, ESPMode::ThreadSafe>& Job) {
    const uint64 FrameId = Runtime.NextFrame++;
    const uint32 Width = Session->Width, Height = Session->Height;
    const auto Request = Job->Request;
    const double RequestedAt = Job->RequestedAt;
    ENQUEUE_RENDER_COMMAND(HduePollReadback)(
        [Session, Job, FrameId, Width, Height, Request, RequestedAt](FRHICommandListImmediate&) {
            const auto& Readback = Session->Readbacks[Job->Slot];
            const auto& DepthReadback = Session->DepthReadbacks[Job->Slot];
            if (Job->Complete.Load() || Job->CopiesPending.Load() || !Readback || !Readback->IsReady()) return;
            if (Job->DepthEnabled && (!DepthReadback || !DepthReadback->IsReady())) return;
            auto& GuideReadbacks = Session->GuideReadbacks[Job->Slot];
            if (Job->GuidesQueued.Load() && (!GuideReadbacks[0]->IsReady() || !GuideReadbacks[1]->IsReady())) return;
            int32 Pitch = 0, BufferHeight = 0;
            const auto* Data = static_cast<const FFloat16Color*>(Readback->Lock(Pitch, &BufferHeight));
            int32 DepthPitch = 0, DepthHeight = 0;
            const auto* DepthData =
                Job->DepthEnabled ? static_cast<const float*>(DepthReadback->Lock(DepthPitch, &DepthHeight)) : nullptr;
            const bool DepthValid =
                !Job->DepthEnabled || (DepthData && DepthPitch >= int32(Width) && DepthHeight >= int32(Height));
            if (Data && Pitch >= int32(Width) && BufferHeight >= int32(Height) && DepthValid) {
                TArray<float> Pixels = MoveTemp(Session->SparePixels);
                TArray<float> DepthPixels = MoveTemp(Session->SpareDepth);
                if (Job->DepthEnabled) DepthPixels.SetNumUninitialized(int64(Width) * Height);
                Pixels.SetNumUninitialized(int64(Width) * Height * 4);
                ParallelFor(int32(Height), [&](int32 Row) {
                    const uint32 Y = uint32(Row);
                    for (uint32 X = 0; X < Width; ++X) {
                        const auto& P = Data[uint64(Y) * Pitch + X];
                        const uint64 Index = (uint64(Y) * Width + X) * 4;
                        Pixels[Index] = P.R.GetFloat();
                        Pixels[Index + 1] = P.G.GetFloat();
                        // UE keeps 1 - coverage in scene colour alpha (r.PostProcessing.PropagateAlpha); output
                        // straight alpha.
                        Pixels[Index + 2] = P.B.GetFloat();
                        Pixels[Index + 3] = Job->Opaque ? 1.f : 1.f - P.A.GetFloat();
                        if (DepthData) {
                            const float Z = DepthData[uint64(Y) * DepthPitch + X];
                            DepthPixels[uint64(Y) * Width + X] =
                                !(Z > 0.f) || !FMath::IsFinite(Z) ? 0.f
                                : Request.orthographic
                                    ? Request.far_clip_cm - Z * (Request.far_clip_cm - Request.near_clip_cm)
                                    : Request.near_clip_cm / Z;
                        }
                    }
                });
                const double Now = FPlatformTime::Seconds();
                HdueFrameInfo Info{};
                Info.struct_size = sizeof(Info);
                Info.width = Width;
                Info.height = Height;
                Info.pixel_format = HDUE_RGBA32_FLOAT;
                Info.color_space = HDUE_SCENE_LINEAR_SRGB;
                Info.row_stride_bytes = Width * 4 * sizeof(float);
                Info.generation = Job->Generation;
                Info.frame_id = FrameId;
                Info.required_bytes = uint64(Width) * Height * 4 * sizeof(float);
                Info.completed_samples = Job->Samples;
                Info.converged = Converges(*Job);
                Info.request_to_frame_ms = (Now - RequestedAt) * 1000;
                Info.readback_ms = (Now - Job->Started) * 1000;
                // The Path Tracer's albedo and normal: averages of its samples (FloatRGBA, the view's size).
                TArray<float> Guides[2];
                for (int32 Index = 0; Job->GuidesQueued.Load() && Info.converged && Index < 2; ++Index) {
                    int32 GuidePitch = 0, GuideHeight = 0;
                    const auto* Texels =
                        static_cast<const FFloat16Color*>(GuideReadbacks[Index]->Lock(GuidePitch, &GuideHeight));
                    if (Texels && GuidePitch >= int32(Width) && GuideHeight >= int32(Height)) {
                        Guides[Index].SetNumUninitialized(int64(Width) * Height * 4);
                        ParallelFor(int32(Height), [&](int32 Row) {
                            for (uint32 X = 0; X < Width; ++X) {
                                const auto& T = Texels[uint64(Row) * GuidePitch + X];
                                float* P = &Guides[Index][(uint64(Row) * Width + X) * 4];
                                P[0] = T.R.GetFloat();
                                P[1] = T.G.GetFloat();
                                P[2] = T.B.GetFloat();
                                P[3] = 1.f;
                            }
                        });
                    }
                    if (Texels) GuideReadbacks[Index]->Unlock();
                }
                FScopeLock Lock(&Session->FrameMutex);
                if (Guides[0].Num() && Guides[1].Num()) {
                    Session->Guides[0] = MoveTemp(Guides[0]);
                    Session->Guides[1] = MoveTemp(Guides[1]);
                    Session->GuideRequest = Request;
                    Session->GuideFrame = Info;
                }
                if (Request.aov != HDUE_AOV_COLOR) {
                    Session->AovBuffers = MoveTemp(Job->Buffers);
                    // The previous AOV frame's array becomes the spare (and the depth spare stays), so the next beauty
                    // frame reuses arrays instead of page-faulting fresh ones.
                    Session->SparePixels = MoveTemp(Session->AovPixels);
                    Session->SpareDepth = MoveTemp(DepthPixels);
                    Session->AovPixels = MoveTemp(Pixels);
                    Session->AovFrame = Info;
                } else {
                    Session->SparePixels = MoveTemp(Session->Pixels);
                    Session->Pixels = MoveTemp(Pixels);
                    Session->SpareDepth = MoveTemp(Session->DepthPixels);
                    Session->DepthPixels = MoveTemp(DepthPixels);
                    Session->Frame = Info;
                    Session->MegaLightsActive = Job->MegaLightsActive;
                }
            } else {
                Job->Failed.Store(true);
            }
            if (Data) Readback->Unlock();
            if (DepthData) DepthReadback->Unlock();
            Job->Complete.Store(true);
        });
}

// The current request's frame has converged: Tick has nothing left to draw.
bool Drawn(FSession& Session) {
    FScopeLock Lock(&Session.FrameMutex);
    const auto& Current = Session.Request.aov == HDUE_AOV_COLOR ? Session.Frame : Session.AovFrame;
    return Current.generation == Session.Request.generation && Current.converged;
}
HdueResult HDUE_CALL TickPending() {
    HDUE_RETURN_UNLESS_READY();
    const auto Session = Runtime.Session;
    if (!Session || !Session->HasRequest) return HDUE_OK;
    return Session->InFlight.Num() || Session->Preparing || !Drawn(*Session) ? HDUE_PENDING : HDUE_OK;
}
HdueResult HDUE_CALL Tick() {
    HDUE_RETURN_UNLESS_READY();
    if (UELibrary_Tick() != 0) return Fail(HDUE_ENGINE_ERROR, TEXT("UELibrary_Tick failed."));
    // UE collects garbage at the end of UWorld::Tick (LevelTick.cpp), which UGameEngine::Tick skips for a world that
    // should not tick (GameEngine.cpp): the Path Tracer's, so destroyed objects stayed until the next realtime request.
    // UE's editor ticks its world every frame while its viewport path traces (LEVELTICK_ViewportsOnly,
    // EditorEngine.cpp), so its collection runs on UE's own schedule (gc.TimeBetweenPurgingPendingKillObjects); this
    // runs the same step. Collection frees only unreachable objects, so the accumulation keeps its samples.
    if (Runtime.World && !Runtime.World->ShouldTick()) GEngine->ConditionalCollectGarbage();
    const auto Session = Runtime.Session;
    if (Session) {
        Session->Scene->Assets.Tick();
        Session->Scene->Lighting->Tick();
        Session->Scene->TickConversions();
    }
    if (!Session || !Session->HasRequest) return HDUE_OK;
    // A readback in flight no longer stops drawing: waiting on it serialized every draw behind a full-frame GPU->CPU
    // copy (about 270 ms at 2048x1152), so a camera move took seconds and stalled the host's UI thread.
    // Retire finished readbacks, then poll every pending one: render commands run in order, so frames still publish
    // oldest first, and a frame no longer waits a tick per older readback.
    while (Session->InFlight.Num() && Session->InFlight[0]->Complete.Load()) {
        const bool Failed = Session->InFlight[0]->Failed.Load();
        Session->InFlight.RemoveAt(0);  // before failing: kept, it failed every later tick and nothing drew again
        if (Failed)
            return Fail(HDUE_ENGINE_ERROR,
                        TEXT("GPU color/depth readback failed, was not queued, or returned an invalid stride."));
    }
    for (const auto& Job : Session->InFlight) PollReadback(Session, Job);
    if (Session->Preparing) {
        const auto Status = Session->Residency->Status();
        if (Status.phase == HDUE_RESIDENCY_FAILED) {
            // Keep the UI and last preview alive; a newer request can recover.
            Runtime.Error = UTF8_TO_TCHAR(Status.message);
            return HDUE_OK;
        }
        if (Status.phase == HDUE_RESIDENCY_READY) {
            // Pending preview readback completed, including VT GPU uploads. Start
            // with a new view state so no preview/history can become PT samples.
            RestartAccumulation(*Session);
            Session->Preparing = false;
        }
    }
    if (Drawn(*Session)) return HDUE_OK;
    Draw(Session);
    // Past the GPU's memory budget, Windows moves allocations to system memory (DXGI's demoted memory), which the
    // process is charged for and the GPU reads slowly. UE prints this warning on the frame
    // (r.DemotedLocalMemoryWarning, SceneRendering.cpp), which no host sees offscreen: it goes to the host's console
    // instead, once per session.
    if (GDemotedLocalMemorySize && !Session->VideoMemoryWarned && CVarInt(TEXT("r.DemotedLocalMemoryWarning"))) {
        Session->VideoMemoryWarned = true;
        UE_LOG(LogTemp, Warning,
               TEXT("hdUE: Video memory has been exhausted (%.0f MB over budget). Expect extremely poor performance. A "
                    "lower resolution or quality, or fewer 2D textures (r.Streaming.PoolSize, r.VT.EnableAutoImport, "
                    "r.GlobalTextureLODBias), lowers the GPU's use."),
               double(GDemotedLocalMemorySize) / (1024 * 1024));
    }
    return HDUE_OK;
}

HdueResult HDUE_CALL PollFrame(HdueSession Handle, HdueFrameInfo* Frame) {
    const auto Session = ReadableSession(Handle);
    if (!Session || !Sized(Frame))
        return Runtime.State != HDUE_STATE_READY ? HDUE_INVALID_STATE : HDUE_INVALID_ARGUMENT;
    FScopeLock Lock(&Session->FrameMutex);
    // The newest beauty frame, possibly for an earlier request of this scene (a previous camera while navigating): the
    // caller decides from its generation whether to show it. A scene change cancels the request, and with it the frame.
    if (!Session->HasRequest || !Session->Frame.frame_id) return HDUE_PENDING;
    *Frame = Session->Frame;
    return HDUE_OK;
}

HdueResult HDUE_CALL UpsertVolume(HdueSession Handle, const HdueVolumeDesc* Desc) {
    HDUE_RETURN_UNLESS_READY();
    if (!ValidSession(Handle) || !Sized(Desc) || !Desc->id) return HDUE_INVALID_ARGUMENT;
    const uint64 Count = uint64(Desc->width) * Desc->height * Desc->depth;
    // A null density keeps the grid UE has (FHdueScene::UpsertVolume checks there is one of this size).
    if (Desc->width > 2048 || Desc->height > 2048 || Desc->depth > 2048 || Count > (uint64(1) << 28) ||
        !FMath::IsFinite(Desc->extinction_scale) || Desc->extinction_scale < 0)
        return HDUE_INVALID_ARGUMENT;
    for (double Value : Desc->transform)
        if (!FMath::IsFinite(Value)) return HDUE_INVALID_ARGUMENT;
    const auto Session = Runtime.Session;
    FString Error;
    if (!Session->Scene->UpsertVolume(*Desc, Error)) return Fail(HDUE_ENGINE_ERROR, *Error);
    Session->HasRequest = false;  // restart accumulation, as scene batches do
    return HDUE_OK;
}

HdueResult HDUE_CALL UpsertGroom(HdueSession Handle, const HdueGroomDesc* Desc) {
    HDUE_RETURN_UNLESS_READY();
    if (!ValidSession(Handle) || !Sized(Desc) || !Desc->id || !Desc->point_count || !Desc->curve_count ||
        Desc->point_count > (1u << 26) || !Desc->points || !Desc->widths_cm || !Desc->curve_point_counts)
        return HDUE_INVALID_ARGUMENT;
    uint64 Sum = 0;
    for (uint32 I = 0; I < Desc->curve_count; ++I) Sum += Desc->curve_point_counts[I];
    if (Sum != Desc->point_count) return HDUE_INVALID_ARGUMENT;
    for (uint64 I = 0; I < uint64(Desc->point_count) * 3; ++I)
        if (!FMath::IsFinite(Desc->points[I])) return HDUE_INVALID_ARGUMENT;
    if (Desc->attribute_count && !Desc->attributes)
        return Fail(HDUE_INVALID_ARGUMENT, TEXT("Groom attributes are missing."));
    if (Desc->instance_count && !Desc->instance_transforms)
        return Fail(HDUE_INVALID_ARGUMENT, TEXT("Groom instance transforms are missing."));
    // Each instance is an actor spawned on the host's UE thread (FHdueScene::UpsertGroom).
    if (Desc->instance_count > 65536)
        return Fail(HDUE_INVALID_ARGUMENT, TEXT("Too many groom instances (at most 65536)."));
    for (uint32 I = 0; I < Desc->point_count; ++I)
        if (!FMath::IsFinite(Desc->widths_cm[I])) return HDUE_INVALID_ARGUMENT;
    for (uint64 I = 0; I < uint64(Desc->instance_count) * 16; ++I)
        if (!FMath::IsFinite(Desc->instance_transforms[I])) return HDUE_INVALID_ARGUMENT;
    const auto Session = Runtime.Session;
    FString Error;
    if (!Session->Scene->UpsertGroom(*Desc, Error)) return Fail(HDUE_ENGINE_ERROR, *Error);
    Session->HasRequest = false;  // restart accumulation, as scene batches do
    return HDUE_OK;
}

HdueResult HDUE_CALL RemoveVolume(HdueSession Handle, const char* Id) {
    HDUE_RETURN_UNLESS_READY();
    if (!ValidSession(Handle) || !Id) return HDUE_INVALID_ARGUMENT;
    Runtime.Session->Scene->RemoveVolume(UTF8_TO_TCHAR(Id));
    Runtime.Session->HasRequest = false;
    return HDUE_OK;
}

HdueResult HDUE_CALL SetTransforms(HdueSession Handle, const HdueMeshTransform* Meshes, uint32 Count) {
    HDUE_RETURN_UNLESS_READY();
    if (!ValidSession(Handle) || (Count && !Meshes)) return HDUE_INVALID_ARGUMENT;
    for (uint32 Index = 0; Index < Count; ++Index) {
        const auto& Mesh = Meshes[Index];
        if (!Mesh.id || (Mesh.count && !Mesh.matrices)) return HDUE_INVALID_ARGUMENT;
        Runtime.Session->Scene->SetTransforms(UTF8_TO_TCHAR(Mesh.id), Mesh.count, Mesh.matrices);
    }
    return HDUE_OK;
}

// Console variables hdUE set, with the value each had before (a variable no longer listed gets it back) and the
// value last set (set again only when it changes: scalability groups re-apply their whole level when set).
static TMap<FString, FString> ConsoleDefaults, ConsoleValues;

static void SetConsoleVariable(const FString& Name, FString Text) {
    IConsoleVariable* CVar = IConsoleManager::Get().FindConsoleVariable(*Name);
    if (!CVar || CVar->TestFlags(ECVF_ReadOnly)) {
        UE_LOG(LogTemp, Warning, TEXT("hdUE: console variable %s skipped (%s)"), *Name,
               CVar ? TEXT("read-only") : TEXT("unknown"));
        return;
    }
    if (Text == TEXT("True") || Text == TEXT("False"))
        Text = Text == TEXT("True") ? TEXT("1") : TEXT("0");  // USD booleans
    if (const FString* Last = ConsoleValues.Find(Name); Last && *Last == Text) return;
    ConsoleValues.Add(Name, Text);
    const FString Old = CVar->GetString();
    const bool First = !ConsoleDefaults.Contains(Name);
    if (First) ConsoleDefaults.Add(Name, Old);
    CVar->Set(*Text, ECVF_SetByCode);
    if (First || CVar->GetString() != Old)
        UE_LOG(LogTemp, Log, TEXT("hdUE: console variable %s = %s (was %s)"), *Name, *CVar->GetString(), *Old);
}

static void RestoreConsoleVariables(const TSet<FString>& Kept) {
    for (auto It = ConsoleDefaults.CreateIterator(); It; ++It) {
        if (Kept.Contains(It.Key())) continue;
        if (IConsoleVariable* CVar = IConsoleManager::Get().FindConsoleVariable(*It.Key()))
            CVar->Set(*It.Value(), ECVF_SetByCode);
        UE_LOG(LogTemp, Log, TEXT("hdUE: console variable %s restored to %s"), *It.Key(), *It.Value());
        ConsoleValues.Remove(It.Key());
        It.RemoveCurrent();
    }
}

// "<view mode>[:<visualization>]", e.g. nanite:Triangles or buffer:BaseColor (the names UE's r.*.Visualize console
// variables take). View modes needing editor-only data or debug material shaders the cook leaves out are not offered.
static void SetDebugView(FSession& Session, const FString& Text) {
    static const TMap<FString, TPair<EViewModeIndex, FName FSceneView::*>> Modes{
        {TEXT("off"), {VMI_Lit, nullptr}},
        {TEXT("unlit"), {VMI_Unlit, nullptr}},
        {TEXT("lightingOnly"), {VMI_LightingOnly, nullptr}},
        {TEXT("detailLighting"), {VMI_Lit_DetailLighting, nullptr}},
        {TEXT("reflections"), {VMI_ReflectionOverride, nullptr}},
        {TEXT("lightComplexity"), {VMI_LightComplexity, nullptr}},
        // UE's own Wireframe view mode draws nothing here: it needs AllowDebugViewmodes() (false in a cooked runtime)
        // for its material and its per-mesh wireframe flag. A material with UE's Wireframe flag draws the same lines.
        {TEXT("wireframe"), {VMI_Unlit, nullptr}},
        {TEXT("buffer"), {VMI_VisualizeBuffer, &FSceneView::CurrentBufferVisualizationMode}},
        {TEXT("nanite"), {VMI_VisualizeNanite, &FSceneView::CurrentNaniteVisualizationMode}},
        {TEXT("lumen"), {VMI_VisualizeLumen, &FSceneView::CurrentLumenVisualizationMode}},
        {TEXT("vsm"), {VMI_VisualizeVirtualShadowMap, &FSceneView::CurrentVirtualShadowMapVisualizationMode}}};
    FString Kind = Text, Name;
    Text.Split(TEXT(":"), &Kind, &Name);
    const auto* Mode = Modes.Find(Kind);
    if (!Mode) UE_LOG(LogTemp, Warning, TEXT("hdUE: debug view '%s' skipped (unknown view mode)"), *Text);
    Session.DebugView = Mode ? Mode->Key : VMI_Lit;
    Session.DebugMember = Mode ? Mode->Value : nullptr;
    Session.DebugName = Name.IsEmpty() ? NAME_None : FName(*Name);
    Session.DebugWireframe = Kind == TEXT("wireframe");
    // Cooked runtimes skip FBufferVisualizationData (AllowDebugViewmodes() is false without r.ForceDebugViewModes,
    // which would cook debug shaders for every material): its buffer materials are blended in as post-process materials
    // instead.
    FString Entry, Path;
    Session.DebugMaterial.Reset(
        Kind == TEXT("buffer") &&
                GConfig->GetString(TEXT("Engine.BufferVisualizationMaterials"), *Name, Entry, GEngineIni) &&
                FParse::Value(*Entry, TEXT("Material="), Path)
            ? LoadObject<UMaterialInterface>(nullptr, *Path)
            : nullptr);
    if (Kind == TEXT("buffer") && !Session.DebugMaterial)
        UE_LOG(LogTemp, Warning, TEXT("hdUE: debug view '%s' skipped (no cooked buffer material)"), *Text);
}

// A texture property set to an image file rather than a cooked path, imported as UE's texture defaults would: 8-bit
// files sRGB, float files linear, a UTextureCube made from a lat-long panorama as UE's texture build makes one (with
// box-filtered mips). Imported again only when the file's time or size changes; a failed import is remembered too.
static UTexture* PostProcessTexture(FSession& Session, const FString& Name, const FString& File, UClass* Class) {
    const FFileStatData Stat = IFileManager::Get().GetStatData(*File);
    auto& Entry = Session.PostProcessTextures.FindOrAdd(Name);
    if (Entry.File == File && Entry.Modified == Stat.ModificationTime && Entry.Size == Stat.FileSize)
        return Entry.Texture.Get();
    Entry = {File, Stat.ModificationTime, Stat.FileSize, nullptr};
    FImage Image;
    if (!Stat.bIsValid || !FImageUtils::LoadImage(*File, Image) || Image.SizeX < 2 || Image.SizeY < 2) {
        UE_LOG(LogTemp, Warning, TEXT("hdUE: post-process setting %s: cannot read the image '%s'"), *Name, *File);
        return nullptr;
    }
    UE_LOG(LogTemp, Log, TEXT("hdUE: post-process setting %s imports '%s' (%dx%d)"), *Name, *File, Image.SizeX,
           Image.SizeY);
    if (Class->IsChildOf(UTextureCube::StaticClass())) {
        Image.ChangeFormat(ERawImageFormat::RGBA32F, EGammaSpace::Linear);
        const auto* Pixels = reinterpret_cast<const FLinearColor*>(Image.RawData.GetData());
        const auto Read = [&](int32 X, int32 Y) { return Pixels[int64(Y) * Image.SizeX + X]; };
        const int32 Extent = FMath::Min(1 << FMath::FloorLog2(Image.SizeX / 2), 2048);
        UTextureCube* Cube = UTextureCube::CreateTransient(Extent, Extent, PF_FloatRGBA);
        auto* Data = Cube->GetPlatformData();
        TArray<FFloat16Color> Faces;
        Faces.SetNumUninitialized(int64(6) * Extent * Extent);
        // TextureCompressorModule's GenerateBaseCubeMipFromLongitudeLatitude2D: face texel -> direction -> long-lat.
        ParallelFor(6, [&](int32 Face) {
            for (int32 Y = 0; Y < Extent; ++Y)
                for (int32 X = 0; X < Extent; ++X) {
                    const double U = (X + .5) / Extent * 2 - 1, V = (Y + .5) / Extent * 2 - 1;
                    const FVector S = FVector(U, V, 1).GetSafeNormal();
                    const FVector D[] = {{S.Z, -S.Y, -S.X}, {-S.Z, -S.Y, S.X}, {S.X, S.Z, S.Y},
                                         {S.X, -S.Z, -S.Y}, {S.X, -S.Y, S.Z},  {-S.X, -S.Y, -S.Z}};
                    const FVector W(D[Face].X, D[Face].Z, D[Face].Y);
                    const double LX = (1 + FMath::Atan2(W.X, -W.Z) / UE_DOUBLE_PI) / 2 * Image.SizeX;
                    const double LY = FMath::Acos(FMath::Clamp(W.Y, -1., 1.)) / UE_DOUBLE_PI * Image.SizeY;
                    const int32 X0 = FMath::Clamp(int32(LX), 0, Image.SizeX - 1),
                                Y0 = FMath::Clamp(int32(LY), 0, Image.SizeY - 1);
                    const int32 X1 = (X0 + 1) % Image.SizeX, Y1 = FMath::Min(Y0 + 1, Image.SizeY - 1);
                    const float FX = float(LX - X0), FY = float(LY - Y0);
                    auto Color = FMath::Lerp(FMath::Lerp(Read(X0, Y0), Read(X1, Y0), FX),
                                             FMath::Lerp(Read(X0, Y1), Read(X1, Y1), FX), FY);
                    Color.A = 1;
                    Faces[(int64(Face) * Extent + Y) * Extent + X] = FFloat16Color(Color);
                }
        });
        // ponytail: box-filtered mips, not UE's angular filter (TMGS_Angular); the diffuse lookup is a little sharper.
        for (int32 Size = Extent, Level = 0; Size >= 1; Size /= 2, ++Level) {
            if (Level) {
                TArray<FFloat16Color> Down;
                Down.SetNumUninitialized(int64(6) * Size * Size);
                const int32 Up = Size * 2;
                for (int32 Face = 0; Face < 6; ++Face)
                    for (int32 Y = 0; Y < Size; ++Y)
                        for (int32 X = 0; X < Size; ++X) {
                            const auto At = [&](int32 DX, int32 DY) {
                                return FLinearColor(Faces[(int64(Face) * Up + Y * 2 + DY) * Up + X * 2 + DX]);
                            };
                            Down[(int64(Face) * Size + Y) * Size + X] =
                                FFloat16Color((At(0, 0) + At(1, 0) + At(0, 1) + At(1, 1)) * .25f);
                        }
                Faces = MoveTemp(Down);
                Data->Mips.Add(new FTexture2DMipMap(Size, Size, 1));
            }
            auto& Mip = Data->Mips[Level];
            Mip.BulkData.Lock(LOCK_READ_WRITE);
            FMemory::Memcpy(Mip.BulkData.Realloc(Faces.Num() * sizeof(FFloat16Color)), Faces.GetData(),
                            Faces.Num() * sizeof(FFloat16Color));
            Mip.BulkData.Unlock();
        }
        Cube->SRGB = false;
        Cube->NeverStream = true;
        Cube->CompressionSettings = TC_HDR;
        Cube->UpdateResource();
        Entry.Texture.Reset(Cube);
        return Cube;
    }
    if (!Class->IsChildOf(UTexture2D::StaticClass()) && Class != UTexture::StaticClass()) return nullptr;
    // A 2D texture as is: the GPU's limit applies (cubemaps above are resampled to at most 2048 per face).
    if (uint32(Image.SizeX) > GetMax2DTextureDimension() || uint32(Image.SizeY) > GetMax2DTextureDimension()) {
        UE_LOG(LogTemp, Warning,
               TEXT("hdUE: post-process setting %s: cannot read the image '%s' (%dx%d, above the GPU's limit %u)"),
               *Name, *File, Image.SizeX, Image.SizeY, GetMax2DTextureDimension());
        return nullptr;
    }
    ERawImageFormat::Type Raw;
    const EPixelFormat Format = FImageCoreUtils::GetPixelFormatForRawImageFormat(Image.Format, &Raw);
    UTexture2D* Texture = UTexture2D::CreateTransient(Image.SizeX, Image.SizeY, Format);
    if (!Texture) return nullptr;
    auto& Mip = Texture->GetPlatformData()->Mips[0];
    FImageCore::CopyImage(
        Image, FImageView(Mip.BulkData.Lock(LOCK_READ_WRITE), Image.SizeX, Image.SizeY, 1, Raw, Image.GammaSpace));
    Mip.BulkData.Unlock();
    Texture->SRGB = Image.GammaSpace != EGammaSpace::Linear;
    Texture->NeverStream = true;
    Texture->Filter = TF_Bilinear;
    // Film grain tiles over the frame; the others (LUT strip, masks, kernels, shapes) are read edge to edge.
    Texture->AddressX = Texture->AddressY = Name == TEXT("FilmGrainTexture") ? TA_Wrap : TA_Clamp;
    if (Name == TEXT("ColorGradingLUT")) Texture->LODGroup = TEXTUREGROUP_ColorLookupTable;
    Texture->UpdateResource();
    Entry.Texture.Reset(Texture);
    return Texture;
}

// The scene components set_post_process places by name (Prefix True, Prefix:<Property> values), one each, as the
// actors a UE level places.
static UClass* SceneComponentClass(const FString& Prefix) {
    if (Prefix == TEXT("HeightFog")) return UExponentialHeightFogComponent::StaticClass();
    if (Prefix == TEXT("SkyAtmosphere")) return USkyAtmosphereComponent::StaticClass();
    if (Prefix == TEXT("VolumetricCloud")) return UVolumetricCloudComponent::StaticClass();
    return nullptr;
}
// Rebuilt only when its values change, so volumetric fog and clouds keep their temporal history from frame to frame.
static void SetSceneComponent(FSession& Session, const FString& Prefix, UClass* Class, bool Enabled,
                              TArray<TPair<FString, FString>> Values) {
    auto& Component = Session.SceneComponents.FindOrAdd(Prefix);
    if (Enabled == Component.Actor.IsValid() && Values == Component.Values) return;
    if (Component.Actor.IsValid()) Component.Actor->Destroy();
    Component.Actor = nullptr;
    Component.Values = MoveTemp(Values);
    if (!Enabled) return;
    AActor* Actor = Runtime.World->SpawnActor<AActor>();
    auto* Scene = NewObject<USceneComponent>(Actor, Class);
    Scene->SetMobility(EComponentMobility::Movable);
    for (const auto& Value : Component.Values) {
        // <Struct>:<Field> sets one field of a struct property (SecondFogData:FogDensity), as UE's Details panel
        // expands it.
        FString Name = Value.Key, Field;
        if (FString Struct; Value.Key.Split(TEXT(":"), &Struct, &Field)) Name = Struct;
        FProperty* Property = Class->FindPropertyByName(*Name);
        void* Container = Scene;
        if (HdueSceneEditable(Property) && !Field.IsEmpty()) {  // both the struct and its field must be editable
            const auto* Struct = CastField<FStructProperty>(Property);
            Container = Struct ? Struct->ContainerPtrToValuePtr<void>(Scene) : nullptr;
            Property = Struct ? Struct->Struct->FindPropertyByName(*Field) : nullptr;
        }
        if (!HdueSceneEditable(Property) || !ImportPropertyValue(Property, Value.Value, Container))
            UE_LOG(LogTemp, Warning, TEXT("hdUE: %s setting %s = '%s' skipped (unknown property or value)"), *Prefix,
                   *Value.Key, *Value.Value);
    }
    Actor->SetRootComponent(Scene);
    Actor->AddInstanceComponent(Scene);
    Scene->RegisterComponent();
    Component.Actor = Actor;
}
// UE's Sky Atmosphere lights the scene (Lumen) and reaches the Path Tracer through a Sky Light with real-time capture,
// as UE's docs require and its default level has. A DomeLight's own sky light takes its place: a scene's environment
// wins.
static void UpdateSkyCapture(FSession& Session) {
    const auto* Sky = Session.SceneComponents.Find(TEXT("SkyAtmosphere"));
    const bool Capture = Sky && Sky->Actor.IsValid() && !Session.Scene->Lighting->HasDome();
    SetSceneComponent(Session, TEXT("SkyLight"), USkyLightComponent::StaticClass(), Capture,
                      {{TEXT("bRealTimeCapture"), TEXT("True")}});
}

// upsert_local_fog_volume: rebuilt on every upsert (the delegate sends a volume only when it changed), with its
// properties set before it registers.
HdueResult HDUE_CALL UpsertLocalFogVolume(HdueSession Handle, const HdueLocalFogVolumeDesc* Desc) {
    HDUE_RETURN_UNLESS_READY();
    if (!ValidSession(Handle) || !Sized(Desc) || !Desc->id || (Desc->count && (!Desc->names || !Desc->values)))
        return HDUE_INVALID_ARGUMENT;
    for (double Value : Desc->transform)
        if (!FMath::IsFinite(Value)) return HDUE_INVALID_ARGUMENT;
    for (uint32 Index = 0; Index < Desc->count; ++Index)
        if (!Desc->names[Index] || !Desc->values[Index]) return HDUE_INVALID_ARGUMENT;
    const auto Session = Runtime.Session;
    const FString Id = UTF8_TO_TCHAR(Desc->id);
    if (const auto* Old = Session->PlacedActors.Find(Id); Old && Old->IsValid()) (*Old)->Destroy();
    Session->PlacedActors.Remove(Id);
    Session->HasRequest = false;  // restart accumulation, as scene batches do
    if (!Desc->visible) return HDUE_OK;
    AActor* Actor = Runtime.World->SpawnActor<AActor>();
    auto* Fog = NewObject<ULocalFogVolumeComponent>(Actor);
    for (uint32 Index = 0; Index < Desc->count; ++Index) {
        const FString Name = UTF8_TO_TCHAR(Desc->names[Index]), Text = UTF8_TO_TCHAR(Desc->values[Index]);
        FProperty* Property = ULocalFogVolumeComponent::StaticClass()->FindPropertyByName(*Name);
        if (!HdueSceneEditable(Property) || !ImportPropertyValue(Property, Text, Fog))
            UE_LOG(LogTemp, Warning,
                   TEXT("hdUE: local fog volume setting %s = '%s' skipped (unknown property or value)"), *Name, *Text);
    }
    FMatrix Matrix;
    for (int R = 0; R < 4; ++R)
        for (int C = 0; C < 4; ++C) Matrix.M[R][C] = Desc->transform[R * 4 + C];
    Actor->SetRootComponent(Fog);
    Actor->AddInstanceComponent(Fog);
    Fog->SetWorldTransform(FTransform(Matrix));
    Fog->RegisterComponent();
    FString Properties;
    for (uint32 Index = 0; Index < Desc->count; ++Index)
        Properties += FString::Printf(TEXT(" %hs=%hs"), Desc->names[Index], Desc->values[Index]);
    UE_LOG(LogTemp, Log, TEXT("hdUE: local fog volume %s at %s:%s"), *Id, *Fog->GetComponentTransform().ToString(),
           *Properties);
    Session->PlacedActors.Add(Id, Actor);
    return HDUE_OK;
}

// One FPostProcessSettings property from its text, with its bOverride_ flag set (UE blends only overridden ones).
static bool ImportPostProcessSetting(FPostProcessSettings& Settings, const FString& Name, const FString& Text) {
    FProperty* Property = FPostProcessSettings::StaticStruct()->FindPropertyByName(*Name);
    if (!HdueSceneEditable(Property) || Name.StartsWith(TEXT("bOverride_")) ||
        !ImportPropertyValue(Property, Text, &Settings))
        return false;
    if (auto* Override = CastField<FBoolProperty>(
            FPostProcessSettings::StaticStruct()->FindPropertyByName(*(TEXT("bOverride_") + Name))))
        Override->SetPropertyValue_InContainer(&Settings, true);
    return true;
}

// A post-process material (a cooked path) added to the settings' blendables, kept loaded by Materials.
static void AddPostProcessMaterial(FPostProcessSettings& Settings,
                                   TArray<TStrongObjectPtr<UMaterialInterface>>& Materials, const FString& Path) {
    auto* Material = Path.IsEmpty() ? nullptr : LoadObject<UMaterialInterface>(nullptr, *Path);
    if (!Material || !Material->GetMaterial() || Material->GetMaterial()->MaterialDomain != MD_PostProcess) {
        UE_LOG(LogTemp, Warning,
               TEXT("hdUE: post-process material '%s' skipped (missing or not a post-process material)"), *Path);
        return;
    }
    Materials.Emplace(Material);
    Settings.WeightedBlendables.Array.Add(FWeightedBlendable(1.f, Material));
}

// upsert_post_process_volume: an actor with a box (the volume's bounds, as APostProcessVolume's brush: no collision,
// but a physics state for UPostProcessComponent's distance queries) and a UPostProcessComponent attached to it, which
// registers with the world's post-process volumes; ApplyPostProcess blends them with UE's own
// UWorld::AddPostProcessingSettings. Rebuilt on every upsert, as local fog volumes. Texture settings take cooked paths
// (image files are imported for the render settings only).
HdueResult HDUE_CALL UpsertPostProcessVolume(HdueSession Handle, const HduePostProcessVolumeDesc* Desc) {
    HDUE_RETURN_UNLESS_READY();
    if (!ValidSession(Handle) || !Sized(Desc) || !Desc->id || (Desc->count && (!Desc->names || !Desc->values)))
        return HDUE_INVALID_ARGUMENT;
    for (double Value : Desc->transform)
        if (!FMath::IsFinite(Value)) return HDUE_INVALID_ARGUMENT;
    for (uint32 Index = 0; Index < Desc->count; ++Index)
        if (!Desc->names[Index] || !Desc->values[Index]) return HDUE_INVALID_ARGUMENT;
    const auto Session = Runtime.Session;
    const FString Id = UTF8_TO_TCHAR(Desc->id);
    if (const auto* Old = Session->PlacedActors.Find(Id); Old && Old->IsValid()) (*Old)->Destroy();
    Session->PlacedActors.Remove(Id);
    Session->HasRequest = false;  // restart accumulation, as scene batches do
    if (!Desc->visible) return HDUE_OK;
    AActor* Actor = Runtime.World->SpawnActor<AActor>();
    auto* Box = NewObject<UBoxComponent>(Actor);
    Box->SetBoxExtent(FVector(100.0), false);
    Box->SetCollisionProfileName(UCollisionProfile::NoCollision_ProfileName);
    Box->bAlwaysCreatePhysicsState = true;
    Box->SetMobility(EComponentMobility::Movable);
    Actor->SetRootComponent(Box);
    Actor->AddInstanceComponent(Box);
    auto* Volume = NewObject<UPostProcessComponent>(Actor);
    Volume->bUnbound = false;  // APostProcessVolume's default (UPostProcessComponent's is unbound)
    FString Properties;
    for (uint32 Index = 0; Index < Desc->count; ++Index) {
        const FString Name = UTF8_TO_TCHAR(Desc->names[Index]), Text = UTF8_TO_TCHAR(Desc->values[Index]);
        Properties += FString::Printf(TEXT(" %s=%s"), *Name, *Text);
        bool Done = false;
        if (Name == TEXT("Settings:Materials")) {
            TArray<FString> Paths;
            Text.ParseIntoArrayWS(Paths);
            TArray<TStrongObjectPtr<UMaterialInterface>> Loaded;  // the component's settings reference them
            for (const FString& Path : Paths) AddPostProcessMaterial(Volume->Settings, Loaded, Path);
            Done = true;
        } else if (Name.StartsWith(TEXT("Settings:"))) {
            Done = ImportPostProcessSetting(Volume->Settings, Name.RightChop(9), Text);
        } else if (FProperty* Property = UPostProcessComponent::StaticClass()->FindPropertyByName(*Name);
                   HdueSceneEditable(Property) && Name != TEXT("Settings")) {
            Done = ImportPropertyValue(Property, Text, Volume);
        }
        if (!Done)
            UE_LOG(LogTemp, Warning,
                   TEXT("hdUE: post-process volume setting %s = '%s' skipped (unknown property or value)"), *Name,
                   *Text);
    }
    FMatrix Matrix;
    for (int R = 0; R < 4; ++R)
        for (int C = 0; C < 4; ++C) Matrix.M[R][C] = Desc->transform[R * 4 + C];
    Box->SetWorldTransform(FTransform(Matrix));
    Box->RegisterComponent();
    Volume->SetupAttachment(Box);
    Actor->AddInstanceComponent(Volume);
    Volume->RegisterComponent();
    UE_LOG(LogTemp, Log, TEXT("hdUE: post-process volume %s at %s:%s"), *Id, *Box->GetComponentTransform().ToString(),
           *Properties);
    Session->PlacedActors.Add(Id, Actor);
    return HDUE_OK;
}

// upsert_decal: an actor with a UDecalComponent (100 cm half-size box, projecting along its local X), its properties
// set by reflection before it registers; rebuilt on every upsert, as the other placed actors.
HdueResult HDUE_CALL UpsertDecal(HdueSession Handle, const HdueDecalDesc* Desc) {
    HDUE_RETURN_UNLESS_READY();
    if (!ValidSession(Handle) || !Sized(Desc) || !Desc->id || (Desc->count && (!Desc->names || !Desc->values)))
        return HDUE_INVALID_ARGUMENT;
    for (double Value : Desc->transform)
        if (!FMath::IsFinite(Value)) return HDUE_INVALID_ARGUMENT;
    for (uint32 Index = 0; Index < Desc->count; ++Index)
        if (!Desc->names[Index] || !Desc->values[Index]) return HDUE_INVALID_ARGUMENT;
    const auto Session = Runtime.Session;
    const FString Id = UTF8_TO_TCHAR(Desc->id);
    if (const auto* Old = Session->PlacedActors.Find(Id); Old && Old->IsValid()) (*Old)->Destroy();
    Session->PlacedActors.Remove(Id);
    Session->HasRequest = false;  // restart accumulation, as scene batches do
    if (!Desc->visible) return HDUE_OK;
    AActor* Actor = Runtime.World->SpawnActor<AActor>();
    auto* Decal = NewObject<UDecalComponent>(Actor);
    Decal->DecalSize = FVector(100.0);
    FString Properties;
    for (uint32 Index = 0; Index < Desc->count; ++Index) {
        const FString Name = UTF8_TO_TCHAR(Desc->names[Index]), Text = UTF8_TO_TCHAR(Desc->values[Index]);
        Properties += FString::Printf(TEXT(" %s=%s"), *Name, *Text);
        FProperty* Property = UDecalComponent::StaticClass()->FindPropertyByName(*Name);
        if (!HdueSceneEditable(Property) || Name == TEXT("DecalSize") || !ImportPropertyValue(Property, Text, Decal))
            UE_LOG(LogTemp, Warning, TEXT("hdUE: decal setting %s = '%s' skipped (unknown property or value)"), *Name,
                   *Text);
    }
    // Its material as an instance, so set_material_parameters reaches its parameters (a Substrate Builder decal
    // material's values and live edits), as a mesh's; only UE's Deferred Decal domain draws as a decal.
    Session->DecalMaterials.Remove(Id);
    if (UMaterialInterface* Material = Decal->GetDecalMaterial()) {
        if (!Material->GetMaterial() || Material->GetMaterial()->MaterialDomain != MD_DeferredDecal) {
            UE_LOG(LogTemp, Warning, TEXT("hdUE: decal %s material %s is not a Deferred Decal material; skipped"), *Id,
                   *Material->GetPathName());
            Decal->SetDecalMaterial(nullptr);
        } else {
            auto* Instance = UMaterialInstanceDynamic::Create(Material, Decal);
            Decal->SetDecalMaterial(Instance);
            Session->DecalMaterials.Add(Id, Instance);
        }
    }
    FMatrix Matrix;
    for (int R = 0; R < 4; ++R)
        for (int C = 0; C < 4; ++C) Matrix.M[R][C] = Desc->transform[R * 4 + C];
    Actor->SetRootComponent(Decal);
    Actor->AddInstanceComponent(Decal);
    Decal->SetWorldTransform(FTransform(Matrix));
    Decal->RegisterComponent();
    UE_LOG(LogTemp, Log, TEXT("hdUE: decal %s at %s:%s"), *Id, *Decal->GetComponentTransform().ToString(), *Properties);
    Session->PlacedActors.Add(Id, Actor);
    return HDUE_OK;
}

HdueResult HDUE_CALL SetPostProcess(HdueSession Handle, const HduePostProcessDesc* Desc) {
    HDUE_RETURN_UNLESS_READY();
    if (!ValidSession(Handle) || !Sized(Desc) || (Desc->count && (!Desc->names || !Desc->values)) ||
        (Desc->material_count && !Desc->materials))
        return HDUE_INVALID_ARGUMENT;
    FPostProcessSettings Settings;
    TSet<FString> Variables;
    FString DebugView = TEXT("off");
    const auto Session = Runtime.Session;
    TSet<FString> Files;  // texture properties set to image files this call
    TMap<FString, TPair<bool, TArray<TPair<FString, FString>>>> Components;  // by prefix: enabled, values
    // FPostProcessSettings starts with every bOverride_ set to false only after this reset.
    for (TFieldIterator<FBoolProperty> Flag(FPostProcessSettings::StaticStruct()); Flag; ++Flag)
        if (Flag->GetName().StartsWith(TEXT("bOverride_"))) Flag->SetPropertyValue_InContainer(&Settings, false);
    for (uint32 Index = 0; Index < Desc->count; ++Index) {
        if (!Desc->names[Index] || !Desc->values[Index]) return HDUE_INVALID_ARGUMENT;
        const FString Name = UTF8_TO_TCHAR(Desc->names[Index]), Text = UTF8_TO_TCHAR(Desc->values[Index]);
        if (Name == TEXT("DebugView")) {
            DebugView = Text;
            continue;
        }
        if (SceneComponentClass(Name)) {
            Components.FindOrAdd(Name).Key = Text == TEXT("True") || Text == TEXT("1");
            continue;
        }
        if (FString Prefix, Property; Name.Split(TEXT(":"), &Prefix, &Property) && SceneComponentClass(Prefix)) {
            Components.FindOrAdd(Prefix).Value.Emplace(Property, Text);
            continue;
        }
        if (Name.Contains(TEXT("."))) {
            SetConsoleVariable(Name, Text);
            Variables.Add(Name);
            continue;
        }
        FProperty* Property = FPostProcessSettings::StaticStruct()->FindPropertyByName(*Name);
        auto* Override = CastField<FBoolProperty>(
            FPostProcessSettings::StaticStruct()->FindPropertyByName(*(TEXT("bOverride_") + Name)));
        // A texture property takes an image file too: anything that is not a cooked path (/Game/..., /Engine/...).
        // A non-editable one falls through to ImportPostProcessSetting, which refuses it with a warning.
        const auto* Object = HdueSceneEditable(Property) ? CastField<FObjectPropertyBase>(Property) : nullptr;
        if (Object && Object->PropertyClass->IsChildOf(UTexture::StaticClass()) && !Text.IsEmpty() &&
            (!Text.StartsWith(TEXT("/")) || FPaths::FileExists(Text))) {
            Files.Add(Name);
            if (UTexture* Texture = PostProcessTexture(*Session, Name, Text, Object->PropertyClass)) {
                Object->SetObjectPropertyValue_InContainer(&Settings, Texture);
                if (Override) Override->SetPropertyValue_InContainer(&Settings, true);
            }
            continue;
        }
        if (!ImportPostProcessSetting(Settings, Name, Text))
            UE_LOG(LogTemp, Warning, TEXT("hdUE: post-process setting %s = '%s' skipped (unknown property or value)"),
                   *Name, *Text);
    }
    TArray<TStrongObjectPtr<UMaterialInterface>> Materials;
    for (uint32 Index = 0; Index < Desc->material_count; ++Index)
        AddPostProcessMaterial(Settings, Materials,
                               Desc->materials[Index] ? UTF8_TO_TCHAR(Desc->materials[Index]) : TEXT(""));
    RestoreConsoleVariables(Variables);
    for (auto It = Session->PostProcessTextures.CreateIterator(); It; ++It)
        if (!Files.Contains(It.Key())) It.RemoveCurrent();  // no longer set from a file
    SetDebugView(*Session, DebugView);
    for (const TCHAR* Prefix : {TEXT("HeightFog"), TEXT("SkyAtmosphere"), TEXT("VolumetricCloud")}) {
        auto* Component = Components.Find(Prefix);
        SetSceneComponent(*Session, Prefix, SceneComponentClass(Prefix), Component && Component->Key,
                          Component ? MoveTemp(Component->Value) : TArray<TPair<FString, FString>>());
    }
    UpdateSkyCapture(*Session);
    Session->PostProcess = MoveTemp(Settings);
    Session->PostProcessMaterials = MoveTemp(Materials);
    Session->Tonemapper = Desc->tonemapper != 0;
    Session->ToneCurve = Desc->tonemapper != 2;
    Session->ExposureStops = Desc->exposure_stops;
    return HDUE_OK;
}

HdueResult HDUE_CALL PollAov(HdueSession Handle, HdueFrameInfo* Frame) {
    const auto Session = ReadableSession(Handle);
    if (!Session || !Sized(Frame))
        return Runtime.State != HDUE_STATE_READY ? HDUE_INVALID_STATE : HDUE_INVALID_ARGUMENT;
    FScopeLock Lock(&Session->FrameMutex);
    if (!Session->HasRequest || Session->Request.aov == HDUE_AOV_COLOR || !Session->AovFrame.frame_id ||
        Session->AovFrame.generation != Session->Request.generation)
        return HDUE_PENDING;
    *Frame = Session->AovFrame;
    return HDUE_OK;
}

// set_aov_buffers: a [Engine.BufferVisualizationMaterials] key (BaseColor, WorldNormal, ...; cooked runtimes keep the
// materials, as debug views use them) or a material path.
HdueResult HDUE_CALL SetBuffers(HdueSession Handle, const char* const* Names, uint32 Count) {
    HDUE_RETURN_UNLESS_READY();
    if (!ValidSession(Handle) || (Count && !Names) || Count > 64) return HDUE_INVALID_ARGUMENT;
    TArray<TStrongObjectPtr<UMaterialInterface>> Materials;
    for (uint32 Index = 0; Index < Count; ++Index) {
        const FString Name = UTF8_TO_TCHAR(Names[Index] ? Names[Index] : "");
        FString Entry, Path = Name;
        if (!Name.StartsWith(TEXT("/")) &&
            (!GConfig->GetString(TEXT("Engine.BufferVisualizationMaterials"), *Name, Entry, GEngineIni) ||
             !FParse::Value(*Entry, TEXT("Material="), Path)))
            return Fail(HDUE_INVALID_ARGUMENT, *FString::Printf(TEXT("Unknown buffer visualization %s."), *Name));
        auto* Material = LoadObject<UMaterialInterface>(nullptr, *Path.TrimQuotes());
        if (!Material || Materials.ContainsByPredicate([&](const auto& Other) { return Other.Get() == Material; }))
            return Fail(HDUE_INVALID_ARGUMENT,
                        *FString::Printf(TEXT("Buffer visualization %s is missing or repeated."), *Name));
        Materials.Emplace(Material);
    }
    Runtime.Session->BufferMaterials = MoveTemp(Materials);
    return HDUE_OK;
}

HdueResult HDUE_CALL CopyBuffer(HdueSession Handle, uint64 FrameId, uint32 Index, void* Pixels, uint64 Capacity) {
    const auto Session = ReadableSession(Handle);
    if (!Session || !Pixels) return Runtime.State != HDUE_STATE_READY ? HDUE_INVALID_STATE : HDUE_INVALID_ARGUMENT;
    FScopeLock Lock(&Session->FrameMutex);
    if (!FrameId || FrameId != Session->AovFrame.frame_id || Session->Request.aov != HDUE_AOV_BUFFERS)
        return HDUE_STALE_FRAME;
    if (Index >= uint32(Session->AovBuffers.Num())) return HDUE_INVALID_ARGUMENT;
    const auto& Buffer = Session->AovBuffers[Index];
    // Not read back at the frame's size (no pipe output). Any thread may call: Runtime.Error is not set.
    if (uint64(Buffer.Num()) * sizeof(float) != Session->AovFrame.required_bytes) return HDUE_ENGINE_ERROR;
    if (Capacity < Session->AovFrame.required_bytes) return HDUE_BUFFER_TOO_SMALL;
    FMemory::Memcpy(Pixels, Buffer.GetData(), Session->AovFrame.required_bytes);
    return HDUE_OK;
}

HdueResult HDUE_CALL CopyFrame(HdueSession Handle, uint64 FrameId, void* Buffer, uint64 Capacity) {
    const auto Session = ReadableSession(Handle);
    if (!Session || !Buffer) return Runtime.State != HDUE_STATE_READY ? HDUE_INVALID_STATE : HDUE_INVALID_ARGUMENT;
    FScopeLock Lock(&Session->FrameMutex);
    if (Session->HasRequest && FrameId && FrameId == Session->AovFrame.frame_id &&
        Session->AovFrame.generation == Session->Request.generation) {
        if (Capacity < Session->AovFrame.required_bytes) return HDUE_BUFFER_TOO_SMALL;
        FMemory::Memcpy(Buffer, Session->AovPixels.GetData(), Session->AovFrame.required_bytes);
        return HDUE_OK;
    }
    if (!Session->HasRequest || !FrameId || FrameId != Session->Frame.frame_id) return HDUE_STALE_FRAME;
    if (Capacity < Session->Frame.required_bytes) return HDUE_BUFFER_TOO_SMALL;
    // A 1080p RGBA float frame is 33 MB: copy it in parallel chunks.
    const uint64 Bytes = Session->Frame.required_bytes, Chunk = 1 << 20;
    ParallelFor(int32((Bytes + Chunk - 1) / Chunk), [&](int32 Index) {
        const uint64 Offset = uint64(Index) * Chunk;
        FMemory::Memcpy(static_cast<uint8*>(Buffer) + Offset,
                        reinterpret_cast<const uint8*>(Session->Pixels.GetData()) + Offset,
                        FMath::Min(Chunk, Bytes - Offset));
    });
    return HDUE_OK;
}

HdueResult HDUE_CALL ConfigureGpuFrames(HdueSession Handle, const HdueGpuOptions* Options) {
    HDUE_RETURN_UNLESS_READY();
    if (!ValidSession(Handle) || !Options) return HDUE_INVALID_ARGUMENT;
    return HdueSharedFrames::Configure(Handle, *Options);
}
HdueResult HDUE_CALL PollGpuFrame(HdueSession Handle, HdueFrameInfo* Frame) {
    HDUE_RETURN_UNLESS_READY();
    if (!ValidSession(Handle) || !Frame) return HDUE_INVALID_ARGUMENT;
    return HdueSharedFrames::Poll(Handle, *Frame);
}
// Any thread (the host's graphics thread): touches only the shared ring's own locked state.
HdueResult HDUE_CALL AcquireGpuFrame(HdueSession Handle, HdueGpuFrame* Frame) {
    return Frame ? HdueSharedFrames::Acquire(Handle, *Frame) : HDUE_INVALID_ARGUMENT;
}

HdueResult HDUE_CALL EnableDepth(HdueSession Handle, uint32 Enabled) {
    HDUE_RETURN_UNLESS_READY();
    if (!ValidSession(Handle) || Enabled > 1) return HDUE_INVALID_ARGUMENT;
    const auto Session = Runtime.Session;
    if (Session->DepthEnabled == bool(Enabled)) return HDUE_OK;
    Session->HasRequest = false;
    ReleaseResidency(Session);
    Session->DepthEnabled = bool(Enabled);
    return HDUE_OK;
}
HdueResult HDUE_CALL CopyDepth(HdueSession Handle, uint64 FrameId, float* Buffer, uint64 Capacity) {
    const auto Session = ReadableSession(Handle);
    if (!Session || !Buffer) return Runtime.State != HDUE_STATE_READY ? HDUE_INVALID_STATE : HDUE_INVALID_ARGUMENT;
    FScopeLock Lock(&Session->FrameMutex);
    if (!Session->DepthEnabled) return HDUE_NOT_SUPPORTED;
    if (!Session->HasRequest || !FrameId || FrameId != Session->Frame.frame_id) return HDUE_STALE_FRAME;
    const uint64 Bytes = uint64(Session->Width) * Session->Height * sizeof(float);
    if (Capacity < Bytes) return HDUE_BUFFER_TOO_SMALL;
    if (Session->DepthPixels.Num() != int64(Session->Width) * Session->Height) return HDUE_PENDING;
    FMemory::Memcpy(Buffer, Session->DepthPixels.GetData(), Bytes);
    return HDUE_OK;
}

HdueResult HDUE_CALL WindowMessage(uint64 Hwnd, uint32 Message, uint64 Wparam, int64 Lparam, int64* Result) {
    HDUE_RETURN_UNLESS_READY();
    if (!Result) return HDUE_INVALID_ARGUMENT;
    // Offscreen UE has no window to route messages to (UELibrary_WndProc dereferences it); hosts fall back to
    // DefWindowProc.
    static const bool Offscreen = FParse::Param(FCommandLine::Get(), TEXT("RenderOffscreen"));
    if (Offscreen) return HDUE_INVALID_STATE;
    *Result = UELibrary_WndProc(reinterpret_cast<HWND>(Hwnd), Message, WPARAM(Wparam), LPARAM(Lparam));
    return HDUE_OK;
}
HdueResult HDUE_CALL ApplyScene(HdueSession Handle, const HdueSceneBatch* Batch) {
    HDUE_RETURN_UNLESS_READY();
    if (!ValidSession(Handle) || !Sized(Batch)) return HDUE_INVALID_ARGUMENT;
    const auto Session = Runtime.Session;
    Session->HasRequest = false;
    ReleaseResidency(Session);
    FlushRenderingCommands();
    if (!Session->Scene->Apply(*Batch, Runtime.Error)) return HDUE_ENGINE_ERROR;
    Runtime.Error.Empty();
    return HDUE_OK;
}
HdueResult HDUE_CALL UpdateMeshes(HdueSession Handle, HdueMeshUpdate* Meshes, uint32 Count) {
    HDUE_RETURN_UNLESS_READY();
    if (!ValidSession(Handle) || (Count && !Meshes)) return HDUE_INVALID_ARGUMENT;
    for (uint32 Index = 0; Index < Count; ++Index)
        if (!Meshes[Index].id) return HDUE_INVALID_ARGUMENT;
    Runtime.Session->HasRequest = false;
    Runtime.Session->Scene->UpdateMeshes(Meshes, Count);
    return HDUE_OK;
}
HdueResult HDUE_CALL UpsertLights(HdueSession Handle, const HdueLightBatch* Batch) {
    HDUE_RETURN_UNLESS_READY();
    if (!ValidSession(Handle) || !Batch) return HDUE_INVALID_ARGUMENT;
    if (!Runtime.Session->Scene->Lighting->Apply(*Batch, Runtime.Error)) return HDUE_INVALID_ARGUMENT;
    if (Batch->flags & HDUE_LIGHT_BATCH_LINKS) Runtime.Session->Scene->ApplyLinks();
    Runtime.Session->HasRequest = false;
    ReleaseResidency(Runtime.Session);
    Runtime.World->SetShouldTick(true);
    return HDUE_OK;
}
HdueResult HDUE_CALL ApplySurface(HdueSession Handle, const HdueSurfaceBatch* Batch) {
    HDUE_RETURN_UNLESS_READY();
    if (!ValidSession(Handle) || !Batch) return HDUE_INVALID_ARGUMENT;
    const auto Result = Runtime.Session->Scene->ApplySurface(*Batch, Runtime.Error);
    if (Result != HDUE_OK) return Result;
    Runtime.Session->HasRequest = false;
    ReleaseResidency(Runtime.Session);
    Runtime.Error.Empty();
    return HDUE_OK;
}
HdueResult HDUE_CALL SurfaceStatus(HdueSession Handle, HdueSurfaceStatus* Status) {
    HDUE_RETURN_UNLESS_READY();
    if (!ValidSession(Handle) || !Sized(Status)) return HDUE_INVALID_ARGUMENT;
    *Status = Runtime.Session->Scene->SurfaceStatus();
    return HDUE_OK;
}
HdueResult HDUE_CALL LightingStatus(HdueSession Handle, HdueLightingStatus* Status) {
    HDUE_RETURN_UNLESS_READY();
    if (!ValidSession(Handle) || !Sized(Status)) return HDUE_INVALID_ARGUMENT;
    HdueLightingStatus Result{};
    Result.struct_size = sizeof(Result);
    const auto Session = Runtime.Session;
    Session->Scene->Lighting->Status(Result);
    Result.mega_lights_project = CVarInt(TEXT("r.MegaLights.EnableForProject")) != 0;
    Result.mega_lights_allowed = CVarInt(TEXT("r.MegaLights.Allowed")) != 0;
    FScopeLock Lock(&Session->FrameMutex);
    if (Session->HasRequest && Session->Frame.generation == Session->BeautyRequest.generation) {
        Result.frame_id = Session->Frame.frame_id;
        Result.generation = Session->Frame.generation;
        Result.mega_lights_active = Session->MegaLightsActive;
    }
    *Status = Result;
    return HDUE_OK;
}
HdueResult HDUE_CALL Shutdown() {
    if (CheckOwner() != HDUE_OK) return HDUE_WRONG_THREAD;
    if (Runtime.State == HDUE_STATE_STOPPED || Runtime.State == HDUE_STATE_COLD) return HDUE_INVALID_STATE;
    if (Runtime.Session) DestroySession(Runtime.Session->Handle);
    Runtime.WorldReady = false;
    Runtime.World = nullptr;
    if (Runtime.EngineStarted) UELibrary_Shutdown();
    Runtime.EngineStarted = false;
    // Hosts run UE on a thread of their own, but the process exits on its main thread, which then runs UE's static
    // destructors; ~FScheduler checks it is on the game thread, and that fatal check crashed every exit after a clean
    // shutdown. This static is constructed after UE's globals, so it is destroyed first: it hands the game thread to
    // the exiting thread.
    static struct FExitingGameThread {
        ~FExitingGameThread() {
            FTaskTagScope::SwapTag(ETaskTag::EGameThread);
            GGameThreadId = FPlatformTLS::GetCurrentThreadId();
        }
    } ExitingGameThread;
    Runtime.State = HDUE_STATE_STOPPED;
    return HDUE_OK;
}
HdueResult HDUE_CALL PickNative(HdueSession Handle, const HdueNativeRay* Ray, HdueNativeHit* Hit, char* Id,
                                uint32 Capacity) {
    HDUE_RETURN_UNLESS_READY();
    if (!ValidSession(Handle) || !Sized(Ray) || !Sized(Hit) || !FMath::IsFinite(Ray->minimum_cm) ||
        !FMath::IsFinite(Ray->maximum_cm) || Ray->minimum_cm < 0 || Ray->maximum_cm < Ray->minimum_cm)
        return HDUE_INVALID_ARGUMENT;
    for (int32 I = 0; I < 3; ++I)
        if (!FMath::IsFinite(Ray->origin[I]) || !FMath::IsFinite(Ray->direction[I])) return HDUE_INVALID_ARGUMENT;
    if (FVector(Ray->direction[0], Ray->direction[1], Ray->direction[2]).IsNearlyZero()) return HDUE_INVALID_ARGUMENT;
    HdueNativeHit Result{};
    Result.struct_size = sizeof(Result);
    FString ObjectId, Error;
    const auto Code = Runtime.Session->Scene->PickNative(*Ray, Result, ObjectId, Error);
    if (Code != HDUE_OK) return Fail(Code, *Error);
    FTCHARToUTF8 Utf8(*ObjectId);
    Result.required_id_bytes = Result.hit ? uint32(Utf8.Length() + 1) : 0;
    *Hit = Result;
    if (Result.hit) {
        if (!Id || Capacity < Result.required_id_bytes) return HDUE_BUFFER_TOO_SMALL;
        FMemory::Memcpy(Id, Utf8.Get(), Result.required_id_bytes);
    }
    return HDUE_OK;
}
HdueResult HDUE_CALL GetPickMaterialInfo(const char* Path, HduePickMaterialInfo* Info) {
    HDUE_RETURN_UNLESS_READY();
    if (!Sized(Info)) return HDUE_INVALID_ARGUMENT;
    FString Error;
    const auto Code = HdueGetPickMaterialInfo(Path, *Info, Error);
    return Code == HDUE_OK ? HDUE_OK : Fail(Code, *Error);
}
HdueResult HDUE_CALL GetRendererInfo(HdueRendererInfo* Info) {
    HDUE_RETURN_UNLESS_READY();
    if (!Sized(Info)) return HDUE_INVALID_ARGUMENT;
    Info->substrate_enabled = Substrate::IsSubstrateEnabled();
    Info->adaptive_gbuffer = Info->substrate_enabled &&
                             !Substrate::IsSubstrateBlendableGBufferEnabled(EShaderPlatform(GMaxRHIShaderPlatform));
    Info->project_closures_per_pixel = CVarInt(TEXT("r.Substrate.ProjectClosuresPerPixel"));
    Info->bytes_per_pixel = CVarInt(TEXT("r.Substrate.BytesPerPixel"));
#if HDUE_WITH_DLSS
    const TCHAR* Dlss = HdueDlssUnavailable(FModuleManager::GetModulePtr<IDLSSModuleInterface>(TEXT("DLSS")));
#else
    const TCHAR* Dlss = TEXT("the backend was built without NVIDIA's DLSS plugin");
#endif
    HdueCopyMessage(Info->dlss_unavailable, Dlss ? FString(Dlss) : FString());
    return HDUE_OK;
}
HdueResult HDUE_CALL SetMaterialParameters(HdueSession Handle, const HdueMaterialUpdate* Update) {
    HDUE_RETURN_UNLESS_READY();
    if (!ValidSession(Handle) || !Sized(Update)) return HDUE_INVALID_ARGUMENT;
    FString Error;
    // A decal's material instance by the decal's id, else a scene material or volume's.
    const auto* Decal =
        Update->material_id ? Runtime.Session->DecalMaterials.Find(UTF8_TO_TCHAR(Update->material_id)) : nullptr;
    const auto Code = Decal && Decal->IsValid() ? HdueApplyMaterialParameters(*Decal->Get(), Update->parameters,
                                                                              Update->parameter_count, Error)
                                                : Runtime.Session->Scene->SetMaterialParameters(*Update, Error);
    if (Code != HDUE_OK) return Fail(Code, *Error);
    Runtime.Session->HasRequest = false;
    ReleaseResidency(Runtime.Session);
    // No render flush: parameters change on live instances (UE queues their render-thread update), and instances that
    // Apply replaces stay alive until the next Apply (RetiredMaterials).
    Runtime.Error.Empty();
    return HDUE_OK;
}
HdueResult HDUE_CALL GetMaterialStats(HdueSession Handle, const char* Id, HdueMaterialStats* Stats) {
    HDUE_RETURN_UNLESS_READY();
    if (!ValidSession(Handle) || !Sized(Stats)) return HDUE_INVALID_ARGUMENT;
    FString Error;
    const auto Code = Runtime.Session->Scene->GetMaterialStats(Id, *Stats, Error);
    return Code == HDUE_OK ? HDUE_OK : Fail(Code, *Error);
}
HdueResult HDUE_CALL ConfigureResidency(HdueSession Handle, const HdueResidencyOptions* Options) {
    HDUE_RETURN_UNLESS_READY();
    if (!ValidSession(Handle) || !Sized(Options) || !FMath::IsFinite(Options->timeout_seconds) ||
        Options->timeout_seconds <= 0)
        return HDUE_INVALID_ARGUMENT;
    Runtime.Session->HasRequest = false;
    ReleaseResidency(Runtime.Session);
    Runtime.Session->ResidencyOptions = *Options;
    return HDUE_OK;
}
HdueResult HDUE_CALL GetResidencyStatus(HdueSession Handle, HdueResidencyStatus* Status) {
    HDUE_RETURN_UNLESS_READY();
    if (!ValidSession(Handle) || !Sized(Status)) return HDUE_INVALID_ARGUMENT;
    *Status = Runtime.Session->Residency ? Runtime.Session->Residency->Status() : HdueResidencyStatus{};
    Status->struct_size = sizeof(*Status);
    return HDUE_OK;
}
// Any thread: the counters are atomics, read while the owner thread uploads.
HdueResult HDUE_CALL GetLoadStatus(HdueLoadStatus* Status) {
    if (!Sized(Status)) return HDUE_INVALID_ARGUMENT;
    *Status = {sizeof(*Status),         GHdueLoad.TexturesTotal,      GHdueLoad.TexturesDone,   GHdueLoad.VirtualBuilt,
               GHdueLoad.VirtualCached, GHdueLoad.MeshBuildsLaunched, GHdueLoad.MeshBuildsDone, 0};
    return HDUE_OK;
}
HdueResult HDUE_CALL UpsertAsset(HdueSession Handle, const HdueAssetDesc* Desc) {
    HDUE_RETURN_UNLESS_READY();
    if (!ValidSession(Handle) || !Sized(Desc)) return HDUE_INVALID_ARGUMENT;
    const auto S = Runtime.Session;
    const auto Code = S->Scene->Assets.Upsert(*Desc, Runtime.Error);
    if (Code != HDUE_OK) return Code;
    S->HasRequest = false;
    ReleaseResidency(S);
    Runtime.World->SetShouldTick(true);
    return HDUE_OK;
}
HdueResult HDUE_CALL RemoveAsset(HdueSession Handle, const char* Id) {
    HDUE_RETURN_UNLESS_READY();
    if (!ValidSession(Handle) || !Id) return HDUE_INVALID_ARGUMENT;
    Runtime.Session->Scene->Assets.Remove(UTF8_TO_TCHAR(Id));
    Runtime.Session->DecalMaterials.Remove(UTF8_TO_TCHAR(Id));
    if (TWeakObjectPtr<AActor> Placed;
        Runtime.Session->PlacedActors.RemoveAndCopyValue(UTF8_TO_TCHAR(Id), Placed) && Placed.IsValid())
        Placed->Destroy();
    Runtime.Session->HasRequest = false;
    ReleaseResidency(Runtime.Session);
    Runtime.World->SetShouldTick(true);
    return HDUE_OK;
}
HdueResult HDUE_CALL AssetStatus(HdueSession Handle, const char* Id, HdueAssetStatus* Status) {
    HDUE_RETURN_UNLESS_READY();
    if (!ValidSession(Handle) || !Id || !Sized(Status)) return HDUE_INVALID_ARGUMENT;
    return Runtime.Session->Scene->Assets.GetStatus(UTF8_TO_TCHAR(Id), *Status);
}
HdueResult HDUE_CALL AssetSceneStatus(HdueSession Handle, HdueAssetSceneStatus* Status) {
    HDUE_RETURN_UNLESS_READY();
    if (!ValidSession(Handle) || !Sized(Status)) return HDUE_INVALID_ARGUMENT;
    Runtime.Session->Scene->Assets.GetSceneStatus(*Status);
    return HDUE_OK;
}
// Resizes the session's render target in place, keeping its scene: recreating the session for a new viewport size
// rebuilt every mesh, material and texture (seconds on large scenes, e.g. leaving a camera in Houdini).
HdueResult HDUE_CALL ResizeSession(HdueSession Handle, uint32 Width, uint32 Height) {
    HDUE_RETURN_UNLESS_READY();
    if (!ValidSession(Handle)) return HDUE_INVALID_ARGUMENT;
    if (const HdueResult Size = CheckResolution(Width, Height); Size != HDUE_OK) return Size;
    const auto Session = Runtime.Session;
    if (Session->Width == Width && Session->Height == Height) return HDUE_OK;
    // In-flight readbacks reference the old target size: release them once the commands already queued, and the render
    // graph's copy tasks that still use them, are done (the flush), as DestroySession does.
    FlushRenderingCommands();
    ENQUEUE_RENDER_COMMAND(HdueResizeReadback)([Session](FRHICommandListImmediate&) {
        for (auto& R : Session->Readbacks) R.Reset();
        for (auto& R : Session->DepthReadbacks) R.Reset();
        for (auto& Pair : Session->GuideReadbacks)
            for (auto& R : Pair) R.Reset();
    });
    FlushRenderingCommands();
    Session->InFlight.Reset();
    Session->Width = Width;
    Session->Height = Height;
    Session->Target->InitCustomFormat(Width, Height, PF_FloatRGBA, true);
    Session->Target->UpdateResourceImmediate(true);
    // Temporal history (Lumen, TSR, Path Tracer samples) is per resolution; the next request starts a sequence.
    Session->BeautyRequest = {};
    Session->ViewState->Destroy();
    Session->ViewState = Renderer().AllocateViewState(Runtime.World->GetFeatureLevel());
    if (Session->AovViewState) {
        Session->AovViewState->Destroy();
        Session->AovViewState = nullptr;
    }
    Session->Draws = 0;
    Session->FullResDraws = 0;
    Session->CameraCut = true;
    {
        FScopeLock Lock(&Session->FrameMutex);
        Session->Frame = {};
        Session->AovFrame = {};
        Session->Pixels.Reset();
        Session->DepthPixels.Reset();
        Session->Guides[0].Reset();
        Session->Guides[1].Reset();
    }
    return HDUE_OK;
}
}  // namespace

// A host that exits with UE still running (husk, hython: ExitProcess ends UE's threads) detaches this DLL with UE live.
// UE's static destructors would then run against threads and GPU state that no longer exist: they waited 60 s per exit
// in Test builds, and UE's Path Tracer denoiser registry (FDenoiserManager, a function-local static created when
// NNEDenoiser registers at the first frame) released its ONNX Runtime session into DirectML and D3D12, where NVIDIA's
// driver faulted and DirectML aborted (0xC0000409). The CRT calls DllMain before it runs this DLL's exit table
// (dll_dllmain.cpp, dllmain_dispatch), however late a static was created, so the process ends here, with the exit code
// ExitProcess already set. Reserved is non-null only for process exit. After hdue_shutdown_ue (Shutdown), UE tears down
// normally.
extern "C" BOOL WINAPI DllMain(HINSTANCE, DWORD Reason, LPVOID Reserved) {
    if (Reason == DLL_PROCESS_DETACH && Reserved && Runtime.EngineStarted) {
        DWORD ExitCode = 0;
        ::GetExitCodeProcess(::GetCurrentProcess(), &ExitCode);
        ::TerminateProcess(::GetCurrentProcess(), ExitCode);
    }
    return 1;  // TRUE
}

extern "C" HDUE_EXPORT HdueResult HDUE_CALL hdue_get_api(uint32_t Version, uint32_t Capacity, HdueApi* Api) {
    if (!Api || Capacity < sizeof(HdueApi)) return HDUE_BUFFER_TOO_SMALL;
    if (Version != HDUE_ABI_VERSION) return HDUE_ABI_MISMATCH;
    *Api = {.struct_size = sizeof(HdueApi),
            .abi_version = HDUE_ABI_VERSION,
            .initialize = Initialize,
            .get_status = GetStatus,
            .tick = Tick,
            .create_session = CreateSession,
            .destroy_session = DestroySession,
            .resize_session = ResizeSession,
            .request_render = RequestRender,
            .poll_frame = PollFrame,
            .copy_frame = CopyFrame,
            .window_message = WindowMessage,
            .shutdown = Shutdown,
            .apply_scene = ApplyScene,
            .pick_native = PickNative,
            .get_pick_material_info = GetPickMaterialInfo,
            .get_renderer_info = GetRendererInfo,
            .set_material_parameters = SetMaterialParameters,
            .get_material_stats = GetMaterialStats,
            .configure_residency = ConfigureResidency,
            .get_residency_status = GetResidencyStatus,
            .upsert_asset = UpsertAsset,
            .remove_asset = RemoveAsset,
            .get_asset_status = AssetStatus,
            .get_asset_scene_status = AssetSceneStatus,
            .set_depth_enabled = EnableDepth,
            .copy_depth = CopyDepth,
            .poll_aov = PollAov,
            .set_aov_buffers = SetBuffers,
            .copy_aov_buffer = CopyBuffer,
            .set_transforms = SetTransforms,
            .set_post_process = SetPostProcess,
            .upsert_volume = UpsertVolume,
            .remove_volume = RemoveVolume,
            .upsert_lights = UpsertLights,
            .get_lighting_status = LightingStatus,
            .apply_surfaces = ApplySurface,
            .get_surface_status = SurfaceStatus,
            .configure_gpu_frames = ConfigureGpuFrames,
            .poll_gpu_frame = PollGpuFrame,
            .acquire_gpu_frame = AcquireGpuFrame,
            .update_meshes = UpdateMeshes,
            .upsert_local_fog_volume = UpsertLocalFogVolume,
            .upsert_groom = UpsertGroom,
            .upsert_post_process_volume = UpsertPostProcessVolume,
            .upsert_decal = UpsertDecal,
            .get_load_status = GetLoadStatus,
            .tick_pending = TickPending};
    return HDUE_OK;
}
#endif
