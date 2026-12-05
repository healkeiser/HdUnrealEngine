# Architecture and runtime anatomy

This page describes what hdUE adds to a process, on which threads it runs and how one frame travels from Hydra to UE and back, so that each part can be checked in Process Explorer or a debugger. Statements come from the code (file names are given) or from live observation of husk and Houdini 22.0.368 on Windows 11 with an RTX 4090 and a 16-core Ryzen 9 5950X (October 2026, Cornell box). Anything that was not observed or read in the code is marked *inferred*.

```mermaid
flowchart LR
    subgraph Host["fal:fa-house Houdini · husk · hython · usdview"]
        direction TB
        H1("fal:fa-cpu Host thread<br/>Hydra Sync · Execute")
        H2("fal:fa-monitor GL viewport<br/>Solaris only")
    end

    subgraph Delegate["fal:fa-package hdUE_Houdini22.dll"]
        direction TB
        D1("fal:fa-clipboard-list HdUEState<br/>dirty sets · scene packets")
        D2("fal:fa-refresh-cw GameThread<br/>hdUE's own thread · tick loop")
        D3("fal:fa-image Render buffers<br/>OCIO · AOVs")
        D1 --> D2
    end

    subgraph Unreal["fal:fa-boxes HdUEBackend-h22-‹hash›.dll · UE 5.8.4"]
        direction TB
        U1("fal:fa-globe UELibrary<br/>World · scene · materials")
        U2("fal:fa-cpu RenderThread · RHIThread<br/>task workers · PSO pool")
        U3("fal:fa-sun Lumen · Path Tracer")
        U1 --> U2 --> U3
    end

    GPU("fal:fa-microchip GPU · D3D12")

    H1 -- "Hydra 2 sync" --> D1
    D2 -- "C ABI · apply · render · poll" --> U1
    U3 --> GPU
    U2 -. "CPU readback" .-> D3
    D3 -- "Map · GetResource" --> H1
    U2 -. "shared D3D12 textures · fences" .-> H2

    classDef host stroke-width:1px
    classDef hdue stroke-width:1px
    classDef unreal stroke-width:1px
    classDef output stroke-width:1px

    class Host,H1,H2 host
    class Delegate,D1,D2,D3 hdue
    class Unreal,U1,U2,U3 unreal
    class GPU output
```

## Processes

hdUE runs entirely inside the host process. UE is linked into a DLL (UELibrary, `unreal/HdUEBackend/Source/HdUEBackend.Target.cs`: `LinkType = Monolithic`, `bShouldCompileAsDLL = true`, `UE_LIBRARY_ENABLED=1`), so there is no UE executable, editor or window.

| Host | Executable | Who starts UE |
| --- | --- | --- |
| Solaris viewport | `houdini.exe` (and the other GUI names in `houdiniUi()`, `src/hydra/delegate.cpp`: `houdinifx.exe`, `houdinicore.exe`, `hindie.exe`, ...) | The first hdUE delegate, once the Python host (`hdue_houdini.py`) has started because a Scene Viewer selected hdUE |
| husk, USD Render ROP | `husk.exe` (the ROP launches it as a child of Houdini) | The first hdUE delegate |
| hython | `hython.exe` | The first hdUE delegate (hython is not in the GUI list, so it gets the husk behaviour) |
| usdview | `python.exe` running `scripts/usdview_hdue.py` | The Python host itself (`scripts/hdue_runtime.py`, `Runtime(start=True)`) |

**Child processes.** During rendering hdUE starts none. A 10-frame Path Tracer and a 60-frame realtime husk render were polled every 500 ms for children: there were none. A Houdini session with hdUE in the viewport had one child, `conhost.exe` (Houdini's console). No `ShaderCompileWorker` runs: the runtime is a cooked game whose shaders come from `ShaderArchive-*.ushaderbytecode` in the staged `Content` folder, and the staged `Engine\Binaries` holds only `ThirdParty` (no `ShaderCompileWorker.exe`, `CrashReportClient.exe` or `UnrealTraceServer.exe`; UE logs "The Unreal Trace Server binary is not available").

The only child process hdUE can start is the background material preparation (Substrate Builder graphs, and MaterialX graphs the render-time translation cannot express; `docs/substrate-builder.md`, `docs/materials.md`), in Houdini's UI and in husk: when a material needs a prepared asset, `scripts/live_materials.py` starts `pwsh` (or `powershell`) with `scripts/Prepare-LiveMaterials.ps1` (`CREATE_NO_WINDOW`, environment stripped of `HOUDINI_*`, `PXR_*`, `QT_*`, `HDUE_RUNTIME_CONFIG`, ...). That script runs standalone USD Python (`Run-UsdPython.ps1`) to write the job's graphs, one `UnrealEditor-Cmd.exe` for the `HdUESubstrate` commandlet (UE's MaterialX import, the Builder compile, then UE's cook), and the publish step. Its PID is written to `runtime-state.json` (`material_preparation.worker_pid`).

## Modules

Lists from `(Get-Process -Id <pid>).Modules` on a running husk render and on a Houdini session with hdUE in the viewport, filtered to what is not part of Houdini or Windows, plus the shared libraries whose origin matters.

| Module | Path in the observed process | Loaded by |
| --- | --- | --- |
| `hdUE_Houdini22.dll` | `<build>\Release\` (installed: the package's folder) | USD's `PlugRegistry`. The package appends the folder holding `plugInfo.json` to `PXR_PLUGINPATH_NAME`; its `LibraryPath` is the DLL, its types are `HdUnrealEngine` and its scene index plugins, adapters and schemas (listed in `resources/plugInfo.json.in`). Hydra loads it when hdUE is selected or named by `--renderer`. In Houdini's UI the Python host also opens it with `ctypes` from `Plug.Registry().GetPluginForType(...).path` (`hdue_houdini.py`, `hdue_viewport.py`) for its `hdue_*` exports: the same file, so the same module. |
| `HdUEBackend-h22-<hash>.dll` | `<runtime>\HdUEBackend\Binaries\Win64\` | `hdue::Backend` (`src/client/backend.cpp`): `LoadLibraryExW(absolute path, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR \| LOAD_LIBRARY_SEARCH_DEFAULT_DIRS)`, never `FreeLibrary`. The path is `backend_dll` from the JSON file named by `HDUE_RUNTIME_CONFIG` (relative paths resolve against that file), unless `HDUE_BACKEND_DLL` names one. Render settings cannot choose the backend or the UE project, so a scene file cannot load a DLL. In Houdini's UI the Python host also loads it with `ctypes.CDLL(..., winmode=0x1100)` (the same flags) to read status. |
| `embree4.dll` | the backend's folder | Preloaded by the backend's `Initialize` (`Bridge.cpp`) before `UELibrary_InitW`, from the backend DLL's own folder: NaniteBuilder and the Lumen card builder delay-load it by name, and the executable's folder is the host's. |
| `tbb12.dll`, `tbbmalloc.dll` | Houdini's `bin` (the copies beside the backend are not loaded) | Windows loads a DLL name once per process. `tbbmalloc.dll` is a static import of the backend and `tbb12.dll` an import of `hdUE_Houdini22.dll`; Houdini has both loaded already. `Initialize` skips its `tbb12` preload when one is loaded and logs the one in use (observed: `hdUE: tbb12 interface version 12150 from <Houdini>\bin\tbb12.dll`, at Log verbosity, in the UE log file only). Embree therefore runs on Houdini's TBB; `scripts/check_shared_dlls.py` fails the package when a staged DLL imports a symbol Houdini's copy of the same name does not export. |
| `D3D12Core.dll` | `%SystemRoot%\System32` | The OS D3D12 runtime. The backend exports `D3D12SDKVersion` and `D3D12SDKPath` (UE's `UnrealAgilitySDKLink.inl`, compiled in by the engine's `AgilitySDK` module, with no target setting to turn it off), but neither `husk.exe` nor `houdini.exe`/`houdinifx.exe` exports them (checked with `dumpbin /exports`), and D3D12 reads them from the executable only (*inferred* from Microsoft's Agility SDK rules). UE's "DirectX Agility SDK runtime found." only checks that some `D3D12Core.dll` is loaded (`WindowsD3D12Device.cpp`). So the Agility SDK copy UE stages (`Binaries\Win64\D3D12\x64\D3D12Core.dll`, 1.618.5) does not load by itself. On Windows 10 the OS runtime stops at Shader Model 6.5, below UE's SM6 (6.6), and UE would exit the process: `Backend::initialize` (`src/client/backend.cpp`) checks the shader model first and, where it is missing, applies the staged copy from inside the process through a device factory (`ID3D12SDKConfiguration1::CreateDeviceFactory`, `ID3D12DeviceFactory::ApplyToGlobalState`; DirectX-Specs, "Independent Devices"), then refuses to start UE if Shader Model 6.6 is still missing. `HDUE_AGILITY_SDK=1` applies it on any Windows: observed on Windows 11 (husk then loads `D3D12\x64\D3D12Core.dll` beside the OS one and renders); *not yet observed* on Windows 10. |
| `WinPixEventRuntime.dll`, `GFSDK_Aftermath_Lib.x64.dll`, `dbghelp.dll` | `<runtime>\Engine\Binaries\ThirdParty\...` | Delay-load imports of the backend, resolved by UE (the log names the PIX one: "Loading WinPixEventRuntime.dll for PIX profiling"). |
| `ispc_texcomp.dll` | `<runtime>\Engine\Binaries\ThirdParty\Intel\ISPCTexComp\Win64-Release\` | Delay-loaded by `Scene.cpp` the first time a runtime texture is block-compressed. Not loaded for the untextured Cornell box. |
| `OpenColorIO_sidefx.dll`, `OpenImageIO_sidefx.dll`, `openvdb_sesi.dll` | Houdini's `bin` | Imports of `hdUE_Houdini22.dll` (`dumpbin /dependents`): colour management, texture reads and VDB fields use Houdini's libraries. |
| `d3d12.dll`, `dxgi.dll`, `nvwgf2umx.dll`, `nvapi64.dll`, ... | Windows and the NVIDIA driver | UE's D3D12 RHI. `nvoglv64.dll` (GL) is Houdini's viewport. |

**Why the hashed backend name.** `Update-HoudiniRuntime.ps1` copies the built `HdUEBackend.dll` to `HdUEBackend-h22-<first 16 hex digits of its SHA-256>.dll` beside it and writes that path into `runtime-houdini.json`. A running Houdini keeps its backend loaded until it exits (it is never freed), so a fixed name could not be replaced while Houdini runs, and a profile always names the exact binary it was made for (*inferred* from the script; the script itself states no reason). Several hashed copies accumulate in the folder; only the one in the profile is loaded.

**Paths UE sees.** `Initialize` starts UE with `"<runtime_project>" /Game/HdUETest -game -windowed -d3d12 -unattended -nosplash -nosound -NoLoadingScreen -NoSplash -ResX=640 -ResY=360` plus `Backend::boot`'s `-RenderOffscreen`, `HDUE_UE_ARGS` and `-userdir="<user dir>"`, which is `HDUE_USER_DIR` or else `%LOCALAPPDATA%\hdUE` (`src/client/backend.cpp`) (`HDUE_SHOW_WINDOW=1` drops `-RenderOffscreen`). UE's base directory is the backend's folder (`LogInit: Base Directory: ...\HdUEBackend\Binaries\Win64/`), and UE changes the process's working directory to it; the delegate restores the host's working directory after every tick (`HdUESelfHost::tick`), which husk needs for relative output paths.

## Threads

Observed with a script that lists each thread's `GetThreadDescription` (UE names its threads with `SetThreadDescription`, `WindowsPlatformProcess.cpp`), its start address (`NtQueryInformationThread(ThreadQuerySetWin32StartAddress)`) mapped to a module, and its CPU time: the same columns as Process Explorer's Threads tab. hdUE itself names no thread.

### Who owns UE

The backend accepts calls only from the thread that called `initialize` (`Bridge.cpp`, `CheckOwner`: `HDUE_WRONG_THREAD` otherwise; `get_status`, `poll_frame`, `copy_frame`, `copy_depth`, `acquire_gpu_frame` and AOV copies are readable from any thread). That thread is UE's game thread. Because it is not the thread that ran the DLL's static initialization, the target defines `IS_RUNNING_GAMETHREAD_ON_EXTERNAL_THREAD=1`.

In husk, hython and Houdini's UI, the owner is an `std::thread` that the first delegate creates (`startSelfHost`, `HdUESelfHost::worker` in `delegate.cpp`). It creates a hidden `HdUESelfHost` window (passed to UE as its window), loads the backend, calls `Backend::boot` and then serves a queue:

- `run(f)` queues `f` and waits for its result; `post(f)` queues it without waiting. On the worker itself both run inline.
- When the queue is empty, it ticks (`PeekMessageW` dispatch, `api().tick()`, restore the working directory). In Houdini's UI it ticks continuously, waiting at most 2 ms for work while any viewport delegate is not paused, and after each tick runs the render passes' "pumps", which publish finished frames without waiting for Houdini to call `Execute`. Under husk it only runs queued work; ticks happen inside `Execute`.

In Process Explorer this thread is **`GameThread`** with a start address in `ucrtbase.dll` (the CRT thread entry of `std::thread`), not in the backend. In the Houdini session it was thread 7436 while Houdini's UI thread (start address `houdini.exe`, unnamed) was 48420, the `owner` the Python host recorded in `runtime-state.json`; `GameThread` CPU time grew while the viewport rendered. The Python host (`hdue_houdini.py`) never ticks UE: its 16 ms `QTimer` (250 ms while no Scene Viewer renders with hdUE and no walk is pending) does housekeeping (materials, `op:` textures, asset overrides, status) and it attaches with `Runtime(start=False)`. Its stage walks are cooperative jobs (`scripts/cooperative.py`): generators that yield between prims, which the timer advances for at most 8 ms (material preparation) and 4 ms (asset overrides and `op:` textures) per tick, never while Houdini cooks the viewed stage, so Houdini's UI thread is never held by one; a long walk shows its progress in Houdini's status bar. A walk starts only for a change it reads (`_changes`: shading prims, bindings, wet and Substrate opinions for materials; shader and light images for `op:` textures; asset prims, `unreal:surface:*` and instancing for overrides), never for a light, camera or transform edit, and a change during a walk starts the next one once it has applied its result. A walk that meets a prim an edit removed starts over on the new stage. husk and usdview run the same walks to completion (`cooperative.run`). On NVIDIA's Da Vinci Workshop (3,000 MaterialX materials, 6,700 meshes) the walks held Houdini's UI for about 2.5 of the 4.5 minutes it froze on selecting hdUE, and for 45 s on every light edit.

Work from other threads reaches the owner through `ueRun` (`delegate.cpp`): with the worker, `run(f)`; without one, inline. `hdue_run_on_ue_thread` runs a task through the same path and returns when it has run; the attached Python host sends every backend call it makes through it (`Runtime.on_ue_thread`, `scripts/hdue_runtime.py`). Live Render creates the delegate on one thread and executes it on others, which this indirection covers. In usdview, `hdue_runtime.Runtime(start=True)` initializes and ticks UE on usdview's Python thread; the delegate finds UE `READY` and starts no thread.

Houdini's UI updates the USD stage on a background thread (`allowbackgroundupdate`, Houdini's default, in `UsdRenderers.json`). Probed in Houdini 22.0.368: that thread inserts prims into Hydra's render index, so the delegate's `CreateRprim`, `CreateSprim` and `CreateRenderPass` run there; Sync, `Execute` and Houdini's own `SetRenderSetting` calls stay on the UI thread, after the update. Those create functions only construct objects, and removals (`Finalize`) take the state lock. The hdUE host's settings (wet surfaces, native material assignments, from its `QTimer`) arrive outside Houdini's update, so `SetRenderSetting` never touches the render index: the rprims to re-sync are queued (`pendingDirty`, `pendingAllDirty`) and the render pass marks them in its `_Sync`, which Hydra runs on the UI thread before it collects the frame's dirty rprims.

### Thread inventory

husk, realtime and Path Tracer (177-178 threads once UE is up; 60 two seconds after launch):

| Name in Process Explorer | Count | Start module | What it is |
| --- | ---: | --- | --- |
| `GameThread` | 1 | `ucrtbase.dll` | hdUE's worker thread, renamed by UE (above) |
| `RenderThread 0` | 1 | backend | UE's rendering thread: `ENQUEUE_RENDER_COMMAND` work, RDG, readback polling and the half-float to float conversion |
| `RHIThread`, `RHISubmissionThread`, `RHIInterruptThread` | 1 each | backend | D3D12 command translation, submission, GPU completion |
| `Foreground Worker #0-1`, `Background Worker #0-27` | 2 + 28 | backend | UE's task scheduler (`ParallelFor`, `UE::Tasks`) |
| `Foreground Worker (Standby #0-1)`, `Background Worker (Standby #0-15)` | 2 + 16 | backend | its standby workers |
| `PSOPrecompilePool #0-23` | 24 | backend | PSO compilation (UE's runtime PSO precache requests) |
| `IOThreadPool #0-3`, `BackgroundThreadPool #0-1`, `IoDispatcher`, `FAsyncLoadingThread` | 4 + 2 + 1 + 1 | backend | UE's I/O and package loading |
| `OutputDeviceRedirector`, `FAsyncWriter_HdUEBackend` | 1 each | backend | log fan-out and the log file writer |
| `CrashReportingThread`, `FHeartBeatThread`, `RTHeartBeat 0`, `FMediaTicker`, `FMessageBus.DefaultBus.Router`, `ScreenSaverInhibitor` | 1 each | backend | UE's crash handler, hang detectors and engine services |
| `D3D Background Thread 0-3` | 4 | `ucrtbase.dll` | the D3D12 runtime (*inferred* from the name) |
| unnamed | 64 | `ucrtbase.dll` | host thread pools; *inferred*: TBB workers (Hydra's `WorkParallelForN`, used by hdUE's mesh conversion, OCIO and render buffer copies) and Houdini's own pools; the start address alone cannot tell them apart |
| unnamed | 7-8 | `nvwgf2umx.dll` | NVIDIA's D3D12 driver |
| unnamed | 1 | `husk.exe` | husk's main thread: Hydra sync and `Execute` |

Houdini's UI adds the same UE set (615 threads in all) next to Houdini's own: its UI thread, Qt's `QQmlThread`, `QSGRenderThread` and `Thread (pooled)`, 82 unnamed `ucrtbase.dll` threads, 11 in `nvoglv64.dll` (GL), and 394 unnamed threads starting in `nvwgf2umx.dll`, against 7-8 under husk (*inferred*: driver threads of the D3D12 devices in the process).

### hdUE's parallel work

- **Delegate (host side).** Hydra syncs prims on its own TBB workers (`HdRenderIndex::SyncAll`); prims write into `HdUEState` under its mutex. `prepareMeshes` converts points, normals and UV sets with `WorkParallelForN`; `HdUEToSceneLinear` (OCIO) and the render buffers' copies (`render_buffer.cpp`) use it too. Colour textures in another colour space are converted once through OCIO into EXRs under `%TEMP%\hdue_ocio`, and images UE does not decode (Houdini's `.rat`, ...) through Houdini's image library (`IMG_File`) into PNGs or EXRs there (`HdUEDecodableTexture`).
- **Backend (UE side).** `ApplyScene` builds static meshes with `ParallelFor` over the batch (`Scene.cpp`); offline hosts decode a batch's texture files as `UE::Tasks`, each started while its estimated memory fits (`TextureBuildMemory`, after UE's texture build estimate; one always runs), and texture block compression and readback conversion use `ParallelFor`. Interactive hosts launch Lumen card and Nanite builds as `UE::Tasks` at `BackgroundLow` priority (`HdueConversion`), one per set of identical meshes, which `TickConversions` swaps in on the game thread; a scene being destroyed waits for its running builds. Offline hosts build them inline before the frame.

## One frame

1. **Sync (host thread, Hydra workers).** Rprims (`Mesh`, `Points`, `Curves`, `Volume` in `prims.cpp`), sprims (materials, lights, cameras) and bprims (render buffers, fields) copy what UE needs into `HdUEState`: geometry, transforms, materials, and dirty sets (`dirtyMeshes`, `movedMeshes`, ...). Each change bumps `revision`. No UE call happens during Sync.
2. **Execute (`Pass::_Execute`, host thread).** Copies the pass state (AOV bindings, buffers, view, projection, camera values) into a `PassSnapshot`, since Houdini reuses those objects once `Execute` returns. Then:
   - **husk / hython:** `host.run(...)` blocks the host thread while the UE thread calls `executeOnce` repeatedly for up to 250 ms or until converged, so a realtime frame costs GPU time rather than husk's polling interval. When it returns unconverged, the UE thread keeps ticking until the backend's `tick_pending` reports the frame drawn or the next task arrives: husk calls again about 100 ms later, which UE spent idle (28% of a 512-sample Cornell Path Tracer frame). Each tick draws one Path Tracer sample. Drawing a frame's samples within one tick, as Movie Render Queue does with GPU fence throttling, cut Cornell's 516 engine frames to 33 without changing its time (2.1 s at 640x360, 3.2 s at 1280x720): a sample's cost is its render-thread and GPU work, about 2.2 ms, not the engine loop. husk also waits for UE's boot before it syncs the scene (the delegate waits, and so does GetRenderStats, which husk's verbose callback calls before the frame). Letting Hydra sync during the boot made no difference: on 8.4M and 19M triangle scenes the sync's threads slowed UE's CPU-bound start-up by as much as they overlapped it (7.9-8.1 s either way).
   - **Houdini's UI:** `host.post(...)` and return at once; calls arriving while one is queued are coalesced to the newest camera, and the pump keeps publishing until `IsConverged`.
3. **`executeOnce` (UE thread).** Ticks UE (unless the loop just did), creates or resizes the session (`create_session`, `resize_session`), and when `revision` changed: `prepareScene` takes the dirty sets under the state lock into a `ScenePacket` of ABI descriptors (a mesh that frees its arrays once uploaded moves them into the packet, released in the state, and `convertDeferred` builds its descriptor after the lock is released: built under it, a 1 GB streaming batch held the lock for 0.7 s while every Hydra Sync thread waited), then `sendScene` calls `apply_scene` (meshes, materials, removals; `reset_scene` on the first batch), then the lighting, volume, asset, surface and motion functions (`set_transforms` for moved meshes, keeping their geometry). Then it builds an `HdueRenderRequest` (UE centimetres, +X forward, +Z up; generation, mode, samples, warmup, projection, depth of field) and calls `request_render` when the request changed, then `poll_frame` / `copy_frame` (and `copy_depth`, `poll_aov`, `copy_aov_buffer` for AOVs).
4. **UE tick (`Tick`, `Bridge.cpp`).** `UELibrary_Tick`, native assets, lighting and `TickConversions`; retire finished readbacks and poll the pending ones; when the Path Tracer's virtual texture warm-up is ready, reset the view state; unless the current request's frame is converged, `Draw`.
5. **Render.** `Draw` builds a scene view family for the session's render target (`SCS_FinalToneCurveHDR`, so the float target gets UE's tone curve as linear Rec.709) and `RenderAndReadBack` calls `BeginRenderingViewFamily`. A frame converges after `samples_per_pixel` Path Tracer draws, or after `warmup_frames` full-resolution realtime draws; offline, the next frame of a sequence keeps the history and converges after one.
6. **Readback (CPU path).** A `FRHIGPUTextureReadback` copies the colour (and depth, Path Tracer albedo/normal guides) in one of three slots. On a later tick the render thread locks it, converts half floats to float RGBA with straight alpha (and device depth to linear centimetres), and publishes `Pixels` and `Frame` under `FrameMutex`, with `frame_id`, `generation`, `converged`, `completed_samples`. `poll_frame` returns the newest frame; the delegate compares its generation with the request's so a stale frame is not shown as current.
7. **Shared GPU frames (Solaris viewport).** With `configure_gpu_frames` enabled, each beauty draw is also written into a ring of three shared D3D12 textures (RGBA16F colour, R32F depth, bottom row first) and UE's queue signals a shared ready fence (`SharedFrames.cpp`). On the GL thread, `HdUERenderBuffer::GetResource` → `HdUEGpuFrames::color` calls `acquire_gpu_frame`, imports the NT handles once per ring (`GL_EXT_memory_object_win32`, `GL_EXT_semaphore_win32`), waits for the ready fence on the GPU (`glWaitSemaphoreEXT`), copies into HgiGL textures (`glCopyImageSubData`) and signals the release fence. The CPU readback then runs only for converged frames, and Houdini composites the CPU buffers once they hold the converged frame, since its selection highlight lines the CPU `primId` buffer up with a CPU colour buffer. Motion blur, the denoiser, a non-Rec.709 OCIO `scene_linear`, husk, usdview, Live Render and `HDUE_GPU_FRAMES=0` keep the CPU path (`docs/houdini/viewport.md`). So does Houdini 22.0.439 and later (`SetDrivers`): its viewport composites in Vulkan (SideFX's changelog: "internal rework of viewport framebuffers to do frame compositing in Vulkan") and no longer draws the texture a render buffer returns from `GetResource`. It still asks for it on every redraw, then shows the last image it took from the CPU buffers, so with shared frames the picture stood still while the camera moved and while the Path Tracer refined, and jumped once the frame converged (recorded with Windows Graphics Capture on 22.0.368, which follows, and 22.0.508, which does not; a texture painted by hdUE never showed, and Houdini's own Storm draws nothing there). The in-Houdini tests read the delegate's buffers and stats, never the presented window, so they pass either way; a window capture taken with `PrintWindow` forces a repaint and shows the fresh frame too.
8. **Publish (delegate).** Pixels are converted to the OCIO `scene_linear` space when needed, written into the bound `HdUERenderBuffer`s (colour, depth, AOVs, Cryptomatte), and the host maps them: husk writes the image, Houdini draws it.

### Interactive and offline profiles

UE runs the interactive profile in the viewers: `Backend::boot` passes `HDUE_INIT_INTERACTIVE` in Houdini's UI (`houdiniUi()`), and usdview's launcher passes it to `initialize` (`scripts/hdue_runtime.py`). husk, hython and the hydra test host (`hdue_usd_render`) get the offline profile. The delegate's own branches on `HdUESelfHost::continuous` concern Houdini's UI only (UE ticking on hdUE's thread, posted Executes, shared GPU frames, Houdini's buffers and purposes); in usdview the delegate still fails a frame on a failed native asset, as in husk, because it cannot tell usdview from `hdue_usd_render` without an ABI field.

| | Offline (husk, hython) | Interactive (Houdini's UI, usdview) |
| --- | --- | --- |
| Scalability | Cinematic, keeping the resolution quality; `r.Streaming.FullyLoadUsedTextures=1`, `r.D3D12.GPUTimeout=0`, faster Lumen surface cache updates (`Initialize`) | project defaults |
| PSOs | a draw does not count towards convergence while PSOs compile (observed: "hdUE request 1 waits for 2996 PSO compilations"); the ray tracing pipeline is created blocking (`r.RayTracing.NonBlockingPipelineCreation=0`) | not waited for; meshes appear when their PSOs are ready (UE's `r.PSOPrecache.ProxyCreationStrategy` 1) |
| Texture streaming | `BlockTillAllRequestsFinished` and pending virtual texture tiles before the frame | not waited for |
| Lumen cards and Nanite | built inline in `ApplyScene` | the mesh shows first, `UE::Tasks` build cards and Nanite, `TickConversions` swaps them in |
| Resolution while moving | full | `r.HdUE.InteractiveScreenPercentage` (50) until requests stop for 250 ms |
| Readbacks | one in flight: the first draw, the converging one, and one per 250 ms for progress | up to three in flight, every draw (or only converged ones with shared GPU frames) |
| UE ticks | inside `Execute` | continuously on the UE thread (usdview: on its own timer) |

## Startup and shutdown

**Startup.** `HdUnrealEngine::CreateRenderDelegate` → `HdUERenderDelegate` constructor → `hdue::Backend` loads the backend and fills its one table from `hdue_get_api` (checked for version and size) → if no worker exists, `get_status`; when `COLD`, `startSelfHost`:

- husk and hython wait for the boot; Houdini's UI returns at once (work posted meanwhile runs once UE is ready, and a boot failure is kept in `bootError` and reported by every later delegate).
- On the new thread: hidden window, `Backend::boot(instance, window, runtime_project, interactive)` → `Initialize`: owner thread, embree/tbb preload, `UELibrary_InitW`, checks for `GEngine`, a non-null RHI and a game world with a scene, offline cvars, `READY`. Then `std::atexit(shutdownSelfHost)`.

UE starts once per process. Later delegates (the next viewport, husk `--restart-delegate`) increment `host.delegates` and reuse it; deleting a delegate destroys its session (`destroy_session` releases the scene, readbacks and view states) but not UE. The backend has one session at a time ("The initial backend supports one active session."). Under husk, UE starts before husk prints `>>> Render ... frame 1` (observed); about 3 s elapse between husk loading the stage and "Engine is initialized".

**Shutdown in Houdini's UI.** `Host.close` (Qt `aboutToQuit`, or `atexit`) calls `hdue_shutdown_ue` → `shutdownSelfHost`: on the UE thread, one tick, `Backend::shutdown` → `Shutdown` (`DestroySession`, `UELibrary_Shutdown`), destroy the window; then join the thread. `Shutdown` also constructs a function-local static whose destructor, which runs before UE's own static destructors at process exit, hands the game thread to the exiting thread (`FTaskTagScope::SwapTag(ETaskTag::EGameThread)`, `GGameThreadId = current thread`), since `~FScheduler` checks it runs on the game thread. Viewports that still draw afterwards report converged without rendering.

**Shutdown elsewhere (husk).** Nobody calls `hdue_shutdown_ue`. `ExitProcess` ends every other thread, including UE's, and then runs the DLL's `atexit` handlers at detach: `shutdownSelfHost` finds the worker thread already signalled and calls `TerminateProcess` with the exit code already set, because UE can no longer shut down from there and waiting for it hung the exit (`delegate.cpp`). So a husk process ends without `UELibrary_Shutdown`; observed exit code 0 for both renders. `hdue_backend_smoke` covers the clean path with UE on a worker thread through process exit.

**Restart.** Not possible: UELibrary cannot initialize again after `Shutdown` (`Initialize` returns `HDUE_INVALID_STATE` unless `COLD`), so a stopped UE stays stopped until the process exits.

**Failures and where to look.**

- UE's log: `%LOCALAPPDATA%\hdUE\Saved\Logs\HdUEBackend.log`, previous runs as `HdUEBackend-backup-<time>.log`, or under `HDUE_USER_DIR` (`-userdir`) when set. It holds every line. The host's stdout (husk's console, Houdini's Log Viewer, which shows the process's output under Standard Output) gets every Warning and Error line of every category (each warning once) and each PSO precache miss (`Encountered a new ... PSO (PSOPrecacheState: Missed)`, which UE logs at Display but which is a PSO compiled on the render thread), as UTF-8. Other Display and Log lines are progress and stay in the file, as a UE game shows its user none of them. UE echoes every Display line by itself (`FFeedbackContextAnsi`, or `-stdout`), so `Initialize` swaps `GWarn` for UE's base `FFeedbackContext` when the output devices are created (`FCoreDelegates::OnOutputDevicesInit`) and adds a filtering device (`FHdueConsoleEcho`, `Bridge.cpp`); `HDUE_UE_ARGS=-stdout` restores UE's full echo.
- husk shows no Tf warnings of a delegate, so hdUE prints its own to stderr as `hdUE warning: ...` (once per message) and frame failures as `hdUE error: ...`, and sets `huskErrorStatus` so husk exits non-zero.
- Houdini's host: `HDUE_HOUDINI_LOG_DIR`, else `$HOUDINI_TEMP_DIR/hdUE/<pid>/` (`integration.log`, `runtime-state.json` with the UI thread id, UE state, errors and the Substrate worker; `ue.log` is the name passed to the attached `Runtime`).
- `HDUE_TRACE_TIMING=1` (to `HDUE_TRACE_FILE` when set) prints slow ticks, slow tasks and where each `Execute` spent its time.
- A UE crash is handled in process by UE's handler (`CrashReportingThread`); no crash reporter is staged, so none starts (*inferred* from the staged files). A hang in Houdini's UI shows the UI thread waiting in `HdUESelfHost::run` (a `std::future::get`: render stats, delegate and render pass destruction still use `run`) while `GameThread` is busy or blocked; `Execute` itself only posts.

## Memory, GPU and disk

- **Scene data** exists twice. The delegate keeps its own copy in `HdUEState` (points, normals, UVs, indices, transforms, materials) so that later edits resend only what changed; `HDUE_TRACE_SCENE` prints its running size during sync. `submit` sends it in batches of about 1 GB of stored geometry: each batch's `ScenePacket` holds its converted descriptors for the duration of `apply_scene`, which copies everything it needs (strings included) before returning (one packet for a whole scene copied it all a second time). Mesh rprims keep nothing of their own: the wet-mask refresh triangulates from the scene delegate when it needs a mask. Change detection compares a hash of each mesh's arrays (`HdUEGeometryHash`). Nor is the copy kept once UE has the mesh: once UE has a static mesh, `finishScene` frees its arrays (deforming, wet, masked and displaced meshes keep them). A later material, visibility or sidedness change reaches UE through `update_meshes` (C ABI 13) without the geometry, and a move through `set_transforms`; Sync compares the re-read arrays with the stored hash and frees them again. When UE needs the geometry after all (`needs_upload`: a static mesh made editable, or a Nanite mesh given a translucent material), the render pass calls the rprim's Sync itself with the geometry bits (`HdUERepullMeshes`), as Hydra would for a dirty prim (Houdini's viewport never syncs an rprim the render pass marks dirty), and frames do not converge until it is back. A mesh made wet after its upload comes back this way, and uploads dynamic. Large scenes are uploaded while Hydra still syncs them (`HdUEStreamMeshes`, husk, hython and Houdini's viewport): once 1 GB of stored geometry waits, hdUE's UE thread uploads it in batches (creating the session at the render settings' resolution if the first Execute has not come yet), and Sync threads wait while more than 4 GB waits; `HDUE_STREAM_BYTES` sets the batch size for tests. usdview keeps its copy, which its CPU ray picks read; Houdini's viewport picks from the ID AOVs UE renders and needs none. UE then owns its meshes (`UStaticMesh` render data without CPU copies once on the GPU, as UE's runtime builds, Nanite data, Lumen cards, dynamic meshes), materials, lights and textures in its world. Observed working sets: 2.7-2.9 GB for husk on the Cornell box, 5.1 GB for the Houdini session.
- **Heavy scenes.** NVIDIA's Da Vinci Workshop shot (6,700 meshes, 617M triangles, render purpose) in Houdini's viewport (`Launch-Houdini.ps1 -TestKind heavy`, under a job memory limit with a commit timeline): before the changes below, the process ended at a 24 GB limit 67 s in, after 4 of its uploads, with "Out of video memory": the interactive first-pass meshes were full-resolution static meshes, and Windows charges a process's D3D12 allocations to its commit (all of them would have needed about 110 GB, 200 bytes per vertex). Now first passes stop at an estimated 2 GB (`r.HdUE.InteractiveFirstPassMemory`), the other meshes appear as their Nanite builds swap in, and the copies of a mesh in later uploads reuse its first pass. The shot then converges in 180 to 210 s with a job peak of 30 to 33 GB (one build per distinct mesh, 1,700, from a warm Nanite cache), and through its camera 3 s later. Of 22.5 GB during the upload, UE's LLM tracked 10.5 GB (8.6 GB of heap, most of it the copies of meshes whose builds wait for memory, and 2.4 GB of graphics); Houdini, its USD stage and the delegate held the rest. A Houdini session showing a small stage through hdUE holds about 10 GB. Houdini recreates its renderer once after the first frame of this stage (`HUSD_Imaging::setupRenderer` calls `resetImagingEngine` when its restart check, `updateRestartCameraSettings` or `anyRestartRenderSettingsChanged`, is true; read from `libHUSD.dll`'s exports). It happens with the proxy purpose, without the scene camera, with viewport lighting off (no work light), with empty or dummy `restartrendersettings` and `restartcamerasettings` in `UsdRenderers.json`, with the stage's frame rate matched, and without hdUE's host steps (material, texture and asset sync). It does not happen on either half of the stage, on Cornell, `smoke.usda` or `selection.usda`. Just before it, Houdini's second evaluation of the render settings reaches the delegate (`houdini:fps` 24 to 60, `shutter:open`/`close` 0 to -0.25/0.25), which on small stages arrives without a reset. Nothing hdUE sends was found to trigger it. One proven trigger of such restarts is a change of Houdini's viewport lighting mode, which Houdini keeps per renderer (`sceneviewconfig -m`): `HUSD_Imaging::setLightingMode` sets the restart flags (`0x2800` in its flag word) that `anyRestartRenderSettingsChanged` reads in `setupRenderer`, so a switch between a native viewport on **Headlight Only** (mode 1) and hdUE on **High Quality Lighting** (mode 6) restarts hdUE on every return (found with a debugger on the user's Da Vinci hip, reproduced and cleared on Cornell). A restart syncs the stage again: `destroy_session` now frees the old scene at once with UE's `UEngine::TrimMemory`, as UE frees a level before loading the next, where it stayed until UE's next periodic garbage collection and the second sync passed 40 GB. Inside a Windows job with a memory limit, UE's available memory is the job's (`memory.WindowsPlatformMemoryUseContainerMemory`), which the background builds are scheduled against. Under husk, with streaming and freed copies, it got through the upload until UE's limits: Nanite's root page pool (one GPU buffer of at most 2 GB on NVIDIA, less 512 MB of streaming pool, holds about 100M of its triangles, since every page of a runtime mesh is a root page) and then the GPU memory of the meshes left without Nanite. Runtime meshes now keep one root page each and stream the rest from memory (an engine edit, `Apply-ResidencyPatch.ps1`; UE streams only cooked files outside the editor), so the root pool no longer bounds it. Three more things held host memory, each found with a job memory limit, a timeline of the process's commit and a map of its committed regions (`VirtualQueryEx`): the arrays of released meshes, which `v = {}` cleared without freeing (`assign` of an empty list keeps the capacity: about 30 GB in Houdini's mimalloc); Windows charges the process a commit for its D3D12 allocations, and each Nanite mesh kept a full-resolution LOD 0 and ray-tracing BLAS (about 200 bytes per triangle, write-combined regions as large as the GPU's dedicated and shared use), now the Nanite fallback as in UE's static mesh build; and 5,000 of its 6,750 meshes are copies of 1,700, which now share one static mesh each, as UE's USD importer shares them. Reading every render-purpose mesh through USD alone holds 1 GB. Under husk the shot now renders with a job memory peak of 22 GB (it ended at 32 to 38 GB limits before): 656 s from an empty Nanite cache, 117 s from it. Its first frame then hit a UE 5.8.4 bug, a Nanite raster pass that left its read-only dummy buffer in the renderer for Lumen's next card-capture pass to write (DXGI_ERROR_INVALID_CALL), fixed by an engine edit (`Apply-ResidencyPatch.ps1`). The proxy purpose (Houdini's display options) renders it in about 9 GB.
- **GPU.** One render target per session, three readback slots (colour, depth, Path Tracer guides), the AOV view state when AOVs are requested, and, in the Solaris viewport, the three-slot shared ring (colour and depth textures, a ready and a release fence) that GL imports. `acquire_gpu_frame` returns new NT handles when the ring changes (first call, resize, depth toggled), and the caller closes them. A new texture or buffer is copied through a block of D3D12's upload heap pool, which UE's RHI frees and reuses only at the end of a frame; husk applies a whole scene before UE draws one, so each scene batch, and every `r.Streaming.MaxTempMemoryAllowed` (50 MB) of texture mips, ends an RHI frame (`EndUploadFrame`, `Scene.cpp`), as UE's high-resolution screenshot and loading screens do outside the engine loop: on the Da Vinci Workshop the pool had grown to 12.5 GB for its textures and 5 GB for its meshes, system memory charged to the process (Windows counts it as shared GPU memory). 2D textures past UE's texture streaming pool become virtual (`docs/developer/internals/materials.md`). Past the GPU's budget, Windows moves allocations to system memory; UE writes "Video memory has been exhausted" on the frame (`r.DemotedLocalMemoryWarning`), and hdUE logs it to the host's console once per session. On that shot at 3840x2160 (realtime, Cinematic, the user's hip settings), UE's own counters (`rhi.DumpMemory`, `r.DumpRenderTargetPoolMemory`) gave 4.7 GB of vertex and 0.9 GB of index buffers (meshes without Nanite and Nanite fallbacks), 2.5 GB of ray tracing structures, 2.4 GB of 2D textures, 1 GB of virtual shadow map pages, 0.5 GB of Nanite pages and a 4.9 GB render target pool (Lumen, MegaLights, translucency and history targets, 64 MB each at 4K); the process peaked at 21.2 GB of dedicated GPU memory, against 19.2 GB at 960x540.
- **CPU frame buffers.** The backend keeps the newest beauty frame, depth, guides and AOV pixels as float arrays under `FrameMutex`, recycled through spare buffers; `copy_frame` copies into the caller's buffer. The delegate's render buffers hold their own copy for `Map()`.
- **On disk.**
  - Shaders: the cooked shader archives in `<runtime>\HdUEBackend\Content` and `GlobalShaderCache-PCD3D_SM6.bin`; nothing is compiled at run time.
  - PSOs: none bundled (`docs/building.md`, "PSOs"). UE's own PSO disk cache is off (`r.D3D12.PSO.DiskCache=0` in the log); the NVIDIA driver keeps its own shader cache (*inferred*).
  - Converted textures (OCIO colour spaces, formats UE does not decode, images copied out of a `.usdz` package): `%TEMP%\hdue_ocio`, entries unused for a week removed (`color_management.h`).
  - Nanite builds: `Saved\NaniteCache` (`BuildNanite`, `Scene.cpp`), keyed by the builder's version and the mesh's content, entries unused for a week removed.
  - Block-compressed textures: `%LOCALAPPDATA%\hdUE\TextureCache` (`CachePath`, `Scene.cpp`), entries unused for a week removed.
  - Virtual textures: `%LOCALAPPDATA%\hdUE\VirtualTextureCache` (`VirtualTextureBuild.cpp`), manifests unused for a week removed with the chunks no other manifest names (a day's grace for chunks a running build has not named yet).
  - UE's `Saved` (`Logs`, `Config`, `NaniteCache`): `%LOCALAPPDATA%\hdUE\Saved`, where an installed UE game keeps it (`UserSettingsDir()`, `FPaths::ProjectUserDir`), or under `HDUE_USER_DIR` (`-userdir`, `src/client/backend.cpp`).
  - Houdini's host: its log directory (above) and exported `op:` texture images, removed on shutdown (`docs/developer/internals/materials.md`).

## ABI

`include/hdue/bridge.h` is the whole backend ABI: `HDUE_ABI_VERSION` 29, engine 5.8.4. The backend exports one function, `hdue_get_api(version, capacity, &api)`, which fills `HdueApi` (376 bytes: `struct_size`, `abi_version` and 46 function pointers) for exactly `HDUE_ABI_VERSION`, or returns `HDUE_ABI_MISMATCH` (another version) or `HDUE_BUFFER_TOO_SMALL` (capacity under `sizeof(HdueApi)`) without touching the table. `src/client/backend.cpp` and `scripts/hdue_runtime.py` load it once and check its version and size. It does not start UE, and the DLL must stay loaded until process exit. Fixed-width POD fields, UTF-8 strings copied during the call, opaque handles and caller-owned buffers cross it; UE, USD and STL types, exceptions and memory ownership do not. The delegate and backend come from the same build, so there are no optional parts: a change to any function or descriptor bumps the one version.

| Functions | Purpose |
| --- | --- |
| `initialize`, `get_status`, `tick`, `shutdown`, `window_message` | UE's lifetime |
| `create_session`, `destroy_session`, `resize_session` | render targets; resizing keeps the scene |
| `apply_scene`, `update_meshes`, `set_transforms` | meshes, materials, removals; changes to uploaded meshes and transforms without resending geometry |
| `request_render`, `poll_frame`, `copy_frame` | the beauty |
| `set_depth_enabled`, `copy_depth` | linear depth readback |
| `poll_aov`, `set_aov_buffers`, `copy_aov_buffer` | AOV frames; buffer visualizations from one render |
| `upsert_lights`, `get_lighting_status` | UsdLux lights, HDRI, IES, light linking channels |
| `upsert_volume`, `remove_volume`, `upsert_local_fog_volume` | OpenVDB / field volumes, Local Fog Volumes |
| `upsert_groom`, `upsert_post_process_volume`, `upsert_decal` | hair grooms, post-process volumes, decals |
| `upsert_asset`, `remove_asset`, `get_asset_status`, `get_asset_scene_status` | native UE assets in the scene |
| `get_renderer_info`, `set_material_parameters`, `get_material_stats`, `get_load_status` | renderer info, native material parameters, stats; the load status (any thread) |
| `apply_surfaces`, `get_surface_status` | wet surface layer |
| `set_post_process` | post-process settings and cvars |
| `configure_residency`, `get_residency_status` | the Path Tracer's virtual texture warm-up before its samples count |
| `configure_gpu_frames`, `poll_gpu_frame`, `acquire_gpu_frame` | shared D3D12 frames for the host's graphics API |
| `pick_native`, `get_pick_material_info` | ray picks against UE meshes, material info |

Recent versions: 24 groom attributes, materials and instances (`HdueGroomDesc`, `HdueGroomAttribute`); 23 Niagara effects (`HDUE_ASSET_EFFECT`, `HdueAssetDesc` timing); 22 `get_load_status`; 21 decals (`upsert_decal`); 20 volume materials (`HdueVolumeDesc.material`, `parameters`); 19 post-process volumes (`upsert_post_process_volume`); 18 removed the legacy `HdueSceneBatch.lights` (every light goes through `upsert_lights`); 17 animated Sparse Volume Texture frames; 16 volume emission, light functions, realtime refraction and grooms (`upsert_groom`); 15 per-light UE properties and lens distortion; 14 Local Fog Volumes (`upsert_local_fog_volume`); 13 `update_meshes`; 12 folded the twelve separately versioned extension tables and `hdue_resize_session` into `HdueApi`; 11 added the `HDUE_AOV_BUFFERS` and `HDUE_AOV_LIGHTING` requests and the Path Tracer's own albedo and normal; 10 added UV sets (`uv_set_count`, `HdueTextureDesc.uv_set`); 9 texture wrap modes and per-texture sRGB decoding; 8 indexed meshes and runtime MaterialX; 7 the camera projection and depth of field; 6 per-vertex and per-instance colours.

The delegate DLL exports a host-side API of its own (`include/hdue/viewport_api.h`, for the Python host): `hdue_get_viewport_status`, `hdue_set_viewport_up_axis`, `hdue_run_on_ue_thread`, `hdue_set_viewport_materials`, `hdue_set_viewport_surfaces`, `hdue_set_viewport_textures` (each descriptor is versioned by its own `abi_version`: 2 for surfaces, 1 for the others; the literals are checked in `src/houdini/diagnostics.cpp`) and `hdue_shutdown_ue`. Calls validate versions, sizes, capacities, generations and the owning thread. These stay plain exports: the Python host binds each by name with ctypes, and a table would add a getter and a mirror struct for no loader to remove.

## Motion blur

UE's Path Tracer has no motion blur of its own (Movie Render Queue averages sub-frames). hdUE does the same inside the delegate: rprims record their transform samples one frame either side (`SampleTransform`, `SampleInstancerTransform`) and their `velocities`; the camera sprim records its own. When the render camera has an open shutter and something moves, the render pass renders `unreal:motionSamples` sub-frames at times spread over `[shutter:open, shutter:close]`, moving meshes through `set_transforms` (which leaves geometry untouched), and publishes the running average. Instances with time-sampled positions, orientations, scales or matrices (and no velocities) are evaluated at each sub-frame from the instance matrices at every sample time in the window, interpolated as `UsdGeomPointInstancer::ComputeInstanceTransformsAtTime` interpolates the primvars (positions and scales linearly, orientations by slerp; `HdUEInterpolateInstance`). Deforming meshes, and the companion mesh into which a generic prototype's sheared instances are baked (a mesh of its own, split off at Sync: `HdUEStoreShearCompanion`), are re-uploaded per sub-frame; the prototype's other instances only move. Path Tracer samples are divided between sub-frames. AOVs render the unblurred pose at the current time.

## Inspecting a process

The thread table above came from this PowerShell, run against a husk or Houdini PID while it renders (`THREAD_QUERY_INFORMATION` is needed: `GetThreadDescription` returns access denied with the limited right):

```powershell
Add-Type @"
using System; using System.Runtime.InteropServices;
public static class Th {
  [DllImport("kernel32")] static extern IntPtr OpenThread(uint a, bool i, uint id);
  [DllImport("kernel32")] static extern bool CloseHandle(IntPtr h);
  [DllImport("kernel32")] static extern int GetThreadDescription(IntPtr h, out IntPtr d);
  [DllImport("ntdll")] static extern int NtQueryInformationThread(IntPtr h, int c, out IntPtr v, int l, IntPtr r);
  public static string Name(uint id, out long start) {
    IntPtr h = OpenThread(0x40, false, id), p, v; start = 0; string s = "";
    if (h == IntPtr.Zero) return "?";
    if (GetThreadDescription(h, out p) >= 0 && p != IntPtr.Zero) s = Marshal.PtrToStringUni(p);
    if (NtQueryInformationThread(h, 9, out v, IntPtr.Size, IntPtr.Zero) == 0) start = v.ToInt64();
    CloseHandle(h); return s;
  }
}
"@
$p = Get-Process -Id <pid>
$p.Modules | Select ModuleName, FileName
$p.Threads | % { $s = 0L; $n = [Th]::Name([uint32]$_.Id, [ref]$s)
  $m = $p.Modules | ? { $s -ge $_.BaseAddress.ToInt64() -and $s -lt $_.BaseAddress.ToInt64() + $_.ModuleMemorySize }
  "{0}`t{1}`t{2}`t{3}" -f $_.Id, $n, $m.ModuleName, $_.TotalProcessorTime }
```
