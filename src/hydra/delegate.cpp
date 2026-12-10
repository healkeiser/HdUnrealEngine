#include "delegate.h"
#include "depth.h"
#include "surface_settings.h"
#include "scene_bookkeeping.h"
#include "color_management.h"
#include "instancing.h"
#include "displacement.h"
#include "render_tags.h"
#include "cryptomatte.h"
#include "aov_table.h"
#include "pxr/imaging/hio/image.h"
#include "pxr/base/gf/rotation.h"
#include "pxr/base/gf/half.h"
#include "pxr/imaging/hd/renderPass.h"
#include "pxr/imaging/hd/renderIndex.h"
#include "pxr/imaging/hd/rprim.h"
#include "pxr/imaging/hd/renderPassState.h"
#include "pxr/imaging/hd/camera.h"
#include "pxr/imaging/cameraUtil/framing.h"
#include "pxr/imaging/hd/extComputation.h"
#include "pxr/imaging/hd/instancer.h"
#include "pxr/imaging/hd/resourceRegistry.h"
#include "pxr/imaging/hd/tokens.h"
#include "pxr/base/gf/vec4f.h"
#include "pxr/base/vt/types.h"
#include "pxr/base/gf/matrix3d.h"
#include "pxr/base/tf/diagnostic.h"
#include "pxr/base/tf/diagnosticMgr.h"
#include "pxr/base/tf/getenv.h"
#include <optional>
#include "pxr/base/work/loops.h"
#include "pxr/base/tf/stringUtils.h"
#include "pxr/base/js/json.h"
#if defined(HDUE_HOUDINI)
#include "PY/PY_Python.h"
#include "pxr/usd/usd/stage.h"
#include "pxr/usd/usdUtils/stageCache.h"
#endif
#include "pxr/usd/sdf/layer.h"
#include "pxr/usd/sdf/assetPath.h"
#include <cmath>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <map>
#include <array>
#include <set>
#include <unordered_map>
#include <cstring>
#include <fstream>
#include <memory>
#include <limits>
#include <algorithm>
#include <sstream>
#include <condition_variable>
#include <deque>
#include <functional>
#include <future>
#include <thread>
#include <atomic>
#if defined(HDUE_HOUDINI)
#endif
#include <windows.h>
#include "pxr/imaging/hgi/hgi.h"
#include "pxr/imaging/hd/driver.h"
#if defined(HDUE_HOUDINI)
#define HDUE_VIEWPORT_EXPORTS 1  // the viewport_api.h exports are defined below
#include "../houdini/diagnostics.h"
#include "hdue/viewport_api.h"
#include "gpu_frames.h"
#include "pxr/imaging/hgi/tokens.h"
#endif

PXR_NAMESPACE_OPEN_SCOPE
void HdUETakeMeshSyncStats(double& milliseconds, int& count, double& lockWaitMilliseconds);  // prims.cpp
namespace {
// Time Sync threads waited for streamed uploads (HdUEStreamMeshes), summed over threads (HDUE_TRACE_TIMING).
std::atomic<int64_t> streamWaitMicroseconds{0};
// HDUE_TRACE_TIMING output: HDUE_TRACE_FILE when set (Houdini's UI has no visible stderr), else stderr.
FILE* traceSink() {
    static FILE* sink = [] {
        const auto path = TfGetenv("HDUE_TRACE_FILE");
        FILE* file = path.empty() ? nullptr : std::fopen(path.c_str(), "a");
        return file ? file : stderr;
    }();
    return sink;
}
void trace(const char* format, ...);
}  // namespace
namespace {
void traceArgs(const char* format, va_list args) {
    static const bool enabled = TfGetenvBool("HDUE_TRACE_TIMING", false);
    if (!enabled) return;
    static const auto origin = std::chrono::steady_clock::now();
    std::fprintf(traceSink(), "%9.1f ",
                 std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - origin).count());
    std::vfprintf(traceSink(), format, args);
    std::fflush(traceSink());
}
void trace(const char* format, ...) {
    va_list args;
    va_start(args, format);
    traceArgs(format, args);
    va_end(args);
}
}  // namespace
// The same timeline for the GL thread's side (gpu_frames.cpp): which of UE's frames each viewport redraw shows.
void HdUETrace(const char* format, ...) {
    va_list args;
    va_start(args, format);
    traceArgs(format, args);
    va_end(args);
}
namespace {
// Hosts such as husk never start UE. The first delegate created while the
// runtime is cold starts it on its own thread and ticks it from Execute, as
// hdue_usd_render does. UE allows one lifetime per process, so it stays until the process exits (husk
// --restart-delegate creates the next delegate on the same UE).
struct HdUESelfHost {
    std::unique_ptr<hdue::Backend> backend;
    HWND window = nullptr;
    DWORD thread = 0;
    std::atomic<int> delegates{0}, paused{0};
    // Houdini's UI (houdiniUi): UE ticks continuously on this thread while a delegate
    // exists, Execute only submits and polls, and UE outlives individual viewports until hdue_shutdown_ue.
    bool continuous = false;
    // Houdini's UI boots UE on this thread without waiting (as Karma loads); a failed boot is reported here.
    std::mutex bootMutex;
    std::string bootError;
    std::string error() {
        std::lock_guard lock(bootMutex);
        return bootError;
    }
    std::filesystem::path directory;  // the host's working directory, which UE moves to its Binaries
    // UE runs on its own thread: husk calls from one thread, but Live Render creates the delegate on one
    // thread and executes it on others, and UE only accepts calls from the thread that started it.
    std::thread worker;
    std::mutex queueMutex;
    std::condition_variable queueReady;
    std::deque<std::function<void()>> queue;
    // Houdini's UI: called on this thread after each idle tick so finished frames reach the render buffers without
    // waiting for the host to call Execute (keyed by render pass; touched only on this thread).
    std::map<const void*, std::function<void()>> pumps;
    bool pumping = false;  // pumps run right after the loop's tick, so Execute skips its own
    // husk, usdview: an Execute returned before its frame converged, and UE keeps drawing it until tick_pending says
    // it is done. husk calls again about 100 ms later, which UE spent idle: 28% of a 512-sample Path Tracer frame, and
    // UE's own engine loop does not wait between frames. Touched only on this thread.
    bool drawing = false;
    bool stopping = false;
    template <class F>
    auto run(F&& f) -> decltype(f()) {
        if (!worker.joinable() || std::this_thread::get_id() == worker.get_id()) return f();
        std::packaged_task<decltype(f())()> task(std::forward<F>(f));
        auto result = task.get_future();
        {
            std::lock_guard lock(queueMutex);
            queue.emplace_back([&task] { task(); });
        }
        queueReady.notify_one();
        return result.get();
    }
    // Queues f on the UE thread without waiting (Houdini's UI must never block on a UE tick).
    void post(std::function<void()> f) {
        if (!worker.joinable() || std::this_thread::get_id() == worker.get_id()) {
            f();
            return;
        }
        {
            std::lock_guard lock(queueMutex);
            queue.emplace_back(std::move(f));
        }
        queueReady.notify_one();
    }
    void stop() {
        if (!worker.joinable()) return;
        {
            std::lock_guard lock(queueMutex);
            stopping = true;
        }
        queueReady.notify_one();
        worker.join();
    }
    void tick() const {
        if (!backend || GetCurrentThreadId() != thread) return;
        MSG message{};
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        const auto result = backend->api().tick();
        // husk resolves relative output paths against its working directory.
        std::error_code ignored;
        std::filesystem::current_path(directory, ignored);
        backend->require(result, "tick");
    }
};
HdUESelfHost& selfHost() {
    static HdUESelfHost host;
    return host;
}
// husk prints stderr, not Tf diagnostics: what a batch render should know goes there.
void batchWarning(const std::string& message) {
    std::fprintf(stderr, "hdUE warning: %s\n", message.c_str());
    std::fflush(stderr);
}
// husk shows no Tf warning of a render delegate, even at -V 6: hdUE's own (issued from its sources) also go through
// batchWarning, once per message. Houdini's UI and other hosts keep their Tf output.
class HdUEBatchWarnings final : public TfDiagnosticMgr::Delegate {
public:
    HdUEBatchWarnings() { TfDiagnosticMgr::GetInstance().AddDelegate(this); }
    ~HdUEBatchWarnings() override { TfDiagnosticMgr::GetInstance().RemoveDelegate(this); }
    void IssueError(const TfError&) override {}
    void IssueFatalError(const TfCallContext&, const std::string&) override {}
    void IssueStatus(const TfStatus&) override {}
    void IssueWarning(const TfWarning& warning) override {
        static const auto sources = TfStringToLower(std::filesystem::path(__FILE__).parent_path().string());
        if (!TfStringStartsWith(TfStringToLower(warning.GetSourceFileName()), sources)) return;
        auto message = warning.GetCommentary();
        if (TfStringStartsWith(message, "hdUE: ")) message.erase(0, 6);
        std::lock_guard lock(mutex_);
        if (seen_.insert(message).second) batchWarning(message);
    }

private:
    std::mutex mutex_;
    std::set<std::string> seen_;
};
// Ends UE on its own thread and stops that thread. Houdini's UI calls it when Houdini quits (hdue_shutdown_ue); it is
// also the exit handler of every process that started UE. std::atexit in this DLL runs at its detach, after ExitProcess
// has ended UE's thread: UE can no longer shut down, and waiting for that thread, or UE's own teardown, hung the exit.
// The process ends there with its exit code instead (already set during detach). UE cannot shut down from exit()
// either: exit() holds the CRT's exit lock, which UE's module unloads wait for.
void shutdownSelfHost() {
    auto& host = selfHost();
    if (!host.backend) return;
    if (WaitForSingleObject(host.worker.native_handle(), 0) == WAIT_OBJECT_0) {
        DWORD code = 0;
        GetExitCodeProcess(GetCurrentProcess(), &code);
        TerminateProcess(GetCurrentProcess(), code);
    }
    host.run([&] {
        try {
            host.tick();
            host.backend->shutdown();
        } catch (const std::exception& e) {
            std::fprintf(stderr, "hdUE shutdown: %s\n", e.what());
        }
        if (host.window) DestroyWindow(host.window);
        host.window = nullptr;
    });
    host.stop();
    host.backend.reset();
}
// Runs f on the thread that owns UE: hdUE's own UE thread, or inline.
void ueRun(const std::function<void()>& f) {
    auto& host = selfHost();
    if (host.worker.joinable()) {
        host.run(f);
        return;
    }
    f();
}
// The session whose scene this thread prepares or renders: HdUEWarnOnce dedupes and records its warnings there, so a
// new viewport or Live Render session warns again and lists what it skipped (renderStats).
thread_local HdUEState* warnSession = nullptr;
struct WarnScope {
    HdUEState* previous;
    explicit WarnScope(HdUEState& state) : previous(std::exchange(warnSession, &state)) {}
    ~WarnScope() { warnSession = previous; }
};
}  // namespace
void HdUEWarnOnce(const std::string& message) {
    if (auto* session = warnSession) {
        std::lock_guard lock(session->warningsMutex);
        if (!session->warned.insert(message).second) return;
        session->warnings.push_back(message);
    } else {
        static std::mutex warnedMutex;
        static std::set<std::string> warned;
        std::lock_guard lock(warnedMutex);
        if (!warned.insert(message).second) return;
    }
    // husk prints each message once per process whatever the session (HdUEBatchWarnings).
    TF_WARN("%s", message.c_str());
}
// Karma and RenderMan name the beauty Ci or C; treat them like Hydra's color.
TfToken HdUEBeauty(const TfToken& name) {
    return name == TfToken("Ci") || name == TfToken("C") || name == TfToken("beauty") ? HdAovTokens->color : name;
}
namespace {
LRESULT CALLBACK selfHostWindow(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    const auto& host = selfHost();
    if (host.backend && host.backend->initialized()) {
        int64_t result = 0;
        if (host.backend->api().window_message(reinterpret_cast<uint64_t>(window), message, uint64_t(wparam),
                                               int64_t(lparam), &result) == HDUE_OK)
            return LRESULT(result);
    }
    return DefWindowProcW(window, message, wparam, lparam);
}
// A UTF-8 string as a path (std::filesystem::u8path is deprecated in C++20).
std::filesystem::path utf8Path(std::string_view text) {
    return std::u8string_view(reinterpret_cast<const char8_t*>(text.data()), text.size());
}
// backend_dll / runtime_project from the runtime profile named by HDUE_RUNTIME_CONFIG.
// Relative paths resolve against the profile's folder, as in hdue_houdini.runtime_config.
std::string runtimeConfig(const char* key) {
    const auto path = TfGetenv("HDUE_RUNTIME_CONFIG");
    if (path.empty()) return {};
    const auto file_path = utf8Path(path);
    std::ifstream file(file_path);
    std::stringstream text;
    text << file.rdbuf();
    const auto root = JsParseString(text.str());
    if (!root.IsObject()) return {};
    const auto& object = root.GetJsObject();
    const auto it = object.find(key);
    if (it == object.end() || !it->second.IsString()) return {};
    const auto value = utf8Path(it->second.GetString());
    if (value.is_absolute()) return it->second.GetString();
    const auto resolved = (std::filesystem::absolute(file_path).parent_path() / value).lexically_normal().u8string();
    return std::string(resolved.begin(), resolved.end());
}
// Houdini's interactive UI (not husk or hython), from the process executable. UE starts with the first delegate, and
// Hydra says nothing usable by then: the viewport's delegate is created with no settings (houdini:viewport follows),
// and both the viewport and husk send houdini:renderer = husk.
std::wstring processName() {
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    auto name = std::filesystem::path(path).filename().wstring();
    for (auto& c : name) c = wchar_t(towlower(c));
    return name;
}
bool houdiniUi() {
    const auto name = processName();
    for (const auto* gui :
         {L"houdini.exe", L"houdinifx.exe", L"houdinicore.exe", L"basehoudini.exe", L"happrentice.exe", L"hindie.exe",
          L"hescape.exe", L"hedu.exe", L"heducation.exe", L"hexper.exe"})
        if (name == gui) return true;
    return false;
}
// Starts UE on hdUE's thread and ticks it until its world and RHI are ready. wait = false (Houdini's UI) returns at
// once: work posted meanwhile runs once UE is ready, and a failure is kept in HdUESelfHost::bootError.
// Whether the foreground window belongs to this process (Houdini, or one of its floating panels).
bool hostForeground() {
    DWORD process = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &process);
    return process == GetCurrentProcessId();
}
void startSelfHost(const std::string& dll, const std::string& project, bool wait) {
    auto& host = selfHost();
    if (project.empty())
        throw std::runtime_error("hdUE cannot start UE without runtime_project in HDUE_RUNTIME_CONFIG");
    auto started = std::make_shared<std::promise<void>>();
    auto ready = started->get_future();
    host.stopping = false;
    host.continuous = houdiniUi();
    host.worker = std::thread([&host, dll, project, started] {
        try {
            const auto instance = GetModuleHandleW(nullptr);
            WNDCLASSW cls{};
            cls.hInstance = instance;
            cls.lpfnWndProc = selfHostWindow;
            cls.lpszClassName = L"HdUESelfHost";
            RegisterClassW(&cls);
            host.window = CreateWindowExW(0, cls.lpszClassName, L"hdUE", WS_OVERLAPPEDWINDOW, 0, 0, 640, 360, nullptr,
                                          nullptr, instance, nullptr);
            if (!host.window) throw std::runtime_error("hdUE cannot create its UE host window");
            host.backend = std::make_unique<hdue::Backend>(utf8Path(dll));
            host.thread = GetCurrentThreadId();
            // Returns once UE's world and RHI are up (the backend is then ready), or throws.
            host.backend->boot(reinterpret_cast<uint64_t>(instance), reinterpret_cast<uint64_t>(host.window), project,
                               host.continuous);
            std::atexit([] { shutdownSelfHost(); });
            started->set_value();
        } catch (const std::exception& e) {
            {
                std::lock_guard lock(host.bootMutex);
                host.bootError = e.what();
            }
            host.backend.reset();
            started->set_exception(std::current_exception());
            // Keep serving the queue: work posted meanwhile fails with UE's errors instead of waiting forever.
        }
        for (;;) {
            std::function<void()> task;
            {
                std::unique_lock lock(host.queueMutex);
                const auto due = [&host] { return host.stopping || !host.queue.empty(); };
                // UE idles while every viewport is paused, and between husk's Executes once its frame is drawn.
                const bool ticking = host.continuous ? host.delegates > host.paused : host.drawing;
                // Houdini's UI: once the frame is drawn (tick_pending), UE ticks at its editor's rates, 120 Hz in the
                // foreground (t.MaxFPS of UE's editor) and 3 Hz behind another application (Use Less CPU when in
                // Background, EditorEngine.cpp), for the background builds and streaming. Queued work wakes it.
                const auto wait = !host.continuous   ? std::chrono::milliseconds(0)
                                  : host.drawing     ? std::chrono::milliseconds(2)
                                  : hostForeground() ? std::chrono::milliseconds(8)
                                                     : std::chrono::milliseconds(333);
                if (ticking)
                    host.queueReady.wait_for(lock, wait, due);
                else
                    host.queueReady.wait(lock, due);
                if (host.stopping && host.queue.empty()) return;
                if (!host.queue.empty()) {
                    task = std::move(host.queue.front());
                    host.queue.pop_front();
                }
            }
            if (task) {
                const auto start = std::chrono::steady_clock::now();
                try {
                    task();
                } catch (const std::exception& e) {
                    TF_RUNTIME_ERROR("hdUE UE-thread task: %s", e.what());
                } catch (...) {
                    TF_RUNTIME_ERROR("hdUE UE-thread task failed");
                }
                if (host.continuous) host.drawing = true;  // a request or an edit: tick promptly until it is drawn
                const double ms =
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
                if (ms > 20) trace("hdUE slow task: %.1f ms\n", ms);
            } else {
                const auto start = std::chrono::steady_clock::now();
                try {
                    host.tick();
                    if (host.drawing || host.continuous)
                        host.drawing = host.backend->api().tick_pending() == HDUE_PENDING;
                } catch (const std::exception& e) {
                    host.drawing = false;  // the next Execute reports it
                    TF_RUNTIME_ERROR("hdUE tick: %s", e.what());
                }
                host.pumping = true;
                for (auto& [key, pump] : host.pumps) {
                    try {
                        pump();
                    } catch (const std::exception& e) {
                        TF_RUNTIME_ERROR("hdUE UE-thread task: %s", e.what());
                    } catch (...) {
                        TF_RUNTIME_ERROR("hdUE UE-thread task failed");
                    }
                }
                host.pumping = false;
                const double ms =
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
                if (ms > 20) trace("hdUE slow tick: %.1f ms\n", ms);
            }
        }
    });
    if (!wait) return;
    try {
        ready.get();
    } catch (...) {
        host.stop();  // the thread keeps serving its queue after a failed boot: join alone waited forever
        throw;
    }
}
}  // namespace
bool HdUEAssetBoundsCm(const std::string& asset, GfVec3d& min, GfVec3d& max) {
    // The runtime profile and its catalog read once per version of their files: the adapter asks for every asset prim
    // of a stage (the profile was parsed per prim, also when it names no catalog), and an import during the session
    // adds assets to the catalog, or names a new catalog in the profile (hdue_ue_import.merge_catalog).
    static std::mutex mutex;
    static std::string cachedProfile, path, cachedPath;
    static std::filesystem::file_time_type profileTime, cachedTime;
    static JsValue cached;
    std::lock_guard lock(mutex);
    std::error_code ignored;
    const auto profile = TfGetenv("HDUE_RUNTIME_CONFIG");
    if (const auto time = std::filesystem::last_write_time(utf8Path(profile), ignored);
        profile != cachedProfile || time != profileTime) {
        cachedProfile = profile;
        profileTime = time;
        path = runtimeConfig("asset_catalog");
    }
    if (path.empty()) return false;
    const auto time = std::filesystem::last_write_time(utf8Path(path), ignored);
    if (path != cachedPath || time != cachedTime) {
        std::ifstream file(utf8Path(path));
        std::stringstream text;
        text << file.rdbuf();
        cached = JsParseString(text.str());
        cachedPath = path;
        cachedTime = time;
    }
    if (!cached.IsObject()) return false;
    const auto& assets = cached.GetJsObject().find("assets");
    if (assets == cached.GetJsObject().end() || !assets->second.IsObject()) return false;
    const auto entry = assets->second.GetJsObject().find(asset);
    if (entry == assets->second.GetJsObject().end() || !entry->second.IsObject()) return false;
    const auto bounds = entry->second.GetJsObject().find("bounds_cm");
    if (bounds == entry->second.GetJsObject().end() || !bounds->second.IsObject()) return false;
    const auto corner = [&](const char* name, GfVec3d& out) {
        const auto it = bounds->second.GetJsObject().find(name);
        if (it == bounds->second.GetJsObject().end() || !it->second.IsArray() || it->second.GetJsArray().size() != 3)
            return false;
        for (int i = 0; i < 3; ++i) {
            const auto& v = it->second.GetJsArray()[i];
            out[i] = v.IsInt() ? double(v.GetInt64()) : v.GetReal();
        }
        return true;
    };
    return corner("min", min) && corner("max", max);
}
HdRprim* HdUECreateMesh(const SdfPath&);
HdRprim* HdUECreatePoints(const SdfPath&);
HdRprim* HdUECreateCurves(const SdfPath&);
HdRprim* HdUECreateVolume(const SdfPath&);
HdBprim* HdUECreateField(const SdfPath&);
HdInstancer* HdUECreateInstancer(HdSceneDelegate*, const SdfPath&);
HdSprim* HdUECreateMaterial(const SdfPath&);
HdSprim* HdUECreateCamera(const SdfPath&);
std::array<float, 7> HdUECameraLensDistortion(const HdCamera*);  // K1, K2, K3, P1, P2, principal point
HdSprim* HdUECreateLight(const SdfPath&, uint32_t);
HdSprim* HdUECreateUnsupportedLight(const SdfPath&, const TfToken&);
HdSprim* HdUECreateActor(const SdfPath&, HdUEActorData::Kind);
void HdUERefreshWetMasks(HdUEState&, HdRenderIndex*);
void HdUERepullMeshes(HdUEState&, HdRenderIndex*);

HdUEState::~HdUEState() {
    if (session && backend) backend->api().destroy_session(session);
}
void HdUEState::erase(const std::string& id) {
    std::lock_guard lock(mutex);
    if (const auto mesh = meshes.find(id); mesh != meshes.end()) {
        erasedMeshes[id] = std::move(mesh->second);
        meshes.erase(mesh);
    }
    HdUEDropShearCompanion(*this, id);  // a revived prototype's Sync stores it again
    materials.erase(id);
    lights.erase(id);
    volumes.erase(id);
    dirtyVolumes.erase(id);
    actors.erase(id);
    dirtyActors.erase(id);
    grooms.erase(id);
    dirtyGrooms.erase(id);
    // geometryRevisions[id] stays until the removal reaches UE (submit), so a revived mesh keeps its revision.
    dirtyMeshes.erase(id);
    movedMeshes.erase(id);
    dirtyMaterials.erase(id);
    dirtyLights.erase(id);
    removed.insert(id);
    ++revision;
}
namespace {
constexpr const char* AutoKey = "unreal:viewer:key";
constexpr const char* AutoFill = "unreal:viewer:fill";
bool active(const HdUELightData& light) {
    return light.visible && std::isfinite(light.intensity) && light.intensity > 0 &&
           (light.color[0] > 0 || light.color[1] > 0 || light.color[2] > 0);
}
// Callers read the mapping (a host setting) once, not once per prim.
std::string asset(const VtDictionary& mapping, const std::string& id) {
    const auto it = mapping.find(id);
    return it != mapping.end() && it->second.IsHolding<std::string>() ? it->second.UncheckedGet<std::string>() : "";
}
}  // namespace
std::string HdUESettingText(const VtValue& value) {
    if (value.IsHolding<SdfAssetPath>()) {
        const auto& asset = value.UncheckedGet<SdfAssetPath>();
        return asset.GetResolvedPath().empty() ? asset.GetAssetPath() : asset.GetResolvedPath();
    }
    return value.IsHolding<bool>() ? (value.UncheckedGet<bool>() ? "True" : "False") : TfStringify(value);
}
namespace {
// What converting a mesh's arrays into its upload descriptor reads from the state, captured under the state lock.
struct MeshConversion {
    HdUEState::Converter convert;
    GfMatrix4d basis{1}, inverse{1};
    bool requireNanite = false, cullBackface = true;
    // UE's USD Stage Nanite Triangle Threshold: smaller meshes stay regular static meshes, which ray tracing (the Path
    // Tracer, Lumen hit lighting) traces at full resolution rather than as Nanite's coarse fallback mesh.
    int64_t naniteTriangleThreshold = 1000000;
};
// One scene upload, with copies of everything its descriptors point to. prepareScene fills it under the state lock;
// sendScene hands it to UE without the lock, so Hydra Sync and Houdini's UI never wait for UE's apply (seconds on
// large scenes); finishScene records the result under the lock again.
struct ScenePacket : HdUESceneSets {
    // Owned storage. Deques: their elements never move, so descriptor pointers into them stay valid.
    std::deque<std::string> text;
    std::deque<std::vector<float>> floats;
    std::deque<std::vector<double>> doubles;
    std::deque<std::vector<uint32_t>> indices;
    std::deque<std::vector<int32_t>> ids;
    std::deque<std::vector<HdueMaterialParameter>> parameters;
    std::deque<std::vector<const char*>> strings;
    // Thread-safe: convertDeferred's workers own their meshes' arrays at once (a deque keeps its elements in place).
    const char* own(std::string value) {
        std::lock_guard lock(ownMutex);
        return text.emplace_back(std::move(value)).c_str();
    }
    template <class T, class Store>
    const T* own(Store& store, std::vector<T> values) {
        if (values.empty()) return nullptr;
        std::lock_guard lock(ownMutex);
        return store.emplace_back(std::move(values)).data();
    }
    std::mutex ownMutex;
    // Motion blur: deforming meshes uploaded with their points at a sub-frame time instead of their stored points, and
    // sheared-instance companions (bakedInstances) baked at the sub-frame's instance matrices.
    std::map<std::string, std::vector<GfVec3f>> points;
    std::map<std::string, std::vector<GfMatrix4d>> instances;
    // Gives the sets back after a failed upload (HdUESceneSets::giveBack), with the meshes it released when taken.
    void giveBack(HdUEState& state) const {
        std::set<std::string> taken;
        for (const auto& deferred : this->deferred) taken.insert(deferred.mesh.id);
        HdUESceneSets::giveBack(state, taken);
    }
    uint64_t revision = 0;
    bool firstBatch = false;
    bool stream = false;  // a streaming batch during Sync (HdUEStreamMeshes)
    // Descriptors.
    std::vector<HdueMeshDesc> meshes;
    std::vector<HdueMeshTransform> moves;  // movedMeshes, through set_transforms after apply_scene
    // Released meshes whose material, visibility or sidedness changed, through update_meshes after apply_scene
    // (their rprims in updateSources); reupload: those UE needs in full.
    std::vector<HdueMeshUpdate> updates;
    std::vector<std::string> updateSources, reupload;  // reupload: mesh ids
    std::vector<HdueMaterialDesc> materials;
    std::vector<HdueLight> extendedLights;
    std::vector<HdueAssetDesc> sceneAssets;
    std::vector<HdueVolumeDesc> volumes;
    std::vector<std::pair<std::string, VtFloatArray>> volumeGrids;  // recorded in the state once sent (finishScene)
    std::vector<HdueLocalFogVolumeDesc> localFogs;
    std::vector<HduePostProcessVolumeDesc> postProcessVolumes;
    std::vector<HdueDecalDesc> decals;
    std::vector<HdueGroomDesc> grooms;
    std::deque<std::vector<HdueGroomAttribute>> groomAttributes;
    std::vector<HdueMaterialUpdate> materialUpdates;
    std::vector<HdueWetBinding> wet;
    std::vector<const char*> removed, removedAssets;
    std::vector<std::string> genericMeshes;  // non-native meshes, whose geometry revision the upload advances
    // Meshes that free their arrays once uploaded (releasable): prepareMeshes moves the arrays here and leaves them
    // released in the state, and convertDeferred builds their descriptors after the state lock is released. Built
    // under the lock, a 1 GB streaming batch held it for 0.7 s while every Hydra Sync thread waited.
    struct Deferred {
        HdUEMeshData mesh;
        std::string nativeAsset;
        bool visible = false;
    };
    std::vector<Deferred> deferred;
    MeshConversion conversion;
    uint64_t releasedBytes = 0;
    int releasedMeshes = 0;
    bool autoLight = false, surfaceUpdate = false, sendLinks = false;
    std::map<std::string, uint32_t> linkedLights, linkedObjects;  // prepareLinks
    int cameraLights = 0;
    uint32_t nativeLights = 0;
};
GfMatrix4d sceneBasis(const HdUEState& state) {
    GfMatrix4d basis(1);
    for (int r = 0; r < 3; ++r) {
        GfVec3d e(0);
        e[r] = 1;
        const auto v = state.convert(e);
        for (int c = 0; c < 3; ++c) basis[r][c] = v[c];
    }
    return basis;
}
void rowMajor(const GfMatrix4d& m, double* out) {
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) out[r * 4 + c] = m[r][c];
}
// A UE material parameter of material from a host value; none (with a warning) for a type UE parameters cannot hold.
// A colour the host marks as authored in the OCIO scene_linear role ({"sceneLinearColor": value},
// materialx_controls.py) is converted to UE's linear Rec.709, as the render-time translation converts authored colours.
std::optional<HdueMaterialParameter> materialParameter(ScenePacket& packet, const std::string& material,
                                                       const std::string& name, const VtValue& value) {
    if (value.IsHolding<VtDictionary>()) {
        const auto& marked = value.UncheckedGet<VtDictionary>();
        if (const auto color = marked.find("sceneLinearColor");
            marked.size() == 1 && color != marked.end() &&
            (color->second.IsHolding<GfVec3f>() || color->second.IsHolding<GfVec4f>())) {
            auto p = materialParameter(packet, material, name, color->second);
            const auto linear = HdUEFromSceneLinear(GfVec3f(p->value[0], p->value[1], p->value[2]));
            for (int c = 0; c < 3; ++c) p->value[c] = linear[c];
            return p;
        }
    }
    HdueMaterialParameter p{};
    p.name = packet.own(name);
    if (value.IsHolding<float>() || value.IsHolding<double>() || value.IsHolding<int>() || value.IsHolding<int64_t>() ||
        value.IsHolding<bool>()) {
        p.type = HDUE_PARAMETER_SCALAR;
        p.value[0] = value.IsHolding<float>()    ? value.UncheckedGet<float>()
                     : value.IsHolding<double>() ? float(value.UncheckedGet<double>())
                     : value.IsHolding<int>()    ? float(value.UncheckedGet<int>())
                     : value.IsHolding<bool>()   ? float(value.UncheckedGet<bool>())
                                                 : float(value.UncheckedGet<int64_t>());
    } else if (value.IsHolding<GfVec2f>() || value.IsHolding<GfVec2d>()) {
        // UE material parameters are scalars or 4-vectors: a 2-vector parameter reads the first two components.
        p.type = HDUE_PARAMETER_VECTOR;
        p.value[3] = 1;
        const auto v =
            value.IsHolding<GfVec2f>() ? GfVec2d(value.UncheckedGet<GfVec2f>()) : value.UncheckedGet<GfVec2d>();
        for (int c = 0; c < 2; ++c) p.value[c] = float(v[c]);
    } else if (value.IsHolding<GfVec3f>() || value.IsHolding<GfVec3d>()) {
        p.type = HDUE_PARAMETER_VECTOR;
        p.value[3] = 1;
        const auto v =
            value.IsHolding<GfVec3f>() ? GfVec3d(value.UncheckedGet<GfVec3f>()) : value.UncheckedGet<GfVec3d>();
        for (int c = 0; c < 3; ++c) p.value[c] = float(v[c]);
    } else if (value.IsHolding<GfVec4f>()) {
        p.type = HDUE_PARAMETER_VECTOR;
        for (int c = 0; c < 4; ++c) p.value[c] = value.UncheckedGet<GfVec4f>()[c];
    } else if (value.IsHolding<std::string>()) {
        p.type = HDUE_PARAMETER_TEXTURE;
        p.texture_asset = packet.own(value.UncheckedGet<std::string>());
    } else {
        HdUEWarnOnce("hdUE skips parameter " + name + " of material " + material + ": unsupported value type " +
                     value.GetTypeName());
        return std::nullopt;
    }
    return p;
}
// The file for a texture path: host images (op:, opdef:) through the host's map, empty until it exported them.
// Colour images are converted to linear Rec.709 from colorSpace (HdUELinearRec709Texture).
std::string textureFile(HdUEState& state, const std::string& file, bool convert = false,
                        const std::string& colorSpace = {}) {
    if (!HdUEHostTexture(file)) return file;
    const auto files = state.setting<VtDictionary>("opTextures", {});
    const auto it = files.find(file);
    if (it == files.end() || !it->second.IsHolding<std::string>()) {
        // Only Houdini's UI evaluates op: paths (its hdUE host exports the images): husk has no node to cook.
        static std::mutex warnedMutex;
        static std::set<std::string> warned;
        std::lock_guard lock(warnedMutex);
        if (!selfHost().continuous && warned.insert(file).second)
            batchWarning(
                "renders " + file +
                " untextured: only Houdini's viewport evaluates op: paths. Save the image to a file for husk.");
        return {};
    }
    return convert ? HdUELinearRec709Texture(it->second.UncheckedGet<std::string>(), colorSpace)
                   : it->second.UncheckedGet<std::string>();
}
// Whether a displacement image's header size can be read: the size is allocated before reading, so refuse what no GPU
// texture could hold (16384, the D3D12 2D limit the backend uses) and a bad header cannot ask for tens of GB.
bool displacementSizeOk(const std::string& file, int width, int height) {
    constexpr int maxSize = 16384;
    if (width > 0 && height > 0 && width <= maxSize && height <= maxSize) return true;
    HdUEWarnOnce("hdUE skips the displacement image " + file + ": " + std::to_string(width) + "x" +
                 std::to_string(height) + " is outside 1-" + std::to_string(maxSize));
    return false;
}
// A displacement image through USD's image readers and asset resolver: builds without Houdini have no OpenImageIO.
HdUEImage hioImage(const std::string& file) {
    HdUEImage image;
    const auto source = HioImage::OpenForReading(file);
    if (!source) return image;
    HioImage::StorageSpec spec;
    spec.width = source->GetWidth();
    spec.height = source->GetHeight();
    spec.format = source->GetFormat();
    if (source->GetBytesPerPixel() <= 0 || !displacementSizeOk(file, spec.width, spec.height)) return image;
    std::vector<uint8_t> raw(size_t(spec.width) * spec.height * source->GetBytesPerPixel());
    spec.data = raw.data();
    const auto type = HioGetHioType(spec.format);
    if (raw.empty() || !source->Read(spec)) return image;
    const size_t count = size_t(spec.width) * spec.height * HioGetComponentCount(spec.format);
    image.texels.resize(count);
    for (size_t i = 0; i < count; ++i) switch (type) {
            case HioTypeUnsignedByte:
            case HioTypeUnsignedByteSRGB:
                image.texels[i] = raw[i] / 255.f;
                break;
            case HioTypeUnsignedShort:
                image.texels[i] = reinterpret_cast<const uint16_t*>(raw.data())[i] / 65535.f;
                break;
            case HioTypeHalfFloat:
                image.texels[i] = reinterpret_cast<const GfHalf*>(raw.data())[i];
                break;
            case HioTypeFloat:
                image.texels[i] = reinterpret_cast<const float*>(raw.data())[i];
                break;
            default:
                return {};
        }
    image.width = spec.width;
    image.height = spec.height;
    image.channels = HioGetComponentCount(spec.format);
    return image;
}
// A displacement image as floats; empty when it cannot be read.
HdUEImage displacementImage(const std::string& file) {
    if (file.empty()) return {};
#if defined(HDUE_HOUDINI)
    // Read as UE reads its textures. USD's EXR reader knows only the R, G, B, A and Y channels: the C.Z plane of a
    // single-channel Houdini image (each of Houdini's own *_height.rat maps, converted) read as zeros and displaced
    // nothing, silently. A path OpenImageIO cannot open (one only USD's asset resolver opens) goes to USD's readers.
    auto image =
        HdUEReadImageFloats(file, [&](int width, int height) { return displacementSizeOk(file, width, height); });
    if (!image.texels.empty()) return image;
#endif
    return hioImage(file);
}
void prepareMaterials(HdUEState& state, ScenePacket& packet) {
    const auto nativeMaterials = state.setting<VtDictionary>("nativeMaterialAssets", {});
    const float units = float(state.setting<double>("metersPerUnit", 0.01) * 100);
    for (const auto& id : packet.dirtyMaterials) {
        const auto& data = state.materials.at(id);
        HdueMaterialDesc desc{};
        desc.id = packet.own(data.id);
        desc.native_asset = packet.own(asset(nativeMaterials, id));
        if (!*desc.native_asset && !data.nativeAsset.empty()) {
            desc.native_asset = packet.own(data.nativeAsset);
            std::vector<HdueMaterialParameter> parameters;
            for (const auto& [name, value] : data.nativeParameters)
                if (const auto p = materialParameter(packet, data.id, name, value)) parameters.push_back(*p);
            HdueMaterialUpdate update{};
            update.struct_size = sizeof(update);
            update.material_id = desc.id;
            update.parameter_count = uint32_t(parameters.size());
            update.parameters = packet.own(packet.parameters, std::move(parameters));
            packet.materialUpdates.push_back(update);
        }
        // A material mapped to a cooked asset renders as that asset, whatever hdUE makes of its network.
        if (!*desc.native_asset) HdUEWarnMaterial(data);
        for (int i = 0; i < 3; ++i) {
            desc.base_color[i] = data.color[i];
            desc.emissive_color[i] = data.emissive[i];
        }
        desc.base_color[3] = data.opacity;
        desc.metallic = data.metallic;
        desc.roughness = data.roughness;
        desc.opacity_threshold = data.opacityThreshold;
        desc.flags = data.vertexColor ? HDUE_MATERIAL_VERTEX_COLOR : 0;
        std::copy(data.uvTransform.begin(), data.uvTransform.end(), desc.uv_transform);
        for (int slot = 0; slot < HDUE_TEXTURE_SLOT_COUNT; ++slot) {
            const auto& texture = data.textures[slot];
            auto& out = desc.textures[slot];
            out.file = packet.own(textureFile(state, texture.file, texture.convert, texture.colorSpace));
            out.wrap[0] = texture.wrap[0];
            out.wrap[1] = texture.wrap[1];
            out.encoding = texture.encoding;
            out.uv_set = texture.uvSet;
            for (int i = 0; i < 4; ++i) {
                out.scale[i] = texture.scale[i];
                out.bias[i] = texture.bias[i];
                out.channel_mask[i] = texture.mask[i];
            }
        }
        // Displacement moves the mesh's vertices when it is packed (prepareMeshes).
        desc.textures[HDUE_TEXTURE_DISPLACEMENT] = {};
        desc.occlusion = data.occlusion;
        desc.clearcoat = data.clearcoat;
        desc.clearcoat_roughness = data.clearcoatRoughness;
        desc.ior = data.ior;
        for (int i = 0; i < 3; ++i) desc.specular_color[i] = data.specularColor[i];
        if (data.specularWorkflow) desc.flags |= HDUE_MATERIAL_SPECULAR_WORKFLOW;
        desc.subsurface = data.subsurface;
        desc.sheen = data.sheen;
        desc.sheen_roughness = data.sheenRoughness;
        for (int i = 0; i < 3; ++i) {
            desc.subsurface_color[i] = data.subsurfaceColor[i];
            desc.subsurface_radius[i] = data.subsurfaceRadius[i] * units;
            desc.sheen_color[i] = data.sheenColor[i];
            desc.coat_color[i] = data.coatColor[i];
            desc.transmission_color[i] = data.transmissionColor[i];
        }
        desc.transmission = data.transmission;
        desc.transmission_depth = float(data.transmissionDepth * units);
        if (data.thinWalled) desc.flags |= HDUE_MATERIAL_THIN_WALLED;
        if (data.subsurfaceBaseTexture) desc.flags |= HDUE_MATERIAL_SUBSURFACE_BASE_TEXTURE;
        if (data.sheenBaseTexture) desc.flags |= HDUE_MATERIAL_SHEEN_BASE_TEXTURE;
        packet.materials.push_back(desc);
        if (HdUETraceScene())
            std::fprintf(stderr, "hdUE material %s rgb=(%g,%g,%g) native=%s\n", desc.id, desc.base_color[0],
                         desc.base_color[1], desc.base_color[2], desc.native_asset ? desc.native_asset : "");
    }
    // Native material parameter overrides.
    const auto overrides = state.setting<VtDictionary>("nativeMaterialParameters", {});
    for (const auto& id : packet.dirtyMaterials) {
        if (state.materials.find(id) == state.materials.end()) continue;
        const auto entry = overrides.find(id);
        if (entry == overrides.end()) continue;
        if (asset(nativeMaterials, id).empty() || !entry->second.IsHolding<VtDictionary>()) {
            HdUEWarnOnce("hdUE skips the native material parameters of " + id +
                         ": it has no cooked material, or its parameters are not a dictionary");
            continue;
        }
        std::vector<HdueMaterialParameter> parameters;
        for (const auto& [name, value] : entry->second.UncheckedGet<VtDictionary>())
            if (const auto p = materialParameter(packet, id, name, value)) parameters.push_back(*p);
        HdueMaterialUpdate update{};
        update.struct_size = sizeof(update);
        update.material_id = packet.own(id);
        update.parameter_count = uint32_t(parameters.size());
        update.parameters = packet.own(packet.parameters, std::move(parameters));
        packet.materialUpdates.push_back(update);
    }
}
// A set_material_parameters update of id's material instance with the host's parameters for material (a volume's or
// a decal's bound Substrate Builder material); none when the host has none.
void addParameterUpdate(ScenePacket& packet, const VtDictionary& overrides, const std::string& id,
                        const std::string& material) {
    const auto entry = overrides.find(material);
    if (entry == overrides.end() || !entry->second.IsHolding<VtDictionary>()) return;
    std::vector<HdueMaterialParameter> parameters;
    for (const auto& [name, value] : entry->second.UncheckedGet<VtDictionary>())
        if (const auto p = materialParameter(packet, material, name, value)) parameters.push_back(*p);
    if (parameters.empty()) return;
    HdueMaterialUpdate update{};
    update.struct_size = sizeof(update);
    update.material_id = packet.own(id);
    update.parameter_count = uint32_t(parameters.size());
    update.parameters = packet.own(packet.parameters, std::move(parameters));
    packet.materialUpdates.push_back(update);
}
// The mesh diced and displaced by its material's displacement (displacement.h), in object space and units; nullopt when
// its material does not displace. ponytail: meshes with surface effects keep their vertices (their masks are per
// uploaded vertex).
std::optional<HdUEDicedMesh> displaced(HdUEState& state, const HdUEMeshData& data, const std::vector<GfVec3f>& points) {
    const auto material = state.materials.find(data.material);
    if (material == state.materials.end() || data.normals.size() != points.size() ||
        (state.wetBindings && !HdUEWetSettings(*state.wetBindings, data).empty()))
        return std::nullopt;
    const auto& texture = material->second.textures[HDUE_TEXTURE_DISPLACEMENT];
    const float constant = material->second.displacement;
    if (texture.file.empty() && constant == 0) return std::nullopt;
    HdUEDicedMesh mesh{points, data.normals, data.colors, {}, data.indices};
    if (data.uv.size() == points.size()) {
        mesh.uvs.push_back(data.uv);
        mesh.uvs.insert(mesh.uvs.end(), data.uvSets.begin(), data.uvSets.end());
    }
    const auto image = texture.file.empty() ? HdUEImage() : displacementImage(textureFile(state, texture.file));
    const bool textured = !image.texels.empty() && texture.uvSet < mesh.uvs.size();
    if (!texture.file.empty() && !textured)
        batchWarning("cannot displace with " + texture.file + " (unreadable, or the mesh lacks its UVs)");
    if (textured) HdUEDice(mesh, HdUEDiceLevels(mesh.indices.size() / 3, size_t(image.width) * image.height));
    const auto& m = material->second.uvTransform;
    HdUEDisplace(
        mesh,
        [&](size_t i) {
            if (!textured) return constant;
            const float u = mesh.uvs[texture.uvSet][i][0], v = 1 - mesh.uvs[texture.uvSet][i][1];  // UE UVs
            return image.sample(GfVec2f(m[0] * u + m[1] * v + m[2], m[3] * u + m[4] * v + m[5]), texture.wrap,
                                texture.scale, texture.bias, texture.mask);
        },
        textured);
    return mesh;
}
// Surface effects edit vertex colours after upload, and deforming meshes upload again per motion blur sub-frame, so
// their meshes stay editable (dynamic) in UE: a static mesh rebuilt its cards and Nanite data every sub-frame. A moving
// sheared-instance companion uploads again per sub-frame (applyMotion) likewise.
bool editable(const HdUEState& state, const HdUEMeshData& data) {
    return (state.wetBindings && !HdUEWetSettings(*state.wetBindings, data).empty()) || !data.deformTimes.empty() ||
           (data.bakedInstances && data.moving());
}
// A generic mesh's upload descriptor from its arrays (points: the stored ones, or a motion blur sub-frame's; diced: its
// displaced form), its arrays owned by the packet; nullopt when it has nothing to draw. Reads no state and only owns
// into the packet: deferred meshes convert on workers without the state lock (convertDeferred), and addMesh adds the
// result.
std::optional<HdueMeshDesc> convertMesh(const MeshConversion& conversion, const HdUEMeshData& data,
                                        const std::vector<GfVec3f>& points, const std::optional<HdUEDicedMesh>& diced,
                                        const std::vector<GfMatrix4d>* subFrameInstances,
                                        const std::string& nativeAsset, bool visible, bool editable,
                                        ScenePacket& packet) {
    // Vertices are local: the actor's transform or each instance matrix carries the placement. A shearing
    // transform, which a UE transform cannot hold, is baked into the vertices of a generic mesh.
    const bool baked = !data.instanced && nativeAsset.empty() && HdUEShears(data.transform);
    const GfMatrix4d bake = baked ? data.transform : GfMatrix4d(1);
    const auto normalTransform = bake.GetInverse().GetTranspose();
    const auto& vertices = diced ? diced->points : points;
    const auto& vertexNormals = diced ? diced->normals : data.normals;
    const size_t count = vertices.size();
    // Nothing to draw (and UE's Nanite builder asserts on it): every triangle degenerate, as a draw-mode stand-in
    // of a model without extentsHint.
    bool area = false;
    for (size_t t = 0; !area && t + 2 < data.indices.size(); t += 3)
        if (std::max({data.indices[t], data.indices[t + 1], data.indices[t + 2]}) < count)
            area = GfCross(vertices[data.indices[t + 1]] - vertices[data.indices[t]],
                           vertices[data.indices[t + 2]] - vertices[data.indices[t]])
                       .GetLengthSq() > 0;
    if (!area) return std::nullopt;
    // UV sets one after another (HdueMeshDesc uv_set_count).
    std::vector<const std::vector<GfVec2f>*> sets;
    if (diced)
        for (const auto& set : diced->uvs) sets.push_back(&set);
    else if (data.uv.size() == count) {
        sets.push_back(&data.uv);
        for (const auto& set : data.uvSets) sets.push_back(&set);
    }
    const bool normals = vertexNormals.size() == count;
    std::vector<float> p(count * 3), n(normals ? count * 3 : 0), uv(count * 2 * sets.size());
    WorkParallelForN(count, [&](size_t begin, size_t end) {
        for (size_t i = begin; i < end; ++i) {
            const auto point = conversion.convert(bake.Transform(GfVec3d(vertices[i])));
            for (int c = 0; c < 3; ++c) p[i * 3 + c] = float(point[c]);
            if (normals) {
                const auto normal =
                    conversion.convert(normalTransform.TransformDir(GfVec3d(vertexNormals[i])), true).GetNormalized();
                for (int c = 0; c < 3; ++c) n[i * 3 + c] = float(normal[c]);
            }
            for (size_t k = 0; k < sets.size(); ++k) {
                uv[(k * count + i) * 2] = (*sets[k])[i][0];
                uv[(k * count + i) * 2 + 1] = 1 - (*sets[k])[i][1];
            }
        }
    });
    auto index = diced ? diced->indices : data.indices;
    // Preserve front faces when a baked transform adds another handedness reversal.
    if (bake.GetDeterminant() < 0)
        for (size_t i = 0; i + 2 < index.size(); i += 3) std::swap(index[i + 1], index[i + 2]);
    std::vector<float> colors;
    const auto& vertexColors = diced ? diced->colors : data.colors;
    colors.reserve(vertexColors.size() * 3);
    for (const auto& c : vertexColors) colors.insert(colors.end(), {c[0], c[1], c[2]});
    HdueMeshDesc desc{};
    desc.id = packet.own(data.id);
    desc.material_id = packet.own(data.material);
    desc.native_asset = packet.own(nativeAsset);
    desc.vertex_count = uint32_t(count);
    desc.index_count = uint32_t(index.size());
    desc.visible = visible;
    desc.prim_id = data.primId;
    if (colors.size() == p.size()) desc.colors = packet.own(packet.floats, std::move(colors));
    desc.positions = packet.own(packet.floats, std::move(p));
    desc.normals = packet.own(packet.floats, std::move(n));
    desc.uv = packet.own(packet.floats, std::move(uv));
    desc.uv_set_count = uint32_t(sets.size());
    desc.indices = packet.own(packet.indices, std::move(index));
    if (data.bakedInstances) {
        // A sheared-instance companion (HdUEStoreShearCompanion): a copy of the vertices per instance, placed by
        // its matrix (at the sub-frame's matrices during motion blur), as a sheared non-instanced mesh is baked.
        const auto& placed = subFrameInstances ? *subFrameInstances : data.instances;
        const size_t n = placed.size();
        const bool perInstanceColors = data.instanceColors.size() == n;
        std::vector<float> bp(count * 3 * n), bn(normals ? count * 3 * n : 0), buv(count * 2 * sets.size() * n), bc;
        const auto* sourceColors = desc.colors;
        if (sourceColors || perInstanceColors) bc.resize(count * 3 * n);
        std::vector<uint32_t> bi;
        bi.reserve(size_t(desc.index_count) * n);
        WorkParallelForN(n, [&](size_t begin, size_t end) {
            for (size_t k = begin; k < end; ++k) {
                const auto& m = placed[k];
                const auto mn = m.GetInverse().GetTranspose();
                for (size_t v = 0; v < count; ++v) {
                    const size_t o = k * count + v;
                    const auto point = conversion.convert(m.Transform(GfVec3d(vertices[v])));
                    for (int c = 0; c < 3; ++c) bp[o * 3 + c] = float(point[c]);
                    if (normals) {
                        const auto normal =
                            conversion.convert(mn.TransformDir(GfVec3d(vertexNormals[v])), true).GetNormalized();
                        for (int c = 0; c < 3; ++c) bn[o * 3 + c] = float(normal[c]);
                    }
                    for (size_t s = 0; s < sets.size(); ++s) {
                        buv[(s * count * n + o) * 2] = (*sets[s])[v][0];
                        buv[(s * count * n + o) * 2 + 1] = 1 - (*sets[s])[v][1];
                    }
                    if (!bc.empty())
                        for (int c = 0; c < 3; ++c)
                            bc[o * 3 + c] = (sourceColors ? sourceColors[v * 3 + c] : 1.f) *
                                            (perInstanceColors ? data.instanceColors[k][c] : 1.f);
                }
            }
        });
        for (size_t k = 0; k < n; ++k) {
            const bool flip = placed[k].GetDeterminant() < 0;
            for (size_t t = 0; t + 2 < desc.index_count; t += 3) {
                const uint32_t base = uint32_t(k * count);
                bi.push_back(base + desc.indices[t]);
                bi.push_back(base + desc.indices[t + (flip ? 2 : 1)]);
                bi.push_back(base + desc.indices[t + (flip ? 1 : 2)]);
            }
        }
        desc.vertex_count = uint32_t(count * n);
        desc.index_count = uint32_t(bi.size());
        desc.positions = packet.own(packet.floats, std::move(bp));
        desc.normals = packet.own(packet.floats, std::move(bn));
        desc.uv = packet.own(packet.floats, std::move(buv));
        desc.colors = bc.empty() ? nullptr : packet.own(packet.floats, std::move(bc));
        desc.indices = packet.own(packet.indices, std::move(bi));
    } else if (data.instanced) {
        // USD row-vector matrices into UE: S^-1 * M * S, S = the USD -> UE basis and units. UE instances are
        // FTransforms, which cannot hold shear (a rotated prototype under a non-uniform instance scale): a generic
        // mesh's sheared instances are in its companion (HdUEStoreShearCompanion).
        std::vector<double> matrices;
        std::vector<float> instanceColors;
        std::vector<int32_t> instanceIds;
        const bool perInstanceColors = data.instanceColors.size() == data.instances.size();
        const bool perInstanceIds = data.instanceIds.size() == data.instances.size();
        for (size_t i = 0; i < data.instances.size(); ++i) {
            matrices.resize(matrices.size() + 16);
            rowMajor(conversion.inverse * data.instances[i] * conversion.basis, &matrices[matrices.size() - 16]);
            if (perInstanceColors) {
                const auto& c = data.instanceColors[i];
                instanceColors.insert(instanceColors.end(), {c[0], c[1], c[2]});
            }
            if (perInstanceIds) instanceIds.push_back(data.instanceIds[i]);
        }
        desc.instance_count = uint32_t(matrices.size() / 16);
        if (instanceColors.size() == size_t(desc.instance_count) * 3 && desc.instance_count)
            desc.instance_colors = packet.own(packet.floats, std::move(instanceColors));
        if (instanceIds.size() == desc.instance_count && desc.instance_count)
            desc.instance_ids = packet.own(packet.ids, std::move(instanceIds));
        static const double none = 0;
        desc.instance_transforms = matrices.empty() ? &none : packet.own(packet.doubles, std::move(matrices));
    }
    desc.flags = conversion.requireNanite && !nativeAsset.empty() ? HDUE_MESH_REQUIRE_NANITE : 0;
    if (editable) desc.flags |= HDUE_MESH_EDITABLE;
    if (conversion.cullBackface && !data.doubleSided) desc.flags |= HDUE_MESH_SINGLE_SIDED;
    // Instancer prototypes stay Nanite whatever their size: without it every instance draws all its triangles
    // (Jungle Ruins' 8.7 million instances hung the GPU), a departure from UE's USD Stage, which applies the threshold
    // to them too.
    if (nativeAsset.empty() && data.instances.empty() &&
        int64_t(desc.index_count / 3) < conversion.naniteTriangleThreshold)
        desc.flags |= HDUE_MESH_NO_NANITE;
    for (int i = 0; i < 4; ++i) desc.transform[i * 4 + i] = 1;
    if (!baked) rowMajor(conversion.inverse * data.transform * conversion.basis, desc.transform);
    return desc;
}
// A converted mesh into the packet, or its removal when it has nothing to draw (UE's Nanite builder asserts on it).
void addMesh(ScenePacket& packet, const std::string& id, const std::string& nativeAsset,
             const std::optional<HdueMeshDesc>& desc) {
    if (!desc) {
        packet.removed.push_back(packet.own(id));
        return;
    }
    if (nativeAsset.empty()) packet.genericMeshes.push_back(id);
    packet.meshes.push_back(*desc);
    if (HdUETraceScene())
        TF_STATUS("hdUE mesh %s material=%s vertices=%u", desc->id, desc->material_id, desc->vertex_count);
}
// Moves a mesh's arrays into `to`, a copy of the rest of it, and leaves the mesh released (HdUEReleaseGeometry).
void takeGeometry(HdUEMeshData& mesh, HdUEMeshData& to) {
    HdUEMeshData arrays;
    arrays.points.swap(mesh.points);
    arrays.normals.swap(mesh.normals);
    arrays.uv.swap(mesh.uv);
    arrays.uvSets.swap(mesh.uvSets);
    arrays.colors.swap(mesh.colors);
    arrays.indices.swap(mesh.indices);
    arrays.sourceCorners.swap(mesh.sourceCorners);  // not converted: freed with the packet, outside the lock
    to = mesh;
    to.points.swap(arrays.points);
    to.normals.swap(arrays.normals);
    to.uv.swap(arrays.uv);
    to.uvSets.swap(arrays.uvSets);
    to.colors.swap(arrays.colors);
    to.indices.swap(arrays.indices);
    to.sourceCorners.swap(arrays.sourceCorners);
    HdUEReleaseGeometry(mesh);
    mesh.releasedTriangles = uint32_t(to.indices.size() / 3);
}
void prepareMeshes(HdUEState& state, ScenePacket& packet) {
    const auto basis = sceneBasis(state);
    // Single-sided meshes (USD doubleSided off) render their front faces only, as UE's USD importer does;
    // unreal:cullBackface = 0 renders both sides, as Karma (karma:object:cull_backface defaults to off).
    const bool cullBackface = state.setting<bool>("cullBackface", HdUESettingDefaults::cullBackface);
    const auto inverse = basis.GetInverse();
    packet.conversion = {
        state.converter(),
        basis,
        inverse,
        state.setting<bool>("requireNanite", HdUESettingDefaults::requireNanite),
        cullBackface,
        state.setting<int64_t>("naniteTriangleThreshold", HdUESettingDefaults::naniteTriangleThreshold)};
    const auto nativeMeshes = state.setting<VtDictionary>("nativeMeshAssets", {});
    // A moved mesh keeps its geometry in UE; only its actor's transform (HdUEPlacedOnly), or its instances' (Mesh's
    // MoveInstances, the same count UE has), is sent.
    const auto move = [&](const char* id, const HdUEMeshData& data) {
        std::vector<double> matrices(16 * (data.instanced ? data.instances.size() : 1));
        if (data.instanced)
            for (size_t i = 0; i < data.instances.size(); ++i)
                rowMajor(inverse * data.instances[i] * basis, &matrices[i * 16]);
        else
            rowMajor(inverse * data.transform * basis, matrices.data());
        packet.moves.push_back({id, uint32_t(matrices.size() / 16), packet.own(packet.doubles, std::move(matrices))});
    };
    for (const auto& id : packet.movedMeshes) {
        if (packet.dirtyMeshes.count(id)) continue;
        if (packet.firstBatch) {
            packet.dirtyMeshes.insert(id);
            continue;
        }
        move(packet.own(id), state.meshes.at(id));
    }
    for (const auto& id : packet.dirtyMeshes) {
        const auto& data = state.meshes.at(id);
        if (data.released || packet.materialMeshes.count(id)) {
            // UE keeps its geometry: the changed fields go through update_meshes, and the mesh is uploaded again
            // (re-pulled from Hydra if released) only when UE needs it in full (sendScene, finishScene).
            HdueMeshUpdate update{};
            update.id = packet.own(data.id);
            update.material_id = packet.own(data.material);
            update.visible = data.visible && state.shown(data.renderTag);
            update.flags = editable(state, data) ? HDUE_MESH_EDITABLE : 0;  // UE then asks for the geometry
            if (cullBackface && !data.doubleSided) update.flags |= HDUE_MESH_SINGLE_SIDED;
            update.prim_id = data.primId;
            packet.updates.push_back(update);
            packet.updateSources.push_back(data.sourceId);
            // A move Sync kept released (HdUEPlacedOnly), or instances it moved (MoveInstances).
            if (data.instanced ? packet.movedMeshes.count(id) != 0 : !HdUEShears(data.transform)) move(update.id, data);
            continue;
        }
        if (!data.sceneAsset.empty()) {
            HdueAssetDesc d{};
            d.struct_size = sizeof(d);
            d.id = packet.own(data.id);
            d.asset_path = packet.own(data.sceneAsset);
            d.visible = data.visible && state.shown(data.renderTag);
            d.frame = data.assetFrame;
            // A Niagara System's clock is the scene's: frames of 1/fps seconds, as Sequencer's display rate.
            const double fps = state.setting<double>("houdini:fps", 24.);
            d.seconds_per_frame = float(1 / fps);
            d.start_seconds = data.effectStart / fps;
            rowMajor(inverse * data.transform * basis, d.transform);
            packet.sceneAssets.push_back(d);
            packet.removed.push_back(d.id);
            continue;
        }
        packet.removedAssets.push_back(packet.own(id));  // in case it was a scene asset before
        const auto nativeAsset = asset(nativeMeshes, id);
        const bool visible = data.visible && state.shown(data.renderTag);
        // A mesh that frees its arrays once uploaded hands them to the packet now, released in the state (finishScene
        // skips it): it converts after the lock is released. The rest (wet, deforming, displaced; any in usdview) keep
        // their arrays and convert here.
        if (HdUEReleasable(state, data) && !packet.points.count(id) && !packet.instances.count(id)) {
            auto& deferred = packet.deferred.emplace_back();
            deferred.nativeAsset = nativeAsset;
            deferred.visible = visible;
            packet.releasedBytes += HdUEMeshBytes(data);
            ++packet.releasedMeshes;
            takeGeometry(state.meshes.at(id), deferred.mesh);
            continue;
        }
        const auto moved = packet.points.find(id);
        const auto& points = moved != packet.points.end() ? moved->second : data.points;
        const auto subFrame = packet.instances.find(id);
        addMesh(packet, id, nativeAsset,
                convertMesh(packet.conversion, data, points,
                            nativeAsset.empty() ? displaced(state, data, points) : std::nullopt,
                            subFrame != packet.instances.end() ? &subFrame->second : nullptr, nativeAsset, visible,
                            editable(state, data), packet));
    }
}
// Light linking on UE's three lighting channels: each lightLink collection gets a channel. Unlinked lights keep every
// channel; channel 0 is then every object's, so they still reach objects outside all collections. UE has no per-light
// shadow exclusion: an object stops casting only when it is outside every shadow-casting light's shadowLink.
void prepareLinks(HdUEState& state, ScenePacket& packet) {
    std::set<TfToken> links, shadowLinks;
    bool base = false, shadows = false, allShadows = false;
    static std::once_flag domeWarned, channelsWarned, shadowWarned;
    for (const auto& [id, light] : state.lights) {
        if (!active(light)) continue;
        if (light.type == HDUE_DOME_LIGHT && !light.lightLink.IsEmpty())
            std::call_once(domeWarned, [&] {
                TF_WARN("hdUE: UE sky lights light everything; lightLink ignored (%s)", id.c_str());
            });
        else if (light.type != HDUE_DOME_LIGHT)
            light.lightLink.IsEmpty() ? void(base = true) : void(links.insert(light.lightLink));
        if (light.flags & HDUE_LIGHT_SHADOWS) {
            shadows = true;
            light.shadowLink.IsEmpty() ? void(allShadows = true) : void(shadowLinks.insert(light.shadowLink));
        }
    }
    if (links.size() > 3) base = true;  // lights beyond the channels light everything
    std::map<TfToken, uint32_t> channels;
    for (const auto& link : links)
        if (channels.size() < 3u - base) channels.emplace(link, 1u << (channels.size() + base));
    if (channels.size() < links.size())
        std::call_once(channelsWarned, [&] {
            TF_WARN(
                "hdUE: %zu light-link collections; UE has 3 lighting channels, so %zu linked lights light everything",
                links.size(), links.size() - channels.size());
        });
    if (!shadowLinks.empty() && (allShadows || shadowLinks.size() > 1))
        std::call_once(shadowWarned, [] {
            TF_WARN("hdUE: shadow linking only removes the shadows of objects outside every light's shadowLink");
        });
    for (const auto& [id, light] : state.lights) {
        const auto channel = channels.find(light.lightLink);
        packet.linkedLights[id] = channel == channels.end() ? 0 : channel->second;
        const auto sent = state.linkedLights.find(id);
        if ((sent == state.linkedLights.end() ? 0 : sent->second) != packet.linkedLights[id])
            packet.dirtyLights.insert(id);
    }
    if (!channels.empty() || (shadows && !allShadows))
        for (const auto& [id, mesh] : state.meshes) {
            uint32_t flags = channels.empty() ? HDUE_LINK_CHANNELS : base;
            bool casts = !shadows || allShadows;
            for (const auto& category : mesh.categories) {
                if (const auto channel = channels.find(category); channel != channels.end()) flags |= channel->second;
                casts |= shadowLinks.count(category) > 0;
            }
            if (!casts) flags |= HDUE_LINK_NO_SHADOW;
            if (flags != HDUE_LINK_CHANNELS) packet.linkedObjects[id] = flags;
        }
    for (const auto& [id, flags] : packet.linkedObjects) trace("hdUE link %s flags=%u\n", id.c_str(), flags);
    for (const auto& [id, channels] : packet.linkedLights)
        trace("hdUE light %s channels=%u (%s)\n", id.c_str(), channels, state.lights[id].lightLink.GetText());
    packet.sendLinks =
        packet.linkedObjects != (packet.firstBatch ? decltype(packet.linkedObjects){} : state.linkedObjects);
}
// A light's UE-space placement before prepareLights extends it to an HdueLight. Camera-distant lights keep
// (forward,right,up) relative to the render camera in direction.
struct LightDesc {
    const char* id;
    uint32_t type;
    uint32_t visible;
    double position[3];
    double direction[3];
    float color[3];
    float intensity;
    float width_cm;
    float height_cm;
};
void prepareLights(HdUEState& state, ScenePacket& packet) {
    double viewerIntensity = state.setting<double>(
        "viewerLightIntensity",
        state.setting<float>("viewerLightIntensity", float(HdUESettingDefaults::viewerLightIntensity)));
    // The setting's documented range is 0-100.
    if (!std::isfinite(viewerIntensity)) {
        HdUEWarnOnce("hdUE uses the default viewerLightIntensity: the value is not finite");
        viewerIntensity = HdUESettingDefaults::viewerLightIntensity;
    } else if (viewerIntensity < 0 || viewerIntensity > 100) {
        HdUEWarnOnce("hdUE clamps viewerLightIntensity " + std::to_string(viewerIntensity) + " to 0-100");
        viewerIntensity = std::clamp(viewerIntensity, 0., 100.);
    }
    int sceneLights = 0;
    for (const auto& [id, light] : state.lights)
        if (active(light)) {
            if (light.viewer)
                ++packet.cameraLights;
            else if (state.setting<bool>("sceneLightsEnabled", true))
                ++sceneLights;
        }
    // On by default, as Houdini's UI and usdview show it; scenes that must render unlit author it off.
    packet.autoLight = state.setting<bool>("autoViewerLight", HdUESettingDefaults::autoViewerLight) && !sceneLights &&
                       !packet.cameraLights && !state.nativeAssets.lights;
    const double units = state.setting<double>("metersPerUnit", .01) * 100;
    int requested = state.setting<int>("domeResolution", HdUESettingDefaults::domeResolution);
    // UE bakes a power-of-two cube from 32 to 2048 (Lighting.cpp rejects the whole light batch otherwise); older
    // hdUE Render Settings LOPs authored the menu position instead of the value.
    if (requested < 32 || requested > 2048 || (requested & (requested - 1))) {
        HdUEWarnOnce("hdUE: domeResolution " + std::to_string(requested) +
                     " is not a power of two from 32 to 2048 (older scenes stored the menu position); using " +
                     std::to_string(HdUESettingDefaults::domeResolution));
        requested = HdUESettingDefaults::domeResolution;
    }
    const auto domeResolution = uint32_t(requested);
    const auto extend = [&](const LightDesc& legacy, const HdUELightData* source) {
        HdueLight light{};
        light.struct_size = sizeof(light);
        light.type = legacy.type;
        light.id = legacy.id;
        light.visible = legacy.visible;
        light.intensity = legacy.intensity;
        light.flags = source ? source->flags : HDUE_LIGHT_SHADOWS | HDUE_LIGHT_MEGALIGHTS;
        light.diffuse = source ? source->diffuse : 1;
        light.specular = source ? source->specular : 1;
        light.cone_angle = source ? source->coneAngle : 180;
        light.cone_softness = source ? source->coneSoftness : 0;
        light.angle_degrees = source ? source->angle : .53f;
        light.cube_resolution = domeResolution;
        light.texture_format = source ? source->textureFormat : HDUE_ENVIRONMENT_AUTOMATIC;
        light.texture_file =
            packet.own(source ? textureFile(state, source->texture, true) : "");  // scene_linear, as material colours
        light.ies_file = packet.own(source ? source->ies : "");
        light.light_function_file = packet.own(source ? source->lightFunction : "");
        light.ies_angle_scale = source ? source->iesAngleScale : 0;
        light.ies_normalize = source && source->iesNormalize;
        if (source) light.lighting_channels = packet.linkedLights[source->id];
        if (source && !source->properties.empty()) {
            std::vector<const char*> names, values;
            for (const auto& [name, text] : source->properties) {
                names.push_back(packet.own(name));
                values.push_back(packet.own(text));
            }
            light.property_count = uint32_t(names.size());
            light.property_names = packet.own(packet.strings, std::move(names));
            light.property_values = packet.own(packet.strings, std::move(values));
        }
        for (int c = 0; c < 3; ++c) {
            light.position_cm[c] = legacy.position[c];
            light.color[c] = legacy.color[c];
        }
        for (int axis = 0; axis < 3; ++axis) {
            GfVec3d direction(0);
            direction[axis] = 1;
            direction =
                source ? state.convert(source->transform.TransformDir(direction), true).GetNormalized() : direction;
            for (int c = 0; c < 3; ++c) light.axes[axis * 3 + c] = direction[c];
        }
        light.width_cm = legacy.width_cm;
        light.height_cm = legacy.height_cm;
        if (source) {
            light.length_cm =
                float(source->length * source->transform.TransformDir(GfVec3d(1, 0, 0)).GetLength() * units);
            if (source->type == HDUE_CYLINDER_LIGHT || source->type == HDUE_SPHERE_LIGHT) {
                const double x = source->transform.TransformDir(GfVec3d(1, 0, 0)).GetLength();
                const double y = source->transform.TransformDir(GfVec3d(0, 1, 0)).GetLength();
                const double z = source->transform.TransformDir(GfVec3d(0, 0, 1)).GetLength();
                light.width_cm =
                    float(source->width * (source->type == HDUE_CYLINDER_LIGHT ? std::max(y, z) : std::max({x, y, z})) *
                          units);
                if (light.width_cm == 0 && source->type == HDUE_SPHERE_LIGHT) light.flags |= HDUE_LIGHT_POINT;
            }
        }
        if (legacy.type == HDUE_CAMERA_DISTANT_LIGHT) {
            for (int i = 0; i < 9; ++i) light.axes[i] = (i % 4) == 0 ? 1. : 0.;
            for (int c = 0; c < 3; ++c) light.axes[c] = legacy.direction[c];
        }
        packet.extendedLights.push_back(light);
    };
    for (const auto& id : packet.dirtyLights) {
        const auto& data = state.lights.at(id);
        LightDesc desc{};
        desc.id = packet.own(data.id);
        desc.type = data.type;
        desc.visible = data.visible && (data.viewer || state.setting<bool>("sceneLightsEnabled", true));
        const auto position = state.convert(data.transform.ExtractTranslation());
        const auto direction = state.convert(data.transform.TransformDir(GfVec3d(0, 0, -1)), true).GetNormalized();
        for (int c = 0; c < 3; ++c) {
            desc.position[c] = position[c];
            desc.direction[c] = direction[c];
            desc.color[c] = data.color[c];
        }
        desc.intensity = data.intensity;
        if (data.viewer) {
            desc.intensity = float(viewerIntensity);
            desc.direction[0] = 1;
            desc.direction[1] = desc.direction[2] = 0;
        }
        desc.width_cm = float(data.width * data.transform.TransformDir(GfVec3d(1, 0, 0)).GetLength() * units);
        desc.height_cm = float(data.height * data.transform.TransformDir(GfVec3d(0, 1, 0)).GetLength() * units);
        extend(desc, &data);
        if (HdUETraceScene())
            TF_STATUS("hdUE light %s intensity=%g rgb=(%g,%g,%g)", desc.id, desc.intensity, desc.color[0],
                      desc.color[1], desc.color[2]);
    }
    if (packet.autoLight) {
        for (int i = 0; i < 2; ++i) {
            LightDesc desc{};
            desc.id = i ? AutoFill : AutoKey;
            desc.type = HDUE_CAMERA_DISTANT_LIGHT;
            desc.visible = 1;
            desc.color[0] = desc.color[1] = desc.color[2] = 1;
            desc.intensity = float(viewerIntensity * (i ? 0.1875 : 1.0));
            desc.direction[0] = 1;
            desc.direction[1] = i ? -0.6 : 0.4;
            desc.direction[2] = i ? -0.2 : -0.5;
            extend(desc, nullptr);
        }
    } else if (state.autoLightActive) {
        packet.removed.push_back(AutoKey);
        packet.removed.push_back(AutoFill);
    }
}
void prepareVolumes(HdUEState& state, ScenePacket& packet) {
    if (packet.dirtyVolumes.empty() && packet.volumeParameters.empty()) return;
    // Voxel space to UE world: USD placement, then the USD -> UE basis and units (row vectors).
    const auto basis = sceneBasis(state);
    const double perCentimeter = 1 / (state.setting<double>("metersPerUnit", .01) * 100);
    // A bound prepared Substrate Builder volume material (the host's nativeMaterialAssets) replaces M_HdUEVolume.
    const auto nativeMaterials = state.setting<VtDictionary>("nativeMaterialAssets", {});
    const auto nativeParameters = state.setting<VtDictionary>("nativeMaterialParameters", {});
    for (const auto& id : packet.dirtyVolumes) {
        const auto it = state.volumes.find(id);
        if (it == state.volumes.end()) continue;
        const auto& volume = it->second;
        HdueVolumeDesc desc{};
        desc.struct_size = sizeof(desc);
        desc.id = packet.own(volume.id);
        desc.visible = volume.visible && state.shown(volume.renderTag);
        desc.width = volume.width;
        desc.height = volume.height;
        desc.depth = volume.depth;
        // The grid UE has from the last upload (the same array: a placement, visibility or material edit) stays there
        // (ABI 25); copying it again took about 60 ms per move of a 256^3 grid.
        const auto sent = state.volumeGrids.find(id);
        const bool keep = !packet.firstBatch && volume.width && sent != state.volumeGrids.end() &&
                          sent->second.IsIdentical(volume.density);
        if (!keep)
            desc.density = packet.own(packet.floats, std::vector<float>(volume.density.begin(), volume.density.end()));
        packet.volumeGrids.emplace_back(id, volume.density);
        const auto m = volume.localToWorld * basis;
        rowMajor(m, desc.transform);
        for (int c = 0; c < 3; ++c) desc.albedo[c] = volume.albedo[c];
        // Density is extinction per scene unit; UE's ray marcher steps in voxel units (measured: halving
        // the resolution halves optical depth), so scale by the voxel's edge length in cm.
        const double voxelCm = std::cbrt(std::abs(m.ExtractRotationMatrix().GetDeterminant()));
        desc.extinction_scale = float(perCentimeter * voxelCm);
        if (volume.emission.size() == volume.density.size() && !volume.emission.empty()) {
            if (!keep)  // loaded with the density: kept with it
                desc.emission =
                    packet.own(packet.floats, std::vector<float>(volume.emission.begin(), volume.emission.end()));
            desc.emission_intensity = volume.emissionIntensity;
            desc.temperature_scale = volume.temperatureScale;
        }
        if (const auto material = asset(nativeMaterials, volume.material); !material.empty()) {
            desc.material = packet.own(material);
            if (const auto fields = nativeParameters.find(volume.material);
                fields != nativeParameters.end() && fields->second.IsHolding<VtDictionary>()) {
                std::vector<HdueMaterialParameter> parameters;
                for (const auto& [name, value] : fields->second.UncheckedGet<VtDictionary>())
                    if (const auto p = materialParameter(packet, volume.material, name, value))
                        parameters.push_back(*p);
                desc.parameter_count = uint32_t(parameters.size());
                desc.parameters = packet.own(packet.parameters, std::move(parameters));
            }
        }
        packet.volumes.push_back(desc);
    }
    // Parameter edits of a volume's bound material update its instance (set_material_parameters), not its grids.
    for (const auto& id : packet.volumeParameters)
        if (const auto it = state.volumes.find(id); it != state.volumes.end() && !packet.dirtyVolumes.count(id) &&
                                                    !asset(nativeMaterials, it->second.material).empty())
            addParameterUpdate(packet, nativeParameters, id, it->second.material);
}
// Placed UE actors. UE's base Local Fog Volume is a sphere of radius 500 cm
// (ULocalFogVolumeComponent::GetBaseVolumeSize); the prim's is the unit sphere of its local space. A post-process
// volume's box has a 100 cm half-size (the backend's box extent); the prim's is the cube from -1 to 1. Local axes are
// converted too (UE's local Z, where a local fog's height fog falls off, is the prim's up axis), so the transform keeps
// a positive determinant: UE's fog shader rebuilds the volume's Z axis as the cross product of the others, which a
// reflection (USD to UE's handedness) would mirror.
void prepareActors(HdUEState& state, ScenePacket& packet) {
    if (packet.dirtyActors.empty()) return;
    const auto basis = sceneBasis(state);
    const double cmPerUnit = state.setting<double>("metersPerUnit", .01) * 100;
    const auto toUnit = [&](double ueSize) {
        return GfMatrix4d().SetScale(1. / ueSize) * basis.GetInverse() * GfMatrix4d().SetScale(cmPerUnit);
    };
    // A decal projects along its local X (UDecalComponent): turned to the prim's local down axis (UE's -Z, the stage's
    // up axis negated), a rotation of the UE local frame (X to -Z, Z to X).
    const GfMatrix4d decalAxes(0, 0, -1, 0, 0, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0, 1);
    const auto nativeMaterials = state.setting<VtDictionary>("nativeMaterialAssets", {});
    const auto nativeParameters = state.setting<VtDictionary>("nativeMaterialParameters", {});
    for (const auto& id : packet.dirtyActors) {
        const auto it = state.actors.find(id);
        if (it == state.actors.end()) continue;
        const auto& actor = it->second;
        if (HdUEActorData::component(actor.kind)) continue;  // sent with the render settings
        const bool postProcess = actor.kind == HdUEActorData::Kind::PostProcess;
        const bool decal = actor.kind == HdUEActorData::Kind::Decal;
        HdueLocalFogVolumeDesc desc{};  // HduePostProcessVolumeDesc and HdueDecalDesc are the same struct
        desc.struct_size = sizeof(desc);
        desc.id = packet.own(actor.id);
        desc.visible = actor.visible;
        rowMajor(
            (decal ? decalAxes : GfMatrix4d(1)) * toUnit(postProcess || decal ? 100 : 500) * actor.localToWorld * basis,
            desc.transform);
        // A decal's bound material, when the host mapped it to a prepared asset, wins over unreal:decal:DecalMaterial.
        std::string bound, boundPath;
        for (const auto& [name, value] : actor.values)
            if (name == "BoundMaterial") {
                bound = asset(nativeMaterials, value);
                boundPath = value;
            }
        // Its parameters (graph values and live edits) reach its material instance after upsert_decal.
        if (decal && !bound.empty() && actor.visible) addParameterUpdate(packet, nativeParameters, actor.id, boundPath);
        std::vector<const char*> names, values;
        if (!bound.empty()) {
            names.push_back("DecalMaterial");
            values.push_back(packet.own(bound));
        }
        for (const auto& [name, value] : actor.values) {
            if (name == "BoundMaterial" || (name == "DecalMaterial" && !bound.empty())) continue;
            names.push_back(packet.own(name));
            values.push_back(packet.own(value));
        }
        desc.count = uint32_t(names.size());
        desc.names = packet.own(packet.strings, std::move(names));
        desc.values = packet.own(packet.strings, std::move(values));
        if (HdUETraceScene())
            TF_STATUS("hdUE %s %s visible=%u properties=%u",
                      decal         ? "decal"
                      : postProcess ? "post-process volume"
                                    : "local fog volume",
                      desc.id, desc.visible, desc.count);
        (decal ? packet.decals : postProcess ? packet.postProcessVolumes : packet.localFogs).push_back(desc);
    }
}
// Grooms reach UE in world space (cm, UE axes): their points through the curves' transform, widths scaled with it.
// Instanced curves send their points in the prototype's own space and one UE transform per instance, as instanced
// meshes do. The strands' material: a bound prepared hair material (the host's nativeMaterialAssets) as it is; else
// hdUE's M_HdUEHair (UE's default hair material with switches) when the groom has a colour or roughness to show, its
// groom_color/groom_roughness attributes or a bound translated material's base colour and roughness; else UE's
// default hair material.
void prepareGrooms(HdUEState& state, ScenePacket& packet) {
    if (packet.dirtyGrooms.empty()) return;
    const double cmPerUnit = state.setting<double>("metersPerUnit", .01) * 100;
    const auto basis = sceneBasis(state), inverse = basis.GetInverse();
    const auto convert = state.converter();  // once: each call reads two settings under the settings lock
    const auto nativeMaterials = state.setting<VtDictionary>("nativeMaterialAssets", {});
    const auto nativeParameters = state.setting<VtDictionary>("nativeMaterialParameters", {});
    for (const auto& id : packet.dirtyGrooms) {
        const auto it = state.grooms.find(id);
        if (it == state.grooms.end()) continue;
        const auto& groom = it->second;
        const bool instanced = !groom.instances.empty();
        const GfMatrix4d place = instanced ? GfMatrix4d(1) : groom.localToWorld;
        std::vector<float> points, widths;
        points.reserve(groom.points.size() * 3);
        for (const auto& p : groom.points) {
            const auto ue = convert(place.Transform(GfVec3d(p)));
            points.insert(points.end(), {float(ue[0]), float(ue[1]), float(ue[2])});
        }
        const double scale = std::cbrt(std::abs(place.ExtractRotationMatrix().GetDeterminant()));
        for (const float w : groom.widths) widths.push_back(float(w * scale * cmPerUnit));
        HdueGroomDesc desc{};
        desc.struct_size = sizeof(desc);
        desc.id = packet.own(groom.id);
        desc.visible = groom.visible;
        desc.point_count = uint32_t(groom.points.size());
        desc.curve_count = uint32_t(groom.counts.size());
        desc.points = packet.own(packet.floats, std::move(points));
        desc.widths_cm = packet.own(packet.floats, std::move(widths));
        desc.curve_point_counts = packet.own(packet.indices, std::vector<uint32_t>(groom.counts));
        desc.simulate = groom.simulate;
        if (instanced) {
            std::vector<double> matrices(groom.instances.size() * 16);
            for (size_t i = 0; i < groom.instances.size(); ++i)
                rowMajor(inverse * groom.instances[i] * basis, &matrices[i * 16]);
            desc.instance_count = uint32_t(groom.instances.size());
            desc.instance_transforms = packet.own(packet.doubles, std::move(matrices));
        }
        std::vector<HdueGroomAttribute> attributes;
        bool attributeColor = false, attributeRoughness = false;
        for (const auto& attribute : groom.attributes) {
            HdueGroomAttribute a{};
            a.name = packet.own(attribute.name);
            a.scope = attribute.scope;
            a.components = attribute.components;
            a.integer = attribute.integer;
            a.values = packet.own(packet.floats, std::vector<float>(attribute.values));
            attributes.push_back(a);
            attributeColor |= attribute.name == "groom_color";
            attributeRoughness |= attribute.name == "groom_roughness";
        }
        desc.attribute_count = uint32_t(attributes.size());
        desc.attributes = attributes.empty() ? nullptr : packet.own(packet.groomAttributes, std::move(attributes));
        std::vector<HdueMaterialParameter> parameters;
        const auto scalar = [&](const char* name, float v) {
            parameters.push_back(*materialParameter(packet, groom.material, name, VtValue(v)));  // always a parameter
        };
        if (const auto material = asset(nativeMaterials, groom.material); !material.empty()) {
            desc.material = packet.own(material);
            if (const auto fields = nativeParameters.find(groom.material);
                fields != nativeParameters.end() && fields->second.IsHolding<VtDictionary>())
                for (const auto& [name, value] : fields->second.UncheckedGet<VtDictionary>())
                    if (const auto p = materialParameter(packet, groom.material, name, value)) parameters.push_back(*p);
        } else {
            const auto bound = state.materials.find(groom.material);
            if (bound != state.materials.end()) {
                parameters.push_back(
                    *materialParameter(packet, groom.material, "HdUEColor", VtValue(bound->second.color)));
                scalar("HdUEUseColor", 1);
                scalar("HdUERoughness", bound->second.roughness);
                scalar("HdUEUseRoughness", 1);
            }
            if (attributeColor) scalar("HdUEUseColorAttribute", 1);
            if (attributeRoughness) scalar("HdUEUseRoughnessAttribute", 1);
            if (!parameters.empty()) desc.material = packet.own(std::string("/Game/HdUE/M_HdUEHair.M_HdUEHair"));
        }
        desc.parameter_count = uint32_t(parameters.size());
        desc.parameters = parameters.empty() ? nullptr : packet.own(packet.parameters, std::move(parameters));
        packet.grooms.push_back(desc);
    }
}
void prepareSurfaceEffects(HdUEState& state, ScenePacket& packet) {
    const auto effects = state.setting<VtDictionary>("surfaceEffects", {});
    const auto nativeMeshes = state.setting<VtDictionary>("nativeMeshAssets", {});
    const bool preview = state.setting<bool>("wetMaskPreview", false);
    for (const auto& [id, data] : state.meshes) {
        const auto fields = HdUEWetSettings(effects, data);
        if (fields.empty()) continue;
        // Wet needs the mesh editable in UE, with its arrays: a released one is re-pulled from Hydra (the render pass
        // marks it dirty) and uploaded in full, and its binding follows that upload.
        if (data.released || state.fullUploads.count(id)) {
            if (data.released && state.fullUploads.insert(id).second) state.repull.insert(data.sourceId);
            continue;
        }
        const float amount = HdUEWetValue<float>(fields, "amount", float(HdUEWetValue<double>(fields, "amount", 1.)));
        if (amount == 0.f && !preview) continue;
        const auto maskName = HdUEWetValue<std::string>(fields, "maskPrimvar", "");
        const auto mask = data.masks.find(maskName);
        if (!maskName.empty() && mask == data.masks.end()) {
            // A mask that failed to read stays failed: that mesh gets no wet binding. One not read yet is waited for
            // (HdUERefreshWetMasks fills it on a later Execute).
            if (const auto error = data.maskErrors.find(maskName); error != data.maskErrors.end()) {
                HdUEWarnOnce(data.bindingPath + ": " + error->second);
                continue;
            }
            throw std::runtime_error(data.bindingPath + ": Wet mask not synchronized: " + maskName);
        }
        HdueWetBinding binding{};
        binding.struct_size = sizeof(binding);
        binding.object_id = packet.own(data.id);
        binding.variant_asset = packet.own(HdUEWetValue<std::string>(fields, "asset", ""));
        binding.preview_asset = packet.own(HdUEWetValue<std::string>(fields, "previewAsset", ""));
        binding.amount = amount;
        binding.roughness =
            HdUEWetValue<float>(fields, "roughness", float(HdUEWetValue<double>(fields, "roughness", .08)));
        binding.flags = preview ? HDUE_WET_MASK_PREVIEW : 0;
        if (HdUEWetValue<bool>(fields, "graph", false)) binding.flags |= HDUE_SURFACE_GRAPH;
        if (!maskName.empty()) {
            binding.mask = packet.own(packet.floats, std::vector<float>(mask->second.begin(), mask->second.end()));
            binding.mask_count = uint32_t(mask->second.size());
        }
        // The revision this upload leaves the mesh at: generic meshes advance by one when re-uploaded. A mesh dirty
        // only because its material changed goes through update_meshes and keeps its geometry and revision: counting it
        // made UE reject the binding as obsolete after a material edit (a live Substrate graph on a wet mesh).
        const bool reuploaded = packet.dirtyMeshes.count(id) && !packet.materialMeshes.count(id) &&
                                data.sceneAsset.empty() && asset(nativeMeshes, id).empty();
        binding.geometry_revision = state.geometryRevisions[data.id] + uint64_t(reuploaded);
        packet.wet.push_back(binding);
    }
    packet.surfaceUpdate = !packet.wet.empty() || state.surfaceStatus.binding_count;
}
// Under the state lock: takes the dirty sets and copies what UE needs.
void prepareScene(HdUEState& state, ScenePacket& packet, uint64_t meshBudget) {
    packet.take(state, meshBudget);
    packet.revision = state.revision;
    packet.firstBatch = state.firstBatch;
    packet.nativeLights = state.nativeAssets.lights;
    // Surface effects bind to uploaded geometry: with the last batch.
    if (!packet.stream && state.dirtyMeshes.empty()) prepareSurfaceEffects(state, packet);
    prepareMaterials(state, packet);
    prepareMeshes(state, packet);
    prepareLinks(state, packet);
    prepareLights(state, packet);
    prepareVolumes(state, packet);
    prepareActors(state, packet);
    prepareGrooms(state, packet);
    for (const auto& id : packet.removedIds) packet.removed.push_back(packet.own(id));
}
// Without the state lock: the deferred meshes' descriptors, each mesh's arrays freed once converted.
// Meshes convert on all cores: one after another (each vertex loop parallel), a 1 GB streaming batch of NVIDIA's Da
// Vinci Workshop took 1.1 to 1.5 s, while the Hydra Sync threads past the stream cap waited for it. Added in order, so
// the packet does not depend on the scheduling.
void convertDeferred(ScenePacket& packet) {
    std::vector<std::optional<HdueMeshDesc>> descs(packet.deferred.size());
    WorkParallelForN(packet.deferred.size(), [&](size_t begin, size_t end) {
        for (size_t i = begin; i < end; ++i) {
            auto& deferred = packet.deferred[i];
            descs[i] = convertMesh(packet.conversion, deferred.mesh, deferred.mesh.points, std::nullopt, nullptr,
                                   deferred.nativeAsset, deferred.visible, false, packet);
            HdUEReleaseGeometry(deferred.mesh);
        }
    });
    for (size_t i = 0; i < descs.size(); ++i)
        addMesh(packet, packet.deferred[i].mesh.id, packet.deferred[i].nativeAsset, descs[i]);
}
// The meshes Hydra synced since the last submit that sent geometry or moves (HDUE_TRACE_TIMING).
void traceMeshSyncs() {
    double syncMs = 0, lockMs = 0;
    int syncs = 0;
    HdUETakeMeshSyncStats(syncMs, syncs, lockMs);
    if (syncs)
        trace(
            "hdUE mesh sync since last submit: %d meshes, %.1f ms summed over Hydra threads, %.1f ms of it "
            "waiting for the state lock, %.1f ms for uploads\n",
            syncs, syncMs, lockMs, streamWaitMicroseconds.exchange(0) / 1000.0);
}
// Without the state lock: only the backend and the packet (the UE thread owns the session).
void sendScene(const HdUEState& state, ScenePacket& packet) {
    const auto& backend = *state.backend;
    const auto session = state.session;
    const auto& api = backend.api();
    HdueSceneBatch batch{};
    batch.struct_size = sizeof(batch);
    batch.reset_scene = packet.firstBatch;
    batch.meshes = packet.meshes.data();
    batch.mesh_count = uint32_t(packet.meshes.size());
    batch.materials = packet.materials.data();
    batch.material_count = uint32_t(packet.materials.size());
    batch.removed_ids = packet.removed.data();
    batch.removed_count = uint32_t(packet.removed.size());
    if (batch.reset_scene || batch.mesh_count || batch.material_count || batch.removed_count) {
        const auto applyStart = std::chrono::steady_clock::now();
        backend.require(api.apply_scene(session, &batch), "apply_scene");
        uint64_t vertices = 0, triangles = 0;
        for (const auto& mesh : packet.meshes) {
            vertices += mesh.vertex_count;
            triangles += mesh.index_count / 3;
        }
        trace("hdUE scene submit: UE apply %.1f ms (%u meshes: %llu vertices, %llu triangles; %u materials)\n",
              std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - applyStart).count(),
              batch.mesh_count, (unsigned long long)vertices, (unsigned long long)triangles, batch.material_count);
        traceMeshSyncs();
    }
    if (!packet.extendedLights.empty() || packet.sendLinks) {
        HdueLightBatch update{sizeof(HdueLightBatch), uint32_t(packet.extendedLights.size()),
                              packet.extendedLights.data()};
        std::vector<const char*> ids;
        std::vector<uint32_t> links;
        for (const auto& [id, flags] : packet.linkedObjects) {
            ids.push_back(id.c_str());
            links.push_back(flags);
        }
        if (packet.sendLinks) {
            update.flags = HDUE_LIGHT_BATCH_LINKS;
            update.object_count = uint32_t(ids.size());
            update.object_ids = ids.data();
            update.object_links = links.data();
        }
        backend.require(api.upsert_lights(session, &update), "upsert_lights");
    }
    if (!packet.updates.empty()) {
        backend.require(api.update_meshes(session, packet.updates.data(), uint32_t(packet.updates.size())),
                        "update_meshes");
        for (size_t i = 0; i < packet.updates.size(); ++i)
            if (packet.updates[i].needs_upload) packet.reupload.push_back(packet.updates[i].id);
        trace("hdUE scene submit: %zu released meshes updated, %zu need their geometry again\n", packet.updates.size(),
              packet.reupload.size());
    }
    if (!packet.moves.empty()) {
        backend.require(api.set_transforms(session, packet.moves.data(), uint32_t(packet.moves.size())),
                        "set_transforms");
        trace("hdUE scene submit: %zu meshes moved, geometry kept\n", packet.moves.size());
        traceMeshSyncs();
    }
    for (const auto& id : packet.removedIds) backend.require(api.remove_asset(session, id.c_str()), "remove_asset");
    for (const auto* id : packet.removedAssets) backend.require(api.remove_asset(session, id), "remove_asset");
    for (const auto& desc : packet.sceneAssets) backend.require(api.upsert_asset(session, &desc), "upsert_asset");
    for (const auto& desc : packet.volumes) backend.require(api.upsert_volume(session, &desc), "upsert_volume");
    for (const auto& desc : packet.localFogs)
        backend.require(api.upsert_local_fog_volume(session, &desc), "upsert_local_fog_volume");
    for (const auto& desc : packet.postProcessVolumes)
        backend.require(api.upsert_post_process_volume(session, &desc), "upsert_post_process_volume");
    for (const auto& desc : packet.decals) backend.require(api.upsert_decal(session, &desc), "upsert_decal");
    for (const auto& desc : packet.grooms) backend.require(api.upsert_groom(session, &desc), "upsert_groom");
    const auto updatesStart = std::chrono::steady_clock::now();
    for (const auto& update : packet.materialUpdates)
        backend.require(api.set_material_parameters(session, &update), "set_material_parameters");
    if (!packet.materialUpdates.empty())
        trace("hdUE scene submit: %zu material parameter updates in %.1f ms\n", packet.materialUpdates.size(),
              std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - updatesStart).count());
}
// Under the state lock again: records what reached UE.
void finishScene(HdUEState& state, const ScenePacket& packet, const HdueSurfaceStatus& surface) {
    for (const auto& id : packet.removedIds) {
        if (state.meshes.count(id)) {
            state.dirtyMeshes.insert(id);
            ++state.revision;
            continue;
        }  // revived during the send
        state.geometryRevisions.erase(id);
        state.erasedMeshes.erase(id);
    }
    uint64_t releasedBytes = packet.releasedBytes;
    int released = packet.releasedMeshes;
    for (const auto& id : packet.genericMeshes) {
        ++state.geometryRevisions[id];
        // Not a mesh released when taken (prepareMeshes), nor a newer version Sync stored during the send: that one
        // uploads with the next batch.
        if (auto mesh = state.meshes.find(id); mesh != state.meshes.end() && !mesh->second.released &&
                                               !state.dirtyMeshes.count(id) && HdUEReleasable(state, mesh->second)) {
            releasedBytes += HdUEReleaseGeometry(mesh->second);
            ++released;
        }
    }
    for (const auto& id : packet.reupload)
        if (auto mesh = state.meshes.find(id); mesh != state.meshes.end() && !mesh->second.released) {
            if (state.dirtyMeshes.insert(id).second) state.pendingBytes += HdUEMeshBytes(mesh->second);
            ++state.revision;  // it still holds its geometry: the next upload sends it in full
        } else if (mesh != state.meshes.end()) {
            state.fullUploads.insert(id);
            state.repull.insert(mesh->second.sourceId);  // its arrays come back with the next Sync
            if (HdUETraceScene()) std::fprintf(stderr, "hdUE re-pulls %s from Hydra (geometry released)\n", id.c_str());
        }
    if (released && HdUETraceScene())
        std::fprintf(stderr, "hdUE released the geometry of %d uploaded meshes (%.1f MB)\n", released,
                     releasedBytes / 1048576.);
    if (packet.firstBatch) state.volumeGrids.clear();  // reset_scene removed them
    for (const auto& [id, grid] : packet.volumeGrids) state.volumeGrids[id] = grid;
    for (const auto& id : packet.removedIds) state.volumeGrids.erase(id);
    state.submittedMeshes += packet.meshes.size();
    state.submittedMaterials += packet.materials.size();
    state.materialParameterUpdates += packet.materialUpdates.size();
    state.autoLightActive = packet.autoLight;
    state.viewerLights = packet.cameraLights + (packet.autoLight ? 2 : 0);
    if (packet.surfaceUpdate) state.surfaceStatus = surface;
    state.submittedNativeLights = packet.nativeLights;
    state.linkedLights = packet.linkedLights;
    if (packet.sendLinks) state.linkedObjects = packet.linkedObjects;
    ++state.sceneSubmissions;
    state.pendingBytes =
        state.dirtyMeshes.empty() ? 0 : state.pendingBytes - std::min(state.pendingBytes, packet.bytes);
    // A streaming batch leaves the revision unsubmitted: Execute's submit uploads the rest and requests the frame.
    if (!packet.stream) state.submittedRevision = packet.revision;
    state.firstBatch = false;
}
// Uploads one batch of the scene changes since the last call (meshes up to meshBudget bytes); returns whether dirty
// meshes remain. Runs on the UE thread; holds the state lock only to copy and record.
bool submitBatch(HdUEState& state, uint64_t meshBudget, bool stream = false,
                 std::map<std::string, std::vector<GfVec3f>> points = {},
                 std::map<std::string, std::vector<GfMatrix4d>> instances = {}) {
    const auto start = std::chrono::steady_clock::now();
    const WarnScope warnings(state);
    ScenePacket packet;
    packet.stream = stream;
    packet.points = std::move(points);
    packet.instances = std::move(instances);
    size_t left = 0;
    {
        std::lock_guard lock(state.mutex);
        try {
            prepareScene(state, packet, meshBudget);
        } catch (...) {
            packet.giveBack(state);
            throw;
        }
        left = state.dirtyMeshes.size();
    }
    trace("hdUE scene prepare: %.1f ms under the state lock\n",
          std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
    HdueSurfaceStatus surface{sizeof(HdueSurfaceStatus)};
    if (!packet.meshes.empty() || !packet.materials.empty())
        state.setStage("Uploading scene: " + std::to_string(packet.meshes.size()) + " meshes, " +
                       std::to_string(packet.materials.size()) + " materials" +
                       (left ? " (" + std::to_string(left) + " meshes after this batch)" : std::string()));
    try {
        const auto convertStart = std::chrono::steady_clock::now();
        convertDeferred(packet);
        if (!packet.deferred.empty())
            trace("hdUE scene convert: %.1f ms for %zu meshes, without the state lock\n",
                  std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - convertStart).count(),
                  packet.deferred.size());
        sendScene(state, packet);
        if (packet.surfaceUpdate) {
            const auto& api = state.backend->api();
            HdueSurfaceBatch batch{sizeof(batch), uint32_t(packet.wet.size()), packet.wet.data()};
            state.backend->require(api.apply_surfaces(state.session, &batch), "apply_surface_effects");
            state.backend->require(api.get_surface_status(state.session, &surface), "surface_status");
        }
    } catch (...) {
        std::lock_guard lock(state.mutex);  // not uploaded: dirty again, for the next attempt
        packet.giveBack(state);
        throw;
    }
    std::lock_guard lock(state.mutex);
    finishScene(state, packet, surface);
    return !state.dirtyMeshes.empty();
}
// Uploads the scene changes since the last call, in batches: the upload descriptors copy each mesh's geometry again,
// so one packet for a whole large scene doubled its memory (NVIDIA's Da Vinci Workshop: 26 GB stored, as much again
// for the packet). Motion blur sub-frames send their deformed points and sheared instances in one packet.
void submit(HdUEState& state, std::map<std::string, std::vector<GfVec3f>> points = {},
            std::map<std::string, std::vector<GfMatrix4d>> instances = {}) {
    // shortcut: a fixed 1 GB of stored geometry per batch; size it from available memory if batches prove too small.
    const uint64_t budget = points.empty() && instances.empty() ? uint64_t(1) << 30 : ~uint64_t(0);
    for (bool more = true; more; points = {}, instances = {})
        more = submitBatch(state, budget, false, std::move(points), std::move(instances));
    state.setStage("Rendering");
}
}  // namespace
// HdUEReleasableMesh (scene_bookkeeping.h) for this process's UE host; tests link their own (scene_bookkeeping.cpp).
bool HdUEReleasable(const HdUEState& state, const HdUEMeshData& mesh) {
    return HdUEReleasableMesh(state, mesh, selfHost().worker.joinable());
}
// UE instances are FTransforms, which cannot hold shear (a rotated prototype under a non-uniform instance scale): a
// generic instanced mesh's sheared instances move into a mesh of their own, which prepareMeshes bakes into its
// vertices as a sheared non-instanced mesh is baked. The prototype then uploads, moves and releases as any instanced
// mesh, and motion blur bakes only the companion again (applyMotion).
void HdUEStoreShearCompanion(HdUEState& state, HdUEMeshData& prototype) {
    const auto id = HdUEShearedId(prototype.id);
    if (!prototype.instanced || std::none_of(prototype.instances.begin(), prototype.instances.end(), HdUEHasShear)) {
        HdUEDropShearCompanion(state, prototype.id);
        return;
    }
    const bool generic = prototype.sceneAsset.empty() &&
                         asset(state.setting<VtDictionary>("nativeMeshAssets", {}), prototype.id).empty();
    if (!HdUEBakesShear(prototype, generic)) {
        // A cooked asset has no vertices here to bake, and a companion past UE's vertex limit is not built.
        static std::once_flag warned;
        std::call_once(warned, [&] { TF_WARN("Sheared instances of %s render without shear", prototype.id.c_str()); });
        HdUEDropShearCompanion(state, prototype.id);
        return;
    }
    HdUEMeshData companion;
    companion.id = id;
    companion.sourceId = prototype.sourceId;  // re-pulled with its prototype
    companion.scenePath = prototype.scenePath;
    companion.bindingPath = id;  // no surface effects: they bind to the prototype's arrays only
    companion.material = prototype.material;
    companion.visible = prototype.visible;
    companion.renderTag = prototype.renderTag;
    companion.primId = prototype.primId;
    companion.categories = prototype.categories;
    companion.doubleSided = prototype.doubleSided;
    companion.instanced = companion.bakedInstances = true;
    companion.points = prototype.points;
    companion.normals = prototype.normals;
    companion.uv = prototype.uv;
    companion.uvSets = prototype.uvSets;
    companion.colors = prototype.colors;
    companion.indices = prototype.indices;
    companion.motionLeft = prototype.motionLeft;
    companion.motionRight = prototype.motionRight;
    companion.blurScale = prototype.blurScale;
    companion.instanceTimes = prototype.instanceTimes;
    companion.deformTimes = prototype.deformTimes;
    companion.deformOffsets = prototype.deformOffsets;
    // Per-instance arrays (those sized by the instances) split between the two.
    std::vector<char> sheared(prototype.instances.size());
    for (size_t i = 0; i < sheared.size(); ++i) sheared[i] = HdUEHasShear(prototype.instances[i]);
    const auto split = [&](auto& from, auto& to) {
        if (from.size() != sheared.size()) return;
        std::decay_t<decltype(from)> keep;
        for (size_t i = 0; i < from.size(); ++i) (sheared[i] ? to : keep).push_back(std::move(from[i]));
        from.swap(keep);
    };
    split(prototype.instanceColors, companion.instanceColors);
    split(prototype.instanceIds, companion.instanceIds);
    split(prototype.velocities, companion.velocities);
    split(prototype.accelerations, companion.accelerations);
    split(prototype.angularVelocities, companion.angularVelocities);
    companion.instanceSamples.resize(prototype.instanceSamples.size());
    for (size_t k = 0; k < prototype.instanceSamples.size(); ++k)
        split(prototype.instanceSamples[k], companion.instanceSamples[k]);
    split(prototype.instances, companion.instances);
    companion.geometryHash = HdUEGeometryHash(companion);
    const auto previous = state.meshes.find(id);
    bool changed = previous == state.meshes.end() || state.fullUploads.count(id) ||
                   previous->second.geometryHash != companion.geometryHash ||
                   previous->second.instances != companion.instances ||
                   previous->second.instanceColors != companion.instanceColors ||
                   previous->second.material != companion.material || previous->second.visible != companion.visible ||
                   previous->second.doubleSided != companion.doubleSided;
    if (!changed) {
        companion.pickMesh = previous->second.pickMesh;
        // UE keeps a released companion's geometry, unless it keeps its arrays now (moving): then it uploads.
        if (previous->second.released && HdUEReleasable(state, companion))
            HdUEReleaseGeometry(companion);
        else
            changed = previous->second.released;
    }
    state.meshes[id] = std::move(companion);
    state.fullUploads.erase(id);
    state.removed.erase(id);
    state.erasedMeshes.erase(id);
    if (changed) {
        if (state.dirtyMeshes.insert(id).second) state.pendingBytes += HdUEMeshBytes(state.meshes[id]);
        ++state.revision;
    }
}
void HdUEDropShearCompanion(HdUEState& state, const std::string& prototype) {
    const auto id = HdUEShearedId(prototype);
    if (!state.meshes.erase(id)) return;
    state.dirtyMeshes.erase(id);
    state.movedMeshes.erase(id);
    state.fullUploads.erase(id);
    state.removed.insert(id);
    ++state.revision;
}
// Streaming: a scene too large to hold twice uploads while Hydra still syncs it. Mesh::Sync calls this after storing
// a mesh; once 1 GB of stored geometry waits, hdUE's UE thread uploads it in batches (finishScene frees what it
// sends), and Sync threads wait while more than 4 GB waits. Not in usdview, which drives UE from its own thread (post
// would run inline on a Sync thread).
// The session is created here if the first Execute has not come yet, at the render settings' resolution; Execute
// resizes it, keeping the scene.
void HdUEStreamMeshes(HdUEState& s) {
    auto& host = selfHost();
    if (!host.worker.joinable() || std::this_thread::get_id() == host.worker.get_id()) return;
    // HDUE_STREAM_BYTES overrides the batch size (tests stream small scenes); the cap is four batches.
    static const uint64_t Batch =
        TfGetenvInt("HDUE_STREAM_BYTES", 0) > 0 ? uint64_t(TfGetenvInt("HDUE_STREAM_BYTES", 0)) : uint64_t(1) << 30;
    const uint64_t Cap = 4 * Batch;
    std::unique_lock lock(s.mutex);
    // After a failed upload, Execute reports the error: posting the batch again on every later Sync repeated it.
    if (s.pendingBytes < Batch || !s.error.empty()) return;
    if (!s.streamQueued) {
        s.streamQueued = true;
        host.post([&s] {
            try {
                if (!s.session) {
                    const auto resolution = s.setting<GfVec2i>("resolution", GfVec2i(0));
                    HdueSessionDesc desc{};
                    desc.struct_size = sizeof(desc);
                    desc.width = resolution[0] > 0 ? uint32_t(resolution[0]) : 640;
                    desc.height = resolution[1] > 0 ? uint32_t(resolution[1]) : 360;
                    s.backend->require(s.backend->api().create_session(&desc, &s.session), "create_session");
                    s.locked([&] {
                        s.width = desc.width;
                        s.height = desc.height;
                        s.firstBatch = true;
                        s.geometryRevisions.clear();
                        s.surfaceStatus = {sizeof(HdueSurfaceStatus)};
                    });
                }
                while (s.locked([&] { return s.pendingBytes >= Batch; })) {
                    submitBatch(s, Batch, true);
                    s.drained.notify_all();
                }
            } catch (const std::exception& e) {
                s.setError(e.what());
            }
            s.locked([&] { s.streamQueued = false; });
            s.drained.notify_all();
        });
    }
    const auto waitStart = std::chrono::steady_clock::now();
    s.drained.wait(lock, [&] { return s.pendingBytes < Cap || !s.streamQueued; });
    streamWaitMicroseconds +=
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - waitStart).count();
}
namespace {
class Pass final : public HdRenderPass {
    std::shared_ptr<HdUEState> state_;
    GfMatrix4d view_{0.0}, projection_{0.0};
    GfVec4f lens_{0.f};  // fStop, focus distance, focal length, linear exposure scale of the requested camera
    std::array<float, 7> distortion_{0, 0, 0, 0, 0, .5f, .5f};  // its lens distortion (PassSnapshot::distortion)
    // Motion blur: the beauty averages subframes_ converged renders at times spread over the shutter.
    int subframe_ = 0, subframes_ = 1;
    uint32_t subframeSamples_ = 0;  // Path Tracer samples of the finished sub-frames
    bool subframeDue_ = false, motionApplied_ = false;
    std::vector<float> accum_;
    // Moves every moving mesh to frame-relative time t through set_transforms; t = 0 restores the submitted pose.
    void applyMotion(HdUEState& s, float t) {
        if (!t && !motionApplied_) return;
        const auto basis = sceneBasis(s);
        const auto inverse = basis.GetInverse();
        std::unique_lock lock(s.mutex);
        std::vector<std::vector<double>> storage;
        std::vector<const std::string*> ids;
        std::map<std::string, std::vector<GfMatrix4d>> instances;
        const auto nativeMeshes = s.setting<VtDictionary>("nativeMeshAssets", {});
        for (const auto& [id, mesh] : s.meshes) {
            if (!mesh.moving()) continue;
            const float tm = t * mesh.blurScale;
            const auto left = mesh.motionLeft.at(tm), right = mesh.motionRight.at(tm);
            const auto place = [&](GfMatrix4d m, size_t instance) {
                m = left * m * right;
                const bool velocity = mesh.velocities.size() > instance,
                           acceleration = mesh.accelerations.size() > instance;
                for (int c = 0; c < 3; ++c)
                    m[3][c] += (velocity ? mesh.velocities[instance][c] * tm : 0.f) +
                               (acceleration ? mesh.accelerations[instance][c] * tm * tm / 2 : 0.f);
                if (mesh.angularVelocities.size() > instance && mesh.angularVelocities[instance] != GfVec3f(0)) {
                    const GfVec3d axis(mesh.angularVelocities[instance]), at = m.ExtractTranslation();
                    m = m * GfMatrix4d(1).SetTranslate(-at) *
                        GfMatrix4d(1).SetRotate(GfRotation(axis, axis.GetLength() * tm)) *
                        GfMatrix4d(1).SetTranslate(at);
                }
                return m;
            };
            if (mesh.bakedInstances) {
                // A sheared-instance companion is resubmitted with its instances baked at t, as deforming meshes are.
                auto& placed = instances[id];
                for (size_t i = 0; i < mesh.instances.size(); ++i) placed.push_back(place(mesh.instanceAt(i, tm), i));
                s.dirtyMeshes.insert(id);
                continue;
            }
            auto& out = storage.emplace_back();
            const auto push = [&](const GfMatrix4d& usd) {
                const auto m = inverse * usd * basis;
                for (int r = 0; r < 4; ++r)
                    for (int c = 0; c < 4; ++c) out.push_back(m[r][c]);
            };
            if (mesh.instanced)
                for (size_t i = 0; i < mesh.instances.size(); ++i) push(place(mesh.instanceAt(i, tm), i));
            else if (!asset(nativeMeshes, id).empty() || !HdUEShears(mesh.transform))
                push(place(mesh.transform, SIZE_MAX));
            else
                push(mesh.transform.GetInverse() * place(mesh.transform, SIZE_MAX));  // baked into world space
            ids.push_back(&id);
        }
        // Deforming meshes are resubmitted with their points at t, before set_transforms moves them.
        std::map<std::string, std::vector<GfVec3f>> deformed;
        for (const auto& [id, mesh] : s.meshes)
            if (!mesh.deformTimes.empty() && mesh.sceneAsset.empty()) {
                deformed[id] = mesh.pointsAt(t * mesh.blurScale);
                s.dirtyMeshes.insert(id);
            }
        std::vector<std::string> names;
        names.reserve(ids.size());
        for (const auto* id : ids) names.push_back(*id);
        lock.unlock();
        if (!deformed.empty() || !instances.empty()) submit(s, std::move(deformed), std::move(instances));
        std::vector<HdueMeshTransform> moves;
        for (size_t i = 0; i < names.size(); ++i)
            moves.push_back({names[i].c_str(), uint32_t(storage[i].size() / 16), storage[i].data()});
        if (!moves.empty())
            s.backend->require(s.backend->api().set_transforms(s.session, moves.data(), uint32_t(moves.size())),
                               "set_transforms");
        motionApplied_ = t != 0;
    }
    // Read by IsConverged on the host's thread while the UE thread writes them.
    std::atomic<uint64_t> settingsVersion_{~uint64_t(0)};
    uint64_t lastFrame_ = 0;
    double centimetersPerUnit_ = 1;
    bool depthEnabled_ = false;
    std::atomic<bool> converged_{false};
    std::atomic<bool> executeQueued_{false};  // Houdini's UI: an Execute posted to the UE thread and not yet started
    std::set<TfToken> warnedVars_;            // render vars hdUE does not render, warned once each
    std::vector<HdUERenderBuffer*>
        extraBeauties_;  // further render vars of the beauty (C in one product, Ci in another)
    std::chrono::steady_clock::time_point lastRequestAt_{};
    // GBuffer AOVs render one by one after the beauty converges, from its camera.
    std::unique_ptr<HdUERenderBuffer> internalColor_;  // beauty target when no color AOV is bound
    HdueRenderRequest beautyRequest_{};
    std::vector<std::pair<HdUERenderBuffer*, uint32_t>> aovs_;
#if defined(HDUE_HOUDINI)
    // Houdini's GL viewport takes every frame from the backend's shared GPU ring (gpu_frames.h); the CPU buffers then
    // receive only converged frames, for Map (scripts, tests). The CPU path stays for what it computes
    // after readback: motion blur sub-frame averaging and a non-identity OCIO scene_linear.
    HdueGpuOptions gpuOptions_{};
    HdUERenderBuffer* gpuBuffers_[2] = {};
    uint64_t gpuFrame_ = 0;
    bool gpuUnsupported_ = false;  // UE refused shared frames once: never configured again (it did, every Execute)
    void syncGpuFrames(HdUEState& s, HdUERenderBuffer& buffer, HdUERenderBuffer* depth) {
        const auto frames = s.locked([&] { return s.gpuFrames; });
        const auto& api = s.backend->api();
        HdueGpuOptions options{sizeof(options)};
        options.enabled =
            frames && !frames->failed() && !gpuUnsupported_ && subframes_ <= 1 && HdUESceneLinearIsRec709();
        options.depth = depth != nullptr;
        options.color_scale = s.exposed() ? lens_[3] : 1.f;  // camera exposure, as the CPU path applies it
        options.depth_scale = float(1 / centimetersPerUnit_);
        if (std::memcmp(&options, &gpuOptions_, sizeof(options)) || gpuBuffers_[0] != &buffer ||
            gpuBuffers_[1] != depth) {
            if (api.configure_gpu_frames(s.session, &options) != HDUE_OK && options.enabled) {  // not a D3D12 runtime
                options.enabled = 0;
                gpuUnsupported_ = true;
                s.backend->require(api.configure_gpu_frames(s.session, &options), "configure_gpu_frames");
            }
            for (auto* bound : {&buffer, depth})
                if (bound) bound->setResource(nullptr);
            if (options.enabled) {
                frames->setSession(s.session);
                buffer.setResource([frames, target = &buffer] {
                    return frames->color(target->GetWidth(), target->GetHeight(), target->IsConverged());
                });
                if (depth) depth->setResource([frames] { return frames->depth(); });
            }
            gpuOptions_ = options;
            gpuBuffers_[0] = &buffer;
            gpuBuffers_[1] = depth;
        }
        if (!options.enabled) return;
        HdueFrameInfo frame{};
        frame.struct_size = sizeof(frame);
        const auto polled = api.poll_gpu_frame(s.session, &frame);
        if (polled == HDUE_NOT_SUPPORTED) {  // UE cannot share textures here; its draws are all read back again
            buffer.setResource(nullptr);
            if (depth) depth->setResource(nullptr);
            gpuOptions_.enabled = 0;
            gpuUnsupported_ = true;
            return;
        }
        if (polled != HDUE_PENDING) s.backend->require(polled, "poll_gpu_frame");
        // The host redraws the viewport when publishedFrames changes.
        if (polled == HDUE_OK && frame.frame_id != gpuFrame_) {
            gpuFrame_ = frame.frame_id;
            trace("hdUE gpu frame %llu: generation %llu of %llu requested, %u samples, converged %d\n",
                  (unsigned long long)frame.frame_id, (unsigned long long)frame.generation,
                  (unsigned long long)s.generation, frame.completed_samples, int(frame.converged));
            s.locked([&] {
                ++s.publishedFrames;
                s.sharedGeneration = frame.generation;
                s.sharedSamples = frame.completed_samples;
            });
        }
    }
#endif
    size_t aovSlot_ = 0;
    bool aovInFlight_ = false;
    // Motion vectors: the buffers pass first renders the frame before (unpublished), so UE's velocity buffer holds the
    // motion since then.
    bool velocityPriming_ = false, velocityPrimed_ = false;
    std::atomic<bool> aovsDone_{true};  // also true while no AOV is bound
    // An AOV frame too short to publish, in a batch host (husk): Execute fails the frame with it.
    std::string shortAov_;
    void publishAov(HdUERenderBuffer& target, HdUEAovFormat format, const HdueFrameInfo& frame,
                    std::vector<float> rgba) {
        const size_t count = size_t(frame.width) * frame.height;
        // Only the Int path reads an empty frame (as no prim, -1); the others index every pixel. The buffer keeps its
        // previous contents.
        if ((format != HdUEAovFormat::Int || !rgba.empty()) && rgba.size() < count * 4) {
            const auto message = "hdUE does not publish AOV " + target.GetId().GetString() + ": its frame holds " +
                                 std::to_string(rgba.size()) + " values for " + std::to_string(frame.width) + "x" +
                                 std::to_string(frame.height) + " pixels";
            HdUEWarnOnce(message);
            if (!selfHost().continuous) shortAov_ = message;
            return;
        }
        if (format == HdUEAovFormat::Int) {
            // Int32 buffers hold the integer bit patterns in the float storage.
            std::vector<float> out(count);
            for (size_t i = 0; i < count; ++i) {
                const int32_t value = rgba.empty() ? -1 : idAt(&rgba[i * 4]);
                std::memcpy(&out[i], &value, sizeof(value));
            }
            target.publish(frame, std::move(out), 1);
            return;
        }
        if (format == HdUEAovFormat::Beauty) {
            // A lighting component: exposed and converted like the beauty, so components add up to it.
            if (lens_[3] != 1.f && state_->exposed())
                for (size_t i = 0; i + 3 < rgba.size(); i += 4)
                    for (int c = 0; c < 3; ++c) rgba[i + c] *= lens_[3];
            HdUEToSceneLinear(rgba);
            target.publish(frame, std::move(rgba), 4);
            return;
        }
        const bool vector = format != HdUEAovFormat::Float;
        const bool zUp = state_->setting<std::string>("upAxis", HdUESettingDefaults::upAxis) == "Z";
        std::vector<float> out(count * (vector ? 3 : 1));
        for (size_t i = 0; i < count; ++i) {
            const float* p = &rgba[i * 4];
            if (!vector) {
                out[i] = p[0];
                continue;
            }
            float* o = &out[i * 3];
            // UE world directions back to USD world: the inverse of HdUEState::convert.
            if (format == HdUEAovFormat::Vector && zUp) {
                o[0] = p[0];
                o[1] = -p[1];
                o[2] = p[2];
            } else if (format == HdUEAovFormat::Vector) {
                o[0] = p[1];
                o[1] = p[2];
                o[2] = -p[0];
            } else {
                o[0] = p[0];
                o[1] = p[1];
                o[2] = p[2];
            }
            // GBuffer normals are not normalized; background pixels stay zero.
            if (const float length = std::sqrt(o[0] * o[0] + o[1] * o[1] + o[2] * o[2]);
                format == HdUEAovFormat::Vector && length > 1e-6f)
                for (int c = 0; c < 3; ++c) o[c] /= length;
        }
        target.publish(frame, std::move(out), vector ? 3 : 1);
    }
    // Buffer visualization render vars (HdUEAovTable Buffer rows), rendered together in one HDUE_AOV_BUFFERS pass.
    struct BufferVar {
        HdUERenderBuffer* target = nullptr;
        const HdUEAovInfo* row = nullptr;
        bool operator==(const BufferVar&) const = default;
    };
    std::vector<BufferVar> bufferVars_;
    // False when the Render Thread published another AOV frame after copy_frame (as copy_frame itself can find):
    // nothing is published, and the next Execute copies the newer frame.
    bool publishBuffers(HdUEState& s, const HdueFrameInfo& frame) {
        std::vector<const char*> names;
        std::vector<std::vector<float>> copies;
        for (const auto& var : bufferVars_) {
            const auto index = std::find(names.begin(), names.end(), var.row->buffer) - names.begin();
            if (size_t(index) < names.size()) {  // a second var of one buffer: copied once
                copies.push_back(
                    copies[std::find_if(bufferVars_.begin(), bufferVars_.end(),
                                        [&](const BufferVar& v) { return v.row->buffer == var.row->buffer; }) -
                           bufferVars_.begin()]);
                continue;
            }
            names.push_back(var.row->buffer);
            std::vector<float> rgba(size_t(frame.required_bytes / sizeof(float)));
            const auto copied = s.backend->api().copy_aov_buffer(s.session, frame.frame_id, uint32_t(index),
                                                                 rgba.data(), frame.required_bytes);
            if (copied == HDUE_STALE_FRAME) return false;
            s.backend->require(copied, "copy_buffer");
            copies.push_back(std::move(rgba));
        }
        for (size_t i = 0; i < bufferVars_.size(); ++i) {
            // UE's direction buffers (WorldNormal, WorldTangent) are encoded as 0.5 + 0.5 * direction.
            if (bufferVars_[i].row->format == HdUEAovFormat::Vector)
                for (auto& value : copies[i]) value = 2 * value - 1;
            publishAov(*bufferVars_[i].target, bufferVars_[i].row->format, frame, std::move(copies[i]));
        }
        return true;
    }
    // The ID passes' encoding (HDUE_AOV_PRIM_ID): R = id / 2048, G = id % 2048, B = 1 where a mesh is visible.
    static int32_t idAt(const float* p) {
        return p[2] > .5f ? int32_t(std::lround(p[0])) * 2048 + int32_t(std::lround(p[1])) : -1;
    }
    // Cryptomatte render vars (CryptoObject00, CryptoMaterial01, ...): their buffer, kind (HdUECryptomatteLayer) and
    // layer.
    struct CryptoVar {
        HdUERenderBuffer* target = nullptr;
        int kind = 0, layer = 0;
        bool operator==(const CryptoVar&) const = default;
    };
    static constexpr size_t kCryptomatteSamples = 16;
    std::unique_ptr<HdUERenderBuffer> cryptoIds_;  // the target of the Cryptomatte ID passes in aovs_
    std::vector<CryptoVar> cryptoVars_;
    std::vector<int32_t> cryptoSamples_;  // kCryptomatteSamples prim IDs per pixel
    size_t cryptoSample() const {
        return aovSlot_ - size_t(std::find_if(aovs_.begin(), aovs_.end(),
                                              [&](const auto& aov) { return aov.first == cryptoIds_.get(); }) -
                                 aovs_.begin());
    }
    // One Cryptomatte ID pass joins the samples; the last publishes the layers and their metadata (render stats).
    void accumulateCryptomatte(HdUEState& s, const HdueFrameInfo& frame, const std::vector<float>& rgba) {
        constexpr size_t n = kCryptomatteSamples;
        const size_t count = size_t(frame.width) * frame.height, sample = cryptoSample();
        if (sample == 0) cryptoSamples_.assign(count * n, -1);
        if (cryptoSamples_.size() != count * n || rgba.size() < count * 4) return;
        for (size_t i = 0; i < count; ++i) cryptoSamples_[i * n + sample] = idAt(&rgba[i * 4]);
        if (sample + 1 < n) return;
        // Names: the prim's scene path, and its bound material (none for display colours); a GeomSubset's material is
        // not told apart, the ID pass draws the whole mesh with one ID.
        std::map<int32_t, std::array<std::string, 2>> names;
        s.locked([&] {
            for (const auto& [id, mesh] : s.meshes) {
                if (mesh.primId < 0) continue;
                auto& entry = names[mesh.primId];
                entry[0] = mesh.scenePath;
                if (mesh.id == mesh.sourceId || entry[1].empty())
                    entry[1] = TfStringEndsWith(mesh.material, ".displayColor") ? std::string() : mesh.material;
            }
        });
        // The manifests list the prims the samples hit: a flag per known prim ID (16 samples per pixel; a std::set
        // of them took about a second per 1080p frame).
        std::vector<uint8_t> seen(names.empty() ? 0 : size_t(std::max(0, names.rbegin()->first)) + 1);
        for (const int32_t id : cryptoSamples_)
            if (id >= 0 && size_t(id) < seen.size()) seen[size_t(id)] = 1;
        std::unordered_map<int32_t, std::array<uint32_t, 2>> hashes;
        std::map<std::string, uint32_t> manifests[2];
        for (const auto& [id, entry] : names) {
            if (id < 0 || !seen[size_t(id)]) continue;
            for (int kind = 0; kind < 2; ++kind)
                if (!entry[kind].empty()) {
                    hashes[id][kind] = HdUECryptomatteHash(entry[kind]);
                    manifests[kind][entry[kind]] = hashes[id][kind];
                }
        }
        size_t layers[2] = {0, 0};
        for (const auto& var : cryptoVars_) layers[var.kind] = std::max(layers[var.kind], size_t(var.layer) + 1);
        std::vector<float> ranks[2];
        for (int kind = 0; kind < 2; ++kind) ranks[kind].resize(count * layers[kind] * 4);
        WorkParallelForN(count, [&](size_t begin, size_t end) {
            uint32_t ids[n];
            for (size_t i = begin; i < end; ++i)
                for (int kind = 0; kind < 2; ++kind) {
                    if (!layers[kind]) continue;
                    for (size_t k = 0; k < n; ++k) {
                        const auto it = hashes.find(cryptoSamples_[i * n + k]);
                        ids[k] = it == hashes.end() ? 0 : it->second[kind];
                    }
                    HdUECryptomatteRanks(ids, n, &ranks[kind][i * layers[kind] * 4], layers[kind] * 2);
                }
        });
        for (const auto& var : cryptoVars_) {
            std::vector<float> out(count * 4);
            for (size_t i = 0; i < count; ++i)
                std::copy_n(&ranks[var.kind][(i * layers[var.kind] + var.layer) * 4], 4, &out[i * 4]);
            var.target->publish(frame, std::move(out), 4);
        }
        // husk writes these as each layer's cryptomatte/<key>/ metadata (UsdRenderers.json husk.metadata). Prim and
        // material paths need no JSON escaping.
        VtDictionary metadata;
        for (int kind = 0; kind < 2; ++kind) {
            if (!layers[kind]) continue;
            std::string manifest;
            char hex[9];
            for (const auto& [name, hash] : manifests[kind]) {
                std::snprintf(hex, sizeof(hex), "%08x", hash);
                manifest += (manifest.empty() ? "{\"" : ",\"") + name + "\":\"" + hex + "\"";
            }
            const std::string layer = kind ? "CryptoMaterial" : "CryptoObject";
            metadata[layer + "_name"] = VtValue(layer);
            metadata[layer + "_hash"] = VtValue(std::string("MurmurHash3_32"));
            metadata[layer + "_conversion"] = VtValue(std::string("uint32_to_float32"));
            metadata[layer + "_manifest"] = VtValue(manifest.empty() ? "{}" : manifest + "}");
        }
        s.locked([&] { s.cryptomatte = std::move(metadata); });
    }
    // A bound render var hdUE does not render (other light path expressions, primvars, unknown names): its clear value,
    // converged, as HdArnold does, so hosts never wait for it; -1 in integer buffers ("no prim").
    static void clear(HdUERenderBuffer& target) {
        if (!target.GetWidth() || target.IsConverged()) return;
        HdueFrameInfo blank{};
        blank.struct_size = sizeof(blank);
        blank.width = target.GetWidth();
        blank.height = target.GetHeight();
        blank.converged = 1;
        const size_t channels = HdGetComponentCount(target.GetFormat());
        std::vector<float> values(size_t(blank.width) * blank.height * channels, 0.f);
        if (HdGetComponentFormat(target.GetFormat()) == HdFormatInt32) {
            const int32_t none = -1;
            for (auto& v : values) std::memcpy(&v, &none, sizeof(none));
        }
        target.publish(blank, std::move(values), channels);
    }

public:
    Pass(HdRenderIndex* index, const HdRprimCollection& collection, std::shared_ptr<HdUEState> state)
        : HdRenderPass(index, collection), state_(std::move(state)) {}
    // A posted Execute must not outlive the pass: wait for the UE thread to drain its queue.
    ~Pass() override {
        if (selfHost().continuous && selfHost().worker.joinable())
            selfHost().run([this] { selfHost().pumps.erase(this); });
    }
    // Hydra syncs render tasks, and so this pass, before it collects the dirty rprims of the same SyncAll.
    void _Sync() override {
        std::map<SdfPath, HdDirtyBits> dirty;
        HdDirtyBits all = 0;
        state_->locked([&] {
            dirty.swap(state_->pendingDirty);
            all = std::exchange(state_->pendingAllDirty, 0);
        });
        auto& index = *GetRenderIndex();
        auto& tracker = index.GetChangeTracker();
        if (all)
            for (const auto& id : index.GetRprimIds()) tracker.MarkRprimDirty(id, all);
        for (const auto& [id, bits] : dirty)
            if (index.GetRprim(id)) tracker.MarkRprimDirty(id, bits);
        if ((all & HdChangeTracker::DirtyPrimvar) && HdUETraceScene())
            TF_STATUS("hdUE wet settings: rprims=%zu", index.GetRprimIds().size());
    }
    bool IsConverged() const override {
        if (const auto error = state_->setting<std::string>("wetValidationError", ""); !error.empty())
            return converged_ && state_->locked([&] { return state_->error == error; });  // the UE thread writes it
        if (!state_->setting<bool>("materialGraphValid", true)) return true;
        return converged_ && aovsDone_ && settingsVersion_ == state_->requestSettingsRevision &&
               state_->submittedRevision == state_->revision && state_->locked([&] {
                   return state_->repull.empty() && state_->pendingDirty.empty() && !state_->pendingAllDirty;
               });
    }
    // What Execute reads from Hydra's render pass state, copied on the calling thread: Houdini reuses that object for
    // its other drawing once Execute returns, so a posted Execute must not read it later.
    // The camera's values and the bound buffers are copied or resolved here too: a posted Execute runs while Houdini
    // syncs or deletes the camera and buffers, so it never dereferences Hydra's camera or looks up the render index.
    // Buffers are deleted on the UE thread (DestroyBprim), so one alive at the start of an Execute stays alive in it.
    struct PassSnapshot {
        HdRenderPassAovBindingVector aovs;
        std::vector<HdRenderBuffer*> buffers;
        GfMatrix4d view, projection;
        SdfPath cameraId;
        bool camera = false;
        double shutterOpen = 0, shutterClose = 0;
        float nearClip = .1f, farClip = 0;
        GfVec4f lens{0.f};
        // UE's spherical lens distortion from unreal:lensDistortion:* on the camera (K1, K2, K3, P1, P2, principal
        // point).
        std::array<float, 7> distortion{0, 0, 0, 0, 0, .5f, .5f};
        std::vector<GfVec2i> sizes;
        bool same(const PassSnapshot& o) const {
            return aovs == o.aovs && view == o.view && projection == o.projection && cameraId == o.cameraId &&
                   lens == o.lens && distortion == o.distortion && sizes == o.sizes;
        }
    };
    // Framing (crops, tiles, overscan, non-square pixels): UE fills the whole render buffer, so the projection maps the
    // data window onto it. With Hydra framing, GetProjectionMatrix maps the data window to NDC; the data window may be
    // a part of the buffer (CameraUtilFraming), so it is remapped. husk sets no framing: it passes the data window as
    // the viewport (x, y from the bottom, in pixels of the resolution) with the buffer at its size, the resolution,
    // pixel aspect and conform policy as settings, and conforms the camera to the data window rather than the image.
    GfMatrix4d framedProjection(const HdRenderPassState& state, const HdCamera& camera,
                                const std::vector<GfVec2i>& sizes) const {
        auto& s = *state_;
        const auto resolution = s.setting<GfVec2i>("resolution", GfVec2i(0));
        if (!state.GetFraming().IsValid() && resolution[0] > 0 && resolution[1] > 0 &&
            s.setting<std::string>("houdini:renderer", "") == "husk") {
            const auto vp = state.GetViewport();
            const CameraUtilFraming framing(
                GfRange2f(GfVec2f(0), GfVec2f(resolution)),
                GfRect2i(GfVec2i(int(vp[0]), resolution[1] - int(vp[1]) - int(vp[3])), int(vp[2]), int(vp[3])),
                s.setting<float>("pixelAspectRatio", 1.f));
            const auto policy = s.setting<std::string>("aspectRatioConformPolicy", "expandAperture");
            return framing.ApplyToProjectionMatrix(camera.ComputeProjectionMatrix(),
                                                   policy == "cropAperture"             ? CameraUtilCrop
                                                   : policy == "adjustApertureWidth"    ? CameraUtilMatchVertically
                                                   : policy == "adjustApertureHeight"   ? CameraUtilMatchHorizontally
                                                   : policy == "adjustPixelAspectRatio" ? CameraUtilDontConform
                                                                                        : CameraUtilFit);
        }
        auto projection = state.GetProjectionMatrix();
        const auto& framing = state.GetFraming();
        const auto size = sizes.empty() ? GfVec2i(0) : sizes[0];
        if (!framing.IsValid() || size[0] <= 0 || size[1] <= 0) return projection;
        const auto& w = framing.dataWindow;  // pixels of the buffer, y down
        GfMatrix4d remap(1);
        remap[0][0] = double(w.GetWidth()) / size[0];
        remap[1][1] = double(w.GetHeight()) / size[1];
        remap[3][0] = double(2 * w.GetMinX() + w.GetWidth() - size[0]) / size[0];
        remap[3][1] = double(size[1] - 2 * w.GetMinY() - w.GetHeight()) / size[1];
        return projection * remap;
    }
#if defined(HDUE_HOUDINI)
    // The Python expression's string result; "" with error set when Python failed.
    static std::string python(const std::string& expression, std::string& error) {
        const auto result = PYrunPythonExpression(expression.c_str(), PY_Result::STRING);
        if (result.myResultType == PY_Result::STRING) return result.myStringValue.toStdString();
        error = "Python failed: " + result.myErrValue.toStdString();
        return {};
    }
    // Prepared materials in batch renders: the Solaris viewport's host binds the cooked MaterialX and Substrate Builder
    // assets from a Python stage walk (hdue_materialx.PreparedMaterials); husk runs no host, so the delegate runs the
    // same walk (hdue_batch.resolve) on the stage it renders, through Houdini's Python, whenever the frame or a library
    // changes, and applies its three settings itself. An unprepared or stale material fails the frame with the
    // library's message, as the viewport shows it.
    void resolvePreparedMaterials() {
        auto& s = *state_;
        // Scene-controlled text reaches Python as hex-encoded bytes, so no character can end the string or add code.
        const auto quoted = [](const std::string& text) {
            static const char* digits = "0123456789abcdef";
            std::string hex;
            for (const unsigned char c : text) hex += {digits[c >> 4], digits[c & 15]};
            return "bytes.fromhex('" + hex + "').decode('utf-8')";
        };
        // The libraries and whether unprepared Substrate Builder graphs are prepared first (as the viewport does).
        const auto libraries =
            quoted(s.setting<std::string>("materialxLibrary", HdUESettingDefaults::materialxLibrary)) + ", " +
            quoted(s.setting<std::string>("substrateLibrary", HdUESettingDefaults::substrateLibrary)) + ", " +
            (s.setting<bool>("substrateAutoPrepare", HdUESettingDefaults::substrateAutoPrepare) ? "True" : "False");
        const double frame = s.setting<double>("houdini:frame", 1.);
        const auto stage = HdUEBatchStage();
        std::string error;
        if (!stage) {
            // No stage reached UsdImaging's adapters (implicit_surfaces.cpp): with a library to apply, the frame
            // fails rather than render every prepared material with its fallback.
            if (s.preparedKey != "no stage|" + libraries) {
                s.preparedKey = "no stage|" + libraries;
                const auto configured = python("str(__import__('hdue_batch').configured(" + libraries + "))", error);
                s.preparedError = !error.empty() ? "hdUE prepared materials: " + error
                                  : configured == "True"
                                      ? "hdUE prepared materials: no USD stage to resolve the material libraries on"
                                      : "";
            }
            return;
        }
        // A result that is the same at every frame (no prepared material, no wet surface) is not resolved again.
        const auto stageKey = TfStringPrintf("%p|", stage.operator->()) + libraries;
        if (s.preparedKey == stageKey + "|static" || s.preparedKey == stageKey + TfStringPrintf("|%.6f", frame)) return;
        s.preparedError.clear();
        auto& cache = UsdUtilsStageCache::Get();
        const auto id = cache.Insert(stage);
        const auto text = python("__import__('hdue_batch').resolve_json(" + std::to_string(id.ToLongInt()) + ", " +
                                     TfStringify(frame) + ", " + libraries + ")",
                                 error);
        cache.Erase(id);  // the stage stays alive through UsdImaging; the cache would keep it for the process
        JsParseError parse;
        const auto json = error.empty() ? JsParseString(text, &parse) : JsValue();
        if (error.empty()) {
            if (!json.IsObject())
                error = "unreadable result: " + parse.reason;
            else if (const auto it = json.GetJsObject().find("error"); it != json.GetJsObject().end())
                error = it->second.GetString();
        }
        const auto staticResult = json.IsObject() && json.GetJsObject().count("static") &&
                                  json.GetJsObject().at("static").IsBool() && json.GetJsObject().at("static").GetBool();
        s.preparedKey = stageKey + (staticResult ? std::string("|static") : TfStringPrintf("|%.6f", frame));
        if (!error.empty()) {
            s.preparedError = "hdUE prepared materials: " + error;  // reported once, as the frame's error
            return;
        }
        // JSON to the hosts' value types: parameters' 3 and 4 numbers as GfVec3f and GfVec4f, numbers as float.
        std::function<VtValue(const JsValue&)> convert = [&](const JsValue& v) -> VtValue {
            if (v.IsObject()) {
                VtDictionary d;
                for (const auto& [name, item] : v.GetJsObject()) d[name] = convert(item);
                return VtValue(d);
            }
            if (v.IsArray()) {
                const auto& a = v.GetJsArray();
                std::vector<float> c;
                for (const auto& x : a) c.push_back(float(x.IsInt() ? double(x.GetInt64()) : x.GetReal()));
                if (c.size() == 3) return VtValue(GfVec3f(c[0], c[1], c[2]));
                if (c.size() == 4) return VtValue(GfVec4f(c[0], c[1], c[2], c[3]));
                if (c.size() == 2) return VtValue(GfVec2f(c[0], c[1]));
                return VtValue();
            }
            if (v.IsBool()) return VtValue(v.GetBool());
            if (v.IsString()) return VtValue(v.GetString());
            if (v.IsInt()) return VtValue(float(v.GetInt64()));
            if (v.IsReal()) return VtValue(float(v.GetReal()));
            return VtValue();
        };
        if (HdUETraceScene()) {
            const auto& o = json.GetJsObject();
            const auto count = [&](const char* name) {
                const auto it = o.find(name);
                return it != o.end() && it->second.IsObject() ? it->second.GetJsObject().size() : size_t(0);
            };
            std::fprintf(stderr, "hdUE prepared materials at frame %g: %zu assets, %zu parameter sets, %zu wet\n",
                         frame, count("nativeMaterialAssets"), count("nativeMaterialParameters"),
                         count("surfaceEffects"));
        }
        auto* delegate = GetRenderIndex()->GetRenderDelegate();
        for (const char* name : {"nativeMaterialAssets", "nativeMaterialParameters", "surfaceEffects"})
            if (const auto it = json.GetJsObject().find(name); it != json.GetJsObject().end())
                delegate->SetRenderSetting(TfToken(name), convert(it->second));
    }
#endif
    void _Execute(const HdRenderPassStateSharedPtr& state, const TfTokenVector& tags) override {
        const auto* camera = state->GetCamera();
        PassSnapshot snapshot{state->GetAovBindings(), {}, state->GetWorldToViewMatrix(), state->GetProjectionMatrix()};
        if (camera) {
            snapshot.camera = true;
            snapshot.cameraId = camera->GetId();
            snapshot.shutterOpen = camera->GetShutterOpen();
            snapshot.shutterClose = camera->GetShutterClose();
            snapshot.nearClip = camera->GetClippingRange().GetMin();
            snapshot.farClip = camera->GetClippingRange().GetMax();
            snapshot.lens = GfVec4f(camera->GetFStop(), camera->GetFocusDistance(), camera->GetFocalLength(),
                                    camera->GetLinearExposureScale());
            snapshot.distortion = HdUECameraLensDistortion(camera);
        }
        for (const auto& aov : snapshot.aovs) {
            auto* b = aov.renderBuffer ? aov.renderBuffer
                                       : static_cast<HdRenderBuffer*>(GetRenderIndex()->GetBprim(
                                             HdPrimTypeTokens->renderBuffer, aov.renderBufferId));
            snapshot.buffers.push_back(b);
            snapshot.sizes.emplace_back(b ? int(b->GetWidth()) : 0, b ? int(b->GetHeight()) : 0);
        }
        if (camera) snapshot.projection = framedProjection(*state, *camera, snapshot.sizes);
        // Houdini's viewport, looking through a scene camera during a long first sync (NVIDIA's Da Vinci Workshop),
        // passed an identity projection: no camera yet, which the backend rejected as an orthographic camera with
        // clipping 1..-1. Nothing is drawn until a later Execute has the camera.
        if (snapshot.projection == GfMatrix4d(1)) return;
        const auto pass = std::make_shared<const PassSnapshot>(std::move(snapshot));
        setRenderTags(tags);
#if defined(HDUE_HOUDINI)
        // Batch renders (husk) bind prepared materials as the Solaris viewport's host does, before the scene uploads.
        if (!selfHost().continuous) {
            resolvePreparedMaterials();
            // A material that cannot render as prepared fails the frame (husk's exit status), rather than render
            // with fallbacks.
            if (!state_->preparedError.empty()) {
                state_->setError(state_->preparedError);
                converged_ = true;
                return;
            }
        }
#endif
        // Released meshes an upload needs again come back through Hydra, re-synced here on the thread that drives Sync.
        HdUERepullMeshes(*state_, GetRenderIndex());
        // Wet masks read the scene delegate, which only this thread may use while Hydra syncs.
        if (state_->locked([&] { return state_->submittedRevision != state_->revision; }))
            HdUERefreshWetMasks(*state_, GetRenderIndex());
        // husk polls Execute at its own pace and UE advances one tick per call; when this process owns UE,
        // keep ticking for a while so a realtime frame takes its GPU time rather than husk's polling interval.
        auto& host = selfHost();
        if (!host.worker.joinable()) {
            // Houdini is quitting: UE ended (hdue_shutdown_ue) with its session, under viewports that still draw.
            if (host.continuous) {
                converged_ = true;
                return;
            }
            ueRun([&] { executeOnce(pass); });
            return;
        }
        if (host.continuous) {
            if (const auto error = host.error(); !error.empty()) {
                std::lock_guard lock(state_->mutex);
                state_->error = error;
                converged_ = true;
                return;
            }
            // Houdini's UI: post and return; Hydra calls again while not converged. A UE tick can take hundreds of ms
            // (scene uploads, ID-pass material swaps), which froze the UI while it waited.
            // Calls arriving while one is queued are coalesced, so the queued call and the pump always render the
            // newest camera: keeping the camera of the call that was queued lost Houdini's last move (it then saw a
            // converged image and stopped calling).
            // Only a new camera, AOV or size restarts convergence (scene and settings changes are in IsConverged):
            // Houdini calls again while a pass is not converged, so resetting it on every call kept Houdini redrawing
            // without end and a flipbook waiting for convergence until its own timeout.
            bool moved;
            {
                std::lock_guard lock(latestMutex_);
                moved = !latestPass_ || !latestPass_->same(*pass);
                latestPass_ = pass;
            }
            if (moved) converged_ = false;
            const auto eye = pass->view.GetInverse().ExtractTranslation();
            const bool skipped = executeQueued_.exchange(true);
            trace("hdUE execute posted=%d eye=(%.2f, %.2f, %.2f)\n", int(!skipped), eye[0], eye[1], eye[2]);
            if (skipped) return;
            host.post([this] {
                executeQueued_ = false;
                executeLatest();
                // Between Executes, keep publishing frames UE finishes for the newest camera.
                selfHost().pumps[this] = [this] {
                    if (!executeQueued_ && !IsConverged() && !state_->paused) executeLatest();
                };
            });
            return;
        }
        const auto waitStart = std::chrono::steady_clock::now();
        const auto ran = std::make_shared<std::chrono::steady_clock::time_point>();
        struct Report {
            std::chrono::steady_clock::time_point start;
            std::shared_ptr<std::chrono::steady_clock::time_point> ran;
            ~Report() {
                using namespace std::chrono;
                const auto end = steady_clock::now();
                if (ran->time_since_epoch().count())
                    trace("hdUE execute call: waited %.1f ms for the UE thread, %.1f ms total\n",
                          duration<double, std::milli>(*ran - start).count(),
                          duration<double, std::milli>(end - start).count());
            }
        } report{waitStart, ran};
        host.run([&] {
            *ran = std::chrono::steady_clock::now();
            // Houdini's UI: UE ticks between calls on its thread, so submit and poll without holding the UI thread.
            if (host.continuous) {
                executeOnce(pass);
                return;
            }
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
            do executeOnce(pass);
            while (!IsConverged() && state_->error.empty() && std::chrono::steady_clock::now() < deadline);
            host.drawing = !IsConverged() && state_->error.empty();
        });
    }
    std::mutex latestMutex_;
    std::shared_ptr<const PassSnapshot> latestPass_;
    void executeLatest() {
        std::shared_ptr<const PassSnapshot> pass;
        {
            std::lock_guard lock(latestMutex_);
            pass = latestPass_;
        }
        if (pass) executeOnce(pass);
    }
    // Render tags (purposes): prims whose tag the pass does not draw are sent hidden; a change re-sends only the prims
    // whose visibility it flips. Empty tags draw everything.
    void setRenderTags(TfTokenVector tags) {
        auto& s = *state_;
        // husk does not apply UsdRenderSettings includedPurposes to the pass's tags. Houdini's viewport sends its own
        // display purposes as the tags (proxy by default, as UE's USD Stage Actor loads), which the stage's render
        // settings must not override.
        if (!selfHost().continuous)
            tags = HdUEIncludedTags(std::move(tags), s.setting<VtTokenArray>("includedPurposes", {}));
        std::sort(tags.begin(), tags.end());
        std::lock_guard lock(s.mutex);
        if (tags == s.renderTags) return;
        trace("hdUE render tags: %s\n", TfStringJoin(tags.begin(), tags.end(), " ").c_str());
        const auto flips = [&](const TfToken& tag) {
            return HdUEState::tagShown(tags, tag) != HdUEState::tagShown(s.renderTags, tag);
        };
        for (const auto& [id, mesh] : s.meshes)
            if (flips(mesh.renderTag)) s.dirtyMeshes.insert(id);
        for (const auto& [id, volume] : s.volumes)
            if (flips(volume.renderTag)) s.dirtyVolumes.insert(id);
        s.renderTags = std::move(tags);
        ++s.revision;
    }
    void executeOnce(const std::shared_ptr<const PassSnapshot>& pass) {
        // HDUE_TRACE_TIMING=1: one line per Execute that did work, with where its time went.
        static const bool timing = TfGetenvBool("HDUE_TRACE_TIMING", false);
        using Clock = std::chrono::steady_clock;
        const auto start = Clock::now();
        double copyMs = 0, publishMs = 0, aovMs = 0;
        const auto ms = [](Clock::time_point a, Clock::time_point b) {
            return std::chrono::duration<double, std::milli>(b - a).count();
        };
        HdueFrameInfo traced{};
        bool requested = false;
        const WarnScope warnings(*state_);
        try {
            auto& s = *state_;
            if (const auto error = s.setting<std::string>("wetValidationError", ""); !error.empty()) {
                // Preparation/undo must change the graph before rendering can
                // resume. Stop Hydra's update loop, retaining the displayed AOV
                // while keeping the invalid request out of completed-frame APIs.
                s.setError(error);
                s.lastFrame = {};
                converged_ = true;
                return;
            }
#if defined(HDUE_HOUDINI)
            s.executeThread = GetCurrentThreadId();
#endif
            if (!selfHost().pumping) {
                const auto tickStart = Clock::now();
                selfHost()
                    .tick();  // pumps run right after the loop's tick: a second one doubled each frame's engine cost
                if (const double tickMs = ms(tickStart, Clock::now()); tickMs > 50)
                    trace("hdUE slow execute tick: %.1f ms\n", tickMs);
            }
            // Keep the last valid AOV while a prepared material graph is
            // invalid. Dirty USD data stays queued until preparation/undo.
            if (!s.setting<bool>("materialGraphValid", true)) {
                converged_ = true;
                return;
            }
            HdUERenderBuffer* buffer = nullptr;
            HdUERenderBuffer* depth = nullptr;
            HdUERenderBuffer* cameraDepth = nullptr;  // linear, in scene units
            std::vector<std::pair<HdUERenderBuffer*, uint32_t>> aovs;
            std::vector<CryptoVar> crypto;
            std::vector<BufferVar> bufferVars;
            const bool pathTraced =
                s.setting<std::string>("renderMode", HdUESettingDefaults::renderMode) == "pathtraced";
            extraBeauties_.clear();
            std::vector<HdRenderBuffer*> bound;  // alive buffers, by binding
            for (auto* b : pass->buffers) bound.push_back(HdUERenderBuffer::alive(b) ? b : nullptr);
            for (size_t binding = 0; binding < pass->aovs.size(); ++binding) {
                const auto& aov = pass->aovs[binding];
                auto* renderBuffer = bound[binding];
                // husk names bindings after the render var's AOV name; a raw var's sourceName says what to render.
                const auto setting = [&](const char* key) {
                    const auto it = aov.aovSettings.find(TfToken(key));
                    if (it == aov.aovSettings.end()) return TfToken();
                    return it->second.IsHolding<TfToken>()       ? it->second.UncheckedGet<TfToken>()
                           : it->second.IsHolding<std::string>() ? TfToken(it->second.UncheckedGet<std::string>())
                                                                 : TfToken();
                };
                TfToken name = aov.aovName;
                const auto sourceType = setting("sourceType"), sourceName = setting("sourceName");
                // Light path expressions: the whole beauty (Karma's C.*[LO], or C.*), else a lighting component of
                // the AOV table (Karma's names: C<RD>.*L, ...); primvar vars are not rendered.
                if (sourceType == TfToken("lpe")) {
                    const auto lpe = TfStringReplace(sourceName.GetString(), " ", "");
                    name = lpe == "C.*" || lpe == "C.*[LO]" || lpe == "C.*[OL]" ? HdAovTokens->color : TfToken(lpe);
                } else if (sourceType == TfToken("primvar"))
                    name = TfToken();
                else if (!sourceName.IsEmpty() && (sourceType.IsEmpty() || sourceType == TfToken("raw")))
                    name = sourceName;
                name = HdUEBeauty(name);
                if (const auto layer = HdUECryptomatteLayer(name.GetString()); layer.first >= 0) {
                    if (auto* target = dynamic_cast<HdUERenderBuffer*>(renderBuffer))
                        crypto.push_back({target, layer.first, layer.second});
                    continue;
                }
                const auto* row = HdUEFindAov(name.GetString());
                if (name != HdAovTokens->color && name != HdAovTokens->depth && name != HdAovTokens->cameraDepth &&
                    (!row || !(row->modes & (pathTraced ? HdUEPathTraced : HdUERealtime)))) {
                    if (warnedVars_.insert(aov.aovName).second)
                        TF_WARN("hdUE does not render the render var %s (%s %s)%s; it receives its clear value",
                                aov.aovName.GetText(), sourceType.GetText(), sourceName.GetText(),
                                row ? (pathTraced ? " in path-traced mode" : " in realtime mode") : "");
                    if (auto* target = dynamic_cast<HdUERenderBuffer*>(renderBuffer)) clear(*target);
                    continue;
                }
                if (name == HdAovTokens->color)
                    if (auto* b = dynamic_cast<HdUERenderBuffer*>(renderBuffer))
                        (buffer ? extraBeauties_.push_back(b) : void(buffer = b));
                if (name == HdAovTokens->depth) depth = dynamic_cast<HdUERenderBuffer*>(renderBuffer);
                if (name == HdAovTokens->cameraDepth) cameraDepth = dynamic_cast<HdUERenderBuffer*>(renderBuffer);
                // Houdini's viewport draws its selection highlight from primId/instanceId. Rendering them swaps every
                // material twice per view (hundreds of ms on large scenes), so the viewport skips them while the user
                // tumbles, scrubs or plays and renders them once the view settles; unreal:viewportIdAovs = 0 skips them
                // always (no highlight). husk renders what its render vars ask for.
                const bool viewportIds = s.setting<bool>("viewportIdAovs", true) && !s.interactive();
                const bool skipped = row && row->kind == HdUEAovKind::Id && selfHost().continuous && !viewportIds;
                // Buffer rows render together in one HDUE_AOV_BUFFERS pass; path traced, albedo and normal are the
                // Path Tracer's own buffers instead.
                if (auto* target = dynamic_cast<HdUERenderBuffer*>(renderBuffer); row && target && !skipped) {
                    if (row->kind == HdUEAovKind::Buffer && !(pathTraced && row->pathTraced))
                        bufferVars.push_back({target, row});
                    else
                        aovs.emplace_back(target, pathTraced && row->pathTraced ? row->pathTraced : row->aov);
                }
                // "No prim" everywhere, so Houdini never reads stale IDs: a buffer the last settled view rendered holds
                // that view's converged IDs until cleared.
                if (skipped)
                    if (auto* target = dynamic_cast<HdUERenderBuffer*>(renderBuffer)) {
                        if (std::any_of(aovs_.begin(), aovs_.end(), [&](const auto& a) { return a.first == target; }))
                            target->invalidate();
                        clear(*target);
                    }
            }
            if (!bufferVars.empty()) aovs.emplace_back(bufferVars.front().target, HDUE_AOV_BUFFERS);
            // Cryptomatte: kCryptomatteSamples primId passes, each shifted by a sub-pixel offset of a 4 x 4 grid, as
            // MRQ's Object ID pass accumulates its spatial samples; their ids' share of each pixel is the coverage.
            if (!crypto.empty() && crypto.front().target->GetWidth()) {
                const auto* first = crypto.front().target;
                if (!cryptoIds_ || cryptoIds_->GetWidth() != first->GetWidth() ||
                    cryptoIds_->GetHeight() != first->GetHeight()) {
                    cryptoIds_ = std::make_unique<HdUERenderBuffer>(SdfPath("/__hdUE/cryptomatteIds"));
                    cryptoIds_->Allocate(GfVec3i(int(first->GetWidth()), int(first->GetHeight()), 1), HdFormatInt32,
                                         false);
                }
                aovs.insert(aovs.end(), kCryptomatteSamples, {cryptoIds_.get(), HDUE_AOV_PRIM_ID});
            }
            if (aovs != aovs_ || crypto != cryptoVars_ || bufferVars != bufferVars_) {
                if (crypto.empty()) s.locked([&] { s.cryptomatte.clear(); });  // no layer: no metadata
                cryptoVars_ = crypto;
                bufferVars_ = bufferVars;
                aovs_ = aovs;
                aovSlot_ = 0;
                aovInFlight_ = false;
                if (velocityPriming_) applyMotion(s, 0);  // back from the frame before
                velocityPriming_ = velocityPrimed_ = false;
                aovsDone_ = aovs_.empty();
            }
            if (!buffer && !aovs_.empty() && aovs_.front().first->GetWidth()) {
                const auto* first = aovs_.front().first;
                if (!internalColor_ || internalColor_->GetWidth() != first->GetWidth() ||
                    internalColor_->GetHeight() != first->GetHeight()) {
                    internalColor_ = std::make_unique<HdUERenderBuffer>(SdfPath("/__hdUE/beauty"));
                    internalColor_->Allocate(GfVec3i(int(first->GetWidth()), int(first->GetHeight()), 1),
                                             HdFormatFloat32Vec4, false);
                }
                buffer = internalColor_.get();
            }
            if (!buffer &&
                std::any_of(bound.begin(), bound.end(), [](const HdRenderBuffer* b) { return b && b->GetWidth(); })) {
                // Allocated outputs, none of them renderable: fail the frame instead of leaving husk waiting.
                std::string names;
                for (const auto& aov : pass->aovs) names += " " + aov.aovName.GetString();
                if (s.error.empty())
                    TF_RUNTIME_ERROR("hdUE renders none of the requested render vars:%s", names.c_str());
                s.setError("hdUE renders none of the requested render vars:" + names);
                converged_ = true;
                aovsDone_ = true;
                return;
            }
            if (!buffer || !buffer->GetWidth() || !buffer->GetHeight()) {
                // Houdini's viewport: a bound buffer Hydra has not created yet, or released after this Execute was
                // posted (Houdini recreates them), leaves this pass nothing to draw into; the next Execute has the
                // new ones. Failing the session for it was the references test's intermittent "missing buffer". A
                // released buffer is deallocated (Finalize) before its deletion, which is queued behind this Execute
                // (DestroyBprim): alive, of size 0, without an allocation error. husk keeps its buffers for the
                // render, so there a missing one fails the frame instead of waiting.
                if (selfHost().continuous &&
                    (buffer ? buffer->allocationError().empty()
                            : std::any_of(pass->buffers.begin(), pass->buffers.end(),
                                          [](const HdRenderBuffer* b) { return !HdUERenderBuffer::alive(b); })))
                    return;
                std::string bindings;
                for (const auto& aov : pass->aovs)
                    bindings += " " + aov.aovName.GetString() + ":" + aov.renderBufferId.GetString();
                throw std::runtime_error("hdUE requires an allocated float32 RGBA color AOV; bindings:" + bindings +
                                         (buffer ? " allocation: " + buffer->allocationError() : " (missing buffer)"));
            }
            bool changed = s.locked([&] { return s.submittedRevision != s.revision; });
            // A new size keeps the session and its scene (leaving a camera in Houdini changes the size); recreating
            // it re-sent every mesh, material and texture.
            if (s.session && (s.width != buffer->GetWidth() || s.height != buffer->GetHeight())) {
                const auto resized =
                    s.backend->api().resize_session(s.session, buffer->GetWidth(), buffer->GetHeight());
                trace("hdUE resize %ux%u -> %ux%u: result %d\n", s.width, s.height, buffer->GetWidth(),
                      buffer->GetHeight(), int(resized));
                if (resized != HDUE_OK) goto recreate;
                s.width = buffer->GetWidth();
                s.height = buffer->GetHeight();
                s.lastFrame = {};
                lastFrame_ = 0;
                settingsVersion_ = ~uint64_t(0);  // render the new size from scratch
            }
        recreate:
            if (!s.session || s.width != buffer->GetWidth() || s.height != buffer->GetHeight()) {
                trace("hdUE create session %ux%u (had session %d)\n", buffer->GetWidth(), buffer->GetHeight(),
                      int(s.session != 0));
                if (s.session) s.backend->require(s.backend->api().destroy_session(s.session), "destroy_session");
                HdueSessionDesc desc{};
                desc.struct_size = sizeof(desc);
                desc.width = buffer->GetWidth();
                desc.height = buffer->GetHeight();
                s.backend->require(s.backend->api().create_session(&desc, &s.session), "create_session");
                // Under the lock: Hydra's Sync threads insert into these maps meanwhile.
                s.locked([&] {
                    s.width = desc.width;
                    s.height = desc.height;
                    s.firstBatch = true;
                    s.geometryRevisions.clear();
                    s.surfaceStatus = {sizeof(HdueSurfaceStatus)};
                    for (const auto& [id, data] : s.meshes) s.dirtyMeshes.insert(id);
                    for (const auto& [id, data] : s.materials) s.dirtyMaterials.insert(id);
                    for (const auto& [id, data] : s.lights) s.dirtyLights.insert(id);
                });
                depthEnabled_ = false;
#if defined(HDUE_HOUDINI)
                gpuOptions_ = {};
#endif
                changed = true;
            }
            if ((depth || cameraDepth) && !depthEnabled_) {
                s.backend->require(s.backend->api().set_depth_enabled(s.session, 1), "enable_depth");
                depthEnabled_ = true;
                changed = true;
            }
            if (changed) submit(s);
            {
                HdueAssetSceneStatus assets{};
                assets.struct_size = sizeof(assets);
                s.backend->require(s.backend->api().get_asset_scene_status(s.session, &assets), "asset_scene_status");
                const bool lightsChanged = assets.lights != s.submittedNativeLights;
                s.nativeAssets = assets;
                if (assets.loading) {
                    s.locked([&] { s.error.clear(); });  // diagnostics read it under the lock
                    s.assetRequestPending = true;
                    converged_ = false;
                    return;
                }
                // Houdini's viewport renders without a failed native asset (the backend does the same for interactive
                // hosts); husk fails the frame rather than deliver a picture missing it.
                if (assets.failed && selfHost().continuous)
                    HdUEWarnOnce(std::string("hdUE renders without a failed native asset: ") + assets.message);
                else if (assets.failed) {
                    s.setError(assets.message);
                    s.assetRequestPending = true;
                    converged_ = true;
                    return;
                }
                if (lightsChanged) {
                    s.locked([&] { ++s.revision; });
                    submit(s);
                    changed = true;
                }
            }
            if (s.assetRequestPending) {
                changed = true;
                s.assetRequestPending = false;
            }
            const auto view = pass->view;
            const auto projection = pass->projection;
            const GfVec4f lens = pass->camera ? pass->lens : GfVec4f(0.f, 0.f, 0.f, 1.f);
            // Sub-frame times are spread over the camera shutter; the camera moves with its own samples.
            std::optional<HdUEMotionSamples> cameraMotion;
            if (pass->camera) {
                std::lock_guard cameraLock(s.cameraMutex);
                if (const auto it = s.cameraMotion.find(pass->cameraId.GetString()); it != s.cameraMotion.end())
                    cameraMotion = it->second;
            }
            const auto subframeTime = [&](int k) {
                return float(pass->shutterOpen + (k + .5) / subframes_ * (pass->shutterClose - pass->shutterOpen));
            };
            const auto cameraAt = [&](float t) {
                return cameraMotion ? view * cameraMotion->at(0) * cameraMotion->at(t).GetInverse() : view;
            };
            const auto viewAt = [&](float t) { return subframes_ < 2 ? view : cameraAt(t); };
            // A request for the camera at view: the beauty's, its motion-blur sub-frames' and the AOVs'.
            const auto build = [&](const GfMatrix4d& view) {
                HdueRenderRequest request{};
                request.struct_size = sizeof(request);
                request.generation = std::max(s.generation, s.aovGeneration) + 1;
                request.mode = s.setting<std::string>("renderMode", HdUESettingDefaults::renderMode) == "pathtraced"
                                   ? HDUE_PATH_TRACED
                                   : HDUE_REALTIME;
                request.samples_per_pixel = uint32_t(s.samplesPerPixel());
                // At most 65536, the backend's limit on samples: each warm-up frame is a full render.
                const int warmup = s.setting<int>("warmupFrames", HdUESettingDefaults::warmupFrames);
                if (warmup > 65536) HdUEWarnOnce("hdUE clamps warmupFrames " + std::to_string(warmup) + " to 65536");
                request.warmup_frames = uint32_t(std::clamp(warmup, 1, 65536));
                request.lumen_enabled = s.setting<bool>("lumenEnabled", HdUESettingDefaults::lumenEnabled);
                request.time_seconds = s.setting<double>("timeSeconds", 0);
                const auto camera = view.GetInverse();
                const auto eye = s.convert(camera.ExtractTranslation());
                // Directions only, normalized: a camera under a scaled (e.g. 0.01) or sheared transform gave a
                // target and up so short or skewed that the backend rejected the camera as degenerate.
                const auto forward = s.convert(camera.TransformDir(GfVec3d(0, 0, -1)), true).GetNormalized();
                auto up = s.convert(camera.TransformDir(GfVec3d(0, 1, 0)), true);
                up = (up - forward * GfDot(up, forward)).GetNormalized();
                const auto target = eye + forward * 100;  // 1 m ahead
                for (int c = 0; c < 3; ++c) {
                    request.eye[c] = eye[c];
                    request.target[c] = target[c];
                    request.up[c] = up[c];
                }
                // The backend takes the projection from projection_scale; the field of view only feeds its range
                // check and texture streaming, so a narrow crop or tile is not rejected as under 1 degree.
                request.horizontal_fov_degrees =
                    std::clamp(float(2 * std::atan(1.0 / projection[0][0]) * 180 / 3.14159265358979323846), 1.f, 170.f);
                if (HdUETraceScene())
                    TF_STATUS("hdUE camera %s eye=(%g,%g,%g) target=(%g,%g,%g) fov=%g size=%ux%u units=%g axis=%s",
                              pass->camera ? pass->cameraId.GetText() : "none", eye[0], eye[1], eye[2], target[0],
                              target[1], target[2], request.horizontal_fov_degrees, s.width, s.height,
                              s.setting<double>("metersPerUnit", .01),
                              s.setting<std::string>("upAxis", HdUESettingDefaults::upAxis).c_str());
                const double cmPerUnit = s.setting<double>("metersPerUnit", 0.01) * 100;
                request.near_clip_cm = pass->camera ? float(pass->nearClip * cmPerUnit) : 0.1f;
                if (pass->camera && std::isfinite(pass->farClip) && pass->farClip > pass->nearClip)
                    request.far_clip_cm = float(pass->farClip * cmPerUnit);
                // Hydra's projection already holds the conformed window and aperture offsets (GfFrustum layout).
                if (projection[3][3] == 1) {
                    request.orthographic = 1;
                    request.projection_scale[0] = projection[0][0] / cmPerUnit;
                    request.projection_scale[1] = projection[1][1] / cmPerUnit;
                    request.projection_offset[0] = projection[3][0];
                    request.projection_offset[1] = projection[3][1];
                    request.near_clip_cm = float((projection[3][2] + 1) / projection[2][2] * cmPerUnit);
                    request.far_clip_cm = float((projection[3][2] - 1) / projection[2][2] * cmPerUnit);
                    request.horizontal_fov_degrees = 90;
                } else {
                    request.projection_scale[0] = projection[0][0];
                    request.projection_scale[1] = projection[1][1];
                    request.projection_offset[0] = -projection[2][0];
                    request.projection_offset[1] = -projection[2][1];
                }
                for (int i = 0; i < 5; ++i) request.lens_distortion[i] = pass->distortion[i];
                request.lens_principal_point[0] = pass->distortion[5];
                request.lens_principal_point[1] = pass->distortion[6];
                // Through a scene camera Houdini's viewport sizes the image from the render settings prim (its Image
                // Resolution option), a preview of the final image at its resolution; navigating its own camera, it
                // sizes it to the viewport, which takes UE's display-based screen percentage (ViewFraction).
                if (pass->camera && !TfStringContains(pass->cameraId.GetString(), "__HoudiniFreeCamera__"))
                    request.flags |= HDUE_REQUEST_FULL_RESOLUTION;
                // UsdRenderSettings disableDepthOfField renders every camera in focus.
                if (lens[0] > 0 && lens[1] > 0 && !s.setting<bool>("disableDepthOfField", false)) {
                    request.fstop = lens[0];
                    request.focus_distance_cm = float(lens[1] * cmPerUnit);
                    request.focal_length_cm =
                        float(lens[2] * cmPerUnit);  // world units, as Hydra and Karma read USD lens attributes
                }
                return request;
            };
            const uint64_t settingsVersion = s.requestSettingsRevision;
            // Consume a completed image before changing its generation. Otherwise
            // continuous camera input can discard every image before presentation.
            HdueFrameInfo frame{};
            frame.struct_size = sizeof(frame);
            const auto result = s.backend->api().poll_frame(s.session, &frame);
            // The newest finished frame always shows, as in UE's own viewport: one for a previous camera, setting or
            // scene stays up until the current request's frames arrive, so the viewport never blanks or stalls. Only
            // frames of the current request count as converged.
            if (result == HDUE_OK && frame.generation <= s.generation && frame.frame_id != lastFrame_) {
                if (frame.generation != s.generation) frame.converged = 0;
                const auto copyStart = Clock::now();
                std::vector<float> pixels = buffer->takeSpare(size_t(frame.required_bytes / sizeof(float)));
                const auto copy =
                    s.backend->api().copy_frame(s.session, frame.frame_id, pixels.data(), frame.required_bytes);
                copyMs = ms(copyStart, Clock::now());
                traced = frame;
                std::vector<float> depthPixels;
                HdueResult depthCopy = HDUE_OK;
                if (copy == HDUE_OK && (depth || cameraDepth)) {
                    depthPixels = (depth ? depth : cameraDepth)->takeSpare(size_t(frame.width) * frame.height);
                    depthCopy = s.backend->api().copy_depth(s.session, frame.frame_id, depthPixels.data(),
                                                            depthPixels.size() * sizeof(float));
                }
                if (copy == HDUE_STALE_FRAME || depthCopy == HDUE_STALE_FRAME) {
                    // The Render Thread may publish another completed frame
                    // between poll and copy. Retry on the next Execute without
                    // blocking or publishing bytes from the wrong frame.
                    ++s.staleFrameRetries;
                } else {
                    s.backend->require(copy, "copy_frame");
                    if (depth || cameraDepth) {
                        s.backend->require(depthCopy, "copy_depth");
                        // cameraDepth is linear; so is depth for Houdini (UsdRenderers.json depthstyle linear), else
                        // clip-space [0,1].
                        std::vector<float> clip;
#if !defined(HDUE_HOUDINI)
                        if (depth) clip.resize(depthPixels.size());
#endif
                        WorkParallelForN(depthPixels.size(), [&](size_t begin, size_t end) {
                            for (size_t i = begin; i < end; ++i) {
                                float& value = depthPixels[i];
                                if (!clip.empty()) clip[i] = HdUEProjectDepth(value, projection_, centimetersPerUnit_);
                                value = value > 0 && std::isfinite(value) ? float(value / centimetersPerUnit_)
                                                                          : std::numeric_limits<float>::max();
                            }
                        });
                        auto& depthValues = clip.empty() ? depthPixels : clip;
                        if (cameraDepth) {
                            if (depth && &depthValues == &depthPixels)
                                cameraDepth->publish(frame, depthPixels, 1);
                            else
                                cameraDepth->publish(frame, std::move(depthPixels), 1);
                        }
                        if (depth) depth->publish(frame, std::move(depthValues), 1);
                    }
                    if (subframes_ > 1 && frame.converged) {
                        // One converged sub-frame: add it and publish the running average.
                        if (accum_.size() != pixels.size()) accum_.assign(pixels.size(), 0.f);
                        const float weight = 1.f / float(++subframe_);
                        WorkParallelForN(pixels.size(), [&](size_t begin, size_t end) {
                            for (size_t i = begin; i < end; ++i) {
                                accum_[i] += pixels[i];
                                pixels[i] = accum_[i] * weight;
                            }
                        });
                        subframeSamples_ += frame.completed_samples;
                        frame.completed_samples = subframeSamples_;
                        frame.converged = subframe_ >= subframes_;
                        subframeDue_ = !frame.converged;
                        if (frame.converged) applyMotion(s, 0);
                    } else if (subframes_ > 1)
                        lastFrame_ = frame.frame_id;  // an unfinished sub-frame stays out of the average
                    if (frame.frame_id != lastFrame_) {
                        if (lens_[3] != 1.f && s.exposed())  // camera exposure, as Karma applies it to the beauty only
                            for (size_t i = 0; i + 3 < pixels.size(); i += 4) {
                                pixels[i] *= lens_[3];
                                pixels[i + 1] *= lens_[3];
                                pixels[i + 2] *= lens_[3];
                            }
                        const auto publishStart = Clock::now();
                        // UE renders linear Rec.709 (with the tone curve: display-linear); hosts expect the OCIO
                        // scene_linear role.
                        HdUEToSceneLinear(pixels);
                        for (auto* extra : extraBeauties_) extra->publish(frame, pixels, 4);
                        buffer->publish(frame, std::move(pixels), 4);
                        publishMs = ms(publishStart, Clock::now());
                        s.locked([&] {  // hdue_get_viewport_status reads both under the lock
                            ++s.publishedFrames;
                            s.lastFrame = frame;
                        });
                        lastFrame_ = frame.frame_id;
                    }
                }
            } else if (result != HDUE_PENDING && result != HDUE_OK)
                s.backend->require(result, "poll_frame");
            if (aovInFlight_) {
                // AOV frames have their own slot (poll_aov); the beauty above is untouched.
                HdueFrameInfo aovFrame{};
                aovFrame.struct_size = sizeof(aovFrame);
                const auto polled = s.backend->api().poll_aov(s.session, &aovFrame);
                if (polled == HDUE_OK && aovFrame.generation == s.aovGeneration && aovFrame.converged &&
                    aovSlot_ < aovs_.size()) {
                    const auto aovStart = Clock::now();
                    // The priming frame is discarded, and the buffers pass reads its buffers (copy_aov_buffer, which
                    // finds a stale frame itself): neither needs the frame's own pixels.
                    std::vector<float> pixels;
                    HdueResult copied = HDUE_OK;
                    if (!velocityPriming_ && aovs_[aovSlot_].second != HDUE_AOV_BUFFERS) {
                        pixels.resize(size_t(aovFrame.required_bytes / sizeof(float)));
                        copied = s.backend->api().copy_frame(s.session, aovFrame.frame_id, pixels.data(),
                                                             aovFrame.required_bytes);
                    }
                    aovMs = ms(aovStart, Clock::now());
                    if (copied == HDUE_STALE_FRAME)
                        ++s.staleFrameRetries;
                    else if (velocityPriming_) {  // the frame before the motion vectors: back to this frame's pose
                        s.backend->require(copied, "copy_frame");
                        applyMotion(s, 0);
                        velocityPriming_ = false;
                        velocityPrimed_ = true;
                        aovInFlight_ = false;
                    } else {
                        s.backend->require(copied, "copy_frame");
                        const uint32_t id = aovs_[aovSlot_].second;
                        bool published = true;
                        if (aovs_[aovSlot_].first == cryptoIds_.get())
                            accumulateCryptomatte(s, aovFrame, pixels);
                        else if (id == HDUE_AOV_BUFFERS)
                            published = publishBuffers(s, aovFrame);
                        else
                            publishAov(*aovs_[aovSlot_].first,
                                       (id & 0xffu) == HDUE_AOV_LIGHTING                      ? HdUEAovFormat::Beauty
                                       : id == HDUE_AOV_ALBEDO                                ? HdUEAovFormat::Color
                                       : id == HDUE_AOV_NORMAL                                ? HdUEAovFormat::Vector
                                       : id == HDUE_AOV_PRIM_ID || id == HDUE_AOV_INSTANCE_ID ? HdUEAovFormat::Int
                                                                                              : HdUEAovFormat::Float,
                                       aovFrame, std::move(pixels));
                        if (!published)
                            ++s.staleFrameRetries;
                        else {
                            aovInFlight_ = false;
                            ++aovSlot_;
                        }
                        // husk fails the frame rather than write a buffer that missed its frame, as for a failed
                        // native asset; Houdini's viewport keeps drawing.
                        if (!shortAov_.empty()) {
                            s.setError(std::exchange(shortAov_, {}));
                            converged_ = true;
                            aovsDone_ = true;
                            return;
                        }
                    }
                } else if (polled != HDUE_PENDING && polled != HDUE_OK)
                    s.backend->require(polled, "poll_aov");
            }
            converged_ = s.lastFrame.frame_id && s.lastFrame.converged;
            const bool settingsChanged = settingsVersion != settingsVersion_;
            const bool cameraChanged =
                view != view_ || projection != projection_ || lens != lens_ || pass->distortion != distortion_;
            const bool needsRequest = changed || settingsChanged || cameraChanged;
            if (HdUETracePass()) {
                std::fprintf(stderr,
                             "hdUE pass changed=%d settings=%d camera=%d converged=%d frame=%llu gen=%llu buffer=%ux%u "
                             "aovs=%zu slot=%zu inflight=%d done=%d error=%s\n",
                             changed, settingsChanged, cameraChanged, int(converged_.load()),
                             (unsigned long long)s.lastFrame.frame_id, (unsigned long long)s.generation,
                             buffer->GetWidth(), buffer->GetHeight(), aovs_.size(), aovSlot_, aovInFlight_,
                             bool(aovsDone_), s.error.c_str());
                std::fflush(stderr);
            }
            // Batch hosts (husk) coalesce camera updates until a frame arrives; Houdini's viewport requests the newest
            // camera at once and keeps showing finished frames meanwhile, so navigation runs at UE's frame rate.
            const bool deferCamera = !selfHost().continuous && needsRequest && !changed && !settingsChanged &&
                                     s.generation && !s.lastFrame.frame_id;
            if (deferCamera) {
                // Read the newest matrices on the next Execute; never queue every
                // mouse event or invalidate an in-flight camera image repeatedly.
                ++s.coalescedCameraUpdates;
                converged_ = false;
            } else if (needsRequest || subframeDue_) {
                requested = true;
                lastRequestAt_ = Clock::now();
                if (needsRequest) {
                    // unreal:postProcess:<FPostProcessSettings property>, unreal:postProcessMaterials,
                    // unreal:tonemapper, and unreal:cvar:<console variable, ':' for '.'> (USD attribute names cannot
                    // hold dots), and unreal:debugView. With the tonemapper on, the camera exposure goes in before it
                    // rather than onto display values.
                    applyMotion(s, 0);
                    // Motion blur needs a shutter, sub-frames and something moving.
                    const int samples =
                        std::max(1, s.setting<int>("motionSamples", HdUESettingDefaults::motionSamples));
                    // UsdRenderSettings disableMotionBlur (and the deprecated instantaneousShutter) close the shutter.
                    const bool shutter = pass->camera && pass->shutterClose > pass->shutterOpen &&
                                         !s.setting<bool>("disableMotionBlur", false) &&
                                         !s.setting<bool>("instantaneousShutter", false);
                    // Without a shutter nothing blurs: no scan of every mesh under the lock on each camera move.
                    const bool moving = shutter && (cameraMotion.has_value() || s.locked([&] {
                                            return std::any_of(s.meshes.begin(), s.meshes.end(),
                                                               [](const auto& entry) { return entry.second.moving(); });
                                        }));
                    subframes_ = s.setting<bool>("motionBlur", HdUESettingDefaults::motionBlur) && shutter && moving &&
                                         samples > 1
                                     ? samples
                                     : 1;
                    std::vector<std::string> names, values, materials;
                    const bool tonemapper = s.toneMapped();  // debug views are drawn for display, as in UE's viewport
                    // Movie Render Queue's Disable Tone Curve: UE's post-processing without its film curve, linear.
                    // UE forces it when OCIO does the display (MoviePipelineColorSetting.cpp), as an ACES or AgX
                    // default view does here.
                    const bool toneCurve =
                        tonemapper && !s.setting<bool>("disableToneCurve", HdUESettingDefaults::disableToneCurve) &&
                        !HdUEViewTransformsDisplay();
                    // unreal:heightFog places UE's Exponential Height Fog (volumetric fog included),
                    // unreal:heightFog:<UExponentialHeightFogComponent property> sets it, and unreal:heightFogHeight
                    // (scene units along the up axis) is where its density is FogDensity.
                    // Scene prims (UnrealExponentialHeightFog, UnrealSkyAtmosphere, UnrealVolumetricCloud) take the
                    // render settings' place: the first visible prim of each kind by path (UE draws one of each), at
                    // its world position (UE centimetres; a height fog's Z is its height).
                    std::map<std::string, std::pair<std::string, std::vector<std::pair<std::string, std::string>>>>
                        placed;  // UE name -> location, values
                    s.locked([&] {
                        for (const auto& [id, actor] : s.actors)
                            if (const char* ue = HdUEActorData::component(actor.kind);
                                ue && actor.visible && !placed.count(ue)) {
                                const auto at = s.convert(actor.localToWorld.ExtractTranslation());
                                placed[ue] = {TfStringPrintf("%.4f %.4f %.4f", at[0], at[1], at[2]), actor.values};
                            }
                    });
                    for (const auto& [ue, component] : placed) {
                        names.insert(names.end(), {ue, ue + ":RelativeLocation"});
                        values.insert(values.end(), {"True", component.first});
                        for (const auto& [name, value] : component.second) {
                            names.push_back(ue + ":" + name);
                            values.push_back(value);
                        }
                    }
                    const bool heightFog =
                        s.setting<bool>("heightFog", HdUESettingDefaults::heightFog) && !placed.count("HeightFog");
                    if (heightFog) {
                        const double heightCm =
                            s.setting<double>("heightFogHeight", HdUESettingDefaults::heightFogHeight) *
                            s.setting<double>("metersPerUnit", .01) * 100;
                        names.insert(names.end(), {"HeightFog", "HeightFog:RelativeLocation"});
                        values.insert(values.end(), {"True", "0 0 " + TfStringify(heightCm)});
                    }
                    // unreal:skyAtmosphere and unreal:volumetricCloud place UE's Sky Atmosphere and Volumetric Cloud
                    // the same way, with unreal:skyAtmosphere:<property> and unreal:volumetricCloud:<property>.
                    static constexpr struct {
                        const char* setting;
                        const char* ue;
                        bool fallback;
                    } components[] = {{"heightFog", "HeightFog", HdUESettingDefaults::heightFog},
                                      {"skyAtmosphere", "SkyAtmosphere", HdUESettingDefaults::skyAtmosphere},
                                      {"volumetricCloud", "VolumetricCloud", HdUESettingDefaults::volumetricCloud}};
                    std::map<std::string, std::string> enabled;  // setting prefix "<name>:" -> UE name
                    for (const auto& [setting, ue, fallback] : components)
                        if (s.setting<bool>(setting, fallback) && !placed.count(ue)) {
                            enabled[std::string(setting) + ":"] = ue;
                            if (std::string(ue) != "HeightFog") {  // HeightFog is above, with its height
                                names.push_back(ue);
                                values.push_back("True");
                            }
                        }
                    const auto component = [&](const std::string& key) {
                        for (const auto& [prefix, ue] : enabled)
                            if (TfStringStartsWith(key, prefix)) return ue + ":" + key.substr(prefix.size());
                        return std::string();
                    };
                    const auto settings = s.settingsSnapshot();
                    for (const auto& [key, value] : settings) {
                        if (TfStringStartsWith(key.GetString(), "postProcess:"))
                            names.push_back(key.GetString().substr(12));
                        else if (const auto name = component(key.GetString()); !name.empty())
                            names.push_back(name);
                        else if (TfStringStartsWith(key.GetString(), "cvar:"))
                            names.push_back(TfStringReplace(key.GetString().substr(5), ":", "."));
                        else if (key == TfToken("debugView"))
                            names.push_back("DebugView");
                        else
                            continue;
                        values.push_back(HdUESettingText(value));  // texture settings: an image file or a cooked path
                    }
                    // UE's MotionBlurAmount is the shutter's fraction of a frame (Movie Render Queue,
                    // MovieGraphCoreTimeStep.cpp: open for FrameTimePerOutputFrame * MotionBlurAmount, split over its
                    // temporal samples). Unless authored, it follows the USD camera's shutter (frames), 0 with the
                    // shutter closed, and is split over hdUE's sub-frames as over MRQ's temporal samples.
                    if (std::find(names.begin(), names.end(), "MotionBlurAmount") == names.end()) {
                        names.push_back("MotionBlurAmount");
                        values.push_back(TfStringify(
                            shutter ? std::min(1.0, pass->shutterClose - pass->shutterOpen) / subframes_ : 0.0));
                    }
                    if (tonemapper) {
                        // UE's own physical camera exposure (ISO, shutter, aperture) stays off unless the scene asks
                        // for it.
                        if (std::find(names.begin(), names.end(), "AutoExposureApplyPhysicalCameraExposure") ==
                            names.end()) {
                            names.push_back("AutoExposureApplyPhysicalCameraExposure");
                            values.push_back("False");
                        }
                    }
                    const auto list = settings.find(TfToken("postProcessMaterials"));
                    if (list != settings.end()) {
                        if (list->second.IsHolding<VtStringArray>())
                            for (const auto& m : list->second.UncheckedGet<VtStringArray>()) materials.push_back(m);
                        else if (list->second.IsHolding<VtTokenArray>())
                            for (const auto& m : list->second.UncheckedGet<VtTokenArray>())
                                materials.push_back(m.GetString());
                        else
                            for (const auto& m :
                                 TfStringTokenize(s.setting<std::string>("postProcessMaterials",
                                                                         HdUESettingDefaults::postProcessMaterials),
                                                  " ,;"))
                                materials.push_back(m);
                    }
                    std::vector<const char*> namePtrs, valuePtrs, materialPtrs;
                    for (size_t i = 0; i < names.size(); ++i) {
                        namePtrs.push_back(names[i].c_str());
                        valuePtrs.push_back(values[i].c_str());
                    }
                    for (const auto& m : materials) materialPtrs.push_back(m.c_str());
                    const int32_t tonemapMode = tonemapper ? (toneCurve ? 1 : 2) : 0;
                    const float exposureStops = tonemapper ? std::log2(std::max(lens[3], 1e-6f)) : 0.f;
                    // Sent only when it changed: the backend re-imports every property and recaptures the sky, which
                    // a camera move (most requests in the viewport) never changes.
                    auto sent = std::make_tuple(s.session, names, values, materials, tonemapMode, exposureStops);
                    if (sent != s.postProcessSent) {
                        const HduePostProcessDesc desc{
                            sizeof(HduePostProcessDesc),
                            namePtrs.data(),
                            valuePtrs.data(),
                            uint32_t(names.size()),
                            materialPtrs.data(),
                            uint32_t(materials.size()),
                            tonemapMode,
                            exposureStops};  // the USD camera exposure adds to AutoExposureBias
                        s.backend->require(s.backend->api().set_post_process(s.session, &desc), "set_post_process");
                        s.postProcessSent = std::move(sent);
                    }
                }
                if (needsRequest) {
                    subframe_ = 0;
                    subframeSamples_ = 0;
                    accum_.clear();
                }
                subframeDue_ = false;
                auto request = build(viewAt(subframes_ > 1 ? subframeTime(subframe_) : 0.f));
                if (subframes_ > 1) {
                    applyMotion(s, subframeTime(subframe_));
                    // The sub-frame's own time within the shutter (frames), so UE's world time advances through it.
                    request.time_seconds += subframeTime(subframe_) / s.setting<double>("houdini:fps", 24.);
                    request.samples_per_pixel =
                        std::max(1u, (request.samples_per_pixel + uint32_t(subframes_) - 1) / uint32_t(subframes_));
                    // Lumen keeps its history between sub-frames, so the realtime warmup is shared too. Offline, the
                    // backend already draws once per sub-frame that continues the history; the first keeps it all.
                    if (selfHost().continuous)
                        request.warmup_frames =
                            std::max(2u, (request.warmup_frames + uint32_t(subframes_) - 1) / uint32_t(subframes_));
                }
                const auto requestStart = std::chrono::steady_clock::now();
                const auto requested = s.backend->api().request_render(s.session, &request);
                if (const double requestMs = ms(requestStart, Clock::now()); requestMs > 50)
                    trace("hdUE slow request_render: %.1f ms (result %d)\n", requestMs, int(requested));
                if (requested == HDUE_PENDING) {
                    trace("hdUE request pending (UE not ready)\n");
                    if (!needsRequest) {
                        subframeDue_ = true;
                        converged_ = false;
                        s.locked([&] { s.error.clear(); });  // diagnostics read it under the lock
                        return;
                    }  // retry the sub-frame
                    s.assetRequestPending = true;
                    converged_ = false;
                    s.lastFrame = {};
                    buffer->invalidate();
                    for (auto* extra : extraBeauties_) extra->invalidate();
                    for (auto* d : {depth, cameraDepth})
                        if (d) d->invalidate();
                    s.locked([&] { s.error.clear(); });  // diagnostics read it under the lock
                    return;
                }
                s.backend->require(requested, "request_render");
                s.generation = request.generation;
                s.requestCpuMsTotal +=
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - requestStart).count();
                converged_ = false;
                if (needsRequest) {
                    view_ = view;
                    projection_ = projection;
                    lens_ = lens;
                    distortion_ = pass->distortion;
                    settingsVersion_ = settingsVersion;
                    s.submittedRequestSettingsRevision = settingsVersion;
                    centimetersPerUnit_ = s.setting<double>("metersPerUnit", .01) * 100.;
                    s.lastFrame = {};
                    buffer->invalidate();
                    for (auto* extra : extraBeauties_) extra->invalidate();
                    for (auto* d : {depth, cameraDepth})
                        if (d) d->invalidate();
                    beautyRequest_ = build(view);  // AOVs render the unblurred pose at the current time
                    aovSlot_ = 0;
                    aovInFlight_ = false;
                    velocityPriming_ = velocityPrimed_ = false;
                    aovsDone_ = aovs_.empty();
                    for (const auto& [aovBuffer, id] : aovs_) aovBuffer->invalidate();
                    for (const auto& var : cryptoVars_) var.target->invalidate();
                    for (const auto& var : bufferVars_) var.target->invalidate();
                }
            }
            // In Houdini's UI the AOV passes (Solaris' primId/instanceId swap every material, ~300 ms each) wait until
            // the camera has been still for 1 s, so navigation never pays for them.
            const bool still =
                !selfHost().continuous || Clock::now() - lastRequestAt_ > std::chrono::milliseconds(1000);
            // While Houdini tumbles, scrubs or plays, the beauty alone counts: the AOVs render once it is back to
            // normal (a houdini:interactive change is a new request, which restarts them).
            if (!needsRequest && converged_ && !aovInFlight_ && s.interactive()) aovsDone_ = true;
            if (!needsRequest && converged_ && !aovsDone_ && !aovInFlight_ && still) {
                if (aovSlot_ >= aovs_.size())
                    aovsDone_ = true;
                else {
                    // Same camera and time as the beauty; GBuffer channels converge after a couple of draws.
                    auto request = beautyRequest_;
                    request.generation = std::max(s.generation, s.aovGeneration) + 1;
                    request.aov = aovs_[aovSlot_].second;
                    // A lighting component renders as the beauty. Path-traced albedo and normal come from the Path
                    // Tracer's own buffers of the converged beauty (ABI 11); everything else is a raster pass.
                    if ((request.aov & 0xffu) != HDUE_AOV_LIGHTING) {
                        if (request.mode != HDUE_PATH_TRACED ||
                            (request.aov != HDUE_AOV_ALBEDO && request.aov != HDUE_AOV_NORMAL))
                            request.mode = HDUE_REALTIME;
                        request.lumen_enabled = 0;
                        request.warmup_frames = 2;
                    }
                    if (request.aov == HDUE_AOV_BUFFERS) {
                        std::vector<const char*> names;
                        for (const auto& var : bufferVars_)
                            if (std::find(names.begin(), names.end(), var.row->buffer) == names.end())
                                names.push_back(var.row->buffer);
                        s.backend->require(
                            s.backend->api().set_aov_buffers(s.session, names.data(), uint32_t(names.size())),
                            "set_buffers");
                        // Motion vectors as Movie Render Queue renders them: UE's velocity buffer holds the motion
                        // since the frame before, so that frame renders first (a camera cut, not published), then
                        // this one continues from it with one draw.
                        if (std::find_if(bufferVars_.begin(), bufferVars_.end(), [](const auto& var) {
                                return std::string_view(var.row->buffer) == "Velocity";
                            }) != bufferVars_.end()) {
                            request.warmup_frames = 1;
                            if (!velocityPrimed_) {
                                auto prime = build(cameraAt(-1.f));
                                prime.generation = request.generation;
                                prime.aov = request.aov;
                                prime.mode = request.mode;
                                prime.lumen_enabled = request.lumen_enabled;
                                prime.warmup_frames = 1;
                                prime.time_seconds -= 1. / s.setting<double>("houdini:fps", 24.);
                                request = prime;
                                applyMotion(s, -1.f);
                                velocityPriming_ = true;
                            }
                        }
                    }
                    if (aovs_[aovSlot_].first == cryptoIds_.get()) {
                        // The sample's cell centre in a 4 x 4 grid over the pixel; NDC spans 2 per image size.
                        static_assert(kCryptomatteSamples == 16);
                        const size_t sample = cryptoSample();
                        request.projection_offset[0] += ((sample % 4 + .5) / 4 - .5) * 2 / s.width;
                        request.projection_offset[1] += ((sample / 4 + .5) / 4 - .5) * 2 / s.height;
                    }
                    const auto requested = s.backend->api().request_render(s.session, &request);
                    if (requested != HDUE_PENDING) {
                        s.backend->require(requested, "request_render");
                        s.aovGeneration = request.generation;
                        aovInFlight_ = true;
                    }
                }
            }
#if defined(HDUE_HOUDINI)
            const auto gpuStart = Clock::now();
            syncGpuFrames(s, *buffer, depth);
            if (const double gpuMs = ms(gpuStart, Clock::now()); gpuMs > 50)
                trace("hdUE slow GPU frame sync: %.1f ms\n", gpuMs);
#endif
            {
                std::lock_guard lock(s.mutex);
                s.error.clear();
            }
            const double total = ms(start, Clock::now());
            if (timing && (traced.frame_id || requested || aovMs > 0 || total > 5)) {
                trace(
                    "hdUE timing: execute %.1f ms | request %d | frame %llu %ux%u converged %u (UE request->frame %.1f "
                    "ms, readback %.1f ms) "
                    "copy %.1f ms publish %.1f ms | aov slot %zu/%zu copy+publish %.1f ms\n",
                    total, int(requested), (unsigned long long)traced.frame_id, traced.width, traced.height,
                    traced.converged, traced.request_to_frame_ms, traced.readback_ms, copyMs, publishMs, aovSlot_,
                    aovs_.size(), aovMs);
                std::fflush(stderr);
            }
        } catch (const std::exception& error) {
            if (HdUETracePass()) {
                std::fprintf(stderr, "hdUE pass error: %s\n", error.what());
                std::fflush(stderr);
            }
            std::lock_guard lock(state_->mutex);
            state_->error = error.what();
            converged_ = false;
        }
    }
};
}  // namespace

// The hdUE setting a host's key stands for: unreal:<name>, and the standard names hosts send: Hydra's enableSceneLights
// (usdview's "Enable Scene Lights"), stageMetersPerUnit (husk, Houdini) and stageUpAxis (the hdUE host in Houdini's
// viewport). namespaced: the key was unreal:<name>, which the bare <name> never overrides (Houdini sends its own
// renderMode: batch, interactive).
static TfToken HdUECanonicalKey(const TfToken& key, bool& namespaced) {
    const auto& name = key.GetString();
    constexpr std::string_view prefix = "unreal:";
    namespaced = name.size() > prefix.size() && name.starts_with(prefix);
    if (namespaced) return TfToken(name.substr(prefix.size()));
    if (key == HdRenderSettingsTokens->enableSceneLights) return TfToken("sceneLightsEnabled");
    if (key == TfToken("stageMetersPerUnit")) return TfToken("metersPerUnit");
    if (key == TfToken("stageUpAxis")) return TfToken("upAxis");
    return key;
}
// UsdRenderSettings renderingColorSpace: UE renders in linear Rec.709 (its working colour space is a project setting
// baked into the cooked shaders; UE's USD importer ignores the attribute), so any other space is warned once.
void HdUEWarnRenderingColorSpace(const VtValue& value) {
    const auto space = value.IsHolding<TfToken>()       ? value.UncheckedGet<TfToken>().GetString()
                       : value.IsHolding<std::string>() ? value.UncheckedGet<std::string>()
                                                        : std::string();
    const auto lower = TfStringToLower(space);
    static std::once_flag warned;
    if (!space.empty() && lower != "lin_rec709_scene" && lower != "lin_rec709" && lower != "linear rec.709 (srgb)" &&
        !(lower == "scene_linear" && HdUESceneLinearIsRec709()))
        std::call_once(warned, [&] {
            TF_WARN("hdUE: renderingColorSpace %s is not supported; hdUE renders in linear Rec.709", space.c_str());
        });
}
// The request's time from Houdini's frame and frame rate (houdini:frame, houdini:fps), which Houdini's viewport sets
// as it plays and husk passes when it creates the delegate.
void HdUETimeFromFrame(HdUEState& state) {
    const double frame = state.setting<double>("houdini:frame", 1.);
    const double fps = state.setting<double>("houdini:fps", 24.);
    if (std::isfinite(frame) && std::isfinite(fps) && fps > 0)
        state.settings[TfToken("timeSeconds")] = VtValue(frame / fps);
}
HdUERenderDelegate::HdUERenderDelegate(const HdRenderSettingsMap& settings)
    : HdRenderDelegate(settings),
      state_(std::make_shared<HdUEState>()),
      registry_(std::make_shared<HdResourceRegistry>()) {
    ++HdUEDelegateCount;
    if (processName() == L"husk.exe") static HdUEBatchWarnings warnings;
    // Before the backend DLL loads: UE changes the working directory while it loads and starts.
    const auto hostDirectory = std::filesystem::current_path();
    state_->settings = settings;
    // As SetRenderSetting does: aliases, then unreal:<name> over both.
    for (const bool namespacedPass : {false, true})
        for (const auto& [key, value] : settings) {
            if (HdUETraceSettings() && !namespacedPass)
                std::fprintf(stderr, "hdUE initial setting %s = %s\n", key.GetText(), TfStringify(value).c_str());
            bool namespaced = false;
            const auto canonical = HdUECanonicalKey(key, namespaced);
            if (canonical == key || namespaced != namespacedPass) continue;
            if (namespaced) state_->namespaced.insert(canonical);
            state_->settings[canonical] = value;
        }
    // husk passes its frame here, not through SetRenderSetting; without it, a host's own timeSeconds stays.
    if (settings.count(TfToken("houdini:frame"))) HdUETimeFromFrame(*state_);
    state_->wetBindings = std::make_shared<const VtDictionary>(state_->setting<VtDictionary>("surfaceEffects", {}));
    if (const auto space = settings.find(TfToken("renderingColorSpace")); space != settings.end())
        HdUEWarnRenderingColorSpace(space->second);
    const auto stageUnits = settings.find(TfToken("stageMetersPerUnit"));
    const bool hostUnits = stageUnits != settings.end() && !VtValue::Cast<double>(stageUnits->second).IsEmpty();
    // husk names its USD file (usdFilename) but, unlike stageMetersPerUnit, passes no up axis: read the root layer's
    // (already open in husk). Houdini's viewport sends stageUpAxis from the hdUE host. unreal:upAxis overrides both.
    if (const auto file = settings.find(TfToken("usdFilename"));
        file != settings.end() && file->second.IsHolding<std::string>() &&
        !state_->namespaced.count(TfToken("upAxis")) && !settings.count(TfToken("stageUpAxis")))
        if (const auto path = (hostDirectory / utf8Path(file->second.UncheckedGet<std::string>())).u8string();
            const auto layer = SdfLayer::FindOrOpen(std::string(path.begin(), path.end()))) {
            VtValue axis;
            if (layer->HasField(SdfPath::AbsoluteRootPath(), TfToken("upAxis"), &axis) && axis.IsHolding<TfToken>())
                state_->settings[TfToken("upAxis")] = VtValue(axis.UncheckedGet<TfToken>().GetString());
            // husk passes no stage units either: without them a metre-scale stage reached UE at 1 cm per unit, too
            // small for Lumen's surface cache (no cards on a 5 cm room), which left only screen traces for indirect
            // light.
            if (VtValue units; !hostUnits && !state_->namespaced.count(TfToken("metersPerUnit")) &&
                               layer->HasField(SdfPath::AbsoluteRootPath(), TfToken("metersPerUnit"), &units) &&
                               !VtValue::Cast<double>(units).IsEmpty())
                state_->settings[TfToken("metersPerUnit")] = VtValue::Cast<double>(units);
            if (HdUETraceSettings())
                std::fprintf(stderr, "hdUE stage up axis of %s: %s\n", layer->GetIdentifier().c_str(),
                             TfStringify(axis).c_str());
        }
    // Scene render settings must not choose a DLL to load or a UE project to boot: a USD file could run code.
    for (const char* key : {"backendLibrary", "runtimeProject"})
        if (state_->settings.count(TfToken(key)))
            TF_WARN(
                "hdUE: render setting %s is ignored; the backend comes from HDUE_BACKEND_DLL or HDUE_RUNTIME_CONFIG",
                key);
    auto dll = TfGetenv("HDUE_BACKEND_DLL");
    if (dll.empty()) dll = runtimeConfig("backend_dll");
    if (dll.empty()) throw std::runtime_error("hdUE requires HDUE_BACKEND_DLL or HDUE_RUNTIME_CONFIG");
    state_->backend = std::make_shared<hdue::Backend>(utf8Path(dll));
    auto& host = selfHost();
    const auto rendererInfo = [state = state_] {
        state->backend->require(state->backend->api().get_renderer_info(&state->rendererInfo), "get_renderer_info");
    };
    if (host.worker.joinable()) {
        // UE runs (or boots) on hdUE's thread.
        if (const auto error = host.error(); !error.empty()) throw std::runtime_error(error);
        ++host.delegates;
        selfHosted_ = true;
        if (host.continuous)
            host.post([state = state_, rendererInfo] {
                try {
                    rendererInfo();
                } catch (const std::exception& e) {
                    state->setError(e.what());  // Houdini's UI did not wait for the boot: shown in the viewport
                }
            });
        else
            host.run(rendererInfo);
    } else {
        HdueStatus status{};
        status.struct_size = sizeof(status);
        ueRun([&] { state_->backend->require(state_->backend->api().get_status(&status), "get_status"); });
        if (status.state == HDUE_STATE_COLD) {
            // This process owns UE. Houdini's UI does not wait for the boot: Execute's work queues behind it, and
            // the viewport shows Hydra's progress until frames arrive.
            host.directory = hostDirectory;
            const bool wait = !houdiniUi();
            startSelfHost(dll, runtimeConfig("runtime_project"), wait);
            std::error_code ignored;
            std::filesystem::current_path(host.directory, ignored);
            ++host.delegates;
            selfHosted_ = true;
            if (host.continuous)
                host.post([state = state_, rendererInfo] {
                    try {
                        rendererInfo();
                    } catch (const std::exception& e) {
                        state->setError(e.what());  // Houdini's UI did not wait for the boot: shown in the viewport
                    }
                });
            else
                host.run(rendererInfo);
        } else {
            if (status.state == HDUE_STATE_STOPPED) throw HdUEStopped("UE has shut down in this process");
            // A host (usdview, or a test) started UE and ticks it.
            if (status.state != HDUE_STATE_READY || !status.world_ready || !status.rhi_ready)
                throw std::runtime_error(
                    "hdUE requires a ready runtime; launch usdview with scripts/Launch-Usdview.ps1");
            ueRun(rendererInfo);
        }
    }
#if defined(HDUE_HOUDINI)
    // Houdini's viewport delegate registers for the hdUE host (diagnostics.cpp). With background scene updates Houdini
    // creates it on a worker thread, so the creating thread no longer identifies it: houdini:viewport does
    // (SetRenderSetting).
    HdUERegisterViewport(state_, this);
#endif
    for (const auto& desc : GetRenderSettingDescriptors()) {
        if (!state_->settings.count(desc.key)) state_->settings[desc.key] = desc.defaultValue;
        HdRenderDelegate::SetRenderSetting(desc.key, state_->settings[desc.key]);
    }
#if !defined(HDUE_HOUDINI)
    // Batch hosts of the standalone build have no prepared-material resolution (the Houdini build's husk resolves them,
    // usdview's host applies them).
    if (selfHosted_ && !host.continuous)
        for (const char* library : {"materialxLibrary", "substrateLibrary"})
            if (!state_->setting<std::string>(library, "").empty())
                batchWarning(std::string("unreal:") + library +
                             " is set, but this host renders MaterialX and Substrate Builder materials with their "
                             "Preview Surface fallback: cooked libraries apply in Houdini, husk and usdview.");
#endif
}
HdUERenderDelegate::~HdUERenderDelegate() {
#if defined(HDUE_HOUDINI)
    HdUEUnregisterViewport(this);
    if (const auto frames = state_->locked([&] { return state_->gpuFrames; }))
        frames->release(!selfHost().backend);  // GL objects, on Houdini's GL thread; UE gone: the last one
#endif
    auto& host = selfHost();
    if (!selfHosted_) {
        try {
            ueRun([&] {
                std::lock_guard lock(state_->mutex);
                if (state_->session) {
                    state_->backend->api().destroy_session(state_->session);
                    state_->session = 0;
                }
            });
        } catch (const std::exception& e) {
            TF_RUNTIME_ERROR("hdUE: %s", e.what());
        }
        return;
    }
    if (selfHosted_ && state_->paused) --host.paused;
    --host.delegates;
    // UE stays for the next delegate (one UE lifetime per process; husk --restart-delegate, Houdini's next viewport)
    // and ends at process exit or hdue_shutdown_ue. A paused (deactivated) delegate can outlive that shutdown: its
    // session ended with UE.
    if (!host.worker.joinable()) return;
    host.run([&] {
        std::lock_guard lock(state_->mutex);
        if (state_->session) {
            state_->backend->api().destroy_session(state_->session);
            state_->session = 0;
        }
    });
    // husk may write its images after releasing the delegate.
    std::error_code ignored;
    std::filesystem::current_path(host.directory, ignored);
}
const TfTokenVector& HdUERenderDelegate::GetSupportedRprimTypes() const {
#if defined(HDUE_HOUDINI)
    static TfTokenVector t{HdPrimTypeTokens->mesh, HdPrimTypeTokens->points, HdPrimTypeTokens->basisCurves,
                           HdPrimTypeTokens->volume};
#else
    static TfTokenVector t{HdPrimTypeTokens->mesh, HdPrimTypeTokens->points, HdPrimTypeTokens->basisCurves};
#endif
    return t;
}
const TfTokenVector& HdUERenderDelegate::GetSupportedSprimTypes() const {
    static TfTokenVector t{HdPrimTypeTokens->camera,
                           HdPrimTypeTokens->material,
                           HdPrimTypeTokens->extComputation,
                           HdPrimTypeTokens->distantLight,
                           HdPrimTypeTokens->sphereLight,
                           HdPrimTypeTokens->rectLight,
                           HdPrimTypeTokens->domeLight,
                           HdPrimTypeTokens->diskLight,
                           HdPrimTypeTokens->cylinderLight,
                           HdPrimTypeTokens->meshLight,
                           HdPrimTypeTokens->pluginLight,
                           TfToken("portalLight"),
                           HdPrimTypeTokens->light,
                           TfToken("unrealLocalFogVolume"),
                           TfToken("unrealPostProcessVolume"),
                           TfToken("unrealExponentialHeightFog"),
                           TfToken("unrealSkyAtmosphere"),
                           TfToken("unrealVolumetricCloud"),
                           TfToken("unrealDecal")};
    return t;
}
const TfTokenVector& HdUERenderDelegate::GetSupportedBprimTypes() const {
#if defined(HDUE_HOUDINI)
    static TfTokenVector t{HdPrimTypeTokens->renderBuffer, TfToken("openvdbAsset"), TfToken("houdiniFieldAsset")};
#else
    static TfTokenVector t{HdPrimTypeTokens->renderBuffer};
#endif
    return t;
}
HdRenderPassSharedPtr HdUERenderDelegate::CreateRenderPass(HdRenderIndex* index, const HdRprimCollection& collection) {
    return std::make_shared<Pass>(index, collection, state_);
}
HdInstancer* HdUERenderDelegate::CreateInstancer(HdSceneDelegate* delegate, const SdfPath& id) {
    return HdUECreateInstancer(delegate, id);
}
void HdUERenderDelegate::DestroyInstancer(HdInstancer* p) { delete p; }
HdRprim* HdUERenderDelegate::CreateRprim(const TfToken& type, const SdfPath& id) {
    if (type == HdPrimTypeTokens->points) return HdUECreatePoints(id);
    if (type == HdPrimTypeTokens->basisCurves) return HdUECreateCurves(id);
#if defined(HDUE_HOUDINI)
    if (type == HdPrimTypeTokens->volume) return HdUECreateVolume(id);
#endif
    return type == HdPrimTypeTokens->mesh ? HdUECreateMesh(id) : nullptr;
}
void HdUERenderDelegate::DestroyRprim(HdRprim* p) { delete p; }
HdSprim* HdUERenderDelegate::CreateSprim(const TfToken& type, const SdfPath& id) {
    if (type == HdPrimTypeTokens->camera) return HdUECreateCamera(id);
    if (type == HdPrimTypeTokens->material) return HdUECreateMaterial(id);
    if (type == HdPrimTypeTokens->extComputation)
        return new HdExtComputation(id);  // evaluated by the rprims reading it
    if (type == HdPrimTypeTokens->distantLight) return HdUECreateLight(id, HDUE_DISTANT_LIGHT);
    if (type == HdPrimTypeTokens->sphereLight) return HdUECreateLight(id, HDUE_SPHERE_LIGHT);
    if (type == HdPrimTypeTokens->rectLight) return HdUECreateLight(id, HDUE_RECT_LIGHT);
    if (type == HdPrimTypeTokens->domeLight) return HdUECreateLight(id, HDUE_DOME_LIGHT);
    if (type == HdPrimTypeTokens->diskLight) return HdUECreateLight(id, HDUE_DISK_LIGHT);
    if (type == HdPrimTypeTokens->cylinderLight) return HdUECreateLight(id, HDUE_CYLINDER_LIGHT);
    if (type == HdPrimTypeTokens->meshLight || type == HdPrimTypeTokens->pluginLight || type == TfToken("portalLight"))
        return HdUECreateUnsupportedLight(id, type);
    if (type == HdPrimTypeTokens->light)  // what UsdImaging makes of a GeometryLight or PortalLight
        return HdUECreateUnsupportedLight(id, type);
    if (type == TfToken("unrealLocalFogVolume")) return HdUECreateActor(id, HdUEActorData::Kind::LocalFog);
    if (type == TfToken("unrealPostProcessVolume")) return HdUECreateActor(id, HdUEActorData::Kind::PostProcess);
    if (type == TfToken("unrealExponentialHeightFog")) return HdUECreateActor(id, HdUEActorData::Kind::HeightFog);
    if (type == TfToken("unrealDecal")) return HdUECreateActor(id, HdUEActorData::Kind::Decal);
    if (type == TfToken("unrealSkyAtmosphere")) return HdUECreateActor(id, HdUEActorData::Kind::SkyAtmosphere);
    if (type == TfToken("unrealVolumetricCloud")) return HdUECreateActor(id, HdUEActorData::Kind::VolumetricCloud);
    return nullptr;
}
HdSprim* HdUERenderDelegate::CreateFallbackSprim(const TfToken& type) {
    return CreateSprim(type, SdfPath::EmptyPath());
}
void HdUERenderDelegate::DestroySprim(HdSprim* p) { delete p; }
HdBprim* HdUERenderDelegate::CreateBprim(const TfToken& type, const SdfPath& id) {
#if defined(HDUE_HOUDINI)
    if (type == TfToken("openvdbAsset") || type == TfToken("houdiniFieldAsset")) return HdUECreateField(id);
#endif
    return type == HdPrimTypeTokens->renderBuffer ? new HdUERenderBuffer(id) : nullptr;
}
HdBprim* HdUERenderDelegate::CreateFallbackBprim(const TfToken& type) {
    return CreateBprim(type, SdfPath::EmptyPath());
}
void HdUERenderDelegate::DestroyBprim(HdBprim* p) {
    // Render buffers die on the UE thread, after any Execute that is using them (PassSnapshot).
    if (dynamic_cast<HdUERenderBuffer*>(p) && selfHost().worker.joinable()) {
        selfHost().post([p] { delete p; });
        return;
    }
    delete p;
}
void HdUERenderDelegate::CommitResources(HdChangeTracker*) {}
void HdUERenderDelegate::SetDrivers(const HdDriverVector& drivers) {
    for (const auto* driver : drivers) {
        std::string kind = driver->driver.GetTypeName();
        if (driver->driver.IsHolding<Hgi*>())
            if (auto* hgi = driver->driver.UncheckedGet<Hgi*>()) kind += " " + hgi->GetAPIName().GetString();
        trace("hdUE driver %s: %s\n", driver->name.GetText(), kind.c_str());
#if defined(HDUE_HOUDINI)
        // Houdini's viewport composites UE's frames from shared GPU textures (gpu_frames.h) while it draws a
        // delegate's OpenGL texture. Since 22.0.439 it composites in Vulkan ("internal rework of viewport
        // framebuffers to do frame compositing in Vulkan", SideFX's changelog) and no longer draws that texture: it
        // still asks for it on every redraw, then shows the last image it took from the CPU buffers, so the picture
        // stood still while the camera moved and the Path Tracer refined (recorded: 22.0.368 follows, 22.0.508 does
        // not, and its own Storm draws nothing there). Those builds get every frame in the CPU buffers.
        // HDUE_GPU_FRAMES=0 or 1 overrides the choice.
        int major = 0, minor = 0, build = 0;
        const bool drawsGlTextures = !HdUERunningHoudini(major, minor, build) ||
                                     std::make_tuple(major, minor, build) < std::make_tuple(22, 0, 439);
        if (driver->driver.IsHolding<Hgi*>())
            if (auto* hgi = driver->driver.UncheckedGet<Hgi*>(); hgi && hgi->GetAPIName() == HgiTokens->OpenGL &&
                                                                 selfHost().continuous &&
                                                                 TfGetenvBool("HDUE_GPU_FRAMES", drawsGlTextures))
                state_->locked([&] {
                    if (!state_->gpuFrames) state_->gpuFrames = std::make_shared<HdUEGpuFrames>(hgi, state_->backend);
                });
#endif
    }
}
bool HdUERenderDelegate::Pause() { return setPaused(true); }
bool HdUERenderDelegate::Resume() { return setPaused(false); }
// Stopping is pausing: UE keeps its scene, and Restart renders on from it (usdview's stop button).
bool HdUERenderDelegate::IsStopped() const { return state_->paused; }
bool HdUERenderDelegate::Stop(bool) { return setPaused(true); }
bool HdUERenderDelegate::Restart() { return setPaused(false); }
bool HdUERenderDelegate::setPaused(bool paused) {
    trace("hdUE %s (was %s)\n", paused ? "pause" : "resume", state_->paused ? "paused" : "running");
    if (state_->paused.exchange(paused) == paused) return true;
    auto& host = selfHost();
    if (selfHosted_) host.paused += paused ? 1 : -1;
    host.queueReady.notify_one();  // the UE thread re-evaluates whether to tick
    return true;
}
HdAovDescriptor HdUERenderDelegate::GetDefaultAovDescriptor(const TfToken& name) const {
    // Half float: UE renders in it, and Houdini's viewport uploads the CPU colour buffer on every redraw (a 2.5 MP
    // float32 image cost its UI thread ~100 ms per frame).
    // Viewports drop AOVs without a descriptor, so the beauty's other names need one too.
    if (HdUEBeauty(name) == HdAovTokens->color) return HdAovDescriptor(HdFormatFloat16Vec4, false, VtValue(GfVec4f(0)));
    const auto* row = HdUEFindAov(name.GetString());
    if (row && row->format == HdUEAovFormat::Int) return HdAovDescriptor(HdFormatInt32, false, VtValue(-1));
    if (HdUECryptomatteLayer(name.GetString()).first >= 0)  // ids are float32 bit patterns: never half
        return HdAovDescriptor(HdFormatFloat32Vec4, false, VtValue(GfVec4f(0)));
    if (row && row->format == HdUEAovFormat::Beauty)
        return HdAovDescriptor(HdFormatFloat32Vec4, false, VtValue(GfVec4f(0)));
    if (row)
        return row->format == HdUEAovFormat::Float ? HdAovDescriptor(HdFormatFloat32, false, VtValue(0.f))
                                                   : HdAovDescriptor(HdFormatFloat32Vec3, false, VtValue(GfVec3f(0)));
#if defined(HDUE_HOUDINI)
    if (name == HdAovTokens->depth)
        return HdAovDescriptor(HdFormatFloat32, false, VtValue(std::numeric_limits<float>::max()));
#else
    if (name == HdAovTokens->depth) return HdAovDescriptor(HdFormatFloat32, false, VtValue(1.f));
#endif
    if (name == HdAovTokens->cameraDepth)
        return HdAovDescriptor(HdFormatFloat32, false, VtValue(std::numeric_limits<float>::max()));
    return HdAovDescriptor();
}
// UsdRenderSettings materialBindingPurposes (husk passes it; Hydra resolves one purpose, then allPurpose), else full
// as a final-quality renderer, as Karma (Hydra's default is preview).
TfToken HdUERenderDelegate::GetMaterialBindingPurpose() const {
    const auto purposes = state_->setting<VtTokenArray>("materialBindingPurposes", {});
    return purposes.empty() ? HdTokens->full : purposes[0];
}
// Every scalar setting hdUE reads, with the default its readers use (hosts such as usdview build their UI from these).
// Prefixed families (postProcess:*, heightFog:*, skyAtmosphere:*, volumetricCloud:*, cvar:*) and dictionaries set by
// the Houdini host are not listed.
HdRenderSettingDescriptorList HdUERenderDelegate::GetRenderSettingDescriptors() const {
    return {
        {"Render mode", TfToken("renderMode"), VtValue(std::string(HdUESettingDefaults::renderMode))},
        {"Samples per pixel", TfToken("samplesPerPixel"), VtValue(HdUESettingDefaults::samplesPerPixel)},
        {"Warmup frames", TfToken("warmupFrames"), VtValue(HdUESettingDefaults::warmupFrames)},
        {"Lumen", TfToken("lumenEnabled"), VtValue(HdUESettingDefaults::lumenEnabled)},
        {"Viewer light intensity", TfToken("viewerLightIntensity"),
         VtValue(float(HdUESettingDefaults::viewerLightIntensity))},
        {"Environment cube resolution", TfToken("domeResolution"), VtValue(HdUESettingDefaults::domeResolution)},
        {"Scene lights", TfToken("sceneLightsEnabled"), VtValue(true)},
        {"Viewer light without scene lights", TfToken("autoViewerLight"),
         VtValue(HdUESettingDefaults::autoViewerLight)},
        {"Motion blur", TfToken("motionBlur"), VtValue(HdUESettingDefaults::motionBlur)},
        {"Motion blur samples", TfToken("motionSamples"), VtValue(HdUESettingDefaults::motionSamples)},
        {"Subdivision level", TfToken("subdivisionLevel"), VtValue(HdUESettingDefaults::subdivisionLevel)},
        {"Max subdivision level", TfToken("maxSubdivisionLevel"), VtValue(HdUESettingDefaults::maxSubdivisionLevel)},
        {"Tonemapper", TfToken("tonemapper"), VtValue(HdUESettingDefaults::tonemapper)},
        {"Disable tone curve", TfToken("disableToneCurve"), VtValue(HdUESettingDefaults::disableToneCurve)},
        {"Debug view", TfToken("debugView"), VtValue(std::string(HdUESettingDefaults::debugView))},
        {"Require Nanite", TfToken("requireNanite"), VtValue(HdUESettingDefaults::requireNanite)},
        {"Nanite triangle threshold", TfToken("naniteTriangleThreshold"),
         VtValue(HdUESettingDefaults::naniteTriangleThreshold)},
        {"Cull Backface", TfToken("cullBackface"), VtValue(HdUESettingDefaults::cullBackface)},
        {"Exponential height fog", TfToken("heightFog"), VtValue(HdUESettingDefaults::heightFog)},
        {"Height fog height", TfToken("heightFogHeight"), VtValue(HdUESettingDefaults::heightFogHeight)},
        {"Sky atmosphere", TfToken("skyAtmosphere"), VtValue(HdUESettingDefaults::skyAtmosphere)},
        {"Volumetric cloud", TfToken("volumetricCloud"), VtValue(HdUESettingDefaults::volumetricCloud)}};
}
namespace {
// Ids whose entry differs between two id-keyed setting dictionaries (an unset setting is an empty one) and that name
// a synced prim: only those need uploading again.
template <class Prims>
void dirtyChangedEntries(const VtDictionary& before, const VtDictionary& after, const Prims& prims,
                         std::set<std::string>& dirty) {
    const auto changed = [&](const VtDictionary& from, const VtDictionary& to) {
        for (const auto& [id, entry] : from)
            if (prims.count(id) && (!to.count(id) || to.find(id)->second != entry)) dirty.insert(id);
    };
    changed(before, after);
    changed(after, before);
}
}  // namespace
void HdUERenderDelegate::SetRenderSetting(const TfToken& key, const VtValue& value) {
    SetRenderSetting(key, value, false);
}
void HdUERenderDelegate::SetRenderSetting(const TfToken& key, const VtValue& value, bool fromNamespace) {
    if (HdUETraceSettings()) {
        std::fprintf(stderr, "hdUE setting %s = %s\n", key.GetText(), TfStringify(value).c_str());
        std::fflush(stderr);
    }
    bool namespaced = false;
    if (const auto canonical = HdUECanonicalKey(key, namespaced); canonical != key) {
        if (namespaced) {
            std::lock_guard lock(state_->settingsMutex);
            state_->namespaced.insert(canonical);
        }
        SetRenderSetting(canonical, value, namespaced);
        return;
    }
    if (!fromNamespace) {
        std::lock_guard lock(state_->settingsMutex);
        if (state_->namespaced.count(key)) return;
    }
#if defined(HDUE_HOUDINI)
    if (key == TfToken("houdini:viewport") && value.IsHolding<bool>() && value.UncheckedGet<bool>())
        HdUERegisterViewport(state_, this);
#endif
    if (key == TfToken("houdini:render_pause")) {
        setPaused(value.IsHolding<bool>() ? value.UncheckedGet<bool>()
                                          : value.IsHolding<int>() && value.UncheckedGet<int>());
        return;
    }
    // Houdini repeats settings on redraws: an unchanged value returns without the state lock (held while an upload is
    // prepared). The state lock is taken first, as everywhere else (setting() takes settingsMutex inside it). Houdini
    // sends an empty value for a setting no longer authored (a parameter back at its default, a blocked attribute):
    // that removes it, so its default applies again (UE's own for postProcess:*, the variable's for cvar:*).
    const auto unchanged = [&] {
        const auto old = state_->settings.find(key);
        return old == state_->settings.end() ? value.IsEmpty() : old->second == value;
    };
    {
        std::lock_guard settingsLock(state_->settingsMutex);
        if (unchanged()) return;
    }
    std::lock_guard lock(state_->mutex);
    std::lock_guard settingsLock(state_->settingsMutex);
    if (unchanged()) return;
    HdRenderDelegate::SetRenderSetting(key, value);
    trace("hdUE setting changed: %s\n", key.GetText());
    // Settings that re-upload prims compare against their effective previous value (unset = the default), so the first
    // value a host sends does not re-upload a scene it already matches.
    const auto previousDictionary = state_->setting<VtDictionary>(key.GetText(), {});
    const double previousUnits = state_->setting<double>("metersPerUnit", 0.01);
    const std::string previousAxis = state_->setting<std::string>("upAxis", HdUESettingDefaults::upAxis);
    const bool previousNanite = state_->setting<bool>("requireNanite", HdUESettingDefaults::requireNanite);
    const int64_t previousThreshold =
        state_->setting<int64_t>("naniteTriangleThreshold", HdUESettingDefaults::naniteTriangleThreshold);
    const bool previousCull = state_->setting<bool>("cullBackface", HdUESettingDefaults::cullBackface);
    const bool previousInteractive = state_->interactive();
    if (value.IsEmpty())
        state_->settings.erase(key);
    else
        state_->settings[key] = value;
    // Into or out of tumbling/scrubbing/playing: capped samples and skipped AOVs (or the full image) need a new
    // request.
    if (state_->interactive() != previousInteractive) ++state_->requestSettingsRevision;
    const auto currentDictionary =
        value.IsHolding<VtDictionary>() ? value.UncheckedGet<VtDictionary>() : VtDictionary();
    if (key == TfToken("nativeMaterialParameters") || key == TfToken("nativeMaterialAssets")) {
        dirtyChangedEntries(previousDictionary, currentDictionary, state_->materials, state_->dirtyMaterials);
        // The prims whose displayColor material the host names keep one of their own (displayColorMaterial): a prim
        // entering or leaving the mapping syncs its material again.
        std::set<std::string> own;
        for (const char* name : {"nativeMaterialAssets", "nativeMaterialParameters"})
            for (const auto& [id, entry] : state_->setting<VtDictionary>(name, {}))
                if (TfStringEndsWith(id, ".displayColor")) own.insert(id);
        std::vector<std::string> switched;
        std::set_symmetric_difference(own.begin(), own.end(), state_->ownDisplayColors->begin(),
                                      state_->ownDisplayColors->end(), std::back_inserter(switched));
        for (const auto& id : switched)
            state_->pendingDirty[SdfPath(id.substr(0, id.size() - std::strlen(".displayColor")))] |=
                HdChangeTracker::DirtyMaterialId;
        state_->ownDisplayColors = std::make_shared<const std::set<std::string>>(std::move(own));
        // Volumes bound to a changed entry take their new material or parameters.
        for (const auto& [id, volume] : state_->volumes) {
            const auto entry = [&](const VtDictionary& d) {
                const auto it = d.find(volume.material);
                return it == d.end() ? VtValue() : it->second;
            };
            if (entry(previousDictionary) != entry(currentDictionary))
                (key == TfToken("nativeMaterialAssets") ? state_->dirtyVolumes : state_->volumeParameters).insert(id);
        }
        // Decals take their bound material's prepared asset and parameters again (an upsert is cheap).
        for (const auto& [id, actor] : state_->actors)
            for (const auto& [name, value] : actor.values)
                if (name == "BoundMaterial") {
                    const auto entry = [&](const VtDictionary& d) {
                        const auto it = d.find(value);
                        return it == d.end() ? VtValue() : it->second;
                    };
                    if (entry(previousDictionary) != entry(currentDictionary)) state_->dirtyActors.insert(id);
                }
        ++state_->revision;
    }
    if (key == TfToken("nativeMeshAssets")) {
        std::set<std::string> changed;
        dirtyChangedEntries(previousDictionary, currentDictionary, state_->meshes, changed);
        for (const auto& id : changed) {
            state_->dirtyMeshes.insert(id);
            const auto& mesh = state_->meshes.at(id);
            // A released mesh mapped to (or from) a cooked asset uploads in full: update_meshes carries no asset.
            if (mesh.released) state_->fullUploads.insert(id);
            // Whether its sheared instances bake (HdUEStoreShearCompanion) is decided at Sync.
            if (mesh.instanced || mesh.released) state_->repull.insert(mesh.sourceId);
        }
        ++state_->revision;
    }
    if (key == TfToken("opTextures")) {  // re-pack what reads a host image
        for (const auto& [id, material] : state_->materials)
            if (std::any_of(material.textures.begin(), material.textures.end(),
                            [](const auto& t) { return HdUEHostTexture(t.file); }))
                state_->dirtyMaterials.insert(id);
        for (const auto& [id, light] : state_->lights)
            if (HdUEHostTexture(light.texture)) state_->dirtyLights.insert(id);
        ++state_->revision;
    }
    if (key == TfToken("renderingColorSpace")) HdUEWarnRenderingColorSpace(value);
    if (key == TfToken("surfaceEffects")) {
        auto bindings = std::make_shared<const VtDictionary>(state_->setting<VtDictionary>("surfaceEffects", {}));
        // Wet meshes upload editable (HDUE_MESH_EDITABLE): one that becomes wet, or stops being wet, uploads again.
        for (const auto& [id, mesh] : state_->meshes)
            if ((state_->wetBindings && !HdUEWetSettings(*state_->wetBindings, mesh).empty()) !=
                !HdUEWetSettings(*bindings, mesh).empty())
                state_->dirtyMeshes.insert(id);
        state_->wetBindings = std::move(bindings);
    }
    if (key == TfToken("surfaceEffects") || key == TfToken("wetMaskPreview") || key == TfToken("wetValidationError")) {
        ++state_->revision;
        if (key == TfToken("surfaceEffects")) state_->pendingAllDirty |= HdChangeTracker::DirtyPrimvar;
    }
    // "heightFog" covers heightFog, heightFogHeight and heightFog:*.
    if (key == TfToken("renderMode") || key == TfToken("samplesPerPixel") || key == TfToken("warmupFrames") ||
        key == TfToken("lumenEnabled") || key == TfToken("timeSeconds") || key == TfToken("motionBlur") ||
        key == TfToken("motionSamples") || key == TfToken("framesPerSecond") || key == TfToken("disableMotionBlur") ||
        key == TfToken("instantaneousShutter") || key == TfToken("disableDepthOfField") ||
        key == TfToken("tonemapper") || key == TfToken("disableToneCurve") || key == TfToken("postProcessMaterials") ||
        key == TfToken("debugView") || key == TfToken("viewportIdAovs") ||
        TfStringStartsWith(key.GetString(), "heightFog") || TfStringStartsWith(key.GetString(), "skyAtmosphere") ||
        TfStringStartsWith(key.GetString(), "volumetricCloud") || TfStringStartsWith(key.GetString(), "postProcess:") ||
        TfStringStartsWith(key.GetString(), "cvar:"))
        ++state_->requestSettingsRevision;
    if (key == TfToken("houdini:frame") || key == TfToken("houdini:fps")) {
        HdUETimeFromFrame(*state_);
        ++state_->requestSettingsRevision;
    }
    if (key == TfToken("subdivisionLevel") || key == TfToken("maxSubdivisionLevel")) {
        state_->pendingAllDirty |= HdChangeTracker::DirtyTopology;
        ++state_->revision;
    }
    if (key == TfToken("autoViewerLight") || key == TfToken("viewerLightIntensity")) {
        for (const auto& [id, light] : state_->lights)
            if (light.viewer) state_->dirtyLights.insert(id);
        ++state_->revision;
    }
    if (key == TfToken("sceneLightsEnabled") || key == TfToken("domeResolution")) {
        for (const auto& [id, light] : state_->lights)
            if (!light.viewer) state_->dirtyLights.insert(id);
        ++state_->revision;
    }
    const bool sceneSpaceChanged =
        (key == TfToken("metersPerUnit") && state_->setting<double>("metersPerUnit", 0.01) != previousUnits) ||
        (key == TfToken("upAxis") &&
         state_->setting<std::string>("upAxis", HdUESettingDefaults::upAxis) != previousAxis) ||
        (key == TfToken("requireNanite") &&
         state_->setting<bool>("requireNanite", HdUESettingDefaults::requireNanite) != previousNanite) ||
        (key == TfToken("naniteTriangleThreshold") &&
         state_->setting<int64_t>("naniteTriangleThreshold", HdUESettingDefaults::naniteTriangleThreshold) !=
             previousThreshold);
    if (key == TfToken("cullBackface") &&
        state_->setting<bool>("cullBackface", HdUESettingDefaults::cullBackface) != previousCull) {
        for (const auto& [id, v] : state_->meshes) state_->dirtyMeshes.insert(id);
        ++state_->revision;
    }
    if (sceneSpaceChanged) {
        for (const auto& [id, v] : state_->materials) state_->dirtyMaterials.insert(id);
        for (const auto& [id, mesh] : state_->meshes) {
            state_->dirtyMeshes.insert(id);
            // UE holds a released mesh's vertices in the old units and axes: its arrays come back from Hydra.
            if (mesh.released) {
                state_->fullUploads.insert(id);
                state_->repull.insert(mesh.sourceId);
            }
        }
        for (const auto& [id, v] : state_->lights) state_->dirtyLights.insert(id);
        for (const auto& [id, v] : state_->volumes) state_->dirtyVolumes.insert(id);
        for (const auto& [id, v] : state_->actors) state_->dirtyActors.insert(id);
        ++state_->revision;
    }
}
namespace {
// Scene loading progress under the viewport's progress bar: texture files prepared, virtual textures built or read
// from hdUE's cache, background mesh builds, each with a time left from its rate since it started. The backend counts
// from any thread, so this reads while UE's thread is busy uploading.
std::string loadProgress(HdUEState& state) {
    HdueLoadStatus load{sizeof(load)};
    if (!state.backend || state.backend->api().get_load_status(&load) != HDUE_OK) return {};
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard lock(state.etaMutex);
    const auto line = [&](HdUEState::LoadEta& eta, uint32_t done, uint32_t total, const std::string& what) {
        if (done >= total) {
            eta.active = false;
            return std::string();
        }
        if (!eta.active) eta = {now, done, true};
        std::string text = "\n" + what + ": " + std::to_string(done) + "/" + std::to_string(total);
        const double seconds = std::chrono::duration<double>(now - eta.start).count();
        if (done > eta.done && seconds > 2) {
            const double rest = (total - done) * seconds / (done - eta.done);
            text += rest < 90 ? ", about " + std::to_string(int(rest) + 1) + " s left"
                              : ", about " + std::to_string(int(rest / 60) + 1) + " min left";
        }
        return text;
    };
    std::string textures = "Textures";
    if (load.virtual_built + load.virtual_cached)
        textures += " (virtual: " + std::to_string(load.virtual_built) + " built, " +
                    std::to_string(load.virtual_cached) + " from cache)";
    return line(state.textureEta, load.textures_done, load.textures_total, textures) +
           line(state.meshEta, load.mesh_builds_done, load.mesh_builds_launched, "Mesh builds");
}
}  // namespace
VtDictionary HdUERenderDelegate::GetRenderStats() const {
    auto& host = selfHost();
    if (host.continuous && host.worker.joinable()) {
        // Answer from the last refresh and queue the next: a synchronous call waited out whole UE ticks (seconds while
        // loading) on Houdini's UI thread.
        // At most ten refreshes a second: Houdini asks on every redraw, and each refresh walks the scene under the
        // state lock that Sync threads wait on.
        const auto now = std::chrono::steady_clock::now().time_since_epoch();
        if (now - std::chrono::steady_clock::duration(state_->statsRefreshed) >= std::chrono::milliseconds(100) &&
            !state_->statsPending.exchange(true)) {
            state_->statsRefreshed = now.count();
            host.post([state = state_] {
                VtDictionary fresh;
                try {
                    fresh = renderStats(*state);
                } catch (const std::exception& e) {
                    fresh["error"] = VtValue(std::string(e.what()));
                } catch (...) {
                    fresh["error"] = VtValue(std::string("unknown error"));
                }
                std::lock_guard lock(state->statsMutex);
                state->stats = std::move(fresh);
                state->statsPending = false;
            });
        }
        VtDictionary stats;
        {
            std::lock_guard lock(state_->statsMutex);
            stats = state_->stats;
        }
        auto error = host.error();
        if (const auto it = stats.find("error");
            error.empty() && it != stats.end() && it->second.IsHolding<std::string>())
            error = it->second.UncheckedGet<std::string>();
        const auto stage = state_->currentStage();
        stats["rendererStage"] = VtValue(!error.empty() ? error : stage);
        // The last refresh's progress is stale while UE starts or uploads. Houdini's viewport shows rendererStage
        // above the annotation, so the annotation does not repeat the stage or the error (they showed twice).
        const bool staged = !error.empty() || stage != "Rendering";
        if (staged) stats["renderProgressAnnotation"] = VtValue(std::string());
        if (error.empty())
            if (const auto load = loadProgress(*state_); !load.empty())
                if (const auto it = stats.find("renderProgressAnnotation");
                    it != stats.end() && it->second.IsHolding<std::string>()) {
                    const auto& shown = it->second.UncheckedGet<std::string>();
                    stats["renderProgressAnnotation"] =
                        VtValue(shown.empty() ? load.substr(load[0] == '\n') : shown + load);
                }
        return stats;
    }
    VtDictionary stats;
    try {
        ueRun([&] { stats = renderStats(*state_); });
    } catch (const std::exception& e) {
        stats["error"] = VtValue(std::string(e.what()));
    }
    return stats;
}
VtDictionary HdUERenderDelegate::renderStats(HdUEState& state) {
    std::lock_guard lock(state.mutex);
    HdueResidencyStatus residency{};
    residency.struct_size = sizeof(residency);
    const auto& api = state.backend->api();
    if (state.session) {
        api.get_surface_status(state.session, &state.surfaceStatus);
        api.get_residency_status(state.session, &residency);
    }
    VtDictionary nativeAssetIds;
    int triangles = 0;
    for (const auto& [id, mesh] : state.meshes) {
        triangles += int(mesh.released ? mesh.releasedTriangles : mesh.indices.size() / 3);
        if (!mesh.sceneAsset.empty()) nativeAssetIds[mesh.scenePath] = VtValue(id);
    }
    int translucentMaterials = 0;
    const auto nativeMaterials = state.setting<VtDictionary>("nativeMaterialAssets", {});
    for (const auto& [id, material] : state.materials)
        if (material.opacity < 1.f && asset(nativeMaterials, id).empty()) ++translucentMaterials;
    // Meshes share a displayColor material per look (displayColorMaterial): the meshes drawn translucent, and each
    // look's material with the meshes on it, for hosts and tests that check a prim's material.
    // Counted again only when the scene changed (revision): Houdini asks for the stats ten times a second.
    if (state.materialStatsRevision != state.revision) {
        state.materialStatsRevision = state.revision;
        state.translucentMeshes = 0;
        state.displayColorMaterials.clear();
        for (const auto& [id, mesh] : state.meshes) {
            const auto material = state.materials.find(mesh.material);
            if (material == state.materials.end()) continue;
            if (material->second.opacity < 1.f && asset(nativeMaterials, mesh.material).empty())
                ++state.translucentMeshes;
            if (TfStringEndsWith(mesh.material, ".displayColor")) {
                auto& count = state.displayColorMaterials[mesh.material];
                count = VtValue((count.IsHolding<int>() ? count.UncheckedGet<int>() : 0) + 1);
            }
        }
    }
    int sceneLights = int(state.nativeAssets.lights);
    HdueLightingStatus lighting{};
    lighting.struct_size = sizeof(lighting);
    if (state.session) state.backend->require(api.get_lighting_status(state.session, &lighting), "lighting_status");
    if (state.setting<bool>("sceneLightsEnabled", true))
        for (const auto& [id, light] : state.lights)
            if (!light.viewer && active(light)) ++sceneLights;
    const auto error = residency.phase == HDUE_RESIDENCY_FAILED ? std::string(residency.message) : state.error;
    // husk prints only the exit code: say why.
    if (!error.empty() && !selfHost().continuous && error != state.printedError)
        std::fprintf(stderr, "hdUE error: %s\n", error.c_str());
    state.printedError = error;  // once per message: husk asks for its stats many times a frame
    // Houdini shows these under the viewport's progress bar and in its render stats; husk -V5 prints the second.
    const auto spp = state.samplesPerPixel();
    const auto samples = state.completedSamples();
    std::string progress =
        !error.empty() ? "Error: " + error
        : state.setting<std::string>("renderMode", HdUESettingDefaults::renderMode) == "pathtraced"
            ? "Path Tracer: " + std::to_string(std::min(int(samples), spp)) + "/" + std::to_string(spp) + " samples"
        : state.lastFrame.converged ? "Realtime: converged"
                                    : "Realtime: warming up";
    if (residency.phase == HDUE_RESIDENCY_PREPARING)
        progress += "\nVirtual textures: " + std::to_string(residency.resident_pages) + "/" +
                    std::to_string(residency.required_pages) + " pages";
    if (state.nativeAssets.loading) progress += "\nLoading " + std::to_string(state.nativeAssets.loading) + " assets";
    if (!selfHost().continuous) progress += loadProgress(state);  // Houdini's UI adds it in GetRenderStats
    char frameTimes[96];
    std::snprintf(frameTimes, sizeof(frameTimes), "\nLast frame: %.0f ms, readback %.0f ms",
                  state.lastFrame.request_to_frame_ms, state.lastFrame.readback_ms);
    const auto statsText = "Meshes: " + std::to_string(state.meshes.size()) + " (" + std::to_string(triangles) +
                           " triangles)\nMaterials: " + std::to_string(state.materials.size()) +
                           "\nLights: " + std::to_string(sceneLights) +
                           "\nNative actors: " + std::to_string(state.nativeAssets.actors) + frameTimes;
    std::vector<std::string> warnings;
    {
        std::lock_guard lock(state.warningsMutex);
        warnings = state.warnings;
    }
    // Houdini's viewport shows Tf warnings only in its console: its stats overlay lists what this session skipped.
    // husk prints them on stderr already, and -V5 prints this annotation every frame.
    std::string skipped;
    if (selfHost().continuous && !warnings.empty()) {
        constexpr size_t shown = 5;
        skipped = "\nWarnings: " + std::to_string(warnings.size());
        for (size_t i = 0; i < std::min(shown, warnings.size()); ++i)
            skipped += "\n  " + (TfStringStartsWith(warnings[i], "hdUE: ") ? warnings[i].substr(6) : warnings[i]);
        if (warnings.size() > shown)
            skipped += "\n  and " + std::to_string(warnings.size() - shown) + " more (in Houdini's console)";
    }
    VtDictionary stats{
        {"renderProgressAnnotation", VtValue(progress)},
        {"renderStatsAnnotation", VtValue(statsText + skipped)},
        // One per line: hosts serialise stats to JSON (husk's verbose callback, usdview's tests), which a VtArray is
        // not.
        {"warnings", VtValue(TfStringJoin(warnings, "\n"))},
        {"error", VtValue(error)},
        {"generation", VtValue(state.generation)},
        // husk exits with this code (farm managers judge frames by it); Houdini's UI keeps rendering after an error.
        {"huskErrorStatus", VtValue(int(!error.empty() && !selfHost().continuous))},
        {"wetBindings", VtValue(int(state.surfaceStatus.binding_count))},
        {"wetUploadPending", VtValue(bool(state.surfaceStatus.upload_pending))},
        {"wetMaskUploads", VtValue(state.surfaceStatus.mask_uploads)},
        {"wetMaskBytes", VtValue(state.surfaceStatus.mask_bytes)},
        {"wetGeometryUploads", VtValue(state.surfaceStatus.geometry_uploads)},
        {"wetUpdates", VtValue(state.surfaceStatus.updates)},
        {"vtResidencyPhase", VtValue(int(residency.phase))},
        {"vtResidencyGeneration", VtValue(residency.generation)},
        {"vtRequiredPages", VtValue(residency.required_pages)},
        {"vtResidentPages", VtValue(residency.resident_pages)},
        {"vtLockedTiles", VtValue(residency.locked_tiles)},
        {"vtRequiredMappings", VtValue(residency.required_mappings)},
        {"vtReadyMappings", VtValue(residency.ready_mappings)},
        {"vtTextures", VtValue(int(residency.textures))},
        {"vtPreparationFrames", VtValue(int(residency.preparation_frames))},
        {"vtPreparationMs", VtValue(residency.preparation_ms)},
        {"materialGraphBlocked", VtValue(!state.setting<bool>("materialGraphValid", true))},
        {"translucentMaterials", VtValue(translucentMaterials)},
        {"translucentMeshes", VtValue(state.translucentMeshes)},
        {"displayColorMaterials", VtValue(state.displayColorMaterials)},
        {"megaLightsProject", VtValue(bool(lighting.mega_lights_project))},
        {"megaLightsAllowed", VtValue(bool(lighting.mega_lights_allowed))},
        {"megaLightsActive", VtValue(bool(lighting.mega_lights_active))},
        {"domeLights", VtValue(int(lighting.dome_count))},
        {"environmentPending", VtValue(bool(lighting.environment_pending))},
        {"environmentCubeResolution", VtValue(int(lighting.cube_resolution))},
        {"environmentMaxRadiance", VtValue(lighting.environment_max_radiance)},
        {"nativeAssetInstances", VtValue(int(state.nativeAssets.instances))},
        {"nativeAssetIds", VtValue(nativeAssetIds)},
        {"nativeAssetLoading", VtValue(int(state.nativeAssets.loading))},
        {"nativeAssetFailed", VtValue(int(state.nativeAssets.failed))},
        {"nativeActors", VtValue(int(state.nativeAssets.actors))},
        {"nativeMeshes", VtValue(int(state.nativeAssets.meshes))},
        {"nativeLights", VtValue(int(state.nativeAssets.lights))},
        {"sessionHandle", VtValue(uint64_t(state.session))},
        {"submittedMeshes", VtValue(state.submittedMeshes)},
        {"submittedMaterials", VtValue(state.submittedMaterials)},
        {"gpuLocalMemoryBytes", VtValue(state.gpuLocalMemoryBytes)},
        {"gpuMemoryAvailable", VtValue(state.gpuMemoryAvailable)},
        {"materialParameterUpdates", VtValue(state.materialParameterUpdates)},
        {"substrateEnabled", VtValue(bool(state.rendererInfo.substrate_enabled))},
        {"adaptiveGBuffer", VtValue(bool(state.rendererInfo.adaptive_gbuffer))},
        {"substrateClosureBudget", VtValue(int(state.rendererInfo.project_closures_per_pixel))},
        {"substrateBytesPerPixel", VtValue(int(state.rendererInfo.bytes_per_pixel))},
        {"pick", VtValue(state.pickResult)},
        {"publishedFrames", VtValue(state.publishedFrames)},
        {"sceneSubmissions", VtValue(state.sceneSubmissions)},
        {"staleFrameRetries", VtValue(state.staleFrameRetries)},
        {"coalescedCameraUpdates", VtValue(state.coalescedCameraUpdates)},
        {"requestCpuMsTotal", VtValue(state.requestCpuMsTotal)},
        {"meshes", VtValue(int(state.meshes.size()))},
        {"materials", VtValue(int(state.materials.size()))},
        {"lights", VtValue(int(state.lights.size()))},
        {"sceneLights", VtValue(sceneLights)},
        {"viewerLights", VtValue(state.viewerLights)},
        {"autoLightActive", VtValue(state.autoLightActive)},
        {"triangles", VtValue(triangles)},
        {"frameId", VtValue(state.lastFrame.frame_id)},
        {"completedSamples", VtValue(int(samples))},
        {"percentDone",
         VtValue(state.lastFrame.converged ? 100.f
                 : state.setting<std::string>("renderMode", HdUESettingDefaults::renderMode) == "pathtraced"
                     ? std::min(99.f, 100.f * float(samples) / float(spp))
                     : 0.f)},
        {"totalClockTime", VtValue(state.lastFrame.request_to_frame_ms / 1000.)},
        {"peakMemory", VtValue(int64_t(hdue::peak_memory_bytes()))},
        {"requestToFrameMs", VtValue(state.lastFrame.request_to_frame_ms)},
        {"readbackMs", VtValue(state.lastFrame.readback_ms)}};
    // The Cryptomatte layers' name, hash, conversion and manifest: husk writes them into images (UsdRenderers.json).
    for (const auto& [key, value] : state.cryptomatte) stats[key] = value;
    return stats;
}
bool HdUERenderDelegate::InvokeCommand(const TfToken& command, const HdCommandArgs& args) {
    if (command == TfToken("unreal:sampleMemory")) {
        const auto memory = hdue::gpu_memory_bytes();
        std::lock_guard lock(state_->mutex);
        state_->gpuMemoryAvailable = memory.has_value();
        state_->gpuLocalMemoryBytes = memory.value_or(0);
        return true;
    }
    if (command != TfToken("unreal:pickRay")) return false;
    std::unique_lock lock(state_->mutex);
    auto& result = state_->pickResult;
    result = {{"hit", VtValue(false)}, {"path", VtValue(std::string())}, {"error", VtValue(std::string())}};
    const auto argument = [&](const char* key) {
        const auto it = args.find(key);
        return it == args.end() ? VtValue() : it->second;
    };
    const auto originValue = argument("origin"), directionValue = argument("direction");
    const auto minValue = argument("minimum"), maxValue = argument("maximum");
    if (!originValue.IsHolding<GfVec3d>() || !directionValue.IsHolding<GfVec3d>() || !minValue.IsHolding<double>() ||
        !maxValue.IsHolding<double>())
        return false;
    const auto origin = originValue.UncheckedGet<GfVec3d>();
    auto direction = directionValue.UncheckedGet<GfVec3d>();
    double minimum = minValue.UncheckedGet<double>(), maximum = maxValue.UncheckedGet<double>();
    for (int i = 0; i < 3; ++i)
        if (!std::isfinite(origin[i]) || !std::isfinite(direction[i])) return false;
    if (!std::isfinite(minimum) || !std::isfinite(maximum) || minimum < 0 || maximum < minimum ||
        direction.GetLengthSq() < 1e-20)
        return false;
    direction.Normalize();
    bool nativeScene = false;
    const auto nativeMeshes = state_->setting<VtDictionary>("nativeMeshAssets", {});
    const auto nativeMaterials = state_->setting<VtDictionary>("nativeMaterialAssets", {});
    for (const auto& [id, mesh] : state_->meshes) {
        if (mesh.visible && (!asset(nativeMeshes, id).empty() || !asset(nativeMaterials, mesh.material).empty()))
            nativeScene = true;
    }
    const auto store = [&](const std::string& path, const GfVec3d& point, const GfVec3d& normal, double distance,
                           const char* geometry, bool naniteFallback = false) {
        result["hit"] = VtValue(true);
        result["path"] = VtValue(path);
        result["px"] = VtValue(point[0]);
        result["py"] = VtValue(point[1]);
        result["pz"] = VtValue(point[2]);
        result["nx"] = VtValue(normal[0]);
        result["ny"] = VtValue(normal[1]);
        result["nz"] = VtValue(normal[2]);
        result["distance"] = VtValue(distance);
        result["geometry"] = VtValue(std::string(geometry));
        result["naniteFallback"] = VtValue(naniteFallback);
    };
    if (nativeScene) {
        if (!state_->backend || !state_->session || state_->firstBatch ||
            state_->submittedRevision != state_->revision) {
            result["error"] = VtValue(std::string("Native picking requires the current scene to be submitted to UE"));
            return true;
        }
        // Native materials can change culling or deform even a generic USD
        // mesh. Validate them before returning any hit in the scene.
        std::map<std::string, HduePickMaterialInfo> materials;  // the ones not checked yet
        for (const auto& [id, mesh] : state_->meshes) {
            if (!mesh.visible) continue;
            const auto path = asset(nativeMaterials, mesh.material);
            if (path.empty() || state_->pickMaterialFlags.count(path)) continue;
            materials[path].struct_size = sizeof(HduePickMaterialInfo);
        }
        const double scale = state_->setting<double>("metersPerUnit", 0.01) * 100;
        if (!(scale > 0) || !std::isfinite(scale)) return false;
        HdueNativeRay ray{};
        ray.struct_size = sizeof(ray);
        const auto ueOrigin = state_->convert(origin), ueDirection = state_->convert(direction, true);
        for (int i = 0; i < 3; ++i) {
            ray.origin[i] = ueOrigin[i];
            ray.direction[i] = ueDirection[i];
        }
        ray.minimum_cm = minimum * scale;
        ray.maximum_cm = maximum * scale;
        HdueNativeHit hit{};
        hit.struct_size = sizeof(hit);
        std::vector<char> objectId(256);
        const auto backend = state_->backend;
        const auto session = state_->session;
        const uint64_t revision = state_->revision;
        std::optional<std::string> error;
        // The backend takes calls on UE's owner thread only (hdUE's own in husk and Houdini). That thread's
        // executeOnce takes state_->mutex, so the lock is released across the hop.
        lock.unlock();
        try {
            ueRun([&] {
                const auto& api = backend->api();
                for (auto& [path, info] : materials) {
                    const auto code = api.get_pick_material_info(path.c_str(), &info);
                    if (code != HDUE_OK || !(info.flags & HDUE_PICK_MATERIAL_OPAQUE) ||
                        (info.flags & HDUE_PICK_MATERIAL_DEFORMED)) {
                        error = code == HDUE_OK
                                    ? std::string("Picking requires opaque native materials without deformation")
                                    : backend->status_message();
                        return;
                    }
                }
                auto code = api.pick_native(session, &ray, &hit, objectId.data(), uint32_t(objectId.size()));
                if (code == HDUE_BUFFER_TOO_SMALL && hit.required_id_bytes > objectId.size()) {
                    objectId.resize(hit.required_id_bytes);
                    code = api.pick_native(session, &ray, &hit, objectId.data(), uint32_t(objectId.size()));
                }
                if (code != HDUE_OK) error = backend->status_message();
            });
        } catch (const std::exception& e) {
            error = e.what();
        }
        lock.lock();
        if (state_->session != session || state_->revision != revision) {
            result["error"] = VtValue(std::string("The scene changed during the pick"));
            return true;
        }
        if (error) {
            result["error"] = VtValue(*error);
            return true;
        }
        for (const auto& [path, info] : materials) state_->pickMaterialFlags[path] = info.flags;
        if (hit.hit) {
            const auto mesh = state_->meshes.find(objectId.data());
            if (mesh == state_->meshes.end()) {
                result["error"] = VtValue(std::string("UE returned an unknown pick object"));
                return true;
            }
            const auto fromUE = [&](const double* v) {
                return state_->setting<std::string>("upAxis", HdUESettingDefaults::upAxis) == "Z"
                           ? GfVec3d(v[0], -v[1], v[2])
                           : GfVec3d(v[1], v[2], -v[0]);
            };
            maximum = hit.distance_cm / scale;
            store(mesh->second.scenePath, fromUE(hit.point) / scale, fromUE(hit.normal).GetNormalized(), maximum,
                  "ue-lod0", (hit.flags & HDUE_NATIVE_PICK_NANITE_FALLBACK) != 0);
        }
    }
    for (auto& [id, mesh] : state_->meshes) {
        if (!mesh.visible || mesh.points.empty() || !asset(nativeMeshes, id).empty()) continue;
        if (!mesh.pickMesh)
            mesh.pickMesh = std::make_shared<HdUEPickMesh>(mesh.points, mesh.indices);  // lazily, on the first pick
        const auto material = asset(nativeMaterials, mesh.material);
        const bool twoSided =
            !material.empty() && (state_->pickMaterialFlags.at(material) & HDUE_PICK_MATERIAL_TWO_SIDED);
        // Each placement: the prim's transform, or every instance of a Hydra instancer's prototype.
        const std::vector<GfMatrix4d> single{mesh.transform};
        for (const auto& placement : mesh.instanced ? mesh.instances : single) {
            if (std::abs(placement.GetDeterminant()) < 1e-20) continue;
            const auto inverse = placement.GetInverse();
            // Preserve the ray parameter through nonuniform/negative scale.
            const GfRay local(inverse.Transform(origin), inverse.TransformDir(direction));
            HdUEPickHit hit;
            if (!mesh.pickMesh->intersect(mesh.points, mesh.indices, local, minimum, maximum, &hit, twoSided)) continue;
            maximum = hit.distance;
            const GfVec3d point = origin + direction * hit.distance;
            GfVec3d normal(0);
            for (int c = 0; c < 3; ++c)
                normal += GfVec3d(mesh.normals[mesh.indices[size_t(hit.triangle) * 3 + c]]) * hit.barycentric[c];
            normal = inverse.GetTranspose().TransformDir(normal).GetNormalized();
            if (twoSided && GfDot(normal, direction) > 0) normal = -normal;
            store(mesh.scenePath, point, normal, hit.distance, mesh.sceneAsset.empty() ? "usd" : "ue-asset-bounds");
        }
    }
    return true;
}
PXR_NAMESPACE_CLOSE_SCOPE

#if defined(HDUE_HOUDINI)
// Ends UE that hdUE runs on its own thread in Houdini's UI (hdue_houdini calls this when Houdini quits).
extern "C" HDUE_VIEWPORT_EXPORT void HDUE_CALL hdue_shutdown_ue() { PXR_NS::shutdownSelfHost(); }
// Runs task(context) on the thread that owns UE and waits for it (inline on that thread, or while nothing owns UE): the
// backend accepts calls from its owner only, and in Houdini's UI that is hdUE's UE thread, not the host's.
extern "C" HDUE_VIEWPORT_EXPORT HdueResult HDUE_CALL hdue_run_on_ue_thread(void(HDUE_CALL* task)(void*),
                                                                           void* context) {
    if (!task) return HDUE_INVALID_ARGUMENT;
    try {
        PXR_NS::ueRun([&] { task(context); });
    } catch (const std::exception&) {
        return HDUE_INVALID_STATE;
    }  // the owner did not pick the task up
    return HDUE_OK;
}
#endif
