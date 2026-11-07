// OpenXR on ReGPU's D3D12 device (vr.h). Functions come through xrGetInstanceProcAddr from the loader DLL
// beside the executable, so nothing links against it.
#include "vr/vr.h"

#include <windows.h>
#include <d3d12.h>
#include <unknwn.h>

#define XR_USE_GRAPHICS_API_D3D12
#define XR_USE_PLATFORM_WIN32
#define XR_NO_PROTOTYPES
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

#include <regpu/regpu.h>

#include "log.h"

namespace vr
{
namespace
{
PFN_xrGetInstanceProcAddr g_gipa = nullptr;
XrInstance g_instance = XR_NULL_HANDLE;
XrSystemId g_system = XR_NULL_SYSTEM_ID;
XrSession g_session = XR_NULL_HANDLE;
XrSpace g_space = XR_NULL_HANDLE;
XrSessionState g_state = XR_SESSION_STATE_UNKNOWN;
bool g_running = false, g_frameBegun = false, g_shouldRender = false;
XrTime g_displayTime = 0;
XrDuration g_displayPeriod = 0;
uint32_t g_eyeW = 0, g_eyeH = 0;
bool g_enabled = false;
LUID g_luid{};
bool g_haveLuid = false;

struct Swapchain
{
    XrSwapchain handle = XR_NULL_HANDLE;
    std::vector<XrSwapchainImageD3D12KHR> images;
    uint32_t index = 0;
    bool acquired = false;
};
Swapchain g_swapchains[2];
XrView g_xrViews[2]{};
Views g_views;
std::atomic<bool> g_recentre{ true };
XrPosef g_origin{ { 0, 0, 0, 1 }, { 0, 0, 0 } };
std::mutex g_headMutex;
float g_head[9] = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };
bool g_headValid = false;
std::atomic<uint64_t> g_submitted{ 0 };

// Where the renderer's thread spends a frame in the runtime (logged every 5 seconds).
struct LoopTimes
{
    using Clock = std::chrono::steady_clock;
    double acquire = 0, release = 0, end = 0, wait = 0, begin = 0, locate = 0, worstEnd = 0, worstWait = 0;
    uint64_t frames = 0;
    Clock::time_point last = Clock::now();
} g_loop;
double g_lastWaitMs = 0;
double MsSince(LoopTimes::Clock::time_point t)
{
    return std::chrono::duration<double, std::milli>(LoopTimes::Clock::now() - t).count();
}

#define XR_FUNCTIONS(X)                                                                                                     \
    X(xrGetSystem) X(xrGetSystemProperties) X(xrEnumerateViewConfigurationViews) X(xrCreateSession)                          \
    X(xrCreateReferenceSpace) X(xrEnumerateSwapchainFormats) X(xrCreateSwapchain) X(xrEnumerateSwapchainImages)              \
    X(xrPollEvent) X(xrBeginSession) X(xrEndSession) X(xrWaitFrame) X(xrBeginFrame) X(xrEndFrame) X(xrLocateViews)           \
    X(xrAcquireSwapchainImage) X(xrWaitSwapchainImage) X(xrReleaseSwapchainImage) X(xrGetD3D12GraphicsRequirementsKHR)       \
    X(xrResultToString)
#define XR_DECLARE(name) PFN_##name p##name = nullptr;
XR_FUNCTIONS(XR_DECLARE)

const char* ResultName(XrResult r)
{
    static thread_local char text[XR_MAX_RESULT_STRING_SIZE];
    text[0] = 0;
    if (pxrResultToString && g_instance)
        pxrResultToString(g_instance, r, text);
    if (!text[0])
        snprintf(text, sizeof(text), "%d", int(r));
    return text;
}

bool Ok(XrResult r, const char* what)
{
    if (XR_SUCCEEDED(r))
        return true;
    Log("vr: %s failed: %s", what, ResultName(r));
    return false;
}

XrQuaternionf Conjugate(XrQuaternionf q) { return { -q.x, -q.y, -q.z, q.w }; }
XrQuaternionf Multiply(XrQuaternionf a, XrQuaternionf b)
{
    return { a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
        a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z };
}
XrVector3f Rotate(XrQuaternionf q, XrVector3f v)
{
    const XrVector3f u{ q.x, q.y, q.z };
    const XrVector3f t{ 2 * (u.y * v.z - u.z * v.y), 2 * (u.z * v.x - u.x * v.z), 2 * (u.x * v.y - u.y * v.x) };
    return { v.x + q.w * t.x + (u.y * t.z - u.z * t.y), v.y + q.w * t.y + (u.z * t.x - u.x * t.z), v.z + q.w * t.z + (u.x * t.y - u.y * t.x) };
}
void ToEye(const XrView& view, Eye& eye)
{
    // The eye relative to the seat (g_origin: the head at the last recentre, yaw only).
    const XrQuaternionf inv = Conjugate(g_origin.orientation);
    const XrQuaternionf q = Multiply(inv, view.pose.orientation);
    const XrVector3f d{ view.pose.position.x - g_origin.position.x, view.pose.position.y - g_origin.position.y, view.pose.position.z - g_origin.position.z };
    const XrVector3f p = Rotate(inv, d);
    const XrVector3f x = Rotate(q, { 1, 0, 0 }), y = Rotate(q, { 0, 1, 0 }), z = Rotate(q, { 0, 0, 1 });
    const float r[9] = { x.x, y.x, z.x, x.y, y.y, z.y, x.z, y.z, z.z };
    memcpy(eye.rotation, r, sizeof(r));
    eye.position[0] = p.x, eye.position[1] = p.y, eye.position[2] = p.z;
    eye.tanLeft = std::tan(view.fov.angleLeft);
    eye.tanRight = std::tan(view.fov.angleRight);
    eye.tanUp = std::tan(view.fov.angleUp);
    eye.tanDown = std::tan(view.fov.angleDown);
}

void DefaultViews()
{
    // Before the session runs: two forward eyes with a plain field of view.
    for (int i = 0; i < 2; i++)
    {
        Eye& e = g_views.eye[i];
        const float r[9] = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };
        memcpy(e.rotation, r, sizeof(r));
        e.position[0] = i ? 0.032f : -0.032f, e.position[1] = e.position[2] = 0;
        e.tanLeft = -1, e.tanRight = 1, e.tanUp = 1, e.tanDown = -1;
    }
    g_views.serial = 1;
}

void LocateViews()
{
    XrViewLocateInfo info{ XR_TYPE_VIEW_LOCATE_INFO };
    info.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    info.displayTime = g_displayTime;
    info.space = g_space;
    XrViewState state{ XR_TYPE_VIEW_STATE };
    uint32_t count = 0;
    g_xrViews[0].type = g_xrViews[1].type = XR_TYPE_VIEW;
    if (!XR_SUCCEEDED(pxrLocateViews(g_session, &info, &state, 2, &count, g_xrViews)) || count != 2)
        return;
    if (!(state.viewStateFlags & XR_VIEW_STATE_POSITION_VALID_BIT) || !(state.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT))
        return;
    if (g_recentre.exchange(false))
    {
        // The seat: midway between the eyes, its yaw the head's.
        const XrVector3f a = g_xrViews[0].pose.position, b = g_xrViews[1].pose.position;
        g_origin.position = { (a.x + b.x) / 2, (a.y + b.y) / 2, (a.z + b.z) / 2 };
        const XrVector3f f = Rotate(g_xrViews[0].pose.orientation, { 0, 0, -1 });
        const float yaw = std::atan2(-f.x, -f.z);
        g_origin.orientation = { 0, std::sin(yaw / 2), 0, std::cos(yaw / 2) };
        Log("vr: seat at %.3f %.3f %.3f, yaw %.1f", g_origin.position.x, g_origin.position.y, g_origin.position.z, yaw * 57.29578f);
    }
    ToEye(g_xrViews[0], g_views.eye[0]);
    ToEye(g_xrViews[1], g_views.eye[1]);
    if (static bool logged = false; !logged)
    {
        logged = true;
        for (int i = 0; i < 2; i++)
            Log("vr: eye %d tangents left %.4f right %.4f up %.4f down %.4f, at %.4f %.4f %.4f", i, g_views.eye[i].tanLeft, g_views.eye[i].tanRight, g_views.eye[i].tanUp, g_views.eye[i].tanDown,
                g_views.eye[i].position[0], g_views.eye[i].position[1], g_views.eye[i].position[2]);
    }
    g_views.serial++;
    {
        // The head: halfway between the eyes' orientations (canted panels turn each eye outward).
        const XrQuaternionf inv = Conjugate(g_origin.orientation);
        const XrQuaternionf a = Multiply(inv, g_xrViews[0].pose.orientation), b = Multiply(inv, g_xrViews[1].pose.orientation);
        const float sign = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w < 0 ? -1.0f : 1.0f;
        XrQuaternionf q{ a.x + sign * b.x, a.y + sign * b.y, a.z + sign * b.z, a.w + sign * b.w };
        const float n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
        q.x /= n, q.y /= n, q.z /= n, q.w /= n;
        const XrVector3f x = Rotate(q, { 1, 0, 0 }), y = Rotate(q, { 0, 1, 0 }), z = Rotate(q, { 0, 0, 1 });
        std::lock_guard lock(g_headMutex);
        const float r[9] = { x.x, y.x, z.x, x.y, y.y, z.y, x.z, y.z, z.z };
        memcpy(g_head, r, sizeof(r));
        g_headValid = true;
    }
}

void PollEvents()
{
    XrEventDataBuffer e{ XR_TYPE_EVENT_DATA_BUFFER };
    while (pxrPollEvent(g_instance, &e) == XR_SUCCESS)
    {
        if (e.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED)
        {
            g_state = reinterpret_cast<XrEventDataSessionStateChanged*>(&e)->state;
            Log("vr: session state %d", int(g_state));
            if (g_state == XR_SESSION_STATE_READY)
            {
                XrSessionBeginInfo begin{ XR_TYPE_SESSION_BEGIN_INFO };
                begin.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                g_running = Ok(pxrBeginSession(g_session, &begin), "xrBeginSession");
            }
            else if (g_state == XR_SESSION_STATE_STOPPING)
            {
                pxrEndSession(g_session);
                g_running = false;
            }
        }
        e = { XR_TYPE_EVENT_DATA_BUFFER };
    }
}

// The next frame's slot: blocks until the runtime wants one (this paces the game), then its views.
void NextFrame()
{
    PollEvents();
    if (!g_running || g_frameBegun)
        return;
    XrFrameWaitInfo wait{ XR_TYPE_FRAME_WAIT_INFO };
    XrFrameState state{ XR_TYPE_FRAME_STATE };
    auto t0 = LoopTimes::Clock::now();
    if (!Ok(pxrWaitFrame(g_session, &wait, &state), "xrWaitFrame"))
        return;
    {
        const double ms = MsSince(t0);
        g_loop.wait += ms;
        g_loop.worstWait = std::max(g_loop.worstWait, ms);
        g_lastWaitMs = ms;
    }
    g_displayTime = state.predictedDisplayTime;
    g_displayPeriod = state.predictedDisplayPeriod;
    // xrWaitFrame paces the game: the frame limiter sits above any headset's rate. Limiting to the headset's rate as well
    // was a second clock beating against the runtime's: at 5120 an eye, SteamVR's null headset, 88 FPS against 99 without it.
    // REGPU_VR_HZ: a limit of its own.
    if (static XrDuration applied = 0; g_displayPeriod && g_displayPeriod != applied)
    {
        applied = g_displayPeriod;
        const char* hz = getenv("REGPU_VR_HZ");
        const uint32_t rate = hz ? uint32_t(atoi(hz)) : 360u;
        regpu::SetFrameLimit(rate, false);
        Log("vr: display period %.2f ms, game limit %u Hz", double(g_displayPeriod) * 1e-6, rate);
    }
    g_shouldRender = state.shouldRender;
    XrFrameBeginInfo begin{ XR_TYPE_FRAME_BEGIN_INFO };
    t0 = LoopTimes::Clock::now();
    if (!XR_SUCCEEDED(pxrBeginFrame(g_session, &begin)))
        return;
    g_loop.begin += MsSince(t0);
    g_frameBegun = true;
    t0 = LoopTimes::Clock::now();
    LocateViews();
    g_loop.locate += MsSince(t0);
    if (++g_loop.frames, MsSince(g_loop.last) > 5000)
    {
        const double n = double(g_loop.frames), seconds = MsSince(g_loop.last) / 1000;
        Log("vr: %.1f FPS; in the runtime, ms a frame: acquire %.2f, release %.2f, end %.2f (worst %.1f), wait %.2f (worst %.1f), begin %.2f, locate %.2f", n / seconds, g_loop.acquire / n,
            g_loop.release / n, g_loop.end / n, g_loop.worstEnd, g_loop.wait / n, g_loop.worstWait, g_loop.begin / n, g_loop.locate / n);
        g_loop = {};
    }
}
} // namespace

bool Enabled() { return g_enabled; }

bool Preinit()
{
    const char* on = getenv("REGPU_VR");
    if (!on || !atoi(on))
        return false;
    wchar_t path[MAX_PATH];
    HMODULE loader = nullptr;
    if (const DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH); n && n < MAX_PATH)
    {
        std::wstring local(path, n);
        local = local.substr(0, local.find_last_of(L"\\/") + 1) + L"openxr_loader.dll";
        loader = LoadLibraryW(local.c_str());
    }
    if (!loader)
        loader = LoadLibraryW(L"openxr_loader.dll");
    if (!loader)
    {
        Log("vr: openxr_loader.dll not found: flat");
        return false;
    }
    g_gipa = reinterpret_cast<PFN_xrGetInstanceProcAddr>(GetProcAddress(loader, "xrGetInstanceProcAddr"));
    if (!g_gipa)
        return false;
    PFN_xrCreateInstance createInstance = nullptr;
    g_gipa(XR_NULL_HANDLE, "xrCreateInstance", reinterpret_cast<PFN_xrVoidFunction*>(&createInstance));
    const char* extensions[] = { XR_KHR_D3D12_ENABLE_EXTENSION_NAME };
    XrInstanceCreateInfo ci{ XR_TYPE_INSTANCE_CREATE_INFO };
    strcpy_s(ci.applicationInfo.applicationName, "PGR4 ReGPU VR");
    ci.applicationInfo.applicationVersion = 1;
    strcpy_s(ci.applicationInfo.engineName, "ReGPU");
    ci.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
    ci.enabledExtensionCount = 1;
    ci.enabledExtensionNames = extensions;
    if (const XrResult r = createInstance(&ci, &g_instance); !XR_SUCCEEDED(r))
    {
        Log("vr: xrCreateInstance failed (%d): flat", int(r));
        return false;
    }
#define XR_LOAD(name) g_gipa(g_instance, #name, reinterpret_cast<PFN_xrVoidFunction*>(&p##name));
    XR_FUNCTIONS(XR_LOAD)
    XrSystemGetInfo si{ XR_TYPE_SYSTEM_GET_INFO };
    si.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    if (!Ok(pxrGetSystem(g_instance, &si, &g_system), "xrGetSystem"))
        return false;
    XrSystemProperties props{ XR_TYPE_SYSTEM_PROPERTIES };
    pxrGetSystemProperties(g_instance, g_system, &props);
    XrViewConfigurationView views[2]{ { XR_TYPE_VIEW_CONFIGURATION_VIEW }, { XR_TYPE_VIEW_CONFIGURATION_VIEW } };
    uint32_t count = 0;
    if (!Ok(pxrEnumerateViewConfigurationViews(g_instance, g_system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2, &count, views), "views"))
        return false;
    g_eyeW = views[0].recommendedImageRectWidth;
    g_eyeH = views[0].recommendedImageRectHeight;
    Log("vr: runtime system \"%s\", recommended eye %ux%u (max %ux%u)", props.systemName, g_eyeW, g_eyeH, views[0].maxImageRectWidth, views[0].maxImageRectHeight);
    // (The runtime's maximum is advice: asked for by name, the swapchain is what decides.)
    if (const char* eye = getenv("REGPU_VR_EYE"))
        sscanf(eye, "%ux%u", &g_eyeW, &g_eyeH);
    g_eyeW &= ~1u;
    g_eyeH &= ~1u;
    XrGraphicsRequirementsD3D12KHR req{ XR_TYPE_GRAPHICS_REQUIREMENTS_D3D12_KHR };
    if (!Ok(pxrGetD3D12GraphicsRequirementsKHR(g_instance, g_system, &req), "D3D12 requirements"))
        return false;
    g_luid = req.adapterLuid;
    g_haveLuid = true;
    regpu::Config& c = regpu::GetConfig();
    c.width = g_eyeW;
    c.height = g_eyeH;
    c.aspectW = c.aspectH = 0;
    c.fullscreen = false;
    c.vsync = false;
    c.upscaler = regpu::Config::Upscaler::Off;
    c.userDir /= "vr";
    std::error_code ec;
    std::filesystem::create_directories(c.userDir, ec);
    DefaultViews();
    g_enabled = true;
    Log("vr: eyes %ux%u", g_eyeW, g_eyeH);
    return true;
}

bool AdapterLuid(void* luid)
{
    if (!g_haveLuid)
        return false;
    memcpy(luid, &g_luid, sizeof(LUID));
    return true;
}

void Start(ID3D12Device* device, ID3D12CommandQueue* queue)
{
    if (!g_enabled)
        return;
    XrGraphicsBindingD3D12KHR binding{ XR_TYPE_GRAPHICS_BINDING_D3D12_KHR };
    binding.device = device;
    binding.queue = queue;
    XrSessionCreateInfo sci{ XR_TYPE_SESSION_CREATE_INFO };
    sci.next = &binding;
    sci.systemId = g_system;
    if (!Ok(pxrCreateSession(g_instance, &sci, &g_session), "xrCreateSession"))
        Fatal("vr: no session");
    XrReferenceSpaceCreateInfo space{ XR_TYPE_REFERENCE_SPACE_CREATE_INFO };
    space.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    space.poseInReferenceSpace = { { 0, 0, 0, 1 }, { 0, 0, 0 } };
    Ok(pxrCreateReferenceSpace(g_session, &space, &g_space), "local space");

    uint32_t count = 0;
    pxrEnumerateSwapchainFormats(g_session, 0, &count, nullptr);
    std::vector<int64_t> formats(count);
    pxrEnumerateSwapchainFormats(g_session, count, &count, formats.data());
    // sRGB: the eye images hold gamma-encoded bytes (what a flat display shows), copied byte for byte.
    const int64_t want = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    if (std::find(formats.begin(), formats.end(), want) == formats.end())
        Fatal("vr: the runtime has no R8G8B8A8_UNORM_SRGB swapchains");
    for (Swapchain& s : g_swapchains)
    {
        XrSwapchainCreateInfo ci{ XR_TYPE_SWAPCHAIN_CREATE_INFO };
        ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
        ci.format = want;
        ci.sampleCount = 1;
        ci.width = g_eyeW;
        ci.height = g_eyeH;
        ci.faceCount = 1;
        ci.arraySize = 1;
        ci.mipCount = 1;
        if (!Ok(pxrCreateSwapchain(g_session, &ci, &s.handle), "xrCreateSwapchain"))
            Fatal("vr: no swapchain");
        uint32_t n = 0;
        pxrEnumerateSwapchainImages(s.handle, 0, &n, nullptr);
        s.images.assign(n, { XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR });
        pxrEnumerateSwapchainImages(s.handle, n, &n, reinterpret_cast<XrSwapchainImageBaseHeader*>(s.images.data()));
    }
    Log("vr: session on the game's device, swapchains %ux%u x%zu", g_eyeW, g_eyeH, g_swapchains[0].images.size());
    PollEvents();
    NextFrame();
}

uint32_t EyeWidth() { return g_eyeW; }
uint32_t EyeHeight() { return g_eyeH; }
const Views& CurrentViews() { return g_views; }

bool HeadRotation(float rows[9])
{
    std::lock_guard lock(g_headMutex);
    memcpy(rows, g_head, sizeof(g_head));
    return g_headValid;
}

Eye TurnedEye(const Eye& eye, const float t[9])
{
    // T^-1 applied to the eye's rotation and position: the eye as the turned camera sees it.
    Eye e = eye;
    const float* R = eye.rotation;
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 3; c++)
            e.rotation[r * 3 + c] = t[0 + r] * R[0 + c] + t[3 + r] * R[3 + c] + t[6 + r] * R[6 + c];
    for (int r = 0; r < 3; r++)
        e.position[r] = t[0 + r] * eye.position[0] + t[3 + r] * eye.position[1] + t[6 + r] * eye.position[2];
    return e;
}

bool ProjectionFromViewProjection(const float m[4][4], Projection& p)
{
    const float k = std::sqrt(m[3][0] * m[3][0] + m[3][1] * m[3][1] + m[3][2] * m[3][2]);
    if (!(k > 1e-4f))
        return false;
    const float f[3] = { m[3][0] / k, m[3][1] / k, m[3][2] / k };
    const auto dot = [&](const float* r) { return r[0] * f[0] + r[1] * f[1] + r[2] * f[2]; };
    p.k = k;
    p.cx = dot(m[0]);
    p.cy = dot(m[1]);
    p.a = dot(m[2]);
    const auto rest = [&](const float* r, float along) {
        const float x = r[0] - along * f[0], y = r[1] - along * f[1], z = r[2] - along * f[2];
        return std::sqrt(x * x + y * y + z * z);
    };
    p.sx = rest(m[0], p.cx);
    p.sy = rest(m[1], p.cy);
    // z = a vz + b, with vz = forward . position + t and w = k vz, so t = (w row's w) / k.
    p.b = m[2][3] - p.a * (m[3][3] / k);
    if (!(p.sx > 0.05f) || !(p.sy > 0.05f) || std::fabs(p.b) < 1e-7f)
        return false;
    // z's row must lie along the forward axis for this to be a plain perspective camera.
    if (rest(m[2], p.a) > 0.02f * std::fabs(p.a) + 1e-4f)
        return false;
    return true;
}

void EyeMatrix(const Eye& eye, const Projection& p, float worldScale, float out[4][4])
{
    // The view position as rows over the clip position (x, y, z, w).
    const float vx[4] = { 1 / p.sx, 0, 0, -p.cx / (p.sx * p.k) };
    const float vy[4] = { 0, 1 / p.sy, 0, -p.cy / (p.sy * p.k) };
    const float vz[4] = { 0, 0, 0, 1 / p.k };
    const float one[4] = { 0, 0, 1 / p.b, -p.a / (p.k * p.b) };
    // The seat's axes: x right, y up, z = -forward. e = R^T (v - position one).
    const float* R = eye.rotation;
    float e[3][4];
    for (int c = 0; c < 4; c++)
    {
        const float px = vx[c] - eye.position[0] * worldScale * one[c];
        const float py = vy[c] - eye.position[1] * worldScale * one[c];
        const float pz = -vz[c] - eye.position[2] * worldScale * one[c];
        e[0][c] = R[0] * px + R[3] * py + R[6] * pz;
        e[1][c] = R[1] * px + R[4] * py + R[7] * pz;
        e[2][c] = R[2] * px + R[5] * py + R[8] * pz;
    }
    const float rl = eye.tanRight - eye.tanLeft, ud = eye.tanUp - eye.tanDown;
    for (int c = 0; c < 4; c++)
    {
        const float forward = -e[2][c];
        out[0][c] = (2 * e[0][c] - (eye.tanRight + eye.tanLeft) * forward) / rl;
        out[1][c] = (2 * e[1][c] - (eye.tanUp + eye.tanDown) * forward) / ud;
        out[3][c] = forward;
    }
    // z' = z + a (forward' - vz): the draw's own depth mapping (its near and far) under the moved view.
    for (int c = 0; c < 4; c++)
        out[2][c] = (c == 2 ? 1.0f : 0.0f) + p.a * (out[3][c] - vz[c]);
}

void HudMatrix(const Eye& eye, float out[4][4])
{
    static const float dist = getenv("REGPU_VR_HUD_DIST") ? float(atof(getenv("REGPU_VR_HUD_DIST"))) : 2.0f;
    static const float width = getenv("REGPU_VR_HUD_WIDTH") ? float(atof(getenv("REGPU_VR_HUD_WIDTH"))) : 3.2f;
    static const float down = getenv("REGPU_VR_HUD_DOWN") ? float(atof(getenv("REGPU_VR_HUD_DOWN"))) : 0.0f;
    const float height = width * 9.0f / 16.0f;
    // A point of the plane as rows over (x, y, z, 1).
    // (x, y and w over the draw's clip position, so a HUD panel drawn with some perspective keeps it.)
    const float px[4] = { width / 2, 0, 0, -eye.position[0] };
    const float py[4] = { 0, height / 2, 0, -down - eye.position[1] };
    const float pz[4] = { 0, 0, 0, -dist - eye.position[2] };
    const float* R = eye.rotation;
    float e[3][4];
    for (int c = 0; c < 4; c++)
    {
        e[0][c] = R[0] * px[c] + R[3] * py[c] + R[6] * pz[c];
        e[1][c] = R[1] * px[c] + R[4] * py[c] + R[7] * pz[c];
        e[2][c] = R[2] * px[c] + R[5] * py[c] + R[8] * pz[c];
    }
    const float rl = eye.tanRight - eye.tanLeft, ud = eye.tanUp - eye.tanDown;
    for (int c = 0; c < 4; c++)
    {
        const float forward = -e[2][c];
        out[0][c] = (2 * e[0][c] - (eye.tanRight + eye.tanLeft) * forward) / rl;
        out[1][c] = (2 * e[1][c] - (eye.tanUp + eye.tanDown) * forward) / ud;
        out[3][c] = forward;
    }
    // Depth: the draw's own z at the plane's distance (HUD layers are drawn in order).
    out[2][0] = 0, out[2][1] = 0, out[2][2] = dist, out[2][3] = 0;
}

bool AcquireEyeTargets(EyeTargets& out)
{
    if (!g_running || !g_frameBegun)
        return false;
    const auto t0 = LoopTimes::Clock::now();
    for (int i = 0; i < 2; i++)
    {
        Swapchain& s = g_swapchains[i];
        XrSwapchainImageAcquireInfo ai{ XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
        if (!Ok(pxrAcquireSwapchainImage(s.handle, &ai, &s.index), "acquire"))
            return false;
        XrSwapchainImageWaitInfo wi{ XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
        wi.timeout = XR_INFINITE_DURATION;
        if (!Ok(pxrWaitSwapchainImage(s.handle, &wi), "wait image"))
            return false;
        s.acquired = true;
        out.image[i] = s.images[s.index].texture;
    }
    g_loop.acquire += MsSince(t0);
    return true;
}

void Submit()
{
    if (!g_enabled)
        return;
    const bool haveImages = g_swapchains[0].acquired && g_swapchains[1].acquired;
    auto t0 = LoopTimes::Clock::now();
    for (Swapchain& s : g_swapchains)
        if (s.acquired)
        {
            XrSwapchainImageReleaseInfo ri{ XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
            pxrReleaseSwapchainImage(s.handle, &ri);
            s.acquired = false;
        }
    g_loop.release += MsSince(t0);
    if (g_running && g_frameBegun)
    {
        XrCompositionLayerProjectionView pv[2]{};
        for (int i = 0; i < 2; i++)
        {
            pv[i].type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
            pv[i].pose = g_xrViews[i].pose;
            pv[i].fov = g_xrViews[i].fov;
            pv[i].subImage.swapchain = g_swapchains[i].handle;
            pv[i].subImage.imageRect.offset = { 0, 0 };
            pv[i].subImage.imageRect.extent = { int32_t(g_eyeW), int32_t(g_eyeH) };
        }
        XrCompositionLayerProjection layer{ XR_TYPE_COMPOSITION_LAYER_PROJECTION };
        layer.space = g_space;
        layer.viewCount = 2;
        layer.views = pv;
        const XrCompositionLayerBaseHeader* layers[] = { reinterpret_cast<XrCompositionLayerBaseHeader*>(&layer) };
        XrFrameEndInfo end{ XR_TYPE_FRAME_END_INFO };
        end.displayTime = g_displayTime;
        end.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        end.layerCount = haveImages && g_shouldRender ? 1 : 0;
        end.layers = layers;
        t0 = LoopTimes::Clock::now();
        Ok(pxrEndFrame(g_session, &end), "xrEndFrame");
        {
            const double ms = MsSince(t0);
            g_loop.end += ms;
            g_loop.worstEnd = std::max(g_loop.worstEnd, ms);
            // REGPU_VR_TRACE: every frame's length/time in xrEndFrame/in xrWaitFrame in ms, 300 frames a line: where the spikes fall.
            static const bool trace = getenv("REGPU_VR_TRACE") != nullptr;
            if (trace)
            {
                static auto last = LoopTimes::Clock::now();
                static std::string line;
                static int n = 0;
                char buf[32];
                snprintf(buf, sizeof(buf), " %.0f/%.0f/%.0f", MsSince(last), ms, g_lastWaitMs);
                last = LoopTimes::Clock::now();
                line += buf;
                if (++n == 300)
                {
                    Log("vr trace:%s", line.c_str());
                    line.clear();
                    n = 0;
                }
            }
        }
        g_frameBegun = false;
        g_submitted.fetch_add(1, std::memory_order_relaxed);
    }
    NextFrame();
}

void Recentre() { g_recentre = true; }
uint64_t SubmittedFrames() { return g_submitted.load(std::memory_order_relaxed); }
double DisplayPeriodSeconds() { return double(g_displayPeriod) * 1e-9; }
} // namespace vr
