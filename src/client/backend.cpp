#include "hdue/backend.hpp"
#include <d3d12.h>
#include <dxgi.h>
#include <windows.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace hdue {
namespace {
using Microsoft::WRL::ComPtr;
std::string env(const char* name) {
    const char* value = std::getenv(name);
    return value ? value : "";
}
// Whether hardware adapters create a Direct3D 12 device and none offers Shader Model 6.6, which UE 5.8's SM6 needs
// (WindowsD3D12Device.cpp, FindMaxRHIFeatureLevel). The Direct3D 12 runtime (D3D12Core.dll) decides: Windows 11's
// offers it, Windows 10's stops at 6.5.
// shortcut: checks the shader model only, not UE's other SM6 tests (wave ops, atomic64, binding tier), and a system
// where no hardware adapter creates a device passes: UE still exits the host there. Test as UE does if that is met.
bool lacksShaderModel66() {
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return false;
    bool found = false;
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i) {
        DXGI_ADAPTER_DESC1 desc{};
        ComPtr<ID3D12Device> device;
        if (FAILED(adapter->GetDesc1(&desc)) || (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) ||
            FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device))))
            continue;
        // A runtime that does not know the model asked for fails the call (E_INVALIDARG).
        D3D12_FEATURE_DATA_SHADER_MODEL model{D3D_SHADER_MODEL_6_6};
        if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &model, sizeof(model))) &&
            model.HighestShaderModel >= D3D_SHADER_MODEL_6_6)
            return false;
        found = true;
    }
    return found;
}
// Makes Direct3D 12 load the Agility SDK UE ships (a newer D3D12Core.dll, in D3D12\x64 beside the backend), as it does
// for UE's own executables. Direct3D reads the SDK's version and folder from exports of the executable: the backend has
// them (UnrealAgilitySDKLink.inl), but it is a DLL, and Houdini's executables have none. A device factory applies the
// same choice from inside the process, without Developer Mode (DirectX-Specs, "Independent Devices":
// ID3D12DeviceFactory::ApplyToGlobalState). Returns why it could not, empty once applied: this Windows has no device
// factories, the SDK is not staged, or Windows's own runtime is newer (no downgrade).
std::string applyAgilitySdk(HMODULE backend) {
    const auto* version = reinterpret_cast<const UINT*>(GetProcAddress(backend, "D3D12SDKVersion"));
    const auto* folder = reinterpret_cast<const char* const*>(GetProcAddress(backend, "D3D12SDKPath"));
    std::vector<wchar_t> dll(32768);
    if (!version || !folder || !*folder || !GetModuleFileNameW(backend, dll.data(), DWORD(dll.size())))
        return "the backend names no Agility SDK";
    const auto sdk = (std::filesystem::path(dll.data()).parent_path() / *folder).lexically_normal();
    if (!std::filesystem::exists(sdk / "D3D12Core.dll")) return "no D3D12Core.dll in " + sdk.string();
    const auto failed = [](const char* step, HRESULT result) {
        char text[96];
        std::snprintf(text, sizeof(text), "%s failed (0x%08lX)", step, static_cast<unsigned long>(result));
        return std::string(text);
    };
    ComPtr<ID3D12SDKConfiguration1> configuration;
    ComPtr<ID3D12DeviceFactory> factory;
    // Looked up, not imported: a d3d12.dll without it would keep the whole delegate from loading.
    using GetInterface = HRESULT(WINAPI*)(REFCLSID, REFIID, void**);
    const auto get =
        reinterpret_cast<GetInterface>(GetProcAddress(GetModuleHandleW(L"d3d12.dll"), "D3D12GetInterface"));
    if (!get) return "this Windows's d3d12.dll has no D3D12GetInterface";
    HRESULT result = get(CLSID_D3D12SDKConfiguration, IID_PPV_ARGS(&configuration));
    if (FAILED(result)) return failed("D3D12GetInterface", result);
    result = configuration->CreateDeviceFactory(*version, sdk.string().c_str(), IID_PPV_ARGS(&factory));
    if (FAILED(result)) return failed("CreateDeviceFactory", result);
    result = factory->ApplyToGlobalState();
    if (FAILED(result)) return failed("ApplyToGlobalState", result);
    std::fprintf(stderr, "hdUE: Direct3D 12 uses Unreal Engine's Agility SDK (%s)\n", sdk.string().c_str());
    return {};
}
// UE exits the process when no adapter offers its SM6 feature level (WindowsDynamicRHI.cpp), and the host with it:
// Houdini and its unsaved scene. So UE starts only once Shader Model 6.6 is there: from Windows (11), else from UE's
// Agility SDK (Windows 10). HDUE_AGILITY_SDK=1 uses the Agility SDK whenever it is newer than Windows's runtime, as
// UE's own executables do; 0 never uses it.
void requireShaderModel66(HMODULE backend) {
    const auto mode = env("HDUE_AGILITY_SDK");
    const bool lacking = lacksShaderModel66();
    const bool apply = mode.empty() ? lacking : mode != "0" && mode != "false";
    std::string why = apply ? applyAgilitySdk(backend) : "HDUE_AGILITY_SDK=" + mode;
    if (!lacking) {  // Windows's own runtime has it: the Agility SDK was only asked for
        if (apply && !why.empty()) std::fprintf(stderr, "hdUE: Agility SDK not used: %s\n", why.c_str());
        return;
    }
    if (why.empty() && lacksShaderModel66()) why = "applied, still no Shader Model 6.6";
    if (!why.empty())
        throw std::runtime_error(
            "Unreal Engine 5.8 needs Direct3D 12 Shader Model 6.6, which this system does not offer: use Windows 11, "
            "or Windows 10 with its latest updates and a current GPU driver (Unreal Engine's Agility SDK: " +
            why + ")");
}
}  // namespace
Backend::Backend(const std::filesystem::path& dll) {
    const auto absolute = std::filesystem::absolute(dll);
    // UE's NNEDenoiser runs on NNERuntimeORT, which loads onnxruntime.dll after the backend, and onnxruntime.dll loads
    // DirectML.dll (a delay-load import) when the denoiser first runs. Windows detaches DLLs in the reverse order they
    // were initialized, so they detached first when the host exited with UE running (husk), and their teardown ran
    // against threads ExitProcess had already ended: husk never exited, or failed fast (0xC0000409) after a denoised
    // frame. Loaded first, they detach after the backend, whose exit handler ends the process (Bridge.cpp,
    // Initialize).
    const auto runtime = absolute.parent_path().parent_path().parent_path().parent_path();
    const auto onnxRuntime =
        runtime / "Engine/Plugins/NNE/NNERuntimeORT/Binaries/ThirdParty/Onnxruntime/Win64/onnxruntime.dll";
    if (std::filesystem::exists(onnxRuntime))
        LoadLibraryExW(onnxRuntime.c_str(), nullptr,
                       LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    module_ =
        LoadLibraryExW(absolute.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!module_) throw std::runtime_error("Cannot load backend DLL, Win32 error " + std::to_string(GetLastError()));
    const auto get = reinterpret_cast<HdueGetApiFn>(GetProcAddress(static_cast<HMODULE>(module_), "hdue_get_api"));
    if (!get || get(HDUE_ABI_VERSION, sizeof(api_), &api_) != HDUE_OK || api_.struct_size != sizeof(api_) ||
        api_.abi_version != HDUE_ABI_VERSION)
        throw std::runtime_error("Backend has no compatible hdUE C ABI (version " + std::to_string(HDUE_ABI_VERSION) +
                                 ")");
    // Never FreeLibrary: UE globals/TLS and rendering callbacks have process lifetime.
}
Backend::~Backend() {
    if (initialized_) api_.shutdown();
}
void Backend::initialize(const HdueInitDesc& desc) {
    requireShaderModel66(static_cast<HMODULE>(module_));
    const auto result = api_.initialize(&desc);
    if (result != HDUE_OK) {
        const auto message = status_message();
        api_.shutdown();  // Launch may have partially initialized even on failure.
        throw std::runtime_error("initialize failed (" + std::to_string(result) + "): " + message);
    }
    initialized_ = true;
}
void Backend::boot(uint64_t instance, uint64_t window, const std::string& project, bool interactive) {
    const auto show = env("HDUE_SHOW_WINDOW");
    // Frames are read back from render targets, so UE needs no visible window. No -stdout: the backend echoes UE's
    // errors and hdUE's warnings to the host's console (Bridge.cpp), and HDUE_UE_ARGS=-stdout every log line.
    // UE's Saved (logs, Nanite cache, config) per user in local app data, where an installed UE game keeps it
    // (FPaths::ProjectUserDir: UserSettingsDir()/<project>), beside hdUE's texture caches: never in a possibly shared
    // or read-only install folder or in the source tree. HDUE_USER_DIR moves it (another drive), only ever to a folder
    // one user or one farm account writes: the backend trusts the caches it reads back from there.
    std::string arguments = (show.empty() || show == "0" || show == "false" ? "-RenderOffscreen" : "");
    arguments += " " + env("HDUE_UE_ARGS");
    auto user = env("HDUE_USER_DIR");
    if (user.empty() && !env("LOCALAPPDATA").empty()) user = env("LOCALAPPDATA") + "\\hdUE";
    if (!user.empty()) arguments += " -userdir=\"" + user + "\"";
    HdueInitDesc init{};
    init.struct_size = sizeof(init);
    init.instance_handle = instance;
    init.window_handle = window;
    init.project_path = project.c_str();
    init.map_path = "/Game/HdUETest";
    init.extra_arguments = arguments.c_str();
    init.flags = interactive ? HDUE_INIT_INTERACTIVE : 0;
    initialize(init);
}
void Backend::shutdown() {
    if (initialized_) {
        require(api_.shutdown(), "shutdown");
        initialized_ = false;
    }
}
std::string Backend::status_message() const {
    HdueStatus status{};
    status.struct_size = sizeof(status);
    if (api_.get_status(&status) != HDUE_OK) return "status unavailable";
    return status.message;
}
void Backend::require(HdueResult result, const char* operation) const {
    if (result != HDUE_OK)
        throw std::runtime_error(std::string(operation) + " failed (" + std::to_string(result) +
                                 "): " + status_message());
}

}  // namespace hdue
