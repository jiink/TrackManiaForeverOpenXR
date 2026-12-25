#include "vr_bridge.h"

#include "controller_input.h"
#include "log.h"
#include "meta_runtime_workaround.h"
#include "pointer_filter.h"
#include "runtime_paths.h"

#include <Windows.h>
#include <d3d11.h>
#include <d3d11on12.h>
#include <d3d12.h>
#include <d3d9on12.h>
#include <dxgi.h>
#include <dxgi1_4.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <openxr/openxr_reflection.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

namespace tmoxr {
namespace {
const char* ResultName(XrResult value) {
#define TMFOXR_RESULT_CASE(name, numericValue) case name: return #name;
    switch (value) {
        XR_LIST_ENUM_XrResult(TMFOXR_RESULT_CASE)
        default: return "XR_UNKNOWN_RESULT";
    }
#undef TMFOXR_RESULT_CASE
}

std::string Result(XrResult value) {
    return std::string(ResultName(value)) + " (" + std::to_string(static_cast<int>(value)) + ")";
}

std::string Utf8(const wchar_t* value) {
    if (!value || !*value) return {};
    const int required = WideCharToMultiByte(CP_UTF8, 0, value, -1, nullptr, 0, nullptr, nullptr);
    if (required <= 1) return {};
    std::string output(static_cast<size_t>(required), '\0');
    WideCharToMultiByte(CP_UTF8, 0, value, -1, output.data(), required, nullptr, nullptr);
    output.resize(static_cast<size_t>(required - 1));
    return output;
}

std::wstring Utf16(const std::string& value) {
    if (value.empty()) return {};
    const int required = MultiByteToWideChar(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0);
    if (required <= 0) return {};
    std::wstring output(static_cast<size_t>(required), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), output.data(), required);
    return output;
}

std::wstring EnvironmentValue(const wchar_t* name) {
    const DWORD required = GetEnvironmentVariableW(name, nullptr, 0);
    if (!required) return {};
    std::vector<wchar_t> value(required);
    if (!GetEnvironmentVariableW(name, value.data(), required)) return {};
    return value.data();
}

bool FileExists(const std::wstring& path) {
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

void ReadWin32ImplicitApiLayers(HKEY hive, const char* hiveName, std::vector<std::string>& enabledLayers) {
    constexpr wchar_t registryPath[] = L"SOFTWARE\\Khronos\\OpenXR\\1\\ApiLayers\\Implicit";
    HKEY key = nullptr;
    const LONG openResult = RegOpenKeyExW(hive, registryPath, 0, KEY_QUERY_VALUE | KEY_WOW64_32KEY, &key);
    if (openResult == ERROR_FILE_NOT_FOUND) return;
    if (openResult != ERROR_SUCCESS) {
        log::Warn(std::string("Could not inspect ") + hiveName +
            " Win32 implicit OpenXR API layers. Windows error=" + std::to_string(openResult) + ".");
        return;
    }

    std::vector<wchar_t> valueName(32768);
    for (DWORD index = 0; ; ++index) {
        DWORD valueNameLength = static_cast<DWORD>(valueName.size());
        DWORD type = 0;
        DWORD registrationValue = 0;
        DWORD registrationValueBytes = sizeof(registrationValue);
        const LONG result = RegEnumValueW(key, index, valueName.data(), &valueNameLength, nullptr, &type,
            reinterpret_cast<BYTE*>(&registrationValue), &registrationValueBytes);
        if (result == ERROR_NO_MORE_ITEMS) break;
        if (result != ERROR_SUCCESS) {
            log::Warn(std::string("Could not enumerate ") + hiveName +
                " Win32 implicit OpenXR API layer entry " + std::to_string(index) +
                ". Windows error=" + std::to_string(result) + ".");
            continue;
        }

        const std::wstring manifestPath(valueName.data(), valueNameLength);
        const std::string manifestPathUtf8 = Utf8(manifestPath.c_str());
        if (type != REG_DWORD || registrationValueBytes != sizeof(DWORD)) {
            log::Warn(std::string("Malformed Win32 implicit OpenXR API layer registration (") + hiveName +
                "): " + manifestPathUtf8 + " does not have a DWORD enable/disable value.");
            continue;
        }

        if (registrationValue == 0) {
            enabledLayers.push_back(manifestPathUtf8);
            log::Info(std::string("Enabled Win32 implicit OpenXR API layer (") + hiveName +
                ", registry DWORD=0): " + manifestPathUtf8 +
                (FileExists(manifestPath) ? "." : " (manifest file does not exist)."));
        } else {
            log::Info(std::string("Disabled Win32 implicit OpenXR API layer (") + hiveName +
                ", registry DWORD=" + std::to_string(registrationValue) + "): " + manifestPathUtf8 + ".");
        }
    }
    RegCloseKey(key);
}

std::vector<std::string> LogOpenXrDiscovery() {
    std::vector<std::string> enabledImplicitLayers;
    const std::wstring environmentOverride = EnvironmentValue(L"XR_RUNTIME_JSON");
    if (!environmentOverride.empty()) {
        log::Info("OpenXR runtime override XR_RUNTIME_JSON=" + Utf8(environmentOverride.c_str()) +
            (FileExists(environmentOverride) ? "." : " (file does not exist)."));
    } else {
        constexpr wchar_t registryPath[] = L"SOFTWARE\\Khronos\\OpenXR\\1";
        HKEY key = nullptr;
        const LONG openResult = RegOpenKeyExW(HKEY_LOCAL_MACHINE, registryPath, 0,
            KEY_QUERY_VALUE | KEY_WOW64_32KEY, &key);
        if (openResult != ERROR_SUCCESS) {
            log::Warn("No Win32 OpenXR ActiveRuntime registry key was found (HKLM\\SOFTWARE\\WOW6432Node\\Khronos\\OpenXR\\1). Windows error=" +
                std::to_string(openResult) + ".");
        } else {
            std::vector<wchar_t> activeRuntime(32768);
            DWORD bytes = static_cast<DWORD>(activeRuntime.size() * sizeof(wchar_t));
            const LONG readResult = RegGetValueW(key, nullptr, L"ActiveRuntime",
                RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ, nullptr, activeRuntime.data(), &bytes);
            RegCloseKey(key);
            if (readResult != ERROR_SUCCESS) {
                log::Warn("The Win32 OpenXR registry key has no readable ActiveRuntime value. Windows error=" +
                    std::to_string(readResult) + ".");
            } else {
                const std::wstring path = activeRuntime.data();
                log::Info("Win32 OpenXR ActiveRuntime=" + Utf8(path.c_str()) +
                    (FileExists(path) ? "." : " (manifest file does not exist)."));
            }
        }
    }

    ReadWin32ImplicitApiLayers(HKEY_LOCAL_MACHINE, "HKLM", enabledImplicitLayers);
    ReadWin32ImplicitApiLayers(HKEY_CURRENT_USER, "HKCU", enabledImplicitLayers);
    if (enabledImplicitLayers.empty()) {
        log::Info("No enabled Win32 implicit OpenXR API layers were found.");
    }
    return enabledImplicitLayers;
}

std::string ModulePath(HMODULE module) {
    std::vector<wchar_t> path(32768);
    const DWORD length = GetModuleFileNameW(module, path.data(), static_cast<DWORD>(path.size()));
    return length && length < path.size() ? Utf8(path.data()) : std::string("<path unavailable>");
}

std::wstring LogFilePath() {
    return UserDataFilePath(L"TMFOXR.log").wstring();
}

template <typename T>
bool LoadProc(PFN_xrGetInstanceProcAddr getProc, XrInstance instance, const char* name, T& output) {
    PFN_xrVoidFunction raw = nullptr;
    const XrResult result = getProc(instance, name, &raw);
    output = reinterpret_cast<T>(raw);
    if (XR_FAILED(result) || !output) {
        log::Error(std::string("OpenXR function missing: ") + name + " (" + Result(result) + ")");
        return false;
    }
    return true;
}

bool Check(XrResult result, const char* stage) {
    if (XR_SUCCEEDED(result)) return true;
    log::Error(std::string(stage) + " failed: " + Result(result));
    return false;
}

struct StartupFailureDialog {
    HWND gameWindow;
    std::wstring message;
};

DWORD WINAPI ShowStartupFailureDialog(void* context) {
    auto* dialog = static_cast<StartupFailureDialog*>(context);
    const HWND gameWindow = dialog->gameWindow;
    const std::wstring message = std::move(dialog->message);
    delete dialog;

    MessageBoxW(nullptr, message.c_str(), L"TrackMania Forever OpenXR - VR startup failed",
        MB_OK | MB_ICONERROR | MB_TASKMODAL | MB_SETFOREGROUND | MB_TOPMOST);
    if (gameWindow && IsWindow(gameWindow)) {
        // A synchronous, game-owned startup dialog previously left TrackMania
        // accepting hover messages but not button clicks after dismissal.
        // Match the known-good graphics-warning path and defensively restore
        // the game's enabled/foreground state.
        EnableWindow(gameWindow, TRUE);
        SetForegroundWindow(gameWindow);
    }
    return 0;
}
} // namespace

struct VrBridge::Impl {
    struct PendingD3D9On12Copy {
        IDirect3DResource9* resource9 = nullptr;
        ID3D12Resource* resource12 = nullptr;
    };
    struct CachedD3D9On12Wrapper {
        IDirect3DResource9* resource9 = nullptr;
        ID3D12Resource* resource12 = nullptr;
        ID3D11Texture2D* wrapped11 = nullptr;
    };
    HMODULE loader = nullptr;
    PFN_xrGetInstanceProcAddr getProc = nullptr;
    PFN_xrCreateInstance createInstance = nullptr;
    PFN_xrEnumerateInstanceExtensionProperties enumerateExtensions = nullptr;
    PFN_xrDestroyInstance destroyInstance = nullptr;
    PFN_xrGetInstanceProperties getInstanceProperties = nullptr;
    PFN_xrGetSystem getSystem = nullptr;
    PFN_xrGetD3D11GraphicsRequirementsKHR getRequirements = nullptr;
    PFN_xrCreateSession createSession = nullptr;
    PFN_xrDestroySession destroySession = nullptr;
    PFN_xrPollEvent pollEvent = nullptr;
    PFN_xrBeginSession beginSession = nullptr;
    PFN_xrEndSession endSession = nullptr;
    PFN_xrCreateReferenceSpace createReferenceSpace = nullptr;
    PFN_xrDestroySpace destroySpace = nullptr;
    PFN_xrEnumerateViewConfigurationViews enumerateViews = nullptr;
    PFN_xrWaitFrame waitFrame = nullptr;
    PFN_xrBeginFrame beginFrame = nullptr;
    PFN_xrEndFrame endFrame = nullptr;
    PFN_xrLocateViews locateViews = nullptr;
    PFN_xrEnumerateSwapchainFormats enumerateSwapchainFormats = nullptr;
    PFN_xrCreateSwapchain createSwapchain = nullptr;
    PFN_xrDestroySwapchain destroySwapchain = nullptr;
    PFN_xrEnumerateSwapchainImages enumerateImages = nullptr;
    PFN_xrAcquireSwapchainImage acquireImage = nullptr;
    PFN_xrWaitSwapchainImage waitImage = nullptr;
    PFN_xrReleaseSwapchainImage releaseImage = nullptr;
    // VR controller input. Optional: VR still runs without it.
    PFN_xrStringToPath stringToPath = nullptr;
    PFN_xrPathToString pathToString = nullptr;
    PFN_xrCreateActionSet createActionSet = nullptr;
    PFN_xrCreateAction createAction = nullptr;
    PFN_xrSuggestInteractionProfileBindings suggestBindings = nullptr;
    PFN_xrAttachSessionActionSets attachActionSets = nullptr;
    PFN_xrSyncActions syncActions = nullptr;
    PFN_xrGetActionStateBoolean getActionBoolean = nullptr;
    PFN_xrGetActionStateFloat getActionFloat = nullptr;
    PFN_xrGetActionStateVector2f getActionVector2f = nullptr;
    PFN_xrGetCurrentInteractionProfile getInteractionProfile = nullptr;
    // Laser pointer. Optional: the buttons and sticks work without it.
    PFN_xrCreateActionSpace createActionSpace = nullptr;
    PFN_xrLocateSpace locateSpace = nullptr;

    struct ControllerActions {
        XrActionSet set = XR_NULL_HANDLE;
        XrAction leftStick = XR_NULL_HANDLE;
        XrAction rightStick = XR_NULL_HANDLE;
        XrAction leftTrigger = XR_NULL_HANDLE;
        XrAction rightTrigger = XR_NULL_HANDLE;
        XrAction leftGrip = XR_NULL_HANDLE;
        XrAction rightGrip = XR_NULL_HANDLE;
        XrAction a = XR_NULL_HANDLE;
        XrAction b = XR_NULL_HANDLE;
        XrAction x = XR_NULL_HANDLE;
        XrAction y = XR_NULL_HANDLE;
        XrAction menu = XR_NULL_HANDLE;
        XrAction leftStickClick = XR_NULL_HANDLE;
        XrAction rightStickClick = XR_NULL_HANDLE;
        std::array<XrAction, 2> aim{};  // left, right
    } controllerActions;
    // Laser pointer state; hand 0 is left, 1 is right.
    struct LaserPointer {
        std::array<XrSpace, 2> spaces{};
        std::array<bool, 2> onRegion{};      // the hand pointed at the region last frame
        std::array<bool, 2> triggerDown{};
        std::array<bool, 2> captured{};      // this trigger pull belongs to the pointer, not the game
        uint32_t hand = 1;
        bool holdingStill = false;           // the aim is frozen at the pull until it really moves
        PointerFilter filter;                // steadies the dot against hand tremor
        XrTime filterTime = 0;
        XrVector3f start{};                  // beam start in the tracking space
        UiPointer pointer;
    } laser;
    UiPointerRegion uiPointerRegion;
    XrSwapchain laserSwapchain = XR_NULL_HANDLE;
    std::vector<XrSwapchainImageD3D11KHR> laserImages;
    bool laserImageReady = false;
    int64_t colorSwapchainFormat = 0;
    bool controllerInputReady = false;
    bool controllerNeutralPublished = true;
    bool controllerActiveLogged = false;
    bool controllerSyncFailureLogged = false;
    uint32_t controllerButtons = 0;
    XrSessionState sessionState = XR_SESSION_STATE_UNKNOWN;

    XrInstance instance = XR_NULL_HANDLE;
    XrSystemId system = XR_NULL_SYSTEM_ID;
    XrSession session = XR_NULL_HANDLE;
    XrSpace space = XR_NULL_HANDLE;
    std::vector<XrSwapchain> swapchains;
    std::vector<std::vector<XrSwapchainImageD3D11KHR>> images;
    XrSwapchain uiSwapchain = XR_NULL_HANDLE;
    std::vector<XrSwapchainImageD3D11KHR> uiImages;
    std::vector<XrViewConfigurationView> viewConfigs;
    IDirect3DDevice9* device = nullptr;
    IDirect3DSurface9* readback = nullptr;
    IDirect3DSurface9* rightReadback = nullptr;
    IDirect3DSurface9* uiReadback = nullptr;
    IDirect3DSurface9* leftEyeSource = nullptr;
    IDirect3DSurface9* rightEyeSource = nullptr;
    IDirect3DSurface9* uiSource = nullptr;
    HANDLE leftEyeSharedHandle = nullptr;
    HANDLE rightEyeSharedHandle = nullptr;
    uint32_t leftEyeSourceX = 0;
    uint32_t rightEyeSourceX = 0;
    HANDLE uiSharedHandle = nullptr;
    HANDLE leftEyeOpenAttempted = nullptr;
    HANDLE rightEyeOpenAttempted = nullptr;
    HANDLE uiOpenAttempted = nullptr;
    ID3D11Device* d3d11Device = nullptr;
    ID3D11DeviceContext* d3d11Context = nullptr;
    IDirect3DDevice9On12* d3d9On12Device = nullptr;
    ID3D12Device* d3d12Device = nullptr;
    ID3D12CommandQueue* d3d12TransferQueue = nullptr;
    ID3D12Fence* d3d12TransferFence = nullptr;
    ID3D11On12Device* d3d11On12Device = nullptr;
    uint64_t d3d12TransferFenceValue = 0;
    bool d3d9On12TransferDisabled = false;
    bool d3d9On12FailureLogged = false;
    std::vector<PendingD3D9On12Copy> pendingD3D9On12Copies;
    std::vector<CachedD3D9On12Wrapper> cachedD3D9On12Wrappers;
    uint64_t d3d9On12WrapperCacheHits = 0;
    uint64_t d3d9On12WrapperCacheMisses = 0;
    // Private presentation of the game's backbuffer to the desktop window.
    IDXGISwapChain3* desktopSwapChain = nullptr;
    std::array<ID3D11Texture2D*, 2> desktopSwapChainBuffers{};
    HWND desktopPresentWindow = nullptr;
    bool desktopPresentOwnsWindow = false;
    SIZE desktopPresentWindowSize{};
    IDirect3DSurface9* desktopSource9 = nullptr;
    ID3D12Resource* desktopSource12 = nullptr;
    ID3D11Texture2D* desktopSourceWrapped = nullptr;
    bool desktopPresentDisabled = false;
    ID3D11Texture2D* leftEyeSharedTexture = nullptr;
    ID3D11Texture2D* rightEyeSharedTexture = nullptr;
    ID3D11Texture2D* uiSharedTexture = nullptr;
    IDirect3DQuery9* d3d9SharedReady = nullptr;
    ID3D11Query* d3d11SharedCopyDone = nullptr;
    UINT sourceWidth = 0;
    UINT sourceHeight = 0;
    D3DPRESENT_PARAMETERS present{};
    bool initialized = false;
    bool permanentlyDisabled = false;
    bool startupFailureShown = false;
    bool metaRuntimeWorkaroundLogged = false;
    std::vector<std::string> enabledImplicitApiLayers;
    bool sessionRunning = false;
    bool copyFailureLogged = false;
    uint64_t frames = 0;
    uint64_t diagnosticStartFrame = 0;
    std::chrono::steady_clock::time_point diagnosticStartTime = std::chrono::steady_clock::now();
    double transferMilliseconds = 0.0;
    std::array<double, 2> eyeReadbackMilliseconds{};
    double eyeAcquireWaitMilliseconds = 0.0;
    double eyeUploadMilliseconds = 0.0;
    double uiTransferMilliseconds = 0.0;
    double syncReleaseMilliseconds = 0.0;
    double endFrameMilliseconds = 0.0;
    double runtimeWaitMilliseconds = 0.0;
    double sceneSubmissionMilliseconds = 0.0;
    double transferMaxMilliseconds = 0.0;
    double endFrameMaxMilliseconds = 0.0;
    double runtimeWaitMaxMilliseconds = 0.0;
    double sceneSubmissionMaxMilliseconds = 0.0;
    double activeApplicationMilliseconds = 0.0;
    double activeApplicationMaxMilliseconds = 0.0;
    double betweenFrameMilliseconds = 0.0;
    double frameSetupMilliseconds = 0.0;
    uint64_t transferSamples = 0;
    uint64_t endFrameSamples = 0;
    uint64_t runtimeWaitSamples = 0;
    uint64_t sceneSubmissionSamples = 0;
    uint64_t activeApplicationSamples = 0;
    std::chrono::steady_clock::time_point sceneSubmissionStart{};
    std::chrono::steady_clock::time_point lastPresentComplete{};
    double currentRuntimeWaitMilliseconds = 0.0;
    double currentSceneSubmissionMilliseconds = 0.0;
    double currentBetweenFrameMilliseconds = 0.0;
    double currentFrameSetupMilliseconds = 0.0;
    bool haveLastPresentComplete = false;
    bool currentBetweenFrameValid = false;
    bool sceneSubmissionActive = false;
    bool recenterOnTrackingJump = true;
    bool verboseDiagnostics = false;
    uint32_t viewTransformsThisFrame = 0;
    uint32_t projectionTransformsThisFrame = 0;
    uint32_t perspectiveProjectionsThisFrame = 0;
    uint32_t perspectiveDrawsThisFrame = 0;
    uint32_t perspectiveIndexedDrawsThisFrame = 0;
    D3DMATRIX latestView{};
    D3DMATRIX latestProjection{};
    D3DMATRIX latestPerspectiveView{};
    D3DMATRIX latestPerspectiveProjection{};
    bool haveView = false;
    bool haveProjection = false;
    bool haveGameFov = false;
    XrFovf gameFov{};
    XrPosef baseHeadPose{{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f}};
    HeadPose headPose{};
    RenderConfiguration renderConfiguration{};
    bool haveBaseHeadPose = false;
    bool haveHeadPose = false;
    bool referenceSpaceChangePending = false;
    XrTime referenceSpaceChangeTime = 0;
    bool haveRenderConfiguration = false;
    bool perspectiveProjectionActive = false;
    D3DSURFACE_DESC activeTarget{};
    D3DSURFACE_DESC perspectiveTarget{};
    bool haveActiveTarget = false;
    bool havePerspectiveTarget = false;
    XrFrameState activeFrameState{XR_TYPE_FRAME_STATE};
    std::vector<XrView> activeViews;
    bool frameBegun = false;
    bool activeViewsLocated = false;
    std::mutex mutex;

    bool OpenSharedTexture(HANDLE handle, HANDLE& attempted, ID3D11Texture2D*& texture, const char* label) {
        if (!handle || !d3d11Device) return false;
        if (texture) return true;
        if (attempted == handle) return false;
        attempted = handle;
        const HRESULT result = d3d11Device->OpenSharedResource(handle, IID_PPV_ARGS(&texture));
        if (FAILED(result)) {
            log::Warn(std::string("Could not open the shared D3D9 ") + label +
                " texture in D3D11; retaining the CPU readback fallback. HRESULT=" +
                std::to_string(static_cast<long>(result)));
            return false;
        }
        log::Info(std::string("Opened the shared D3D9 ") + label + " texture in D3D11 (zero-copy path active).");
        return true;
    }

    bool WaitForD3D9SharedProducer() {
        if (!d3d9SharedReady && FAILED(device->CreateQuery(D3DQUERYTYPE_EVENT, &d3d9SharedReady))) {
            log::Warn("Could not create the D3D9 shared-texture synchronization query; using CPU readback.");
            return false;
        }
        if (FAILED(d3d9SharedReady->Issue(D3DISSUE_END))) return false;
        HRESULT result = S_FALSE;
        while (result == S_FALSE) {
            result = d3d9SharedReady->GetData(nullptr, 0, D3DGETDATA_FLUSH);
            if (result == S_FALSE) SwitchToThread();
        }
        return SUCCEEDED(result);
    }

    bool WaitForD3D11SharedConsumer() {
        if (!d3d11SharedCopyDone) {
            D3D11_QUERY_DESC description{};
            description.Query = D3D11_QUERY_EVENT;
            if (FAILED(d3d11Device->CreateQuery(&description, &d3d11SharedCopyDone))) {
                d3d11Context->Flush();
                return false;
            }
        }
        d3d11Context->End(d3d11SharedCopyDone);
        d3d11Context->Flush();
        HRESULT result = S_FALSE;
        while (result == S_FALSE) {
            result = d3d11Context->GetData(d3d11SharedCopyDone, nullptr, 0, 0);
            if (result == S_FALSE) SwitchToThread();
        }
        return SUCCEEDED(result);
    }

    bool FinalizeD3D9On12Copies() {
        if (pendingD3D9On12Copies.empty()) return true;
        d3d11Context->Flush();
        ++d3d12TransferFenceValue;
        HRESULT result = d3d12TransferQueue->Signal(d3d12TransferFence, d3d12TransferFenceValue);
        ID3D12Fence* fences[]{d3d12TransferFence};
        UINT64 values[]{d3d12TransferFenceValue};
        for (auto& copy : pendingD3D9On12Copies) {
            const HRESULT returned = SUCCEEDED(result) ? d3d9On12Device->ReturnUnderlyingResource(
                copy.resource9, 1, values, fences) :
                d3d9On12Device->ReturnUnderlyingResource(copy.resource9, 0, nullptr, nullptr);
            if (SUCCEEDED(result) && FAILED(returned)) result = returned;
            copy.resource12->Release();
            copy.resource9->Release();
        }
        pendingD3D9On12Copies.clear();
        if (FAILED(result)) {
            DisableD3D9On12Transfer("batched resource return", result);
            return false;
        }
        return true;
    }

    void ReleaseCachedD3D9On12Wrappers() {
        for (auto& cached : cachedD3D9On12Wrappers) {
            if (cached.wrapped11) cached.wrapped11->Release();
            cached.wrapped11 = nullptr;
        }
        // D3D11On12 defers destruction until its immediate context is flushed.
        // Flush after releasing the wrappers, before dropping our underlying
        // resource references, as required by D3D11On12's lifetime rules.
        if (!cachedD3D9On12Wrappers.empty() && d3d11Context) d3d11Context->Flush();
        for (auto& cached : cachedD3D9On12Wrappers) {
            if (cached.resource12) cached.resource12->Release();
            if (cached.resource9) cached.resource9->Release();
        }
        cachedD3D9On12Wrappers.clear();
    }

    void ReleaseDesktopSource() {
        if (desktopSourceWrapped) {
            desktopSourceWrapped->Release();
            // D3D11On12 destroys a wrapper only when its context is flushed, which
            // has to happen before the underlying resource reference is dropped.
            if (d3d11Context) d3d11Context->Flush();
        }
        desktopSourceWrapped = nullptr;
        if (desktopSource12) desktopSource12->Release();
        desktopSource12 = nullptr;
        if (desktopSource9) desktopSource9->Release();
        desktopSource9 = nullptr;
    }

    void ReleaseDesktopPresenter() {
        ReleaseDesktopSource();
        bool releasedBuffer = false;
        for (auto*& buffer : desktopSwapChainBuffers) {
            if (buffer) {
                buffer->Release();
                releasedBuffer = true;
            }
            buffer = nullptr;
        }
        if (releasedBuffer && d3d11Context) d3d11Context->Flush();
        if (desktopSwapChain) desktopSwapChain->Release();
        desktopSwapChain = nullptr;
        if (desktopPresentWindow && desktopPresentOwnsWindow && !DestroyWindow(desktopPresentWindow)) {
            PostMessageW(desktopPresentWindow, WM_CLOSE, 0, 0);
        }
        desktopPresentWindow = nullptr;
        desktopPresentOwnsWindow = false;
        desktopPresentWindowSize = {};
    }

    void DisableDesktopPresenter(const char* stage, HRESULT result) {
        log::Warn(std::string("Private desktop-window presentation failed during ") + stage +
            "; the window is left to D3D9On12's own presentation. HRESULT=" +
            std::to_string(static_cast<long>(result)) + ".");
        ReleaseDesktopPresenter();
        desktopPresentDisabled = true;
    }

    bool CreateDesktopPresenter(IDirect3DSurface9* backBuffer) {
        D3DSURFACE_DESC description{};
        HRESULT result = backBuffer->GetDesc(&description);
        if (FAILED(result) || description.Format != D3DFMT_A8R8G8B8 ||
            description.MultiSampleType != D3DMULTISAMPLE_NONE) {
            DisableDesktopPresenter("backbuffer inspection (an A8R8G8B8 backbuffer is required)",
                FAILED(result) ? result : E_NOTIMPL);
            return false;
        }
        HWND gameWindow = present.hDeviceWindow;
        D3DDEVICE_CREATION_PARAMETERS creation{};
        if (!gameWindow && SUCCEEDED(device->GetCreationParameters(&creation))) gameWindow = creation.hFocusWindow;
        if (!gameWindow || !IsWindow(gameWindow)) {
            DisableDesktopPresenter("game window lookup", E_HANDLE);
            return false;
        }
        // Present into a disabled child that covers the client area: mouse input
        // still reaches the game window, and destroying the child hands the window
        // back untouched. A child needs the window's own thread to pump its
        // messages; from any other thread the swapchain goes on the game window.
        desktopPresentWindow = gameWindow;
        desktopPresentOwnsWindow = false;
        RECT client{};
        GetClientRect(gameWindow, &client);
        if (GetWindowThreadProcessId(gameWindow, nullptr) == GetCurrentThreadId()) {
            const HWND child = CreateWindowExW(WS_EX_NOPARENTNOTIFY, L"STATIC", nullptr,
                WS_CHILD | WS_VISIBLE | WS_DISABLED, 0, 0, client.right, client.bottom,
                gameWindow, nullptr, GetModuleHandleW(nullptr), nullptr);
            if (child) {
                desktopPresentWindow = child;
                desktopPresentOwnsWindow = true;
                desktopPresentWindowSize = {client.right, client.bottom};
            }
        }
        IDXGIFactory2* factory = nullptr;
        result = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
        IDXGISwapChain1* swapChain = nullptr;
        if (SUCCEEDED(result)) {
            DXGI_SWAP_CHAIN_DESC1 swapChainDescription{};
            swapChainDescription.Width = description.Width;
            swapChainDescription.Height = description.Height;
            swapChainDescription.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            swapChainDescription.SampleDesc.Count = 1;
            swapChainDescription.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            swapChainDescription.BufferCount = static_cast<UINT>(desktopSwapChainBuffers.size());
            swapChainDescription.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            swapChainDescription.Scaling = DXGI_SCALING_STRETCH;
            swapChainDescription.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
            result = factory->CreateSwapChainForHwnd(d3d12TransferQueue, desktopPresentWindow,
                &swapChainDescription, nullptr, nullptr, &swapChain);
        }
        if (SUCCEEDED(result)) {
            factory->MakeWindowAssociation(desktopPresentWindow,
                DXGI_MWA_NO_WINDOW_CHANGES | DXGI_MWA_NO_ALT_ENTER);
            result = swapChain->QueryInterface(IID_PPV_ARGS(&desktopSwapChain));
        }
        if (swapChain) swapChain->Release();
        if (factory) factory->Release();
        for (UINT index = 0; SUCCEEDED(result) && index < desktopSwapChainBuffers.size(); ++index) {
            ID3D12Resource* buffer = nullptr;
            result = desktopSwapChain->GetBuffer(index, IID_PPV_ARGS(&buffer));
            if (SUCCEEDED(result)) {
                D3D11_RESOURCE_FLAGS flags{};
                flags.BindFlags = D3D11_BIND_RENDER_TARGET;
                result = d3d11On12Device->CreateWrappedResource(buffer, &flags,
                    D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_PRESENT,
                    IID_PPV_ARGS(&desktopSwapChainBuffers[index]));
            }
            if (SUCCEEDED(result)) {
                // A new wrapper starts acquired; hand it back until a frame needs it.
                ID3D11Resource* resources[]{desktopSwapChainBuffers[index]};
                d3d11On12Device->ReleaseWrappedResources(resources, 1);
            }
            if (buffer) buffer->Release();
        }
        if (FAILED(result)) {
            DisableDesktopPresenter("swapchain creation", result);
            return false;
        }
        d3d11Context->Flush();
        log::Info("Presenting the desktop window through a private DXGI swapchain (" +
            std::to_string(description.Width) + "x" + std::to_string(description.Height) +
            (desktopPresentOwnsWindow ? ", child window" : ", game window") +
            "); D3D9On12's own window presentation can leave the window blank.");
        return true;
    }

    // Windows' D3D9On12 can report successful Presents while the window stays
    // blank (seen on Windows 10 after the October 2026 updates), so the finished
    // backbuffer is also shown through a swapchain on the D3D12 device beneath it.
    void PresentDesktop() {
        if (desktopPresentDisabled || !device || !d3d9On12Device || !d3d11On12Device ||
            !d3d11Context || !d3d12TransferQueue || !d3d12TransferFence) return;
        IDirect3DSurface9* backBuffer = nullptr;
        if (FAILED(device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuffer))) return;
        if (!desktopSwapChain && !CreateDesktopPresenter(backBuffer)) {
            backBuffer->Release();
            return;
        }
        if (desktopPresentOwnsWindow) {
            RECT client{};
            if (GetClientRect(GetParent(desktopPresentWindow), &client) &&
                (client.right != desktopPresentWindowSize.cx || client.bottom != desktopPresentWindowSize.cy)) {
                MoveWindow(desktopPresentWindow, 0, 0, client.right, client.bottom, FALSE);
                desktopPresentWindowSize = {client.right, client.bottom};
            }
        }
        ID3D12Resource* resource12 = nullptr;
        HRESULT result = d3d9On12Device->UnwrapUnderlyingResource(
            backBuffer, d3d12TransferQueue, IID_PPV_ARGS(&resource12));
        if (FAILED(result)) {
            backBuffer->Release();
            DisableDesktopPresenter("backbuffer unwrap", result);
            return;
        }
        if (desktopSourceWrapped && (desktopSource9 != backBuffer || desktopSource12 != resource12)) {
            ReleaseDesktopSource();
        }
        if (desktopSourceWrapped) {
            ID3D11Resource* resources[]{desktopSourceWrapped};
            d3d11On12Device->AcquireWrappedResources(resources, 1);
        } else {
            D3D11_RESOURCE_FLAGS flags{};
            flags.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            result = d3d11On12Device->CreateWrappedResource(resource12, &flags,
                D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON,
                IID_PPV_ARGS(&desktopSourceWrapped));
            if (SUCCEEDED(result)) {
                desktopSource9 = backBuffer;
                desktopSource9->AddRef();
                desktopSource12 = resource12;
                desktopSource12->AddRef();
            }
        }
        if (SUCCEEDED(result)) {
            ID3D11Texture2D* target = desktopSwapChainBuffers[desktopSwapChain->GetCurrentBackBufferIndex()];
            ID3D11Resource* targets[]{target};
            d3d11On12Device->AcquireWrappedResources(targets, 1);
            d3d11Context->CopyResource(target, desktopSourceWrapped);
            d3d11On12Device->ReleaseWrappedResources(targets, 1);
            ID3D11Resource* sources[]{desktopSourceWrapped};
            d3d11On12Device->ReleaseWrappedResources(sources, 1);
        }
        // The backbuffer goes back to D3D9On12 whatever happened above, gated on
        // the fence so D3D9 cannot touch it before the copy has executed.
        d3d11Context->Flush();
        ++d3d12TransferFenceValue;
        const HRESULT signaled = d3d12TransferQueue->Signal(d3d12TransferFence, d3d12TransferFenceValue);
        ID3D12Fence* fences[]{d3d12TransferFence};
        UINT64 values[]{d3d12TransferFenceValue};
        const HRESULT returned = SUCCEEDED(signaled)
            ? d3d9On12Device->ReturnUnderlyingResource(backBuffer, 1, values, fences)
            : d3d9On12Device->ReturnUnderlyingResource(backBuffer, 0, nullptr, nullptr);
        resource12->Release();
        backBuffer->Release();
        if (SUCCEEDED(result)) result = FAILED(signaled) ? signaled : returned;
        if (FAILED(result)) {
            DisableDesktopPresenter("backbuffer copy", result);
            return;
        }
        result = desktopSwapChain->Present(0, 0);
        if (FAILED(result)) DisableDesktopPresenter("swapchain Present", result);
    }

    void ReleaseD3D9On12Bridge() {
        if (!pendingD3D9On12Copies.empty()) FinalizeD3D9On12Copies();
        ReleaseDesktopPresenter();
        desktopPresentDisabled = false;
        ReleaseCachedD3D9On12Wrappers();
        if (d3d11On12Device) d3d11On12Device->Release();
        d3d11On12Device = nullptr;
        if (d3d12TransferFence) d3d12TransferFence->Release();
        d3d12TransferFence = nullptr;
        if (d3d12TransferQueue) d3d12TransferQueue->Release();
        d3d12TransferQueue = nullptr;
        if (d3d12Device) d3d12Device->Release();
        d3d12Device = nullptr;
        if (d3d9On12Device) d3d9On12Device->Release();
        d3d9On12Device = nullptr;
        d3d12TransferFenceValue = 0;
        d3d9On12TransferDisabled = false;
        d3d9On12FailureLogged = false;
        d3d9On12WrapperCacheHits = 0;
        d3d9On12WrapperCacheMisses = 0;
    }

    void DisableD3D9On12Transfer(const char* stage, HRESULT result) {
        d3d9On12TransferDisabled = true;
        if (d3d9On12FailureLogged) return;
        d3d9On12FailureLogged = true;
        log::Warn(std::string("D3D9On12 direct-GPU transfer failed during ") + stage +
            "; separate D3D9 CPU readbacks will be used from the next frame. HRESULT=" +
            std::to_string(static_cast<long>(result)) + ".");
    }

    bool QueueD3D9On12SurfaceCopies(IDirect3DSurface9* source,
                                    ID3D11Texture2D* const* destinations,
                                    const uint32_t* sourceXs, size_t copyCount,
                                    uint32_t copyWidth, uint32_t copyHeight) {
        if (!source || !destinations || !sourceXs || copyCount == 0 ||
            !d3d9On12Device || !d3d11On12Device ||
            !d3d12TransferQueue || !d3d12TransferFence || d3d9On12TransferDisabled) return false;

        IDirect3DResource9* resource9 = source;
        IDirect3DBaseTexture9* container = nullptr;
        if (SUCCEEDED(source->GetContainer(IID_PPV_ARGS(&container)))) resource9 = container;
        else source->AddRef();

        ID3D12Resource* resource12 = nullptr;
        HRESULT result = d3d9On12Device->UnwrapUnderlyingResource(
            resource9, d3d12TransferQueue, IID_PPV_ARGS(&resource12));
        bool unwrapped = SUCCEEDED(result);
        ID3D11Texture2D* wrapped11 = nullptr;
        if (SUCCEEDED(result)) {
            const auto cached = std::find_if(cachedD3D9On12Wrappers.begin(),
                cachedD3D9On12Wrappers.end(),
                [resource9](const CachedD3D9On12Wrapper& candidate) {
                    return candidate.resource9 == resource9;
                });
            if (cached != cachedD3D9On12Wrappers.end()) {
                wrapped11 = cached->wrapped11;
                ID3D11Resource* resources[]{wrapped11};
                d3d11On12Device->AcquireWrappedResources(resources, 1);
                ++d3d9On12WrapperCacheHits;
            }
        }
        if (SUCCEEDED(result) && !wrapped11) {
            D3D11_RESOURCE_FLAGS flags{};
            flags.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            result = d3d11On12Device->CreateWrappedResource(resource12, &flags,
                D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON,
                IID_PPV_ARGS(&wrapped11));
            if (SUCCEEDED(result)) {
                // A newly created wrapper starts acquired. Hold persistent
                // references and reuse it on later frames; recreating these
                // objects for every eye copy was visible in CPU traces.
                resource9->AddRef();
                resource12->AddRef();
                cachedD3D9On12Wrappers.push_back({resource9, resource12, wrapped11});
                ++d3d9On12WrapperCacheMisses;
            }
        }
        if (SUCCEEDED(result)) {
            for (size_t copy = 0; copy < copyCount; ++copy) {
                if (!destinations[copy]) {
                    result = E_POINTER;
                    break;
                }
                if (sourceXs[copy] == 0) {
                    D3D11_TEXTURE2D_DESC sourceDescription{};
                    D3D11_TEXTURE2D_DESC destinationDescription{};
                    wrapped11->GetDesc(&sourceDescription);
                    destinations[copy]->GetDesc(&destinationDescription);
                    if (sourceDescription.Width == destinationDescription.Width &&
                        sourceDescription.Height == destinationDescription.Height) {
                        d3d11Context->CopyResource(destinations[copy], wrapped11);
                        continue;
                    }
                }
                const D3D11_BOX sourceBox{
                    sourceXs[copy], 0, 0,
                    sourceXs[copy] + copyWidth, copyHeight, 1};
                d3d11Context->CopySubresourceRegion(
                    destinations[copy], 0, 0, 0, 0, wrapped11, 0, &sourceBox);
            }
        }
        if (SUCCEEDED(result)) {
            ID3D11Resource* resources[]{wrapped11};
            d3d11On12Device->ReleaseWrappedResources(resources, 1);
            pendingD3D9On12Copies.push_back({resource9, resource12});
            return true;
        }
        if (unwrapped) d3d9On12Device->ReturnUnderlyingResource(resource9, 0, nullptr, nullptr);
        if (resource12) resource12->Release();
        resource9->Release();
        if (!pendingD3D9On12Copies.empty()) FinalizeD3D9On12Copies();
        DisableD3D9On12Transfer("resource unwrap/copy", result);
        return false;
    }

    bool QueueD3D9On12SurfaceCopy(IDirect3DSurface9* source,
                                  ID3D11Texture2D* destination) {
        ID3D11Texture2D* destinations[]{destination};
        const uint32_t sourceXs[]{0};
        return QueueD3D9On12SurfaceCopies(source, destinations, sourceXs, 1, 0, 0);
    }

    void ShowStartupFailure(const std::string& stage, const std::string& error, const std::string& guidance) {
        if (startupFailureShown) return;
        startupFailureShown = true;

        std::wstring message = L"TrackMania VR could not start.\n\nStage: " + Utf16(stage) +
            L"\nError: " + Utf16(error);
        if (!guidance.empty()) message += L"\n\n" + Utf16(guidance);
        message += L"\n\nThe game will continue on the monitor without VR.\n\nFull diagnostics:\n" + LogFilePath();

        HWND owner = present.hDeviceWindow;
        if ((!owner || !IsWindow(owner)) && device) {
            D3DDEVICE_CREATION_PARAMETERS creation{};
            if (SUCCEEDED(device->GetCreationParameters(&creation))) owner = creation.hFocusWindow;
        }
        if (!owner || !IsWindow(owner)) owner = GetForegroundWindow();
        auto* dialog = new StartupFailureDialog{owner, message};
        HANDLE thread = CreateThread(
            nullptr, 0, &ShowStartupFailureDialog, dialog, 0, nullptr);
        if (thread) {
            CloseHandle(thread);
            return;
        }

        delete dialog;
        log::Warn("Could not create the VR-startup warning thread; showing the dialog without a game-window owner. Windows error=" +
            std::to_string(GetLastError()) + ".");
        MessageBoxW(nullptr, message.c_str(), L"TrackMania Forever OpenXR - VR startup failed",
            MB_OK | MB_ICONERROR | MB_TASKMODAL | MB_SETFOREGROUND | MB_TOPMOST);
        if (owner && IsWindow(owner)) {
            EnableWindow(owner, TRUE);
            SetForegroundWindow(owner);
        }
    }

    bool DisableAfterStartupFailure(const std::string& stage, const std::string& error,
                                    const std::string& guidance) {
        permanentlyDisabled = true;
        DestroyOpenXR();
        ShowStartupFailure(stage, error, guidance);
        return false;
    }

    std::string FileAccessFailureGuidance() const {
        if (enabledImplicitApiLayers.empty()) {
            return "OpenXR could not access or load a required file. No enabled Win32 implicit API layers were found, so repair or reinstall the active OpenXR runtime and inspect its own log.";
        }

        std::string guidance =
            "OpenXR could not load a required file. An enabled Win32 implicit OpenXR API layer is the likely cause. Disable, remove, or reinstall the listed layer, then relaunch the game. Registry DWORD 0 means enabled.\n\nEnabled layer";
        guidance += enabledImplicitApiLayers.size() == 1 ? ":\n" : "s:\n";
        constexpr size_t maximumDisplayedLayers = 4;
        const size_t displayedLayers = std::min(enabledImplicitApiLayers.size(), maximumDisplayedLayers);
        for (size_t index = 0; index < displayedLayers; ++index) {
            guidance += enabledImplicitApiLayers[index] + "\n";
        }
        if (enabledImplicitApiLayers.size() > displayedLayers) {
            guidance += "...and " + std::to_string(enabledImplicitApiLayers.size() - displayedLayers) +
                " more; see TMFOXR.log.\n";
        }
        return guidance;
    }

    void EndActiveFrameWithoutLayers() {
        if (!frameBegun || !endFrame) return;
        XrFrameEndInfo end{XR_TYPE_FRAME_END_INFO};
        end.displayTime = activeFrameState.predictedDisplayTime;
        end.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        endFrame(session, &end);
        frameBegun = false;
        activeViewsLocated = false;
        activeViews.clear();
    }

    static XrQuaternionf Normalize(const XrQuaternionf& value) {
        const float length = std::sqrt(value.x * value.x + value.y * value.y + value.z * value.z + value.w * value.w);
        if (length < 0.000001f) return {0.0f, 0.0f, 0.0f, 1.0f};
        return {value.x / length, value.y / length, value.z / length, value.w / length};
    }

    static XrQuaternionf Conjugate(const XrQuaternionf& value) {
        return {-value.x, -value.y, -value.z, value.w};
    }

    static XrQuaternionf Multiply(const XrQuaternionf& a, const XrQuaternionf& b) {
        return Normalize({
            a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
            a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
            a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z});
    }

    static XrVector3f Rotate(const XrQuaternionf& rotation, const XrVector3f& value) {
        const XrVector3f quaternion{rotation.x, rotation.y, rotation.z};
        const XrVector3f twiceCross{
            2.0f * (quaternion.y * value.z - quaternion.z * value.y),
            2.0f * (quaternion.z * value.x - quaternion.x * value.z),
            2.0f * (quaternion.x * value.y - quaternion.y * value.x)};
        return {
            value.x + rotation.w * twiceCross.x + quaternion.y * twiceCross.z - quaternion.z * twiceCross.y,
            value.y + rotation.w * twiceCross.y + quaternion.z * twiceCross.x - quaternion.x * twiceCross.z,
            value.z + rotation.w * twiceCross.z + quaternion.x * twiceCross.y - quaternion.y * twiceCross.x};
    }

    // OpenXR LOCAL space is gravity-aligned (+Y up). Keep only the heading of
    // the captured origin so a head that was tilted or rolled when tracking
    // started does not become the "level" reference for the whole session.
    static XrQuaternionf YawOnly(const XrQuaternionf& orientation) {
        XrVector3f forward = Rotate(orientation, {0.0f, 0.0f, -1.0f});
        float horizontal = std::sqrt(forward.x * forward.x + forward.z * forward.z);
        if (horizontal < 0.1f) {
            // Looking nearly straight up/down: the head's up vector points along
            // (or against) the facing direction instead.
            const XrVector3f up = Rotate(orientation, {0.0f, 1.0f, 0.0f});
            const float sign = forward.y < 0.0f ? 1.0f : -1.0f;
            forward = {up.x * sign, 0.0f, up.z * sign};
            horizontal = std::sqrt(forward.x * forward.x + forward.z * forward.z);
            if (horizontal < 0.000001f) return {0.0f, 0.0f, 0.0f, 1.0f};
        }
        const float yaw = std::atan2(-forward.x, -forward.z);
        return {0.0f, std::sin(yaw * 0.5f), 0.0f, std::cos(yaw * 0.5f)};
    }

    void UpdateHeadPose(const std::vector<XrView>& views, XrViewStateFlags flags, XrTime displayTime) {
        if (referenceSpaceChangePending && displayTime >= referenceSpaceChangeTime) {
            referenceSpaceChangePending = false;
            haveBaseHeadPose = false;
        }
        constexpr XrViewStateFlags requiredTracking =
            XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT;
        if (views.size() < 2 || (flags & requiredTracking) != requiredTracking) return;
        XrPosef center = views[0].pose;
        center.orientation = Normalize(center.orientation);
        center.position.x = (views[0].pose.position.x + views[1].pose.position.x) * 0.5f;
        center.position.y = (views[0].pose.position.y + views[1].pose.position.y) * 0.5f;
        center.position.z = (views[0].pose.position.z + views[1].pose.position.z) * 0.5f;
        if (!haveBaseHeadPose) {
            baseHeadPose.position = center.position;
            baseHeadPose.orientation = YawOnly(center.orientation);
            haveBaseHeadPose = true;
            log::Info("OpenXR head-pose origin captured; headset motion will now drive the stereo camera.");
        }
        const XrQuaternionf inverseBase = Conjugate(baseHeadPose.orientation);
        const XrQuaternionf relativeOrientation = Multiply(inverseBase, center.orientation);
        const XrVector3f delta{center.position.x - baseHeadPose.position.x,
                              center.position.y - baseHeadPose.position.y,
                              center.position.z - baseHeadPose.position.z};
        XrVector3f relativePosition = Rotate(inverseBase, delta);
        if (recenterOnTrackingJump &&
            std::sqrt(relativePosition.x * relativePosition.x + relativePosition.y * relativePosition.y +
                      relativePosition.z * relativePosition.z) > 0.5f) {
            // Some runtimes briefly report a valid zero position before switching
            // to their local-space headset height. Treat that as an origin update,
            // not a one-metre player movement.
            baseHeadPose.position = center.position;
            relativePosition = {};
            log::Warn("OpenXR local-space position origin jumped by more than 0.5 m; positional tracking was recentered.");
        }
        headPose.position[0] = relativePosition.x;
        headPose.position[1] = relativePosition.y;
        headPose.position[2] = relativePosition.z;
        headPose.orientation[0] = relativeOrientation.x;
        headPose.orientation[1] = relativeOrientation.y;
        headPose.orientation[2] = relativeOrientation.z;
        headPose.orientation[3] = relativeOrientation.w;
        ++headPose.sample;
        haveHeadPose = true;
    }

    void UpdateRenderConfiguration(const std::vector<XrView>& views) {
        if (views.size() < 2 || viewConfigs.size() < 2) return;
        for (uint32_t eye = 0; eye < 2; ++eye) {
            renderConfiguration.eyes[eye].width = viewConfigs[eye].recommendedImageRectWidth;
            renderConfiguration.eyes[eye].height = viewConfigs[eye].recommendedImageRectHeight;
            renderConfiguration.eyes[eye].angleLeft = views[eye].fov.angleLeft;
            renderConfiguration.eyes[eye].angleRight = views[eye].fov.angleRight;
            renderConfiguration.eyes[eye].angleDown = views[eye].fov.angleDown;
            renderConfiguration.eyes[eye].angleUp = views[eye].fov.angleUp;
        }
        ++renderConfiguration.sample;
        haveRenderConfiguration = true;
    }

    void DestroySwapchains() {
        if (destroySwapchain) for (auto swapchain : swapchains) destroySwapchain(swapchain);
        if (uiSwapchain != XR_NULL_HANDLE && destroySwapchain) destroySwapchain(uiSwapchain);
        if (laserSwapchain != XR_NULL_HANDLE && destroySwapchain) destroySwapchain(laserSwapchain);
        laserSwapchain = XR_NULL_HANDLE;
        laserImages.clear();
        laserImageReady = false;
        uiSwapchain = XR_NULL_HANDLE;
        uiImages.clear();
        swapchains.clear();
        images.clear();
        viewConfigs.clear();
    }

    void DestroyOpenXR() {
        EndActiveFrameWithoutLayers();
        DestroySwapchains();
        if (space != XR_NULL_HANDLE && destroySpace) destroySpace(space);
        space = XR_NULL_HANDLE;
        if (session != XR_NULL_HANDLE && destroySession) destroySession(session);
        session = XR_NULL_HANDLE;
        if (instance != XR_NULL_HANDLE && destroyInstance) destroyInstance(instance);
        instance = XR_NULL_HANDLE;
        if (loader) FreeLibrary(loader);
        loader = nullptr;
        if (readback) readback->Release();
        readback = nullptr;
        if (rightReadback) rightReadback->Release();
        rightReadback = nullptr;
        if (uiReadback) uiReadback->Release();
        uiReadback = nullptr;
        if (d3d9SharedReady) d3d9SharedReady->Release();
        d3d9SharedReady = nullptr;
        if (d3d11SharedCopyDone) d3d11SharedCopyDone->Release();
        d3d11SharedCopyDone = nullptr;
        if (leftEyeSharedTexture) leftEyeSharedTexture->Release();
        leftEyeSharedTexture = nullptr;
        if (rightEyeSharedTexture) rightEyeSharedTexture->Release();
        rightEyeSharedTexture = nullptr;
        if (uiSharedTexture) uiSharedTexture->Release();
        uiSharedTexture = nullptr;
        leftEyeOpenAttempted = nullptr;
        rightEyeOpenAttempted = nullptr;
        uiOpenAttempted = nullptr;
        ReleaseD3D9On12Bridge();
        if (d3d11Context) d3d11Context->Release();
        d3d11Context = nullptr;
        if (d3d11Device) d3d11Device->Release();
        d3d11Device = nullptr;
        // Actions belong to the destroyed instance.
        controllerActions = ControllerActions{};
        laser = LaserPointer{};  // its spaces belong to the destroyed session
        controllerInputReady = false;
        PublishNeutralControllers();
        sessionState = XR_SESSION_STATE_UNKNOWN;
        initialized = false;
        sessionRunning = false;
        haveBaseHeadPose = false;
        haveHeadPose = false;
        referenceSpaceChangePending = false;
        haveRenderConfiguration = false;
        haveLastPresentComplete = false;
        currentBetweenFrameValid = false;
        activeFrameState = XrFrameState{XR_TYPE_FRAME_STATE};
    }

    // Without this, Meta's 32-bit runtime crashes the process from a worker
    // thread during xrCreateSession; see meta_runtime_workaround.h.
    void ApplyMetaRuntimeWorkaround() {
        const unsigned redirected = HideThreadDescriptionFromMetaRuntime();
        if (!redirected || metaRuntimeWorkaroundLogged) return;
        metaRuntimeWorkaroundLogged = true;
        log::Info("Meta 32-bit OpenXR runtime detected; hid SetThreadDescription from " +
            std::to_string(redirected) +
            " runtime import slots to avoid its calling-convention crash in xrCreateSession.");
    }

    bool LoadFunctions() {
        const bool required = LoadProc(getProc, instance, "xrDestroyInstance", destroyInstance) &&
            LoadProc(getProc, instance, "xrGetInstanceProperties", getInstanceProperties) &&
            LoadProc(getProc, instance, "xrGetSystem", getSystem) &&
            LoadProc(getProc, instance, "xrGetD3D11GraphicsRequirementsKHR", getRequirements) &&
            LoadProc(getProc, instance, "xrCreateSession", createSession) &&
            LoadProc(getProc, instance, "xrDestroySession", destroySession) &&
            LoadProc(getProc, instance, "xrPollEvent", pollEvent) &&
            LoadProc(getProc, instance, "xrBeginSession", beginSession) &&
            LoadProc(getProc, instance, "xrEndSession", endSession) &&
            LoadProc(getProc, instance, "xrCreateReferenceSpace", createReferenceSpace) &&
            LoadProc(getProc, instance, "xrDestroySpace", destroySpace) &&
            LoadProc(getProc, instance, "xrEnumerateViewConfigurationViews", enumerateViews) &&
            LoadProc(getProc, instance, "xrWaitFrame", waitFrame) &&
            LoadProc(getProc, instance, "xrBeginFrame", beginFrame) &&
            LoadProc(getProc, instance, "xrEndFrame", endFrame) &&
            LoadProc(getProc, instance, "xrLocateViews", locateViews) &&
            LoadProc(getProc, instance, "xrEnumerateSwapchainFormats", enumerateSwapchainFormats) &&
            LoadProc(getProc, instance, "xrCreateSwapchain", createSwapchain) &&
            LoadProc(getProc, instance, "xrDestroySwapchain", destroySwapchain) &&
            LoadProc(getProc, instance, "xrEnumerateSwapchainImages", enumerateImages) &&
            LoadProc(getProc, instance, "xrAcquireSwapchainImage", acquireImage) &&
            LoadProc(getProc, instance, "xrWaitSwapchainImage", waitImage) &&
            LoadProc(getProc, instance, "xrReleaseSwapchainImage", releaseImage);
        if (!required) return false;
        return true;
    }

    bool LoadInputFunctions() {
        return LoadProc(getProc, instance, "xrStringToPath", stringToPath) &&
            LoadProc(getProc, instance, "xrPathToString", pathToString) &&
            LoadProc(getProc, instance, "xrCreateActionSet", createActionSet) &&
            LoadProc(getProc, instance, "xrCreateAction", createAction) &&
            LoadProc(getProc, instance, "xrSuggestInteractionProfileBindings", suggestBindings) &&
            LoadProc(getProc, instance, "xrAttachSessionActionSets", attachActionSets) &&
            LoadProc(getProc, instance, "xrSyncActions", syncActions) &&
            LoadProc(getProc, instance, "xrGetActionStateBoolean", getActionBoolean) &&
            LoadProc(getProc, instance, "xrGetActionStateFloat", getActionFloat) &&
            LoadProc(getProc, instance, "xrGetActionStateVector2f", getActionVector2f) &&
            LoadProc(getProc, instance, "xrGetCurrentInteractionProfile", getInteractionProfile);
    }

    bool LoadPointerFunctions() {
        return LoadProc(getProc, instance, "xrCreateActionSpace", createActionSpace) &&
            LoadProc(getProc, instance, "xrLocateSpace", locateSpace);
    }

    using SuggestedBinding = std::pair<XrAction, const char*>;

    // A profile the runtime rejects only loses that profile's bindings.
    bool SuggestProfile(const char* profile, const std::vector<SuggestedBinding>& bindings) {
        XrPath profilePath = XR_NULL_PATH;
        if (!Check(stringToPath(instance, profile, &profilePath), "xrStringToPath")) return false;
        std::vector<XrActionSuggestedBinding> suggested;
        for (const auto& [action, path] : bindings) {
            XrPath inputPath = XR_NULL_PATH;
            if (!Check(stringToPath(instance, path, &inputPath), "xrStringToPath")) return false;
            suggested.push_back({action, inputPath});
        }
        XrInteractionProfileSuggestedBinding info{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
        info.interactionProfile = profilePath;
        info.countSuggestedBindings = static_cast<uint32_t>(suggested.size());
        info.suggestedBindings = suggested.data();
        const XrResult result = suggestBindings(instance, &info);
        if (XR_FAILED(result)) {
            log::Warn(std::string("OpenXR rejected the suggested controller bindings for ") + profile + ": " +
                Result(result));
            return false;
        }
        return true;
    }

    void SuggestControllerBindings() {
        const auto& c = controllerActions;
        SuggestProfile("/interaction_profiles/oculus/touch_controller", {
            {c.aim[0], "/user/hand/left/input/aim/pose"},
            {c.aim[1], "/user/hand/right/input/aim/pose"},
            {c.leftStick, "/user/hand/left/input/thumbstick"},
            {c.rightStick, "/user/hand/right/input/thumbstick"},
            {c.leftTrigger, "/user/hand/left/input/trigger/value"},
            {c.rightTrigger, "/user/hand/right/input/trigger/value"},
            {c.leftGrip, "/user/hand/left/input/squeeze/value"},
            {c.rightGrip, "/user/hand/right/input/squeeze/value"},
            {c.a, "/user/hand/right/input/a/click"},
            {c.b, "/user/hand/right/input/b/click"},
            {c.x, "/user/hand/left/input/x/click"},
            {c.y, "/user/hand/left/input/y/click"},
            {c.menu, "/user/hand/left/input/menu/click"},
            {c.leftStickClick, "/user/hand/left/input/thumbstick/click"},
            {c.rightStickClick, "/user/hand/right/input/thumbstick/click"},
        });
        // Index has no menu button: the left B pauses and the left A changes camera.
        SuggestProfile("/interaction_profiles/valve/index_controller", {
            {c.aim[0], "/user/hand/left/input/aim/pose"},
            {c.aim[1], "/user/hand/right/input/aim/pose"},
            {c.leftStick, "/user/hand/left/input/thumbstick"},
            {c.rightStick, "/user/hand/right/input/thumbstick"},
            {c.leftTrigger, "/user/hand/left/input/trigger/value"},
            {c.rightTrigger, "/user/hand/right/input/trigger/value"},
            {c.leftGrip, "/user/hand/left/input/squeeze/value"},
            {c.rightGrip, "/user/hand/right/input/squeeze/value"},
            {c.a, "/user/hand/right/input/a/click"},
            {c.b, "/user/hand/right/input/b/click"},
            {c.y, "/user/hand/left/input/a/click"},
            {c.menu, "/user/hand/left/input/b/click"},
            {c.leftStickClick, "/user/hand/left/input/thumbstick/click"},
            {c.rightStickClick, "/user/hand/right/input/thumbstick/click"},
        });
        // Vive wands: trackpads act as sticks, the left grip changes camera.
        SuggestProfile("/interaction_profiles/htc/vive_controller", {
            {c.aim[0], "/user/hand/left/input/aim/pose"},
            {c.aim[1], "/user/hand/right/input/aim/pose"},
            {c.leftStick, "/user/hand/left/input/trackpad"},
            {c.rightStick, "/user/hand/right/input/trackpad"},
            {c.leftTrigger, "/user/hand/left/input/trigger/value"},
            {c.rightTrigger, "/user/hand/right/input/trigger/value"},
            {c.rightGrip, "/user/hand/right/input/squeeze/click"},
            {c.a, "/user/hand/right/input/trackpad/click"},
            {c.b, "/user/hand/right/input/menu/click"},
            {c.y, "/user/hand/left/input/squeeze/click"},
            {c.menu, "/user/hand/left/input/menu/click"},
            {c.leftStickClick, "/user/hand/left/input/trackpad/click"},
        });
    }

    void CreateControllerActions() {
        controllerInputReady = false;
        if (!LoadInputFunctions()) {
            log::Warn("The OpenXR runtime lacks the action functions; VR controllers will not control the game.");
            return;
        }
        XrActionSetCreateInfo setInfo{XR_TYPE_ACTION_SET_CREATE_INFO};
        std::strcpy(setInfo.actionSetName, "trackmania");
        std::strcpy(setInfo.localizedActionSetName, "TrackMania");
        if (!Check(createActionSet(instance, &setInfo, &controllerActions.set), "xrCreateActionSet")) return;
        const auto make = [&](XrAction& action, XrActionType type, const char* name, const char* label) {
            XrActionCreateInfo info{XR_TYPE_ACTION_CREATE_INFO};
            info.actionType = type;
            std::strncpy(info.actionName, name, XR_MAX_ACTION_NAME_SIZE - 1);
            std::strncpy(info.localizedActionName, label, XR_MAX_LOCALIZED_ACTION_NAME_SIZE - 1);
            return Check(createAction(controllerActions.set, &info, &action), "xrCreateAction");
        };
        auto& c = controllerActions;
        const bool created =
            make(c.leftStick, XR_ACTION_TYPE_VECTOR2F_INPUT, "left_stick", "Steer / menu navigation") &&
            make(c.rightStick, XR_ACTION_TYPE_VECTOR2F_INPUT, "right_stick", "Right stick") &&
            make(c.leftTrigger, XR_ACTION_TYPE_FLOAT_INPUT, "left_trigger", "Brake") &&
            make(c.rightTrigger, XR_ACTION_TYPE_FLOAT_INPUT, "right_trigger", "Accelerate") &&
            make(c.leftGrip, XR_ACTION_TYPE_FLOAT_INPUT, "left_grip", "Left grip") &&
            make(c.rightGrip, XR_ACTION_TYPE_FLOAT_INPUT, "right_grip", "Right grip") &&
            make(c.a, XR_ACTION_TYPE_BOOLEAN_INPUT, "button_a", "Respawn / confirm") &&
            make(c.b, XR_ACTION_TYPE_BOOLEAN_INPUT, "button_b", "Restart / back") &&
            make(c.x, XR_ACTION_TYPE_BOOLEAN_INPUT, "button_x", "Button X") &&
            make(c.y, XR_ACTION_TYPE_BOOLEAN_INPUT, "button_y", "Change camera") &&
            make(c.menu, XR_ACTION_TYPE_BOOLEAN_INPUT, "menu", "Pause") &&
            make(c.leftStickClick, XR_ACTION_TYPE_BOOLEAN_INPUT, "left_stick_click", "Left stick press") &&
            make(c.rightStickClick, XR_ACTION_TYPE_BOOLEAN_INPUT, "right_stick_click", "Right stick press") &&
            make(c.aim[0], XR_ACTION_TYPE_POSE_INPUT, "left_aim", "Left menu pointer") &&
            make(c.aim[1], XR_ACTION_TYPE_POSE_INPUT, "right_aim", "Right menu pointer");
        if (!created) return;
        SuggestControllerBindings();
        XrSessionActionSetsAttachInfo attach{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
        attach.countActionSets = 1;
        attach.actionSets = &controllerActions.set;
        if (!Check(attachActionSets(session, &attach), "xrAttachSessionActionSets")) return;
        controllerInputReady = true;
        if (LoadPointerFunctions()) {
            for (size_t hand = 0; hand < laser.spaces.size(); ++hand) {
                XrActionSpaceCreateInfo info{XR_TYPE_ACTION_SPACE_CREATE_INFO};
                info.action = c.aim[hand];
                info.poseInActionSpace.orientation.w = 1.0f;
                Check(createActionSpace(session, &info, &laser.spaces[hand]), "xrCreateActionSpace");
            }
        }
        log::Info("VR controller actions are attached to the OpenXR session.");
    }

    void LogInteractionProfiles() {
        if (!controllerInputReady) return;
        for (const char* hand : {"/user/hand/left", "/user/hand/right"}) {
            XrPath handPath = XR_NULL_PATH;
            if (XR_FAILED(stringToPath(instance, hand, &handPath))) continue;
            XrInteractionProfileState state{XR_TYPE_INTERACTION_PROFILE_STATE};
            if (XR_FAILED(getInteractionProfile(session, handPath, &state))) continue;
            std::string name = "none";
            if (state.interactionProfile != XR_NULL_PATH) {
                char buffer[XR_MAX_PATH_LENGTH]{};
                uint32_t length = 0;
                if (XR_SUCCEEDED(pathToString(instance, state.interactionProfile, sizeof(buffer), &length, buffer))) {
                    name = buffer;
                }
            }
            log::Info(std::string("OpenXR interaction profile for ") + hand + ": " + name + ".");
        }
    }

    void PublishNeutralControllers() {
        controllerButtons = 0;
        laser.triggerDown = {};
        laser.captured = {};
        laser.pointer.pressed = false;
        if (controllerNeutralPublished) return;
        controllerNeutralPublished = true;
        PublishControllerState({});
    }

    // A trigger pulled while its controller points at the menu clicks there, so
    // the game's buttons do not see it until it is released. A trigger that was
    // already held (accelerating into the pause menu) is not a click.
    void CapturePointerTriggers(ControllerState& state) {
        constexpr std::array<ControllerButton, 2> triggers{kLeftTrigger, kRightTrigger};
        for (uint32_t hand = 0; hand < triggers.size(); ++hand) {
            const bool down = state.Pressed(triggers[hand]);
            const bool pulled = down && !laser.triggerDown[hand];
            laser.triggerDown[hand] = down;
            if (!down) laser.captured[hand] = false;
            if (pulled && laser.onRegion[hand]) {
                laser.captured[hand] = true;
                // The other hand's click finishes before this one can start.
                if (!laser.captured[1 - hand]) {
                    if (laser.hand != hand) laser.pointer.active = false;  // no smoothing between hands
                    laser.hand = hand;
                    laser.holdingStill = true;
                    laser.pointer.pressed = true;
                    ++laser.pointer.presses;
                }
            }
            if (laser.captured[hand]) state.buttons &= ~(1u << triggers[hand]);
        }
        if (!laser.captured[laser.hand]) laser.pointer.pressed = false;
    }

    // The UI screen: two metres in front of the captured head-pose origin.
    XrPosef UiScreenPose() const {
        const XrVector3f offset = Rotate(baseHeadPose.orientation, {0.0f, 0.0f, -2.0f});
        return {baseHeadPose.orientation, {baseHeadPose.position.x + offset.x,
            baseHeadPose.position.y + offset.y, baseHeadPose.position.z + offset.z}};
    }

    XrExtent2Df UiScreenSize() const {
        return {1.6f, 1.6f * static_cast<float>(sourceHeight) / static_cast<float>(sourceWidth)};
    }

    // Points on the UI screen in its 0..1 coordinates, lifted towards the viewer.
    XrVector3f UiScreenPoint(float x, float y, float lift) const {
        const XrPosef pose = UiScreenPose();
        const XrExtent2Df size = UiScreenSize();
        const XrVector3f offset = Rotate(pose.orientation,
            {(x - 0.5f) * size.width, (0.5f - y) * size.height, lift});
        return {pose.position.x + offset.x, pose.position.y + offset.y, pose.position.z + offset.z};
    }

    // Finds where the controllers point on the UI screen, once per frame.
    void UpdateLaserPointer() {
        laser.onRegion = {};
        UiPointer& pointer = laser.pointer;
        if (!uiPointerRegion.enabled || !controllerInputReady || !sessionRunning ||
            sessionState != XR_SESSION_STATE_FOCUSED || !activeFrameState.shouldRender ||
            !haveBaseHeadPose || !sourceWidth || !sourceHeight) {
            pointer.active = false;
            return;
        }
        const XrPosef screen = UiScreenPose();
        const XrExtent2Df size = UiScreenSize();
        std::array<XrVector2f, 2> hits{};
        std::array<XrVector3f, 2> starts{};
        std::array<bool, 2> hit{};
        for (size_t hand = 0; hand < laser.spaces.size(); ++hand) {
            if (laser.spaces[hand] == XR_NULL_HANDLE) continue;
            XrSpaceLocation location{XR_TYPE_SPACE_LOCATION};
            constexpr XrSpaceLocationFlags required =
                XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
            if (XR_FAILED(locateSpace(laser.spaces[hand], space, activeFrameState.predictedDisplayTime, &location)) ||
                (location.locationFlags & required) != required) continue;
            const XrVector3f& position = location.pose.position;
            const XrVector3f forward = Rotate(Normalize(location.pose.orientation), {0.0f, 0.0f, -1.0f});
            // Intersect in the screen's own axes: it is the z = 0 plane, seen from +z.
            const XrQuaternionf toScreen = Conjugate(screen.orientation);
            const XrVector3f origin = Rotate(toScreen, {position.x - screen.position.x,
                position.y - screen.position.y, position.z - screen.position.z});
            const XrVector3f direction = Rotate(toScreen, forward);
            if (origin.z <= 0.0f || direction.z >= -0.01f) continue;
            const float distance = -origin.z / direction.z;
            hits[hand] = {(origin.x + direction.x * distance) / size.width + 0.5f,
                          0.5f - (origin.y + direction.y * distance) / size.height};
            // Start just ahead of the controller instead of inside it.
            const float gap = std::min(0.04f, distance * 0.5f);
            starts[hand] = {position.x + forward.x * gap, position.y + forward.y * gap, position.z + forward.z * gap};
            hit[hand] = true;
            const auto& region = uiPointerRegion;
            laser.onRegion[hand] = hits[hand].x >= region.left && hits[hand].x <= region.right &&
                hits[hand].y >= region.top && hits[hand].y <= region.bottom;
        }
        if (!pointer.pressed && !laser.onRegion[laser.hand] && laser.onRegion[1 - laser.hand]) {
            laser.hand = 1 - laser.hand;
            pointer.active = false;
        }
        const uint32_t hand = laser.hand;
        // A drag (scroll bars, sliders) may leave the region until released.
        if (!hit[hand] || !(laser.onRegion[hand] || pointer.pressed)) {
            pointer.active = false;
            return;
        }
        const float x = std::clamp(hits[hand].x, 0.0f, 1.0f);
        const float y = std::clamp(hits[hand].y, 0.0f, 1.0f);
        laser.start = starts[hand];
        const float elapsed = static_cast<float>(
            static_cast<double>(activeFrameState.predictedDisplayTime - laser.filterTime) / 1e9);
        laser.filterTime = activeFrameState.predictedDisplayTime;
        if (!pointer.active) {
            pointer.active = true;
            pointer.x = x;
            pointer.y = y;
            laser.filter.Reset(x, y);
            return;
        }
        // Pulling the trigger tips the controller; keep the click where it was aimed.
        if (!pointer.pressed || std::hypot(x - pointer.x, y - pointer.y) > 0.02f) laser.holdingStill = false;
        if (laser.holdingStill) {
            laser.filter.Reset(pointer.x, pointer.y);
            return;
        }
        laser.filter.Update(x, y, elapsed);
        pointer.x = laser.filter.X();
        pointer.y = laser.filter.Y();
    }

    // One small image holds the beam and the dot (normal and pressed).
    static constexpr int32_t kLaserImageWidth = 160;
    static constexpr int32_t kLaserImageHeight = 64;

    bool PrepareLaserImage() {
        if (laserImageReady) return true;
        if (laserSwapchain == XR_NULL_HANDLE || laserImages.empty()) return false;
        const bool srgb = colorSwapchainFormat == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
        std::vector<uint32_t> pixels(kLaserImageWidth * kLaserImageHeight);
        const auto put = [&](int32_t x, int32_t y, float red, float green, float blue, float alpha) {
            const auto channel = [&](float value) {
                value *= alpha;  // the layers blend premultiplied colour
                if (srgb) value = value <= 0.0031308f ? value * 12.92f : 1.055f * std::pow(value, 1.0f / 2.4f) - 0.055f;
                return static_cast<uint32_t>(std::lround(std::clamp(value, 0.0f, 1.0f) * 255.0f));
            };
            pixels[y * kLaserImageWidth + x] = static_cast<uint32_t>(std::lround(alpha * 255.0f)) << 24 |
                channel(red) << 16 | channel(green) << 8 | channel(blue);
        };
        for (int32_t y = 0; y < kLaserImageHeight; ++y) {
            // Beam, columns 0-31: soft edges, fading in from the controller (bottom).
            for (int32_t x = 0; x < 32; ++x) {
                const float across = std::clamp((14.0f - std::abs(static_cast<float>(x) - 15.5f)) / 8.0f, 0.0f, 1.0f);
                const float along = 1.0f - static_cast<float>(y) / static_cast<float>(kLaserImageHeight - 1);
                put(x, y, 0.35f, 0.75f, 1.0f, across * (0.25f + 0.6f * along));
            }
            // Dots, columns 32-95 and 96-159: a dark rim keeps them visible on bright menus.
            for (int32_t x = 32; x < kLaserImageWidth; ++x) {
                const bool pressed = x >= 96;
                const float radius = std::hypot(static_cast<float>(x - (pressed ? 96 : 32)) - 31.5f,
                                                static_cast<float>(y) - 31.5f);
                const float alpha = std::clamp(30.0f - radius, 0.0f, 1.0f);
                const float fill = std::clamp(22.0f - radius, 0.0f, 1.0f);
                put(x, y, (pressed ? 0.1f : 1.0f) * fill, (pressed ? 0.6f : 1.0f) * fill, fill, alpha);
            }
        }
        uint32_t index = 0;
        XrSwapchainImageAcquireInfo acquire{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
        XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
        wait.timeout = XR_INFINITE_DURATION;
        XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        if (!Check(acquireImage(laserSwapchain, &acquire, &index), "xrAcquireSwapchainImage(laser)") ||
            !Check(waitImage(laserSwapchain, &wait), "xrWaitSwapchainImage(laser)")) {
            destroySwapchain(laserSwapchain);
            laserSwapchain = XR_NULL_HANDLE;
            return false;
        }
        d3d11Context->UpdateSubresource(laserImages[index].texture, 0, nullptr, pixels.data(),
            kLaserImageWidth * sizeof(uint32_t), 0);
        d3d11Context->Flush();
        laserImageReady = Check(releaseImage(laserSwapchain, &release), "xrReleaseSwapchainImage(laser)");
        return laserImageReady;
    }

    // Fills the beam and dot layers for this frame. False when there is no laser.
    bool BuildLaserLayers(XrCompositionLayerQuad& beam, XrCompositionLayerQuad& dot) {
        const UiPointer& pointer = laser.pointer;
        if (!pointer.active || activeViews.size() < 2 || !PrepareLaserImage()) return false;
        const auto subtract = [](const XrVector3f& a, const XrVector3f& b) {
            return XrVector3f{a.x - b.x, a.y - b.y, a.z - b.z};
        };
        const auto cross = [](const XrVector3f& a, const XrVector3f& b) {
            return XrVector3f{a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
        };
        const auto length = [](const XrVector3f& a) { return std::sqrt(a.x * a.x + a.y * a.y + a.z * a.z); };
        const auto scale = [](const XrVector3f& a, float factor) {
            return XrVector3f{a.x * factor, a.y * factor, a.z * factor};
        };
        for (auto* quad : {&beam, &dot}) {
            quad->layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
            quad->space = space;
            quad->eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            quad->subImage.swapchain = laserSwapchain;
        }
        dot.pose = UiScreenPose();
        dot.pose.position = UiScreenPoint(pointer.x, pointer.y, 0.002f);
        const float dotSize = pointer.pressed ? 0.018f : 0.022f;
        dot.size = {dotSize, dotSize};
        dot.subImage.imageRect = {{pointer.pressed ? 96 : 32, 0}, {64, kLaserImageHeight}};

        // The beam is a thin strip along the ray (its +Y), turned to face the head.
        const XrVector3f end = dot.pose.position;
        const XrVector3f along = subtract(end, laser.start);
        const float beamLength = length(along);
        const XrVector3f middle = scale({laser.start.x + end.x, laser.start.y + end.y, laser.start.z + end.z}, 0.5f);
        const XrVector3f& left = activeViews[0].pose.position;
        const XrVector3f& right = activeViews[1].pose.position;
        const XrVector3f head = scale({left.x + right.x, left.y + right.y, left.z + right.z}, 0.5f);
        const XrVector3f side = cross(along, subtract(head, middle));
        const float sideLength = length(side);
        if (beamLength < 0.01f || sideLength < 0.0001f) return false;
        const XrVector3f axisY = scale(along, 1.0f / beamLength);
        const XrVector3f axisX = scale(side, 1.0f / sideLength);
        const XrVector3f axisZ = cross(axisX, axisY);
        beam.pose = {QuaternionFromAxes(axisX, axisY, axisZ), middle};
        beam.size = {0.006f, beamLength};
        beam.subImage.imageRect = {{0, 0}, {32, kLaserImageHeight}};
        return true;
    }

    static XrQuaternionf QuaternionFromAxes(const XrVector3f& x, const XrVector3f& y, const XrVector3f& z) {
        const float trace = x.x + y.y + z.z;
        if (trace > 0.0f) {
            const float s = 2.0f * std::sqrt(trace + 1.0f);
            return Normalize({(y.z - z.y) / s, (z.x - x.z) / s, (x.y - y.x) / s, 0.25f * s});
        }
        if (x.x > y.y && x.x > z.z) {
            const float s = 2.0f * std::sqrt(1.0f + x.x - y.y - z.z);
            return Normalize({0.25f * s, (y.x + x.y) / s, (z.x + x.z) / s, (y.z - z.y) / s});
        }
        if (y.y > z.z) {
            const float s = 2.0f * std::sqrt(1.0f + y.y - x.x - z.z);
            return Normalize({(y.x + x.y) / s, 0.25f * s, (z.y + y.z) / s, (z.x - x.z) / s});
        }
        const float s = 2.0f * std::sqrt(1.0f + z.z - x.x - y.y);
        return Normalize({(z.x + x.z) / s, (z.y + y.z) / s, 0.25f * s, (x.y - y.x) / s});
    }

    // Reads the controllers once per frame. OpenXR only delivers input while
    // the session is focused (not while the runtime's own menu is open).
    void UpdateControllers() {
        if (!controllerInputReady || !sessionRunning || sessionState != XR_SESSION_STATE_FOCUSED) {
            PublishNeutralControllers();
            return;
        }
        XrActiveActionSet active{controllerActions.set, XR_NULL_PATH};
        XrActionsSyncInfo sync{XR_TYPE_ACTIONS_SYNC_INFO};
        sync.countActiveActionSets = 1;
        sync.activeActionSets = &active;
        const XrResult syncResult = syncActions(session, &sync);
        if (syncResult != XR_SUCCESS) {
            if (XR_FAILED(syncResult) && !controllerSyncFailureLogged) {
                controllerSyncFailureLogged = true;
                log::Warn("xrSyncActions failed: " + Result(syncResult));
            }
            PublishNeutralControllers();
            return;
        }
        ControllerState state{};
        bool anyActive = false;
        const auto vector = [&](XrAction action, float (&out)[2]) {
            XrActionStateGetInfo info{XR_TYPE_ACTION_STATE_GET_INFO};
            info.action = action;
            XrActionStateVector2f value{XR_TYPE_ACTION_STATE_VECTOR2F};
            if (XR_FAILED(getActionVector2f(session, &info, &value)) || !value.isActive) return;
            anyActive = true;
            out[0] = std::clamp(value.currentState.x, -1.0f, 1.0f);
            out[1] = std::clamp(value.currentState.y, -1.0f, 1.0f);
        };
        const auto analog = [&](XrAction action) {
            XrActionStateGetInfo info{XR_TYPE_ACTION_STATE_GET_INFO};
            info.action = action;
            XrActionStateFloat value{XR_TYPE_ACTION_STATE_FLOAT};
            if (XR_FAILED(getActionFloat(session, &info, &value)) || !value.isActive) return 0.0f;
            anyActive = true;
            return value.currentState;
        };
        const auto pressed = [&](ControllerButton button, XrAction action) {
            XrActionStateGetInfo info{XR_TYPE_ACTION_STATE_GET_INFO};
            info.action = action;
            XrActionStateBoolean value{XR_TYPE_ACTION_STATE_BOOLEAN};
            if (XR_FAILED(getActionBoolean(session, &info, &value)) || !value.isActive) return;
            anyActive = true;
            if (value.currentState) state.buttons |= 1u << button;
        };
        // Analog inputs become buttons with hysteresis so a resting finger
        // near the threshold does not chatter.
        const auto threshold = [&](ControllerButton button, float value) {
            const bool wasDown = (controllerButtons >> button) & 1u;
            if (value >= (wasDown ? 0.25f : 0.4f)) state.buttons |= 1u << button;
        };
        const auto& c = controllerActions;
        vector(c.leftStick, state.leftStick);
        vector(c.rightStick, state.rightStick);
        threshold(kLeftTrigger, analog(c.leftTrigger));
        threshold(kRightTrigger, analog(c.rightTrigger));
        threshold(kLeftGrip, analog(c.leftGrip));
        threshold(kRightGrip, analog(c.rightGrip));
        pressed(kButtonA, c.a);
        pressed(kButtonB, c.b);
        pressed(kButtonX, c.x);
        pressed(kButtonY, c.y);
        pressed(kLeftMenu, c.menu);
        pressed(kLeftThumbstickPress, c.leftStickClick);
        pressed(kRightThumbstickPress, c.rightStickClick);
        if (!anyActive) {
            PublishNeutralControllers();
            return;
        }
        controllerButtons = state.buttons;
        CapturePointerTriggers(state);
        state.connected = true;
        controllerNeutralPublished = false;
        PublishControllerState(state);
        if (!controllerActiveLogged) {
            controllerActiveLogged = true;
            log::Info("VR controllers are active and control the game.");
        }
    }

    bool CreateD3D11Device(const XrGraphicsRequirementsD3D11KHR& requirements) {
        const D3D_FEATURE_LEVEL requested[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
            D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
        D3D_FEATURE_LEVEL acquired{};

        if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&d3d9On12Device)))) {
            HRESULT on12Result = d3d9On12Device->GetD3D12Device(IID_PPV_ARGS(&d3d12Device));
            if (SUCCEEDED(on12Result)) {
                const LUID gameAdapter = d3d12Device->GetAdapterLuid();
                if (std::memcmp(&gameAdapter, &requirements.adapterLuid, sizeof(LUID)) != 0) {
                    on12Result = DXGI_ERROR_UNSUPPORTED;
                    log::Warn("D3D9On12 and OpenXR selected different graphics adapters; retaining CPU readback.");
                }
            }
            if (SUCCEEDED(on12Result)) {
                D3D12_COMMAND_QUEUE_DESC queueDescription{};
                queueDescription.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
                on12Result = d3d12Device->CreateCommandQueue(
                    &queueDescription, IID_PPV_ARGS(&d3d12TransferQueue));
            }
            if (SUCCEEDED(on12Result)) {
                IUnknown* queues[]{d3d12TransferQueue};
                on12Result = D3D11On12CreateDevice(d3d12Device, 0, requested,
                    static_cast<UINT>(std::size(requested)), queues, 1, 0,
                    &d3d11Device, &d3d11Context, &acquired);
            }
            if (SUCCEEDED(on12Result)) {
                on12Result = d3d11Device->QueryInterface(IID_PPV_ARGS(&d3d11On12Device));
            }
            if (SUCCEEDED(on12Result)) {
                on12Result = d3d12Device->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                    IID_PPV_ARGS(&d3d12TransferFence));
            }
            if (SUCCEEDED(on12Result)) {
                pendingD3D9On12Copies.reserve(3);
                cachedD3D9On12Wrappers.reserve(3);
                log::Info("Created the OpenXR D3D11 bridge on TrackMania's D3D9On12 device; direct GPU eye transfer is active (feature level " +
                    std::to_string(acquired) + ").");
                return true;
            }
            log::Warn("Could not create the D3D11On12 OpenXR bridge; retaining the native D3D11 CPU-readback path. HRESULT=" +
                std::to_string(static_cast<long>(on12Result)) + ".");
            if (d3d11Context) d3d11Context->Release();
            d3d11Context = nullptr;
            if (d3d11Device) d3d11Device->Release();
            d3d11Device = nullptr;
            ReleaseD3D9On12Bridge();
        }

        IDXGIFactory1* factory = nullptr;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
            log::Error("CreateDXGIFactory1 failed while selecting the OpenXR-required adapter.");
            return false;
        }
        IDXGIAdapter1* matchingAdapter = nullptr;
        for (UINT index = 0; ; ++index) {
            IDXGIAdapter1* adapter = nullptr;
            if (factory->EnumAdapters1(index, &adapter) == DXGI_ERROR_NOT_FOUND) break;
            DXGI_ADAPTER_DESC1 description{};
            adapter->GetDesc1(&description);
            if (std::memcmp(&description.AdapterLuid, &requirements.adapterLuid, sizeof(LUID)) == 0) {
                matchingAdapter = adapter;
                break;
            }
            adapter->Release();
        }
        factory->Release();
        if (!matchingAdapter) {
            log::Error("The OpenXR runtime's graphics adapter LUID was not found by DXGI.");
            return false;
        }
        const HRESULT result = D3D11CreateDevice(matchingAdapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, requested,
            static_cast<UINT>(std::size(requested)), D3D11_SDK_VERSION, &d3d11Device, &acquired, &d3d11Context);
        matchingAdapter->Release();
        if (FAILED(result)) {
            log::Error("D3D11CreateDevice for OpenXR runtime adapter failed: HRESULT=" + std::to_string(static_cast<long>(result)));
            return false;
        }
        log::Info("Created D3D11 bridge device for the OpenXR runtime adapter (feature level " + std::to_string(acquired) + ").");
        return true;
    }

    bool DetermineSourceSize() {
        IDirect3DSurface9* surface = nullptr;
        const HRESULT result = device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &surface);
        if (FAILED(result)) {
            log::Error("GetBackBuffer during initialization failed: HRESULT=" + std::to_string(static_cast<long>(result)));
            return false;
        }
        D3DSURFACE_DESC description{};
        surface->GetDesc(&description);
        surface->Release();
        sourceWidth = description.Width;
        sourceHeight = description.Height;
        log::Info("TrackMania source frame is " + std::to_string(sourceWidth) + "x" + std::to_string(sourceHeight) + ".");
        return sourceWidth && sourceHeight;
    }

    bool CreateSwapchains() {
        uint32_t count = 0;
        XrViewConfigurationView templateView{XR_TYPE_VIEW_CONFIGURATION_VIEW};
        if (!Check(enumerateViews(instance, system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &count, nullptr), "xrEnumerateViewConfigurationViews(count)")) return false;
        if (count != 2) {
            log::Error("The runtime did not expose exactly two stereo views (got " + std::to_string(count) + ").");
            return false;
        }
        viewConfigs.assign(count, templateView);
        if (!Check(enumerateViews(instance, system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, count, &count, viewConfigs.data()), "xrEnumerateViewConfigurationViews(data)")) return false;
        uint32_t formatCount = 0;
        if (!Check(enumerateSwapchainFormats(session, 0, &formatCount, nullptr), "xrEnumerateSwapchainFormats(count)") || !formatCount) return false;
        std::vector<int64_t> supportedFormats(formatCount);
        if (!Check(enumerateSwapchainFormats(session, formatCount, &formatCount, supportedFormats.data()), "xrEnumerateSwapchainFormats(data)")) return false;
        constexpr int64_t preferredFormat = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
        constexpr int64_t fallbackFormat = DXGI_FORMAT_B8G8R8A8_UNORM;
        int64_t swapchainFormat = 0;
        if (std::find(supportedFormats.begin(), supportedFormats.end(), preferredFormat) != supportedFormats.end()) {
            swapchainFormat = preferredFormat;
            log::Info("OpenXR swapchains will use DXGI_FORMAT_B8G8R8A8_UNORM_SRGB so TrackMania's gamma-encoded backbuffer retains its desktop contrast.");
        } else if (std::find(supportedFormats.begin(), supportedFormats.end(), fallbackFormat) != supportedFormats.end()) {
            swapchainFormat = fallbackFormat;
            log::Warn("The OpenXR runtime does not support a BGRA sRGB swapchain; falling back to BGRA UNORM, which may look washed out.");
        } else {
            log::Error("The OpenXR runtime supports neither BGRA sRGB nor BGRA UNORM swapchains required by the D3D9 upload path.");
            return false;
        }
        swapchains.resize(count, XR_NULL_HANDLE);
        images.resize(count);
        for (uint32_t eye = 0; eye < count; ++eye) {
            const auto& config = viewConfigs[eye];
            XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
            info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
            info.format = swapchainFormat;
            info.sampleCount = 1;
            info.width = config.recommendedImageRectWidth;
            info.height = config.recommendedImageRectHeight;
            info.faceCount = 1;
            info.arraySize = 1;
            info.mipCount = 1;
            if (!Check(createSwapchain(session, &info, &swapchains[eye]), "xrCreateSwapchain")) return false;
            uint32_t imageCount = 0;
            if (!Check(enumerateImages(swapchains[eye], 0, &imageCount, nullptr), "xrEnumerateSwapchainImages(count)")) return false;
            images[eye].assign(imageCount, XrSwapchainImageD3D11KHR{XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
            auto* base = reinterpret_cast<XrSwapchainImageBaseHeader*>(images[eye].data());
            if (!Check(enumerateImages(swapchains[eye], imageCount, &imageCount, base), "xrEnumerateSwapchainImages(data)")) return false;
            log::Info("OpenXR eye " + std::to_string(eye) + " swapchain: " + std::to_string(info.width) + "x" + std::to_string(info.height) + ", " + std::to_string(imageCount) + " images.");
        }
        XrSwapchainCreateInfo uiInfo{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        uiInfo.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
        uiInfo.format = swapchainFormat;
        uiInfo.sampleCount = 1;
        uiInfo.width = sourceWidth;
        uiInfo.height = sourceHeight;
        uiInfo.faceCount = 1;
        uiInfo.arraySize = 1;
        uiInfo.mipCount = 1;
        if (!Check(createSwapchain(session, &uiInfo, &uiSwapchain), "xrCreateSwapchain(UI)")) return false;
        uint32_t uiImageCount = 0;
        if (!Check(enumerateImages(uiSwapchain, 0, &uiImageCount, nullptr), "xrEnumerateSwapchainImages(UI count)")) return false;
        uiImages.assign(uiImageCount, XrSwapchainImageD3D11KHR{XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
        auto* uiBase = reinterpret_cast<XrSwapchainImageBaseHeader*>(uiImages.data());
        if (!Check(enumerateImages(uiSwapchain, uiImageCount, &uiImageCount, uiBase), "xrEnumerateSwapchainImages(UI data)")) return false;
        log::Info("OpenXR virtual-screen UI swapchain: " + std::to_string(sourceWidth) + "x" +
            std::to_string(sourceHeight) + ", " + std::to_string(uiImageCount) + " images.");
        // Without its image the laser is not drawn, but pointing still works.
        colorSwapchainFormat = swapchainFormat;
        XrSwapchainCreateInfo laserInfo = uiInfo;
        laserInfo.width = kLaserImageWidth;
        laserInfo.height = kLaserImageHeight;
        uint32_t laserImageCount = 0;
        if (Check(createSwapchain(session, &laserInfo, &laserSwapchain), "xrCreateSwapchain(laser)") &&
            Check(enumerateImages(laserSwapchain, 0, &laserImageCount, nullptr), "xrEnumerateSwapchainImages(laser count)")) {
            laserImages.assign(laserImageCount, XrSwapchainImageD3D11KHR{XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
            if (!Check(enumerateImages(laserSwapchain, laserImageCount, &laserImageCount,
                    reinterpret_cast<XrSwapchainImageBaseHeader*>(laserImages.data())),
                    "xrEnumerateSwapchainImages(laser data)")) laserImages.clear();
        }
        return true;
    }

    bool Initialize() {
        if (initialized || permanentlyDisabled) return initialized;
        if (!device) return false;
        log::Info("Beginning OpenXR initialization; Direct3D 9 frames will be uploaded to a D3D11 bridge device.");
        enabledImplicitApiLayers = LogOpenXrDiscovery();
        const std::filesystem::path loaderPath = ModuleFilePath(L"openxr_loader.dll");
        loader = LoadLibraryW(loaderPath.c_str());
        if (!loader) {
            const DWORD error = GetLastError();
            const std::string detail = "Windows error " + std::to_string(error);
            const std::string guidance = error == ERROR_BAD_EXE_FORMAT ?
                "The OpenXR loader may be 64-bit. Install Win32/bin/openxr_loader.dll beside the TMFOXR module." :
                "Install Win32/bin/openxr_loader.dll beside the TMFOXR module.";
            log::Error("Could not load the Win32 OpenXR loader at " +
                Utf8(loaderPath.c_str()) + ". " + detail + ". " + guidance);
            return DisableAfterStartupFailure("loading the Win32 OpenXR loader", detail, guidance);
        }
        log::Info("Loaded OpenXR loader from " + ModulePath(loader) + ".");
        getProc = reinterpret_cast<PFN_xrGetInstanceProcAddr>(GetProcAddress(loader, "xrGetInstanceProcAddr"));
        createInstance = reinterpret_cast<PFN_xrCreateInstance>(GetProcAddress(loader, "xrCreateInstance"));
        enumerateExtensions = reinterpret_cast<PFN_xrEnumerateInstanceExtensionProperties>(GetProcAddress(loader, "xrEnumerateInstanceExtensionProperties"));
        if (!getProc || !createInstance || !enumerateExtensions) {
            log::Error("OpenXR loader is missing required global entry points.");
            return DisableAfterStartupFailure("validating the OpenXR loader", "required OpenXR functions are missing",
                "Replace openxr_loader.dll with the official Win32 Khronos loader supplied in the installation instructions.");
        }
        uint32_t extensionCount = 0;
        const XrResult enumerateResult = enumerateExtensions(nullptr, 0, &extensionCount, nullptr);
        if (!Check(enumerateResult, "xrEnumerateInstanceExtensionProperties(count)")) {
            std::string guidance = "See TMFOXR.log for the registered Win32 runtime path.";
            if (enumerateResult == XR_ERROR_RUNTIME_UNAVAILABLE) {
                guidance = "The Win32 OpenXR runtime is missing or could not be loaded. Select or reinstall a 32-bit-capable runtime; Virtual Desktop users should select VDXR.";
                log::Error(guidance);
            }
            return DisableAfterStartupFailure("finding the active Win32 OpenXR runtime", Result(enumerateResult), guidance);
        }
        log::Info("The active OpenXR runtime advertises " + std::to_string(extensionCount) + " instance extensions.");
        std::vector<XrExtensionProperties> extensions(extensionCount, XrExtensionProperties{XR_TYPE_EXTENSION_PROPERTIES});
        const XrResult extensionDataResult = enumerateExtensions(nullptr, extensionCount, &extensionCount, extensions.data());
        if (!Check(extensionDataResult, "xrEnumerateInstanceExtensionProperties(data)")) {
            return DisableAfterStartupFailure("reading OpenXR runtime capabilities", Result(extensionDataResult),
                "See TMFOXR.log for the selected Win32 runtime.");
        }
        bool d3d11Supported = false;
        for (const auto& extension : extensions) {
            if (std::strcmp(extension.extensionName, XR_KHR_D3D11_ENABLE_EXTENSION_NAME) == 0) d3d11Supported = true;
        }
        if (!d3d11Supported) {
            log::Error("The active OpenXR runtime does not offer XR_KHR_D3D11_enable. No VR frames will be submitted.");
            return DisableAfterStartupFailure("checking OpenXR graphics support", "XR_KHR_D3D11_enable is unavailable",
                "Select a Win32 OpenXR runtime with Direct3D 11 support, such as VDXR.");
        }
        const char* enabledExtensions[] = {XR_KHR_D3D11_ENABLE_EXTENSION_NAME};
        XrInstanceCreateInfo instanceInfo{XR_TYPE_INSTANCE_CREATE_INFO};
        std::strncpy(instanceInfo.applicationInfo.applicationName, "TrackMania Forever OpenXR", XR_MAX_APPLICATION_NAME_SIZE - 1);
        instanceInfo.applicationInfo.applicationVersion = 1;
        std::strncpy(instanceInfo.applicationInfo.engineName, "TMFOXR", XR_MAX_ENGINE_NAME_SIZE - 1);
        instanceInfo.applicationInfo.engineVersion = 1;
        // SteamVR and several other active runtimes still expose OpenXR 1.0 even
        // when paired with a newer loader. Requesting the minimum compatible API
        // version keeps the bridge usable with those runtimes.
        instanceInfo.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
        instanceInfo.enabledExtensionCount = 1;
        instanceInfo.enabledExtensionNames = enabledExtensions;
        const XrResult instanceResult = createInstance(&instanceInfo, &instance);
        if (!Check(instanceResult, "xrCreateInstance")) {
            if (instanceResult == XR_ERROR_FILE_ACCESS_ERROR) {
                const std::string guidance = FileAccessFailureGuidance();
                log::Error(guidance);
                return DisableAfterStartupFailure("creating the OpenXR instance", Result(instanceResult), guidance);
            }
            return DisableAfterStartupFailure("creating the OpenXR instance", Result(instanceResult),
                "Check that the selected Win32 OpenXR runtime is installed and running correctly.");
        }
        ApplyMetaRuntimeWorkaround();
        if (!LoadFunctions()) {
            return DisableAfterStartupFailure("loading OpenXR runtime functions", "a required OpenXR function is unavailable",
                "The selected runtime may be incompatible. See TMFOXR.log for the missing function.");
        }
        XrInstanceProperties instanceProperties{XR_TYPE_INSTANCE_PROPERTIES};
        if (Check(getInstanceProperties(instance, &instanceProperties), "xrGetInstanceProperties")) {
            log::Info("OpenXR runtime: " + std::string(instanceProperties.runtimeName) + " " +
                std::to_string(XR_VERSION_MAJOR(instanceProperties.runtimeVersion)) + "." +
                std::to_string(XR_VERSION_MINOR(instanceProperties.runtimeVersion)) + "." +
                std::to_string(XR_VERSION_PATCH(instanceProperties.runtimeVersion)) + ".");
        }
        XrSystemGetInfo systemInfo{XR_TYPE_SYSTEM_GET_INFO};
        systemInfo.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
        const XrResult systemResult = getSystem(instance, &systemInfo, &system);
        if (!Check(systemResult, "xrGetSystem")) {
            std::string guidance = "See TMFOXR.log for the runtime name and version.";
            if (systemResult == XR_ERROR_FORM_FACTOR_UNAVAILABLE) {
                guidance = "The runtime loaded, but it cannot see a headset. Connect through the runtime named in TMFOXR.log; VDXR requires Virtual Desktop and cannot see a Steam Link session.";
                log::Error(guidance);
            } else if (systemResult == XR_ERROR_FORM_FACTOR_UNSUPPORTED) {
                guidance = "The selected OpenXR runtime does not support head-mounted displays.";
                log::Error(guidance);
            }
            return DisableAfterStartupFailure("finding an OpenXR headset", Result(systemResult), guidance);
        }
        log::Info("The OpenXR runtime reported an available head-mounted display (system ID " +
            std::to_string(static_cast<uint64_t>(system)) + ").");
        XrGraphicsRequirementsD3D11KHR requirements{XR_TYPE_GRAPHICS_REQUIREMENTS_D3D11_KHR};
        const XrResult requirementsResult = getRequirements(instance, system, &requirements);
        if (!Check(requirementsResult, "xrGetD3D11GraphicsRequirementsKHR")) {
            return DisableAfterStartupFailure("querying OpenXR graphics requirements", Result(requirementsResult),
                "Update or reinstall the active OpenXR runtime and graphics driver.");
        }
        if (!CreateD3D11Device(requirements)) {
            return DisableAfterStartupFailure("creating the OpenXR Direct3D 11 bridge", "Direct3D device creation failed",
                "See TMFOXR.log for the graphics adapter or HRESULT failure.");
        }
        if (!DetermineSourceSize()) {
            return DisableAfterStartupFailure("reading TrackMania's backbuffer", "the Direct3D 9 backbuffer is unavailable",
                "Run the game windowed and disable antialiasing, then try again.");
        }
        XrGraphicsBindingD3D11KHR binding{XR_TYPE_GRAPHICS_BINDING_D3D11_KHR};
        binding.device = d3d11Device;
        XrSessionCreateInfo sessionInfo{XR_TYPE_SESSION_CREATE_INFO};
        sessionInfo.next = &binding;
        sessionInfo.systemId = system;
        // Again, for runtime modules loaded since the instance was created.
        ApplyMetaRuntimeWorkaround();
        const XrResult sessionResult = createSession(instance, &sessionInfo, &session);
        if (!Check(sessionResult, "xrCreateSession")) {
            return DisableAfterStartupFailure("creating the OpenXR headset session", Result(sessionResult),
                "Confirm the headset and game are using the same graphics adapter and OpenXR runtime.");
        }
        XrReferenceSpaceCreateInfo spaceInfo{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
        spaceInfo.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
        spaceInfo.poseInReferenceSpace.orientation.w = 1.0f;
        const XrResult spaceResult = createReferenceSpace(session, &spaceInfo, &space);
        if (!Check(spaceResult, "xrCreateReferenceSpace")) {
            return DisableAfterStartupFailure("creating the OpenXR tracking space", Result(spaceResult),
                "Restart the headset runtime and try again.");
        }
        CreateControllerActions();
        if (!CreateSwapchains()) {
            return DisableAfterStartupFailure("creating OpenXR eye images", "OpenXR swapchain creation failed",
                "See TMFOXR.log for the exact swapchain error and supported image formats.");
        }
        initialized = true;
        log::Info("OpenXR initialization completed. Waiting for runtime to report session READY.");
        return true;
    }

    void PollEvents() {
        XrEventDataBuffer event{XR_TYPE_EVENT_DATA_BUFFER};
        while (pollEvent && pollEvent(instance, &event) == XR_SUCCESS) {
            if (event.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
                const auto* changed = reinterpret_cast<const XrEventDataSessionStateChanged*>(&event);
                log::Info("OpenXR session state changed to " + std::to_string(static_cast<int>(changed->state)) + ".");
                sessionState = changed->state;
                if (changed->state == XR_SESSION_STATE_READY) {
                    XrSessionBeginInfo begin{XR_TYPE_SESSION_BEGIN_INFO};
                    begin.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                    sessionRunning = Check(beginSession(session, &begin), "xrBeginSession");
                } else if (changed->state == XR_SESSION_STATE_STOPPING) {
                    EndActiveFrameWithoutLayers();
                    endSession(session);
                    sessionRunning = false;
                } else if (changed->state == XR_SESSION_STATE_EXITING || changed->state == XR_SESSION_STATE_LOSS_PENDING) {
                    sessionRunning = false;
                    log::Warn("OpenXR runtime requested session exit/loss; presentation is paused until restart.");
                }
            } else if (event.type == XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING) {
                const auto* changed = reinterpret_cast<const XrEventDataReferenceSpaceChangePending*>(&event);
                if (changed->referenceSpaceType == XR_REFERENCE_SPACE_TYPE_LOCAL) {
                    // The user recentered from the runtime/headset menu. Recapture
                    // the origin once the new LOCAL space takes effect.
                    referenceSpaceChangePending = true;
                    referenceSpaceChangeTime = changed->changeTime;
                    log::Info("OpenXR LOCAL space recentered by the runtime; head-pose origin will be recaptured.");
                }
            } else if (event.type == XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED) {
                LogInteractionProfiles();
            }
            event = XrEventDataBuffer{XR_TYPE_EVENT_DATA_BUFFER};
        }
    }

    void BeginRenderFrame() {
        if (frameBegun) return;
        currentRuntimeWaitMilliseconds = 0.0;
        if (!Initialize()) return;
        PollEvents();
        UpdateControllers();
        if (!sessionRunning) return;
        XrFrameWaitInfo waitInfo{XR_TYPE_FRAME_WAIT_INFO};
        activeFrameState = XrFrameState{XR_TYPE_FRAME_STATE};
        const auto waitStart = std::chrono::steady_clock::now();
        if (!Check(waitFrame(session, &waitInfo, &activeFrameState), "xrWaitFrame")) return;
        const double runtimeWait = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - waitStart).count();
        currentRuntimeWaitMilliseconds = runtimeWait;
        runtimeWaitMilliseconds += runtimeWait;
        runtimeWaitMaxMilliseconds = std::max(runtimeWaitMaxMilliseconds, runtimeWait);
        ++runtimeWaitSamples;
        XrFrameBeginInfo begin{XR_TYPE_FRAME_BEGIN_INFO};
        if (!Check(beginFrame(session, &begin), "xrBeginFrame")) return;
        frameBegun = true;
        activeViewsLocated = false;
        activeViews.assign(swapchains.size(), XrView{XR_TYPE_VIEW});
        if (!activeFrameState.shouldRender) {
            UpdateLaserPointer();
            return;
        }
        XrViewLocateInfo locate{XR_TYPE_VIEW_LOCATE_INFO};
        locate.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        locate.displayTime = activeFrameState.predictedDisplayTime;
        locate.space = space;
        XrViewState viewState{XR_TYPE_VIEW_STATE};
        uint32_t viewCount = 0;
        if (Check(locateViews(session, &locate, &viewState, static_cast<uint32_t>(activeViews.size()),
                              &viewCount, activeViews.data()), "xrLocateViews") &&
            viewCount == swapchains.size()) {
            activeViewsLocated = true;
            UpdateHeadPose(activeViews, viewState.viewStateFlags, activeFrameState.predictedDisplayTime);
            UpdateRenderConfiguration(activeViews);
        }
        UpdateLaserPointer();
    }

    void Present() {
        ++frames;
        if (sceneSubmissionActive) {
            const double sceneSubmission = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - sceneSubmissionStart).count();
            currentSceneSubmissionMilliseconds = sceneSubmission;
            sceneSubmissionMilliseconds += sceneSubmission;
            sceneSubmissionMaxMilliseconds = std::max(sceneSubmissionMaxMilliseconds, sceneSubmission);
            ++sceneSubmissionSamples;
            sceneSubmissionActive = false;
        }
        if (frames % 180 == 0) {
            const auto diagnosticNow = std::chrono::steady_clock::now();
            const double diagnosticSeconds = std::chrono::duration<double>(diagnosticNow - diagnosticStartTime).count();
            const double applicationRate = diagnosticSeconds > 0.0 ?
                static_cast<double>(frames - diagnosticStartFrame) / diagnosticSeconds : 0.0;
            if (verboseDiagnostics) {
                log::Info("Stereo diagnostic: fixed-function transforms in last frame: view=" +
                    std::to_string(viewTransformsThisFrame) + ", projection=" + std::to_string(projectionTransformsThisFrame) +
                    (haveView ? "; view translation=(" + std::to_string(latestView._41) + "," + std::to_string(latestView._42) + "," + std::to_string(latestView._43) + ")" : "") +
                    (haveProjection ? "; last projection=(" + std::to_string(latestProjection._11) + "," + std::to_string(latestProjection._22) + "," + std::to_string(latestProjection._33) + "," + std::to_string(latestProjection._34) + ")" : "") +
                    "; perspective=" + std::to_string(perspectiveProjectionsThisFrame) +
                    ", draws=" + std::to_string(perspectiveDrawsThisFrame) + " (indexed=" + std::to_string(perspectiveIndexedDrawsThisFrame) + ")" +
                    (perspectiveProjectionsThisFrame ? "; perspective view translation=(" + std::to_string(latestPerspectiveView._41) + "," + std::to_string(latestPerspectiveView._42) + "," + std::to_string(latestPerspectiveView._43) +
                        "), projection=(" + std::to_string(latestPerspectiveProjection._11) + "," + std::to_string(latestPerspectiveProjection._22) + "," + std::to_string(latestPerspectiveProjection._33) + "," + std::to_string(latestPerspectiveProjection._34) + ")" : "") +
                    (havePerspectiveTarget ? "; perspective target=" + std::to_string(perspectiveTarget.Width) + "x" + std::to_string(perspectiveTarget.Height) + ", format=" + std::to_string(perspectiveTarget.Format) : ""));
            }
            if (transferSamples) {
                const double divisor = static_cast<double>(transferSamples);
                if (verboseDiagnostics) {
                    log::Info("OpenXR performance: Present=" + std::to_string(applicationRate) +
                        " Hz, runtime period=" +
                        std::to_string(frameBegun ? static_cast<double>(activeFrameState.predictedDisplayPeriod) / 1000000.0 : 0.0) +
                        " ms, transfer=" + std::to_string(transferMilliseconds / divisor) +
                        " ms (eye readback L/R=" + std::to_string(eyeReadbackMilliseconds[0] / divisor) + "/" +
                        std::to_string(eyeReadbackMilliseconds[1] / divisor) +
                        ", eye XR wait=" + std::to_string(eyeAcquireWaitMilliseconds / divisor) +
                        ", eye upload=" + std::to_string(eyeUploadMilliseconds / divisor) +
                        ", UI=" + std::to_string(uiTransferMilliseconds / divisor) +
                        ", sync/release=" + std::to_string(syncReleaseMilliseconds / divisor) +
                        "), xrEndFrame=" + std::to_string(endFrameSamples ?
                            endFrameMilliseconds / static_cast<double>(endFrameSamples) : 0.0) +
                        "/" + std::to_string(endFrameMaxMilliseconds) + " ms avg/max, runtime wait=" +
                        std::to_string(runtimeWaitSamples ?
                            runtimeWaitMilliseconds / static_cast<double>(runtimeWaitSamples) : 0.0) +
                        "/" + std::to_string(runtimeWaitMaxMilliseconds) + " ms avg/max, scene submit=" +
                        std::to_string(sceneSubmissionSamples ?
                            sceneSubmissionMilliseconds / static_cast<double>(sceneSubmissionSamples) : 0.0) +
                        "/" + std::to_string(sceneSubmissionMaxMilliseconds) +
                        " ms avg/max, transfer max=" + std::to_string(transferMaxMilliseconds) +
                        " ms, active app work=" + std::to_string(activeApplicationSamples ?
                            activeApplicationMilliseconds / static_cast<double>(activeApplicationSamples) : 0.0) +
                        "/" + std::to_string(activeApplicationMaxMilliseconds) +
                        " ms avg/max (between frames=" + std::to_string(activeApplicationSamples ?
                            betweenFrameMilliseconds / static_cast<double>(activeApplicationSamples) : 0.0) +
                        " ms, XR setup excluding wait=" + std::to_string(activeApplicationSamples ?
                            frameSetupMilliseconds / static_cast<double>(activeApplicationSamples) : 0.0) +
                        " ms), D3D9On12 wrappers reused/created=" +
                        std::to_string(d3d9On12WrapperCacheHits) + "/" +
                        std::to_string(d3d9On12WrapperCacheMisses) + " across " +
                        std::to_string(transferSamples) + " frames.");
                }
                transferMilliseconds = 0.0;
                eyeReadbackMilliseconds = {};
                eyeAcquireWaitMilliseconds = 0.0;
                eyeUploadMilliseconds = 0.0;
                uiTransferMilliseconds = 0.0;
                syncReleaseMilliseconds = 0.0;
                endFrameMilliseconds = 0.0;
                runtimeWaitMilliseconds = 0.0;
                sceneSubmissionMilliseconds = 0.0;
                transferMaxMilliseconds = 0.0;
                endFrameMaxMilliseconds = 0.0;
                runtimeWaitMaxMilliseconds = 0.0;
                sceneSubmissionMaxMilliseconds = 0.0;
                activeApplicationMilliseconds = 0.0;
                activeApplicationMaxMilliseconds = 0.0;
                betweenFrameMilliseconds = 0.0;
                frameSetupMilliseconds = 0.0;
                transferSamples = 0;
                endFrameSamples = 0;
                runtimeWaitSamples = 0;
                sceneSubmissionSamples = 0;
                activeApplicationSamples = 0;
                d3d9On12WrapperCacheHits = 0;
                d3d9On12WrapperCacheMisses = 0;
            }
            diagnosticStartTime = diagnosticNow;
            diagnosticStartFrame = frames;
        }
        viewTransformsThisFrame = 0;
        projectionTransformsThisFrame = 0;
        perspectiveProjectionsThisFrame = 0;
        perspectiveDrawsThisFrame = 0;
        perspectiveIndexedDrawsThisFrame = 0;
        havePerspectiveTarget = false;
        // BeginScene normally starts the OpenXR frame before TrackMania draws.
        // Retain a fallback for unusual paths which present without BeginScene.
        if (!frameBegun) BeginRenderFrame();
        if (!frameBegun) return;

        std::vector<XrCompositionLayerProjectionView> projectionViews;
        XrCompositionLayerProjection layer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        XrCompositionLayerQuad uiLayer{XR_TYPE_COMPOSITION_LAYER_QUAD};
        XrCompositionLayerQuad laserBeam{XR_TYPE_COMPOSITION_LAYER_QUAD};
        XrCompositionLayerQuad laserDot{XR_TYPE_COMPOSITION_LAYER_QUAD};
        std::array<const XrCompositionLayerBaseHeader*, 4> layers{};
        uint32_t layerCount = 0;
        const auto transferStart = std::chrono::steady_clock::now();
        if (activeFrameState.shouldRender && activeViewsLocated) {
            const uint32_t viewCount = static_cast<uint32_t>(activeViews.size());
                OpenSharedTexture(leftEyeSharedHandle, leftEyeOpenAttempted, leftEyeSharedTexture, "left-eye");
                OpenSharedTexture(rightEyeSharedHandle, rightEyeOpenAttempted, rightEyeSharedTexture, "right-eye");
                OpenSharedTexture(uiSharedHandle, uiOpenAttempted, uiSharedTexture, "UI");
                bool sharedProducerWaited = false;
                bool sharedProducerReady = false;
                bool sharedCopyIssued = false;
                bool d3d11TransferIssued = false;
                std::vector<XrSwapchain> acquiredSwapchains;
                auto ensureSharedProducerReady = [&]() {
                    if (!sharedProducerWaited) {
                        sharedProducerWaited = true;
                        sharedProducerReady = WaitForD3D9SharedProducer();
                    }
                    return sharedProducerReady;
                };
                IDirect3DSurface9* gameBackbuffer = nullptr;
                const HRESULT backBufferResult = device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &gameBackbuffer);
                if (SUCCEEDED(backBufferResult)) {
                    projectionViews.resize(viewCount);
                    const bool packedStereoSource = leftEyeSource &&
                        leftEyeSource == rightEyeSource &&
                        leftEyeSourceX != rightEyeSourceX;
                    std::array<ID3D11Texture2D*, 2> packedDestinations{};
                    std::array<uint32_t, 2> packedSourceXs{};
                    size_t packedCopyCount = 0;
                    auto uploadEye = [&](uint32_t eye, IDirect3DSurface9* source, IDirect3DSurface9*& eyeReadback,
                                         ID3D11Texture2D* sharedTexture, uint32_t sourceX) {
                        if (!source) return false;
                        D3DSURFACE_DESC sourceDescription{};
                        if (FAILED(source->GetDesc(&sourceDescription))) return false;
                        const uint32_t eyeWidth = viewConfigs[eye].recommendedImageRectWidth;
                        const uint32_t eyeHeight = viewConfigs[eye].recommendedImageRectHeight;
                        if (sourceDescription.Width < sourceX + eyeWidth ||
                            sourceDescription.Height != viewConfigs[eye].recommendedImageRectHeight) {
                            return false;
                        }
                        const bool useSharedTexture = sharedTexture && ensureSharedProducerReady();
                        const bool useD3D9On12 = !useSharedTexture && d3d9On12Device &&
                            d3d11On12Device && !d3d9On12TransferDisabled;
                        D3DLOCKED_RECT locked{};
                        if (!useSharedTexture && !useD3D9On12 && eyeReadback) {
                            D3DSURFACE_DESC readbackDescription{};
                            if (FAILED(eyeReadback->GetDesc(&readbackDescription)) ||
                                readbackDescription.Width != sourceDescription.Width ||
                                readbackDescription.Height != sourceDescription.Height ||
                                readbackDescription.Format != sourceDescription.Format) {
                                eyeReadback->Release();
                                eyeReadback = nullptr;
                            }
                        }
                        if (!useSharedTexture && !useD3D9On12 && !eyeReadback) {
                            const HRESULT create = device->CreateOffscreenPlainSurface(sourceDescription.Width, sourceDescription.Height,
                                sourceDescription.Format,
                                D3DPOOL_SYSTEMMEM, &eyeReadback, nullptr);
                            if (FAILED(create)) {
                                log::Error("Could not create D3D9 system-memory readback surface: HRESULT=" + std::to_string(static_cast<long>(create)));
                                return false;
                            }
                        }
                        if (!useSharedTexture && !useD3D9On12) {
                            const auto readbackStart = std::chrono::steady_clock::now();
                            const HRESULT read = device->GetRenderTargetData(source, eyeReadback);
                            const HRESULT lock = SUCCEEDED(read) ? eyeReadback->LockRect(&locked, nullptr, D3DLOCK_READONLY) : read;
                            eyeReadbackMilliseconds[eye] += std::chrono::duration<double, std::milli>(
                                std::chrono::steady_clock::now() - readbackStart).count();
                            if (FAILED(lock)) {
                                if (!copyFailureLogged) log::Error("D3D9 readback/lock failed. Disable MSAA in TrackMania if it is enabled. HRESULT=" + std::to_string(static_cast<long>(lock)));
                                copyFailureLogged = true;
                                return false;
                            }
                        }
                        uint32_t imageIndex = 0;
                        XrSwapchainImageAcquireInfo acquire{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
                        XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
                        wait.timeout = XR_INFINITE_DURATION;
                        const auto acquireStart = std::chrono::steady_clock::now();
                        const bool acquired = Check(acquireImage(swapchains[eye], &acquire, &imageIndex), "xrAcquireSwapchainImage") &&
                            Check(waitImage(swapchains[eye], &wait), "xrWaitSwapchainImage");
                        eyeAcquireWaitMilliseconds += std::chrono::duration<double, std::milli>(
                            std::chrono::steady_clock::now() - acquireStart).count();
                        if (acquired) {
                            acquiredSwapchains.push_back(swapchains[eye]);
                            const auto uploadStart = std::chrono::steady_clock::now();
                            if (useSharedTexture) {
                                if (sourceX == 0 && sourceDescription.Width == eyeWidth) {
                                    d3d11Context->CopyResource(images[eye][imageIndex].texture, sharedTexture);
                                } else {
                                    const D3D11_BOX sourceBox{
                                        sourceX, 0, 0, sourceX + eyeWidth, eyeHeight, 1};
                                    d3d11Context->CopySubresourceRegion(
                                        images[eye][imageIndex].texture, 0, 0, 0, 0,
                                        sharedTexture, 0, &sourceBox);
                                }
                                sharedCopyIssued = true;
                            } else if (useD3D9On12) {
                                if (packedStereoSource) {
                                    packedDestinations[packedCopyCount] = images[eye][imageIndex].texture;
                                    packedSourceXs[packedCopyCount] = sourceX;
                                    ++packedCopyCount;
                                } else if (!QueueD3D9On12SurfaceCopy(
                                               source, images[eye][imageIndex].texture)) {
                                    return false;
                                }
                            } else {
                                constexpr uint32_t bytesPerPixel = 4;
                                const auto* pixels = static_cast<const uint8_t*>(locked.pBits) +
                                    static_cast<size_t>(sourceX) * bytesPerPixel;
                                d3d11Context->UpdateSubresource(
                                    images[eye][imageIndex].texture, 0, nullptr,
                                    pixels, locked.Pitch, 0);
                            }
                            eyeUploadMilliseconds += std::chrono::duration<double, std::milli>(
                                std::chrono::steady_clock::now() - uploadStart).count();
                            d3d11TransferIssued = true;
                            projectionViews[eye] = XrCompositionLayerProjectionView{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
                            projectionViews[eye].pose = activeViews[eye].pose;
                            projectionViews[eye].fov = activeViews[eye].fov;
                            projectionViews[eye].subImage.swapchain = swapchains[eye];
                            projectionViews[eye].subImage.imageRect.extent.width = static_cast<int32_t>(eyeWidth);
                            projectionViews[eye].subImage.imageRect.extent.height = static_cast<int32_t>(eyeHeight);
                        }
                        if (!useSharedTexture && !useD3D9On12) eyeReadback->UnlockRect();
                        if (verboseDiagnostics && eye == 1 && frames % 180 == 0) {
                            if (useSharedTexture) {
                                log::Info("Stereo frame transfer is using shared GPU textures (no D3D9 CPU readback).");
                            } else if (useD3D9On12) {
                                log::Info("Stereo frame transfer is using the D3D9On12 direct-GPU path (no CPU readback).");
                            } else {
                                log::Info("Stereo frame transfer is using separate full-resolution D3D9 eye readbacks.");
                            }
                        }
                        return acquired;
                    };
                    IDirect3DSurface9* leftSource = leftEyeSource ? leftEyeSource : gameBackbuffer;
                    bool allEyesUploaded = uploadEye(
                        0, leftSource, readback, leftEyeSharedTexture, leftEyeSourceX) &&
                        uploadEye(1, rightEyeSource, rightReadback,
                                  rightEyeSharedTexture, rightEyeSourceX);
                    if (allEyesUploaded && packedCopyCount != 0) {
                        allEyesUploaded = QueueD3D9On12SurfaceCopies(
                            leftSource, packedDestinations.data(), packedSourceXs.data(),
                            packedCopyCount, viewConfigs[0].recommendedImageRectWidth,
                            viewConfigs[0].recommendedImageRectHeight);
                    }
                    if (!allEyesUploaded) projectionViews.clear();
                    gameBackbuffer->Release();
                    layer.space = space;
                    layer.viewCount = static_cast<uint32_t>(projectionViews.size());
                    layer.views = projectionViews.data();
                    if (!projectionViews.empty()) {
                        layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&layer);
                    }
                } else if (!copyFailureLogged) {
                    log::Error("GetBackBuffer failed: HRESULT=" + std::to_string(static_cast<long>(backBufferResult)));
                    copyFailureLogged = true;
                }
            if (uiSource && uiSwapchain != XR_NULL_HANDLE && haveBaseHeadPose) {
                const auto uiTransferStart = std::chrono::steady_clock::now();
                D3DSURFACE_DESC description{};
                if (SUCCEEDED(uiSource->GetDesc(&description)) && description.Width == sourceWidth &&
                    description.Height == sourceHeight) {
                    OpenSharedTexture(uiSharedHandle, uiOpenAttempted, uiSharedTexture, "UI");
                    const bool useSharedUi = uiSharedTexture && ensureSharedProducerReady();
                    const bool useD3D9On12Ui = !useSharedUi && d3d9On12Device &&
                        d3d11On12Device && !d3d9On12TransferDisabled;
                    if (!useSharedUi && !useD3D9On12Ui && uiReadback) {
                        D3DSURFACE_DESC readbackDescription{};
                        if (FAILED(uiReadback->GetDesc(&readbackDescription)) ||
                            readbackDescription.Width != description.Width ||
                            readbackDescription.Height != description.Height ||
                            readbackDescription.Format != description.Format) {
                            uiReadback->Release();
                            uiReadback = nullptr;
                        }
                    }
                    if (!useSharedUi && !useD3D9On12Ui && !uiReadback) {
                        device->CreateOffscreenPlainSurface(description.Width, description.Height, description.Format,
                            D3DPOOL_SYSTEMMEM, &uiReadback, nullptr);
                    }
                    D3DLOCKED_RECT locked{};
                    const HRESULT read = (useSharedUi || useD3D9On12Ui) ? S_OK :
                        (uiReadback ? device->GetRenderTargetData(uiSource, uiReadback) : E_FAIL);
                    const HRESULT lock = (useSharedUi || useD3D9On12Ui) ? S_OK :
                        (SUCCEEDED(read) ? uiReadback->LockRect(&locked, nullptr, D3DLOCK_READONLY) : read);
                    if (SUCCEEDED(lock)) {
                        uint32_t imageIndex = 0;
                        XrSwapchainImageAcquireInfo acquire{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
                        XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
                        wait.timeout = XR_INFINITE_DURATION;
                        if (Check(acquireImage(uiSwapchain, &acquire, &imageIndex), "xrAcquireSwapchainImage(UI)") &&
                            Check(waitImage(uiSwapchain, &wait), "xrWaitSwapchainImage(UI)")) {
                            acquiredSwapchains.push_back(uiSwapchain);
                            bool uiCopied = true;
                            if (useSharedUi) {
                                d3d11Context->CopyResource(uiImages[imageIndex].texture, uiSharedTexture);
                                sharedCopyIssued = true;
                            } else if (useD3D9On12Ui) {
                                uiCopied = QueueD3D9On12SurfaceCopy(uiSource, uiImages[imageIndex].texture);
                            } else {
                                d3d11Context->UpdateSubresource(uiImages[imageIndex].texture, 0, nullptr,
                                    locked.pBits, locked.Pitch, 0);
                            }
                            if (uiCopied) {
                                d3d11TransferIssued = true;
                                uiLayer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                                uiLayer.space = space;
                                uiLayer.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                                uiLayer.pose = UiScreenPose();
                                uiLayer.size = UiScreenSize();
                                uiLayer.subImage.swapchain = uiSwapchain;
                                uiLayer.subImage.imageRect.extent.width = static_cast<int32_t>(sourceWidth);
                                uiLayer.subImage.imageRect.extent.height = static_cast<int32_t>(sourceHeight);
                                layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&uiLayer);
                                if (BuildLaserLayers(laserBeam, laserDot)) {
                                    layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&laserBeam);
                                    layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&laserDot);
                                }
                            }
                        }
                        if (!useSharedUi && !useD3D9On12Ui) uiReadback->UnlockRect();
                    } else if (!copyFailureLogged) {
                        log::Error("D3D9 UI readback/lock failed: HRESULT=" + std::to_string(static_cast<long>(lock)));
                        copyFailureLogged = true;
                    }
                }
                uiTransferMilliseconds += std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - uiTransferStart).count();
            }
            const auto syncReleaseStart = std::chrono::steady_clock::now();
            const bool submittedD3D9On12Batch = !pendingD3D9On12Copies.empty();
            FinalizeD3D9On12Copies();
            if (d3d11TransferIssued) {
                if (sharedCopyIssued) WaitForD3D11SharedConsumer();
                else if (!submittedD3D9On12Batch) d3d11Context->Flush();
            }
            XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
            for (const XrSwapchain acquiredSwapchain : acquiredSwapchains) {
                Check(releaseImage(acquiredSwapchain, &release), "xrReleaseSwapchainImage");
            }
            syncReleaseMilliseconds += std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - syncReleaseStart).count();
        }
        const double transfer = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - transferStart).count();
        transferMilliseconds += transfer;
        transferMaxMilliseconds = std::max(transferMaxMilliseconds, transfer);
        ++transferSamples;
        XrFrameEndInfo end{XR_TYPE_FRAME_END_INFO};
        end.displayTime = activeFrameState.predictedDisplayTime;
        end.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        end.layerCount = layerCount;
        end.layers = layerCount ? layers.data() : nullptr;
        const auto endFrameStart = std::chrono::steady_clock::now();
        Check(endFrame(session, &end), "xrEndFrame");
        const double endFrameDuration = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - endFrameStart).count();
        endFrameMilliseconds += endFrameDuration;
        endFrameMaxMilliseconds = std::max(endFrameMaxMilliseconds, endFrameDuration);
        ++endFrameSamples;
        if (currentBetweenFrameValid) {
            const double activeApplication = currentBetweenFrameMilliseconds +
                currentFrameSetupMilliseconds + currentSceneSubmissionMilliseconds +
                transfer + endFrameDuration;
            activeApplicationMilliseconds += activeApplication;
            activeApplicationMaxMilliseconds = std::max(
                activeApplicationMaxMilliseconds, activeApplication);
            betweenFrameMilliseconds += currentBetweenFrameMilliseconds;
            frameSetupMilliseconds += currentFrameSetupMilliseconds;
            ++activeApplicationSamples;
        }
        lastPresentComplete = std::chrono::steady_clock::now();
        haveLastPresentComplete = true;
        frameBegun = false;
        activeViewsLocated = false;
        activeViews.clear();
    }
};

VrBridge& VrBridge::Instance() { static VrBridge bridge; return bridge; }
VrBridge::~VrBridge() { Shutdown(); }

void VrBridge::OnDeviceCreated(IDirect3DDevice9* device, const D3DPRESENT_PARAMETERS& parameters) {
    if (!impl_) impl_ = new Impl;
    std::scoped_lock lock(impl_->mutex);
    if (impl_->device) impl_->device->Release();
    impl_->device = device;
    impl_->device->AddRef();
    impl_->present = parameters;
}

bool VrBridge::TryInitialize() {
    if (!impl_) return false;
    std::scoped_lock lock(impl_->mutex);
    return impl_->Initialize();
}

void VrBridge::OnBeginScene() {
    if (!impl_) return;
    std::scoped_lock lock(impl_->mutex);
    const auto beginSceneStart = std::chrono::steady_clock::now();
    impl_->currentBetweenFrameValid = impl_->haveLastPresentComplete;
    impl_->currentBetweenFrameMilliseconds = impl_->haveLastPresentComplete ?
        std::chrono::duration<double, std::milli>(
            beginSceneStart - impl_->lastPresentComplete).count() : 0.0;
    impl_->BeginRenderFrame();
    impl_->currentFrameSetupMilliseconds = std::max(0.0,
        std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - beginSceneStart).count() -
        impl_->currentRuntimeWaitMilliseconds);
    impl_->sceneSubmissionStart = std::chrono::steady_clock::now();
    impl_->currentSceneSubmissionMilliseconds = 0.0;
    impl_->sceneSubmissionActive = true;
}

void VrBridge::OnBeforePresent(IDirect3DDevice9*) {
    if (!impl_) return;
    std::scoped_lock lock(impl_->mutex);
    impl_->Present();
    impl_->PresentDesktop();
}

void VrBridge::OnBeforeReset() {
    if (!impl_) return;
    std::scoped_lock lock(impl_->mutex);
    impl_->DestroyOpenXR();
    log::Info("OpenXR session and bridge resources released for device reset.");
}

void VrBridge::OnTransform(D3DTRANSFORMSTATETYPE state, const D3DMATRIX& matrix) {
    if (!impl_) return;
    std::scoped_lock lock(impl_->mutex);
    if (state == D3DTS_VIEW) {
        ++impl_->viewTransformsThisFrame;
        impl_->latestView = matrix;
        impl_->haveView = true;
    } else if (state == D3DTS_PROJECTION) {
        ++impl_->projectionTransformsThisFrame;
        impl_->latestProjection = matrix;
        impl_->haveProjection = true;
        // D3D9 left/right-handed perspective matrices put +/-1 in _34. UI
        // orthographic projections leave it at zero, so they are not camera candidates.
        if (std::abs(matrix._34) > 0.5f) {
            ++impl_->perspectiveProjectionsThisFrame;
            impl_->latestPerspectiveProjection = matrix;
            impl_->latestPerspectiveView = impl_->latestView;
            impl_->perspectiveProjectionActive = true;
        } else {
            impl_->perspectiveProjectionActive = false;
        }
    }
}

void VrBridge::OnGameProjection(const D3DMATRIX& matrix) {
    if (!impl_) return;
    std::scoped_lock lock(impl_->mutex);
    if (std::abs(matrix._11) < 0.001f || std::abs(matrix._22) < 0.001f) return;
    const float horizontalHalfAngle = std::atan(1.0f / std::abs(matrix._11));
    const float verticalHalfAngle = std::atan(1.0f / std::abs(matrix._22));
    impl_->gameFov.angleLeft = -horizontalHalfAngle;
    impl_->gameFov.angleRight = horizontalHalfAngle;
    impl_->gameFov.angleDown = -verticalHalfAngle;
    impl_->gameFov.angleUp = verticalHalfAngle;
    impl_->haveGameFov = true;
}

void VrBridge::SetRightEyeSurface(IDirect3DSurface9* surface, HANDLE sharedHandle,
                                  uint32_t sourceX) {
    if (!impl_) impl_ = new Impl;
    std::scoped_lock lock(impl_->mutex);
    if (impl_->rightEyeSource != surface || impl_->rightEyeSharedHandle != sharedHandle ||
        impl_->rightEyeSourceX != sourceX) {
        if (surface) surface->AddRef();
        if (impl_->rightEyeSource) impl_->rightEyeSource->Release();
        impl_->rightEyeSource = surface;
        impl_->rightEyeSharedHandle = sharedHandle;
        impl_->rightEyeSourceX = sourceX;
        impl_->rightEyeOpenAttempted = nullptr;
        if (impl_->rightEyeSharedTexture) impl_->rightEyeSharedTexture->Release();
        impl_->rightEyeSharedTexture = nullptr;
        log::Info(surface ? "Right-eye native stereo source changed." : "Right-eye native stereo source detached.");
    }
    impl_->OpenSharedTexture(sharedHandle, impl_->rightEyeOpenAttempted, impl_->rightEyeSharedTexture, "right-eye");
}

void VrBridge::SetLeftEyeSurface(IDirect3DSurface9* surface, HANDLE sharedHandle,
                                 uint32_t sourceX) {
    if (!impl_) impl_ = new Impl;
    std::scoped_lock lock(impl_->mutex);
    if (impl_->leftEyeSource != surface || impl_->leftEyeSharedHandle != sharedHandle ||
        impl_->leftEyeSourceX != sourceX) {
        if (surface) surface->AddRef();
        if (impl_->leftEyeSource) impl_->leftEyeSource->Release();
        impl_->leftEyeSource = surface;
        impl_->leftEyeSharedHandle = sharedHandle;
        impl_->leftEyeSourceX = sourceX;
        impl_->leftEyeOpenAttempted = nullptr;
        if (impl_->leftEyeSharedTexture) impl_->leftEyeSharedTexture->Release();
        impl_->leftEyeSharedTexture = nullptr;
        log::Info(surface ? "Left-eye tracked stereo source changed." : "Left-eye tracked stereo source detached.");
    }
    impl_->OpenSharedTexture(sharedHandle, impl_->leftEyeOpenAttempted, impl_->leftEyeSharedTexture, "left-eye");
}

void VrBridge::SetUiSurface(IDirect3DSurface9* surface, HANDLE sharedHandle) {
    if (!impl_) impl_ = new Impl;
    std::scoped_lock lock(impl_->mutex);
    if (impl_->uiSource != surface || impl_->uiSharedHandle != sharedHandle) {
        if (surface) surface->AddRef();
        if (impl_->uiSource) impl_->uiSource->Release();
        impl_->uiSource = surface;
        impl_->uiSharedHandle = sharedHandle;
        impl_->uiOpenAttempted = nullptr;
        if (impl_->uiSharedTexture) impl_->uiSharedTexture->Release();
        impl_->uiSharedTexture = nullptr;
    }
    impl_->OpenSharedTexture(sharedHandle, impl_->uiOpenAttempted, impl_->uiSharedTexture, "UI");
}

bool VrBridge::GetHeadPose(HeadPose& pose) {
    if (!impl_) return false;
    std::scoped_lock lock(impl_->mutex);
    if (!impl_->haveHeadPose) return false;
    pose = impl_->headPose;
    return true;
}

bool VrBridge::GetRenderConfiguration(RenderConfiguration& configuration) {
    if (!impl_) return false;
    std::scoped_lock lock(impl_->mutex);
    if (!impl_->haveRenderConfiguration) return false;
    configuration = impl_->renderConfiguration;
    return true;
}

void VrBridge::SetUiPointerRegion(const UiPointerRegion& region) {
    if (!impl_) return;
    std::scoped_lock lock(impl_->mutex);
    impl_->uiPointerRegion = region;
}

UiPointer VrBridge::GetUiPointer() {
    if (!impl_) return {};
    std::scoped_lock lock(impl_->mutex);
    return impl_->laser.pointer;
}

void VrBridge::SetRecenterOnTrackingJump(bool enabled) {
    if (!impl_) impl_ = new Impl;
    std::scoped_lock lock(impl_->mutex);
    impl_->recenterOnTrackingJump = enabled;
}

void VrBridge::SetVerboseDiagnostics(bool enabled) {
    if (!impl_) impl_ = new Impl;
    std::scoped_lock lock(impl_->mutex);
    impl_->verboseDiagnostics = enabled;
}

void VrBridge::OnRenderTarget(IDirect3DSurface9* surface) {
    if (!impl_) return;
    D3DSURFACE_DESC description{};
    if (FAILED(surface->GetDesc(&description))) return;
    std::scoped_lock lock(impl_->mutex);
    impl_->activeTarget = description;
    impl_->haveActiveTarget = true;
}

void VrBridge::OnDraw(bool indexed) {
    if (!impl_) return;
    // D3D9 draw hooks and the transform/render-target hooks all run on the
    // game's render thread. Locking this diagnostic-only counter once for every
    // draw caused hundreds of needless mutex operations per frame.
    if (!impl_->perspectiveProjectionActive) return;
    ++impl_->perspectiveDrawsThisFrame;
    if (indexed) ++impl_->perspectiveIndexedDrawsThisFrame;
    if (impl_->haveActiveTarget) {
        impl_->perspectiveTarget = impl_->activeTarget;
        impl_->havePerspectiveTarget = true;
    }
}

void VrBridge::Shutdown() {
    if (!impl_) return;
    std::scoped_lock lock(impl_->mutex);
    log::Info("OpenXR bridge shutdown requested.");
    impl_->DestroyOpenXR();
    if (impl_->leftEyeSource) impl_->leftEyeSource->Release();
    if (impl_->rightEyeSource) impl_->rightEyeSource->Release();
    if (impl_->uiSource) impl_->uiSource->Release();
    impl_->leftEyeSource = nullptr;
    impl_->rightEyeSource = nullptr;
    impl_->uiSource = nullptr;
    if (impl_->device) impl_->device->Release();
    impl_->device = nullptr;
    delete impl_;
    impl_ = nullptr;
}
} // namespace tmoxr
