#pragma once

#include <d3d9.h>
#include <cstdint>

namespace tmoxr {
struct HeadPose {
    float position[3]{};
    float orientation[4]{0.0f, 0.0f, 0.0f, 1.0f};
    uint64_t sample = 0;
};

struct EyeRenderConfiguration {
    uint32_t width = 0;
    uint32_t height = 0;
    float angleLeft = 0.0f;
    float angleRight = 0.0f;
    float angleDown = 0.0f;
    float angleUp = 0.0f;
};

struct RenderConfiguration {
    EyeRenderConfiguration eyes[2]{};
    uint64_t sample = 0;
};

// Where a laser pointer may act on the headset's UI screen this frame, in 0..1
// screen coordinates (x right, y down).
struct UiPointerRegion {
    bool enabled = false;
    float left = 0.0f;
    float top = 0.0f;
    float right = 1.0f;
    float bottom = 1.0f;
};

struct UiPointer {
    bool active = false;    // a controller points at the enabled region
    float x = 0.0f;         // 0..1 across the UI screen
    float y = 0.0f;         // 0..1 down the UI screen
    bool pressed = false;   // the trigger pulled on the region is still held
    uint32_t presses = 0;   // counts trigger pulls, so a quick one is not missed
};

class VrBridge {
public:
    static VrBridge& Instance();
    void OnDeviceCreated(IDirect3DDevice9* device, const D3DPRESENT_PARAMETERS& parameters);
    bool TryInitialize();
    void OnBeginScene();
    void OnBeforePresent(IDirect3DDevice9* device);
    void OnBeforeReset();
    void OnTransform(D3DTRANSFORMSTATETYPE state, const D3DMATRIX& matrix);
    void OnGameProjection(const D3DMATRIX& matrix);
    void OnRenderTarget(IDirect3DSurface9* surface);
    void OnDraw(bool indexed);
    void SetLeftEyeSurface(IDirect3DSurface9* surface, HANDLE sharedHandle = nullptr,
                           uint32_t sourceX = 0);
    void SetRightEyeSurface(IDirect3DSurface9* surface, HANDLE sharedHandle = nullptr,
                            uint32_t sourceX = 0);
    void SetUiSurface(IDirect3DSurface9* surface, HANDLE sharedHandle = nullptr);
    bool GetHeadPose(HeadPose& pose);
    bool GetRenderConfiguration(RenderConfiguration& configuration);
    // The region applies from the next OnBeginScene, which updates the pointer.
    void SetUiPointerRegion(const UiPointerRegion& region);
    UiPointer GetUiPointer();
    void SetRecenterOnTrackingJump(bool enabled);
    void SetVerboseDiagnostics(bool enabled);
    void Shutdown();

private:
    VrBridge() = default;
    ~VrBridge();
    VrBridge(const VrBridge&) = delete;
    VrBridge& operator=(const VrBridge&) = delete;
    struct Impl;
    Impl* impl_ = nullptr;
};
} // namespace tmoxr
