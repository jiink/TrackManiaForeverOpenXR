#include "log.h"
#include "controller_input.h"
#include "large_address_aware.h"
#include "runtime_paths.h"
#define Direct3DCreate9 TMFOXR_SDK_DECLARATION_Direct3DCreate9
#define Direct3DCreate9Ex TMFOXR_SDK_DECLARATION_Direct3DCreate9Ex
#define D3DPERF_SetOptions TMFOXR_SDK_DECLARATION_D3DPERF_SetOptions
#include "vr_bridge.h"

#include <Windows.h>
#include <d3d9.h>
#include <ddraw.h>
#undef Direct3DCreate9
#undef Direct3DCreate9Ex
#undef D3DPERF_SetOptions

#include <d3d9on12.h>
#include <imgui.h>
#include <imgui_impl_dx9.h>
#include <imgui_impl_win32.h>

#include <atomic>
#include <algorithm>
#include <array>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <intrin.h>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(
    HWND window, UINT message, WPARAM wParam, LPARAM lParam);

__declspec(dllexport) IDirect3D9* WINAPI Direct3DCreate9(UINT sdkVersion);
extern "C" __declspec(dllexport) void WINAPI D3DPERF_SetOptions(DWORD options);
extern "C" __declspec(dllexport) void CALLBACK TMFOXR_PatchAfterExit(
    HWND, HINSTANCE, LPSTR, int);

namespace {
using Matrix4 = std::array<float, 16>;

using Create9Fn = IDirect3D9* (WINAPI*)(UINT);
using Create9ExFn = HRESULT (WINAPI*)(UINT, IDirect3D9Ex**);
using PerfSetOptionsFn = void (WINAPI*)(DWORD);
using GetAvailableTextureMemFn = UINT(STDMETHODCALLTYPE*)(IDirect3DDevice9*);
using GetProcAddressFn = FARPROC(WINAPI*)(HMODULE, LPCSTR);
using DirectDrawCreateExFn = HRESULT(WINAPI*)(GUID*, LPVOID*, REFIID, IUnknown*);
using GetAvailableVidMemFn = HRESULT(STDMETHODCALLTYPE*)(
    IDirectDraw7*, LPDDSCAPS2, LPDWORD, LPDWORD);

HMODULE g_realD3D9 = nullptr;
HMODULE g_tmfoxrModule = nullptr;
Create9Fn g_create9 = nullptr;
Create9ExFn g_create9Ex = nullptr;
PFN_Direct3DCreate9On12 g_create9On12 = nullptr;
PerfSetOptionsFn g_perfSetOptions = nullptr;
GetAvailableTextureMemFn g_originalGetAvailableTextureMem = nullptr;
GetProcAddressFn g_originalExecutableGetProcAddress = nullptr;
DirectDrawCreateExFn g_originalDirectDrawCreateEx = nullptr;
GetAvailableVidMemFn g_originalGetAvailableVidMem = nullptr;
std::atomic<bool> g_tmLoaderIatHookInstalled = false;
std::atomic<DWORD> g_tmLoaderInjectionStatus = 0;
std::atomic<bool> g_directDrawResolverHookInstalled = false;
std::atomic<bool> g_directDrawMemoryHookInstalled = false;
std::atomic<bool> g_directDrawMemoryQueryLogged = false;
std::atomic<bool> g_directDrawAgpQueryLogged = false;
std::atomic<uint32_t> g_directDrawMemoryQueryCount = 0;
std::atomic<bool> g_videoMemoryHookInstalled = false;
std::atomic<bool> g_videoMemoryQueryLogged = false;
std::atomic<bool> g_videoMemoryBaselineCaptured = false;
std::atomic<UINT> g_videoMemoryDriverBaseline = 0;
std::atomic<uint32_t> g_videoMemoryQueryCount = 0;
std::atomic<bool> g_largeAddressPromptShown = false;
std::atomic<bool> g_largeAddressRestartRequired = false;

bool IsCurrentProcessNamed(const wchar_t* expectedName) {
    wchar_t executablePath[MAX_PATH]{};
    const DWORD length = GetModuleFileNameW(nullptr, executablePath, static_cast<DWORD>(std::size(executablePath)));
    if (!length || length >= std::size(executablePath)) return false;
    const wchar_t* fileName = executablePath;
    for (const wchar_t* cursor = executablePath; *cursor; ++cursor) {
        if (*cursor == L'\\' || *cursor == L'/') fileName = cursor + 1;
    }
    return _wcsicmp(fileName, expectedName) == 0;
}

bool IsTrackManiaGameProcess() {
    return IsCurrentProcessNamed(L"TmForever.exe");
}

bool IsTrackManiaLauncherProcess() {
    return IsCurrentProcessNamed(L"TmForeverLauncher.exe");
}

std::wstring MainExecutablePath() {
    std::wstring path(32768, L'\0');
    const DWORD length = GetModuleFileNameW(
        nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (!length || length >= path.size()) return {};
    path.resize(length);
    return path;
}

std::wstring ReadEnvironmentVariable(const wchar_t* name) {
    const DWORD required = GetEnvironmentVariableW(name, nullptr, 0);
    if (!required) return {};
    std::wstring value(required, L'\0');
    const DWORD length = GetEnvironmentVariableW(
        name, value.data(), static_cast<DWORD>(value.size()));
    if (!length || length >= value.size()) return {};
    value.resize(length);
    return value;
}

bool ScheduleLargeAddressAwarePatchAfterExit(
    const std::wstring& executablePath) {
    if (!g_tmfoxrModule) return false;

    std::wstring dllPath(32768, L'\0');
    const DWORD dllLength = GetModuleFileNameW(
        g_tmfoxrModule, dllPath.data(), static_cast<DWORD>(dllPath.size()));
    if (!dllLength || dllLength >= dllPath.size()) return false;
    dllPath.resize(dllLength);

    wchar_t systemDirectory[MAX_PATH]{};
    const UINT systemLength = GetSystemDirectoryW(
        systemDirectory, static_cast<UINT>(std::size(systemDirectory)));
    if (!systemLength || systemLength >= std::size(systemDirectory)) return false;
    const std::wstring rundllPath =
        (std::filesystem::path(systemDirectory) / L"rundll32.exe").wstring();

    constexpr wchar_t kParentVariable[] = L"TMFOXR_PATCH_PARENT_PID";
    constexpr wchar_t kTargetVariable[] = L"TMFOXR_PATCH_TARGET";
    const std::wstring previousParent = ReadEnvironmentVariable(kParentVariable);
    const std::wstring previousTarget = ReadEnvironmentVariable(kTargetVariable);
    const bool hadParent = !previousParent.empty();
    const bool hadTarget = !previousTarget.empty();
    const std::wstring parent = std::to_wstring(GetCurrentProcessId());
    if (!SetEnvironmentVariableW(kParentVariable, parent.c_str()) ||
        !SetEnvironmentVariableW(kTargetVariable, executablePath.c_str())) {
        SetEnvironmentVariableW(
            kParentVariable, hadParent ? previousParent.c_str() : nullptr);
        SetEnvironmentVariableW(
            kTargetVariable, hadTarget ? previousTarget.c_str() : nullptr);
        return false;
    }

    std::wstring commandLine = L"\"" + rundllPath + L"\" \"" +
        dllPath + L"\",TMFOXR_PatchAfterExit";
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    const BOOL created = CreateProcessW(
        rundllPath.c_str(), commandLine.data(), nullptr, nullptr, FALSE,
        0, nullptr, std::filesystem::path(dllPath).parent_path().c_str(),
        &startup, &process);
    const DWORD createError = created ? ERROR_SUCCESS : GetLastError();

    SetEnvironmentVariableW(
        kParentVariable, hadParent ? previousParent.c_str() : nullptr);
    SetEnvironmentVariableW(
        kTargetVariable, hadTarget ? previousTarget.c_str() : nullptr);
    if (created) {
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
        return true;
    }
    tmoxr::log::Error(
        "Could not start the deferred Large-Address-Aware patch helper: Win32 error=" +
        std::to_string(createError) + ".");
    return false;
}

bool OfferLargeAddressAwarePatch(bool launchedFromSettingsTool) {
    if (g_largeAddressPromptShown.exchange(true, std::memory_order_acq_rel)) {
        return g_largeAddressRestartRequired.load(std::memory_order_relaxed);
    }

    std::wstring executablePath = MainExecutablePath();
    if (executablePath.empty()) return false;
    if (launchedFromSettingsTool) {
        executablePath =
            (std::filesystem::path(executablePath).parent_path() / L"TmForever.exe").wstring();
        if (GetFileAttributesW(executablePath.c_str()) == INVALID_FILE_ATTRIBUTES) {
            tmoxr::log::Warn(
                "Could not locate TmForever.exe beside TmForeverLauncher.exe; skipped the Large-Address-Aware compatibility check.");
            return false;
        }
    }
    DWORD inspectionError = ERROR_SUCCESS;
    const bool alreadyEnabled = launchedFromSettingsTool
        ? tmoxr::laa::IsExecutableLargeAddressAware(executablePath, &inspectionError)
        : tmoxr::laa::IsCurrentProcessLargeAddressAware();
    if (alreadyEnabled) {
        MEMORYSTATUSEX memory{};
        memory.dwLength = sizeof(memory);
        if (!launchedFromSettingsTool && GlobalMemoryStatusEx(&memory)) {
            tmoxr::log::Info(
                "TmForever.exe is Large-Address-Aware; process virtual-address capacity=" +
                std::to_string(memory.ullTotalVirtual / (1024ull * 1024ull)) +
                " MiB.");
        }
        else {
            tmoxr::log::Info(
                "TmForever.exe is Large-Address-Aware; up to 4 GB of virtual address space is available on 64-bit Windows.");
        }
        return false;
    }
    if (launchedFromSettingsTool && inspectionError != ERROR_SUCCESS) {
        tmoxr::log::Warn(
            "Could not inspect TmForever.exe for Large-Address-Aware support: Win32 error=" +
            std::to_string(inspectionError) + ".");
    }

    // Inspecting through PatchExecutable would create the backup only after it
    // confirms that a change is necessary. Ask first because the operation
    // intentionally modifies the game's executable on disk.
    const std::wstring prompt =
        L"TrackMania is not Large-Address-Aware. The original 2 GB process "
        L"limit can make complex tracks run out of address space while VR is active.\n\n"
        L"TrackMania Forever OpenXR can enable the standard Large-Address-Aware "
        L"flag in TmForever.exe. It will first preserve the original as:\n\n"
        L"TmForever.exe.TMFOXR-backup\n\n"
        L"Only that executable-header flag will be changed. Allow this fix?";
    const int choice = MessageBoxW(
        nullptr, prompt.c_str(),
        L"TrackMania Forever OpenXR - memory compatibility",
        MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON1 | MB_SETFOREGROUND);
    if (choice != IDYES) {
        tmoxr::log::Warn(
            "The user declined the Large-Address-Aware executable patch; the manual installation remains limited to 2 GB of virtual address space.");
        return false;
    }

    const tmoxr::laa::PatchResult result =
        tmoxr::laa::PatchExecutable(executablePath);
    if (result.status == tmoxr::laa::PatchStatus::AlreadyEnabled) {
        tmoxr::log::Info(
            "The on-disk TmForever.exe is already Large-Address-Aware.");
        return false;
    }
    if (result.status != tmoxr::laa::PatchStatus::Patched) {
        if (result.windowsError == ERROR_SHARING_VIOLATION &&
            ScheduleLargeAddressAwarePatchAfterExit(executablePath)) {
            tmoxr::log::Info(
                "TmForever.exe is currently locked; scheduled the Large-Address-Aware patch for immediately after this process exits.");
            MessageBoxW(
                nullptr,
                L"TmForever.exe is currently in use, so TMFOXR will close this "
                L"program and apply the memory fix immediately afterward.\n\n"
                L"Wait for the success message, then launch TrackMania again.",
                L"TrackMania Forever OpenXR - applying memory fix",
                MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND);
            ExitProcess(0);
        }
        tmoxr::log::Error(
            "Could not enable Large-Address-Aware in TmForever.exe: status=" +
            std::to_string(static_cast<int>(result.status)) +
            ", Win32 error=" + std::to_string(result.windowsError) + ".");
        const std::wstring failure =
            L"TMFOXR could not update TmForever.exe. No executable changes were "
            L"made after the backup step.\n\nWin32 error: " +
            std::to_wstring(result.windowsError) +
            L"\n\nTry running TmForeverLauncher.exe, or use the "
            L"TrackMania ModLoader installation, whose game executable is already "
            L"Large-Address-Aware.";
        MessageBoxW(
            nullptr, failure.c_str(),
            L"TrackMania Forever OpenXR - memory fix failed",
            MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
        return false;
    }

    tmoxr::log::Info(
        "Enabled Large-Address-Aware in TmForever.exe and created TmForever.exe.TMFOXR-backup.");
    if (launchedFromSettingsTool) {
        MessageBoxW(
            nullptr,
            L"The memory compatibility fix was installed successfully. You may "
            L"continue configuring TrackMania; the next game launch will be able "
            L"to use up to 4 GB of virtual address space.",
            L"TrackMania Forever OpenXR - memory fix installed",
            MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND);
        return false;
    }

    g_largeAddressRestartRequired.store(true, std::memory_order_relaxed);
    MessageBoxW(
        nullptr,
        L"The memory compatibility fix was installed successfully. Close and "
        L"restart TrackMania so Windows can apply the new 4 GB address-space "
        L"limit. VR will remain disabled for this launch.",
        L"TrackMania Forever OpenXR - restart required",
        MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND);
    return true;
}

FARPROC WINAPI GetProcAddressHook(HMODULE module, LPCSTR name);

bool InstallDirectDrawResolverHook() {
    if (!IsTrackManiaGameProcess() && !IsTrackManiaLauncherProcess()) return false;
    if (g_directDrawResolverHookInstalled.exchange(true, std::memory_order_acq_rel)) {
        return true;
    }

    auto* const module = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    if (!module) goto failed;
    {
        auto* const dos = reinterpret_cast<IMAGE_DOS_HEADER*>(module);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) goto failed;
        auto* const nt = reinterpret_cast<IMAGE_NT_HEADERS32*>(module + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE ||
            nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR32_MAGIC) goto failed;
        const auto& directory =
            nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
        if (!directory.VirtualAddress ||
            directory.Size < sizeof(IMAGE_IMPORT_DESCRIPTOR)) goto failed;

        auto* descriptor = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(
            module + directory.VirtualAddress);
        for (; descriptor->Name; ++descriptor) {
            const char* const libraryName = reinterpret_cast<const char*>(
                module + descriptor->Name);
            if (_stricmp(libraryName, "kernel32.dll") != 0) continue;

            auto* names = reinterpret_cast<IMAGE_THUNK_DATA32*>(module +
                (descriptor->OriginalFirstThunk ? descriptor->OriginalFirstThunk
                                                : descriptor->FirstThunk));
            auto* functions = reinterpret_cast<IMAGE_THUNK_DATA32*>(
                module + descriptor->FirstThunk);
            for (; names->u1.AddressOfData; ++names, ++functions) {
                if (IMAGE_SNAP_BY_ORDINAL32(names->u1.Ordinal)) continue;
                auto* const import = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(
                    module + names->u1.AddressOfData);
                if (std::strcmp(reinterpret_cast<const char*>(import->Name),
                                "GetProcAddress") != 0) continue;

                DWORD oldProtection = 0;
                if (!VirtualProtect(&functions->u1.Function,
                                    sizeof(functions->u1.Function), PAGE_READWRITE,
                                    &oldProtection)) goto failed;
                g_originalExecutableGetProcAddress =
                    reinterpret_cast<GetProcAddressFn>(functions->u1.Function);
                functions->u1.Function = static_cast<DWORD>(
                    reinterpret_cast<uintptr_t>(&GetProcAddressHook));
                DWORD ignored = 0;
                VirtualProtect(&functions->u1.Function,
                               sizeof(functions->u1.Function), oldProtection,
                               &ignored);
                FlushInstructionCache(GetCurrentProcess(),
                                      &functions->u1.Function,
                                      sizeof(functions->u1.Function));
                return true;
            }
            break;
        }
    }

failed:
    g_directDrawResolverHookInstalled.store(false, std::memory_order_release);
    return false;
}

void LoadRealD3D9(bool reportLoad = true) {
    if (g_realD3D9) return;
    wchar_t systemDirectory[MAX_PATH]{};
    if (!GetSystemDirectoryW(systemDirectory, MAX_PATH)) {
        tmoxr::log::Error("GetSystemDirectoryW failed: " + std::to_string(GetLastError()));
        return;
    }
    const auto path = std::filesystem::path(systemDirectory) / L"d3d9.dll";
    g_realD3D9 = LoadLibraryW(path.c_str());
    if (!g_realD3D9) {
        tmoxr::log::Error("Could not load real system d3d9.dll: " + std::to_string(GetLastError()));
        return;
    }
    g_create9 = reinterpret_cast<Create9Fn>(GetProcAddress(g_realD3D9, "Direct3DCreate9"));
    g_create9Ex = reinterpret_cast<Create9ExFn>(GetProcAddress(g_realD3D9, "Direct3DCreate9Ex"));
    g_create9On12 = reinterpret_cast<PFN_Direct3DCreate9On12>(
        GetProcAddress(g_realD3D9, "Direct3DCreate9On12"));
    g_perfSetOptions = reinterpret_cast<PerfSetOptionsFn>(GetProcAddress(g_realD3D9, "D3DPERF_SetOptions"));
    if (reportLoad) tmoxr::log::Info("Loaded real Direct3D 9 from " + path.string());
}

using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const RECT*, const RECT*, HWND, const RGNDATA*);
using BeginSceneFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*);
using EndSceneFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*);
using ResetFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*);
using SetTransformFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DTRANSFORMSTATETYPE, const D3DMATRIX*);
using SetViewportFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const D3DVIEWPORT9*);
using SetRenderTargetFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD, IDirect3DSurface9*);
using DrawPrimitiveFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, UINT);
using DrawIndexedPrimitiveFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT);
using DrawPrimitiveUPFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, const void*, UINT);
using DrawIndexedPrimitiveUPFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, UINT, UINT, const void*, D3DFORMAT, const void*, UINT);
using SetDepthStencilSurfaceFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DSurface9*);
using ClearFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD, const D3DRECT*, DWORD, D3DCOLOR, float, DWORD);
using SetVertexShaderFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DVertexShader9*);
using SetVertexShaderConstantFFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, const float*, UINT);

struct ID3DXBuffer : public IUnknown {
    virtual LPVOID STDMETHODCALLTYPE GetBufferPointer() = 0;
    virtual DWORD STDMETHODCALLTYPE GetBufferSize() = 0;
};
using D3DXDisassembleShaderFn = HRESULT(WINAPI*)(const DWORD*, BOOL, LPCSTR, ID3DXBuffer**);
PresentFn g_originalPresent = nullptr;
BeginSceneFn g_originalBeginScene = nullptr;
EndSceneFn g_originalEndScene = nullptr;
ResetFn g_originalReset = nullptr;
SetTransformFn g_originalSetTransform = nullptr;
SetViewportFn g_originalSetViewport = nullptr;
SetRenderTargetFn g_originalSetRenderTarget = nullptr;
DrawPrimitiveFn g_originalDrawPrimitive = nullptr;
DrawIndexedPrimitiveFn g_originalDrawIndexedPrimitive = nullptr;
DrawPrimitiveUPFn g_originalDrawPrimitiveUP = nullptr;
DrawIndexedPrimitiveUPFn g_originalDrawIndexedPrimitiveUP = nullptr;
SetDepthStencilSurfaceFn g_originalSetDepthStencilSurface = nullptr;
ClearFn g_originalClear = nullptr;
SetVertexShaderFn g_originalSetVertexShader = nullptr;
SetVertexShaderConstantFFn g_originalSetVertexShaderConstantF = nullptr;
std::atomic<bool> g_hooked = false;
HWND g_lockedGameWindow = nullptr;
WNDPROC g_originalGameWindowProcedure = nullptr;
LONG g_lockedWindowWidth = 0;
LONG g_lockedWindowHeight = 0;
bool g_settingsOverlayInitialized = false;
bool g_settingsOverlayOpen = false;
bool g_settingsOverlayDirty = false;
ULONGLONG g_settingsOverlaySaveAt = 0;
int g_settingsOverlayVehicleProfile = 0;
RECT g_settingsOverlayPreviousClip{};
bool g_settingsOverlayHadCursorClip = false;
bool g_renderingSettingsOverlay = false;
bool g_vibrantAttached = false; // TM Vibrant Shaders accepted the device hand-over
std::atomic<UINT> g_settingsOverlayToggleKey{VK_F10};
bool g_settingsOverlayCapturingKey = false;
// VR controller input for the settings panel (render thread only).
bool g_settingsOverlayControllerX = false;  // X was down last frame
bool g_settingsOverlayControllerB = false;  // B was down last frame
bool g_settingsOverlayControllerLeftTrigger = false;
bool g_settingsOverlayControllerRightTrigger = false;
bool g_settingsOverlayStickDirection[4]{};  // left, right, up, down
// The part of the UI screen the open panel covers, for the laser pointer.
tmoxr::UiPointerRegion g_settingsOverlayRegion;
// The laser pointer drives the mouse cursor, so its own cursor is not drawn.
bool g_laserMovesCursor = false;
// Where the laser last put the cursor. It stays there when the laser goes away
// (resuming a race, say), and is then not drawn until the real mouse moves it.
POINT g_laserCursor{LONG_MIN, LONG_MIN};

bool CursorLeftByLaser(const POINT& cursor) {
    // Compared this way round because the unset position is LONG_MIN.
    return cursor.x <= g_laserCursor.x + 2 && cursor.x >= g_laserCursor.x - 2LL &&
           cursor.y <= g_laserCursor.y + 2 && cursor.y >= g_laserCursor.y - 2LL;
}
// Settings tabs: the one shown last frame, and a tab the triggers selected.
constexpr int kSettingsOverlayTabCount = 7;
int g_settingsOverlayTab = 0;
int g_settingsOverlayTabStep = 0;
int g_settingsOverlayTabSelect = -1;
// Draw probe (Diagnostics tab): hide one replayed scene draw by its index in
// the frame, and log the state of the first draws of one frame, so a draw seen
// in the headset (such as the cloud layer) can be identified.
constexpr int kDrawProbeLogLimit = 5000;
std::atomic<int> g_drawProbeHide{-1};
std::atomic<bool> g_drawProbeLogRequested{false};
bool g_drawProbeLoggingFrame = false;
uint32_t g_drawProbeIndex = 0;
uint32_t g_drawProbeLastFrameCount = 0;
// A session-independent fingerprint of a draw: shader bytecode hashes plus the
// first texture's shape and the blend mode. TrackMania's clouds are ordinary
// alpha-blended meshes with their own shaders, so they are matched this way.
struct DrawSignature {
    uint32_t vertexShaderHash = 0;
    uint32_t pixelShaderHash = 0;
    UINT width = 0;
    UINT height = 0;
    DWORD format = 0;
    DWORD sourceBlend = 0;
    DWORD destinationBlend = 0;
    bool operator==(const DrawSignature& other) const {
        return vertexShaderHash == other.vertexShaderHash &&
            pixelShaderHash == other.pixelShaderHash && width == other.width &&
            height == other.height && format == other.format &&
            sourceBlend == other.sourceBlend && destinationBlend == other.destinationBlend;
    }
};
// Cloud draw types found with the draw probe, always applied. The ini's
// Graphics.CloudDraws adds more (for example, other environments).
constexpr DrawSignature kBuiltInCloudSignatures[] = {
    // Stadium: cloud meshes, 1024x1024 DXT5, SRCALPHA/INVSRCALPHA.
    {0x10E8919Du, 0x53DF61F3u, 1024, 1024, 894720068u, D3DBLEND_SRCALPHA, D3DBLEND_INVSRCALPHA},
};
std::vector<DrawSignature> g_cloudSignatures;

bool IsKnownCloudSignature(const DrawSignature& signature) {
    return std::find(std::begin(kBuiltInCloudSignatures), std::end(kBuiltInCloudSignatures),
                     signature) != std::end(kBuiltInCloudSignatures) ||
        std::find(g_cloudSignatures.begin(), g_cloudSignatures.end(), signature) !=
            g_cloudSignatures.end();
}
DrawSignature g_drawProbeHiddenSignature{};
bool g_drawProbeHiddenSignatureValid = false;

std::wstring DrawSignatureText(const DrawSignature& signature) {
    wchar_t text[96]{};
    swprintf_s(text, L"%08X-%08X-%ux%u-%u-%u-%u", signature.vertexShaderHash,
               signature.pixelShaderHash, signature.width, signature.height,
               static_cast<unsigned>(signature.format),
               static_cast<unsigned>(signature.sourceBlend),
               static_cast<unsigned>(signature.destinationBlend));
    return text;
}

std::vector<DrawSignature> ParseDrawSignatures(const std::wstring& text) {
    std::vector<DrawSignature> result;
    size_t start = 0;
    while (start < text.size()) {
        size_t end = text.find(L',', start);
        if (end == std::wstring::npos) end = text.size();
        const std::wstring item = text.substr(start, end - start);
        DrawSignature signature{};
        unsigned format = 0, sourceBlend = 0, destinationBlend = 0;
        if (swscanf_s(item.c_str(), L" %8X-%8X-%ux%u-%u-%u-%u", &signature.vertexShaderHash,
                      &signature.pixelShaderHash, &signature.width, &signature.height,
                      &format, &sourceBlend, &destinationBlend) == 7) {
            signature.format = format;
            signature.sourceBlend = sourceBlend;
            signature.destinationBlend = destinationBlend;
            result.push_back(signature);
        }
        start = end + 1;
    }
    return result;
}

std::wstring DrawSignatureListText(const std::vector<DrawSignature>& signatures) {
    std::wstring text;
    for (const auto& signature : signatures) {
        if (!text.empty()) text += L",";
        text += DrawSignatureText(signature);
    }
    return text;
}

std::string NarrowAscii(const std::wstring& text) {
    std::string result;
    result.reserve(text.size());
    for (const wchar_t character : text) result.push_back(static_cast<char>(character));
    return result;
}

// Indices of far-plane-locked (sky) draws, for this frame and the last one.
std::vector<uint32_t> g_drawProbeFarLocked;
std::vector<uint32_t> g_drawProbeLastFarLocked;
ULONGLONG g_settingsOverlayHintUntil = 0;
std::string g_settingsOverlayStatus;
ULONGLONG g_settingsOverlayStatusUntil = 0;

struct WindowFitResult {
    bool tooLarge = false;
    UINT requiredWidth = 0;
    UINT requiredHeight = 0;
    UINT availableWidth = 0;
    UINT availableHeight = 0;
};

void RemoveDeviceHooks(IDirect3DDevice9* device);
void DisableVrForIncompatibleGraphics(HWND owner, bool fullscreen,
                                      D3DMULTISAMPLE_TYPE multisampleType, DWORD multisampleQuality,
                                      const WindowFitResult& windowFit);
void SetSettingsOverlayOpen(bool open);
void ShutdownSettingsOverlay();
void AssignSettingsOverlayToggleKey(UINT virtualKey);

bool IsSupportedSettingsOverlayKey(UINT virtualKey) {
    if ((virtualKey >= '0' && virtualKey <= '9') ||
        (virtualKey >= 'A' && virtualKey <= 'Z') ||
        (virtualKey >= VK_F1 && virtualKey <= VK_F24) ||
        (virtualKey >= VK_NUMPAD0 && virtualKey <= VK_DIVIDE)) {
        return true;
    }
    switch (virtualKey) {
    case VK_BACK:
    case VK_TAB:
    case VK_RETURN:
    case VK_PAUSE:
    case VK_CAPITAL:
    case VK_SPACE:
    case VK_PRIOR:
    case VK_NEXT:
    case VK_END:
    case VK_HOME:
    case VK_LEFT:
    case VK_UP:
    case VK_RIGHT:
    case VK_DOWN:
    case VK_SNAPSHOT:
    case VK_INSERT:
    case VK_DELETE:
    case VK_SCROLL:
    case VK_OEM_1:
    case VK_OEM_PLUS:
    case VK_OEM_COMMA:
    case VK_OEM_MINUS:
    case VK_OEM_PERIOD:
    case VK_OEM_2:
    case VK_OEM_3:
    case VK_OEM_4:
    case VK_OEM_5:
    case VK_OEM_6:
    case VK_OEM_7:
        return true;
    default:
        return false;
    }
}

bool IsSettingsOverlayInputMessage(UINT message) {
    switch (message) {
    case WM_MOUSEMOVE:
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_LBUTTONDBLCLK:
    case WM_RBUTTONDOWN:
    case WM_RBUTTONUP:
    case WM_RBUTTONDBLCLK:
    case WM_MBUTTONDOWN:
    case WM_MBUTTONUP:
    case WM_MBUTTONDBLCLK:
    case WM_XBUTTONDOWN:
    case WM_XBUTTONUP:
    case WM_XBUTTONDBLCLK:
    case WM_MOUSEWHEEL:
    case WM_MOUSEHWHEEL:
    case WM_KEYDOWN:
    case WM_KEYUP:
    case WM_SYSKEYDOWN:
    case WM_SYSKEYUP:
    case WM_CHAR:
        return true;
    default:
        return false;
    }
}

bool IsResizeHitTest(LRESULT hitTest) {
    return hitTest == HTLEFT || hitTest == HTRIGHT || hitTest == HTTOP || hitTest == HTBOTTOM ||
        hitTest == HTTOPLEFT || hitTest == HTTOPRIGHT || hitTest == HTBOTTOMLEFT || hitTest == HTBOTTOMRIGHT;
}

LRESULT CALLBACK FixedSizeGameWindowProcedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    WNDPROC original = g_originalGameWindowProcedure;
    if (!original) return DefWindowProcW(window, message, wParam, lParam);

    const bool keyDownMessage = message == WM_KEYDOWN || message == WM_SYSKEYDOWN;
    const bool keyUpMessage = message == WM_KEYUP || message == WM_SYSKEYUP;
    if (g_settingsOverlayInitialized && g_settingsOverlayOpen &&
        g_settingsOverlayCapturingKey && keyDownMessage) {
        if ((lParam & (1LL << 30)) == 0) {
            if (wParam == VK_ESCAPE) {
                g_settingsOverlayCapturingKey = false;
            } else if (IsSupportedSettingsOverlayKey(static_cast<UINT>(wParam))) {
                AssignSettingsOverlayToggleKey(static_cast<UINT>(wParam));
            }
        }
        return 0;
    }
    if (g_settingsOverlayCapturingKey && keyUpMessage) return 0;

    const UINT toggleKey = g_settingsOverlayToggleKey.load(std::memory_order_relaxed);
    if (keyDownMessage && wParam == toggleKey) {
        if ((lParam & (1LL << 30)) == 0) SetSettingsOverlayOpen(!g_settingsOverlayOpen);
        return 0;
    }
    if (keyUpMessage && wParam == toggleKey) return 0;
    if (g_settingsOverlayInitialized && g_settingsOverlayOpen) {
        ImGui_ImplWin32_WndProcHandler(window, message, wParam, lParam);
        if (keyDownMessage && wParam == VK_ESCAPE) {
            SetSettingsOverlayOpen(false);
            return 0;
        }
        if (IsSettingsOverlayInputMessage(message)) return 0;
    }

    if (message == WM_SYSCOMMAND) {
        const WPARAM command = wParam & 0xfff0;
        if (command == SC_SIZE || command == SC_MAXIMIZE) return 0;
    }
    if (message == WM_NCHITTEST) {
        const LRESULT hitTest = CallWindowProcW(original, window, message, wParam, lParam);
        return IsResizeHitTest(hitTest) ? HTBORDER : hitTest;
    }
    if (message == WM_WINDOWPOSCHANGING && window == g_lockedGameWindow) {
        const LRESULT result = CallWindowProcW(original, window, message, wParam, lParam);
        auto* position = reinterpret_cast<WINDOWPOS*>(lParam);
        if (position && (position->flags & SWP_NOSIZE) == 0) {
            position->cx = g_lockedWindowWidth;
            position->cy = g_lockedWindowHeight;
        }
        return result;
    }
    if (message == WM_NCDESTROY && window == g_lockedGameWindow) {
        ShutdownSettingsOverlay();
        SetWindowLongPtrW(window, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(original));
        g_lockedGameWindow = nullptr;
        g_originalGameWindowProcedure = nullptr;
        g_lockedWindowWidth = 0;
        g_lockedWindowHeight = 0;
        return CallWindowProcW(original, window, message, wParam, lParam);
    }
    return CallWindowProcW(original, window, message, wParam, lParam);
}

void LockGameWindowSize(HWND window) {
    if (!window || !IsWindow(window) || g_lockedGameWindow == window) return;
    RECT bounds{};
    if (!GetWindowRect(window, &bounds)) return;
    SetLastError(ERROR_SUCCESS);
    const LONG_PTR previous = SetWindowLongPtrW(window, GWLP_WNDPROC,
        reinterpret_cast<LONG_PTR>(&FixedSizeGameWindowProcedure));
    if (!previous && GetLastError() != ERROR_SUCCESS) {
        tmoxr::log::Warn("Could not lock the TrackMania window size; accidental resizing may reset VR rendering.");
        return;
    }
    g_lockedGameWindow = window;
    g_originalGameWindowProcedure = reinterpret_cast<WNDPROC>(previous);
    g_lockedWindowWidth = bounds.right - bounds.left;
    g_lockedWindowHeight = bounds.bottom - bounds.top;
    tmoxr::log::Info("Locked the TrackMania window size while VR is active; moving and minimizing remain available.");
}

void UnlockGameWindowSize() {
    const HWND window = g_lockedGameWindow;
    const WNDPROC original = g_originalGameWindowProcedure;
    if (window && original && IsWindow(window)) {
        SetWindowLongPtrW(window, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(original));
    }
    g_lockedGameWindow = nullptr;
    g_originalGameWindowProcedure = nullptr;
    g_lockedWindowWidth = 0;
    g_lockedWindowHeight = 0;
}

WindowFitResult EvaluateWindowFit(HWND window, const D3DPRESENT_PARAMETERS& parameters) {
    WindowFitResult result{};
    if (parameters.Windowed == FALSE) return result;

    LONG clientWidth = static_cast<LONG>(parameters.BackBufferWidth);
    LONG clientHeight = static_cast<LONG>(parameters.BackBufferHeight);
    if ((!clientWidth || !clientHeight) && window && IsWindow(window)) {
        RECT client{};
        if (GetClientRect(window, &client)) {
            if (!clientWidth) clientWidth = client.right - client.left;
            if (!clientHeight) clientHeight = client.bottom - client.top;
        }
    }
    if (clientWidth <= 0 || clientHeight <= 0) return result;

    RECT required{0, 0, clientWidth, clientHeight};
    if (window && IsWindow(window)) {
        const DWORD style = static_cast<DWORD>(GetWindowLongPtrW(window, GWL_STYLE));
        const DWORD extendedStyle = static_cast<DWORD>(GetWindowLongPtrW(window, GWL_EXSTYLE));
        AdjustWindowRectEx(&required, style, GetMenu(window) != nullptr, extendedStyle);
    }
    result.requiredWidth = static_cast<UINT>(std::max<LONG>(0, required.right - required.left));
    result.requiredHeight = static_cast<UINT>(std::max<LONG>(0, required.bottom - required.top));

    HMONITOR monitor = window && IsWindow(window)
        ? MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST)
        : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO monitorInfo{sizeof(monitorInfo)};
    if (!monitor || !GetMonitorInfoW(monitor, &monitorInfo)) return result;
    result.availableWidth = static_cast<UINT>(monitorInfo.rcWork.right - monitorInfo.rcWork.left);
    result.availableHeight = static_cast<UINT>(monitorInfo.rcWork.bottom - monitorInfo.rcWork.top);
    result.tooLarge = result.requiredWidth > result.availableWidth ||
                      result.requiredHeight > result.availableHeight;
    return result;
}

enum class VehicleProfile : uint32_t {
    Stadium,
    Island,
    Desert,
    Rally,
    Bay,
    Coast,
    Snow,
    Count
};

constexpr size_t kVehicleProfileCount = static_cast<size_t>(VehicleProfile::Count);
constexpr std::array<const char*, kVehicleProfileCount> kVehicleProfileNames{
    "Stadium", "Island", "Desert", "Rally", "Bay", "Coast", "Snow"};
constexpr std::array<const wchar_t*, kVehicleProfileCount> kVehicleProfileSections{
    L"Camera.Stadium", L"Camera.Island", L"Camera.Desert", L"Camera.Rally",
    L"Camera.Bay", L"Camera.Coast", L"Camera.Snow"};

struct CameraOffsetProfile {
    std::atomic<float> right{0.0f};
    std::atomic<float> up{-0.45f};
    std::atomic<float> forward{-0.65f};
};

struct CameraSettings {
    std::atomic<float> worldScalePercent{100.0f};
    std::atomic<bool> recenterOnTrackingJump{true};
    std::atomic<bool> cockpitEnabled{true};
    // User-facing axes: positive X is right, positive Y is up, and positive Z
    // is forward. TrackMania's reflected projection requires X to be negated
    // when the offset is converted to its camera basis.
    std::array<CameraOffsetProfile, kVehicleProfileCount> vehicleProfiles;
    std::atomic<VehicleProfile> activeVehicleProfile{VehicleProfile::Stadium};
    std::atomic<float> cockpitNearClip{0.05f};
    std::atomic<bool> farClipOverride{false};
    std::atomic<float> farClip{5000.0f};
    std::atomic<bool> disableClouds{false};
    // Samples per pixel for TMFOXR's own eye targets: 0 (off), 2, 4 or 8.
    std::atomic<int> eyeMsaaSamples{0};
    std::atomic<bool> horizonLock{true};
    std::atomic<float> horizonLockReleaseStart{35.0f};
    std::atomic<float> horizonLockReleaseEnd{70.0f};
    std::atomic<bool> mirrorEyeToDesktop{true};
    std::atomic<bool> d3d9On12{true};
    std::atomic<bool> frustumCullingFix{false};
    std::atomic<int> videoMemoryMB{2048};
    std::atomic<bool> verboseDiagnostics{false};
    std::atomic<int> selectedCamera{0};
    std::array<std::atomic<bool>, 8> cameraKeyDown{};
    std::filesystem::path configurationPath;
    FILETIME configurationWriteTime{};
    ULONGLONG nextConfigurationCheck = 0;
    bool haveConfigurationWriteTime = false;
    bool loaded = false;
} g_cameraSettings;

struct ExecutableLayout {
    const char* name;
    uintptr_t vehicleSetVisibilitySlotRva;
    uintptr_t vehicleSetVisibilityFunctionRva;
    uintptr_t computeClippingPlanesRva;
    std::array<uintptr_t, 10> clippingPlaneCallSiteReturnRvas;
    size_t worldClippingPlaneCallSiteIndex;
    uintptr_t renderTreeVisibilityBranchRva;
    uintptr_t renderTreeVisibleContinuationRva;
    uintptr_t renderTreeRejectedContinuationRva;
};

constexpr ExecutableLayout kSteamUnitedLayout{
    "Steam TMUF 2.11.26",
    0x0073E0F8,
    0x000859C0,
    0x0012C940,
    {0x0012F705, 0x0012F7A7, 0x0058E7DA, 0x0058E967, 0x00590D74,
     0x00592727, 0x00595126, 0x00595C36, 0x005975E5, 0x005ABB9C},
    3,
    0x001301F6,
    0x00130201,
    0x00130C6F};

constexpr ExecutableLayout kTmLoaderLayout{
    "TrackMania ModLoader 2.12.0/2.12.0-compat",
    0x0073E100,
    0x00085B90,
    0x0012CAC0,
    {0x0012F835, 0x0012F8D7, 0x0058EA3A, 0x0058EBC7, 0x00590FD4,
     0x00592987, 0x00595386, 0x00595E96, 0x00597845, 0x005ABEAC},
    3,
    0x00130326,
    0x00130331,
    0x00130D9F};

const ExecutableLayout* g_executableLayout = nullptr;
bool g_executableLayoutChecked = false;

const ExecutableLayout* GetExecutableLayout() {
    if (g_executableLayoutChecked) return g_executableLayout;
    g_executableLayoutChecked = true;
    const auto module = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    if (!module) return nullptr;
    const auto* const dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(module);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return nullptr;
    const auto* const nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(
        module + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE ||
        nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR32_MAGIC) return nullptr;
    const uintptr_t imageSize = nt->OptionalHeader.SizeOfImage;

    for (const auto* layout : {&kSteamUnitedLayout, &kTmLoaderLayout}) {
        if (imageSize < sizeof(void*) ||
            layout->vehicleSetVisibilitySlotRva > imageSize - sizeof(void*)) {
            continue;
        }
        auto* const slot = reinterpret_cast<void**>(
            module + layout->vehicleSetVisibilitySlotRva);
        if (*slot == reinterpret_cast<void*>(
                         module + layout->vehicleSetVisibilityFunctionRva)) {
            g_executableLayout = layout;
            tmoxr::log::Info(std::string("Detected executable layout: ") +
                             layout->name + ".");
            break;
        }
    }
    return g_executableLayout;
}

bool IsD3D9ProxyFileName(HMODULE module) {
    wchar_t path[32768]{};
    const DWORD length = GetModuleFileNameW(
        module, path, static_cast<DWORD>(std::size(path)));
    if (!length || length >= std::size(path)) return false;
    const wchar_t* fileName = path;
    for (const wchar_t* cursor = path; *cursor; ++cursor) {
        if (*cursor == L'\\' || *cursor == L'/') fileName = cursor + 1;
    }
    return _wcsicmp(fileName, L"d3d9.dll") == 0;
}

bool InstallInjectedD3D9ImportHooks(HMODULE selfModule) {
    // A normal installation is loaded by the game's d3d9 import already. The
    // TMLoader package uses the same binary under the name TMFOXR.dll, injected
    // before the suspended game resumes, so redirect only the two d3d9 imports
    // TrackMania uses to this module.
    DWORD status = 0;
    if (!IsTrackManiaGameProcess()) return false;
    status |= 1;
    g_tmLoaderInjectionStatus.store(status, std::memory_order_relaxed);
    if (IsD3D9ProxyFileName(selfModule)) return false;
    status |= 2;
    g_tmLoaderInjectionStatus.store(status, std::memory_order_relaxed);

    auto* const module = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    if (!module) return false;
    auto* const dos = reinterpret_cast<IMAGE_DOS_HEADER*>(module);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    auto* const nt = reinterpret_cast<IMAGE_NT_HEADERS32*>(module + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE ||
        nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR32_MAGIC) return false;
    status |= 4;
    g_tmLoaderInjectionStatus.store(status, std::memory_order_relaxed);
    const auto& importDirectory =
        nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!importDirectory.VirtualAddress ||
        importDirectory.Size < sizeof(IMAGE_IMPORT_DESCRIPTOR)) return false;
    status |= 8;
    g_tmLoaderInjectionStatus.store(status, std::memory_order_relaxed);

    auto* descriptor = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(
        module + importDirectory.VirtualAddress);
    bool patchedCreate9 = false;
    bool patchedPerf = false;
    for (; descriptor->Name; ++descriptor) {
        const char* const libraryName = reinterpret_cast<const char*>(
            module + descriptor->Name);
        if (_stricmp(libraryName, "d3d9.dll") != 0) continue;
        status |= 16;
        g_tmLoaderInjectionStatus.store(status, std::memory_order_relaxed);

        auto* names = reinterpret_cast<IMAGE_THUNK_DATA32*>(module +
            (descriptor->OriginalFirstThunk ? descriptor->OriginalFirstThunk
                                            : descriptor->FirstThunk));
        auto* functions = reinterpret_cast<IMAGE_THUNK_DATA32*>(
            module + descriptor->FirstThunk);
        for (; names->u1.AddressOfData; ++names, ++functions) {
            if (IMAGE_SNAP_BY_ORDINAL32(names->u1.Ordinal)) continue;
            auto* const import = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(
                module + names->u1.AddressOfData);
            uintptr_t replacement = 0;
            if (std::strcmp(reinterpret_cast<const char*>(import->Name),
                            "Direct3DCreate9") == 0) {
                replacement = reinterpret_cast<uintptr_t>(&Direct3DCreate9);
                status |= 32;
                patchedCreate9 = true;
            } else if (std::strcmp(reinterpret_cast<const char*>(import->Name),
                                   "D3DPERF_SetOptions") == 0) {
                replacement = reinterpret_cast<uintptr_t>(&D3DPERF_SetOptions);
                status |= 64;
                patchedPerf = true;
            } else {
                continue;
            }

            DWORD oldProtection = 0;
            if (!VirtualProtect(&functions->u1.Function, sizeof(functions->u1.Function),
                                PAGE_READWRITE, &oldProtection)) {
                if (replacement == reinterpret_cast<uintptr_t>(&Direct3DCreate9)) {
                    patchedCreate9 = false;
                } else {
                    patchedPerf = false;
                }
                continue;
            }
            functions->u1.Function = static_cast<DWORD>(replacement);
            if (replacement == reinterpret_cast<uintptr_t>(&Direct3DCreate9)) {
                status |= 128;
            } else {
                status |= 256;
            }
            DWORD ignored = 0;
            VirtualProtect(&functions->u1.Function, sizeof(functions->u1.Function),
                           oldProtection, &ignored);
        }
        break;
    }
    FlushInstructionCache(GetCurrentProcess(), nullptr, 0);
    g_tmLoaderIatHookInstalled.store(
        patchedCreate9 && patchedPerf, std::memory_order_relaxed);
    g_tmLoaderInjectionStatus.store(status, std::memory_order_relaxed);
    return patchedCreate9 && patchedPerf;
}

using VehicleSetVisibilityFn = void(__thiscall*)(void*, void*, int, int, int);
VehicleSetVisibilityFn g_originalVehicleSetVisibility = nullptr;
void** g_vehicleSetVisibilitySlot = nullptr;
std::atomic<bool> g_vehicleVisibilityOverrideLogged = false;
std::atomic<bool> g_horizonLockLogged = false;
std::atomic<bool> g_vrDisabledForIncompatibleGraphics = false;
std::atomic<bool> g_incompatibleGraphicsWarningShown = false;
void* g_lastDetectedChallenge = nullptr;
// The CTrackMania game object, captured by the vehicle visibility hook.
std::atomic<void*> g_trackManiaApp{nullptr};
// CGameApp::GetChallenge returns [this+0x198]; see DetectActiveVehicleProfile.
constexpr size_t kGameAppChallengeOffset = 0x198;
ULONGLONG g_nextVehicleDetectionAttempt = 0;
bool g_vehicleDetectionFailureLogged = false;

bool IsReadableRange(const void* address, size_t size) {
    if (!address || !size) return false;
    MEMORY_BASIC_INFORMATION memory{};
    if (!VirtualQuery(address, &memory, sizeof(memory)) || memory.State != MEM_COMMIT) return false;
    if ((memory.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) return false;
    const uintptr_t start = reinterpret_cast<uintptr_t>(address);
    const uintptr_t end = reinterpret_cast<uintptr_t>(memory.BaseAddress) + memory.RegionSize;
    return start <= end && size <= end - start;
}

bool ReadTrackManiaWideString(const void* owner, size_t offset, std::wstring& value) {
    struct GameWideString {
        int32_t length;
        const wchar_t* characters;
    } string{};
    const auto* address = static_cast<const uint8_t*>(owner) + offset;
    if (!IsReadableRange(address, sizeof(string))) return false;
    std::memcpy(&string, address, sizeof(string));
    if (string.length <= 0 || string.length > 64 ||
        !IsReadableRange(string.characters, static_cast<size_t>(string.length) * sizeof(wchar_t))) return false;
    value.assign(string.characters, static_cast<size_t>(string.length));
    return true;
}

bool VehicleProfileFromCollectionName(const std::wstring& name, VehicleProfile& profile) {
    constexpr std::array<const wchar_t*, kVehicleProfileCount> names{
        L"Stadium", L"Island", L"Desert", L"Rally", L"Bay", L"Coast", L"Snow"};
    for (size_t index = 0; index < names.size(); ++index) {
        if (_wcsicmp(name.c_str(), names[index]) != 0) continue;
        profile = static_cast<VehicleProfile>(index);
        return true;
    }
    return false;
}

void DetectActiveVehicleProfile(void* game) {
    if (!game) return;
    // Verified against the supported United Forever executable and independently
    // documented by ModTMNF: CGameApp::GetChallenge returns [this+0x198], the
    // challenge's CGameCtnCollection* is +0x90, and its DisplayName StringInt is
    // +0x48. These bounded reads replace the previous unsafe object-graph probe.
    constexpr size_t challengeOffset = kGameAppChallengeOffset;
    constexpr size_t collectionOffset = 0x90;
    constexpr size_t displayNameOffset = 0x48;
    void* challenge = nullptr;
    const auto* challengeAddress = static_cast<const uint8_t*>(game) + challengeOffset;
    if (!IsReadableRange(challengeAddress, sizeof(challenge))) return;
    std::memcpy(&challenge, challengeAddress, sizeof(challenge));
    if (!challenge) return;

    const ULONGLONG now = GetTickCount64();
    if (challenge == g_lastDetectedChallenge && now < g_nextVehicleDetectionAttempt) return;
    g_nextVehicleDetectionAttempt = now + 1000;

    void* collection = nullptr;
    const auto* collectionAddress = static_cast<const uint8_t*>(challenge) + collectionOffset;
    if (IsReadableRange(collectionAddress, sizeof(collection))) {
        std::memcpy(&collection, collectionAddress, sizeof(collection));
    }
    std::wstring collectionName;
    VehicleProfile detected = VehicleProfile::Stadium;
    const bool found = collection && ReadTrackManiaWideString(collection, displayNameOffset, collectionName) &&
        VehicleProfileFromCollectionName(collectionName, detected);
    if (!found) {
        if (!g_vehicleDetectionFailureLogged) {
            g_vehicleDetectionFailureLogged = true;
            std::ostringstream message;
            message << "Could not identify the active challenge collection from its display name";
            if (!collectionName.empty()) {
                message << " (UTF-16 length " << collectionName.size() << ")";
            }
            message << "; retaining the current cockpit profile.";
            tmoxr::log::Warn(message.str());
        }
        return;
    }

    const bool challengeChanged = challenge != g_lastDetectedChallenge;
    g_lastDetectedChallenge = challenge;
    g_vehicleDetectionFailureLogged = false;
    const VehicleProfile previous = g_cameraSettings.activeVehicleProfile.exchange(detected, std::memory_order_relaxed);
    if (previous == detected && !challengeChanged) return;
    const size_t index = static_cast<size_t>(detected);
    const auto& offset = g_cameraSettings.vehicleProfiles[index];
    std::ostringstream message;
    message << "Detected " << kVehicleProfileNames[index] << " challenge collection; cockpit offset right/up/forward=("
            << offset.right.load(std::memory_order_relaxed) << ","
            << offset.up.load(std::memory_order_relaxed) << ","
            << offset.forward.load(std::memory_order_relaxed) << ") metres.";
    tmoxr::log::Info(message.str());
}

float ReadIniFloat(const std::filesystem::path& path, const wchar_t* key, float defaultValue,
                   const wchar_t* section = L"Camera") {
    wchar_t defaultText[32]{};
    swprintf_s(defaultText, L"%.3f", defaultValue);
    wchar_t value[64]{};
    GetPrivateProfileStringW(section, key, defaultText, value, static_cast<DWORD>(std::size(value)), path.c_str());
    wchar_t* end = nullptr;
    const float parsed = std::wcstof(value, &end);
    return end != value && std::isfinite(parsed) ? parsed : defaultValue;
}

struct NamedVirtualKey {
    const wchar_t* configurationName;
    const char* displayName;
    UINT virtualKey;
};

constexpr std::array kNamedVirtualKeys{
    NamedVirtualKey{L"Backspace", "Backspace", VK_BACK},
    NamedVirtualKey{L"Tab", "Tab", VK_TAB},
    NamedVirtualKey{L"Enter", "Enter", VK_RETURN},
    NamedVirtualKey{L"Pause", "Pause", VK_PAUSE},
    NamedVirtualKey{L"CapsLock", "Caps Lock", VK_CAPITAL},
    NamedVirtualKey{L"Space", "Space", VK_SPACE},
    NamedVirtualKey{L"PageUp", "Page Up", VK_PRIOR},
    NamedVirtualKey{L"PageDown", "Page Down", VK_NEXT},
    NamedVirtualKey{L"End", "End", VK_END},
    NamedVirtualKey{L"Home", "Home", VK_HOME},
    NamedVirtualKey{L"Left", "Left Arrow", VK_LEFT},
    NamedVirtualKey{L"Up", "Up Arrow", VK_UP},
    NamedVirtualKey{L"Right", "Right Arrow", VK_RIGHT},
    NamedVirtualKey{L"Down", "Down Arrow", VK_DOWN},
    NamedVirtualKey{L"PrintScreen", "Print Screen", VK_SNAPSHOT},
    NamedVirtualKey{L"Insert", "Insert", VK_INSERT},
    NamedVirtualKey{L"Delete", "Delete", VK_DELETE},
    NamedVirtualKey{L"ScrollLock", "Scroll Lock", VK_SCROLL},
    NamedVirtualKey{L"Semicolon", "Semicolon", VK_OEM_1},
    NamedVirtualKey{L"Equals", "Equals", VK_OEM_PLUS},
    NamedVirtualKey{L"Comma", "Comma", VK_OEM_COMMA},
    NamedVirtualKey{L"Minus", "Minus", VK_OEM_MINUS},
    NamedVirtualKey{L"Period", "Period", VK_OEM_PERIOD},
    NamedVirtualKey{L"Slash", "Slash", VK_OEM_2},
    NamedVirtualKey{L"Backtick", "Backtick", VK_OEM_3},
    NamedVirtualKey{L"LeftBracket", "Left Bracket", VK_OEM_4},
    NamedVirtualKey{L"Backslash", "Backslash", VK_OEM_5},
    NamedVirtualKey{L"RightBracket", "Right Bracket", VK_OEM_6},
    NamedVirtualKey{L"Quote", "Quote", VK_OEM_7},
};

std::wstring NormalizeVirtualKeyName(const wchar_t* text) {
    std::wstring normalized;
    if (!text) return normalized;
    for (; *text; ++text) {
        if (std::iswalnum(*text)) normalized.push_back(static_cast<wchar_t>(std::towupper(*text)));
    }
    return normalized;
}

UINT ParseSettingsOverlayKey(const wchar_t* text) {
    const std::wstring name = NormalizeVirtualKeyName(text);
    if (name.size() == 1) {
        const wchar_t character = name.front();
        if ((character >= L'A' && character <= L'Z') ||
            (character >= L'0' && character <= L'9')) {
            return static_cast<UINT>(character);
        }
    }
    if (name.size() >= 2 && name.front() == L'F') {
        wchar_t* end = nullptr;
        const unsigned long number = std::wcstoul(name.c_str() + 1, &end, 10);
        if (end && *end == L'\0' && number >= 1 && number <= 24) {
            return VK_F1 + static_cast<UINT>(number - 1);
        }
    }
    constexpr wchar_t numpadPrefix[] = L"NUMPAD";
    if (name.starts_with(numpadPrefix) && name.size() == 7 &&
        name.back() >= L'0' && name.back() <= L'9') {
        return VK_NUMPAD0 + static_cast<UINT>(name.back() - L'0');
    }
    struct NumpadKey { const wchar_t* name; UINT virtualKey; };
    constexpr std::array numpadKeys{
        NumpadKey{L"MULTIPLY", VK_MULTIPLY}, NumpadKey{L"ADD", VK_ADD},
        NumpadKey{L"SEPARATOR", VK_SEPARATOR}, NumpadKey{L"SUBTRACT", VK_SUBTRACT},
        NumpadKey{L"DECIMAL", VK_DECIMAL}, NumpadKey{L"DIVIDE", VK_DIVIDE},
    };
    for (const auto& key : numpadKeys) {
        if (name == key.name) return key.virtualKey;
    }
    for (const auto& key : kNamedVirtualKeys) {
        if (name == NormalizeVirtualKeyName(key.configurationName)) return key.virtualKey;
    }
    return 0;
}

std::wstring SettingsOverlayKeyConfigurationName(UINT virtualKey) {
    if ((virtualKey >= '0' && virtualKey <= '9') ||
        (virtualKey >= 'A' && virtualKey <= 'Z')) {
        return std::wstring(1, static_cast<wchar_t>(virtualKey));
    }
    if (virtualKey >= VK_F1 && virtualKey <= VK_F24) {
        return L"F" + std::to_wstring(virtualKey - VK_F1 + 1);
    }
    if (virtualKey >= VK_NUMPAD0 && virtualKey <= VK_NUMPAD9) {
        return L"Numpad" + std::to_wstring(virtualKey - VK_NUMPAD0);
    }
    switch (virtualKey) {
    case VK_MULTIPLY: return L"Multiply";
    case VK_ADD: return L"Add";
    case VK_SEPARATOR: return L"Separator";
    case VK_SUBTRACT: return L"Subtract";
    case VK_DECIMAL: return L"Decimal";
    case VK_DIVIDE: return L"Divide";
    default: break;
    }
    for (const auto& key : kNamedVirtualKeys) {
        if (key.virtualKey == virtualKey) return key.configurationName;
    }
    return L"F10";
}

std::string SettingsOverlayKeyDisplayName(UINT virtualKey) {
    for (const auto& key : kNamedVirtualKeys) {
        if (key.virtualKey == virtualKey) return key.displayName;
    }
    const std::wstring name = SettingsOverlayKeyConfigurationName(virtualKey);
    std::string displayName;
    displayName.reserve(name.size());
    for (const wchar_t character : name) {
        displayName.push_back(static_cast<char>(character));
    }
    return displayName;
}

// Graphics.MSAA accepts 0/1 (off), 2, 4 or 8; anything else rounds down to the
// nearest supported count so a typo cannot request an exotic sample count.
int NormalizeEyeMsaaSamples(int samples) {
    if (samples >= 8) return 8;
    if (samples >= 4) return 4;
    if (samples >= 2) return 2;
    return 0;
}

// [Controllers] button bindings. A key the ini lacks keeps the built-in
// binding; a value that does not parse is logged and keeps it too.
tmoxr::ControllerBindings ReadControllerBindings(const std::filesystem::path& path) {
    tmoxr::ControllerBindings bindings;
    const auto read = [&](const wchar_t* key, const std::string& fallback) {
        wchar_t text[256]{};
        // The fallback names are ASCII.
        GetPrivateProfileStringW(L"Controllers", key, std::wstring(fallback.begin(), fallback.end()).c_str(),
                                 text, static_cast<DWORD>(std::size(text)), path.c_str());
        return std::wstring(text);
    };
    const auto warn = [](const wchar_t* key, const std::wstring& value, const std::string& fallback) {
        tmoxr::log::Warn("Unrecognised Controllers." + NarrowAscii(key) + "=" + NarrowAscii(value) +
            "; using " + fallback + ".");
    };
    const auto buttons = [&](const wchar_t* key, uint32_t& target) {
        const std::string fallback = tmoxr::ControllerButtonsName(target);
        const std::wstring value = read(key, fallback);
        if (!tmoxr::ParseControllerButtons(value, target)) warn(key, value, fallback);
    };
    const auto stick = [&](const wchar_t* key, tmoxr::ControllerStick& target) {
        const std::string fallback = target == tmoxr::ControllerStick::Right ? "RightStick" : "LeftStick";
        const std::wstring value = read(key, fallback);
        if (!tmoxr::ParseControllerStick(value, target)) warn(key, value, fallback);
    };
    buttons(L"Accelerate", bindings.accelerate);
    buttons(L"Brake", bindings.brake);
    buttons(L"Respawn", bindings.respawn);
    buttons(L"Restart", bindings.restart);
    buttons(L"Pause", bindings.pause);
    buttons(L"Camera", bindings.camera);
    stick(L"Steer", bindings.steer);
    buttons(L"MenuSelect", bindings.menuSelect);
    buttons(L"MenuBack", bindings.menuBack);
    stick(L"MenuNavigate", bindings.menuNavigate);
    buttons(L"VrSettings", bindings.vrSettings);
    return bindings;
}

void ReadCameraSettings(bool reloaded) {
    const auto& path = g_cameraSettings.configurationPath;
    const float worldScalePercent = std::clamp(
        ReadIniFloat(path, L"WorldScalePercent", 100.0f, L"VR"), 0.5f, 100.0f);
    const bool recenterOnTrackingJump =
        GetPrivateProfileIntW(L"VR", L"RecenterOnTrackingJump", 1, path.c_str()) != 0;
    const bool enabled = GetPrivateProfileIntW(L"Camera", L"CockpitEnabled", 1, path.c_str()) != 0;
    // Keep the original Camera keys as the fallback so an existing installation
    // retains its Stadium calibration until the new named sections are added.
    const float legacyRight = ReadIniFloat(path, L"CockpitOffsetRight", 0.0f);
    const float legacyUp = ReadIniFloat(path, L"CockpitOffsetUp", -0.45f);
    const float legacyForward = ReadIniFloat(path, L"CockpitOffsetForward", -0.65f);
    for (size_t index = 0; index < kVehicleProfileCount; ++index) {
        auto& profile = g_cameraSettings.vehicleProfiles[index];
        profile.right.store(ReadIniFloat(path, L"CockpitOffsetRight", legacyRight,
            kVehicleProfileSections[index]), std::memory_order_relaxed);
        profile.up.store(ReadIniFloat(path, L"CockpitOffsetUp", legacyUp,
            kVehicleProfileSections[index]), std::memory_order_relaxed);
        profile.forward.store(ReadIniFloat(path, L"CockpitOffsetForward", legacyForward,
            kVehicleProfileSections[index]), std::memory_order_relaxed);
    }
    const float nearClip = std::clamp(ReadIniFloat(path, L"CockpitNearClip", 0.05f), 0.01f, 0.5f);
    const bool farClipOverride =
        GetPrivateProfileIntW(L"Camera", L"FarClipOverride", 0, path.c_str()) != 0;
    const float farClip = std::clamp(ReadIniFloat(path, L"FarClip", 5000.0f), 50.0f, 50000.0f);
    const bool disableClouds =
        GetPrivateProfileIntW(L"Graphics", L"DisableClouds", 0, path.c_str()) != 0;
    wchar_t cloudShaderText[2048]{};
    GetPrivateProfileStringW(L"Graphics", L"CloudDraws", L"", cloudShaderText,
                             static_cast<DWORD>(std::size(cloudShaderText)), path.c_str());
    g_cloudSignatures = ParseDrawSignatures(cloudShaderText);
    const int eyeMsaaSamples = NormalizeEyeMsaaSamples(
        static_cast<int>(GetPrivateProfileIntW(L"Graphics", L"MSAA", 0, path.c_str())));
    const bool horizonLock = GetPrivateProfileIntW(L"Camera", L"HorizonLock", 1, path.c_str()) != 0;
    const float horizonReleaseStart =
        std::clamp(ReadIniFloat(path, L"HorizonLockReleaseStart", 35.0f), 0.0f, 80.0f);
    const float horizonReleaseEnd = std::clamp(
        ReadIniFloat(path, L"HorizonLockReleaseEnd", 70.0f), horizonReleaseStart + 1.0f, 89.0f);
    const bool mirrorEyeToDesktop =
        GetPrivateProfileIntW(L"Performance", L"MirrorEyeToDesktop", 1, path.c_str()) != 0;
    const bool d3d9On12 =
        GetPrivateProfileIntW(L"Performance", L"D3D9On12", 1, path.c_str()) != 0;
    const bool frustumCullingFix =
        GetPrivateProfileIntW(L"Performance", L"FrustumCullingFix", 0, path.c_str()) != 0;
    const int videoMemoryMB = std::clamp(
        static_cast<int>(GetPrivateProfileIntW(
            L"Compatibility", L"VideoMemoryMB", 2048, path.c_str())),
        0, 2048);
    const bool verboseDiagnostics =
        GetPrivateProfileIntW(L"Diagnostics", L"Verbose", 0, path.c_str()) != 0;
    tmoxr::SetVrControllersEnabled(
        GetPrivateProfileIntW(L"Controllers", L"Enabled", 1, path.c_str()) != 0);
    tmoxr::SetControllerBindings(ReadControllerBindings(path));
    wchar_t settingsKeyText[64]{};
    GetPrivateProfileStringW(L"Interface", L"SettingsToggleKey", L"F10",
                             settingsKeyText, static_cast<DWORD>(std::size(settingsKeyText)),
                             path.c_str());
    UINT settingsToggleKey = ParseSettingsOverlayKey(settingsKeyText);
    if (!IsSupportedSettingsOverlayKey(settingsToggleKey)) {
        tmoxr::log::Warn("Unsupported Interface.SettingsToggleKey; using F10.");
        settingsToggleKey = VK_F10;
    }
    g_cameraSettings.worldScalePercent.store(worldScalePercent, std::memory_order_relaxed);
    g_cameraSettings.recenterOnTrackingJump.store(recenterOnTrackingJump, std::memory_order_relaxed);
    g_cameraSettings.cockpitEnabled.store(enabled, std::memory_order_relaxed);
    g_cameraSettings.cockpitNearClip.store(nearClip, std::memory_order_relaxed);
    g_cameraSettings.farClipOverride.store(farClipOverride, std::memory_order_relaxed);
    g_cameraSettings.farClip.store(farClip, std::memory_order_relaxed);
    g_cameraSettings.disableClouds.store(disableClouds, std::memory_order_relaxed);
    g_cameraSettings.eyeMsaaSamples.store(eyeMsaaSamples, std::memory_order_relaxed);
    g_cameraSettings.horizonLock.store(horizonLock, std::memory_order_relaxed);
    g_cameraSettings.horizonLockReleaseStart.store(horizonReleaseStart, std::memory_order_relaxed);
    g_cameraSettings.horizonLockReleaseEnd.store(horizonReleaseEnd, std::memory_order_relaxed);
    g_cameraSettings.mirrorEyeToDesktop.store(mirrorEyeToDesktop, std::memory_order_relaxed);
    g_cameraSettings.d3d9On12.store(d3d9On12, std::memory_order_relaxed);
    g_cameraSettings.frustumCullingFix.store(frustumCullingFix, std::memory_order_relaxed);
    g_cameraSettings.videoMemoryMB.store(videoMemoryMB, std::memory_order_relaxed);
    g_cameraSettings.verboseDiagnostics.store(verboseDiagnostics, std::memory_order_relaxed);
    g_settingsOverlayToggleKey.store(settingsToggleKey, std::memory_order_relaxed);
    tmoxr::VrBridge::Instance().SetRecenterOnTrackingJump(recenterOnTrackingJump);
    tmoxr::VrBridge::Instance().SetVerboseDiagnostics(verboseDiagnostics);
    const auto activeProfile = g_cameraSettings.activeVehicleProfile.load(std::memory_order_relaxed);
    const auto& activeOffset = g_cameraSettings.vehicleProfiles[static_cast<size_t>(activeProfile)];
    tmoxr::log::Info(std::string(reloaded ? "Reloaded" : "Loaded") +
        " VR configuration: world scale=" + std::to_string(worldScalePercent) +
        "%, recenter on tracking jump=" + std::to_string(recenterOnTrackingJump) +
        ", cockpit camera enabled=" + std::to_string(enabled) +
        ", active vehicle=" + kVehicleProfileNames[static_cast<size_t>(activeProfile)] +
        ", right/up/forward=(" + std::to_string(activeOffset.right.load(std::memory_order_relaxed)) + "," +
        std::to_string(activeOffset.up.load(std::memory_order_relaxed)) + "," +
        std::to_string(activeOffset.forward.load(std::memory_order_relaxed)) +
        ") metres, near clip=" + std::to_string(nearClip) +
        " metres, far clip=" + (farClipOverride ? std::to_string(farClip) + " metres" : std::string("game default")) +
        ", clouds disabled=" + std::to_string(disableClouds) +
        " (" + std::to_string(g_cloudSignatures.size()) + " marked cloud draw types)" +
        ", eye MSAA=" + (eyeMsaaSamples > 1 ? std::to_string(eyeMsaaSamples) + "x" : std::string("off")) +
        ", horizon lock=" + std::to_string(horizonLock) +
        ", adaptive release=" + std::to_string(horizonReleaseStart) + "-" +
        std::to_string(horizonReleaseEnd) + " degrees, mirror eye to desktop=" +
        std::to_string(mirrorEyeToDesktop) + ", D3D9On12=" + std::to_string(d3d9On12) +
        ", frustum culling fix=" + std::to_string(frustumCullingFix) +
        ", configured video memory=" + std::to_string(videoMemoryMB) + " MB" +
        ", settings key=" + SettingsOverlayKeyDisplayName(settingsToggleKey) +
        ", verbose diagnostics=" +
        std::to_string(verboseDiagnostics) + ".");
}

void LoadCameraSettings() {
    if (g_cameraSettings.loaded) return;
    g_cameraSettings.loaded = true;
    const auto configurationPath = tmoxr::UserDataFilePath(L"TMFOXR.ini");
    if (configurationPath.empty()) {
        tmoxr::log::Warn("Could not locate TMFOXR.ini; using the default cockpit camera offset.");
        return;
    }
    if (GetFileAttributesW(configurationPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        const auto packagedConfiguration = tmoxr::ModuleFilePath(L"TMFOXR.defaults.ini");
        if (CopyFileW(packagedConfiguration.c_str(), configurationPath.c_str(), TRUE)) {
            tmoxr::log::Info("Created the persistent configuration at " +
                configurationPath.string() + ".");
        }
    }
    g_cameraSettings.configurationPath = configurationPath;
    ReadCameraSettings(false);
    WIN32_FILE_ATTRIBUTE_DATA attributes{};
    if (GetFileAttributesExW(g_cameraSettings.configurationPath.c_str(), GetFileExInfoStandard, &attributes)) {
        g_cameraSettings.configurationWriteTime = attributes.ftLastWriteTime;
        g_cameraSettings.haveConfigurationWriteTime = true;
    }
}

void ReloadCameraSettingsIfChanged() {
    if (g_cameraSettings.configurationPath.empty()) return;
    const ULONGLONG now = GetTickCount64();
    if (now < g_cameraSettings.nextConfigurationCheck) return;
    g_cameraSettings.nextConfigurationCheck = now + 250;
    WIN32_FILE_ATTRIBUTE_DATA attributes{};
    if (!GetFileAttributesExW(g_cameraSettings.configurationPath.c_str(), GetFileExInfoStandard, &attributes)) return;
    if (g_cameraSettings.haveConfigurationWriteTime &&
        CompareFileTime(&attributes.ftLastWriteTime, &g_cameraSettings.configurationWriteTime) == 0) return;
    g_cameraSettings.configurationWriteTime = attributes.ftLastWriteTime;
    g_cameraSettings.haveConfigurationWriteTime = true;
    ReadCameraSettings(true);
}

bool WriteOverlayIniValue(const wchar_t* section, const wchar_t* key,
                          const std::wstring& value) {
    if (g_cameraSettings.configurationPath.empty()) return false;
    return WritePrivateProfileStringW(section, key, value.c_str(),
                                      g_cameraSettings.configurationPath.c_str()) != FALSE;
}

std::wstring OverlayFloatText(float value) {
    wchar_t text[32]{};
    swprintf_s(text, L"%.3f", value);
    return text;
}

void RefreshConfigurationWriteTime() {
    WIN32_FILE_ATTRIBUTE_DATA attributes{};
    if (GetFileAttributesExW(g_cameraSettings.configurationPath.c_str(),
                             GetFileExInfoStandard, &attributes)) {
        g_cameraSettings.configurationWriteTime = attributes.ftLastWriteTime;
        g_cameraSettings.haveConfigurationWriteTime = true;
        g_cameraSettings.nextConfigurationCheck = GetTickCount64() + 250;
    }
}

bool SaveSettingsOverlayConfiguration() {
    if (g_cameraSettings.configurationPath.empty()) return false;
    bool succeeded = true;
    const auto writeBool = [&](const wchar_t* section, const wchar_t* key, bool value) {
        succeeded = WriteOverlayIniValue(section, key, value ? L"1" : L"0") && succeeded;
    };
    const auto writeFloat = [&](const wchar_t* section, const wchar_t* key, float value) {
        succeeded = WriteOverlayIniValue(section, key, OverlayFloatText(value)) && succeeded;
    };

    writeFloat(L"VR", L"WorldScalePercent",
               g_cameraSettings.worldScalePercent.load(std::memory_order_relaxed));
    writeBool(L"VR", L"RecenterOnTrackingJump",
              g_cameraSettings.recenterOnTrackingJump.load(std::memory_order_relaxed));
    writeBool(L"Camera", L"CockpitEnabled",
              g_cameraSettings.cockpitEnabled.load(std::memory_order_relaxed));
    writeFloat(L"Camera", L"CockpitNearClip",
               g_cameraSettings.cockpitNearClip.load(std::memory_order_relaxed));
    writeBool(L"Camera", L"FarClipOverride",
              g_cameraSettings.farClipOverride.load(std::memory_order_relaxed));
    writeFloat(L"Camera", L"FarClip",
               g_cameraSettings.farClip.load(std::memory_order_relaxed));
    writeBool(L"Graphics", L"DisableClouds",
              g_cameraSettings.disableClouds.load(std::memory_order_relaxed));
    succeeded = WriteOverlayIniValue(L"Graphics", L"CloudDraws",
                                     DrawSignatureListText(g_cloudSignatures)) && succeeded;
    succeeded = WriteOverlayIniValue(L"Graphics", L"MSAA", std::to_wstring(
        g_cameraSettings.eyeMsaaSamples.load(std::memory_order_relaxed))) && succeeded;
    writeBool(L"Camera", L"HorizonLock",
              g_cameraSettings.horizonLock.load(std::memory_order_relaxed));
    writeFloat(L"Camera", L"HorizonLockReleaseStart",
               g_cameraSettings.horizonLockReleaseStart.load(std::memory_order_relaxed));
    writeFloat(L"Camera", L"HorizonLockReleaseEnd",
               g_cameraSettings.horizonLockReleaseEnd.load(std::memory_order_relaxed));
    for (size_t index = 0; index < kVehicleProfileCount; ++index) {
        const auto& profile = g_cameraSettings.vehicleProfiles[index];
        writeFloat(kVehicleProfileSections[index], L"CockpitOffsetRight",
                   profile.right.load(std::memory_order_relaxed));
        writeFloat(kVehicleProfileSections[index], L"CockpitOffsetUp",
                   profile.up.load(std::memory_order_relaxed));
        writeFloat(kVehicleProfileSections[index], L"CockpitOffsetForward",
                   profile.forward.load(std::memory_order_relaxed));
    }
    writeBool(L"Performance", L"FrustumCullingFix",
              g_cameraSettings.frustumCullingFix.load(std::memory_order_relaxed));
    writeBool(L"Performance", L"MirrorEyeToDesktop",
              g_cameraSettings.mirrorEyeToDesktop.load(std::memory_order_relaxed));
    writeBool(L"Performance", L"D3D9On12",
              g_cameraSettings.d3d9On12.load(std::memory_order_relaxed));
    succeeded = WriteOverlayIniValue(
        L"Interface", L"SettingsToggleKey",
        SettingsOverlayKeyConfigurationName(
            g_settingsOverlayToggleKey.load(std::memory_order_relaxed))) && succeeded;
    writeBool(L"Diagnostics", L"Verbose",
              g_cameraSettings.verboseDiagnostics.load(std::memory_order_relaxed));
    {
        const tmoxr::ControllerBindings bindings = tmoxr::GetControllerBindings();
        const auto writeButtons = [&](const wchar_t* key, uint32_t buttons) {
            // No button is written as an empty value, as the ini comments describe.
            const std::string name = buttons ? tmoxr::ControllerButtonsName(buttons) : std::string();
            succeeded = WriteOverlayIniValue(L"Controllers", key,
                                             std::wstring(name.begin(), name.end())) && succeeded;
        };
        const auto writeStick = [&](const wchar_t* key, tmoxr::ControllerStick stick) {
            succeeded = WriteOverlayIniValue(L"Controllers", key,
                stick == tmoxr::ControllerStick::Right ? L"RightStick" : L"LeftStick") && succeeded;
        };
        writeButtons(L"Accelerate", bindings.accelerate);
        writeButtons(L"Brake", bindings.brake);
        writeButtons(L"Respawn", bindings.respawn);
        writeButtons(L"Restart", bindings.restart);
        writeButtons(L"Pause", bindings.pause);
        writeButtons(L"Camera", bindings.camera);
        writeStick(L"Steer", bindings.steer);
        writeButtons(L"MenuSelect", bindings.menuSelect);
        writeButtons(L"MenuBack", bindings.menuBack);
        writeStick(L"MenuNavigate", bindings.menuNavigate);
        writeButtons(L"VrSettings", bindings.vrSettings);
    }
    WritePrivateProfileStringW(nullptr, nullptr, nullptr,
                               g_cameraSettings.configurationPath.c_str());
    if (succeeded) {
        g_settingsOverlayDirty = false;
        RefreshConfigurationWriteTime();
    } else {
        static bool failureLogged = false;
        if (!failureLogged) {
            failureLogged = true;
            tmoxr::log::Warn("The in-headset settings panel could not save TMFOXR.ini.");
        }
    }
    return succeeded;
}

void QueueSettingsOverlaySave() {
    g_settingsOverlayDirty = true;
    g_settingsOverlaySaveAt = GetTickCount64() + 350;
}

bool ResetSettingsOverlayConfiguration() {
    if (g_cameraSettings.configurationPath.empty()) return false;
    const auto packagedConfiguration =
        tmoxr::ModuleFilePath(L"TMFOXR.defaults.ini");
    if (!CopyFileW(packagedConfiguration.c_str(),
                   g_cameraSettings.configurationPath.c_str(), FALSE)) {
        tmoxr::log::Warn(
            "Could not reset TMFOXR.ini from the packaged defaults. Windows error=" +
            std::to_string(GetLastError()) + ".");
        return false;
    }

    g_settingsOverlayDirty = false;
    g_settingsOverlayCapturingKey = false;
    ReadCameraSettings(true);
    RefreshConfigurationWriteTime();
    g_settingsOverlayVehicleProfile = static_cast<int>(
        g_cameraSettings.activeVehicleProfile.load(std::memory_order_relaxed));
    tmoxr::log::Info("Reset all settings to the packaged defaults.");
    return true;
}

void AssignSettingsOverlayToggleKey(UINT virtualKey) {
    if (!IsSupportedSettingsOverlayKey(virtualKey)) return;
    g_settingsOverlayToggleKey.store(virtualKey, std::memory_order_relaxed);
    g_settingsOverlayCapturingKey = false;
    QueueSettingsOverlaySave();
    tmoxr::log::Info("Settings-panel toggle key changed to " +
                     SettingsOverlayKeyDisplayName(virtualKey) + ".");
}

void SetSettingsOverlayOpen(bool open) {
    if (g_settingsOverlayOpen == open) return;
    g_settingsOverlayOpen = open;
    if (open) {
        g_settingsOverlayHintUntil = 0;
        g_settingsOverlayVehicleProfile = static_cast<int>(
            g_cameraSettings.activeVehicleProfile.load(std::memory_order_relaxed));
        RECT clip{};
        if (GetClipCursor(&clip)) {
            const RECT desktop{GetSystemMetrics(SM_XVIRTUALSCREEN),
                               GetSystemMetrics(SM_YVIRTUALSCREEN),
                               GetSystemMetrics(SM_XVIRTUALSCREEN) + GetSystemMetrics(SM_CXVIRTUALSCREEN),
                               GetSystemMetrics(SM_YVIRTUALSCREEN) + GetSystemMetrics(SM_CYVIRTUALSCREEN)};
            g_settingsOverlayPreviousClip = clip;
            g_settingsOverlayHadCursorClip = !EqualRect(&clip, &desktop);
        }
        ClipCursor(nullptr);
    } else {
        g_settingsOverlayCapturingKey = false;
        if (g_settingsOverlayDirty) SaveSettingsOverlayConfiguration();
        if (g_settingsOverlayHadCursorClip) ClipCursor(&g_settingsOverlayPreviousClip);
        g_settingsOverlayHadCursorClip = false;
    }
    if (g_settingsOverlayInitialized) ImGui::GetIO().MouseDrawCursor = open;
    tmoxr::SetControllerMenuCaptured(open);
    tmoxr::log::Info(std::string("In-headset settings panel ") +
                     (open ? "opened." : "closed."));
}

bool InitializeSettingsOverlay(IDirect3DDevice9* device, HWND window) {
    if (g_settingsOverlayInitialized) return true;
    if (!device || !window || !IsWindow(window)) return false;
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    // The VR controllers drive the panel as a gamepad (see
    // FeedSettingsOverlayController). X toggles the panel and is never sent
    // to ImGui, so it does not open ImGui's window switcher.
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    ImFontConfig fontConfiguration{};
    fontConfiguration.SizePixels = 18.0f;
    io.Fonts->AddFontDefault(&fontConfiguration);
    ImGui::StyleColorsDark();
    ImGuiStyle& style = ImGui::GetStyle();
    style.ScaleAllSizes(1.10f);
    style.WindowRounding = 7.0f;
    style.FrameRounding = 4.0f;
    style.WindowBorderSize = 1.0f;
    style.Colors[ImGuiCol_WindowBg].w = 0.96f;
    if (!ImGui_ImplWin32_Init(window)) {
        ImGui::DestroyContext();
        tmoxr::log::Warn("Could not initialize the Win32 settings-panel backend.");
        return false;
    }
    if (!ImGui_ImplDX9_Init(device)) {
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
        tmoxr::log::Warn("Could not initialize the Direct3D 9 settings-panel backend.");
        return false;
    }
    g_settingsOverlayInitialized = true;
    io.MouseDrawCursor = g_settingsOverlayOpen;
    g_settingsOverlayHintUntil = GetTickCount64() + 6000;
    tmoxr::log::Info("Initialized the in-headset settings panel; press " +
                     SettingsOverlayKeyDisplayName(
                         g_settingsOverlayToggleKey.load(std::memory_order_relaxed)) +
                     " to open it.");
    return true;
}

void ShutdownSettingsOverlay() {
    if (!g_settingsOverlayInitialized) return;
    if (g_settingsOverlayDirty) SaveSettingsOverlayConfiguration();
    if (g_settingsOverlayHadCursorClip) ClipCursor(&g_settingsOverlayPreviousClip);
    g_settingsOverlayHadCursorClip = false;
    g_settingsOverlayOpen = false;
    tmoxr::SetControllerMenuCaptured(false);
    g_settingsOverlayCapturingKey = false;
    g_settingsOverlayHintUntil = 0;
    ImGui_ImplDX9_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    g_settingsOverlayInitialized = false;
}

bool OverlayCheckbox(const char* label, std::atomic<bool>& setting) {
    bool value = setting.load(std::memory_order_relaxed);
    if (!ImGui::Checkbox(label, &value)) return false;
    setting.store(value, std::memory_order_relaxed);
    QueueSettingsOverlaySave();
    return true;
}

bool OverlaySlider(const char* label, std::atomic<float>& setting,
                   float minimum, float maximum, const char* format,
                   ImGuiSliderFlags flags = ImGuiSliderFlags_AlwaysClamp) {
    float value = setting.load(std::memory_order_relaxed);
    if (!ImGui::SliderFloat(label, &value, minimum, maximum, format, flags)) return false;
    setting.store(value, std::memory_order_relaxed);
    QueueSettingsOverlaySave();
    return true;
}

const char* ControllerButtonDisplayName(tmoxr::ControllerButton button) {
    static constexpr const char* kNames[] = {
        "A", "B", "X", "Y", "Menu", "Left trigger", "Right trigger", "Left grip", "Right grip",
        "Left stick press", "Right stick press"};
    return kNames[button];
}

std::string ControllerButtonsDisplayName(uint32_t buttons) {
    std::string name;
    for (uint32_t button = 0; button <= tmoxr::kRightThumbstickPress; ++button) {
        if (!(buttons & (1u << button))) continue;
        if (!name.empty()) name += " + ";
        name += ControllerButtonDisplayName(static_cast<tmoxr::ControllerButton>(button));
    }
    return name.empty() ? "None" : name;
}

// One row of the Controls tab: the action, then < value > arrows. Returns
// -1 or 1 when an arrow was pressed, else 0.
int ArrowPickerRow(const char* label, const char* value) {
    ImGui::PushID(label);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(label);
    ImGui::SameLine(ImGui::GetFontSize() * 11.0f);
    int step = 0;
    if (ImGui::ArrowButton("##previous", ImGuiDir_Left)) step = -1;
    ImGui::SameLine();
    const float valueStart = ImGui::GetCursorPosX();
    const float valueWidth = ImGui::GetFontSize() * 9.5f;
    ImGui::SetCursorPosX(valueStart + (valueWidth - ImGui::CalcTextSize(value).x) * 0.5f);
    ImGui::TextUnformatted(value);
    ImGui::SameLine(valueStart + valueWidth);
    if (ImGui::ArrowButton("##next", ImGuiDir_Right)) step = 1;
    ImGui::PopID();
    return step;
}

// Steps a binding through choices (button sets, with 0 for none). A set made
// of several buttons (only possible from the ini) steps on from its first
// button. Returns true when the value changed.
bool ControllerBindingRow(const char* label, uint32_t& buttons, const std::vector<uint32_t>& choices) {
    const int step = ArrowPickerRow(label, ControllerButtonsDisplayName(buttons).c_str());
    if (!step || choices.empty()) return false;

    int current = -1;
    for (size_t index = 0; index < choices.size(); ++index) {
        if (choices[index] == buttons) current = static_cast<int>(index);
    }
    if (current < 0) {
        // Not one of the choices: start from its first button, or the start.
        const uint32_t first = buttons & (~buttons + 1);
        for (size_t index = 0; index < choices.size(); ++index) {
            if (choices[index] == first) current = static_cast<int>(index);
        }
        if (current < 0) current = step > 0 ? -1 : 0;
    }
    const int count = static_cast<int>(choices.size());
    buttons = choices[static_cast<size_t>((current + step + count) % count)];
    return true;
}

// Either arrow switches between the two sticks.
bool ControllerStickRow(const char* label, tmoxr::ControllerStick& stick) {
    const bool right = stick == tmoxr::ControllerStick::Right;
    if (!ArrowPickerRow(label, right ? "Right stick" : "Left stick")) return false;
    stick = right ? tmoxr::ControllerStick::Left : tmoxr::ControllerStick::Right;
    return true;
}

// Under an action, names the other actions of its context that share one of
// its buttons: pressing it does both.
void ControllerConflictNote(size_t action, const std::vector<std::pair<const char*, uint32_t>>& context) {
    std::string others;
    for (size_t other = 0; other < context.size(); ++other) {
        if (other == action || !(context[other].second & context[action].second)) continue;
        if (!others.empty()) others += ", ";
        others += context[other].first;
    }
    if (others.empty()) return;
    ImGui::Indent(ImGui::GetFontSize() * 11.0f);
    ImGui::TextColored(ImVec4(1.0f, 0.82f, 0.25f, 1.0f), "Also does: %s", others.c_str());
    ImGui::Unindent(ImGui::GetFontSize() * 11.0f);
}

void BuildControlsTab() {
    tmoxr::ControllerBindings bindings = tmoxr::GetControllerBindings();
    const tmoxr::ControllerBindings before = bindings;

    // Any single button, or none.
    std::vector<uint32_t> anyButton{0};
    for (uint32_t button = 0; button <= tmoxr::kRightThumbstickPress; ++button) {
        anyButton.push_back(1u << button);
    }
    // The open/close button must not be one the panel itself uses (A, B,
    // triggers, grips): pressing it here would also close the panel. And it
    // cannot be none, which would leave no way back in without a keyboard.
    const std::vector<uint32_t> panelButton{
        1u << tmoxr::kButtonX, 1u << tmoxr::kButtonY, 1u << tmoxr::kLeftMenu,
        1u << tmoxr::kLeftThumbstickPress, 1u << tmoxr::kRightThumbstickPress};

    ImGui::TextWrapped("Use the arrows to pick the button for each action. Changes apply straight away.");

    ImGui::SeparatorText("Races");
    const std::vector<std::pair<const char*, uint32_t>> race{
        {"Accelerate", bindings.accelerate}, {"Brake", bindings.brake},
        {"Respawn", bindings.respawn}, {"Restart", bindings.restart},
        {"Pause", bindings.pause}, {"Change camera", bindings.camera},
        {"Open / close this panel", bindings.vrSettings}};
    uint32_t* raceBindings[] = {&bindings.accelerate, &bindings.brake, &bindings.respawn,
                                &bindings.restart, &bindings.pause, &bindings.camera};
    for (size_t action = 0; action < std::size(raceBindings); ++action) {
        ControllerBindingRow(race[action].first, *raceBindings[action], anyButton);
        ControllerConflictNote(action, race);
    }
    ControllerStickRow("Steer", bindings.steer);

    ImGui::SeparatorText("Game menus");
    const std::vector<std::pair<const char*, uint32_t>> menus{
        {"Select", bindings.menuSelect}, {"Back", bindings.menuBack},
        {"Open / close this panel", bindings.vrSettings}};
    uint32_t* menuBindings[] = {&bindings.menuSelect, &bindings.menuBack};
    for (size_t action = 0; action < std::size(menuBindings); ++action) {
        ControllerBindingRow(menus[action].first, *menuBindings[action], anyButton);
        ControllerConflictNote(action, menus);
    }
    ControllerStickRow("Navigate", bindings.menuNavigate);

    ImGui::SeparatorText("This panel");
    ControllerBindingRow("Open / close", bindings.vrSettings, panelButton);
    {
        // The panel's own entry is last in both contexts; show the actions it
        // shares a button with in either.
        auto all = race;
        all.insert(all.end() - 1, menus.begin(), menus.end() - 1);
        ControllerConflictNote(all.size() - 1, all);
    }
    ImGui::TextDisabled("Inside this panel: left stick moves, A selects, B goes back,");
    ImGui::TextDisabled("the triggers switch tabs, or click where you point.");
    ImGui::TextDisabled("These cannot be changed.");

    ImGui::Spacing();
    if (ImGui::Button("Reset controls to defaults")) bindings = {};

    if (!(bindings == before)) {
        tmoxr::SetControllerBindings(bindings);
        QueueSettingsOverlaySave();
    }
}

// A settings tab that the VR controller triggers can also select.
bool BeginSettingsOverlayTab(const char* label, int index) {
    const ImGuiTabItemFlags flags =
        index == g_settingsOverlayTabSelect ? ImGuiTabItemFlags_SetSelected : ImGuiTabItemFlags_None;
    if (!ImGui::BeginTabItem(label, nullptr, flags)) return false;
    g_settingsOverlayTab = index;
    return true;
}

void BuildSettingsOverlay() {
    ImGuiIO& io = ImGui::GetIO();
    if (g_settingsOverlayTabStep != 0) {
        g_settingsOverlayTabSelect = (g_settingsOverlayTab + g_settingsOverlayTabStep +
            kSettingsOverlayTabCount) % kSettingsOverlayTabCount;
        g_settingsOverlayTabStep = 0;
    }
    const std::string toggleKey = SettingsOverlayKeyDisplayName(
        g_settingsOverlayToggleKey.load(std::memory_order_relaxed));
    const ImVec2 available = ImGui::GetMainViewport()->WorkSize;
    ImGui::SetNextWindowPos(ImVec2(20.0f, 20.0f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(
        ImVec2(std::clamp(available.x - 40.0f, 520.0f, 720.0f),
               std::clamp(available.y - 40.0f, 480.0f, 700.0f)),
        ImGuiCond_FirstUseEver);
    bool remainOpen = true;
    if (ImGui::Begin("TrackMania Forever OpenXR", &remainOpen,
                     ImGuiWindowFlags_NoCollapse)) {
        ImGui::Text("%s or Escape closes this panel", toggleKey.c_str());
        const uint32_t vrSettingsButtons = tmoxr::GetControllerBindings().vrSettings;
        const std::string openCloseHelp = vrSettingsButtons
            ? tmoxr::ControllerButtonsName(vrSettingsButtons) + " opens/closes, " : std::string();
        ImGui::TextWrapped("VR controllers: point and pull the trigger to click. Or: %sthe left stick moves, A selects (on a slider, "
                           "A then stick left/right; hold a grip for fine/fast), B goes back, "
                           "the triggers switch tabs.", openCloseHelp.c_str());
        ImGui::TextWrapped("Changes apply immediately and are saved automatically to Documents\\TrackMania\\TMFOXR.ini.");
        ImGui::Separator();

        if (ImGui::BeginTabBar("TMFOXR settings")) {
            if (BeginSettingsOverlayTab("VR", 0)) {
                OverlaySlider(
                    "World scale", g_cameraSettings.worldScalePercent,
                    0.5f, 100.0f, "%.1f%%",
                    ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic);
                ImGui::TextWrapped(
                    "Lower values make the world and car feel smaller, as if you are larger. "
                    "This scales stereo depth and positional head movement around your neutral camera position.");
                ImGui::SeparatorText("Positional tracking");
                if (OverlayCheckbox("Recenter after a large tracking jump",
                                    g_cameraSettings.recenterOnTrackingJump)) {
                    tmoxr::VrBridge::Instance().SetRecenterOnTrackingJump(
                        g_cameraSettings.recenterOnTrackingJump.load(std::memory_order_relaxed));
                }
                ImGui::TextWrapped(
                    "When enabled, moving more than 0.5 m from the tracking origin is treated as "
                    "an OpenXR origin jump and snapped back. Disable this to move farther physically.");
                ImGui::EndTabItem();
            }
            if (BeginSettingsOverlayTab("Controls", 1)) {
                BuildControlsTab();
                ImGui::EndTabItem();
            }
            if (BeginSettingsOverlayTab("Camera", 2)) {
                OverlayCheckbox("Enable cockpit camera offset", g_cameraSettings.cockpitEnabled);
                ImGui::SeparatorText("Clipping planes");
                OverlaySlider("Near clip", g_cameraSettings.cockpitNearClip,
                              0.01f, 0.50f, "%.3f m");
                ImGui::TextWrapped("Nearest visible distance while the cockpit camera (camera 3) is active.");
                OverlayCheckbox("Override far clip", g_cameraSettings.farClipOverride);
                ImGui::BeginDisabled(!g_cameraSettings.farClipOverride.load(std::memory_order_relaxed));
                OverlaySlider("Far clip", g_cameraSettings.farClip, 50.0f, 50000.0f, "%.0f m",
                              ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic);
                ImGui::EndDisabled();
                ImGui::TextWrapped("Farthest visible distance in the headset, for every camera. "
                                   "When off, TrackMania's own far plane is used.");
                ImGui::SeparatorText("Horizon lock");
                OverlayCheckbox("Enable horizon lock", g_cameraSettings.horizonLock);
                float releaseStart = g_cameraSettings.horizonLockReleaseStart.load(std::memory_order_relaxed);
                if (ImGui::SliderFloat("Release begins", &releaseStart, 0.0f, 80.0f,
                                       "%.1f deg", ImGuiSliderFlags_AlwaysClamp)) {
                    const float releaseEnd = g_cameraSettings.horizonLockReleaseEnd.load(std::memory_order_relaxed);
                    releaseStart = std::min(releaseStart, releaseEnd - 1.0f);
                    g_cameraSettings.horizonLockReleaseStart.store(releaseStart, std::memory_order_relaxed);
                    QueueSettingsOverlaySave();
                }
                float releaseEnd = g_cameraSettings.horizonLockReleaseEnd.load(std::memory_order_relaxed);
                if (ImGui::SliderFloat("Fully released", &releaseEnd, 1.0f, 89.0f,
                                       "%.1f deg", ImGuiSliderFlags_AlwaysClamp)) {
                    const float releaseStartNow = g_cameraSettings.horizonLockReleaseStart.load(std::memory_order_relaxed);
                    releaseEnd = std::max(releaseEnd, releaseStartNow + 1.0f);
                    g_cameraSettings.horizonLockReleaseEnd.store(releaseEnd, std::memory_order_relaxed);
                    QueueSettingsOverlaySave();
                }

                ImGui::SeparatorText("Cockpit position");
                const auto activeProfile = g_cameraSettings.activeVehicleProfile.load(std::memory_order_relaxed);
                ImGui::Text("Current car: %s", kVehicleProfileNames[static_cast<size_t>(activeProfile)]);
                if (ImGui::BeginCombo("Edit car", kVehicleProfileNames[static_cast<size_t>(
                                          g_settingsOverlayVehicleProfile)])) {
                    for (int index = 0; index < static_cast<int>(kVehicleProfileCount); ++index) {
                        const bool selected = index == g_settingsOverlayVehicleProfile;
                        if (ImGui::Selectable(kVehicleProfileNames[static_cast<size_t>(index)], selected)) {
                            g_settingsOverlayVehicleProfile = index;
                        }
                        if (selected) ImGui::SetItemDefaultFocus();
                    }
                    ImGui::EndCombo();
                }
                auto& profile = g_cameraSettings.vehicleProfiles[static_cast<size_t>(
                    g_settingsOverlayVehicleProfile)];
                OverlaySlider("Right / left", profile.right, -2.0f, 2.0f, "%.3f m");
                OverlaySlider("Up / down", profile.up, -2.0f, 2.0f, "%.3f m");
                OverlaySlider("Forward / back", profile.forward, -2.0f, 2.0f, "%.3f m");
                ImGui::EndTabItem();
            }
            if (BeginSettingsOverlayTab("Graphics", 3)) {
                OverlayCheckbox("Disable clouds", g_cameraSettings.disableClouds);
                ImGui::Text("Cloud draw types: %zu built in, %zu marked by you",
                            std::size(kBuiltInCloudSignatures), g_cloudSignatures.size());
                ImGui::TextWrapped("Skips the draws marked as clouds. To mark one, use the draw probe on "
                                   "the Diagnostics tab: hide a cloud, then press \"Mark hidden draw as cloud\".");
                if (!g_cloudSignatures.empty() && ImGui::Button("Forget the cloud draw types you marked")) {
                    g_cloudSignatures.clear();
                    QueueSettingsOverlaySave();
                }
                ImGui::Spacing();
                {
                    static constexpr int kMsaaChoices[] = {0, 2, 4, 8};
                    static constexpr const char* kMsaaLabels[] = {"Off", "2x", "4x", "8x"};
                    const int current = g_cameraSettings.eyeMsaaSamples.load(std::memory_order_relaxed);
                    int selected = 0;
                    for (int index = 0; index < 4; ++index) {
                        if (kMsaaChoices[index] == current) selected = index;
                    }
                    if (ImGui::Combo("Anti-aliasing (MSAA)", &selected, kMsaaLabels, 4)) {
                        g_cameraSettings.eyeMsaaSamples.store(kMsaaChoices[selected], std::memory_order_relaxed);
                        QueueSettingsOverlaySave();
                    }
                    ImGui::TextWrapped("Smooths shimmering edges in the headset. Keep TrackMania's own "
                                       "anti-aliasing off: this one is applied by TMFOXR. Uses more video memory. "
                                       "Not used while TM Vibrant Shaders shades the eyes.");
                }
                ImGui::EndTabItem();
            }
            if (BeginSettingsOverlayTab("Performance", 4)) {
                OverlayCheckbox("Mirror one eye to the desktop", g_cameraSettings.mirrorEyeToDesktop);
                OverlayCheckbox("Enable headset-aligned frustum culling fix", g_cameraSettings.frustumCullingFix);
                ImGui::Spacing();
                OverlayCheckbox("Use D3D9On12", g_cameraSettings.d3d9On12);
                ImGui::TextWrapped("D3D9On12 is selected before the graphics device is created, so this change takes effect after restarting the game.");
                ImGui::EndTabItem();
            }
            if (BeginSettingsOverlayTab("Diagnostics", 5)) {
                if (OverlayCheckbox("Verbose diagnostic logging", g_cameraSettings.verboseDiagnostics)) {
                    tmoxr::VrBridge::Instance().SetVerboseDiagnostics(
                        g_cameraSettings.verboseDiagnostics.load(std::memory_order_relaxed));
                }
                ImGui::TextWrapped("The current session log is Documents\\TrackMania\\TMFOXR.log.");
                ImGui::SeparatorText("Draw probe");
                int hide = g_drawProbeHide.load(std::memory_order_relaxed);
                const int hideMax = std::max(0, static_cast<int>(g_drawProbeLastFrameCount) - 1);
                if (ImGui::SliderInt("Hide draw #", &hide, -1, hideMax,
                                     hide < 0 ? "off" : "%d", ImGuiSliderFlags_AlwaysClamp)) {
                    g_drawProbeHide.store(hide, std::memory_order_relaxed);
                }
                ImGui::SameLine();
                if (ImGui::Button("-")) g_drawProbeHide.store(std::max(-1, hide - 1), std::memory_order_relaxed);
                ImGui::SameLine();
                if (ImGui::Button("+")) g_drawProbeHide.store(std::min(hideMax, hide + 1), std::memory_order_relaxed);
                ImGui::Text("3D draws last frame: %u", g_drawProbeLastFrameCount);
                std::string skyDraws;
                for (size_t i = 0; i < g_drawProbeLastFarLocked.size() && i < 24; ++i) {
                    if (!skyDraws.empty()) skyDraws += ", ";
                    skyDraws += std::to_string(g_drawProbeLastFarLocked[i]);
                }
                if (g_drawProbeLastFarLocked.size() > 24) skyDraws += ", ...";
                ImGui::TextWrapped("Sky (far-plane) draws last frame: %s",
                                   skyDraws.empty() ? "none" : skyDraws.c_str());
                if (ImGui::Button("Next sky draw")) {
                    int next = -1;
                    for (const uint32_t index : g_drawProbeLastFarLocked) {
                        if (static_cast<int>(index) > hide) { next = static_cast<int>(index); break; }
                    }
                    g_drawProbeHide.store(next, std::memory_order_relaxed);
                }
                ImGui::SameLine();
                if (ImGui::Button("Show all")) g_drawProbeHide.store(-1, std::memory_order_relaxed);
                if (hide >= 0 && g_drawProbeHiddenSignatureValid) {
                    const auto& hidden = g_drawProbeHiddenSignature;
                    const bool known = IsKnownCloudSignature(hidden);
                    ImGui::Text("Hidden draw type: %s%s",
                                NarrowAscii(DrawSignatureText(hidden)).c_str(),
                                known ? " (marked as cloud)" : "");
                    ImGui::BeginDisabled(known);
                    if (ImGui::Button("Mark hidden draw as cloud")) {
                        g_cloudSignatures.push_back(hidden);
                        tmoxr::log::Info("Marked draw type " + NarrowAscii(DrawSignatureText(hidden)) +
                                         " as a cloud.");
                        QueueSettingsOverlaySave();
                    }
                    ImGui::EndDisabled();
                }
                if (ImGui::Button("Log the next frame's draws")) {
                    g_drawProbeLogRequested.store(true, std::memory_order_relaxed);
                }
                ImGui::TextWrapped("Hides one draw per frame, counted from the start of the 3D scene, "
                                   "so you can step through until something (such as the clouds) disappears. "
                                   "The log button writes every draw's render state to the log. Not saved.");
                ImGui::EndTabItem();
            }
            if (BeginSettingsOverlayTab("Interface", 6)) {
                ImGui::Text("Settings toggle key: %s", toggleKey.c_str());
                if (g_settingsOverlayCapturingKey) {
                    ImGui::TextColored(ImVec4(1.0f, 0.82f, 0.25f, 1.0f),
                                       "Press the new key now...");
                    ImGui::TextWrapped("Press Escape to cancel. Modifier-only keys are not accepted.");
                } else if (ImGui::Button("Change toggle key")) {
                    g_settingsOverlayCapturingKey = true;
                }
                ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
            g_settingsOverlayTabSelect = -1;
        }
        ImGui::Separator();
        if (ImGui::Button("Reset all settings to defaults...")) {
            ImGui::OpenPopup("Reset all settings?");
        }
        if (ImGui::BeginPopupModal("Reset all settings?", nullptr,
                                   ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::TextWrapped(
                "This replaces Documents\\TrackMania\\TMFOXR.ini with the "
                "defaults included with this version of TMFOXR.");
            ImGui::Spacing();
            if (ImGui::Button("Reset", ImVec2(120.0f, 0.0f))) {
                const bool reset = ResetSettingsOverlayConfiguration();
                g_settingsOverlayStatus = reset
                    ? "All settings were reset to defaults."
                    : "Reset failed: TMFOXR.defaults.ini could not be copied.";
                g_settingsOverlayStatusUntil = GetTickCount64() + 5000;
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel", ImVec2(120.0f, 0.0f))) {
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }
        if (!g_settingsOverlayStatus.empty() &&
            GetTickCount64() < g_settingsOverlayStatusUntil) {
            ImGui::SameLine();
            ImGui::TextUnformatted(g_settingsOverlayStatus.c_str());
        }
        if (g_settingsOverlayDirty) {
            ImGui::Separator();
            ImGui::TextDisabled("Saving changes...");
        }
    }
    g_settingsOverlayRegion = {};
    g_settingsOverlayRegion.enabled = true;
    // Popups may reach outside the panel's window.
    if (!ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel) &&
        io.DisplaySize.x > 0.0f && io.DisplaySize.y > 0.0f) {
        const ImVec2 position = ImGui::GetWindowPos();
        const ImVec2 size = ImGui::GetWindowSize();
        g_settingsOverlayRegion.left = position.x / io.DisplaySize.x;
        g_settingsOverlayRegion.top = position.y / io.DisplaySize.y;
        g_settingsOverlayRegion.right = (position.x + size.x) / io.DisplaySize.x;
        g_settingsOverlayRegion.bottom = (position.y + size.y) / io.DisplaySize.y;
    }
    ImGui::End();
    if (!remainOpen) SetSettingsOverlayOpen(false);
    if (g_settingsOverlayDirty && GetTickCount64() >= g_settingsOverlaySaveAt) {
        SaveSettingsOverlayConfiguration();
    }
    io.MouseDrawCursor = g_settingsOverlayOpen && !g_laserMovesCursor;
}

void BuildSettingsOverlayHint() {
    const ULONGLONG now = GetTickCount64();
    const float secondsRemaining = g_settingsOverlayHintUntil > now
        ? static_cast<float>(g_settingsOverlayHintUntil - now) / 1000.0f : 0.0f;
    const float alpha = std::clamp(secondsRemaining, 0.0f, 1.0f);
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(
        ImVec2(viewport->WorkPos.x + viewport->WorkSize.x * 0.5f,
               viewport->WorkPos.y + viewport->WorkSize.y * 0.12f),
        ImGuiCond_Always, ImVec2(0.5f, 0.0f));
    ImGui::SetNextWindowBgAlpha(0.90f * alpha);
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha);
    if (ImGui::Begin("TMFOXR startup hint", nullptr,
                     ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoDecoration |
                     ImGuiWindowFlags_NoInputs |
                     ImGuiWindowFlags_NoNav |
                     ImGuiWindowFlags_NoSavedSettings)) {
        const std::string toggleKey = SettingsOverlayKeyDisplayName(
            g_settingsOverlayToggleKey.load(std::memory_order_relaxed));
        const tmoxr::ControllerBindings bindings = tmoxr::GetControllerBindings();
        if (bindings.vrSettings == tmoxr::ControllerBindings{}.vrSettings) {
            ImGui::Text("Press %s or X on the left controller to open VR settings", toggleKey.c_str());
        } else if (bindings.vrSettings) {
            ImGui::Text("Press %s or %s on the VR controllers to open VR settings", toggleKey.c_str(),
                        tmoxr::ControllerButtonsName(bindings.vrSettings).c_str());
        } else {
            ImGui::Text("Press %s to open VR settings", toggleKey.c_str());
        }
    }
    ImGui::End();
    ImGui::PopStyleVar();
}

bool GameHasKeyboardFocus() {
    const HWND foreground = GetForegroundWindow();
    if (!foreground) return false;
    DWORD processId = 0;
    GetWindowThreadProcessId(foreground, &processId);
    return processId == GetCurrentProcessId();
}

void SelectCamera(int camera) {
    g_cameraSettings.selectedCamera.store(camera, std::memory_order_relaxed);
    if (camera == 3) {
        tmoxr::log::Info("Camera 3 selected; applying the VR cockpit seat offset.");
    } else if (g_cameraSettings.cockpitEnabled.load(std::memory_order_relaxed)) {
        tmoxr::log::Info("Camera " + std::to_string(camera) + " selected; VR cockpit seat offset disabled.");
    }
}

void UpdateSelectedCameraFromKeyboard() {
    // VR controller camera keys go straight into DirectInput, which
    // GetAsyncKeyState below cannot see.
    if (const int camera = tmoxr::ConsumeControllerCameraSelection()) SelectCamera(camera);
    if (!GameHasKeyboardFocus()) return;
    for (int camera = 1; camera <= 7; ++camera) {
        const bool down = (GetAsyncKeyState(VK_NUMPAD0 + camera) & 0x8000) != 0 ||
            (GetAsyncKeyState('0' + camera) & 0x8000) != 0;
        const bool wasDown = g_cameraSettings.cameraKeyDown[camera].exchange(down, std::memory_order_relaxed);
        if (down && !wasDown) SelectCamera(camera);
    }
}

// Whether TrackMania has a menu or dialog open (pause menu, finish menu, ...).
bool GameMenuOpen(const uint8_t* game) {
    // CGameApp::ActiveMenus, a buffer of CGameMenu references that starts with
    // its count. The offset is from the member table of every supported
    // executable (class member 0x0300500B).
    constexpr size_t activeMenusOffset = 0xC8;
    uint32_t count = 0;
    if (!game || !IsReadableRange(game + activeMenusOffset, sizeof(count))) return false;
    std::memcpy(&count, game + activeMenusOffset, sizeof(count));
    return count != 0;
}

// The laser pointer works on the settings panel and on the game's menus. In a
// race the UI screen shows the HUD, so there it needs an open menu.
void UpdateUiPointerRegion() {
    tmoxr::UiPointerRegion region;
    if (g_settingsOverlayOpen) {
        region = g_settingsOverlayRegion;
    } else {
        region.enabled = !tmoxr::ControllerRaceActive() ||
            (GetExecutableLayout() && GameMenuOpen(static_cast<const uint8_t*>(
                g_trackManiaApp.load(std::memory_order_relaxed))));
    }
    region.enabled = region.enabled && tmoxr::VrControllersEnabled() && GameHasKeyboardFocus();
    tmoxr::VrBridge::Instance().SetUiPointerRegion(region);
}

void SendMouseButton(bool down) {
    INPUT input{};
    input.type = INPUT_MOUSE;
    // SendInput speaks of physical buttons; the primary one may be swapped.
    input.mi.dwFlags = GetSystemMetrics(SM_SWAPBUTTON)
        ? (down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP)
        : (down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP);
    if (!SendInput(1, &input, sizeof(input))) {
        static bool logged = false;
        if (!logged) tmoxr::log::Warn("Laser pointer: SendInput refused a mouse click (error " +
                                      std::to_string(GetLastError()) + ").");
        logged = true;
    }
}

// Turns the laser pointer into the Windows mouse, which both TrackMania's menus
// and the settings panel read.
void DriveMouseWithLaser(HWND window) {
    static bool buttonDown = false;
    static bool clickPending = false;
    static uint32_t seenPresses = 0;
    static int framesInState = 0;     // since the cursor jumped or the button changed
    static bool yielded = false;      // the real mouse moved the cursor since
    static float yieldX = 0.0f, yieldY = 0.0f;
    static bool wasActive = false;

    const tmoxr::UiPointer pointer = tmoxr::VrBridge::Instance().GetUiPointer();
    const bool active = pointer.active && window && GameHasKeyboardFocus();
    ++framesInState;
    if (pointer.presses != seenPresses) {
        seenPresses = pointer.presses;
        clickPending = active;
    }
    if (!active) {
        clickPending = false;
        if (buttonDown) SendMouseButton(false);
        buttonDown = false;
        wasActive = false;
        g_laserMovesCursor = false;
        return;
    }

    POINT current{};
    GetCursorPos(&current);
    if (wasActive && !yielded && !CursorLeftByLaser(current)) {
        // A controller lying on the desk must not fight the real mouse: leave
        // the cursor alone until the laser really moves or clicks.
        yielded = true;
        yieldX = pointer.x;
        yieldY = pointer.y;
    }
    if (!wasActive || pointer.pressed || clickPending ||
        std::hypot(pointer.x - yieldX, pointer.y - yieldY) > 0.03f) yielded = false;
    g_laserMovesCursor = !yielded;
    RECT client{};
    if (!yielded && GetClientRect(window, &client) && client.right > 0 && client.bottom > 0) {
        POINT target{
            std::clamp(static_cast<LONG>(pointer.x * static_cast<float>(client.right)), 0L, client.right - 1),
            std::clamp(static_cast<LONG>(pointer.y * static_cast<float>(client.bottom)), 0L, client.bottom - 1)};
        ClientToScreen(window, &target);
        if (target.x != current.x || target.y != current.y) {
            SetCursorPos(target.x, target.y);
            if (!wasActive || std::abs(target.x - current.x) > 8 || std::abs(target.y - current.y) > 8) {
                framesInState = 0;
            }
            // Where it really went: the game may confine the cursor.
            GetCursorPos(&current);
        }
        g_laserCursor = current;
    }
    wasActive = true;

    // Let the menu see the cursor arrive before the click, and keep the button
    // down long enough to be noticed however quick the pull was.
    if (clickPending && !buttonDown && framesInState >= 2) {
        clickPending = false;
        DWORD process = 0;
        GetWindowThreadProcessId(WindowFromPoint(current), &process);
        if (process == GetCurrentProcessId()) {  // never click another program's window
            SendMouseButton(true);
            buttonDown = true;
            framesInState = 0;
        }
    } else if (buttonDown && !pointer.pressed && framesInState >= 2) {
        SendMouseButton(false);
        buttonDown = false;
        framesInState = 0;
    }
}

// Race controls apply while a challenge is loaded (racing, its pause and
// finish menus); the menu controls apply otherwise.
void UpdateControllerRaceState() {
    if (!GetExecutableLayout()) {
        // No game object on unsupported executables: keep the race controls,
        // which also work in the pause and finish menus.
        tmoxr::SetControllerRaceActive(true);
        return;
    }
    void* challenge = nullptr;
    const auto* const game = static_cast<const uint8_t*>(g_trackManiaApp.load(std::memory_order_relaxed));
    if (game && IsReadableRange(game + kGameAppChallengeOffset, sizeof(challenge))) {
        std::memcpy(&challenge, game + kGameAppChallengeOffset, sizeof(challenge));
    }
    tmoxr::SetControllerRaceActive(challenge != nullptr);
}

bool CockpitCameraActive() {
    return g_cameraSettings.cockpitEnabled.load(std::memory_order_relaxed) &&
        g_cameraSettings.selectedCamera.load(std::memory_order_relaxed) == 3;
}

void InitializeCameraFromVehicleVisibility(int visible) {
    // Vehicle visibility also changes for non-camera reasons throughout a race,
    // so it is only a safe camera signal while our state is still unknown. A
    // camera-3 race start issues a hide before its first rendered frame.
    if (visible) return;
    int expected = 0;
    if (g_cameraSettings.selectedCamera.compare_exchange_strong(
            expected, 3, std::memory_order_relaxed)) {
        tmoxr::log::Info("TrackMania's initial vehicle-hide request identified persisted camera 3; enabling the VR cockpit before the first race frame.");
    }
}

void __fastcall VehicleSetVisibilityHook(void* game, void*, void* vehicleMobil,
                                         int visible, int context, int recursive) {
    if (game) g_trackManiaApp.store(game, std::memory_order_relaxed);
    // Camera input is processed before D3D BeginScene, so sample the shortcut
    // here as well or the first camera-3 hide request can arrive one frame
    // before the renderer has recorded the new camera mode.
    UpdateSelectedCameraFromKeyboard();
    // TrackMania persists camera 3 without replaying its key event. Use its first
    // hide request to initialize an unknown camera state, but never let later
    // visibility churn override an established/manual camera selection.
    if (vehicleMobil) InitializeCameraFromVehicleVisibility(visible);
    // The active challenge belongs to the game object, so any visibility update
    // can safely refresh the environment without inspecting a vehicle instance.
    if (visible == 0) DetectActiveVehicleProfile(game);
    if (CockpitCameraActive() && vehicleMobil && visible == 0) {
        visible = 1;
        if (!g_vehicleVisibilityOverrideLogged.exchange(true)) {
            tmoxr::log::Info("Camera 3 attempted to hide a vehicle mobil; forcing its native model visible for the VR cockpit.");
        }
    }
    g_originalVehicleSetVisibility(game, vehicleMobil, visible, context, recursive);
}

bool InstallVehicleVisibilityHook() {
    if (g_originalVehicleSetVisibility) return true;
    const auto module = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    if (!module) return false;
    const ExecutableLayout* const layout = GetExecutableLayout();
    if (!layout) {
        tmoxr::log::Warn("Cockpit vehicle visibility hook was not installed because this TmForever.exe layout is not supported.");
        return false;
    }
    // Validate the selected CTrackMania vtable slot before touching the
    // executable's read-only data.
    auto** slot = reinterpret_cast<void**>(
        module + layout->vehicleSetVisibilitySlotRva);
    void* const expected = reinterpret_cast<void*>(
        module + layout->vehicleSetVisibilityFunctionRva);
    if (*slot != expected) {
        tmoxr::log::Warn("Cockpit vehicle visibility hook was not installed because the selected executable layout failed validation.");
        return false;
    }
    DWORD oldProtection = 0;
    if (!VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &oldProtection)) {
        tmoxr::log::Warn("VirtualProtect failed while installing the cockpit vehicle visibility hook: " +
            std::to_string(GetLastError()));
        return false;
    }
    g_originalVehicleSetVisibility = reinterpret_cast<VehicleSetVisibilityFn>(*slot);
    *slot = reinterpret_cast<void*>(&VehicleSetVisibilityHook);
    DWORD ignored = 0;
    VirtualProtect(slot, sizeof(*slot), oldProtection, &ignored);
    g_vehicleSetVisibilitySlot = slot;
    tmoxr::log::Info("Installed camera-3 native vehicle visibility override.");
    return true;
}

void RemoveVehicleVisibilityHook() {
    if (!g_vehicleSetVisibilitySlot || !g_originalVehicleSetVisibility) return;
    DWORD oldProtection = 0;
    if (VirtualProtect(g_vehicleSetVisibilitySlot, sizeof(*g_vehicleSetVisibilitySlot), PAGE_READWRITE, &oldProtection)) {
        *g_vehicleSetVisibilitySlot = reinterpret_cast<void*>(g_originalVehicleSetVisibility);
        DWORD ignored = 0;
        VirtualProtect(g_vehicleSetVisibilitySlot, sizeof(*g_vehicleSetVisibilitySlot), oldProtection, &ignored);
    }
    g_vehicleSetVisibilitySlot = nullptr;
    g_originalVehicleSetVisibility = nullptr;
}

struct StereoResources {
    struct ColorPair {
        IDirect3DSurface9* source;
        IDirect3DTexture9* leftTexture;
        IDirect3DSurface9* left;
        HANDLE leftSharedHandle;
        IDirect3DTexture9* rightTexture;
        IDirect3DSurface9* right;
        HANDLE rightSharedHandle;
        bool packed;
        // Optional multisampled packed render target. Stereo draws go here and
        // are resolved into `left` (the shared, single-sample eye image) before
        // anything reads it: the desktop mirror and the OpenXR hand-off.
        IDirect3DSurface9* msaa;
        bool msaaDirty;
    };
    struct ShaderPositionInfo { IDirect3DVertexShader9* shader; UINT baseRegister; };
    IDirect3DSurface9* leftColor = nullptr;
    IDirect3DSurface9* leftDepth = nullptr;
    IDirect3DSurface9* depthSource = nullptr;
    IDirect3DSurface9* trackedLeftColor = nullptr;
    HANDLE trackedLeftSharedHandle = nullptr;
    IDirect3DSurface9* trackedLeftDepth = nullptr;
    IDirect3DSurface9* rightColor = nullptr;
    HANDLE rightSharedHandle = nullptr;
    IDirect3DSurface9* rightDepth = nullptr;
    bool packedEyesActive = false;
    // Eye MSAA. eyeMsaaSamples is latched from the settings whenever the private
    // eye targets are (re)allocated, so color and depth always agree.
    int eyeMsaaSamples = 0;
    IDirect3DSurface9* eyeMsaaColor = nullptr; // the active pair's msaa (not an extra reference)
    IDirect3DSurface9* eyeMsaaDepth = nullptr;
    size_t activePairIndex = SIZE_MAX;
    IDirect3DTexture9* uiTexture = nullptr;
    IDirect3DSurface9* uiSurface = nullptr;
    HANDLE uiSharedHandle = nullptr;
    std::vector<ColorPair> colorPairs;
    IDirect3DSurface9* activeColor = nullptr;
    IDirect3DSurface9* activeDepth = nullptr;
    D3DMATRIX projection{};
    D3DMATRIX view{};
    D3DVIEWPORT9 gameViewport{};
    tmoxr::HeadPose headPose{};
    tmoxr::RenderConfiguration renderConfiguration{};
    std::array<Matrix4, 2> eyeClipAdjustments{};
    std::array<bool, 2> eyeClipAdjustmentValid{};
    // Rotation-only clip adjustments for far-plane-locked (sky) draws.
    std::array<Matrix4, 2> farClipAdjustments{};
    std::array<bool, 2> farClipAdjustmentValid{};
    bool farPlaneLockedLogWritten = false;    bool haveView = false;
    bool haveGameViewport = false;
    bool haveHeadPose = false;
    bool haveRenderConfiguration = false;
    bool perspective = false;
    bool perspectivePassSeen = false;
    bool rightDrawFailureLogged = false;
    uint32_t perspectiveDrawCandidates = 0;
    uint32_t shaderPerspectiveCandidates = 0;
    uint32_t shaderProjectionConstantMatches = 0;
    UINT lastProjectionConstantRegister = 0;
    std::array<uint32_t, 256> perspectiveMatrixCandidates{};
    std::array<bool, 256> perspectiveMatrixTransposed{};
    std::array<float, 256 * 4> vertexShaderConstants{};
    std::array<bool, 256> validVertexShaderConstants{};
    uint32_t replayedDraws = 0;
    uint64_t replayedPrimitives = 0;
    double stereoReplayCpuMilliseconds = 0.0;
    uint32_t replayedDrawsThisFrame = 0;
    uint32_t replayedDrawsMax = 0;
    double stereoReplayCpuThisFrame = 0.0;
    double stereoReplayCpuMaxMilliseconds = 0.0;
    double desktopPresentMilliseconds = 0.0;
    uint64_t desktopPresentSamples = 0;
    uint32_t transformedDraws = 0;
    uint32_t untransformedShaderDraws = 0;
    uint32_t fixedFunctionDraws = 0;
    uint32_t suppressedDesktopSpaceLightDraws = 0;
    uint32_t uiDrawsThisFrame = 0;
    uint32_t capturedUiDraws = 0;
    bool uiOverlayClearedThisFrame = false;
    bool desktopMirrorDirty = false;
    bool desktopMirrorFailureLogged = false;
    bool trackedEyeTargetBound = false;
    bool eyeViewportActive = false;
    bool deferredShaderRestorePending = false;
    UINT deferredShaderRestoreBaseRegister = 0;
    Matrix4 deferredShaderRestoreMatrix{};
    uint64_t deferredGameTargetRestores = 0;
    uint64_t directEyeTargetSwitches = 0;
    uint64_t actualGameTargetRestores = 0;
    uint64_t deferredGameViewportRestores = 0;
    uint64_t deferredShaderRestores = 0;
    uint64_t shaderRestoresAvoidedByGameUpload = 0;
    uint64_t actualDeferredShaderRestores = 0;
    bool sceneActive = false;
    uint32_t skippedDesktopDraws = 0;
    uint32_t mirroredDesktopPasses = 0;
    uint64_t presentedFrames = 0;
    uint64_t clippingPlaneBuilds = 0;
    uint64_t hmdAlignedClippingFrustums = 0;
    std::array<uint64_t, 10> clippingPlaneBuildsByCallSite{};
    uint64_t clippingPlaneBuildsUnknownCallSite = 0;
    uint64_t renderTreeCalls = 0;
    uint64_t renderTreeFrustumFlagged = 0;
    uint64_t renderTreeFrustumBypassed = 0;
    uint64_t renderTreeHmdRejected = 0;
    float renderTreeHeadRotation[3][3]{};
    float renderTreeLeftSlope = 0.0f;
    float renderTreeRightSlope = 0.0f;
    float renderTreeDownSlope = 0.0f;
    float renderTreeUpSlope = 0.0f;
    bool renderTreeCullingValid = false;
    bool customVertexShaderBound = false;
    IDirect3DVertexShader9* vertexShader = nullptr;
    std::vector<IDirect3DVertexShader9*> analyzedShaders;
    std::vector<ShaderPositionInfo> shaderPositionInfo;
    bool shaderPositionLogWritten = false;
    UINT primaryWidth = 0;
    UINT primaryHeight = 0;
    UINT renderWidth = 0;
    UINT renderHeight = 0;
    D3DFORMAT primaryFormat = D3DFMT_UNKNOWN;
    bool ready = false;
} g_stereo;

using ComputeClippingPlanesFn = void(__thiscall*)(void*, void*, void*);

// Steam TMUF 2.11.26: CHmsViewport::SClippingFrustum::ComputePlaneEqs. The
// ModTMNF symbol identifies the equivalent TMNF routine; the United body and
// both arguments were then verified at the RenderCameraNormal call sites.
constexpr std::array<uint8_t, 5> kComputeClippingPlanesPrologue = {
    0x8B, 0x44, 0x24, 0x04, 0x56};
constexpr size_t kComputeClippingPlanesPatchSize = kComputeClippingPlanesPrologue.size();
constexpr std::array<uint8_t, 11> kRenderTreeVisibilityBranch = {
    0x83, 0x7C, 0x24, 0x34, 0x00, 0x0F, 0x84, 0x6E, 0x0A, 0x00, 0x00};
constexpr size_t kRenderTreeVisibilityBranchPatchSize =
    kRenderTreeVisibilityBranch.size();

ComputeClippingPlanesFn g_originalComputeClippingPlanes = nullptr;
uint8_t* g_computeClippingPlanesTarget = nullptr;
uint8_t* g_computeClippingPlanesTrampoline = nullptr;
uintptr_t g_executableModuleBase = 0;
uint8_t* g_renderTreeVisibilityBranchTarget = nullptr;
uintptr_t g_renderTreeVisibleContinuation = 0;
uintptr_t g_renderTreeRejectedContinuation = 0;

Matrix4 HorizonCorrectionMatrix();

void UpdateRenderTreeCullingCache() {
    g_stereo.renderTreeCullingValid = false;
    if (!g_cameraSettings.frustumCullingFix.load(std::memory_order_relaxed) ||
        !g_stereo.haveHeadPose || !g_stereo.haveRenderConfiguration) return;

    const float x = g_stereo.headPose.orientation[0];
    const float y = g_stereo.headPose.orientation[1];
    const float z = g_stereo.headPose.orientation[2];
    const float w = g_stereo.headPose.orientation[3];
    const float rightHanded[3][3] = {
        {1.0f - 2.0f * (y * y + z * z),
         2.0f * (x * y - z * w), 2.0f * (x * z + y * w)},
        {2.0f * (x * y + z * w),
         1.0f - 2.0f * (x * x + z * z), 2.0f * (y * z - x * w)},
        {2.0f * (x * z - y * w), 2.0f * (y * z + x * w),
         1.0f - 2.0f * (x * x + y * y)}};
    constexpr float reflection[3] = {1.0f, -1.0f, 1.0f};
    float rawHeadRotation[3][3]{};
    for (size_t row = 0; row < 3; ++row) {
        for (size_t column = 0; column < 3; ++column) {
            rawHeadRotation[row][column] = reflection[row] *
                rightHanded[row][column] * reflection[column];
        }
    }
    // Rendering transforms vanilla camera space by Rhead^T * Chorizon. The
    // culling code stores the inverse orientation used to map an HMD-local
    // frustum back into vanilla camera space, so cache Chorizon^T * Rhead.
    const Matrix4 horizonCorrection = HorizonCorrectionMatrix();
    for (size_t row = 0; row < 3; ++row) {
        for (size_t column = 0; column < 3; ++column) {
            float value = 0.0f;
            for (size_t inner = 0; inner < 3; ++inner) {
                value += horizonCorrection[inner * 4 + row] *
                         rawHeadRotation[inner][column];
            }
            g_stereo.renderTreeHeadRotation[row][column] = value;
        }
    }

    const auto& leftEye = g_stereo.renderConfiguration.eyes[0];
    const auto& rightEye = g_stereo.renderConfiguration.eyes[1];
    constexpr float kAngularSafetyMargin = 0.17f;
    const float angleLeft = std::max(-1.45f,
        std::min(leftEye.angleLeft, rightEye.angleLeft) -
            kAngularSafetyMargin);
    const float angleRight = std::min(1.45f,
        std::max(leftEye.angleRight, rightEye.angleRight) +
            kAngularSafetyMargin);
    const float angleDown = std::max(-1.45f,
        std::min(leftEye.angleDown, rightEye.angleDown) -
            kAngularSafetyMargin);
    const float angleUp = std::min(1.45f,
        std::max(leftEye.angleUp, rightEye.angleUp) +
            kAngularSafetyMargin);
    g_stereo.renderTreeLeftSlope = std::tan(angleLeft);
    g_stereo.renderTreeRightSlope = std::tan(angleRight);
    g_stereo.renderTreeDownSlope = std::tan(angleDown);
    g_stereo.renderTreeUpSlope = std::tan(angleUp);
    g_stereo.renderTreeCullingValid = true;
}

void __fastcall ComputeClippingPlanesHook(void* clippingFrustum, void*,
                                          void* frustum, void* location) {
    const uintptr_t returnAddress = reinterpret_cast<uintptr_t>(_ReturnAddress());
    const uintptr_t returnRva = returnAddress - g_executableModuleBase;
    const auto& callSites = g_executableLayout->clippingPlaneCallSiteReturnRvas;
    size_t callSiteIndex = callSites.size();
    for (size_t i = 0; i < callSites.size(); ++i) {
        if (returnRva == callSites[i]) {
            callSiteIndex = i;
            ++g_stereo.clippingPlaneBuildsByCallSite[i];
            break;
        }
    }
    if (callSiteIndex == callSites.size()) {
        ++g_stereo.clippingPlaneBuildsUnknownCallSite;
    }

    void* clippingLocation = location;
    float hmdLocation[12]{};
    // RenderCameraNormal has two mutually exclusive main-camera call sites
    // (indices 0 and 1), depending on which camera-frustum source is active.
    // The vision renderer then builds its own world clipping volume at the
    // layout-specific call site. All of them feed world-object rejection and
    // must follow the HMD. Previously only the vision-layer volume was changed,
    // so RenderTree could report rescued parents while packed track pieces were
    // still rejected by the untouched RenderCameraNormal volume.
    const bool mainWorldCallSite = callSiteIndex == 0 || callSiteIndex == 1 ||
        callSiteIndex == g_executableLayout->worldClippingPlaneCallSiteIndex;
    if (g_cameraSettings.frustumCullingFix.load(std::memory_order_relaxed) &&
        mainWorldCallSite && location &&
        g_stereo.renderTreeCullingValid) {
        const auto* const originalLocation = static_cast<const float*>(location);
        std::memcpy(hmdLocation, originalLocation, sizeof(hmdLocation));
        const auto& headRotation = g_stereo.renderTreeHeadRotation;
        // The supplied GmIso4 maps camera-local coordinates into world space.
        // Compose the headset's local rotation on its right while retaining the
        // vanilla camera origin. The resulting six-plane volume follows the
        // HMD instead of representing a desktop/HMD union.
        for (size_t row = 0; row < 3; ++row) {
            for (size_t column = 0; column < 3; ++column) {
                hmdLocation[row * 3 + column] =
                    originalLocation[row * 3] * headRotation[0][column] +
                    originalLocation[row * 3 + 1] * headRotation[1][column] +
                    originalLocation[row * 3 + 2] * headRotation[2][column];
            }
        }
        clippingLocation = hmdLocation;
        ++g_stereo.hmdAlignedClippingFrustums;
    }

    g_originalComputeClippingPlanes(clippingFrustum, frustum, clippingLocation);
    ++g_stereo.clippingPlaneBuilds;
}

bool __cdecl IsRejectedRenderTreeVisibleToHmd(void* viewport, void* tree) {
    ++g_stereo.renderTreeCalls;
    ++g_stereo.renderTreeFrustumFlagged;
    if (!g_cameraSettings.frustumCullingFix.load(std::memory_order_relaxed) ||
        !viewport || !tree || !g_stereo.renderTreeCullingValid) {
        ++g_stereo.renderTreeHmdRejected;
        return false;
    }

    const auto* const bounds = reinterpret_cast<const float*>(
        static_cast<const uint8_t*>(tree) + 0x34);
    const float centerX = bounds[0];
    const float centerY = bounds[1];
    const float centerZ = bounds[2];
    const float extentX = std::abs(bounds[3]);
    const float extentY = std::abs(bounds[4]);
    const float extentZ = std::abs(bounds[5]);
    const float radius = std::sqrt(extentX * extentX + extentY * extentY +
                                   extentZ * extentZ);

    const auto* const viewportBytes = static_cast<const uint8_t*>(viewport);
    const uint32_t locationDepth = *reinterpret_cast<const uint32_t*>(
        viewportBytes + 0x538);
    const auto* const locationEntries = *reinterpret_cast<uint8_t* const*>(
        viewportBytes + 0x53c);
    const float* camera = nullptr;
    if (locationDepth && locationEntries) {
        camera = reinterpret_cast<const float*>(
            locationEntries + static_cast<size_t>(locationDepth - 1) * 0xa4 +
            0x70);
    }

    bool hmdVisible = false;
    if (camera && g_stereo.renderTreeCullingValid &&
        std::isfinite(centerX) && std::isfinite(centerY) &&
        std::isfinite(centerZ) && std::isfinite(radius)) {
        // RenderTree itself passes the current location-stack entry at
        // CHmsViewport+0x538 to GmBox::Transform. Its GmIso4 begins at
        // entry+0x70 and is already the world-to-viewport transform. Mirror
        // the game's direct center transform exactly; do not invert it again.
        const float viewX = camera[0] * centerX + camera[1] * centerY +
                            camera[2] * centerZ + camera[9];
        const float viewY = camera[3] * centerX + camera[4] * centerY +
                            camera[5] * centerZ + camera[10];
        const float viewZ = camera[6] * centerX + camera[7] * centerY +
                            camera[8] * centerZ + camera[11];
        const auto& headRotation = g_stereo.renderTreeHeadRotation;

        // GmBox::Transform has already produced the viewport's camera-space
        // center. Projection reflection is applied later by TrackMania and
        // must not be folded into this visibility-space vector.
        const float trackedX = viewX * headRotation[0][0] +
                               viewY * headRotation[1][0] +
                               viewZ * headRotation[2][0];
        const float trackedY = viewX * headRotation[0][1] +
                               viewY * headRotation[1][1] +
                               viewZ * headRotation[2][1];
        const float trackedZ = viewX * headRotation[0][2] +
                               viewY * headRotation[1][2] +
                               viewZ * headRotation[2][2];
        const float leftSlope = g_stereo.renderTreeLeftSlope;
        const float rightSlope = g_stereo.renderTreeRightSlope;
        const float downSlope = g_stereo.renderTreeDownSlope;
        const float upSlope = g_stereo.renderTreeUpSlope;
        hmdVisible = trackedZ + radius > 0.05f &&
            trackedX + radius >= trackedZ * leftSlope &&
            trackedX - radius <= trackedZ * rightSlope &&
            trackedY + radius >= trackedZ * downSlope &&
            trackedY - radius <= trackedZ * upSlope;
    }

    if (!hmdVisible) {
        ++g_stereo.renderTreeHmdRejected;
        return false;
    }

    ++g_stereo.renderTreeFrustumBypassed;
    return true;
}

// Entered in CHmsViewport::RenderTree immediately after TrackMania has
// computed its own per-tree visibility result. Accepted trees stay entirely
// on the vanilla path. Only genuine vanilla rejects call the HMD test; a
// successful rescue changes the local visibility value and rejoins the normal
// rendering path without mutating persistent tree flags.
__declspec(naked) void RenderTreeVisibilityBranchHook() {
    __asm {
        cmp dword ptr [esp + 34h], 0
        jne vanillaVisible

        pushfd
        pushad
        push edi
        push ebp
        call IsRejectedRenderTreeVisibleToHmd
        add esp, 8
        test al, al
        jz hmdRejected
        popad
        popfd
        mov dword ptr [esp + 34h], 1
        jmp dword ptr [g_renderTreeVisibleContinuation]

    hmdRejected:
        popad
        popfd
        jmp dword ptr [g_renderTreeRejectedContinuation]

    vanillaVisible:
        jmp dword ptr [g_renderTreeVisibleContinuation]
    }
}

bool WriteRelativeJump(uint8_t* source, const void* destination) {
    const intptr_t displacement = reinterpret_cast<intptr_t>(destination) -
        reinterpret_cast<intptr_t>(source + 5);
    if (displacement < INT32_MIN || displacement > INT32_MAX) return false;
    source[0] = 0xE9;
    const int32_t relative = static_cast<int32_t>(displacement);
    std::memcpy(source + 1, &relative, sizeof(relative));
    return true;
}

bool InstallRenderTreeHook(uintptr_t module) {
    if (g_renderTreeVisibilityBranchTarget) return true;
    if (!g_executableLayout) return false;
    auto* const target = reinterpret_cast<uint8_t*>(
        module + g_executableLayout->renderTreeVisibilityBranchRva);
    if (std::memcmp(target, kRenderTreeVisibilityBranch.data(),
                    kRenderTreeVisibilityBranchPatchSize) != 0) {
        tmoxr::log::Warn("The RenderTree visibility-branch hook was not installed because the selected executable layout failed validation.");
        return false;
    }

    DWORD oldProtection = 0;
    if (!VirtualProtect(target, kRenderTreeVisibilityBranchPatchSize,
                        PAGE_EXECUTE_READWRITE,
                        &oldProtection)) {
        tmoxr::log::Warn("VirtualProtect failed while installing the RenderTree visibility-branch hook: " +
            std::to_string(GetLastError()));
        return false;
    }
    g_renderTreeVisibleContinuation =
        module + g_executableLayout->renderTreeVisibleContinuationRva;
    g_renderTreeRejectedContinuation =
        module + g_executableLayout->renderTreeRejectedContinuationRva;
    const bool wroteJump = WriteRelativeJump(
        target, reinterpret_cast<void*>(&RenderTreeVisibilityBranchHook));
    if (wroteJump && kRenderTreeVisibilityBranchPatchSize > 5) {
        std::memset(target + 5, 0x90,
                    kRenderTreeVisibilityBranchPatchSize - 5);
    }
    DWORD ignored = 0;
    VirtualProtect(target, kRenderTreeVisibilityBranchPatchSize,
                   oldProtection, &ignored);
    FlushInstructionCache(GetCurrentProcess(), target,
                          kRenderTreeVisibilityBranchPatchSize);
    if (!wroteJump) {
        g_renderTreeVisibleContinuation = 0;
        g_renderTreeRejectedContinuation = 0;
        return false;
    }

    g_renderTreeVisibilityBranchTarget = target;
    tmoxr::log::Info("Installed CHmsViewport::RenderTree rejection-branch hook; only trees rejected by TrackMania will receive an HMD visibility test.");
    return true;
}

void RemoveRenderTreeHook() {
    if (!g_renderTreeVisibilityBranchTarget) return;
    DWORD oldProtection = 0;
    bool restored = false;
    if (VirtualProtect(g_renderTreeVisibilityBranchTarget,
                       kRenderTreeVisibilityBranchPatchSize,
                       PAGE_EXECUTE_READWRITE, &oldProtection)) {
        std::memcpy(g_renderTreeVisibilityBranchTarget,
                    kRenderTreeVisibilityBranch.data(),
                    kRenderTreeVisibilityBranchPatchSize);
        DWORD ignored = 0;
        VirtualProtect(g_renderTreeVisibilityBranchTarget,
                       kRenderTreeVisibilityBranchPatchSize,
                       oldProtection, &ignored);
        FlushInstructionCache(GetCurrentProcess(),
                              g_renderTreeVisibilityBranchTarget,
                              kRenderTreeVisibilityBranchPatchSize);
        restored = true;
    }
    if (!restored) return;
    g_renderTreeVisibilityBranchTarget = nullptr;
    g_renderTreeVisibleContinuation = 0;
    g_renderTreeRejectedContinuation = 0;
}

bool InstallCullingFrustumHook() {
    if (g_originalComputeClippingPlanes) return true;
    const auto module = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    if (!module) return false;
    const ExecutableLayout* const layout = GetExecutableLayout();
    if (!layout) {
        tmoxr::log::Warn("The clipping-plane hook was not installed because this TmForever.exe layout is not supported.");
        return false;
    }
    auto* const target = reinterpret_cast<uint8_t*>(
        module + layout->computeClippingPlanesRva);
    if (std::memcmp(target, kComputeClippingPlanesPrologue.data(),
                    kComputeClippingPlanesPatchSize) != 0) {
        tmoxr::log::Warn("The clipping-plane hook was not installed because the selected executable layout failed validation.");
        return false;
    }

    auto* const trampoline = static_cast<uint8_t*>(VirtualAlloc(
        nullptr, kComputeClippingPlanesPatchSize + 5, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!trampoline) {
        tmoxr::log::Warn("VirtualAlloc failed while installing the clipping-plane hook: " +
            std::to_string(GetLastError()));
        return false;
    }
    std::memcpy(trampoline, target, kComputeClippingPlanesPatchSize);
    if (!WriteRelativeJump(trampoline + kComputeClippingPlanesPatchSize,
                           target + kComputeClippingPlanesPatchSize)) {
        VirtualFree(trampoline, 0, MEM_RELEASE);
        return false;
    }

    DWORD oldProtection = 0;
    if (!VirtualProtect(target, kComputeClippingPlanesPatchSize, PAGE_EXECUTE_READWRITE, &oldProtection)) {
        tmoxr::log::Warn("VirtualProtect failed while installing the clipping-plane hook: " +
            std::to_string(GetLastError()));
        VirtualFree(trampoline, 0, MEM_RELEASE);
        return false;
    }
    g_originalComputeClippingPlanes = reinterpret_cast<ComputeClippingPlanesFn>(trampoline);
    const bool wroteJump = WriteRelativeJump(target, reinterpret_cast<void*>(&ComputeClippingPlanesHook));
    DWORD ignored = 0;
    VirtualProtect(target, kComputeClippingPlanesPatchSize, oldProtection, &ignored);
    FlushInstructionCache(GetCurrentProcess(), target, kComputeClippingPlanesPatchSize);
    if (!wroteJump) {
        g_originalComputeClippingPlanes = nullptr;
        VirtualFree(trampoline, 0, MEM_RELEASE);
        return false;
    }

    g_computeClippingPlanesTarget = target;
    g_computeClippingPlanesTrampoline = trampoline;
    g_executableModuleBase = module;
    tmoxr::log::Info("Installed call-site-filtered HMD-aligned SClippingFrustum hook; auxiliary clipping volumes remain unchanged.");
    InstallRenderTreeHook(module);
    return true;
}

void RemoveCullingFrustumHook() {
    RemoveRenderTreeHook();
    if (!g_computeClippingPlanesTarget || !g_originalComputeClippingPlanes) return;
    DWORD oldProtection = 0;
    bool restored = false;
    if (VirtualProtect(g_computeClippingPlanesTarget, kComputeClippingPlanesPatchSize,
                       PAGE_EXECUTE_READWRITE, &oldProtection)) {
        std::memcpy(g_computeClippingPlanesTarget, kComputeClippingPlanesPrologue.data(),
                    kComputeClippingPlanesPatchSize);
        DWORD ignored = 0;
        VirtualProtect(g_computeClippingPlanesTarget, kComputeClippingPlanesPatchSize, oldProtection, &ignored);
        FlushInstructionCache(GetCurrentProcess(), g_computeClippingPlanesTarget, kComputeClippingPlanesPatchSize);
        restored = true;
    }
    if (!restored) return;
    if (g_computeClippingPlanesTrampoline) VirtualFree(g_computeClippingPlanesTrampoline, 0, MEM_RELEASE);
    g_computeClippingPlanesTarget = nullptr;
    g_computeClippingPlanesTrampoline = nullptr;
    g_originalComputeClippingPlanes = nullptr;
    g_executableModuleBase = 0;
}

bool g_eyeMsaaDisabledForVibrant = false; // TMVS shaded an MSAA eye: stop using MSAA for the session

// The multisample type for a private eye surface of `format`, or NONE when eye
// MSAA is off or the adapter cannot multisample that format in a window.
D3DMULTISAMPLE_TYPE EyeMultisampleType(IDirect3DDevice9* device, D3DFORMAT format, bool depth) {
    const int samples = g_stereo.eyeMsaaSamples;
    if (samples < 2 || g_eyeMsaaDisabledForVibrant) return D3DMULTISAMPLE_NONE;
    const auto type = static_cast<D3DMULTISAMPLE_TYPE>(samples);
    IDirect3D9* d3d = nullptr;
    D3DDEVICE_CREATION_PARAMETERS creation{};
    bool supported = false;
    if (SUCCEEDED(device->GetDirect3D(&d3d)) && d3d) {
        if (SUCCEEDED(device->GetCreationParameters(&creation))) {
            supported = SUCCEEDED(d3d->CheckDeviceMultiSampleType(
                creation.AdapterOrdinal, creation.DeviceType, format, TRUE, type, nullptr));
        }
        d3d->Release();
    }
    if (!supported) {
        static bool unsupportedLogged = false;
        if (!unsupportedLogged) {
            unsupportedLogged = true;
            tmoxr::log::Warn("The graphics adapter does not support " + std::to_string(samples) +
                "x MSAA for the eye " + (depth ? "depth" : "color") + " format " +
                std::to_string(static_cast<int>(format)) + "; rendering the headset image without MSAA.");
        }
        return D3DMULTISAMPLE_NONE;
    }
    return type;
}

void ReleasePrivateEyeTargets() {
    tmoxr::VrBridge::Instance().SetLeftEyeSurface(nullptr);
    tmoxr::VrBridge::Instance().SetRightEyeSurface(nullptr);
    for (auto& pair : g_stereo.colorPairs) {
        pair.source->Release();
        pair.left->Release();
        if (pair.leftTexture) pair.leftTexture->Release();
        if (pair.right) pair.right->Release();
        if (pair.rightTexture) pair.rightTexture->Release();
        if (pair.msaa) pair.msaa->Release();
    }
    g_stereo.colorPairs.clear();
    g_stereo.eyeMsaaColor = nullptr;
    g_stereo.activePairIndex = SIZE_MAX;
    if (g_stereo.eyeMsaaDepth) g_stereo.eyeMsaaDepth->Release();
    g_stereo.eyeMsaaDepth = nullptr;
    g_stereo.trackedLeftColor = nullptr;
    g_stereo.trackedLeftSharedHandle = nullptr;
    g_stereo.rightColor = nullptr;
    g_stereo.rightSharedHandle = nullptr;
    g_stereo.packedEyesActive = false;
    for (auto** resource : {&g_stereo.depthSource, &g_stereo.trackedLeftDepth, &g_stereo.rightDepth}) {
        if (*resource) (*resource)->Release();
        *resource = nullptr;
    }
}

void ReleaseStereoResources() {
    tmoxr::VrBridge::Instance().SetUiSurface(nullptr);
    ReleasePrivateEyeTargets();
    for (auto** resource : {&g_stereo.leftColor, &g_stereo.leftDepth, &g_stereo.uiSurface}) {
        if (*resource) (*resource)->Release();
        *resource = nullptr;
    }
    if (g_stereo.uiTexture) g_stereo.uiTexture->Release();
    g_stereo.uiTexture = nullptr;
    // The shader-analysis cache retains one reference per shader so a later
    // track cannot recycle the same COM pointer for different bytecode and
    // inherit a stale camera-constant mapping.
    for (auto* shader : g_stereo.analyzedShaders) {
        if (shader) shader->Release();
    }
    g_stereo = {};
}

void UpdateStereoRenderConfiguration(const tmoxr::RenderConfiguration& configuration) {
    if (!configuration.eyes[0].width || !configuration.eyes[0].height) return;
    if (configuration.eyes[0].width != configuration.eyes[1].width ||
        configuration.eyes[0].height != configuration.eyes[1].height) {
        static bool unequalSizeWarningWritten = false;
        if (!unequalSizeWarningWritten) {
            unequalSizeWarningWritten = true;
            tmoxr::log::Warn("OpenXR eyes recommend different dimensions; retaining the window-resolution stereo fallback.");
        }
        return;
    }
    g_stereo.renderConfiguration = configuration;
    g_stereo.haveRenderConfiguration = true;
    if (g_stereo.renderWidth == configuration.eyes[0].width &&
        g_stereo.renderHeight == configuration.eyes[0].height) return;
    ReleasePrivateEyeTargets();
    g_stereo.renderWidth = configuration.eyes[0].width;
    g_stereo.renderHeight = configuration.eyes[0].height;
    tmoxr::log::Info("Switching private stereo rendering from window resolution to OpenXR recommended resolution: " +
        std::to_string(g_stereo.renderWidth) + "x" + std::to_string(g_stereo.renderHeight) + " per eye.");
}

bool EnsureStereoEyeColor(IDirect3DDevice9* device) {
    if (!g_stereo.activeColor) return false;
    for (size_t index = 0; index < g_stereo.colorPairs.size(); ++index) {
        const auto& pair = g_stereo.colorPairs[index];
        if (pair.source == g_stereo.activeColor) {
            g_stereo.trackedLeftColor = pair.left;
            g_stereo.trackedLeftSharedHandle = pair.leftSharedHandle;
            g_stereo.rightColor = pair.right;
            g_stereo.rightSharedHandle = pair.rightSharedHandle;
            g_stereo.packedEyesActive = pair.packed;
            g_stereo.eyeMsaaColor = pair.msaa;
            g_stereo.activePairIndex = index;
            return true;
        }
    }
    D3DSURFACE_DESC color{};
    if (FAILED(g_stereo.activeColor->GetDesc(&color))) return false;
    // Ignore shadow maps, bloom buffers, and other auxiliary passes. Their
    // contents are not a suitable headset eye image and caused allocation churn.
    // Known source surfaces return through the cache above, avoiding a D3D
    // GetDesc call for every perspective draw.
    if (color.Width != g_stereo.primaryWidth || color.Height != g_stereo.primaryHeight || color.Format != g_stereo.primaryFormat) return false;
    if (g_stereo.colorPairs.size() >= 16) {
        tmoxr::log::Warn("Native stereo skipped: scene color-target cache is full.");
        return false;
    }
    IDirect3DTexture9* leftTexture = nullptr;
    IDirect3DTexture9* rightTexture = nullptr;
    IDirect3DSurface9* left = nullptr;
    IDirect3DSurface9* right = nullptr;
    HANDLE leftSharedHandle = nullptr;
    HANDLE rightSharedHandle = nullptr;
    const UINT packedWidth = g_stereo.renderWidth * 2u;
    IDirect3DDevice9Ex* extendedDevice = nullptr;
    const bool canShare = color.Format == D3DFMT_A8R8G8B8 &&
        SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&extendedDevice)));
    bool shared = false;
    if (canShare) {
        const HRESULT leftResult = extendedDevice->CreateTexture(packedWidth, g_stereo.renderHeight, 1,
            D3DUSAGE_RENDERTARGET, color.Format, D3DPOOL_DEFAULT, &leftTexture, &leftSharedHandle);
        shared = SUCCEEDED(leftResult) &&
            SUCCEEDED(leftTexture->GetSurfaceLevel(0, &left));
        if (shared) {
            right = left;
            right->AddRef();
            rightSharedHandle = leftSharedHandle;
        }
    }
    if (extendedDevice) extendedDevice->Release();
    if (!shared) {
        if (left) left->Release();
        if (right) right->Release();
        if (leftTexture) leftTexture->Release();
        if (rightTexture) rightTexture->Release();
        left = nullptr;
        right = nullptr;
        leftTexture = nullptr;
        rightTexture = nullptr;
        leftSharedHandle = nullptr;
        rightSharedHandle = nullptr;
    }
    bool textureBacked = shared;
    if (!shared) {
        const HRESULT leftResult = device->CreateTexture(packedWidth, g_stereo.renderHeight, 1,
            D3DUSAGE_RENDERTARGET, color.Format, D3DPOOL_DEFAULT, &leftTexture, nullptr);
        textureBacked = SUCCEEDED(leftResult) &&
            SUCCEEDED(leftTexture->GetSurfaceLevel(0, &left));
        if (textureBacked) {
            right = left;
            right->AddRef();
        }
    }
    if (!textureBacked) {
        if (left) left->Release();
        if (right) right->Release();
        if (leftTexture) leftTexture->Release();
        if (rightTexture) rightTexture->Release();
        left = nullptr;
        right = nullptr;
        leftTexture = nullptr;
        rightTexture = nullptr;
    }
    if (!textureBacked &&
        FAILED(device->CreateRenderTarget(packedWidth, g_stereo.renderHeight, color.Format,
            D3DMULTISAMPLE_NONE, 0, FALSE, &left, nullptr))) {
        if (left) left->Release();
        if (right) right->Release();
        tmoxr::log::Warn("Native stereo skipped: could not allocate the packed eye color target.");
        return false;
    }
    if (!right) {
        right = left;
        right->AddRef();
    }
    IDirect3DSurface9* msaa = nullptr;
    const D3DMULTISAMPLE_TYPE msaaType = EyeMultisampleType(device, color.Format, false);
    if (msaaType != D3DMULTISAMPLE_NONE) {
        const HRESULT msaaResult = device->CreateRenderTarget(packedWidth, g_stereo.renderHeight,
            color.Format, msaaType, 0, FALSE, &msaa, nullptr);
        if (FAILED(msaaResult)) {
            msaa = nullptr;
            tmoxr::log::Warn("Could not allocate the " + std::to_string(g_stereo.eyeMsaaSamples) +
                "x MSAA eye color target (out of video memory?); this scene target renders without MSAA. HRESULT=" +
                std::to_string(static_cast<long>(msaaResult)));
        } else {
            tmoxr::log::Info("Allocated " + std::to_string(g_stereo.eyeMsaaSamples) +
                "x MSAA packed eye color target: " + std::to_string(packedWidth) + "x" +
                std::to_string(g_stereo.renderHeight) + ".");
        }
    }
    g_stereo.activeColor->AddRef();
    g_stereo.colorPairs.push_back({g_stereo.activeColor, leftTexture, left, leftSharedHandle,
        rightTexture, right, rightSharedHandle, true, msaa, false});
    g_stereo.eyeMsaaColor = msaa;
    g_stereo.activePairIndex = g_stereo.colorPairs.size() - 1;
    g_stereo.trackedLeftColor = left;
    g_stereo.trackedLeftSharedHandle = leftSharedHandle;
    g_stereo.rightColor = right;
    g_stereo.rightSharedHandle = rightSharedHandle;
    g_stereo.packedEyesActive = true;
    const char* allocation = shared ? "shared-GPU" : (textureBacked ? "texture-backed" : "surface fallback");
    tmoxr::log::Info(std::string("Allocated ") + allocation +
        " tracked stereo color targets for active scene pass: " + std::to_string(g_stereo.renderWidth) +
        "x" + std::to_string(g_stereo.renderHeight) + " per eye in one packed target.");
    return true;
}

bool EnsureStereoEyeDepth(IDirect3DDevice9* device) {
    if (!g_stereo.activeDepth) return false;
    if (g_stereo.depthSource == g_stereo.activeDepth && g_stereo.trackedLeftDepth && g_stereo.rightDepth) return true;
    if (g_stereo.depthSource) g_stereo.depthSource->Release();
    if (g_stereo.rightDepth) g_stereo.rightDepth->Release();
    if (g_stereo.trackedLeftDepth) g_stereo.trackedLeftDepth->Release();
    if (g_stereo.eyeMsaaDepth) g_stereo.eyeMsaaDepth->Release();
    g_stereo.depthSource = nullptr;
    g_stereo.rightDepth = nullptr;
    g_stereo.trackedLeftDepth = nullptr;
    g_stereo.eyeMsaaDepth = nullptr;
    D3DSURFACE_DESC depth{};
    bool depthCreated = false;
    if (SUCCEEDED(g_stereo.activeDepth->GetDesc(&depth))) {
        if (depth.Format == static_cast<D3DFORMAT>(MAKEFOURCC('I', 'N', 'T', 'Z'))) {
            // A readable depth texture (TM Vibrant Shaders' INTZ): cannot be a plain surface, so make
            // the packed stereo depth as an INTZ texture and keep its top-level surface.
            IDirect3DTexture9* intz = nullptr;
            if (SUCCEEDED(device->CreateTexture(g_stereo.renderWidth * 2u, g_stereo.renderHeight, 1,
                    D3DUSAGE_DEPTHSTENCIL, depth.Format, D3DPOOL_DEFAULT, &intz, nullptr)) && intz) {
                depthCreated = SUCCEEDED(intz->GetSurfaceLevel(0, &g_stereo.trackedLeftDepth));
                intz->Release(); // the surface keeps its texture alive
                if (depthCreated) tmoxr::log::Info("Packed stereo depth allocated as an INTZ texture (readable depth).");
            }
        } else {
            depthCreated = SUCCEEDED(device->CreateDepthStencilSurface(
                g_stereo.renderWidth * 2u, g_stereo.renderHeight, depth.Format, D3DMULTISAMPLE_NONE, 0, TRUE,
                &g_stereo.trackedLeftDepth, nullptr));
        }
        // The MSAA depth is only ever bound as a depth buffer, never read. A readable INTZ
        // depth cannot be multisampled, so use the equivalent D24S8 layout instead: TM Vibrant
        // Shaders installs INTZ even when it does not shade the eyes, and if it does shade
        // them, VibrantSceneBegin turns eye MSAA off and the INTZ eye depth takes over.
        const D3DFORMAT msaaDepthFormat =
            depth.Format == static_cast<D3DFORMAT>(MAKEFOURCC('I', 'N', 'T', 'Z')) ? D3DFMT_D24S8 : depth.Format;
        const D3DMULTISAMPLE_TYPE msaaType =
            depthCreated ? EyeMultisampleType(device, msaaDepthFormat, true) : D3DMULTISAMPLE_NONE;
        if (msaaType != D3DMULTISAMPLE_NONE) {
            const HRESULT msaaResult = device->CreateDepthStencilSurface(
                g_stereo.renderWidth * 2u, g_stereo.renderHeight, msaaDepthFormat, msaaType, 0, TRUE,
                &g_stereo.eyeMsaaDepth, nullptr);
            if (FAILED(msaaResult)) {
                g_stereo.eyeMsaaDepth = nullptr;
                tmoxr::log::Warn("Could not allocate the MSAA eye depth surface; rendering without MSAA. HRESULT=" +
                    std::to_string(static_cast<long>(msaaResult)));
            } else {
                tmoxr::log::Info("Allocated " + std::to_string(g_stereo.eyeMsaaSamples) +
                    "x MSAA packed eye depth surface (format " +
                    std::to_string(static_cast<int>(msaaDepthFormat)) + ").");
            }
        }
    }
    if (!depthCreated) {
        tmoxr::log::Warn("Native stereo skipped: could not allocate private eye depth surfaces.");
        if (g_stereo.trackedLeftDepth) g_stereo.trackedLeftDepth->Release();
        if (g_stereo.rightDepth) g_stereo.rightDepth->Release();
        g_stereo.trackedLeftDepth = nullptr;
        g_stereo.rightDepth = nullptr;
        return false;
    }
    g_stereo.rightDepth = g_stereo.trackedLeftDepth;
    g_stereo.rightDepth->AddRef();
    g_stereo.activeDepth->AddRef();
    g_stereo.depthSource = g_stereo.activeDepth;
    tmoxr::log::Info("Allocated private packed stereo depth surface: " +
        std::to_string(g_stereo.renderWidth * 2u) + "x" +
        std::to_string(g_stereo.renderHeight) + ".");
    return true;
}

// Eye MSAA is used for the active scene target when its pair has a multisampled
// color target and a matching multisampled depth surface exists. Both eyes share
// one packed target, so the separate-eye layout never uses it.
bool EyeMsaaActive() {
    return g_stereo.eyeMsaaColor && g_stereo.eyeMsaaDepth && g_stereo.packedEyesActive &&
        !g_eyeMsaaDisabledForVibrant;
}

IDirect3DSurface9* EyeRenderColor(bool rightEye) {
    if (EyeMsaaActive()) return g_stereo.eyeMsaaColor;
    return rightEye ? g_stereo.rightColor : g_stereo.trackedLeftColor;
}

IDirect3DSurface9* EyeRenderDepth(bool rightEye) {
    if (EyeMsaaActive()) return g_stereo.eyeMsaaDepth;
    return rightEye ? g_stereo.rightDepth : g_stereo.trackedLeftDepth;
}

void MarkEyeMsaaDirty() {
    if (EyeMsaaActive() && g_stereo.activePairIndex < g_stereo.colorPairs.size()) {
        g_stereo.colorPairs[g_stereo.activePairIndex].msaaDirty = true;
    }
}

// Copies a pair's multisampled eyes into its single-sample shared eye image.
// The caller must be outside a D3D9 scene (as for the desktop-mirror copy).
void ResolveEyeMsaaPair(IDirect3DDevice9* device, StereoResources::ColorPair& pair) {
    if (!pair.msaa || !pair.msaaDirty || !pair.left) return;
    pair.msaaDirty = false;
    // Once MSAA is given up, `left` is drawn directly: stale samples must not overwrite it.
    if (g_eyeMsaaDisabledForVibrant) return;
    const HRESULT result = device->StretchRect(pair.msaa, nullptr, pair.left, nullptr, D3DTEXF_NONE);
    if (FAILED(result)) {
        static bool resolveFailureLogged = false;
        if (!resolveFailureLogged) {
            resolveFailureLogged = true;
            tmoxr::log::Error("Could not resolve the MSAA eye image; set Graphics.MSAA=0 and attach the log. HRESULT=" +
                std::to_string(static_cast<long>(result)));
        }
    } else {
        static bool firstResolveLogged = false;
        if (!firstResolveLogged) {
            firstResolveLogged = true;
            tmoxr::log::Info("Eye MSAA is active: resolved the first " + std::to_string(g_stereo.eyeMsaaSamples) +
                "x multisampled eye image.");
        }
    }
}

// Resolves every pair with pending MSAA draws, splitting an open scene if needed.
void ResolveAllEyeMsaa(IDirect3DDevice9* device) {
    bool pending = false;
    for (const auto& pair : g_stereo.colorPairs) pending = pending || (pair.msaa && pair.msaaDirty);
    if (!pending) return;
    const bool resumeScene = g_stereo.sceneActive;
    if (resumeScene) {
        if (FAILED(g_originalEndScene(device))) return;
        g_stereo.sceneActive = false;
    }
    for (auto& pair : g_stereo.colorPairs) ResolveEyeMsaaPair(device, pair);
    if (resumeScene) g_stereo.sceneActive = SUCCEEDED(g_originalBeginScene(device));
}

bool CreateStereoResources(IDirect3DDevice9* device) {
    ReleaseStereoResources();
    g_stereo.eyeMsaaSamples = g_cameraSettings.eyeMsaaSamples.load(std::memory_order_relaxed);
    if (FAILED(device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &g_stereo.leftColor)) ||
        FAILED(device->GetDepthStencilSurface(&g_stereo.leftDepth))) {
        tmoxr::log::Warn("Native stereo unavailable: TrackMania did not expose a color/depth backbuffer pair.");
        ReleaseStereoResources();
        return false;
    }
    D3DSURFACE_DESC color{};
    D3DSURFACE_DESC depth{};
    if (FAILED(g_stereo.leftColor->GetDesc(&color)) || FAILED(g_stereo.leftDepth->GetDesc(&depth))) {
        tmoxr::log::Warn("Native stereo unavailable: could not describe TrackMania render surfaces.");
        ReleaseStereoResources();
        return false;
    }
    g_stereo.activeColor = g_stereo.leftColor;
    g_stereo.activeDepth = g_stereo.leftDepth;
    g_stereo.primaryWidth = color.Width;
    g_stereo.primaryHeight = color.Height;
    g_stereo.renderWidth = color.Width;
    g_stereo.renderHeight = color.Height;
    g_stereo.primaryFormat = color.Format;
    IDirect3DDevice9Ex* extendedDevice = nullptr;
    device->QueryInterface(IID_PPV_ARGS(&extendedDevice));
    HRESULT uiTextureResult = E_FAIL;
    if (extendedDevice) {
        uiTextureResult = extendedDevice->CreateTexture(color.Width, color.Height, 1, D3DUSAGE_RENDERTARGET,
            D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &g_stereo.uiTexture, &g_stereo.uiSharedHandle);
        extendedDevice->Release();
    }
    if (FAILED(uiTextureResult)) {
        g_stereo.uiSharedHandle = nullptr;
        uiTextureResult = device->CreateTexture(color.Width, color.Height, 1, D3DUSAGE_RENDERTARGET,
            D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &g_stereo.uiTexture, nullptr);
    }
    if (FAILED(uiTextureResult) ||
        FAILED(g_stereo.uiTexture->GetSurfaceLevel(0, &g_stereo.uiSurface))) {
        if (g_stereo.uiSurface) g_stereo.uiSurface->Release();
        if (g_stereo.uiTexture) g_stereo.uiTexture->Release();
        g_stereo.uiSurface = nullptr;
        g_stereo.uiTexture = nullptr;
        tmoxr::log::Warn("Headset UI unavailable: could not allocate the transparent UI capture target.");
    } else {
        tmoxr::log::Info("Allocated transparent headset UI capture target: " +
            std::to_string(color.Width) + "x" + std::to_string(color.Height) + ".");
    }
    if (!EnsureStereoEyeDepth(device)) {
        ReleaseStereoResources();
        return false;
    }
    g_stereo.haveGameViewport = SUCCEEDED(device->GetViewport(&g_stereo.gameViewport));
    g_stereo.ready = true;
    tmoxr::log::Info("Experimental native stereo resources initialized: " + std::to_string(color.Width) + "x" + std::to_string(color.Height) + ".");
    tmoxr::log::Info("Stereo camera baseline for TrackMania's reflected X projection: left=0.000 m, right=-0.064 m.");
    return true;
}

bool CanReplayStereoDraw(IDirect3DDevice9* device) {
    return g_stereo.ready && g_stereo.perspective && EnsureStereoEyeColor(device) && EnsureStereoEyeDepth(device);
}

bool MirrorEyeToDesktopEnabled() {
    return g_cameraSettings.mirrorEyeToDesktop.load(std::memory_order_relaxed);
}

void RestoreDeferredShaderEyeState(IDirect3DDevice9* device) {
    if (!g_stereo.deferredShaderRestorePending) return;
    g_originalSetVertexShaderConstantF(device,
        g_stereo.deferredShaderRestoreBaseRegister,
        g_stereo.deferredShaderRestoreMatrix.data(), 4);
    g_stereo.deferredShaderRestorePending = false;
    ++g_stereo.actualDeferredShaderRestores;
}

void RestoreGameTarget(IDirect3DDevice9* device) {
    if (g_stereo.eyeViewportActive) {
        if (g_stereo.haveGameViewport) {
            g_originalSetViewport(device, &g_stereo.gameViewport);
        }
        g_stereo.eyeViewportActive = false;
    }
    if (g_stereo.trackedEyeTargetBound) {
        g_originalSetDepthStencilSurface(device, nullptr);
        g_originalSetRenderTarget(device, 0, g_stereo.activeColor);
        g_originalSetDepthStencilSurface(device, g_stereo.activeDepth);
        g_stereo.trackedEyeTargetBound = false;
        ++g_stereo.actualGameTargetRestores;
    }
}

void FlushDesktopEyeMirror(IDirect3DDevice9* device) {
    // Stereo replay can deliberately leave the right-eye target bound between
    // consecutive world draws. Any ordinary game/UI work must see the logical
    // TrackMania target again, whether or not a mirror copy is pending.
    RestoreDeferredShaderEyeState(device);
    RestoreGameTarget(device);
    if (!g_stereo.desktopMirrorDirty) return;
    for (auto& pair : g_stereo.colorPairs) {
        if (pair.source != g_stereo.activeColor || !pair.left) continue;
        const bool resumeScene = g_stereo.sceneActive;
        if (resumeScene) {
            const HRESULT endResult = g_originalEndScene(device);
            if (FAILED(endResult)) {
                if (!g_stereo.desktopMirrorFailureLogged) {
                    g_stereo.desktopMirrorFailureLogged = true;
                    tmoxr::log::Warn("Could not split the D3D9 scene for desktop eye mirroring. HRESULT=" +
                        std::to_string(static_cast<long>(endResult)));
                }
                return;
            }
            g_stereo.sceneActive = false;
        }
        // A multisampled surface cannot be stretched: resolve into the eye image first.
        ResolveEyeMsaaPair(device, pair);
        RECT leftEyeRect{
            0, 0, static_cast<LONG>(g_stereo.renderWidth),
            static_cast<LONG>(g_stereo.renderHeight)};
        const HRESULT result = device->StretchRect(
            pair.left, pair.packed ? &leftEyeRect : nullptr,
            pair.source, nullptr, D3DTEXF_NONE);
        if (resumeScene) {
            const HRESULT beginResult = g_originalBeginScene(device);
            g_stereo.sceneActive = SUCCEEDED(beginResult);
            if (FAILED(beginResult)) {
                tmoxr::log::Error("Could not resume the D3D9 scene after desktop eye mirroring. HRESULT=" +
                    std::to_string(static_cast<long>(beginResult)));
            }
        }
        if (FAILED(result)) {
            if (!g_stereo.desktopMirrorFailureLogged) {
                g_stereo.desktopMirrorFailureLogged = true;
                tmoxr::log::Warn("Could not mirror the tracked eye into TrackMania's desktop render target; "
                    "disable MirrorEyeToDesktop. HRESULT=" + std::to_string(static_cast<long>(result)));
            }
            return;
        }
        g_stereo.desktopMirrorDirty = false;
        ++g_stereo.mirroredDesktopPasses;
        return;
    }
}

Matrix4 IdentityMatrix() {
    return {1.0f, 0.0f, 0.0f, 0.0f,
            0.0f, 1.0f, 0.0f, 0.0f,
            0.0f, 0.0f, 1.0f, 0.0f,
            0.0f, 0.0f, 0.0f, 1.0f};
}

Matrix4 MultiplyMatrix(const Matrix4& a, const Matrix4& b) {
    Matrix4 result{};
    for (UINT row = 0; row < 4; ++row) {
        for (UINT column = 0; column < 4; ++column) {
            for (UINT inner = 0; inner < 4; ++inner) {
                result[row * 4 + column] += a[row * 4 + inner] * b[inner * 4 + column];
            }
        }
    }
    return result;
}

bool InvertMatrix(const Matrix4& input, Matrix4& inverse) {
    float augmented[4][8]{};
    for (UINT row = 0; row < 4; ++row) {
        for (UINT column = 0; column < 4; ++column) augmented[row][column] = input[row * 4 + column];
        augmented[row][row + 4] = 1.0f;
    }
    for (UINT column = 0; column < 4; ++column) {
        UINT pivot = column;
        for (UINT row = column + 1; row < 4; ++row) {
            if (std::abs(augmented[row][column]) > std::abs(augmented[pivot][column])) pivot = row;
        }
        if (std::abs(augmented[pivot][column]) < 0.000001f) return false;
        if (pivot != column) {
            for (UINT item = 0; item < 8; ++item) std::swap(augmented[pivot][item], augmented[column][item]);
        }
        const float divisor = augmented[column][column];
        for (UINT item = 0; item < 8; ++item) augmented[column][item] /= divisor;
        for (UINT row = 0; row < 4; ++row) {
            if (row == column) continue;
            const float factor = augmented[row][column];
            for (UINT item = 0; item < 8; ++item) augmented[row][item] -= factor * augmented[column][item];
        }
    }
    for (UINT row = 0; row < 4; ++row) {
        for (UINT column = 0; column < 4; ++column) inverse[row * 4 + column] = augmented[row][column + 4];
    }
    return true;
}

Matrix4 TransposedProjection() {
    const float* source = &g_stereo.projection._11;
    Matrix4 projection{};
    for (UINT row = 0; row < 4; ++row) {
        for (UINT column = 0; column < 4; ++column) projection[row * 4 + column] = source[column * 4 + row];
    }
    return projection;
}

Matrix4 EyeProjection(bool rightEye) {
    const Matrix4 gameProjection = TransposedProjection();
    if (!g_stereo.haveRenderConfiguration) return gameProjection;
    const auto& eye = g_stereo.renderConfiguration.eyes[rightEye ? 1 : 0];
    const float tangentLeft = std::tan(eye.angleLeft);
    const float tangentRight = std::tan(eye.angleRight);
    const float tangentDown = std::tan(eye.angleDown);
    const float tangentUp = std::tan(eye.angleUp);
    const float horizontal = tangentRight - tangentLeft;
    const float vertical = tangentUp - tangentDown;
    if (horizontal < 0.001f || vertical < 0.001f) return gameProjection;
    Matrix4 projection{};
    // TrackMania's camera projection has a negative horizontal scale. Preserve
    // each original axis sign or one reflected axis reverses winding, mirrors
    // the world, and makes ordinary backface culling appear inside-out.
    projection[0] = std::copysign(2.0f / horizontal, gameProjection[0]);
    projection[2] = -(tangentRight + tangentLeft) / horizontal;
    projection[5] = std::copysign(2.0f / vertical, gameProjection[5]);
    projection[6] = -(tangentUp + tangentDown) / vertical;
    // Retain TrackMania's near/far depth mapping while replacing only FOV.
    projection[10] = gameProjection[10];
    projection[11] = gameProjection[11];
    const bool cockpitNearClip = CockpitCameraActive();
    const bool farClipOverride = g_cameraSettings.farClipOverride.load(std::memory_order_relaxed);
    if ((cockpitNearClip || farClipOverride) && gameProjection[10] > 1.0f && gameProjection[11] < 0.0f) {
        // D3D's projection stores far/(far-near) and -near*far/(far-near): recover
        // TrackMania's planes so each override leaves the other plane as the game set it.
        const float farClip = farClipOverride
            ? g_cameraSettings.farClip.load(std::memory_order_relaxed)
            : -gameProjection[11] / (gameProjection[10] - 1.0f);
        const float nearClip = cockpitNearClip
            ? g_cameraSettings.cockpitNearClip.load(std::memory_order_relaxed)
            : -gameProjection[11] / gameProjection[10];
        if (std::isfinite(farClip) && farClip > nearClip) {
            projection[10] = farClip / (farClip - nearClip);
            projection[11] = -nearClip * projection[10];
        }
    }
    projection[14] = gameProjection[14];
    projection[15] = gameProjection[15];
    return projection;
}

Matrix4 HorizonCorrectionMatrix() {
    Matrix4 correction = IdentityMatrix();
    if (!CockpitCameraActive() ||
        !g_cameraSettings.horizonLock.load(std::memory_order_relaxed) ||
        !g_stereo.haveView) {
        return correction;
    }

    // D3D's row-vector view rotation stores the camera's world-space right,
    // up, and forward axes in its columns. Build a yaw-only target view and
    // post-correct the game view so the car can pitch and roll beneath a level
    // headset horizon without changing its heading.
    const float view[3][3] = {
        {g_stereo.view._11, g_stereo.view._12, g_stereo.view._13},
        {g_stereo.view._21, g_stereo.view._22, g_stereo.view._23},
        {g_stereo.view._31, g_stereo.view._32, g_stereo.view._33}};
    constexpr float radiansToDegrees = 57.29577951308232f;
    const float tiltDegrees = std::acos(std::clamp(view[1][1], -1.0f, 1.0f)) * radiansToDegrees;
    const float releaseStart = g_cameraSettings.horizonLockReleaseStart.load(std::memory_order_relaxed);
    const float releaseEnd = g_cameraSettings.horizonLockReleaseEnd.load(std::memory_order_relaxed);
    float lockStrength = std::clamp((releaseEnd - tiltDegrees) / (releaseEnd - releaseStart), 0.0f, 1.0f);
    lockStrength = lockStrength * lockStrength * (3.0f - 2.0f * lockStrength);
    // At steep, vertical, and inverted attitudes, follow the car completely.
    // Besides feeling natural in loops, returning here avoids deriving yaw
    // when the car's forward direction is nearly vertical.
    if (lockStrength <= 0.0001f) return correction;

    const float horizontalForward = std::hypot(view[0][2], view[2][2]);
    if (!std::isfinite(horizontalForward) || horizontalForward < 0.001f) return correction;
    const float yawSin = view[0][2] / horizontalForward;
    const float yawCos = view[2][2] / horizontalForward;
    const float yawOnly[3][3] = {
        {yawCos, 0.0f, yawSin},
        {0.0f, 1.0f, 0.0f},
        {-yawSin, 0.0f, yawCos}};

    // H(row) = inverse(Vrotation) * Vyaw. Camera rotations are orthonormal, so
    // the inverse is the transpose. Return H transposed for the column-matrix
    // correction used by both fixed-function and shader stereo paths.
    for (UINT row = 0; row < 3; ++row) {
        for (UINT column = 0; column < 3; ++column) {
            float value = 0.0f;
            for (UINT inner = 0; inner < 3; ++inner) value += view[inner][column] * yawOnly[inner][row];
            correction[row * 4 + column] = value;
        }
    }

    // Scale the corrective rotation with a quaternion so the transition does
    // not shear or shrink the world as the horizon lock releases for a loop.
    float quaternionW = std::sqrt(std::max(0.0f,
        1.0f + correction[0] + correction[5] + correction[10])) * 0.5f;
    float quaternionX = 0.0f;
    float quaternionY = 0.0f;
    float quaternionZ = 0.0f;
    if (quaternionW > 0.0001f) {
        const float inverseFourW = 0.25f / quaternionW;
        quaternionX = (correction[9] - correction[6]) * inverseFourW;
        quaternionY = (correction[2] - correction[8]) * inverseFourW;
        quaternionZ = (correction[4] - correction[1]) * inverseFourW;
    } else {
        // Stable fallback for corrections near 180 degrees.
        quaternionX = std::sqrt(std::max(0.0f, (1.0f + correction[0] - correction[5] - correction[10]) * 0.25f));
        quaternionY = std::copysign(
            std::sqrt(std::max(0.0f, (1.0f - correction[0] + correction[5] - correction[10]) * 0.25f)),
            correction[1] + correction[4]);
        quaternionZ = std::copysign(
            std::sqrt(std::max(0.0f, (1.0f - correction[0] - correction[5] + correction[10]) * 0.25f)),
            correction[2] + correction[8]);
    }
    if (quaternionW < 0.0f) {
        quaternionX = -quaternionX;
        quaternionY = -quaternionY;
        quaternionZ = -quaternionZ;
        quaternionW = -quaternionW;
    }
    const float quaternionLength = std::sqrt(quaternionX * quaternionX + quaternionY * quaternionY +
        quaternionZ * quaternionZ + quaternionW * quaternionW);
    if (quaternionLength < 0.0001f) return IdentityMatrix();
    quaternionX /= quaternionLength;
    quaternionY /= quaternionLength;
    quaternionZ /= quaternionLength;
    quaternionW = std::clamp(quaternionW / quaternionLength, -1.0f, 1.0f);
    const float halfAngle = std::acos(quaternionW);
    const float sinHalfAngle = std::sin(halfAngle);
    if (std::abs(sinHalfAngle) > 0.0001f) {
        const float scaledHalfAngle = halfAngle * lockStrength;
        const float vectorScale = std::sin(scaledHalfAngle) / sinHalfAngle;
        quaternionX *= vectorScale;
        quaternionY *= vectorScale;
        quaternionZ *= vectorScale;
        quaternionW = std::cos(scaledHalfAngle);
    }
    correction = IdentityMatrix();
    correction[0] = 1.0f - 2.0f * (quaternionY * quaternionY + quaternionZ * quaternionZ);
    correction[1] = 2.0f * (quaternionX * quaternionY - quaternionZ * quaternionW);
    correction[2] = 2.0f * (quaternionX * quaternionZ + quaternionY * quaternionW);
    correction[4] = 2.0f * (quaternionX * quaternionY + quaternionZ * quaternionW);
    correction[5] = 1.0f - 2.0f * (quaternionX * quaternionX + quaternionZ * quaternionZ);
    correction[6] = 2.0f * (quaternionY * quaternionZ - quaternionX * quaternionW);
    correction[8] = 2.0f * (quaternionX * quaternionZ - quaternionY * quaternionW);
    correction[9] = 2.0f * (quaternionY * quaternionZ + quaternionX * quaternionW);
    correction[10] = 1.0f - 2.0f * (quaternionX * quaternionX + quaternionY * quaternionY);
    if (!g_horizonLockLogged.exchange(true)) {
        tmoxr::log::Info("Camera 3 adaptive horizon lock is active: stabilization releases smoothly for steep and inverted track sections.");
    }
    return correction;
}

Matrix4 HeadViewMatrix(float eyeOffsetMeters) {
    const float x = g_stereo.haveHeadPose ? g_stereo.headPose.orientation[0] : 0.0f;
    const float y = g_stereo.haveHeadPose ? g_stereo.headPose.orientation[1] : 0.0f;
    const float z = g_stereo.haveHeadPose ? g_stereo.headPose.orientation[2] : 0.0f;
    const float w = g_stereo.haveHeadPose ? g_stereo.headPose.orientation[3] : 1.0f;
    // TrackMania's camera constants use a downward Y basis. Reflecting OpenXR
    // through Y preserves pitch while correcting yaw and roll handedness.
    const float rightHanded[3][3] = {
        {1.0f - 2.0f * (y * y + z * z), 2.0f * (x * y - z * w), 2.0f * (x * z + y * w)},
        {2.0f * (x * y + z * w), 1.0f - 2.0f * (x * x + z * z), 2.0f * (y * z - x * w)},
        {2.0f * (x * z - y * w), 2.0f * (y * z + x * w), 1.0f - 2.0f * (x * x + y * y)}};
    constexpr float reflection[3] = {1.0f, -1.0f, 1.0f};
    float rotation[3][3]{};
    for (UINT row = 0; row < 3; ++row) {
        for (UINT column = 0; column < 3; ++column) {
            rotation[row][column] = reflection[row] * rightHanded[row][column] * reflection[column];
        }
    }
    const float worldScalePercent = std::clamp(
        g_cameraSettings.worldScalePercent.load(std::memory_order_relaxed), 0.5f, 100.0f);
    const float inverseWorldScale = 100.0f / worldScalePercent;
    // Leave the configured camera/seat anchor unchanged, but enlarge physical
    // head travel and IPD relative to the game world. This is equivalent to
    // shrinking the world around the neutral tracked-head position.
    float cameraPosition[3] = {
        g_stereo.haveHeadPose ? -g_stereo.headPose.position[0] * inverseWorldScale : 0.0f,
        g_stereo.haveHeadPose ? g_stereo.headPose.position[1] * inverseWorldScale : 0.0f,
        g_stereo.haveHeadPose ? -g_stereo.headPose.position[2] * inverseWorldScale : 0.0f};
    if (CockpitCameraActive()) {
        const VehicleProfile activeProfile =
            g_cameraSettings.activeVehicleProfile.load(std::memory_order_relaxed);
        const auto& offset = g_cameraSettings.vehicleProfiles[static_cast<size_t>(activeProfile)];
        cameraPosition[0] -= offset.right.load(std::memory_order_relaxed);
        cameraPosition[1] += offset.up.load(std::memory_order_relaxed);
        cameraPosition[2] += offset.forward.load(std::memory_order_relaxed);
    }
    Matrix4 view = IdentityMatrix();
    for (UINT row = 0; row < 3; ++row) {
        for (UINT column = 0; column < 3; ++column) view[row * 4 + column] = rotation[column][row];
        view[row * 4 + 3] = -(rotation[0][row] * cameraPosition[0] +
                               rotation[1][row] * cameraPosition[1] +
                               rotation[2][row] * cameraPosition[2]);
    }
    Matrix4 correctedView = MultiplyMatrix(view, HorizonCorrectionMatrix());
    // Post-multiplying the horizon correction changes the view rotation but
    // would otherwise retain the translation calculated for the uncorrected
    // rotation. That moves the effective camera position around the vanilla
    // camera-space origin on slopes. Recalculate translation from the final
    // rotation so leveling pivots in place at the tracked head center (seat
    // offset + headset translation).
    for (UINT row = 0; row < 3; ++row) {
        correctedView[row * 4 + 3] =
            -(correctedView[row * 4] * cameraPosition[0] +
              correctedView[row * 4 + 1] * cameraPosition[1] +
              correctedView[row * 4 + 2] * cameraPosition[2]);
    }
    // Apply IPD only after horizon correction. Including it in the correction
    // pivot holds each eye at a different world-space point and distorts the
    // stereo baseline as the car pitches or rolls.
    correctedView[3] -= eyeOffsetMeters * inverseWorldScale;
    return correctedView;
}

Matrix4 ApplyHeadPoseToCombinedMatrix(const Matrix4& original, float eyeOffsetMeters, bool rightEye) {
    const size_t eye = rightEye ? 1u : 0u;
    if (!g_stereo.eyeClipAdjustmentValid[eye]) {
        const Matrix4 projection = TransposedProjection();
        const Matrix4 eyeProjection = EyeProjection(rightEye);
        Matrix4 inverseProjection{};
        if (!InvertMatrix(projection, inverseProjection)) {
            Matrix4 fallback = original;
            const float worldScalePercent = std::clamp(
                g_cameraSettings.worldScalePercent.load(std::memory_order_relaxed),
                0.5f, 100.0f);
            fallback[3] += -eyeOffsetMeters * (100.0f / worldScalePercent) *
                           g_stereo.projection._11;
            return fallback;
        }
        g_stereo.eyeClipAdjustments[eye] = MultiplyMatrix(
            MultiplyMatrix(eyeProjection, HeadViewMatrix(eyeOffsetMeters)),
            inverseProjection);
        g_stereo.eyeClipAdjustmentValid[eye] = true;
    }
    return MultiplyMatrix(g_stereo.eyeClipAdjustments[eye], original);
}

// TrackMania draws its sky with a clip-space z row that is a copy of the w row
// (z/w just below 1), pinning every sky vertex to the far plane. Un-projecting
// that through the scene projection divides a ~1e-6 float difference by the
// near-plane term, so the sky lands at a noisy, direction-dependent finite
// distance: it is far-clipped as the head turns (the gradient appears to follow
// the gaze) and picks up IPD/seat parallax (each eye sees a different sky when
// the horizon lock is correcting a banked car). Detect that shape and report the
// constant depth ratio so the draw can be rotated as a direction at infinity.
bool IsFarPlaneLockedMatrix(const Matrix4& original, float& depthRatio) {
    const Matrix4 projection = TransposedProjection();
    if (std::abs(projection[14] - 1.0f) > 0.001f || std::abs(projection[15]) > 0.001f) {
        return false;
    }
    const float* depthRow = original.data() + 8;
    const float* wRow = original.data() + 12;
    const float wLengthSquared = wRow[0] * wRow[0] + wRow[1] * wRow[1] + wRow[2] * wRow[2];
    if (!(wLengthSquared > 1e-12f)) return false;
    const float ratio = (depthRow[0] * wRow[0] + depthRow[1] * wRow[1] + depthRow[2] * wRow[2]) /
        wLengthSquared;
    // Ordinary geometry has depthRow = A * wRow + (0, 0, 0, B), leaving exactly
    // the projection's near term B (about -near, i.e. centimetres to metres) in
    // the translation residual. A far-locked draw has no residual beyond float
    // noise, which scales with the row's translation magnitude. Do not compare
    // against the bound D3DTS_PROJECTION: TrackMania binds the sky's own
    // far-locked projection there (near term exactly 0), which is also why the
    // generic inverse-projection path cannot place the sky.
    const float residual = depthRow[3] - ratio * wRow[3];
    const float noiseTolerance = 0.003f + 4e-7f * std::abs(wRow[3]);
    const bool accepted = std::isfinite(ratio) && std::isfinite(residual) &&
        std::abs(ratio - 1.0f) < 0.001f && std::abs(residual) <= noiseTolerance;
    if (!accepted) return false;
    depthRatio = std::min(ratio, 1.0f);
    return true;
}

bool InvertMatrix3(const float (&input)[3][3], float (&inverse)[3][3]) {
    const float c00 = input[1][1] * input[2][2] - input[1][2] * input[2][1];
    const float c01 = input[1][2] * input[2][0] - input[1][0] * input[2][2];
    const float c02 = input[1][0] * input[2][1] - input[1][1] * input[2][0];
    const float determinant = input[0][0] * c00 + input[0][1] * c01 + input[0][2] * c02;
    if (!std::isfinite(determinant) || std::abs(determinant) < 1e-12f) return false;
    const float scale = 1.0f / determinant;
    inverse[0][0] = c00 * scale;
    inverse[1][0] = c01 * scale;
    inverse[2][0] = c02 * scale;
    inverse[0][1] = (input[0][2] * input[2][1] - input[0][1] * input[2][2]) * scale;
    inverse[1][1] = (input[0][0] * input[2][2] - input[0][2] * input[2][0]) * scale;
    inverse[2][1] = (input[0][1] * input[2][0] - input[0][0] * input[2][1]) * scale;
    inverse[0][2] = (input[0][1] * input[1][2] - input[0][2] * input[1][1]) * scale;
    inverse[1][2] = (input[0][2] * input[1][0] - input[0][0] * input[1][2]) * scale;
    inverse[2][2] = (input[0][0] * input[1][1] - input[0][1] * input[1][0]) * scale;
    return true;
}

// Re-aims a far-plane-locked draw using only the headset (plus horizon-lock)
// rotation. Clip x, y and w are linear in the game-camera-space direction, so
// recover that direction from those three rows alone, never touching the
// ill-conditioned depth row, rotate it, and project it with the eye's FOV.
// Translation (seat offset, head movement, IPD) is deliberately ignored: the
// sky is infinitely far away, so both eyes must see it identically.
bool ApplyHeadPoseToFarPlaneMatrix(const Matrix4& original, float depthRatio, bool rightEye,
                                   Matrix4& result) {
    const size_t eye = rightEye ? 1u : 0u;
    if (!g_stereo.farClipAdjustmentValid[eye]) {
        constexpr UINT clipRows[3] = {0, 1, 3};
        const Matrix4 projection = TransposedProjection();
        const Matrix4 eyeProjection = EyeProjection(rightEye);
        const Matrix4 headView = HeadViewMatrix(0.0f);
        float gameSub[3][3]{};
        float eyeSub[3][3]{};
        for (UINT row = 0; row < 3; ++row) {
            for (UINT column = 0; column < 3; ++column) {
                gameSub[row][column] = projection[clipRows[row] * 4 + column];
                eyeSub[row][column] = eyeProjection[clipRows[row] * 4 + column];
            }
        }
        float clipToDirection[3][3]{};
        if (!InvertMatrix3(gameSub, clipToDirection)) return false;
        float rotatedDirection[3][3]{};
        for (UINT row = 0; row < 3; ++row) {
            for (UINT column = 0; column < 3; ++column) {
                for (UINT inner = 0; inner < 3; ++inner) {
                    rotatedDirection[row][column] +=
                        headView[row * 4 + inner] * clipToDirection[inner][column];
                }
            }
        }
        Matrix4 adjustment{};
        for (UINT row = 0; row < 3; ++row) {
            for (UINT column = 0; column < 3; ++column) {
                float value = 0.0f;
                for (UINT inner = 0; inner < 3; ++inner) {
                    value += eyeSub[row][inner] * rotatedDirection[inner][column];
                }
                adjustment[clipRows[row] * 4 + clipRows[column]] = value;
            }
        }
        g_stereo.farClipAdjustments[eye] = adjustment;
        g_stereo.farClipAdjustmentValid[eye] = true;
    }
    Matrix4 adjustment = g_stereo.farClipAdjustments[eye];
    // Keep the game's own constant depth just inside the far plane, independent
    // of the eye projection's near/far planes.
    for (UINT column = 0; column < 4; ++column) {
        adjustment[8 + column] = depthRatio * adjustment[12 + column];
    }
    result = MultiplyMatrix(adjustment, original);
    return true;
}

uint32_t HashShaderBytecode(IUnknown* shader, bool pixel) {
    if (!shader) return 0;
    static std::vector<std::pair<IUnknown*, uint32_t>> cache;
    for (const auto& entry : cache) {
        if (entry.first == shader) return entry.second;
    }
    UINT byteCount = 0;
    HRESULT result = pixel
        ? static_cast<IDirect3DPixelShader9*>(shader)->GetFunction(nullptr, &byteCount)
        : static_cast<IDirect3DVertexShader9*>(shader)->GetFunction(nullptr, &byteCount);
    uint32_t hash = 2166136261u;
    if (SUCCEEDED(result) && byteCount > 0) {
        std::vector<uint8_t> bytecode(byteCount);
        result = pixel
            ? static_cast<IDirect3DPixelShader9*>(shader)->GetFunction(bytecode.data(), &byteCount)
            : static_cast<IDirect3DVertexShader9*>(shader)->GetFunction(bytecode.data(), &byteCount);
        if (SUCCEEDED(result)) {
            for (const uint8_t byte : bytecode) hash = (hash ^ byte) * 16777619u;
        }
    }
    // Keep cached shaders alive so a recreated shader cannot reuse a cached
    // pointer with a different hash. Bounded like the vertex-shader analysis.
    if (cache.size() < 1024) {
        shader->AddRef();
        cache.emplace_back(shader, hash);
    }
    return hash;
}

DrawSignature CurrentDrawSignature(IDirect3DDevice9* device) {
    DrawSignature signature{};
    signature.vertexShaderHash = HashShaderBytecode(g_stereo.vertexShader, false);
    IDirect3DPixelShader9* pixelShader = nullptr;
    if (SUCCEEDED(device->GetPixelShader(&pixelShader)) && pixelShader) {
        signature.pixelShaderHash = HashShaderBytecode(pixelShader, true);
        pixelShader->Release();
    }
    IDirect3DBaseTexture9* base = nullptr;
    if (SUCCEEDED(device->GetTexture(0, &base)) && base) {
        if (base->GetType() == D3DRTYPE_TEXTURE) {
            D3DSURFACE_DESC desc{};
            if (SUCCEEDED(static_cast<IDirect3DTexture9*>(base)->GetLevelDesc(0, &desc))) {
                signature.width = desc.Width;
                signature.height = desc.Height;
                signature.format = desc.Format;
            }
        }
        base->Release();
    }
    device->GetRenderState(D3DRS_SRCBLEND, &signature.sourceBlend);
    device->GetRenderState(D3DRS_DESTBLEND, &signature.destinationBlend);
    return signature;
}

bool IsCloudDraw(IDirect3DDevice9* device) {
    DWORD alphaBlend = FALSE;
    if (FAILED(device->GetRenderState(D3DRS_ALPHABLENDENABLE, &alphaBlend)) || !alphaBlend) return false;
    const DrawSignature signature = CurrentDrawSignature(device);
    return IsKnownCloudSignature(signature);
}

void LogProbedDraw(IDirect3DDevice9* device, uint32_t index, bool shaderMapped,
                   const std::array<float, 16>& matrix, UINT primitiveCount, UINT vertexCount) {
    float depthRatio = 1.0f;
    const bool farLocked = shaderMapped && IsFarPlaneLockedMatrix(matrix, depthRatio);
    DWORD alphaBlend = 0, sourceBlend = 0, destinationBlend = 0, zEnable = 0, zWrite = 0,
          alphaTest = 0, cull = 0;
    device->GetRenderState(D3DRS_ALPHABLENDENABLE, &alphaBlend);
    device->GetRenderState(D3DRS_SRCBLEND, &sourceBlend);
    device->GetRenderState(D3DRS_DESTBLEND, &destinationBlend);
    device->GetRenderState(D3DRS_ZENABLE, &zEnable);
    device->GetRenderState(D3DRS_ZWRITEENABLE, &zWrite);
    device->GetRenderState(D3DRS_ALPHATESTENABLE, &alphaTest);
    device->GetRenderState(D3DRS_CULLMODE, &cull);
    IDirect3DPixelShader9* pixelShader = nullptr;
    device->GetPixelShader(&pixelShader);
    std::ostringstream text;
    text << "Draw probe #" << index << ": vs=" << g_stereo.vertexShader
         << " ps=" << pixelShader << " oPosMapped=" << shaderMapped
         << " farLocked=" << farLocked << " prims=" << primitiveCount
         << " verts=" << vertexCount << " blend=" << alphaBlend << " src=" << sourceBlend
         << " dst=" << destinationBlend << " z=" << zEnable << " zwrite=" << zWrite
         << " atest=" << alphaTest << " cull=" << cull;
    if (pixelShader) pixelShader->Release();
    for (DWORD stage = 0; stage < 2; ++stage) {
        IDirect3DBaseTexture9* base = nullptr;
        if (FAILED(device->GetTexture(stage, &base)) || !base) continue;
        text << " tex" << stage << "=" << base;
        if (base->GetType() == D3DRTYPE_TEXTURE) {
            D3DSURFACE_DESC desc{};
            if (SUCCEEDED(static_cast<IDirect3DTexture9*>(base)->GetLevelDesc(0, &desc))) {
                text << "(" << desc.Width << "x" << desc.Height << " fmt=" << desc.Format
                     << " levels=" << base->GetLevelCount() << ")";
            }
        } else {
            text << "(type=" << base->GetType() << ")";
        }
        base->Release();
    }
    text << " sig=" << NarrowAscii(DrawSignatureText(CurrentDrawSignature(device)));
    tmoxr::log::Info(text.str());
}

// Decides whether a replayed scene draw is dropped: the draw probe's hidden
// index, or a cloud layer while clouds are disabled.
bool ShouldSkipSceneDraw(IDirect3DDevice9* device, bool shaderMapped,
                         const std::array<float, 16>& matrix, UINT primitiveCount,
                         UINT vertexCount) {
    const uint32_t index = g_drawProbeIndex++;
    // The sky-draw list is only shown in the settings panel.
    float depthRatio = 1.0f;
    if (g_settingsOverlayOpen && shaderMapped && g_drawProbeFarLocked.size() < 256 &&
        IsFarPlaneLockedMatrix(matrix, depthRatio)) {
        g_drawProbeFarLocked.push_back(index);
    }
    if (g_drawProbeLoggingFrame && index < static_cast<uint32_t>(kDrawProbeLogLimit)) {
        LogProbedDraw(device, index, shaderMapped, matrix, primitiveCount, vertexCount);
    }
    if (static_cast<int>(index) == g_drawProbeHide.load(std::memory_order_relaxed)) {
        DWORD alphaBlend = FALSE;
        device->GetRenderState(D3DRS_ALPHABLENDENABLE, &alphaBlend);
        g_drawProbeHiddenSignature = CurrentDrawSignature(device);
        // Only alpha-blended draws can be matched as clouds.
        g_drawProbeHiddenSignatureValid = alphaBlend != FALSE;
        return true;
    }
    return g_cameraSettings.disableClouds.load(std::memory_order_relaxed) && IsCloudDraw(device);
}

D3DMATRIX MultiplyD3DMatrix(const D3DMATRIX& a, const D3DMATRIX& b) {
    D3DMATRIX result{};
    const float* left = &a._11;
    const float* right = &b._11;
    float* output = &result._11;
    for (UINT row = 0; row < 4; ++row) {
        for (UINT column = 0; column < 4; ++column) {
            for (UINT inner = 0; inner < 4; ++inner) output[row * 4 + column] += left[row * 4 + inner] * right[inner * 4 + column];
        }
    }
    return result;
}

void SetFixedFunctionEyePose(IDirect3DDevice9* device, float eyeOffsetMeters, bool rightEye) {
    const Matrix4 projectionColumn = EyeProjection(rightEye);
    D3DMATRIX projectionRow{};
    float* projectionOutput = &projectionRow._11;
    for (UINT row = 0; row < 4; ++row) {
        for (UINT column = 0; column < 4; ++column) projectionOutput[row * 4 + column] = projectionColumn[column * 4 + row];
    }
    g_originalSetTransform(device, D3DTS_PROJECTION, &projectionRow);
    if (!g_stereo.haveView) return;
    const Matrix4 headColumn = HeadViewMatrix(eyeOffsetMeters);
    D3DMATRIX headRow{};
    float* output = &headRow._11;
    for (UINT row = 0; row < 4; ++row) {
        for (UINT column = 0; column < 4; ++column) output[row * 4 + column] = headColumn[column * 4 + row];
    }
    const D3DMATRIX trackedView = MultiplyD3DMatrix(g_stereo.view, headRow);
    g_originalSetTransform(device, D3DTS_VIEW, &trackedView);
}

struct ShaderEyeState {
    UINT baseRegister = 0;
    std::array<float, 16> original{};
    bool active = false;
};

ShaderEyeState CaptureShaderEyeState(IDirect3DDevice9* device) {
    ShaderEyeState state;
    if (!g_stereo.vertexShader) return state;
    for (const auto& info : g_stereo.shaderPositionInfo) {
        if (info.shader != g_stereo.vertexShader) continue;
        state.baseRegister = info.baseRegister;
        bool cached = info.baseRegister + 4 <= g_stereo.validVertexShaderConstants.size();
        for (UINT row = 0; cached && row < 4; ++row) {
            cached = g_stereo.validVertexShaderConstants[info.baseRegister + row];
        }
        if (cached) {
            std::memcpy(state.original.data(),
                g_stereo.vertexShaderConstants.data() + info.baseRegister * 4, sizeof(float) * 16);
            state.active = true;
        } else {
            state.active = SUCCEEDED(device->GetVertexShaderConstantF(info.baseRegister, state.original.data(), 4));
        }
        return state;
    }
    return state;
}

void ApplyShaderEyeState(IDirect3DDevice9* device, const ShaderEyeState& state, float eyeOffsetMeters, bool rightEye) {
    if (!state.active) return;
    float depthRatio = 1.0f;
    Matrix4 matrix{};
    if (IsFarPlaneLockedMatrix(state.original, depthRatio) &&
        ApplyHeadPoseToFarPlaneMatrix(state.original, depthRatio, rightEye, matrix)) {
        if (!g_stereo.farPlaneLockedLogWritten) {
            g_stereo.farPlaneLockedLogWritten = true;
            tmoxr::log::Info("Rendering far-plane-locked shader draw (sky) with rotation-only stereo; depth ratio=" +
                std::to_string(depthRatio) + ".");
        }
    } else {
        matrix = ApplyHeadPoseToCombinedMatrix(state.original, eyeOffsetMeters, rightEye);
    }
    g_originalSetVertexShaderConstantF(device, state.baseRegister, matrix.data(), 4);
    if (!g_stereo.shaderPositionLogWritten) {
        g_stereo.shaderPositionLogWritten = true;
        tmoxr::log::Info("Applying native stereo to shader oPos matrix at c" + std::to_string(state.baseRegister) + "-c" +
            std::to_string(state.baseRegister + 3) + ".");
    }
}

void RestoreShaderEyeState(IDirect3DDevice9* device, const ShaderEyeState& state) {
    if (state.active) g_originalSetVertexShaderConstantF(device, state.baseRegister, state.original.data(), 4);
}

void BeginTrackedEye(IDirect3DDevice9* device, bool rightEye, bool applyFixedFunctionPose,
                     bool setEyeViewport) {
    // D3D9 validates color/depth multisample compatibility at each bind. Clear
    // the old depth surface first so a valid right-eye pair cannot be rejected.
    // The two private eye targets always have matching dimensions and formats,
    // so they can switch directly. Only detach the depth buffer when entering
    // stereo replay from TrackMania's potentially incompatible game target.
    IDirect3DSurface9* color = EyeRenderColor(rightEye);
    IDirect3DSurface9* depth = EyeRenderDepth(rightEye);
    MarkEyeMsaaDirty();
    if (!g_stereo.trackedEyeTargetBound) {
        g_originalSetDepthStencilSurface(device, nullptr);
        const HRESULT colorResult = g_originalSetRenderTarget(device, 0, color);
        const HRESULT depthResult = SUCCEEDED(colorResult) ?
            g_originalSetDepthStencilSurface(device, depth) : colorResult;
        g_stereo.trackedEyeTargetBound = SUCCEEDED(colorResult) && SUCCEEDED(depthResult);
        if (FAILED(colorResult) || FAILED(depthResult)) {
            tmoxr::log::Error(std::string(rightEye ? "Right" : "Left") +
                " tracked-eye render-target bind failed: color HRESULT=" +
                std::to_string(static_cast<long>(colorResult)) +
                ", depth HRESULT=" + std::to_string(static_cast<long>(depthResult)));
        }
    } else if (!g_stereo.packedEyesActive) {
        ++g_stereo.directEyeTargetSwitches;
        const HRESULT colorResult = g_originalSetRenderTarget(device, 0, color);
        const HRESULT depthResult = SUCCEEDED(colorResult) ?
            g_originalSetDepthStencilSurface(device, depth) : colorResult;
        g_stereo.trackedEyeTargetBound = SUCCEEDED(colorResult) && SUCCEEDED(depthResult);
    }
    if (g_stereo.packedEyesActive) {
        D3DVIEWPORT9 viewport{
            rightEye ? g_stereo.renderWidth : 0u, 0,
            g_stereo.renderWidth, g_stereo.renderHeight, 0.0f, 1.0f};
        g_originalSetViewport(device, &viewport);
        g_stereo.eyeViewportActive = true;
        ++g_stereo.directEyeTargetSwitches;
    } else if (setEyeViewport && !g_stereo.eyeViewportActive) {
        D3DVIEWPORT9 viewport{0, 0, g_stereo.renderWidth, g_stereo.renderHeight,
                             0.0f, 1.0f};
        g_originalSetViewport(device, &viewport);
        g_stereo.eyeViewportActive = true;
    }
    // TrackMania's projection reflects X, so its right-eye camera translation
    // has the opposite sign from an ordinary positive-X projection.
    // A programmable vertex shader does not consume D3DTS_VIEW/PROJECTION.
    // Avoid six redundant transform state changes per mapped shader draw.
    if (applyFixedFunctionPose) SetFixedFunctionEyePose(device, rightEye ? -0.064f : 0.0f, rightEye);
}

void RestoreGameEye(IDirect3DDevice9* device, bool restoreFixedFunctionPose,
                    bool restoreGameTarget) {
    if (restoreFixedFunctionPose) {
        g_originalSetTransform(device, D3DTS_PROJECTION, &g_stereo.projection);
        if (g_stereo.haveView) g_originalSetTransform(device, D3DTS_VIEW, &g_stereo.view);
    }
    if (restoreGameTarget) RestoreGameTarget(device);
}

void PrepareDeferredShaderEyeState(IDirect3DDevice9* device,
                                   const ShaderEyeState& nextState) {
    if (g_stereo.deferredShaderRestorePending &&
        (!nextState.active || nextState.baseRegister !=
            g_stereo.deferredShaderRestoreBaseRegister)) {
        RestoreDeferredShaderEyeState(device);
    }
}

void DeferShaderEyeStateRestore(const ShaderEyeState& state) {
    if (!state.active) return;
    g_stereo.deferredShaderRestorePending = true;
    g_stereo.deferredShaderRestoreBaseRegister = state.baseRegister;
    g_stereo.deferredShaderRestoreMatrix = state.original;
    ++g_stereo.deferredShaderRestores;
}

bool IsPrimaryGameTarget() {
    // TrackMania's desktop-space menu/HUD pass targets the real backbuffer.
    // Restrict capture to it so equally sized post-process targets do not turn
    // into an opaque headset overlay.
    return g_stereo.activeColor && g_stereo.activeColor == g_stereo.leftColor;
}

bool IsDesktopSpaceAdditiveSprite(IDirect3DDevice9* device);

bool UsesUiAlphaBlend(IDirect3DDevice9* device) {
    DWORD enabled = FALSE;
    DWORD source = D3DBLEND_ONE;
    DWORD destination = D3DBLEND_ZERO;
    DWORD operation = D3DBLENDOP_ADD;
    return SUCCEEDED(device->GetRenderState(D3DRS_ALPHABLENDENABLE, &enabled)) && enabled &&
        SUCCEEDED(device->GetRenderState(D3DRS_SRCBLEND, &source)) &&
        SUCCEEDED(device->GetRenderState(D3DRS_DESTBLEND, &destination)) &&
        SUCCEEDED(device->GetRenderState(D3DRS_BLENDOP, &operation)) &&
        operation == D3DBLENDOP_ADD && destination == D3DBLEND_INVSRCALPHA &&
        (source == D3DBLEND_SRCALPHA || source == D3DBLEND_ONE);
}

bool CanCaptureUiDraw(IDirect3DDevice9* device) {
    if (!g_stereo.ready || g_stereo.perspective || !g_stereo.uiSurface || !IsPrimaryGameTarget()) return false;
    // Once a 3D pass has occurred, TrackMania performs an opaque desktop-space
    // full-screen copy. It is scene presentation, not UI. Only conventional
    // alpha-blended overlays are UI candidates after that point.
    if (g_stereo.perspectivePassSeen &&
        (!UsesUiAlphaBlend(device) || IsDesktopSpaceAdditiveSprite(device))) return false;
    if (g_stereo.trackedLeftColor && g_stereo.rightColor) return true;
    // Menu-only frames may not contain a perspective draw that allocates an
    // eye pair. Bootstrap one without replacing an already completed scene.
    return EnsureStereoEyeColor(device) && g_stereo.trackedLeftColor && g_stereo.rightColor;
}

template <typename Draw>
void CaptureUiDraw(IDirect3DDevice9* device, Draw&& draw) {
    D3DVIEWPORT9 viewport{};
    if (FAILED(device->GetViewport(&viewport))) return;

    DWORD separateAlpha = FALSE;
    DWORD sourceAlpha = D3DBLEND_ONE;
    DWORD destinationAlpha = D3DBLEND_ZERO;
    DWORD alphaOperation = D3DBLENDOP_ADD;
    DWORD colorWrite = D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN |
        D3DCOLORWRITEENABLE_BLUE | D3DCOLORWRITEENABLE_ALPHA;
    device->GetRenderState(D3DRS_SEPARATEALPHABLENDENABLE, &separateAlpha);
    device->GetRenderState(D3DRS_SRCBLENDALPHA, &sourceAlpha);
    device->GetRenderState(D3DRS_DESTBLENDALPHA, &destinationAlpha);
    device->GetRenderState(D3DRS_BLENDOPALPHA, &alphaOperation);
    device->GetRenderState(D3DRS_COLORWRITEENABLE, &colorWrite);

    g_originalSetDepthStencilSurface(device, nullptr);
    if (FAILED(g_originalSetRenderTarget(device, 0, g_stereo.uiSurface))) {
        g_originalSetRenderTarget(device, 0, g_stereo.activeColor);
        g_originalSetDepthStencilSurface(device, g_stereo.activeDepth);
        return;
    }
    if (!g_stereo.uiOverlayClearedThisFrame) {
        g_originalClear(device, 0, nullptr, D3DCLEAR_TARGET, 0x00000000u, 1.0f, 0);
        g_stereo.uiOverlayClearedThisFrame = true;
    }
    g_originalSetViewport(device, &viewport);
    device->SetRenderState(D3DRS_COLORWRITEENABLE, colorWrite | D3DCOLORWRITEENABLE_ALPHA);

    DWORD alphaBlend = FALSE;
    if (SUCCEEDED(device->GetRenderState(D3DRS_ALPHABLENDENABLE, &alphaBlend)) && alphaBlend) {
        // Accumulate coverage independently while preserving TrackMania's RGB
        // blend. This makes the capture texture premultiplied and composable.
        device->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE, TRUE);
        device->SetRenderState(D3DRS_SRCBLENDALPHA, D3DBLEND_ONE);
        device->SetRenderState(D3DRS_DESTBLENDALPHA, D3DBLEND_INVSRCALPHA);
        device->SetRenderState(D3DRS_BLENDOPALPHA, D3DBLENDOP_ADD);
    }
    if (SUCCEEDED(draw())) {
        ++g_stereo.uiDrawsThisFrame;
        ++g_stereo.capturedUiDraws;
    }

    device->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE, separateAlpha);
    device->SetRenderState(D3DRS_SRCBLENDALPHA, sourceAlpha);
    device->SetRenderState(D3DRS_DESTBLENDALPHA, destinationAlpha);
    device->SetRenderState(D3DRS_BLENDOPALPHA, alphaOperation);
    device->SetRenderState(D3DRS_COLORWRITEENABLE, colorWrite);
    g_originalSetDepthStencilSurface(device, nullptr);
    g_originalSetRenderTarget(device, 0, g_stereo.activeColor);
    g_originalSetDepthStencilSurface(device, g_stereo.activeDepth);
    g_originalSetViewport(device, &viewport);
}

struct CursorVertex {
    float x;
    float y;
    float z;
    float rhw;
    D3DCOLOR color;
};

void AppendCursorRectangle(std::vector<CursorVertex>& vertices, float left, float top,
                           float right, float bottom, D3DCOLOR color) {
    const CursorVertex topLeft{left, top, 0.0f, 1.0f, color};
    const CursorVertex topRight{right, top, 0.0f, 1.0f, color};
    const CursorVertex bottomLeft{left, bottom, 0.0f, 1.0f, color};
    const CursorVertex bottomRight{right, bottom, 0.0f, 1.0f, color};
    vertices.insert(vertices.end(), {topLeft, topRight, bottomLeft, bottomLeft, topRight, bottomRight});
}

void CaptureMouseCursor(IDirect3DDevice9* device, HWND window) {
    if (!device || !window || !g_stereo.ready || !g_stereo.uiSurface ||
        !g_stereo.primaryWidth || !g_stereo.primaryHeight) return;

    CURSORINFO cursor{sizeof(cursor)};
    if (!GetCursorInfo(&cursor) || (cursor.flags & CURSOR_SHOWING) == 0) return;
    if (CursorLeftByLaser(cursor.ptScreenPos)) return;
    g_laserCursor = {LONG_MIN, LONG_MIN};
    POINT point = cursor.ptScreenPos;
    if (!ScreenToClient(window, &point)) return;
    RECT client{};
    if (!GetClientRect(window, &client)) return;
    const LONG clientWidth = client.right - client.left;
    const LONG clientHeight = client.bottom - client.top;
    if (clientWidth <= 0 || clientHeight <= 0 || point.x < 0 || point.y < 0 ||
        point.x >= clientWidth || point.y >= clientHeight) return;

    const float x = (static_cast<float>(point.x) + 0.5f) *
        static_cast<float>(g_stereo.primaryWidth) / static_cast<float>(clientWidth) - 0.5f;
    const float y = (static_cast<float>(point.y) + 0.5f) *
        static_cast<float>(g_stereo.primaryHeight) / static_cast<float>(clientHeight) - 0.5f;
    const float scale = std::max(1.0f, std::min(
        static_cast<float>(g_stereo.primaryWidth) / 1024.0f,
        static_cast<float>(g_stereo.primaryHeight) / 768.0f));

    std::vector<CursorVertex> vertices;
    vertices.reserve(24);
    // Opaque black outline plus a smaller white cross remains visible over
    // both TrackMania's bright menus and dark translucent panels.
    AppendCursorRectangle(vertices, x - 11.0f * scale, y - 3.0f * scale,
        x + 12.0f * scale, y + 4.0f * scale, D3DCOLOR_ARGB(255, 0, 0, 0));
    AppendCursorRectangle(vertices, x - 3.0f * scale, y - 11.0f * scale,
        x + 4.0f * scale, y + 12.0f * scale, D3DCOLOR_ARGB(255, 0, 0, 0));
    AppendCursorRectangle(vertices, x - 9.0f * scale, y - 1.0f * scale,
        x + 10.0f * scale, y + 2.0f * scale, D3DCOLOR_ARGB(255, 255, 255, 255));
    AppendCursorRectangle(vertices, x - 1.0f * scale, y - 9.0f * scale,
        x + 2.0f * scale, y + 10.0f * scale, D3DCOLOR_ARGB(255, 255, 255, 255));

    IDirect3DStateBlock9* state = nullptr;
    if (FAILED(device->CreateStateBlock(D3DSBT_ALL, &state))) return;
    const bool beginTemporaryScene = !g_stereo.sceneActive;
    if (beginTemporaryScene && FAILED(g_originalBeginScene(device))) {
        state->Release();
        return;
    }

    g_originalSetDepthStencilSurface(device, nullptr);
    if (SUCCEEDED(g_originalSetRenderTarget(device, 0, g_stereo.uiSurface))) {
        if (!g_stereo.uiOverlayClearedThisFrame) {
            g_originalClear(device, 0, nullptr, D3DCLEAR_TARGET, 0x00000000u, 1.0f, 0);
            g_stereo.uiOverlayClearedThisFrame = true;
        }
        const D3DVIEWPORT9 viewport{0, 0, g_stereo.primaryWidth, g_stereo.primaryHeight, 0.0f, 1.0f};
        g_originalSetViewport(device, &viewport);
        g_originalSetVertexShader(device, nullptr);
        device->SetPixelShader(nullptr);
        device->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
        device->SetTexture(0, nullptr);
        device->SetRenderState(D3DRS_ZENABLE, FALSE);
        device->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
        device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
        device->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
        device->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
        device->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
        device->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
        device->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
        device->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE, TRUE);
        device->SetRenderState(D3DRS_SRCBLENDALPHA, D3DBLEND_ONE);
        device->SetRenderState(D3DRS_DESTBLENDALPHA, D3DBLEND_INVSRCALPHA);
        device->SetRenderState(D3DRS_BLENDOPALPHA, D3DBLENDOP_ADD);
        device->SetRenderState(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED |
            D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE | D3DCOLORWRITEENABLE_ALPHA);
        device->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
        device->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
        device->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
        device->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
        if (SUCCEEDED(g_originalDrawPrimitiveUP(device, D3DPT_TRIANGLELIST,
                static_cast<UINT>(vertices.size() / 3), vertices.data(), sizeof(CursorVertex)))) {
            ++g_stereo.uiDrawsThisFrame;
            ++g_stereo.capturedUiDraws;
        }
    }

    state->Apply();
    state->Release();
    g_originalSetDepthStencilSurface(device, nullptr);
    g_originalSetRenderTarget(device, 0, g_stereo.activeColor);
    g_originalSetDepthStencilSurface(device, g_stereo.activeDepth);
    if (g_stereo.haveGameViewport) g_originalSetViewport(device, &g_stereo.gameViewport);
    if (beginTemporaryScene) g_originalEndScene(device);
}

// The VrSettings binding (X on the left controller by default) toggles the
// panel. While it is open, B closes it when there is nothing (a slider, a
// popup, key capture) to back out of.
// Runs before ImGui::NewFrame, so the queries see the last frame's state.
void HandleSettingsOverlayControllerButtons(const tmoxr::ControllerState& controller) {
    const bool x = controller.connected &&
        controller.AnyPressed(tmoxr::GetControllerBindings().vrSettings);
    const bool b = controller.connected && controller.Pressed(tmoxr::kButtonB);
    const bool xPressed = x && !g_settingsOverlayControllerX;
    const bool bPressed = b && !g_settingsOverlayControllerB;
    g_settingsOverlayControllerX = x;
    g_settingsOverlayControllerB = b;
    if (xPressed && GameHasKeyboardFocus()) {
        SetSettingsOverlayOpen(!g_settingsOverlayOpen);
        return;
    }
    if (!g_settingsOverlayOpen || !bPressed) return;
    if (g_settingsOverlayCapturingKey) {
        g_settingsOverlayCapturingKey = false;
    } else if (!ImGui::IsAnyItemActive() &&
               !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)) {
        SetSettingsOverlayOpen(false);
    }
}

// Feeds the VR controllers to ImGui as a gamepad, after the Win32 backend's
// own (XInput) gamepad update: the left stick is the D-pad, A activates, B
// cancels, the grips are the slow/fast slider tweak buttons, and the triggers
// step through the tabs.
void FeedSettingsOverlayController(const tmoxr::ControllerState& controller) {
    ImGuiIO& io = ImGui::GetIO();
    io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    const bool connected = controller.connected;
    const auto button = [&](tmoxr::ControllerButton id) {
        return connected && controller.Pressed(id);
    };
    const auto stick = [&](int axis, float sign) {
        return connected ? sign * controller.leftStick[axis] : 0.0f;
    };
    const float deflection[4] = {stick(0, -1.0f), stick(0, 1.0f), stick(1, 1.0f), stick(1, -1.0f)};
    const ImGuiKey dpad[4] = {ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadDpadRight,
                              ImGuiKey_GamepadDpadUp, ImGuiKey_GamepadDpadDown};
    for (int direction = 0; direction < 4; ++direction) {
        bool& down = g_settingsOverlayStickDirection[direction];
        down = deflection[direction] >= (down ? 0.35f : 0.5f);
        io.AddKeyEvent(dpad[direction], down);
    }
    io.AddKeyEvent(ImGuiKey_GamepadFaceDown, button(tmoxr::kButtonA));
    io.AddKeyEvent(ImGuiKey_GamepadFaceRight, button(tmoxr::kButtonB));
    io.AddKeyEvent(ImGuiKey_GamepadL1, button(tmoxr::kLeftGrip));
    io.AddKeyEvent(ImGuiKey_GamepadR1, button(tmoxr::kRightGrip));

    const bool leftTrigger = button(tmoxr::kLeftTrigger);
    const bool rightTrigger = button(tmoxr::kRightTrigger);
    if (!ImGui::IsAnyItemActive()) {
        if (leftTrigger && !g_settingsOverlayControllerLeftTrigger) --g_settingsOverlayTabStep;
        if (rightTrigger && !g_settingsOverlayControllerRightTrigger) ++g_settingsOverlayTabStep;
    }
    g_settingsOverlayControllerLeftTrigger = leftTrigger;
    g_settingsOverlayControllerRightTrigger = rightTrigger;
}

void RenderSettingsOverlay(IDirect3DDevice9* device, HWND window) {
    if (!device || !window || !g_stereo.ready ||
        !g_stereo.uiSurface || !g_stereo.primaryWidth || !g_stereo.primaryHeight) return;
    if (!InitializeSettingsOverlay(device, window)) return;
    const tmoxr::ControllerState controller = tmoxr::GetControllerState();
    HandleSettingsOverlayControllerButtons(controller);
    const bool showHint = !g_settingsOverlayOpen &&
        GetTickCount64() < g_settingsOverlayHintUntil;
    if (!g_settingsOverlayOpen && !showHint) return;

    // TrackMania normally confines the pointer while driving. Release it every
    // frame while the panel is open because the game may reapply its clip.
    if (g_settingsOverlayOpen) ClipCursor(nullptr);
    ImGui_ImplDX9_NewFrame();
    ImGui_ImplWin32_NewFrame();
    if (g_settingsOverlayOpen) FeedSettingsOverlayController(controller);
    ImGui::NewFrame();
    if (g_settingsOverlayOpen) BuildSettingsOverlay();
    else BuildSettingsOverlayHint();
    ImGui::Render();
    ImDrawData* const drawData = ImGui::GetDrawData();
    if (!drawData || drawData->DisplaySize.x <= 0.0f || drawData->DisplaySize.y <= 0.0f) return;

    IDirect3DStateBlock9* state = nullptr;
    if (FAILED(device->CreateStateBlock(D3DSBT_ALL, &state))) return;
    const bool beginTemporaryScene = !g_stereo.sceneActive;
    if (beginTemporaryScene && FAILED(g_originalBeginScene(device))) {
        state->Release();
        return;
    }

    g_renderingSettingsOverlay = true;
    g_originalSetDepthStencilSurface(device, nullptr);
    if (SUCCEEDED(g_originalSetRenderTarget(device, 0, g_stereo.uiSurface))) {
        if (!g_stereo.uiOverlayClearedThisFrame) {
            g_originalClear(device, 0, nullptr, D3DCLEAR_TARGET, 0x00000000u, 1.0f, 0);
            g_stereo.uiOverlayClearedThisFrame = true;
        }
        ImGui_ImplDX9_RenderDrawData(drawData);
        ++g_stereo.uiDrawsThisFrame;
        ++g_stereo.capturedUiDraws;
    }

    // Draw the same panel over the completed desktop eye mirror. The headset
    // receives the transparent UI texture above, so this second draw cannot be
    // replayed into either stereo eye.
    if (g_stereo.activeColor &&
        SUCCEEDED(g_originalSetRenderTarget(device, 0, g_stereo.activeColor))) {
        ImGui_ImplDX9_RenderDrawData(drawData);
    }
    g_renderingSettingsOverlay = false;

    state->Apply();
    state->Release();
    g_originalSetDepthStencilSurface(device, nullptr);
    g_originalSetRenderTarget(device, 0, g_stereo.activeColor);
    g_originalSetDepthStencilSurface(device, g_stereo.activeDepth);
    if (g_stereo.haveGameViewport) g_originalSetViewport(device, &g_stereo.gameViewport);
    if (beginTemporaryScene) g_originalEndScene(device);
}

// TM Vibrant Shaders shades each eye as its own camera: this hands it the eye's view and projection
// (as SetTransform takes them) and its rectangle in the packed stereo target.
int __cdecl VibrantEyeProvider(int eye, float* view, float* projection, int* rect) {
    if (eye < 0 || eye > 1 || !view || !projection || !rect) return 0;
    if (!g_stereo.ready || !g_stereo.packedEyesActive || !g_stereo.haveView || !g_stereo.renderWidth ||
        !g_stereo.renderHeight) return 0;
    const bool rightEye = eye == 1;
    const Matrix4 projectionColumn = EyeProjection(rightEye);
    for (UINT row = 0; row < 4; ++row) {
        for (UINT column = 0; column < 4; ++column) projection[row * 4 + column] = projectionColumn[column * 4 + row];
    }
    const Matrix4 headColumn = HeadViewMatrix(rightEye ? -0.064f : 0.0f);
    D3DMATRIX headRow{};
    float* output = &headRow._11;
    for (UINT row = 0; row < 4; ++row) {
        for (UINT column = 0; column < 4; ++column) output[row * 4 + column] = headColumn[column * 4 + row];
    }
    const D3DMATRIX trackedView = MultiplyD3DMatrix(g_stereo.view, headRow);
    std::memcpy(view, &trackedView._11, sizeof(float) * 16);
    rect[0] = rightEye ? static_cast<int>(g_stereo.renderWidth) : 0;
    rect[1] = 0;
    rect[2] = static_cast<int>(g_stereo.renderWidth);
    rect[3] = static_cast<int>(g_stereo.renderHeight);
    return 1;
}

// Around TM Vibrant Shaders' shading of a stereo frame: its own render-target changes must not leave the
// game's logical target pointing at an eye target (the HUD would then be drawn into one eye instead of the
// UI layer), and the desktop mirror has to be taken from the shaded eye.
struct VibrantSceneSave {
    IDirect3DSurface9* color = nullptr;
    IDirect3DSurface9* depth = nullptr;
    bool valid = false;
} g_vibrantSceneSave;

void __cdecl VibrantSceneBegin(IDirect3DDevice9* device) {
    RestoreDeferredShaderEyeState(device); // the game's vertex shader constants back before TMVS draws
    if (EyeMsaaActive()) {
        // TMVS shades the bound eye target and reads it as a texture, which a
        // multisampled surface cannot be. Its effects normally switch the game to
        // an INTZ depth (which already turns eye MSAA off); if not, give up MSAA
        // for the session. This frame may look wrong; the next ones render plainly.
        ResolveAllEyeMsaa(device); // keep what was drawn so far
        g_eyeMsaaDisabledForVibrant = true;
        tmoxr::log::Warn("TM Vibrant Shaders is shading an MSAA eye image; eye MSAA is turned off for this session.");
    }
    g_vibrantSceneSave.color = g_stereo.activeColor;
    g_vibrantSceneSave.depth = g_stereo.activeDepth;
    g_vibrantSceneSave.valid = true;
    // TMVS's own passes (targets, transforms, draws) go straight to the device: they are not the game's
    // scene, so no stereo replay, target caching or mirror flushes belong to them.
    g_renderingSettingsOverlay = true;
}

void __cdecl VibrantSceneEnd(IDirect3DDevice9* device) {
    if (!g_vibrantSceneSave.valid) return;
    g_vibrantSceneSave.valid = false;
    g_renderingSettingsOverlay = false;
    g_stereo.activeColor = g_vibrantSceneSave.color;
    g_stereo.activeDepth = g_vibrantSceneSave.depth;
    g_stereo.trackedEyeTargetBound = false;
    g_originalSetDepthStencilSurface(device, nullptr);
    g_originalSetRenderTarget(device, 0, g_stereo.activeColor);
    g_originalSetDepthStencilSurface(device, g_stereo.activeDepth);
    if (g_stereo.haveGameViewport) g_originalSetViewport(device, &g_stereo.gameViewport);
    g_stereo.eyeViewportActive = false;
    g_stereo.desktopMirrorDirty = true; // the left eye is shaded now: mirror it to the desktop again
    FlushDesktopEyeMirror(device);
}

// TM Vibrant Shaders' F8 menu, drawn by TMVS itself (TMVS_DrawOverlay) into the headset interface
// layer and the desktop mirror, so the menu is visible in VR. TMVS asks us to set each target up.
struct VibrantOverlayContext {
    IDirect3DDevice9* device = nullptr;
    IDirect3DStateBlock9* state = nullptr;
    bool temporaryScene = false;
    bool failed = false;
};
using VibrantDrawOverlayFn = int(__cdecl*)(IDirect3DDevice9*, int(__cdecl*)(void*, int), void(__cdecl*)(void*, int), void*);

int __cdecl VibrantOverlayPrepare(void* user, int pass) {
    auto* ctx = static_cast<VibrantOverlayContext*>(user);
    IDirect3DDevice9* device = ctx->device;
    if (ctx->failed) return 0;
    // Pass 1 is the desktop window's own back buffer (the game's logical target can be an eye target here).
    IDirect3DSurface9* target = pass == 0 ? g_stereo.uiSurface : g_stereo.leftColor;
    if (!target) return 0;
    if (!ctx->state) {
        if (FAILED(device->CreateStateBlock(D3DSBT_ALL, &ctx->state))) { ctx->failed = true; return 0; }
        ctx->temporaryScene = !g_stereo.sceneActive;
        if (ctx->temporaryScene && FAILED(g_originalBeginScene(device))) {
            ctx->temporaryScene = false;
            ctx->failed = true;
            return 0;
        }
        g_renderingSettingsOverlay = true;
    }
    g_originalSetDepthStencilSurface(device, nullptr);
    if (FAILED(g_originalSetRenderTarget(device, 0, target))) return 0;
    if (pass == 0 && !g_stereo.uiOverlayClearedThisFrame) {
        g_originalClear(device, 0, nullptr, D3DCLEAR_TARGET, 0x00000000u, 1.0f, 0);
        g_stereo.uiOverlayClearedThisFrame = true;
    }
    D3DSURFACE_DESC targetDesc{};
    if (SUCCEEDED(target->GetDesc(&targetDesc))) {
        const D3DVIEWPORT9 viewport{0, 0, targetDesc.Width, targetDesc.Height, 0.0f, 1.0f};
        g_originalSetViewport(device, &viewport);
    }
    return 1;
}

void __cdecl VibrantOverlayFinish(void* user, int pass) {
    if (pass == 0) {
        ++g_stereo.uiDrawsThisFrame;
        ++g_stereo.capturedUiDraws;
    }
}

void RenderVibrantShadersOverlay(IDirect3DDevice9* device) {
    static VibrantDrawOverlayFn drawOverlay = nullptr;
    static bool looked = false;
    if (!looked) {
        looked = true;
        if (HMODULE module = GetModuleHandleW(L"TMVibrantShaders.dll")) {
            drawOverlay = reinterpret_cast<VibrantDrawOverlayFn>(GetProcAddress(module, "TMVS_DrawOverlay"));
        }
        tmoxr::log::Info(drawOverlay ? "TM Vibrant Shaders menu will be drawn into the headset UI layer."
                                     : "TM Vibrant Shaders menu export not found; its menu stays on the desktop window only.");
    }
    if (!drawOverlay || !device || !g_stereo.ready || !g_stereo.uiSurface ||
        !g_stereo.primaryWidth || !g_stereo.primaryHeight || g_settingsOverlayOpen || !g_vibrantAttached) return;
    // Only once TMVS has been handed the device (otherwise it has no menu to draw).
    VibrantOverlayContext ctx;
    ctx.device = device;
    drawOverlay(device, VibrantOverlayPrepare, VibrantOverlayFinish, &ctx);
    if (ctx.state) {
        g_renderingSettingsOverlay = false;
        ctx.state->Apply();
        ctx.state->Release();
        g_originalSetDepthStencilSurface(device, nullptr);
        g_originalSetRenderTarget(device, 0, g_stereo.activeColor);
        g_originalSetDepthStencilSurface(device, g_stereo.activeDepth);
        if (g_stereo.haveGameViewport) g_originalSetViewport(device, &g_stereo.gameViewport);
        if (ctx.temporaryScene) g_originalEndScene(device);
    }
}

bool IsDesktopSpaceAdditiveSprite(IDirect3DDevice9* device) {
    if (g_stereo.vertexShader) return false;
    bool pretransformed = false;
    DWORD fvf = 0;
    if (SUCCEEDED(device->GetFVF(&fvf))) {
        pretransformed = (fvf & D3DFVF_POSITION_MASK) == D3DFVF_XYZRHW;
    }
    if (!pretransformed) {
        IDirect3DVertexDeclaration9* declaration = nullptr;
        if (SUCCEEDED(device->GetVertexDeclaration(&declaration)) && declaration) {
            UINT elementCount = 0;
            if (SUCCEEDED(declaration->GetDeclaration(nullptr, &elementCount)) && elementCount) {
                std::vector<D3DVERTEXELEMENT9> elements(elementCount);
                if (SUCCEEDED(declaration->GetDeclaration(elements.data(), &elementCount))) {
                    for (const auto& element : elements) {
                        if (element.Stream == 0xff) break;
                        if (element.Usage == D3DDECLUSAGE_POSITIONT) {
                            pretransformed = true;
                            break;
                        }
                    }
                }
            }
            declaration->Release();
        }
    }
    if (!pretransformed) return false;
    DWORD alphaBlend = FALSE;
    DWORD sourceBlend = D3DBLEND_ONE;
    DWORD destinationBlend = D3DBLEND_ZERO;
    DWORD blendOperation = D3DBLENDOP_ADD;
    if (FAILED(device->GetRenderState(D3DRS_ALPHABLENDENABLE, &alphaBlend)) || !alphaBlend ||
        FAILED(device->GetRenderState(D3DRS_SRCBLEND, &sourceBlend)) ||
        FAILED(device->GetRenderState(D3DRS_DESTBLEND, &destinationBlend)) ||
        FAILED(device->GetRenderState(D3DRS_BLENDOP, &blendOperation))) return false;
    return blendOperation == D3DBLENDOP_ADD && destinationBlend == D3DBLEND_ONE &&
        (sourceBlend == D3DBLEND_ONE || sourceBlend == D3DBLEND_SRCALPHA);
}

void AnalyzeVertexShader(IDirect3DVertexShader9* shader) {
    if (!shader || std::find(g_stereo.analyzedShaders.begin(), g_stereo.analyzedShaders.end(), shader) != g_stereo.analyzedShaders.end()) return;
    // TrackMania uses many material variants for the same scene. Every distinct
    // vertex shader must be inspected or those materials remain head-locked.
    if (g_stereo.analyzedShaders.size() >= 256) {
        static bool capacityWarningWritten = false;
        if (!capacityWarningWritten) {
            capacityWarningWritten = true;
            tmoxr::log::Warn("Vertex-shader camera analysis reached its 256-shader safety limit.");
        }
        return;
    }
    // TrackMania destroys and recreates material shaders between tracks. Keep
    // analyzed shader objects alive (bounded by the safety limit above), or a
    // new shader may reuse an old pointer and receive the old shader's mapping.
    shader->AddRef();
    g_stereo.analyzedShaders.push_back(shader);

    UINT byteCount = 0;
    if (FAILED(shader->GetFunction(nullptr, &byteCount)) || byteCount == 0) return;
    std::vector<DWORD> bytecode((byteCount + sizeof(DWORD) - 1) / sizeof(DWORD));
    if (FAILED(shader->GetFunction(bytecode.data(), &byteCount))) return;

    HMODULE d3dx = GetModuleHandleW(L"d3dx9_30.dll");
    if (!d3dx) d3dx = LoadLibraryW(L"d3dx9_30.dll");
    const auto disassemble = d3dx ? reinterpret_cast<D3DXDisassembleShaderFn>(GetProcAddress(d3dx, "D3DXDisassembleShader")) : nullptr;
    if (!disassemble) {
        tmoxr::log::Warn("D3DXDisassembleShader is unavailable; shader camera registers cannot be inspected.");
        return;
    }

    ID3DXBuffer* output = nullptr;
    if (FAILED(disassemble(bytecode.data(), FALSE, nullptr, &output)) || !output) return;
    const std::string disassembly(static_cast<const char*>(output->GetBufferPointer()), output->GetBufferSize());
    output->Release();

    bool positionMapped = false;
    const auto positionInstruction = disassembly.find("dp4 oPos.x");
    if (positionInstruction != std::string::npos) {
        const auto constant = disassembly.find(", c", positionInstruction);
        if (constant != std::string::npos) {
            const UINT baseRegister = static_cast<UINT>(std::strtoul(disassembly.c_str() + constant + 3, nullptr, 10));
            g_stereo.shaderPositionInfo.push_back({shader, baseRegister});
            positionMapped = true;
        }
    }

    std::istringstream lines(disassembly);
    std::string line;
    std::string matrixInstructions;
    std::string positionInstructions;
    uint32_t positionWriteCount = 0;
    bool standardPositionWrites = true;
    while (std::getline(lines, line)) {
        const auto firstCharacter = line.find_first_not_of(" \t");
        const bool comment = firstCharacter != std::string::npos && line.compare(firstCharacter, 2, "//") == 0;
        if (!comment && line.find("oPos") != std::string::npos) {
            ++positionWriteCount;
            if (line.find("dp4 oPos.") == std::string::npos) standardPositionWrites = false;
            if (positionInstructions.size() < 900) {
                if (!positionInstructions.empty()) positionInstructions += " | ";
                positionInstructions += line;
            }
        }
        if (line.find("m4x") != std::string::npos || line.find("dp4") != std::string::npos) {
            if (matrixInstructions.size() < 900) {
                if (!matrixInstructions.empty()) matrixInstructions += " | ";
                matrixInstructions += line;
            }
        }
        if (matrixInstructions.size() >= 900 && positionInstructions.size() >= 900) break;
    }
    if (g_cameraSettings.verboseDiagnostics.load(std::memory_order_relaxed) &&
        g_stereo.analyzedShaders.size() <= 32) {
        tmoxr::log::Info("Perspective scene vertex shader matrix instructions: " +
            (matrixInstructions.empty() ? std::string("none") : matrixInstructions));
    }
    if (g_cameraSettings.verboseDiagnostics.load(std::memory_order_relaxed) &&
        !positionMapped && g_stereo.analyzedShaders.size() <= 64) {
        tmoxr::log::Info("Unmapped perspective vertex shader position instructions: " +
            (positionInstructions.empty() ? std::string("none found") : positionInstructions));
    }
    if (g_cameraSettings.verboseDiagnostics.load(std::memory_order_relaxed) &&
        positionMapped && (positionWriteCount != 4 || !standardPositionWrites)) {
        tmoxr::log::Info("Nonstandard mapped vertex shader position instructions (possible billboard path): " +
            (positionInstructions.empty() ? std::string("none found") : positionInstructions));
    }
}

HRESULT STDMETHODCALLTYPE PresentHook(IDirect3DDevice9* device, const RECT* source, const RECT* destination,
                                      HWND window, const RGNDATA* dirtyRegion) {
    FlushDesktopEyeMirror(device);
    D3DDEVICE_CREATION_PARAMETERS creation{};
    HWND cursorWindow = window;
    if (!cursorWindow && SUCCEEDED(device->GetCreationParameters(&creation))) cursorWindow = creation.hFocusWindow;
    DriveMouseWithLaser(cursorWindow);
    RenderSettingsOverlay(device, cursorWindow);
    RenderVibrantShadersOverlay(device);
    if (!g_settingsOverlayOpen) CaptureMouseCursor(device, cursorWindow);
    ResolveAllEyeMsaa(device);
    tmoxr::VrBridge::Instance().SetLeftEyeSurface(
        g_stereo.trackedLeftColor, g_stereo.trackedLeftSharedHandle, 0);
    tmoxr::VrBridge::Instance().SetRightEyeSurface(
        g_stereo.rightColor, g_stereo.rightSharedHandle,
        g_stereo.packedEyesActive ? g_stereo.renderWidth : 0);
    tmoxr::VrBridge::Instance().SetUiSurface(g_stereo.uiDrawsThisFrame ? g_stereo.uiSurface : nullptr,
        g_stereo.uiDrawsThisFrame ? g_stereo.uiSharedHandle : nullptr);
    tmoxr::VrBridge::Instance().OnBeforePresent(device);
    ++g_stereo.presentedFrames;
    g_stereo.replayedDrawsMax = std::max(
        g_stereo.replayedDrawsMax, g_stereo.replayedDrawsThisFrame);
    g_stereo.stereoReplayCpuMaxMilliseconds = std::max(
        g_stereo.stereoReplayCpuMaxMilliseconds,
        g_stereo.stereoReplayCpuThisFrame);
    if (g_stereo.presentedFrames % 180 == 0) {
        const bool verboseDiagnostics =
            g_cameraSettings.verboseDiagnostics.load(std::memory_order_relaxed);
        if (verboseDiagnostics &&
            g_cameraSettings.frustumCullingFix.load(std::memory_order_relaxed) &&
            g_executableLayout) {
        std::ostringstream clippingCallSites;
        for (size_t i = 0; i < g_stereo.clippingPlaneBuildsByCallSite.size(); ++i) {
            if (i) clippingCallSites << '/';
            clippingCallSites << std::hex
                              << g_executableLayout->clippingPlaneCallSiteReturnRvas[i]
                              << std::dec << ':'
                              << g_stereo.clippingPlaneBuildsByCallSite[i];
        }
        tmoxr::log::Info("Clipping-plane hook diagnostic: builds=" +
            std::to_string(g_stereo.clippingPlaneBuilds) + ", HMD-aligned=" +
            std::to_string(g_stereo.hmdAlignedClippingFrustums) +
            ", unmodified=" +
            std::to_string(g_stereo.clippingPlaneBuilds -
                           g_stereo.hmdAlignedClippingFrustums) +
            "; call sites=" + clippingCallSites.str() +
            ", unknown=" +
            std::to_string(g_stereo.clippingPlaneBuildsUnknownCallSite) +
            "; RenderTree vanilla-rejects-tested/HMD-rescued/HMD-rejected=" +
            std::to_string(g_stereo.renderTreeCalls) + "/" +
            std::to_string(g_stereo.renderTreeFrustumBypassed) + "/" +
            std::to_string(g_stereo.renderTreeHmdRejected) + ".");
        }
        UINT likelyRegister = 0;
        uint32_t likelyCount = 0;
        for (UINT registerIndex = 0; registerIndex < g_stereo.perspectiveMatrixCandidates.size(); ++registerIndex) {
            if (g_stereo.perspectiveMatrixCandidates[registerIndex] > likelyCount) {
                likelyCount = g_stereo.perspectiveMatrixCandidates[registerIndex];
                likelyRegister = registerIndex;
            }
        }
        if (verboseDiagnostics) {
            tmoxr::log::Info("Native stereo replay diagnostic: perspective candidates=" + std::to_string(g_stereo.perspectiveDrawCandidates) +
                ", vertex-shader candidates=" + std::to_string(g_stereo.shaderPerspectiveCandidates) +
                ", projection-constant matches=" + std::to_string(g_stereo.shaderProjectionConstantMatches) +
                " (last c" + std::to_string(g_stereo.lastProjectionConstantRegister) + ")" +
                ", likely shader projection=c" + std::to_string(likelyRegister) + " (uploads=" + std::to_string(likelyCount) +
                ", transposed=" + std::to_string(g_stereo.perspectiveMatrixTransposed[likelyRegister]) + ")" +
                ", replayed=" + std::to_string(g_stereo.replayedDraws) +
                ", camera-transformed=" + std::to_string(g_stereo.transformedDraws) +
                ", unmapped-shader=" + std::to_string(g_stereo.untransformedShaderDraws) +
                ", fixed-function=" + std::to_string(g_stereo.fixedFunctionDraws) +
                ", suppressed desktop-space lights=" + std::to_string(g_stereo.suppressedDesktopSpaceLightDraws) +
                ", skipped desktop draws/mirrored passes=" + std::to_string(g_stereo.skippedDesktopDraws) + "/" +
                std::to_string(g_stereo.mirroredDesktopPasses) +
                ", captured UI draws=" + std::to_string(g_stereo.capturedUiDraws) +
                ", deferred target restores=" + std::to_string(g_stereo.deferredGameTargetRestores) +
                ", direct eye switches/game restores=" +
                std::to_string(g_stereo.directEyeTargetSwitches) + "/" +
                std::to_string(g_stereo.actualGameTargetRestores) +
                ", deferred viewport restores=" +
                std::to_string(g_stereo.deferredGameViewportRestores) +
                ", shader restores deferred/upload-avoided/forced=" +
                std::to_string(g_stereo.deferredShaderRestores) + "/" +
                std::to_string(g_stereo.shaderRestoresAvoidedByGameUpload) + "/" +
                std::to_string(g_stereo.actualDeferredShaderRestores) +
                ", shaders analyzed/mapped=" + std::to_string(g_stereo.analyzedShaders.size()) + "/" +
                std::to_string(g_stereo.shaderPositionInfo.size()) + ".");
        }
        if (verboseDiagnostics && g_stereo.haveHeadPose) {
            tmoxr::log::Info("Tracked camera pose sample " + std::to_string(g_stereo.headPose.sample) +
                ": position=(" + std::to_string(g_stereo.headPose.position[0]) + "," +
                std::to_string(g_stereo.headPose.position[1]) + "," + std::to_string(g_stereo.headPose.position[2]) +
                "), orientation=(" + std::to_string(g_stereo.headPose.orientation[0]) + "," +
                std::to_string(g_stereo.headPose.orientation[1]) + "," + std::to_string(g_stereo.headPose.orientation[2]) +
                "," + std::to_string(g_stereo.headPose.orientation[3]) + ").");
        }
        constexpr double diagnosticFrames = 180.0;
        if (verboseDiagnostics) {
            tmoxr::log::Info("Stereo workload: replay draws/frame=" +
                std::to_string(static_cast<double>(g_stereo.replayedDraws) / diagnosticFrames) +
                " (max=" + std::to_string(g_stereo.replayedDrawsMax) + ")" +
                ", primitives/frame=" +
                std::to_string(static_cast<double>(g_stereo.replayedPrimitives) / diagnosticFrames) +
                ", replay CPU=" +
                std::to_string(g_stereo.stereoReplayCpuMilliseconds / diagnosticFrames) +
                " ms/frame (max=" + std::to_string(g_stereo.stereoReplayCpuMaxMilliseconds) +
                "), desktop Present=" +
                std::to_string(g_stereo.desktopPresentSamples ? g_stereo.desktopPresentMilliseconds /
                    static_cast<double>(g_stereo.desktopPresentSamples) : 0.0) + " ms.");
        }
        g_stereo.perspectiveDrawCandidates = 0;
        g_stereo.shaderPerspectiveCandidates = 0;
        g_stereo.shaderProjectionConstantMatches = 0;
        g_stereo.perspectiveMatrixCandidates.fill(0);
        g_stereo.perspectiveMatrixTransposed.fill(false);
        g_stereo.replayedDraws = 0;
        g_stereo.replayedPrimitives = 0;
        g_stereo.stereoReplayCpuMilliseconds = 0.0;
        g_stereo.replayedDrawsMax = 0;
        g_stereo.stereoReplayCpuMaxMilliseconds = 0.0;
        g_stereo.desktopPresentMilliseconds = 0.0;
        g_stereo.desktopPresentSamples = 0;
        g_stereo.transformedDraws = 0;
        g_stereo.untransformedShaderDraws = 0;
        g_stereo.fixedFunctionDraws = 0;
        g_stereo.suppressedDesktopSpaceLightDraws = 0;
        g_stereo.skippedDesktopDraws = 0;
        g_stereo.mirroredDesktopPasses = 0;
        g_stereo.capturedUiDraws = 0;
        g_stereo.deferredGameTargetRestores = 0;
        g_stereo.directEyeTargetSwitches = 0;
        g_stereo.actualGameTargetRestores = 0;
        g_stereo.deferredGameViewportRestores = 0;
        g_stereo.deferredShaderRestores = 0;
        g_stereo.shaderRestoresAvoidedByGameUpload = 0;
        g_stereo.actualDeferredShaderRestores = 0;
    }
    g_stereo.replayedDrawsThisFrame = 0;
    g_stereo.stereoReplayCpuThisFrame = 0.0;
    g_drawProbeLastFrameCount = g_drawProbeIndex;
    if (static_cast<int>(g_drawProbeIndex) <= g_drawProbeHide.load(std::memory_order_relaxed)) {
        g_drawProbeHiddenSignatureValid = false;
    }
    g_drawProbeIndex = 0;
    g_drawProbeLastFarLocked.swap(g_drawProbeFarLocked);
    g_drawProbeFarLocked.clear();
    if (g_drawProbeLoggingFrame) {
        g_drawProbeLoggingFrame = false;
        tmoxr::log::Info("Draw probe: end of logged frame.");
    }
    if (g_drawProbeLogRequested.exchange(false, std::memory_order_relaxed)) {
        g_drawProbeLoggingFrame = true;
        tmoxr::log::Info("Draw probe: logging the 3D draws of the next frame (hidden draw #" +
                         std::to_string(g_drawProbeHide.load(std::memory_order_relaxed)) + ").");
    }
    const auto desktopPresentStart = std::chrono::steady_clock::now();
    const HRESULT result = g_originalPresent(device, source, destination, window, dirtyRegion);
    g_stereo.desktopPresentMilliseconds += std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - desktopPresentStart).count();
    ++g_stereo.desktopPresentSamples;
    // The next clear starts a new frame. Keep the completed right-eye 3D scene
    // intact when TrackMania subsequently clears its left-eye UI pass.
    g_stereo.perspectivePassSeen = false;
    g_stereo.uiDrawsThisFrame = 0;
    g_stereo.uiOverlayClearedThisFrame = false;
    // A changed Graphics.MSAA takes effect between frames: drop the private eye
    // targets (as for a headset resolution change) so they are reallocated.
    const int wantedMsaa = g_cameraSettings.eyeMsaaSamples.load(std::memory_order_relaxed);
    if (g_stereo.ready && wantedMsaa != g_stereo.eyeMsaaSamples) {
        tmoxr::log::Info("Eye MSAA changed to " +
            (wantedMsaa > 1 ? std::to_string(wantedMsaa) + "x" : std::string("off")) +
            "; reallocating the private eye targets.");
        ReleasePrivateEyeTargets();
        g_stereo.eyeMsaaSamples = wantedMsaa;
    }
    return result;
}

HRESULT STDMETHODCALLTYPE BeginSceneHook(IDirect3DDevice9* device) {
    ReloadCameraSettingsIfChanged();
    if (g_cameraSettings.frustumCullingFix.load(std::memory_order_relaxed)) {
        InstallCullingFrustumHook();
    }
    else {
        RemoveCullingFrustumHook();
    }
    UpdateControllerRaceState();
    UpdateUiPointerRegion();
    tmoxr::VrBridge::Instance().OnBeginScene();
    UpdateSelectedCameraFromKeyboard();
    g_stereo.haveHeadPose = tmoxr::VrBridge::Instance().GetHeadPose(g_stereo.headPose);
    tmoxr::RenderConfiguration renderConfiguration{};
    if (tmoxr::VrBridge::Instance().GetRenderConfiguration(renderConfiguration)) {
        UpdateStereoRenderConfiguration(renderConfiguration);
    }
    // The headset pose and per-eye OpenXR projections are stable for this
    // scene. Rebuild their clip-space adjustments once per eye on demand,
    // instead of repeating the inversions and horizon-lock math for every draw.
    g_stereo.eyeClipAdjustmentValid.fill(false);
    g_stereo.farClipAdjustmentValid.fill(false);
    UpdateRenderTreeCullingCache();
    const HRESULT result = g_originalBeginScene(device);
    g_stereo.sceneActive = SUCCEEDED(result);
    return result;
}

HRESULT STDMETHODCALLTYPE EndSceneHook(IDirect3DDevice9* device) {
    const HRESULT result = g_originalEndScene(device);
    g_stereo.sceneActive = false;
    if (SUCCEEDED(result)) FlushDesktopEyeMirror(device);
    return result;
}

HRESULT STDMETHODCALLTYPE ResetHook(IDirect3DDevice9* device, D3DPRESENT_PARAMETERS* parameters) {
    const HWND resetWindow = parameters && parameters->hDeviceWindow
        ? parameters->hDeviceWindow : g_lockedGameWindow;
    const WindowFitResult windowFit = parameters
        ? EvaluateWindowFit(resetWindow, *parameters) : WindowFitResult{};
    if (parameters && (parameters->Windowed == FALSE ||
                       parameters->MultiSampleType != D3DMULTISAMPLE_NONE || windowFit.tooLarge)) {
        const ResetFn originalReset = g_originalReset;
        DisableVrForIncompatibleGraphics(
            resetWindow, parameters->Windowed == FALSE,
            parameters->MultiSampleType, parameters->MultiSampleQuality, windowFit);
        tmoxr::VrBridge::Instance().OnBeforeReset();
        ShutdownSettingsOverlay();
        ReleaseStereoResources();
        tmoxr::VrBridge::Instance().Shutdown();
        UnlockGameWindowSize();
        RemoveDeviceHooks(device);
        return originalReset(device, parameters);
    }
    tmoxr::log::Info("IDirect3DDevice9::Reset intercepted; releasing OpenXR swapchains before reset.");
    tmoxr::VrBridge::Instance().OnBeforeReset();
    if (g_settingsOverlayInitialized) ImGui_ImplDX9_InvalidateDeviceObjects();
    ReleaseStereoResources();
    const HRESULT result = g_originalReset(device, parameters);
    if (SUCCEEDED(result)) {
        CreateStereoResources(device);
        if (g_settingsOverlayInitialized) ImGui_ImplDX9_CreateDeviceObjects();
        tmoxr::VrBridge::Instance().OnDeviceCreated(device, *parameters);
    }
    return result;
}

HRESULT STDMETHODCALLTYPE SetTransformHook(IDirect3DDevice9* device, D3DTRANSFORMSTATETYPE state, const D3DMATRIX* matrix) {
    if (g_renderingSettingsOverlay) return g_originalSetTransform(device, state, matrix);
    if (g_cameraSettings.verboseDiagnostics.load(std::memory_order_relaxed) && matrix &&
        (state == D3DTS_VIEW || state == D3DTS_PROJECTION)) {
        tmoxr::VrBridge::Instance().OnTransform(state, *matrix);
    }
    if (state == D3DTS_PROJECTION && matrix) {
        g_stereo.eyeClipAdjustmentValid.fill(false);
        g_stereo.farClipAdjustmentValid.fill(false);
        const bool nextPerspective = std::abs(matrix->_34) > 0.5f;
        if (g_stereo.perspective && !nextPerspective) FlushDesktopEyeMirror(device);
        g_stereo.projection = *matrix;
        g_stereo.perspective = nextPerspective;
        if (g_stereo.perspective) {
            g_stereo.perspectivePassSeen = true;
            tmoxr::VrBridge::Instance().OnGameProjection(*matrix);
        }
    }
    if (state == D3DTS_VIEW && matrix) {
        g_stereo.view = *matrix;
        g_stereo.haveView = true;
    }
    return g_originalSetTransform(device, state, matrix);
}

HRESULT STDMETHODCALLTYPE SetViewportHook(IDirect3DDevice9* device, const D3DVIEWPORT9* viewport) {
    if (g_renderingSettingsOverlay) return g_originalSetViewport(device, viewport);
    g_stereo.eyeViewportActive = false;
    if (viewport) {
        g_stereo.gameViewport = *viewport;
        g_stereo.haveGameViewport = true;
    }
    return g_originalSetViewport(device, viewport);
}

HRESULT STDMETHODCALLTYPE SetRenderTargetHook(IDirect3DDevice9* device, DWORD index, IDirect3DSurface9* surface) {
    if (g_renderingSettingsOverlay) return g_originalSetRenderTarget(device, index, surface);
    if (index == 0) RestoreGameTarget(device);
    if (index == 0 && surface != g_stereo.activeColor) FlushDesktopEyeMirror(device);
    if (g_cameraSettings.verboseDiagnostics.load(std::memory_order_relaxed) && index == 0 && surface) {
        tmoxr::VrBridge::Instance().OnRenderTarget(surface);
    }
    if (index == 0) g_stereo.activeColor = surface;
    return g_originalSetRenderTarget(device, index, surface);
}

HRESULT STDMETHODCALLTYPE SetDepthStencilSurfaceHook(IDirect3DDevice9* device, IDirect3DSurface9* surface) {
    if (g_renderingSettingsOverlay) return g_originalSetDepthStencilSurface(device, surface);
    RestoreGameTarget(device);
    g_stereo.activeDepth = surface;
    return g_originalSetDepthStencilSurface(device, surface);
}

HRESULT STDMETHODCALLTYPE SetVertexShaderHook(IDirect3DDevice9* device, IDirect3DVertexShader9* shader) {
    if (g_renderingSettingsOverlay) return g_originalSetVertexShader(device, shader);
    g_stereo.customVertexShaderBound = shader != nullptr;
    g_stereo.vertexShader = shader;
    return g_originalSetVertexShader(device, shader);
}

HRESULT STDMETHODCALLTYPE SetVertexShaderConstantFHook(IDirect3DDevice9* device, UINT startRegister, const float* data, UINT vectorCount) {
    if (g_renderingSettingsOverlay) {
        return g_originalSetVertexShaderConstantF(device, startRegister, data, vectorCount);
    }
    if (g_stereo.deferredShaderRestorePending && data) {
        const uint64_t uploadStart = startRegister;
        const uint64_t uploadEnd = uploadStart + vectorCount;
        const uint64_t pendingStart = g_stereo.deferredShaderRestoreBaseRegister;
        const uint64_t pendingEnd = pendingStart + 4;
        if (uploadStart <= pendingStart && uploadEnd >= pendingEnd) {
            // The game's new matrix completely replaces the right-eye value,
            // so restoring the previous matrix first would be redundant.
            g_stereo.deferredShaderRestorePending = false;
            ++g_stereo.shaderRestoresAvoidedByGameUpload;
        } else if (uploadStart < pendingEnd && uploadEnd > pendingStart) {
            // Preserve untouched rows when the game performs a partial update.
            RestoreDeferredShaderEyeState(device);
        }
    }
    if (data && startRegister < g_stereo.validVertexShaderConstants.size()) {
        const UINT cachedVectors = std::min<UINT>(vectorCount,
            static_cast<UINT>(g_stereo.validVertexShaderConstants.size()) - startRegister);
        std::memcpy(g_stereo.vertexShaderConstants.data() + startRegister * 4,
            data, static_cast<size_t>(cachedVectors) * 4 * sizeof(float));
        for (UINT vector = 0; vector < cachedVectors; ++vector) {
            g_stereo.validVertexShaderConstants[startRegister + vector] = true;
        }
    }
    // Matrix-candidate scanning exists only to populate verbose diagnostics.
    // Shader constants still need to be cached above for stereo replay, but
    // walking every possible 4x4 window is unnecessary in normal operation.
    if (g_cameraSettings.verboseDiagnostics.load(std::memory_order_relaxed) &&
        g_stereo.presentedFrames < 180 &&
        g_stereo.perspective && g_stereo.customVertexShaderBound && data && vectorCount >= 4) {
        const auto* expected = &g_stereo.projection._11;
        for (UINT vector = 0; vector + 4 <= vectorCount; ++vector) {
            bool match = true;
            for (UINT value = 0; value < 16; ++value) {
                if (std::abs(data[vector * 4 + value] - expected[value]) > 0.0001f) { match = false; break; }
            }
            if (match) {
                ++g_stereo.shaderProjectionConstantMatches;
                g_stereo.lastProjectionConstantRegister = startRegister + vector;
            }
            const float* matrix = data + vector * 4;
            const bool normalPerspective = std::abs(matrix[11]) > 0.75f && std::abs(matrix[15]) < 0.01f &&
                std::abs(matrix[0]) > 0.1f && std::abs(matrix[5]) > 0.1f;
            const bool transposedPerspective = std::abs(matrix[14]) > 0.75f && std::abs(matrix[15]) < 0.01f &&
                std::abs(matrix[0]) > 0.1f && std::abs(matrix[5]) > 0.1f;
            const UINT registerIndex = startRegister + vector;
            if (registerIndex < g_stereo.perspectiveMatrixCandidates.size() && (normalPerspective || transposedPerspective)) {
                ++g_stereo.perspectiveMatrixCandidates[registerIndex];
                g_stereo.perspectiveMatrixTransposed[registerIndex] = transposedPerspective;
            }
        }
    }
    return g_originalSetVertexShaderConstantF(device, startRegister, data, vectorCount);
}

HRESULT STDMETHODCALLTYPE DrawPrimitiveHook(IDirect3DDevice9* device, D3DPRIMITIVETYPE type, UINT startVertex, UINT primitiveCount) {
    if (g_renderingSettingsOverlay) {
        return g_originalDrawPrimitive(device, type, startVertex, primitiveCount);
    }
    if (g_cameraSettings.verboseDiagnostics.load(std::memory_order_relaxed)) {
        tmoxr::VrBridge::Instance().OnDraw(false);
    }
    if (g_stereo.perspective) {
        ++g_stereo.perspectiveDrawCandidates;
        if (g_stereo.customVertexShaderBound) ++g_stereo.shaderPerspectiveCandidates;
    }
    if (!CanReplayStereoDraw(device)) {
        FlushDesktopEyeMirror(device);
        const HRESULT game = g_originalDrawPrimitive(device, type, startVertex, primitiveCount);
        if (SUCCEEDED(game) && CanCaptureUiDraw(device)) {
            CaptureUiDraw(device, [&] { return g_originalDrawPrimitive(device, type, startVertex, primitiveCount); });
        }
        return game;
    }
    const auto replayStart = std::chrono::steady_clock::now();
    AnalyzeVertexShader(g_stereo.vertexShader);
    const ShaderEyeState shaderEye = CaptureShaderEyeState(device);
    PrepareDeferredShaderEyeState(device, shaderEye);
    if (ShouldSkipSceneDraw(device, shaderEye.active, shaderEye.original, primitiveCount, 0)) {
        return D3D_OK;
    }
    const D3DVIEWPORT9 gameViewport = g_stereo.gameViewport;
    const bool haveGameViewport = g_stereo.haveGameViewport;
    const bool setEyeViewport = !haveGameViewport || gameViewport.X != 0 || gameViewport.Y != 0 ||
        gameViewport.Width != g_stereo.renderWidth || gameViewport.Height != g_stereo.renderHeight ||
        gameViewport.MinZ != 0.0f || gameViewport.MaxZ != 1.0f;
    ++g_stereo.replayedDraws;
    ++g_stereo.replayedDrawsThisFrame;
    g_stereo.replayedPrimitives += primitiveCount;
    if (shaderEye.active) ++g_stereo.transformedDraws;
    else if (g_stereo.vertexShader) ++g_stereo.untransformedShaderDraws;
    else ++g_stereo.fixedFunctionDraws;
    const bool mirrorEyeToDesktop = MirrorEyeToDesktopEnabled();
    const HRESULT game = mirrorEyeToDesktop ? D3D_OK :
        g_originalDrawPrimitive(device, type, startVertex, primitiveCount);
    if (IsDesktopSpaceAdditiveSprite(device)) {
        ++g_stereo.suppressedDesktopSpaceLightDraws;
        const double replayCpu = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - replayStart).count();
        g_stereo.stereoReplayCpuMilliseconds += replayCpu;
        g_stereo.stereoReplayCpuThisFrame += replayCpu;
        return game;
    }
    BeginTrackedEye(device, false, !shaderEye.active, setEyeViewport);
    ApplyShaderEyeState(device, shaderEye, 0.0f, false);
    const HRESULT left = g_originalDrawPrimitive(device, type, startVertex, primitiveCount);
    BeginTrackedEye(device, true, !shaderEye.active, false);
    ApplyShaderEyeState(device, shaderEye, -0.064f, true);
    const HRESULT right = g_originalDrawPrimitive(device, type, startVertex, primitiveCount);
    if (FAILED(right) && !g_stereo.rightDrawFailureLogged) {
        g_stereo.rightDrawFailureLogged = true;
        tmoxr::log::Error("Right-eye DrawPrimitive replay failed: HRESULT=" + std::to_string(static_cast<long>(right)));
    }
    if (mirrorEyeToDesktop) DeferShaderEyeStateRestore(shaderEye);
    else RestoreShaderEyeState(device, shaderEye);
    RestoreGameEye(device, !shaderEye.active, !mirrorEyeToDesktop);
    if (mirrorEyeToDesktop && setEyeViewport && haveGameViewport) {
        ++g_stereo.deferredGameViewportRestores;
    }
    if (mirrorEyeToDesktop && SUCCEEDED(left)) {
        g_stereo.desktopMirrorDirty = true;
        ++g_stereo.skippedDesktopDraws;
        ++g_stereo.deferredGameTargetRestores;
    }
    const double replayCpu = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - replayStart).count();
    g_stereo.stereoReplayCpuMilliseconds += replayCpu;
    g_stereo.stereoReplayCpuThisFrame += replayCpu;
    return mirrorEyeToDesktop ? left : game;
}

HRESULT STDMETHODCALLTYPE DrawIndexedPrimitiveHook(IDirect3DDevice9* device, D3DPRIMITIVETYPE type, INT baseVertex, UINT minVertex,
                                                     UINT vertexCount, UINT startIndex, UINT primitiveCount) {
    if (g_renderingSettingsOverlay) {
        return g_originalDrawIndexedPrimitive(device, type, baseVertex, minVertex,
                                              vertexCount, startIndex, primitiveCount);
    }
    if (g_cameraSettings.verboseDiagnostics.load(std::memory_order_relaxed)) {
        tmoxr::VrBridge::Instance().OnDraw(true);
    }
    if (g_stereo.perspective) {
        ++g_stereo.perspectiveDrawCandidates;
        if (g_stereo.customVertexShaderBound) ++g_stereo.shaderPerspectiveCandidates;
    }
    if (!CanReplayStereoDraw(device)) {
        FlushDesktopEyeMirror(device);
        const HRESULT game = g_originalDrawIndexedPrimitive(device, type, baseVertex, minVertex, vertexCount, startIndex, primitiveCount);
        if (SUCCEEDED(game) && CanCaptureUiDraw(device)) {
            CaptureUiDraw(device, [&] { return g_originalDrawIndexedPrimitive(device, type, baseVertex, minVertex, vertexCount, startIndex, primitiveCount); });
        }
        return game;
    }
    const auto replayStart = std::chrono::steady_clock::now();
    AnalyzeVertexShader(g_stereo.vertexShader);
    const ShaderEyeState shaderEye = CaptureShaderEyeState(device);
    PrepareDeferredShaderEyeState(device, shaderEye);
    if (ShouldSkipSceneDraw(device, shaderEye.active, shaderEye.original, primitiveCount, vertexCount)) {
        return D3D_OK;
    }
    const D3DVIEWPORT9 gameViewport = g_stereo.gameViewport;
    const bool haveGameViewport = g_stereo.haveGameViewport;
    const bool setEyeViewport = !haveGameViewport || gameViewport.X != 0 || gameViewport.Y != 0 ||
        gameViewport.Width != g_stereo.renderWidth || gameViewport.Height != g_stereo.renderHeight ||
        gameViewport.MinZ != 0.0f || gameViewport.MaxZ != 1.0f;
    ++g_stereo.replayedDraws;
    ++g_stereo.replayedDrawsThisFrame;
    g_stereo.replayedPrimitives += primitiveCount;
    if (shaderEye.active) ++g_stereo.transformedDraws;
    else if (g_stereo.vertexShader) ++g_stereo.untransformedShaderDraws;
    else ++g_stereo.fixedFunctionDraws;
    const bool mirrorEyeToDesktop = MirrorEyeToDesktopEnabled();
    const HRESULT game = mirrorEyeToDesktop ? D3D_OK :
        g_originalDrawIndexedPrimitive(device, type, baseVertex, minVertex, vertexCount, startIndex, primitiveCount);
    if (IsDesktopSpaceAdditiveSprite(device)) {
        ++g_stereo.suppressedDesktopSpaceLightDraws;
        const double replayCpu = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - replayStart).count();
        g_stereo.stereoReplayCpuMilliseconds += replayCpu;
        g_stereo.stereoReplayCpuThisFrame += replayCpu;
        return game;
    }
    BeginTrackedEye(device, false, !shaderEye.active, setEyeViewport);
    ApplyShaderEyeState(device, shaderEye, 0.0f, false);
    const HRESULT left = g_originalDrawIndexedPrimitive(device, type, baseVertex, minVertex, vertexCount, startIndex, primitiveCount);
    BeginTrackedEye(device, true, !shaderEye.active, false);
    ApplyShaderEyeState(device, shaderEye, -0.064f, true);
    const HRESULT right = g_originalDrawIndexedPrimitive(device, type, baseVertex, minVertex, vertexCount, startIndex, primitiveCount);
    if (FAILED(right) && !g_stereo.rightDrawFailureLogged) {
        g_stereo.rightDrawFailureLogged = true;
        tmoxr::log::Error("Right-eye DrawIndexedPrimitive replay failed: HRESULT=" + std::to_string(static_cast<long>(right)));
    }
    if (mirrorEyeToDesktop) DeferShaderEyeStateRestore(shaderEye);
    else RestoreShaderEyeState(device, shaderEye);
    RestoreGameEye(device, !shaderEye.active, !mirrorEyeToDesktop);
    if (mirrorEyeToDesktop && setEyeViewport && haveGameViewport) {
        ++g_stereo.deferredGameViewportRestores;
    }
    if (mirrorEyeToDesktop && SUCCEEDED(left)) {
        g_stereo.desktopMirrorDirty = true;
        ++g_stereo.skippedDesktopDraws;
        ++g_stereo.deferredGameTargetRestores;
    }
    const double replayCpu = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - replayStart).count();
    g_stereo.stereoReplayCpuMilliseconds += replayCpu;
    g_stereo.stereoReplayCpuThisFrame += replayCpu;
    return mirrorEyeToDesktop ? left : game;
}

HRESULT STDMETHODCALLTYPE DrawPrimitiveUPHook(IDirect3DDevice9* device, D3DPRIMITIVETYPE type, UINT primitiveCount,
                                               const void* vertexData, UINT stride) {
    if (g_renderingSettingsOverlay) {
        return g_originalDrawPrimitiveUP(device, type, primitiveCount, vertexData, stride);
    }
    if (g_cameraSettings.verboseDiagnostics.load(std::memory_order_relaxed)) {
        tmoxr::VrBridge::Instance().OnDraw(false);
    }
    FlushDesktopEyeMirror(device);
    const HRESULT game = g_originalDrawPrimitiveUP(device, type, primitiveCount, vertexData, stride);
    if (SUCCEEDED(game) && CanCaptureUiDraw(device)) {
        CaptureUiDraw(device, [&] { return g_originalDrawPrimitiveUP(device, type, primitiveCount, vertexData, stride); });
    }
    return game;
}

HRESULT STDMETHODCALLTYPE DrawIndexedPrimitiveUPHook(IDirect3DDevice9* device, D3DPRIMITIVETYPE type,
    UINT minVertex, UINT vertexCount, UINT primitiveCount, const void* indexData, D3DFORMAT indexFormat,
    const void* vertexData, UINT stride) {
    if (g_renderingSettingsOverlay) {
        return g_originalDrawIndexedPrimitiveUP(device, type, minVertex, vertexCount,
                                                primitiveCount, indexData, indexFormat,
                                                vertexData, stride);
    }
    if (g_cameraSettings.verboseDiagnostics.load(std::memory_order_relaxed)) {
        tmoxr::VrBridge::Instance().OnDraw(true);
    }
    FlushDesktopEyeMirror(device);
    const HRESULT game = g_originalDrawIndexedPrimitiveUP(device, type, minVertex, vertexCount, primitiveCount,
        indexData, indexFormat, vertexData, stride);
    if (SUCCEEDED(game) && CanCaptureUiDraw(device)) {
        CaptureUiDraw(device, [&] {
            return g_originalDrawIndexedPrimitiveUP(device, type, minVertex, vertexCount, primitiveCount,
                indexData, indexFormat, vertexData, stride);
        });
    }
    return game;
}

HRESULT STDMETHODCALLTYPE ClearHook(IDirect3DDevice9* device, DWORD count, const D3DRECT* rects, DWORD flags, D3DCOLOR color, float z, DWORD stencil) {
    if (g_renderingSettingsOverlay) {
        return g_originalClear(device, count, rects, flags, color, z, stencil);
    }
    RestoreGameTarget(device);
    if ((flags & D3DCLEAR_TARGET) != 0) g_stereo.desktopMirrorDirty = false;
    const HRESULT left = g_originalClear(device, count, rects, flags, color, z, stencil);
    if (g_stereo.ready && EnsureStereoEyeColor(device) && EnsureStereoEyeDepth(device) &&
        (!g_stereo.perspectivePassSeen || g_stereo.perspective)) {
        if (g_stereo.packedEyesActive) {
            g_originalSetDepthStencilSurface(device, nullptr);
            g_originalSetRenderTarget(device, 0, EyeRenderColor(false));
            g_originalSetDepthStencilSurface(device, EyeRenderDepth(false));
            MarkEyeMsaaDirty();
            g_originalClear(device, count, rects, flags, color, z, stencil);
        } else {
            for (bool rightEye : {false, true}) {
                g_originalSetDepthStencilSurface(device, nullptr);
                g_originalSetRenderTarget(device, 0,
                    rightEye ? g_stereo.rightColor : g_stereo.trackedLeftColor);
                g_originalSetDepthStencilSurface(device,
                    rightEye ? g_stereo.rightDepth : g_stereo.trackedLeftDepth);
                g_originalClear(device, count, rects, flags, color, z, stencil);
            }
        }
        g_originalSetDepthStencilSurface(device, nullptr);
        g_originalSetRenderTarget(device, 0, g_stereo.activeColor);
        g_originalSetDepthStencilSurface(device, g_stereo.activeDepth);
    }
    return left;
}

DWORD ConfiguredVideoMemoryBytes() {
    const int configuredMB =
        g_cameraSettings.videoMemoryMB.load(std::memory_order_relaxed);
    if (configuredMB <= 0) return 0;
    const uint64_t requestedBytes =
        static_cast<uint64_t>(configuredMB) * 1024ull * 1024ull;
    // TMUF stores the detected MiB count in a WORD, reconstructs bytes with
    // `count << 20`, then sign-extends that 32-bit value into a 64-bit field.
    // Consequently 2048 MiB (0x80000000) becomes negative even though the
    // original DirectDraw value itself is unsigned. Keep the effective ceiling
    // at exactly 2047 MiB; the INI may still use the familiar 2048 MB setting.
    constexpr uint64_t kMaximumPositiveTmufBytes =
        2047ull * 1024ull * 1024ull;
    return static_cast<DWORD>(
        std::min<uint64_t>(requestedBytes, kMaximumPositiveTmufBytes));
}

DWORD EstimatePrimaryFramebufferBytes() {
    const int width = GetSystemMetrics(SM_CXSCREEN);
    const int height = GetSystemMetrics(SM_CYSCREEN);
    if (width <= 0 || height <= 0) return 0;

    int bitsPerPixel = 32;
    if (HDC desktopDc = GetDC(nullptr)) {
        const int detectedBits =
            GetDeviceCaps(desktopDc, BITSPIXEL) * GetDeviceCaps(desktopDc, PLANES);
        if (detectedBits > 0) bitsPerPixel = detectedBits;
        ReleaseDC(nullptr, desktopDc);
    }
    const uint64_t bytesPerPixel =
        static_cast<uint64_t>(std::max(bitsPerPixel, 8) + 7) / 8;
    const uint64_t framebufferBytes =
        static_cast<uint64_t>(width) * static_cast<uint64_t>(height) * bytesPerPixel;
    return static_cast<DWORD>(std::min<uint64_t>(framebufferBytes, 0xffffffffull));
}

HRESULT STDMETHODCALLTYPE GetAvailableVidMemHook(
    IDirectDraw7* directDraw, LPDDSCAPS2 caps, LPDWORD totalBytes,
    LPDWORD freeBytes) {
    const HRESULT result = g_originalGetAvailableVidMem
        ? g_originalGetAvailableVidMem(directDraw, caps, totalBytes, freeBytes)
        : E_FAIL;
    if (FAILED(result)) return result;

    const DWORD requestedCaps = caps ? caps->dwCaps : 0;
    if (!g_cameraSettings.loaded) {
        tmoxr::log::Initialize();
        LoadCameraSettings();
    }
    const DWORD targetBytes = ConfiguredVideoMemoryBytes();
    if (!targetBytes) {
        if (!g_directDrawMemoryQueryLogged.exchange(
                true, std::memory_order_relaxed)) {
            tmoxr::log::Info(
                "DirectDraw video-memory override is disabled; retaining the driver's report.");
        }
        return result;
    }

    // TMUF adds local video memory and non-local AGP memory in a signed 32-bit
    // field. A 2048 MB local result plus even a small AGP result crosses
    // INT_MAX and becomes negative. The game logs and settings confirm that it
    // does not use AGP memory on modern hardware, so report zero for this
    // legacy category while the compatibility override is active.
    if ((requestedCaps & DDSCAPS_NONLOCALVIDMEM) != 0) {
        const DWORD driverTotal = totalBytes ? *totalBytes : 0;
        const DWORD driverFree = freeBytes ? *freeBytes : 0;
        if (totalBytes) *totalBytes = 0;
        if (freeBytes) *freeBytes = 0;
        if (!g_directDrawAgpQueryLogged.exchange(
                true, std::memory_order_relaxed)) {
            tmoxr::log::Info(
                "Suppressing legacy DirectDraw AGP memory to prevent TMUF's signed video-memory total from overflowing: driver total/free=" +
                std::to_string(driverTotal / (1024u * 1024u)) + "/" +
                std::to_string(driverFree / (1024u * 1024u)) + " MiB.");
        }
        return result;
    }

    const DWORD driverTotal = totalBytes ? *totalBytes : 0;
    const DWORD driverFree = freeBytes ? *freeBytes : driverTotal;
    // ComputeVideoMemorySize_WithoutCurrentFB returns this free figure and TMUF
    // subsequently adds its current framebuffer allocation back to it. The
    // driver's total-minus-free delta is not always identical to the amount
    // TMUF adds (notably on hybrid-GPU systems), so reserve at least the primary
    // desktop framebuffer plus one MiB of rounding room. This guarantees that
    // TMUF's reconstructed/rounded count remains below the signed 2048 MiB
    // boundary while still exposing approximately two GiB for texture choices.
    const DWORD driverConsumedBytes = driverFree <= driverTotal
        ? driverTotal - driverFree : 0;
    constexpr DWORD kRoundingReserveBytes = 1024u * 1024u;
    const uint64_t framebufferReserve =
        static_cast<uint64_t>(EstimatePrimaryFramebufferBytes()) +
        kRoundingReserveBytes;
    const DWORD consumedBytes = static_cast<DWORD>(std::min<uint64_t>(
        std::max<uint64_t>(driverConsumedBytes, framebufferReserve),
        targetBytes));
    const DWORD reportedFree = consumedBytes < targetBytes
        ? targetBytes - consumedBytes : 0;
    if (totalBytes) *totalBytes = targetBytes;
    if (freeBytes) *freeBytes = reportedFree;

    const uint32_t query = g_directDrawMemoryQueryCount.fetch_add(
        1, std::memory_order_relaxed) + 1;
    if (!g_directDrawMemoryQueryLogged.exchange(
            true, std::memory_order_relaxed)) {
        tmoxr::log::Info(
            "Correcting TMUF's DirectDraw video-memory report: driver total/free=" +
            std::to_string(driverTotal / (1024u * 1024u)) + "/" +
            std::to_string(driverFree / (1024u * 1024u)) +
            " MiB, returned total/free=" +
            std::to_string(targetBytes / (1024u * 1024u)) + "/" +
            std::to_string(reportedFree / (1024u * 1024u)) + " MiB.");
    }
    if (g_cameraSettings.verboseDiagnostics.load(std::memory_order_relaxed) &&
        query <= 16) {
        std::ostringstream message;
        message << "DirectDraw video-memory query " << query << ": caps=0x"
                << std::hex << requestedCaps << std::dec
                << ", driver total/free="
                << driverTotal / (1024u * 1024u) << "/"
                << driverFree / (1024u * 1024u)
                << " MiB, returned total/free="
                << targetBytes / (1024u * 1024u) << "/"
                << reportedFree / (1024u * 1024u) << " MiB.";
        tmoxr::log::Info(message.str());
    }
    return result;
}

bool InstallDirectDrawMemoryHook(IDirectDraw7* directDraw) {
    if (!directDraw) return false;
    if (g_directDrawMemoryHookInstalled.exchange(
            true, std::memory_order_acq_rel)) return true;

    // IDirectDraw7 vtable index 23 is GetAvailableVidMem.
    auto table = *reinterpret_cast<void***>(directDraw);
    DWORD oldProtection = 0;
    if (!VirtualProtect(&table[23], sizeof(void*), PAGE_EXECUTE_READWRITE,
                        &oldProtection)) {
        g_directDrawMemoryHookInstalled.store(false, std::memory_order_release);
        tmoxr::log::Warn(
            "Could not install the DirectDraw video-memory reporting fix: " +
            std::to_string(GetLastError()) + ".");
        return false;
    }
    g_originalGetAvailableVidMem =
        reinterpret_cast<GetAvailableVidMemFn>(table[23]);
    table[23] = reinterpret_cast<void*>(&GetAvailableVidMemHook);
    DWORD ignored = 0;
    VirtualProtect(&table[23], sizeof(void*), oldProtection, &ignored);
    FlushInstructionCache(GetCurrentProcess(), &table[23], sizeof(void*));
    tmoxr::log::Info(
        "Installed the TMUF DirectDraw video-memory reporting fix.");
    return true;
}

HRESULT WINAPI DirectDrawCreateExHook(
    GUID* guid, LPVOID* object, REFIID interfaceId, IUnknown* outer) {
    const HRESULT result = g_originalDirectDrawCreateEx
        ? g_originalDirectDrawCreateEx(guid, object, interfaceId, outer)
        : E_FAIL;
    if (SUCCEEDED(result) && object && *object && interfaceId == IID_IDirectDraw7) {
        tmoxr::log::Initialize();
        if (!g_cameraSettings.loaded) LoadCameraSettings();
        InstallDirectDrawMemoryHook(static_cast<IDirectDraw7*>(*object));
    }
    return result;
}

bool IsDirectDrawModule(HMODULE module) {
    if (!module) return false;
    wchar_t path[MAX_PATH]{};
    const DWORD length = GetModuleFileNameW(
        module, path, static_cast<DWORD>(std::size(path)));
    if (!length || length >= std::size(path)) return false;
    const wchar_t* fileName = path;
    for (const wchar_t* cursor = path; *cursor; ++cursor) {
        if (*cursor == L'\\' || *cursor == L'/') fileName = cursor + 1;
    }
    return _wcsicmp(fileName, L"ddraw.dll") == 0;
}

FARPROC WINAPI GetProcAddressHook(HMODULE module, LPCSTR name) {
    const auto original = g_originalExecutableGetProcAddress;
    const FARPROC resolved = original ? original(module, name) : nullptr;
    if (!resolved || reinterpret_cast<uintptr_t>(name) <= 0xffffu ||
        std::strcmp(name, "DirectDrawCreateEx") != 0 ||
        !IsDirectDrawModule(module)) {
        return resolved;
    }
    g_originalDirectDrawCreateEx =
        reinterpret_cast<DirectDrawCreateExFn>(resolved);
    return reinterpret_cast<FARPROC>(&DirectDrawCreateExHook);
}

UINT STDMETHODCALLTYPE GetAvailableTextureMemHook(IDirect3DDevice9* device) {
    const UINT driverBytes = g_originalGetAvailableTextureMem
        ? g_originalGetAvailableTextureMem(device) : 0;
    const int configuredMB =
        g_cameraSettings.videoMemoryMB.load(std::memory_order_relaxed);
    if (configuredMB <= 0) {
        if (!g_videoMemoryQueryLogged.exchange(true, std::memory_order_relaxed)) {
            tmoxr::log::Info("D3D9 video-memory override is disabled; driver reported " +
                std::to_string(driverBytes / (1024u * 1024u)) + " MiB.");
        }
        return driverBytes;
    }

    const UINT targetBytes = ConfiguredVideoMemoryBytes();
    if (!g_videoMemoryBaselineCaptured.exchange(true, std::memory_order_acq_rel)) {
        g_videoMemoryDriverBaseline.store(driverBytes, std::memory_order_release);
    }
    const UINT driverBaseline =
        g_videoMemoryDriverBaseline.load(std::memory_order_acquire);
    const UINT consumedBytes = driverBytes <= driverBaseline
        ? driverBaseline - driverBytes : 0;
    const UINT reportedBytes = consumedBytes < targetBytes
        ? targetBytes - consumedBytes : 0;
    const uint32_t query =
        g_videoMemoryQueryCount.fetch_add(1, std::memory_order_relaxed) + 1;
    if (!g_videoMemoryQueryLogged.exchange(true, std::memory_order_relaxed)) {
        tmoxr::log::Info("Correcting D3D9 video-memory report for TMUF: driver=" +
            std::to_string(driverBytes / (1024u * 1024u)) + " MiB, configured=" +
            std::to_string(configuredMB) + " MB, returned=" +
            std::to_string(reportedBytes / (1024u * 1024u)) +
            " MiB; subsequent reports will preserve the driver's allocation deltas.");
    }
    if (g_cameraSettings.verboseDiagnostics.load(std::memory_order_relaxed) &&
        query <= 16) {
        tmoxr::log::Info("D3D9 video-memory query " + std::to_string(query) +
            ": driver=" + std::to_string(driverBytes / (1024u * 1024u)) +
            " MiB, driver consumption=" +
            std::to_string(consumedBytes / (1024u * 1024u)) +
            " MiB, returned=" +
            std::to_string(reportedBytes / (1024u * 1024u)) + " MiB.");
    }
    return reportedBytes;
}

bool InstallVideoMemoryHook(IDirect3DDevice9* device) {
    if (!device) return false;
    if (g_videoMemoryHookInstalled.exchange(true, std::memory_order_acq_rel)) {
        return true;
    }
    // IDirect3DDevice9 vtable index 4 is GetAvailableTextureMem.
    auto table = *reinterpret_cast<void***>(device);
    DWORD oldProtect = 0;
    if (!VirtualProtect(&table[4], sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProtect)) {
        g_videoMemoryHookInstalled.store(false, std::memory_order_release);
        tmoxr::log::Warn("Could not install the D3D9 video-memory reporting fix: " +
            std::to_string(GetLastError()) + ".");
        return false;
    }
    g_originalGetAvailableTextureMem =
        reinterpret_cast<GetAvailableTextureMemFn>(table[4]);
    table[4] = reinterpret_cast<void*>(&GetAvailableTextureMemHook);
    DWORD ignored = 0;
    VirtualProtect(&table[4], sizeof(void*), oldProtect, &ignored);
    FlushInstructionCache(GetCurrentProcess(), &table[4], sizeof(void*));
    tmoxr::log::Info("Installed the TMUF D3D9 video-memory reporting fix.");
    return true;
}

bool InstallDeviceHooks(IDirect3DDevice9* device) {
    if (g_hooked.exchange(true)) return true;
    // IDirect3DDevice9 vtable indexes from the Direct3D 9 SDK: Reset=16, Present=17.
    auto table = *reinterpret_cast<void***>(device);
    DWORD oldProtect = 0;
    if (!VirtualProtect(&table[16], sizeof(void*) * 79, PAGE_EXECUTE_READWRITE, &oldProtect)) {
        tmoxr::log::Error("VirtualProtect on IDirect3DDevice9 vtable failed: " + std::to_string(GetLastError()));
        g_hooked = false;
        return false;
    }
    g_originalReset = reinterpret_cast<ResetFn>(table[16]);
    g_originalPresent = reinterpret_cast<PresentFn>(table[17]);
    g_originalBeginScene = reinterpret_cast<BeginSceneFn>(table[41]);
    g_originalEndScene = reinterpret_cast<EndSceneFn>(table[42]);
    g_originalSetTransform = reinterpret_cast<SetTransformFn>(table[44]);
    g_originalSetViewport = reinterpret_cast<SetViewportFn>(table[47]);
    g_originalSetRenderTarget = reinterpret_cast<SetRenderTargetFn>(table[37]);
    g_originalSetDepthStencilSurface = reinterpret_cast<SetDepthStencilSurfaceFn>(table[39]);
    g_originalClear = reinterpret_cast<ClearFn>(table[43]);
    g_originalSetVertexShader = reinterpret_cast<SetVertexShaderFn>(table[92]);
    g_originalSetVertexShaderConstantF = reinterpret_cast<SetVertexShaderConstantFFn>(table[94]);
    g_originalDrawPrimitive = reinterpret_cast<DrawPrimitiveFn>(table[81]);
    g_originalDrawIndexedPrimitive = reinterpret_cast<DrawIndexedPrimitiveFn>(table[82]);
    g_originalDrawPrimitiveUP = reinterpret_cast<DrawPrimitiveUPFn>(table[83]);
    g_originalDrawIndexedPrimitiveUP = reinterpret_cast<DrawIndexedPrimitiveUPFn>(table[84]);
    g_stereo.haveGameViewport = SUCCEEDED(device->GetViewport(&g_stereo.gameViewport));
    table[16] = reinterpret_cast<void*>(&ResetHook);
    table[17] = reinterpret_cast<void*>(&PresentHook);
    table[41] = reinterpret_cast<void*>(&BeginSceneHook);
    table[42] = reinterpret_cast<void*>(&EndSceneHook);
    table[44] = reinterpret_cast<void*>(&SetTransformHook);
    table[47] = reinterpret_cast<void*>(&SetViewportHook);
    table[37] = reinterpret_cast<void*>(&SetRenderTargetHook);
    table[39] = reinterpret_cast<void*>(&SetDepthStencilSurfaceHook);
    table[43] = reinterpret_cast<void*>(&ClearHook);
    table[92] = reinterpret_cast<void*>(&SetVertexShaderHook);
    table[94] = reinterpret_cast<void*>(&SetVertexShaderConstantFHook);
    table[81] = reinterpret_cast<void*>(&DrawPrimitiveHook);
    table[82] = reinterpret_cast<void*>(&DrawIndexedPrimitiveHook);
    table[83] = reinterpret_cast<void*>(&DrawPrimitiveUPHook);
    table[84] = reinterpret_cast<void*>(&DrawIndexedPrimitiveUPHook);
    DWORD ignored = 0;
    VirtualProtect(&table[16], sizeof(void*) * 79, oldProtect, &ignored);
    FlushInstructionCache(GetCurrentProcess(), &table[16], sizeof(void*) * 79);
    tmoxr::log::Info("Installed D3D9 BeginScene/EndScene/Present/Reset/transform/render-pass/UI hooks.");
    return true;
}

void RemoveDeviceHooks(IDirect3DDevice9* device) {
    if (!device || !g_hooked.exchange(false)) return;
    ShutdownSettingsOverlay();
    auto table = *reinterpret_cast<void***>(device);
    DWORD oldProtect = 0;
    if (!VirtualProtect(&table[16], sizeof(void*) * 79, PAGE_EXECUTE_READWRITE, &oldProtect)) {
        g_hooked.store(true, std::memory_order_relaxed);
        tmoxr::log::Warn("Could not restore the native D3D9 vtable after disabling VR: " +
                         std::to_string(GetLastError()) + ".");
        return;
    }
    table[16] = reinterpret_cast<void*>(g_originalReset);
    table[17] = reinterpret_cast<void*>(g_originalPresent);
    table[37] = reinterpret_cast<void*>(g_originalSetRenderTarget);
    table[39] = reinterpret_cast<void*>(g_originalSetDepthStencilSurface);
    table[41] = reinterpret_cast<void*>(g_originalBeginScene);
    table[42] = reinterpret_cast<void*>(g_originalEndScene);
    table[43] = reinterpret_cast<void*>(g_originalClear);
    table[44] = reinterpret_cast<void*>(g_originalSetTransform);
    table[47] = reinterpret_cast<void*>(g_originalSetViewport);
    table[81] = reinterpret_cast<void*>(g_originalDrawPrimitive);
    table[82] = reinterpret_cast<void*>(g_originalDrawIndexedPrimitive);
    table[83] = reinterpret_cast<void*>(g_originalDrawPrimitiveUP);
    table[84] = reinterpret_cast<void*>(g_originalDrawIndexedPrimitiveUP);
    table[92] = reinterpret_cast<void*>(g_originalSetVertexShader);
    table[94] = reinterpret_cast<void*>(g_originalSetVertexShaderConstantF);
    DWORD ignored = 0;
    VirtualProtect(&table[16], sizeof(void*) * 79, oldProtect, &ignored);
    FlushInstructionCache(GetCurrentProcess(), &table[16], sizeof(void*) * 79);
    tmoxr::log::Info("Restored the native D3D9 device vtable after disabling VR.");
}

struct IncompatibleGraphicsWarning {
    HWND gameWindow;
    bool fullscreen;
    bool antialiasing;
    WindowFitResult windowFit;
};

DWORD WINAPI ShowIncompatibleGraphicsWarning(void* context) {
    auto* warning = static_cast<IncompatibleGraphicsWarning*>(context);
    const HWND gameWindow = warning->gameWindow;
    std::wstring message =
        L"TrackMania Forever OpenXR did not start because these graphics settings are incompatible with VR:\n\n";
    if (warning->fullscreen) message += L"  - Fullscreen mode is enabled.\n";
    if (warning->antialiasing) message += L"  - Anti-aliasing is enabled.\n";
    if (warning->windowFit.tooLarge) {
        message += L"  - The requested game window (" +
            std::to_wstring(warning->windowFit.requiredWidth) + L" x " +
            std::to_wstring(warning->windowFit.requiredHeight) +
            L" including borders) is larger than this monitor's usable area (" +
            std::to_wstring(warning->windowFit.availableWidth) + L" x " +
            std::to_wstring(warning->windowFit.availableHeight) + L").\n";
    }
    delete warning;
    message +=
        L"\nOpen TmForeverLauncher.exe, select windowed mode, set anti-aliasing to None, "
        L"choose a resolution whose complete window fits on the monitor, and then restart TrackMania."
        L"\n\nThe game will continue on the desktop without VR.";
    MessageBoxW(nullptr, message.c_str(), L"TrackMania Forever OpenXR - incompatible graphics settings",
                MB_OK | MB_ICONWARNING | MB_TASKMODAL | MB_SETFOREGROUND | MB_TOPMOST);
    if (gameWindow && IsWindow(gameWindow)) SetForegroundWindow(gameWindow);
    return 0;
}

void DisableVrForIncompatibleGraphics(HWND owner, bool fullscreen, D3DMULTISAMPLE_TYPE multisampleType,
                                      DWORD multisampleQuality, const WindowFitResult& windowFit) {
    g_vrDisabledForIncompatibleGraphics.store(true, std::memory_order_relaxed);
    RemoveVehicleVisibilityHook();

    std::ostringstream logMessage;
    logMessage << "VR initialization blocked by incompatible TrackMania graphics settings: fullscreen="
               << fullscreen << ", multisample type=" << static_cast<int>(multisampleType)
               << ", quality=" << multisampleQuality << ", window required="
               << windowFit.requiredWidth << "x" << windowFit.requiredHeight << ", monitor work area="
               << windowFit.availableWidth << "x" << windowFit.availableHeight
               << ". The game will continue on the desktop without VR.";
    tmoxr::log::Warn(logMessage.str());

    if (g_incompatibleGraphicsWarningShown.exchange(true, std::memory_order_relaxed)) return;
    auto* warning = new IncompatibleGraphicsWarning{
        owner, fullscreen, multisampleType != D3DMULTISAMPLE_NONE, windowFit};
    HANDLE thread = CreateThread(nullptr, 0, &ShowIncompatibleGraphicsWarning, warning, 0, nullptr);
    if (thread) {
        CloseHandle(thread);
    } else {
        delete warning;
        tmoxr::log::Warn("Could not create the incompatible-graphics warning thread: " +
                         std::to_string(GetLastError()) + ".");
    }
}

// Optional hand-over of the freshly created game device to TM Vibrant Shaders (TMVS), when its DLL
// is loaded in this process. TMVS normally finds the device through its own Direct3DCreate9 import
// patch, but this proxy replaces that import after TMVS patched it, and the factory this proxy wraps
// (D3D9On12) is not the one TMVS patched, so TMVS would never see the device (no F8 menu, no effects).
// Called once our own hooks are in the device's method table. TMVS 1.6 also hooks CreateDevice on
// this proxy's factory and hooks, at its entry, whatever each device method slot points to when our
// CreateDevice returns. Handing the device over before our hooks made it hook d3d9's functions and
// then ours as well; it finds a method's original by the slot's current value, so the two layers
// called each other until the stack overflowed. Attached after our hooks, every slot is hooked once
// (ours where we replaced it, d3d9's elsewhere) and its later pass finds them all already hooked.
// [Compatibility] AttachVibrantShaders in TMFOXR.ini: 0 = off, 1 = TMVS's own setting decides
// (Effects in VR in its menu; off: it only watches and draws its menu, the default), 2 = TMVS shades
// the eyes whatever its setting says (experimental, may break VR rendering). The eye provider and the
// scene callbacks are handed over in both cases: TMVS only calls them when it shades the eyes.
void AttachVibrantShaders(IDirect3DDevice9* device) {
    const auto configurationPath = tmoxr::UserDataFilePath(L"TMFOXR.ini");
    const int mode = configurationPath.empty() ? 1 :
        static_cast<int>(GetPrivateProfileIntW(L"Compatibility", L"AttachVibrantShaders", 1, configurationPath.c_str()));
    if (mode <= 0) return;
    const HMODULE module = GetModuleHandleW(L"TMVibrantShaders.dll");
    if (!module) return; // TM Vibrant Shaders is not loaded: nothing to do
    using AttachFn = int(__cdecl*)(IDirect3DDevice9*, int);
    const auto attach = reinterpret_cast<AttachFn>(GetProcAddress(module, "TMVS_AttachDevice"));
    if (!attach) {
        tmoxr::log::Warn("TMVibrantShaders.dll is loaded but has no TMVS_AttachDevice export (needs a build with the VR hand-over); it will not see the VR device.");
        return;
    }
    const int attached = attach(device, mode >= 2 ? 2 : 1);
    g_vibrantAttached = attached != 0;
    if (attached) {
        using SetEyeProviderFn = void(__cdecl*)(int(__cdecl*)(int, float*, float*, int*));
        if (const auto setProvider = reinterpret_cast<SetEyeProviderFn>(GetProcAddress(module, "TMVS_SetEyeProvider"))) {
            setProvider(&VibrantEyeProvider);
            using SetSceneCallbacksFn = void(__cdecl*)(void(__cdecl*)(IDirect3DDevice9*), void(__cdecl*)(IDirect3DDevice9*));
            if (const auto setCallbacks = reinterpret_cast<SetSceneCallbacksFn>(GetProcAddress(module, "TMVS_SetSceneCallbacks"))) {
                setCallbacks(&VibrantSceneBegin, &VibrantSceneEnd);
            }
            tmoxr::log::Info("TM Vibrant Shaders can shade each eye as its own camera.");
        } else {
            tmoxr::log::Warn("TMVibrantShaders.dll has no TMVS_SetEyeProvider export: effects will only reach one eye.");
        }
    }
    tmoxr::log::Info(std::string("Handed the game device to TM Vibrant Shaders (mode ") + std::to_string(mode >= 2 ? 2 : 1) +
        (mode >= 2 ? ", full" : ", its Effects in VR setting decides") + "): " + (attached ? "attached." : "it declined."));
}

class D3D9Proxy final : public IDirect3D9 {
public:
    explicit D3D9Proxy(IDirect3D9* real, IDirect3D9* nativeFallback = nullptr,
                       bool vrEnabled = true)
        : real_(real), nativeFallback_(nativeFallback), vrEnabled_(vrEnabled) {}
    ~D3D9Proxy() {
        if (nativeFallback_) nativeFallback_->Release();
        real_->Release();
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** object) override {
        if (id == IID_IUnknown || id == IID_IDirect3D9) { *object = this; AddRef(); return S_OK; }
        return real_->QueryInterface(id, object);
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() override { const ULONG value = --references_; if (!value) delete this; return value; }
    HRESULT STDMETHODCALLTYPE RegisterSoftwareDevice(void* init) override { return real_->RegisterSoftwareDevice(init); }
    UINT STDMETHODCALLTYPE GetAdapterCount() override { return real_->GetAdapterCount(); }
    HRESULT STDMETHODCALLTYPE GetAdapterIdentifier(UINT a, DWORD f, D3DADAPTER_IDENTIFIER9* i) override { return real_->GetAdapterIdentifier(a, f, i); }
    UINT STDMETHODCALLTYPE GetAdapterModeCount(UINT a, D3DFORMAT f) override { return real_->GetAdapterModeCount(a, f); }
    HRESULT STDMETHODCALLTYPE EnumAdapterModes(UINT a, D3DFORMAT f, UINT m, D3DDISPLAYMODE* d) override { return real_->EnumAdapterModes(a, f, m, d); }
    HRESULT STDMETHODCALLTYPE GetAdapterDisplayMode(UINT a, D3DDISPLAYMODE* d) override { return real_->GetAdapterDisplayMode(a, d); }
    HRESULT STDMETHODCALLTYPE CheckDeviceType(UINT a, D3DDEVTYPE t, D3DFORMAT x, D3DFORMAT b, BOOL w) override { return real_->CheckDeviceType(a,t,x,b,w); }
    HRESULT STDMETHODCALLTYPE CheckDeviceFormat(UINT a,D3DDEVTYPE t,D3DFORMAT af,DWORD u,D3DRESOURCETYPE r,D3DFORMAT c) override { return real_->CheckDeviceFormat(a,t,af,u,r,c); }
    HRESULT STDMETHODCALLTYPE CheckDeviceMultiSampleType(UINT a,D3DDEVTYPE t,D3DFORMAT s,BOOL w,D3DMULTISAMPLE_TYPE m,DWORD* q) override { return real_->CheckDeviceMultiSampleType(a,t,s,w,m,q); }
    HRESULT STDMETHODCALLTYPE CheckDepthStencilMatch(UINT a,D3DDEVTYPE t,D3DFORMAT af,D3DFORMAT rf,D3DFORMAT ds) override { return real_->CheckDepthStencilMatch(a,t,af,rf,ds); }
    HRESULT STDMETHODCALLTYPE CheckDeviceFormatConversion(UINT a,D3DDEVTYPE t,D3DFORMAT s,D3DFORMAT d) override { return real_->CheckDeviceFormatConversion(a,t,s,d); }
    HRESULT STDMETHODCALLTYPE GetDeviceCaps(UINT a,D3DDEVTYPE t,D3DCAPS9* c) override { return real_->GetDeviceCaps(a,t,c); }
    HMONITOR STDMETHODCALLTYPE GetAdapterMonitor(UINT a) override { return real_->GetAdapterMonitor(a); }
    HRESULT STDMETHODCALLTYPE CreateDevice(UINT a,D3DDEVTYPE type,HWND window,DWORD flags,D3DPRESENT_PARAMETERS* parameters,IDirect3DDevice9** device) override {
        if (!parameters || !device) return D3DERR_INVALIDCALL;
        *device = nullptr;
        if (!vrEnabled_) {
            const HRESULT result =
                real_->CreateDevice(a, type, window, flags, parameters, device);
            if (SUCCEEDED(result) && device && *device) {
                InstallVideoMemoryHook(*device);
            }
            return result;
        }
        const D3DPRESENT_PARAMETERS originalParameters = *parameters;
        const bool fullscreen = parameters->Windowed == FALSE;
        const bool antialiasing = parameters->MultiSampleType != D3DMULTISAMPLE_NONE;
        const HWND deviceWindow = parameters->hDeviceWindow ? parameters->hDeviceWindow : window;
        const WindowFitResult windowFit = EvaluateWindowFit(deviceWindow, *parameters);
        if (fullscreen || antialiasing || windowFit.tooLarge) {
            DisableVrForIncompatibleGraphics(
                deviceWindow, fullscreen, parameters->MultiSampleType,
                parameters->MultiSampleQuality, windowFit);
            // Direct3DCreate9 may already have selected D3D9On12 before the game
            // supplied its presentation settings. Restore native D3D9 as part
            // of the non-VR fallback so this path behaves like vanilla.
            if (nativeFallback_) {
                real_->Release();
                real_ = nativeFallback_;
                nativeFallback_ = nullptr;
            }
            const HRESULT result = real_->CreateDevice(a, type, window, flags, parameters, device);
            if (FAILED(result)) {
                tmoxr::log::Error("Native desktop D3D9 device creation failed after VR was disabled: HRESULT=" +
                    std::to_string(static_cast<long>(result)) + ".");
            }
            else if (device && *device) {
                InstallVideoMemoryHook(*device);
            }
            return result;
        }
        if (g_vrDisabledForIncompatibleGraphics.load(std::memory_order_relaxed)) {
            const HRESULT result =
                real_->CreateDevice(a, type, window, flags, parameters, device);
            if (SUCCEEDED(result) && device && *device) {
                InstallVideoMemoryHook(*device);
            }
            return result;
        }
        HRESULT result = real_->CreateDevice(a,type,window,flags,parameters,device);
        if (FAILED(result) && nativeFallback_) {
            tmoxr::log::Warn("D3D9On12 device creation failed; retrying with native D3D9. HRESULT=" +
                std::to_string(static_cast<long>(result)) + ".");
            *parameters = originalParameters;
            result = nativeFallback_->CreateDevice(a, type, window, flags, parameters, device);
            if (SUCCEEDED(result)) {
                real_->Release();
                real_ = nativeFallback_;
                nativeFallback_ = nullptr;
            }
        }
        if (SUCCEEDED(result) && device && *device) {
            tmoxr::log::Info("D3D9 device created: " + std::to_string(parameters->BackBufferWidth) + "x" +
                std::to_string(parameters->BackBufferHeight) + ", windowed=" + std::to_string(parameters->Windowed != FALSE) +
                ", presentation interval=" + std::to_string(parameters->PresentationInterval) + ".");
            tmoxr::VrBridge::Instance().OnDeviceCreated(*device, *parameters);
            if (!tmoxr::VrBridge::Instance().TryInitialize()) {
                tmoxr::VrBridge::Instance().Shutdown();
                RemoveCullingFrustumHook();
                RemoveVehicleVisibilityHook();
                g_vrDisabledForIncompatibleGraphics.store(true, std::memory_order_relaxed);

                if (nativeFallback_) {
                    IDirect3DDevice9* nativeDevice = nullptr;
                    *parameters = originalParameters;
                    const HRESULT nativeResult = nativeFallback_->CreateDevice(
                        a, type, window, flags, parameters, &nativeDevice);
                    if (SUCCEEDED(nativeResult) && nativeDevice) {
                        (*device)->Release();
                        *device = nativeDevice;
                        real_->Release();
                        real_ = nativeFallback_;
                        nativeFallback_ = nullptr;
                        result = nativeResult;
                        tmoxr::log::Info("OpenXR startup failed; recreated a native D3D9 device for desktop-only play.");
                    }
                    else {
                        tmoxr::log::Warn("OpenXR startup failed and native D3D9 recreation also failed; retaining the existing desktop device. HRESULT=" +
                            std::to_string(static_cast<long>(nativeResult)) + ".");
                    }
                }
                InstallVideoMemoryHook(*device);
                return result;
            }

            InstallVideoMemoryHook(*device);
            const bool deviceHooksInstalled = InstallDeviceHooks(*device);
            // Before the stereo resources: TMVS swaps in its readable depth buffer while attaching.
            AttachVibrantShaders(*device);
            if (deviceHooksInstalled) {
                const HWND gameWindow = parameters->hDeviceWindow ? parameters->hDeviceWindow : window;
                LockGameWindowSize(gameWindow);
                if (CreateStereoResources(*device)) InitializeSettingsOverlay(*device, gameWindow);
            }
        } else {
            tmoxr::log::Error("IDirect3D9::CreateDevice failed: HRESULT=" + std::to_string(static_cast<long>(result)));
        }
        return result;
    }
private:
    IDirect3D9* real_;
    IDirect3D9* nativeFallback_ = nullptr;
    bool vrEnabled_ = true;
    std::atomic<ULONG> references_{1};
};
} // namespace

__declspec(dllexport) IDirect3D9* WINAPI Direct3DCreate9(UINT sdkVersion) {
    if (!IsTrackManiaGameProcess()) {
        LoadRealD3D9(false);
        IDirect3D9* real = g_create9 ? g_create9(sdkVersion) : nullptr;
        if (!real || !IsTrackManiaLauncherProcess()) return real;
        tmoxr::log::Initialize();
        LoadCameraSettings();
        OfferLargeAddressAwarePatch(true);
        tmoxr::log::Info("Applying the TMUF video-memory reporting fix to TmForeverLauncher.exe hardware detection.");
        return new D3D9Proxy(real, nullptr, false);
    }
    tmoxr::log::Initialize();
    const bool tmLoaderInjection =
        g_tmLoaderIatHookInstalled.load(std::memory_order_relaxed);
    if (tmLoaderInjection) {
        tmoxr::log::Info("Activated through TrackMania ModLoader injection; redirected the game's D3D9 imports to TMFOXR.dll.");
    }
    LoadCameraSettings();
    if (!tmLoaderInjection && OfferLargeAddressAwarePatch(false)) {
        // The loader chose the current process's 2 GB address-space policy
        // before TMFOXR was loaded. Keep this first launch safely desktop-only;
        // the newly patched executable takes effect on the next launch.
        LoadRealD3D9(false);
        IDirect3D9* real = g_create9 ? g_create9(sdkVersion) : nullptr;
        if (!real) return nullptr;
        tmoxr::log::Warn(
            "VR initialization skipped because the Large-Address-Aware patch requires a game restart.");
        return new D3D9Proxy(real, nullptr, false);
    }
    InstallVehicleVisibilityHook();
    if (g_cameraSettings.frustumCullingFix.load(std::memory_order_relaxed)) {
        InstallCullingFrustumHook();
    }
    LoadRealD3D9();
    if (!g_create9) return nullptr;
    IDirect3D9* real = nullptr;
    IDirect3D9* nativeFallback = nullptr;
    if (g_cameraSettings.d3d9On12.load(std::memory_order_relaxed) && g_create9On12) {
        D3D9ON12_ARGS arguments{};
        arguments.Enable9On12 = TRUE;
        real = g_create9On12(sdkVersion, &arguments, 1);
        if (real) {
            tmoxr::log::Info("Created the regular D3D9 game interface through Windows D3D9On12.");
            nativeFallback = g_create9(sdkVersion);
        }
        else tmoxr::log::Warn("Direct3DCreate9On12 failed; falling back to the native D3D9 runtime.");
    }
    if (!real) real = g_create9(sdkVersion);
    if (!real) { tmoxr::log::Error("Real Direct3DCreate9 returned null."); return nullptr; }
    tmoxr::log::Info("Direct3DCreate9 intercepted (SDK " + std::to_string(sdkVersion) + ").");
    return new D3D9Proxy(real, nativeFallback);
}

__declspec(dllexport) HRESULT WINAPI Direct3DCreate9Ex(UINT sdkVersion, IDirect3D9Ex** out) {
    if (!IsTrackManiaGameProcess()) {
        LoadRealD3D9(false);
        return g_create9Ex ? g_create9Ex(sdkVersion, out) : D3DERR_NOTAVAILABLE;
    }
    tmoxr::log::Initialize();
    LoadRealD3D9();
    if (!g_create9Ex) return D3DERR_NOTAVAILABLE;
    tmoxr::log::Warn("Direct3DCreate9Ex requested. This minimal build passes it through without interception.");
    return g_create9Ex(sdkVersion, out);
}

extern "C" __declspec(dllexport) void WINAPI D3DPERF_SetOptions(DWORD options) {
    LoadRealD3D9(IsTrackManiaGameProcess());
    if (g_perfSetOptions) g_perfSetOptions(options);
}

extern "C" __declspec(dllexport) DWORD WINAPI TMFOXR_GetInjectionStatus() {
    return g_tmLoaderInjectionStatus.load(std::memory_order_relaxed);
}

extern "C" __declspec(dllexport) void CALLBACK TMFOXR_PatchAfterExit(
    HWND, HINSTANCE, LPSTR, int) {
    const std::wstring target =
        ReadEnvironmentVariable(L"TMFOXR_PATCH_TARGET");
    const std::wstring parentText =
        ReadEnvironmentVariable(L"TMFOXR_PATCH_PARENT_PID");
    const bool silent =
        ReadEnvironmentVariable(L"TMFOXR_PATCH_SILENT") == L"1";

    if (target.empty()) {
        if (!silent) {
            MessageBoxW(
                nullptr,
                L"TMFOXR's deferred memory-fix helper did not receive the "
                L"TmForever.exe path.",
                L"TrackMania Forever OpenXR - memory fix failed",
                MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
        }
        return;
    }

    wchar_t* parseEnd = nullptr;
    const unsigned long parsedParent = parentText.empty()
        ? 0ul : std::wcstoul(parentText.c_str(), &parseEnd, 10);
    if (parsedParent != 0 && parseEnd && *parseEnd == L'\0') {
        HANDLE parent = OpenProcess(
            SYNCHRONIZE, FALSE, static_cast<DWORD>(parsedParent));
        if (parent) {
            WaitForSingleObject(parent, 60000);
            CloseHandle(parent);
        }
    }

    tmoxr::laa::PatchResult result{};
    for (int attempt = 0; attempt < 100; ++attempt) {
        result = tmoxr::laa::PatchExecutable(target);
        if (result.status == tmoxr::laa::PatchStatus::Patched ||
            result.status == tmoxr::laa::PatchStatus::AlreadyEnabled) {
            break;
        }
        if (result.windowsError != ERROR_SHARING_VIOLATION &&
            result.windowsError != ERROR_LOCK_VIOLATION) {
            break;
        }
        Sleep(100);
    }

    if (silent) return;
    if (result.status == tmoxr::laa::PatchStatus::Patched ||
        result.status == tmoxr::laa::PatchStatus::AlreadyEnabled) {
        MessageBoxW(
            nullptr,
            L"The memory compatibility fix was installed successfully. "
            L"Launch TrackMania again to use the new 4 GB address-space limit.\n\n"
            L"The original executable is preserved as "
            L"TmForever.exe.TMFOXR-backup.",
            L"TrackMania Forever OpenXR - memory fix installed",
            MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND);
        return;
    }

    const std::wstring failure =
        L"TMFOXR could not update TmForever.exe after the program closed.\n\n"
        L"Win32 error: " + std::to_wstring(result.windowsError) +
        L"\n\nThe TrackMania ModLoader installation can be used instead; its "
        L"game executable is already Large-Address-Aware.";
    MessageBoxW(
        nullptr, failure.c_str(),
        L"TrackMania Forever OpenXR - memory fix failed",
        MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
}

BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_tmfoxrModule = module;
        DisableThreadLibraryCalls(module);
        InstallDirectDrawResolverHook();
        InstallInjectedD3D9ImportHooks(module);
        if (IsTrackManiaGameProcess()) tmoxr::InstallVirtualJoypad();
    } else if (reason == DLL_PROCESS_DETACH && IsTrackManiaGameProcess()) {
        RemoveCullingFrustumHook();
        RemoveVehicleVisibilityHook();
        tmoxr::VrBridge::Instance().Shutdown();
    }
    return TRUE;
}
