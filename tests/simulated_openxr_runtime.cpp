// A 32-bit OpenXR runtime with a pretend headset and Touch controllers, so the
// mod can be tested in the real game without VR hardware. It is selected with
// XR_RUNTIME_JSON for one process only; see tests/simulated_headset.py, which
// poses the headset and controllers through shared memory and asks for
// pictures of what the headset would show.
//
// It implements only what src/vr_bridge.cpp calls.
#include <Windows.h>
#include <d3d11.h>
#include <dxgi.h>

#define XR_NO_PROTOTYPES
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <openxr/openxr_loader_negotiation.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <string>
#include <vector>

namespace {
// Shared with simulated_headset.py: keep both layouts the same.
struct Shared {
    uint32_t frames;           // xrEndFrame calls so far
    uint32_t layers;           // layers in the last frame
    uint32_t captureRequested; // bump to ask for a picture
    uint32_t captureDone;
    float head[7];             // position xyz, orientation xyzw
    float hands[2][7];         // aim poses, left then right
    float triggers[2];
    float grips[2];
    float sticks[2][2];
    uint32_t buttons;          // A, B, X, Y, menu, left stick, right stick
    uint32_t handsTracked;
    wchar_t capturePath[260];  // raw BGRA, kView x kView
};
Shared* g_shared = nullptr;

constexpr uint32_t kView = 1024;
constexpr float kHalfFov = 0.7853982f;
constexpr float kHalfEyeDistance = 0.032f;
constexpr float kCaptureSpan = 0.5f;  // part of the view a picture shows

struct Swapchain {
    XrSwapchainCreateInfo info{};
    std::vector<ID3D11Texture2D*> images;
    uint32_t next = 0;
    std::deque<uint32_t> acquired;
    uint32_t released = 0;
};
struct Space { int hand = -1; };

ID3D11Device* g_device = nullptr;
ID3D11DeviceContext* g_context = nullptr;
std::map<XrPath, std::string> g_paths;
std::map<XrAction, std::string> g_bindings;  // Touch controller input path per action
uint64_t g_nextHandle = 1;
std::deque<XrSessionState> g_events;
bool g_profileEvent = false;

template <typename T> T Handle(uint64_t value) { return (T)(value); }

XrVector3f Rotate(const XrQuaternionf& q, const XrVector3f& v) {
    const XrVector3f t{2 * (q.y * v.z - q.z * v.y), 2 * (q.z * v.x - q.x * v.z), 2 * (q.x * v.y - q.y * v.x)};
    return {v.x + q.w * t.x + q.y * t.z - q.z * t.y, v.y + q.w * t.y + q.z * t.x - q.x * t.z,
            v.z + q.w * t.z + q.x * t.y - q.y * t.x};
}
XrQuaternionf Conjugate(const XrQuaternionf& q) { return {-q.x, -q.y, -q.z, q.w}; }
XrPosef Pose(const float (&v)[7]) { return {{v[3], v[4], v[5], v[6]}, {v[0], v[1], v[2]}}; }

XrPosef EyePose(int eye) {
    XrPosef pose = Pose(g_shared->head);
    const XrVector3f offset = Rotate(pose.orientation, {eye ? kHalfEyeDistance : -kHalfEyeDistance, 0, 0});
    pose.position = {pose.position.x + offset.x, pose.position.y + offset.y, pose.position.z + offset.z};
    return pose;
}

struct Picture {
    uint32_t width = 0, height = 0;
    bool srgb = false;
    std::vector<uint8_t> pixels;
    // Linear BGRA; false outside the image rectangle's 0..1 range.
    bool Sample(const XrRect2Di& rect, float u, float v, float (&out)[4]) const {
        if (u < 0 || v < 0 || u >= 1 || v >= 1 || pixels.empty()) return false;
        const uint32_t x = rect.offset.x + static_cast<uint32_t>(u * rect.extent.width);
        const uint32_t y = rect.offset.y + static_cast<uint32_t>(v * rect.extent.height);
        const uint8_t* p = &pixels[(std::min(y, height - 1) * width + std::min(x, width - 1)) * 4];
        for (int c = 0; c < 4; ++c) {
            const float value = p[c] / 255.0f;
            out[c] = srgb && c < 3 ? std::pow(value, 2.2f) : value;
        }
        return true;
    }
};

Picture ReadSwapchain(XrSwapchain handle) {
    const auto& chain = *reinterpret_cast<Swapchain*>((uintptr_t)handle);
    ID3D11Texture2D* source = chain.images[chain.released];
    D3D11_TEXTURE2D_DESC description{};
    source->GetDesc(&description);
    Picture picture;
    picture.width = description.Width;
    picture.height = description.Height;
    picture.srgb = description.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    description.Usage = D3D11_USAGE_STAGING;
    description.BindFlags = 0;
    description.MiscFlags = 0;
    description.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* staging = nullptr;
    if (FAILED(g_device->CreateTexture2D(&description, nullptr, &staging))) return picture;
    g_context->CopyResource(staging, source);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (SUCCEEDED(g_context->Map(staging, 0, D3D11_MAP_READ, 0, &mapped))) {
        picture.pixels.resize(picture.width * picture.height * 4);
        for (uint32_t y = 0; y < picture.height; ++y) {
            std::memcpy(&picture.pixels[y * picture.width * 4],
                        static_cast<uint8_t*>(mapped.pData) + y * mapped.RowPitch, picture.width * 4);
        }
        g_context->Unmap(staging, 0);
    }
    staging->Release();
    return picture;
}

// Composites the frame's layers for the left eye, as a real runtime would.
void Capture(const XrFrameEndInfo& frame) {
    std::vector<float> image(kView * kView * 4, 0.0f);
    const XrPosef eye = EyePose(0);
    for (uint32_t index = 0; index < frame.layerCount; ++index) {
        const auto* base = frame.layers[index];
        const bool projection = base->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION;
        const auto* quad = reinterpret_cast<const XrCompositionLayerQuad*>(base);
        const XrSwapchainSubImage subImage = projection
            ? reinterpret_cast<const XrCompositionLayerProjection*>(base)->views[0].subImage : quad->subImage;
        const Picture picture = ReadSwapchain(subImage.swapchain);
        XrVector3f origin{};
        XrQuaternionf inverse{};
        if (!projection) {
            inverse = Conjugate(quad->pose.orientation);
            origin = Rotate(inverse, {eye.position.x - quad->pose.position.x, eye.position.y - quad->pose.position.y,
                                      eye.position.z - quad->pose.position.z});
        }
        for (uint32_t y = 0; y < kView; ++y) {
            for (uint32_t x = 0; x < kView; ++x) {
                // The middle of the view, enlarged: the UI screen fills most of it.
                float u = 0.5f + ((x + 0.5f) / kView - 0.5f) * kCaptureSpan;
                float v = 0.5f + ((y + 0.5f) / kView - 0.5f) * kCaptureSpan;
                if (!projection) {
                    const float tangent = std::tan(kHalfFov);
                    const XrVector3f ray = Rotate(inverse, Rotate(eye.orientation,
                        {(u * 2 - 1) * tangent, (1 - v * 2) * tangent, -1.0f}));
                    if (origin.z <= 0 || ray.z >= 0) continue;  // quads show their front only
                    const float distance = -origin.z / ray.z;
                    u = (origin.x + ray.x * distance) / quad->size.width + 0.5f;
                    v = 0.5f - (origin.y + ray.y * distance) / quad->size.height;
                }
                float color[4];
                if (!picture.Sample(subImage.imageRect, u, v, color)) continue;
                const float keep = projection ? 0.0f : 1.0f - color[3];
                float* target = &image[(y * kView + x) * 4];
                for (int c = 0; c < 3; ++c) target[c] = target[c] * keep + color[c];
            }
        }
    }
    std::vector<uint8_t> output(image.size());
    for (size_t i = 0; i < image.size(); ++i) {
        output[i] = i % 4 == 3 ? 255
            : static_cast<uint8_t>(std::pow(std::clamp(image[i], 0.0f, 1.0f), 1 / 2.2f) * 255.0f + 0.5f);
    }
    if (FILE* file = _wfopen(g_shared->capturePath, L"wb")) {
        std::fwrite(output.data(), 1, output.size(), file);
        std::fclose(file);
    }
}

template <typename T>
XrResult Enumerate(const std::vector<T>& values, uint32_t capacity, uint32_t* count, T* out) {
    *count = static_cast<uint32_t>(values.size());
    if (!capacity) return XR_SUCCESS;
    if (capacity < values.size()) return XR_ERROR_SIZE_INSUFFICIENT;
    std::copy(values.begin(), values.end(), out);
    return XR_SUCCESS;
}

XrResult XRAPI_CALL EnumerateExtensions(const char*, uint32_t capacity, uint32_t* count, XrExtensionProperties* out) {
    XrExtensionProperties extension{XR_TYPE_EXTENSION_PROPERTIES};
    std::strcpy(extension.extensionName, XR_KHR_D3D11_ENABLE_EXTENSION_NAME);
    extension.extensionVersion = 1;
    return Enumerate(std::vector{extension}, capacity, count, out);
}
XrResult XRAPI_CALL CreateInstance(const XrInstanceCreateInfo*, XrInstance* out) {
    const HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Shared),
                                              L"Local\\TMFOXR-simulated-headset");
    const bool existed = GetLastError() == ERROR_ALREADY_EXISTS;
    g_shared = mapping ? static_cast<Shared*>(MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Shared))) : nullptr;
    if (!g_shared) return XR_ERROR_RUNTIME_FAILURE;
    if (!existed) {
        g_shared->head[6] = 1;
        for (auto& hand : g_shared->hands) hand[6] = 1;
    }
    *out = Handle<XrInstance>(g_nextHandle++);
    return XR_SUCCESS;
}
XrResult XRAPI_CALL DestroyInstance(XrInstance) { return XR_SUCCESS; }
XrResult XRAPI_CALL GetInstanceProperties(XrInstance, XrInstanceProperties* out) {
    out->runtimeVersion = XR_MAKE_VERSION(1, 0, 0);
    std::strcpy(out->runtimeName, "TMFOXR simulated headset");
    return XR_SUCCESS;
}
XrResult XRAPI_CALL GetSystem(XrInstance, const XrSystemGetInfo*, XrSystemId* out) { *out = 1; return XR_SUCCESS; }
XrResult XRAPI_CALL GetRequirements(XrInstance, XrSystemId, XrGraphicsRequirementsD3D11KHR* out) {
    IDXGIFactory1* factory = nullptr;
    IDXGIAdapter1* adapter = nullptr;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return XR_ERROR_RUNTIME_FAILURE;
    if (SUCCEEDED(factory->EnumAdapters1(0, &adapter))) {
        DXGI_ADAPTER_DESC1 description{};
        adapter->GetDesc1(&description);
        out->adapterLuid = description.AdapterLuid;
        adapter->Release();
    }
    factory->Release();
    out->minFeatureLevel = D3D_FEATURE_LEVEL_11_0;
    return XR_SUCCESS;
}
XrResult XRAPI_CALL CreateSession(XrInstance, const XrSessionCreateInfo* info, XrSession* out) {
    const auto* binding = static_cast<const XrGraphicsBindingD3D11KHR*>(info->next);
    g_device = binding->device;
    g_device->GetImmediateContext(&g_context);
    g_events = {XR_SESSION_STATE_IDLE, XR_SESSION_STATE_READY};
    *out = Handle<XrSession>(g_nextHandle++);
    return XR_SUCCESS;
}
XrResult XRAPI_CALL DestroySession(XrSession) {
    if (g_context) g_context->Release();
    g_context = nullptr;
    return XR_SUCCESS;
}
XrResult XRAPI_CALL PollEvent(XrInstance, XrEventDataBuffer* out) {
    if (!g_events.empty()) {
        auto* changed = reinterpret_cast<XrEventDataSessionStateChanged*>(out);
        *changed = {XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED};
        changed->state = g_events.front();
        g_events.pop_front();
        return XR_SUCCESS;
    }
    if (g_profileEvent) {
        g_profileEvent = false;
        out->type = XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED;
        return XR_SUCCESS;
    }
    return XR_EVENT_UNAVAILABLE;
}
XrResult XRAPI_CALL BeginSession(XrSession, const XrSessionBeginInfo*) {
    g_events = {XR_SESSION_STATE_SYNCHRONIZED, XR_SESSION_STATE_VISIBLE, XR_SESSION_STATE_FOCUSED};
    g_profileEvent = true;
    return XR_SUCCESS;
}
XrResult XRAPI_CALL EndSession(XrSession) { return XR_SUCCESS; }
XrResult XRAPI_CALL CreateReferenceSpace(XrSession, const XrReferenceSpaceCreateInfo*, XrSpace* out) {
    *out = Handle<XrSpace>(reinterpret_cast<uintptr_t>(new Space));
    return XR_SUCCESS;
}
XrResult XRAPI_CALL CreateActionSpace(XrSession, const XrActionSpaceCreateInfo* info, XrSpace* out) {
    auto* space = new Space;
    const std::string& path = g_bindings[info->action];
    if (path == "/user/hand/left/input/aim/pose") space->hand = 0;
    if (path == "/user/hand/right/input/aim/pose") space->hand = 1;
    *out = Handle<XrSpace>(reinterpret_cast<uintptr_t>(space));
    return XR_SUCCESS;
}
XrResult XRAPI_CALL LocateSpace(XrSpace space, XrSpace, XrTime, XrSpaceLocation* out) {
    const int hand = reinterpret_cast<Space*>((uintptr_t)space)->hand;
    out->locationFlags = 0;
    if (hand < 0 || !g_shared->handsTracked) return XR_SUCCESS;
    out->locationFlags = XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT |
        XR_SPACE_LOCATION_POSITION_TRACKED_BIT | XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT;
    out->pose = Pose(g_shared->hands[hand]);
    return XR_SUCCESS;
}
XrResult XRAPI_CALL DestroySpace(XrSpace) { return XR_SUCCESS; }
XrResult XRAPI_CALL EnumerateViews(XrInstance, XrSystemId, XrViewConfigurationType, uint32_t capacity,
                                   uint32_t* count, XrViewConfigurationView* out) {
    XrViewConfigurationView view{XR_TYPE_VIEW_CONFIGURATION_VIEW, nullptr, kView, kView, kView, kView, 1, 1};
    return Enumerate(std::vector{view, view}, capacity, count, out);
}
XrTime Now() {
    LARGE_INTEGER counter, frequency;
    QueryPerformanceCounter(&counter);
    QueryPerformanceFrequency(&frequency);
    return static_cast<XrTime>(static_cast<double>(counter.QuadPart) * 1e9 / static_cast<double>(frequency.QuadPart));
}
XrResult XRAPI_CALL WaitFrame(XrSession, const XrFrameWaitInfo*, XrFrameState* out) {
    constexpr XrTime period = 13888889;  // 72 Hz
    static XrTime next = 0;
    if (next - Now() > 1000000) Sleep(static_cast<DWORD>((next - Now()) / 1000000));
    next = std::max(next, Now()) + period;
    out->predictedDisplayTime = next;
    out->predictedDisplayPeriod = period;
    out->shouldRender = XR_TRUE;
    return XR_SUCCESS;
}
XrResult XRAPI_CALL BeginFrame(XrSession, const XrFrameBeginInfo*) { return XR_SUCCESS; }
XrResult XRAPI_CALL EndFrame(XrSession, const XrFrameEndInfo* info) {
    ++g_shared->frames;
    g_shared->layers = info->layerCount;
    const uint32_t requested = g_shared->captureRequested;
    if (requested != g_shared->captureDone) {
        Capture(*info);
        g_shared->captureDone = requested;
    }
    return XR_SUCCESS;
}
XrResult XRAPI_CALL LocateViews(XrSession, const XrViewLocateInfo*, XrViewState* state, uint32_t capacity,
                                uint32_t* count, XrView* out) {
    state->viewStateFlags = XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT;
    *count = 2;
    for (uint32_t eye = 0; eye < 2 && eye < capacity; ++eye) {
        out[eye].pose = EyePose(static_cast<int>(eye));
        out[eye].fov = {-kHalfFov, kHalfFov, kHalfFov, -kHalfFov};
    }
    return XR_SUCCESS;
}
XrResult XRAPI_CALL EnumerateFormats(XrSession, uint32_t capacity, uint32_t* count, int64_t* out) {
    return Enumerate(std::vector<int64_t>{DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, DXGI_FORMAT_B8G8R8A8_UNORM}, capacity, count, out);
}
XrResult XRAPI_CALL CreateSwapchain(XrSession, const XrSwapchainCreateInfo* info, XrSwapchain* out) {
    auto* chain = new Swapchain;
    chain->info = *info;
    D3D11_TEXTURE2D_DESC description{info->width, info->height, 1, 1, static_cast<DXGI_FORMAT>(info->format), {1, 0},
        D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};
    for (int image = 0; image < 3; ++image) {
        ID3D11Texture2D* texture = nullptr;
        if (FAILED(g_device->CreateTexture2D(&description, nullptr, &texture))) return XR_ERROR_RUNTIME_FAILURE;
        chain->images.push_back(texture);
    }
    *out = Handle<XrSwapchain>(reinterpret_cast<uintptr_t>(chain));
    return XR_SUCCESS;
}
Swapchain& Chain(XrSwapchain handle) { return *reinterpret_cast<Swapchain*>((uintptr_t)handle); }
XrResult XRAPI_CALL DestroySwapchain(XrSwapchain handle) {
    for (auto* image : Chain(handle).images) image->Release();
    delete &Chain(handle);
    return XR_SUCCESS;
}
XrResult XRAPI_CALL EnumerateImages(XrSwapchain handle, uint32_t capacity, uint32_t* count,
                                    XrSwapchainImageBaseHeader* out) {
    const auto& images = Chain(handle).images;
    *count = static_cast<uint32_t>(images.size());
    for (uint32_t index = 0; index < capacity && index < images.size(); ++index) {
        reinterpret_cast<XrSwapchainImageD3D11KHR*>(out)[index].texture = images[index];
    }
    return XR_SUCCESS;
}
XrResult XRAPI_CALL AcquireImage(XrSwapchain handle, const XrSwapchainImageAcquireInfo*, uint32_t* index) {
    auto& chain = Chain(handle);
    *index = chain.next;
    chain.next = (chain.next + 1) % chain.images.size();
    chain.acquired.push_back(*index);
    return XR_SUCCESS;
}
XrResult XRAPI_CALL WaitImage(XrSwapchain, const XrSwapchainImageWaitInfo*) { return XR_SUCCESS; }
XrResult XRAPI_CALL ReleaseImage(XrSwapchain handle, const XrSwapchainImageReleaseInfo*) {
    auto& chain = Chain(handle);
    if (chain.acquired.empty()) return XR_ERROR_CALL_ORDER_INVALID;
    chain.released = chain.acquired.front();
    chain.acquired.pop_front();
    return XR_SUCCESS;
}

XrResult XRAPI_CALL StringToPath(XrInstance, const char* text, XrPath* out) {
    for (const auto& [path, name] : g_paths) {
        if (name == text) { *out = path; return XR_SUCCESS; }
    }
    *out = g_paths.size() + 1;
    g_paths[*out] = text;
    return XR_SUCCESS;
}
XrResult XRAPI_CALL PathToString(XrInstance, XrPath path, uint32_t capacity, uint32_t* count, char* out) {
    const std::string& name = g_paths[path];
    *count = static_cast<uint32_t>(name.size() + 1);
    if (capacity >= *count) std::strcpy(out, name.c_str());
    return XR_SUCCESS;
}
XrResult XRAPI_CALL CreateActionSet(XrInstance, const XrActionSetCreateInfo*, XrActionSet* out) {
    *out = Handle<XrActionSet>(g_nextHandle++);
    return XR_SUCCESS;
}
XrResult XRAPI_CALL CreateAction(XrActionSet, const XrActionCreateInfo*, XrAction* out) {
    *out = Handle<XrAction>(g_nextHandle++);
    return XR_SUCCESS;
}
XrResult XRAPI_CALL SuggestBindings(XrInstance, const XrInteractionProfileSuggestedBinding* info) {
    if (g_paths[info->interactionProfile] != "/interaction_profiles/oculus/touch_controller") return XR_SUCCESS;
    for (uint32_t index = 0; index < info->countSuggestedBindings; ++index) {
        g_bindings[info->suggestedBindings[index].action] = g_paths[info->suggestedBindings[index].binding];
    }
    return XR_SUCCESS;
}
XrResult XRAPI_CALL AttachActionSets(XrSession, const XrSessionActionSetsAttachInfo*) { return XR_SUCCESS; }
XrResult XRAPI_CALL SyncActions(XrSession, const XrActionsSyncInfo*) { return XR_SUCCESS; }
XrResult XRAPI_CALL GetBoolean(XrSession, const XrActionStateGetInfo* info, XrActionStateBoolean* out) {
    static const char* const names[] = {
        "/user/hand/right/input/a/click", "/user/hand/right/input/b/click", "/user/hand/left/input/x/click",
        "/user/hand/left/input/y/click", "/user/hand/left/input/menu/click",
        "/user/hand/left/input/thumbstick/click", "/user/hand/right/input/thumbstick/click"};
    out->isActive = g_shared->handsTracked != 0;
    out->currentState = XR_FALSE;
    for (uint32_t bit = 0; bit < std::size(names); ++bit) {
        if (g_bindings[info->action] == names[bit]) out->currentState = (g_shared->buttons >> bit) & 1u;
    }
    return XR_SUCCESS;
}
XrResult XRAPI_CALL GetFloat(XrSession, const XrActionStateGetInfo* info, XrActionStateFloat* out) {
    const std::string& path = g_bindings[info->action];
    const int hand = path.find("/right/") != std::string::npos;
    out->isActive = g_shared->handsTracked != 0;
    out->currentState = path.find("trigger") != std::string::npos ? g_shared->triggers[hand] : g_shared->grips[hand];
    return XR_SUCCESS;
}
XrResult XRAPI_CALL GetVector2f(XrSession, const XrActionStateGetInfo* info, XrActionStateVector2f* out) {
    const int hand = g_bindings[info->action].find("/right/") != std::string::npos;
    out->isActive = g_shared->handsTracked != 0;
    out->currentState = {g_shared->sticks[hand][0], g_shared->sticks[hand][1]};
    return XR_SUCCESS;
}
XrResult XRAPI_CALL GetProfile(XrSession, XrPath, XrInteractionProfileState* out) {
    return StringToPath(XR_NULL_HANDLE, "/interaction_profiles/oculus/touch_controller", &out->interactionProfile);
}

XrResult XRAPI_CALL GetProc(XrInstance, const char* name, PFN_xrVoidFunction* out) {
    static const std::map<std::string, PFN_xrVoidFunction> functions{
#define ENTRY(xr, function) {xr, reinterpret_cast<PFN_xrVoidFunction>(&function)}
        ENTRY("xrGetInstanceProcAddr", GetProc),
        ENTRY("xrEnumerateInstanceExtensionProperties", EnumerateExtensions),
        ENTRY("xrCreateInstance", CreateInstance), ENTRY("xrDestroyInstance", DestroyInstance),
        ENTRY("xrGetInstanceProperties", GetInstanceProperties), ENTRY("xrGetSystem", GetSystem),
        ENTRY("xrGetD3D11GraphicsRequirementsKHR", GetRequirements),
        ENTRY("xrCreateSession", CreateSession), ENTRY("xrDestroySession", DestroySession),
        ENTRY("xrPollEvent", PollEvent), ENTRY("xrBeginSession", BeginSession), ENTRY("xrEndSession", EndSession),
        ENTRY("xrCreateReferenceSpace", CreateReferenceSpace), ENTRY("xrDestroySpace", DestroySpace),
        ENTRY("xrCreateActionSpace", CreateActionSpace), ENTRY("xrLocateSpace", LocateSpace),
        ENTRY("xrEnumerateViewConfigurationViews", EnumerateViews),
        ENTRY("xrWaitFrame", WaitFrame), ENTRY("xrBeginFrame", BeginFrame), ENTRY("xrEndFrame", EndFrame),
        ENTRY("xrLocateViews", LocateViews), ENTRY("xrEnumerateSwapchainFormats", EnumerateFormats),
        ENTRY("xrCreateSwapchain", CreateSwapchain), ENTRY("xrDestroySwapchain", DestroySwapchain),
        ENTRY("xrEnumerateSwapchainImages", EnumerateImages), ENTRY("xrAcquireSwapchainImage", AcquireImage),
        ENTRY("xrWaitSwapchainImage", WaitImage), ENTRY("xrReleaseSwapchainImage", ReleaseImage),
        ENTRY("xrStringToPath", StringToPath), ENTRY("xrPathToString", PathToString),
        ENTRY("xrCreateActionSet", CreateActionSet), ENTRY("xrCreateAction", CreateAction),
        ENTRY("xrSuggestInteractionProfileBindings", SuggestBindings),
        ENTRY("xrAttachSessionActionSets", AttachActionSets), ENTRY("xrSyncActions", SyncActions),
        ENTRY("xrGetActionStateBoolean", GetBoolean), ENTRY("xrGetActionStateFloat", GetFloat),
        ENTRY("xrGetActionStateVector2f", GetVector2f), ENTRY("xrGetCurrentInteractionProfile", GetProfile),
#undef ENTRY
    };
    const auto found = functions.find(name);
    *out = found == functions.end() ? nullptr : found->second;
    return *out ? XR_SUCCESS : XR_ERROR_FUNCTION_UNSUPPORTED;
}
} // namespace

extern "C" XrResult XRAPI_CALL xrNegotiateLoaderRuntimeInterface(const XrNegotiateLoaderInfo*,
                                                                XrNegotiateRuntimeRequest* request) {
#pragma comment(linker, "/EXPORT:xrNegotiateLoaderRuntimeInterface=_xrNegotiateLoaderRuntimeInterface@8")
    request->runtimeInterfaceVersion = XR_CURRENT_LOADER_RUNTIME_VERSION;
    request->runtimeApiVersion = XR_CURRENT_API_VERSION;
    request->getInstanceProcAddr = &GetProc;
    return XR_SUCCESS;
}
