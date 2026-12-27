// OpenXR on ReGPU's D3D12 device (vr.h). Functions come through xrGetInstanceProcAddr from the loader DLL
// beside the executable, so nothing links against it.
#include "live_switch.h"
#include "precise_sleep.h"
#include "vr/vr.h"
#include "gpu/thread_priority.h"

#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>
#include <unknwn.h>

#define XR_USE_GRAPHICS_API_D3D12
#define XR_USE_PLATFORM_WIN32
#define XR_NO_PROTOTYPES
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include <algorithm>
#include <atomic>
#include <thread>
#include <condition_variable>
#include <mutex>
#include <cmath>
#include <cstdio>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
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
std::vector<float> g_hiddenMesh[2]; // the headset's hidden area per eye, a triangle list, x y as view tangents
XrSpace g_space = XR_NULL_HANDLE;
XrSessionState g_state = XR_SESSION_STATE_UNKNOWN;
std::atomic<bool> g_running{ false };
bool g_shouldRender = false;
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
Views g_views;           // the views of the frame being drawn (SnapshotViews)
XrView g_drawnViews[2]{}; // the same, as the runtime gave them
XrView g_latestXr[2]{};
Views g_latest;          // the headset thread's (under g_headMutex)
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
    double gameWait = 0, worstGameWait = 0;
    Clock::time_point last = Clock::now();
} g_loop;
// One game frame per headset frame: each xrWaitFrame sets the token, the game's VdSwap takes it (Uncharted and Burnout).
std::mutex g_tokenMutex;
std::condition_variable g_tokenCv;
bool g_token = false;
double g_lastWaitMs = 0;
uint32_t g_periodChanges = 0; // how often the runtime has changed the frame period
Microsoft::WRL::ComPtr<ID3D12CommandQueue> g_runtimeQueue;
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
    g_latest = g_views;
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
    Eye located[2];
    ToEye(g_xrViews[0], located[0]);
    ToEye(g_xrViews[1], located[1]);
    if (static bool logged = false; !logged)
    {
        logged = true;
        for (int i = 0; i < 2; i++)
            Log("vr: eye %d tangents left %.4f right %.4f up %.4f down %.4f, at %.4f %.4f %.4f", i, located[i].tanLeft, located[i].tanRight, located[i].tanUp, located[i].tanDown,
                located[i].position[0], located[i].position[1], located[i].position[2]);
    }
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
        g_latest.eye[0] = located[0];
        g_latest.eye[1] = located[1];
        g_latest.serial++;
        g_latestXr[0] = g_xrViews[0];
        g_latestXr[1] = g_xrViews[1];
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

// What the renderer has published: finished (or finishing) game frames, newest first, in images of their own.
constexpr int kSlots = 5;
struct Slot
{
    Microsoft::WRL::ComPtr<ID3D12Resource> image[2];
    bool reading = false;   // being copied to the swapchain
    uint64_t doneValue = 0; // the headset queue's fence value that finishes the last copy
};
Slot g_slots[kSlots];
struct Published
{
    int slot = -1;
    ID3D12Fence* fence = nullptr;
    uint64_t tick = 0, serial = 0;
    XrView views[2]{};
};
Published g_recent[3];
std::mutex g_publishMutex;
std::condition_variable g_publishCv;
uint64_t g_publishedSerial = 0, g_shownSerial = 0;
int g_pendingSlot = -1, g_nextSlot = 0;
ID3D12Device* g_device = nullptr;
Microsoft::WRL::ComPtr<ID3D12CommandAllocator> g_allocators[3];
Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> g_copyList;
Microsoft::WRL::ComPtr<ID3D12Fence> g_copyFence;
HANDLE g_copyEvent = nullptr, g_frameEvent = nullptr;
uint64_t g_copyValue = 0, g_allocatorValue[3] = {};
int g_nextAllocator = 0;
XrView g_shownViews[2]{};
bool g_haveShown = false;
uint32_t g_newFrames = 0, g_repeats = 0;

bool Finished(const Published& p) { return p.fence && p.fence->GetCompletedValue() >= p.tick; }

// REGPU_VR_TRACE: where a late headset frame's time went.
double NowMs() { LARGE_INTEGER q, f; QueryPerformanceCounter(&q); QueryPerformanceFrequency(&f); return double(q.QuadPart) * 1000.0 / double(f.QuadPart); }
std::atomic<double> g_tSwapIn{ 0 }, g_tSwapOut{ 0 }, g_tPublish{ 0 }, g_tGotNewest{ 0 };

// After xrWaitFrame: waits (up to 100 ms) until the GPU has finished a game frame newer than the one shown, so a slow game
// makes the headset frame late and the runtime sees it. (Loading screens keep the headset fed through the limit.)
void WaitForGameFrame()
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
    Published newest;
    {
        std::unique_lock lock(g_publishMutex);
        if (!g_publishCv.wait_until(lock, deadline, [] { return g_recent[0].slot >= 0 && g_recent[0].serial > g_shownSerial; }))
            return;
        newest = g_recent[0];
    }
    g_tGotNewest = NowMs();
    // (Checked again after each wake: a wake from an earlier frame's fence value, taken as this one's, left this one's for the
    // next frame in turn: a frame shown late and a repeat every few frames, for good.)
    while (!Finished(newest))
    {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
        if (left <= 0)
            return;
        newest.fence->SetEventOnCompletion(newest.tick, g_frameEvent);
        WaitForSingleObject(g_frameEvent, DWORD(left));
    }
}

// A published frame into the swapchains, on the headset's queue.
bool Show(const Published& p)
{
    auto t0 = LoopTimes::Clock::now();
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
    }
    g_loop.acquire += MsSince(t0);
    const int a = g_nextAllocator;
    g_nextAllocator = (a + 1) % 3;
    if (g_copyFence->GetCompletedValue() < g_allocatorValue[a])
    {
        g_copyFence->SetEventOnCompletion(g_allocatorValue[a], g_copyEvent);
        WaitForSingleObject(g_copyEvent, 1000);
    }
    g_allocators[a]->Reset();
    g_copyList->Reset(g_allocators[a].Get(), nullptr);
    for (int i = 0; i < 2; i++)
    {
        ID3D12Resource* image = g_swapchains[i].images[g_swapchains[i].index].texture;
        D3D12_RESOURCE_BARRIER t{};
        t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        t.Transition.pResource = image;
        t.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        t.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        g_copyList->ResourceBarrier(1, &t);
        D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
        dst.pResource = image;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.pResource = g_slots[p.slot].image[i].Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        g_copyList->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        std::swap(t.Transition.StateBefore, t.Transition.StateAfter);
        g_copyList->ResourceBarrier(1, &t);
    }
    g_copyList->Close();
    ID3D12CommandList* lists[] = { g_copyList.Get() };
    g_runtimeQueue->ExecuteCommandLists(1, lists);
    const uint64_t value = ++g_copyValue;
    g_runtimeQueue->Signal(g_copyFence.Get(), value);
    g_allocatorValue[a] = value;
    {
        std::lock_guard lock(g_publishMutex);
        g_slots[p.slot].doneValue = value;
        g_slots[p.slot].reading = false;
    }
    t0 = LoopTimes::Clock::now();
    for (Swapchain& s : g_swapchains)
    {
        XrSwapchainImageReleaseInfo ri{ XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
        pxrReleaseSwapchainImage(s.handle, &ri);
    }
    g_loop.release += MsSince(t0);
    g_shownViews[0] = p.views[0];
    g_shownViews[1] = p.views[1];
    g_haveShown = true;
    return true;
}

void EndFrame()
{
    XrCompositionLayerProjectionView pv[2]{};
    for (int i = 0; i < 2; i++)
    {
        pv[i].type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
        pv[i].pose = g_shownViews[i].pose; // what the picture was drawn with: the runtime corrects it to the head now
        pv[i].fov = g_shownViews[i].fov;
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
    end.layerCount = g_haveShown && g_shouldRender ? 1 : 0;
    end.layers = layers;
    const auto t0 = LoopTimes::Clock::now();
    Ok(pxrEndFrame(g_session, &end), "xrEndFrame");
    const double ms = MsSince(t0);
    g_loop.end += ms;
    g_loop.worstEnd = std::max(g_loop.worstEnd, ms);
    g_submitted.fetch_add(1, std::memory_order_relaxed);
}

void FrameLoop()
{
    SetThreadDescription(GetCurrentThread(), L"vr frames");
    RenderThreadPriority("vr frames");
    for (;;)
    {
        PollEvents();
        if (!g_running)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }
        XrFrameWaitInfo wait{ XR_TYPE_FRAME_WAIT_INFO };
        XrFrameState state{ XR_TYPE_FRAME_STATE };
        const double tLoopStart = NowMs();
        auto t0 = LoopTimes::Clock::now();
        if (!Ok(pxrWaitFrame(g_session, &wait, &state), "xrWaitFrame"))
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }
        {
            const double ms = MsSince(t0);
            g_loop.wait += ms;
            g_loop.worstWait = std::max(g_loop.worstWait, ms);
            g_lastWaitMs = ms;
        }
        g_displayTime = state.predictedDisplayTime;
        g_displayPeriod = state.predictedDisplayPeriod;
        g_shouldRender = state.shouldRender;
        // The frame limiter sits above any headset's rate: this loop and its token pace the game. REGPU_VR_HZ: a limit of its own.
        if (static bool limited = false; !limited && g_displayPeriod)
        {
            limited = true;
            const char* hz = getenv("REGPU_VR_HZ");
            const uint32_t rate = hz ? uint32_t(atoi(hz)) : 360u;
            regpu::SetFrameLimit(rate, false);
            Log("vr: display period %.2f ms, game limit %u Hz", double(g_displayPeriod) * 1e-6, rate);
        }
        if (static XrDuration last = 0; last != g_displayPeriod)
        {
            static const bool trace = getenv("REGPU_VR_TRACE") != nullptr;
            if (trace && last)
                Log("vr: display period %.2f -> %.2f ms", double(last) * 1e-6, double(g_displayPeriod) * 1e-6);
            last = g_displayPeriod;
            g_periodChanges++;
        }
        // The head for this frame's display time, then the token, so the game's next frame renders with it.
        t0 = LoopTimes::Clock::now();
        LocateViews();
        g_loop.locate += MsSince(t0);
        {
            std::lock_guard lock(g_tokenMutex);
            g_token = true;
        }
        g_tokenCv.notify_all();
        const double tToken = NowMs();
        t0 = LoopTimes::Clock::now();
        WaitForGameFrame();
        const double tFinished = NowMs();
        g_loop.gameWait += MsSince(t0);
        g_loop.worstGameWait = std::max(g_loop.worstGameWait, MsSince(t0));
        XrFrameBeginInfo begin{ XR_TYPE_FRAME_BEGIN_INFO };
        t0 = LoopTimes::Clock::now();
        if (!XR_SUCCEEDED(pxrBeginFrame(g_session, &begin)))
            continue;
        g_loop.begin += MsSince(t0);
        Published show;
        {
            std::lock_guard lock(g_publishMutex);
            for (const Published& p : g_recent)
            {
                if (p.slot < 0 || p.serial <= g_shownSerial)
                    break; // older ones were shown
                if (Finished(p))
                {
                    show = p;
                    g_shownSerial = p.serial;
                    g_slots[p.slot].reading = true;
                    break;
                }
            }
        }
        bool shown = false;
        if (show.slot >= 0)
        {
            if (g_shouldRender)
                shown = Show(show);
            else
            {
                std::lock_guard lock(g_publishMutex);
                g_slots[show.slot].reading = false;
            }
        }
        (shown ? g_newFrames : g_repeats)++;
        EndFrame();
        // REGPU_VR_TRACE: every frame's length/time in xrWaitFrame/waiting for the game, 300 frames a line: where the spikes fall.
        static const bool trace = getenv("REGPU_VR_TRACE") != nullptr;
        if (trace)
        {
            const double tEnd = NowMs();
            static double lastEnd = 0;
            if (lastEnd && tEnd - lastEnd > 14.0)
                Log("vr late: %.1f ms since the last end | xrWait %.1f | from the token: title in swap %.1f, out %.1f, published %.1f, got it %.1f, finished %.1f, ended %.1f",
                    tEnd - lastEnd, tToken - tLoopStart, g_tSwapIn.load() - tToken, g_tSwapOut.load() - tToken, g_tPublish.load() - tToken, g_tGotNewest.load() - tToken, tFinished - tToken, tEnd - tToken);
            // Every frame's stages from the token, 300 frames a line (p50/p99/max), and the late ones (over 14 ms) by what
            // held them: the title reaching its swap after the token, the command processor, the GPU, the runtime.
            {
                struct Stages { std::vector<float> len, swapIn, published, finished, ended; int game = 0, cp = 0, gpu = 0, runtime = 0, late = 0; };
                static Stages st;
                const double swapIn = g_tSwapIn.load() - tToken, published = g_tPublish.load() - tToken, finished = tFinished - tToken, ended = tEnd - tToken;
                st.len.push_back(float(lastEnd ? tEnd - lastEnd : 0)), st.swapIn.push_back(float(swapIn)), st.published.push_back(float(published));
                st.finished.push_back(float(finished)), st.ended.push_back(float(ended));
                if (lastEnd && tEnd - lastEnd > 14.0)
                {
                    st.late++;
                    if (swapIn > 0.5)
                        st.game++;
                    else if (published > 5.0)
                        st.cp++;
                    else if (finished - std::max(published, 0.0) > 6.0)
                        st.gpu++;
                    else
                        st.runtime++;
                }
                if (st.len.size() >= 300)
                {
                    const auto q = [](std::vector<float>& v, char* out, size_t n) {
                        std::sort(v.begin(), v.end());
                        snprintf(out, n, "%.1f/%.1f/%.1f", v[v.size() / 2], v[v.size() * 99 / 100], v.back());
                    };
                    char a[40], b[40], c[40], d[40], e[40];
                    q(st.len, a, sizeof(a)), q(st.swapIn, b, sizeof(b)), q(st.published, c, sizeof(c)), q(st.finished, d, sizeof(d)), q(st.ended, e, sizeof(e));
                    Log("vr stages: 300 frames, p50/p99/max ms: length %s | from the token: title in swap %s, published %s, GPU finished %s, ended %s | late %d: title %d, command processor %d, GPU %d, runtime %d",
                        a, b, c, d, e, st.late, st.game, st.cp, st.gpu, st.runtime);
                    st = {};
                }
            }
            lastEnd = tEnd;
            static auto last = LoopTimes::Clock::now();
            static std::string line;
            static int n = 0;
            char buf[32];
            snprintf(buf, sizeof(buf), " %.0f/%.0f/%d", MsSince(last), g_lastWaitMs, shown ? 1 : 0);
            last = LoopTimes::Clock::now();
            line += buf;
            if (++n == 200)
            {
                Log("vr trace:%s", line.c_str());
                line.clear();
                n = 0;
            }
        }
        if (++g_loop.frames, MsSince(g_loop.last) > 5000)
        {
            const double n = double(g_loop.frames), seconds = MsSince(g_loop.last) / 1000;
            static uint32_t lastChanges = 0;
            Log("vr: %.1f FPS, new frames %u, repeats %u, period changes %u; ms a frame: wait %.2f (worst %.1f), for the game %.2f (worst %.1f), begin %.2f, acquire %.2f, release %.2f, end %.2f (worst %.1f), locate %.2f",
                n / seconds, g_newFrames, g_repeats, g_periodChanges - lastChanges, g_loop.wait / n, g_loop.worstWait, g_loop.gameWait / n, g_loop.worstGameWait, g_loop.begin / n,
                g_loop.acquire / n, g_loop.release / n, g_loop.end / n, g_loop.worstEnd, g_loop.locate / n);
            lastChanges = g_periodChanges;
            g_newFrames = g_repeats = 0;
            g_loop = {};
        }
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
    // The headset's hidden area, if the runtime gives it (lens mask).
    bool haveMask = false;
    {
        PFN_xrEnumerateInstanceExtensionProperties enumerate = nullptr;
        g_gipa(XR_NULL_HANDLE, "xrEnumerateInstanceExtensionProperties", reinterpret_cast<PFN_xrVoidFunction*>(&enumerate));
        uint32_t n = 0;
        if (enumerate && XR_SUCCEEDED(enumerate(nullptr, 0, &n, nullptr)))
        {
            std::vector<XrExtensionProperties> props(n, XrExtensionProperties{ XR_TYPE_EXTENSION_PROPERTIES });
            if (XR_SUCCEEDED(enumerate(nullptr, n, &n, props.data())))
                for (const auto& e : props)
                    haveMask |= strcmp(e.extensionName, XR_KHR_VISIBILITY_MASK_EXTENSION_NAME) == 0;
        }
        Log("vr: runtime offers the visibility mask: %s", haveMask ? "yes" : "no");
    }
    const char* extensions[] = { XR_KHR_D3D12_ENABLE_EXTENSION_NAME, XR_KHR_VISIBILITY_MASK_EXTENSION_NAME };
    XrInstanceCreateInfo ci{ XR_TYPE_INSTANCE_CREATE_INFO };
    strcpy_s(ci.applicationInfo.applicationName, "PGR4 ReGPU VR");
    ci.applicationInfo.applicationVersion = 1;
    strcpy_s(ci.applicationInfo.engineName, "ReGPU");
    ci.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
    ci.enabledExtensionCount = haveMask ? 2 : 1;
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
    // REGPU_VR_SCALE: percent of the recommended size, per side (the launcher's VR resolution), within the runtime's maximum.
    if (const char* scale = getenv("REGPU_VR_SCALE"))
    {
        const double f = std::clamp(atof(scale), 50.0, 200.0) / 100.0;
        g_eyeW = std::min(uint32_t(g_eyeW * f + 0.5), views[0].maxImageRectWidth);
        g_eyeH = std::min(uint32_t(g_eyeH * f + 0.5), views[0].maxImageRectHeight);
    }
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
    // What the headset asks for, for the launcher's VR resolution (asking OpenXR there could start SteamVR).
    std::ofstream(c.userDir / "vr_headset.txt") << views[0].recommendedImageRectWidth << "x" << views[0].recommendedImageRectHeight << " " << views[0].maxImageRectWidth << "x" << views[0].maxImageRectHeight << "\n";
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
    // The runtime gets a queue of its own: what it waits for on its queue (the compositor, a swapchain image) must not hold up
    // the game's rendering (they held every frame's GPU work back 6 ms). The eyes are copied to the swapchains on it.
    {
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&g_runtimeQueue))))
            Fatal("vr: no queue for the headset");
        queue = g_runtimeQueue.Get();
        for (auto& a : g_allocators)
            device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a));
        device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_allocators[0].Get(), nullptr, IID_PPV_ARGS(&g_copyList));
        g_copyList->Close();
        device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_copyFence));
        g_copyEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        g_frameEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        g_device = device;
    }
    XrGraphicsBindingD3D12KHR binding{ XR_TYPE_GRAPHICS_BINDING_D3D12_KHR };
    binding.device = device;
    binding.queue = queue;
    XrSessionCreateInfo sci{ XR_TYPE_SESSION_CREATE_INFO };
    sci.next = &binding;
    sci.systemId = g_system;
    const bool sessionMade = Ok(pxrCreateSession(g_instance, &sci, &g_session), "xrCreateSession");
    if (PFN_xrGetVisibilityMaskKHR getMask = nullptr; sessionMade && XR_SUCCEEDED(g_gipa(g_instance, "xrGetVisibilityMaskKHR", reinterpret_cast<PFN_xrVoidFunction*>(&getMask))) && getMask)
        for (uint32_t eye = 0; eye < 2; eye++)
        {
            XrVisibilityMaskKHR mask{ XR_TYPE_VISIBILITY_MASK_KHR };
            const XrResult r = getMask(g_session, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, eye, XR_VISIBILITY_MASK_TYPE_HIDDEN_TRIANGLE_MESH_KHR, &mask);
            std::vector<XrVector2f> v(mask.vertexCountOutput);
            std::vector<uint32_t> ix(mask.indexCountOutput);
            mask.vertexCapacityInput = uint32_t(v.size()), mask.vertices = v.data(), mask.indexCapacityInput = uint32_t(ix.size()), mask.indices = ix.data();
            const XrResult r2 = v.empty() ? XR_SUCCESS : getMask(g_session, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, eye, XR_VISIBILITY_MASK_TYPE_HIDDEN_TRIANGLE_MESH_KHR, &mask);
            double area = 0;
            float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
            for (const auto& q : v)
                x0 = std::min(x0, q.x), x1 = std::max(x1, q.x), y0 = std::min(y0, q.y), y1 = std::max(y1, q.y);
            for (size_t i = 0; i + 2 < ix.size(); i += 3)
            {
                const XrVector2f a = v[ix[i]], b = v[ix[i + 1]], d = v[ix[i + 2]];
                area += std::fabs((b.x - a.x) * (d.y - a.y) - (d.x - a.x) * (b.y - a.y)) / 2;
            }
            for (uint32_t i : ix)
                if (i < v.size())
                    g_hiddenMesh[eye].push_back(v[i].x), g_hiddenMesh[eye].push_back(v[i].y);
            Log("vr: eye %u hidden mesh: results %d %d, %zu vertices, %zu indices, x %.3f to %.3f, y %.3f to %.3f, area %.3f", eye, int(r), int(r2), v.size(), ix.size(), x0, x1, y0, y1, area);
        }
    if (!sessionMade)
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
    std::thread(FrameLoop).detach();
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

void EyeMatrix(const Eye& eye, const Projection& p, float worldScale, float out[4][4], const float* seat)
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
        float mx = vx[c], my = vy[c], mz = -vz[c];
        if (seat)
        {
            const float x = mx, y = my, z = mz;
            mx = seat[0] * x + seat[1] * y + seat[2] * z + seat[3] * one[c];
            my = seat[4] * x + seat[5] * y + seat[6] * z + seat[7] * one[c];
            mz = seat[8] * x + seat[9] * y + seat[10] * z + seat[11] * one[c];
        }
        const float px = mx - eye.position[0] * worldScale * one[c];
        const float py = my - eye.position[1] * worldScale * one[c];
        const float pz = mz - eye.position[2] * worldScale * one[c];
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

void FrozenViewMatrix(const Eye& eye, const Eye& was, float out[4][4])
{
    // The direction of (x, y) in the eye it was seen by, then in the seat, then in this eye.
    const float d[3][4] = { { (was.tanRight - was.tanLeft) / 2, 0, 0, (was.tanRight + was.tanLeft) / 2 },
        { 0, (was.tanUp - was.tanDown) / 2, 0, (was.tanUp + was.tanDown) / 2 }, { 0, 0, 0, -1 } };
    const float *A = was.rotation, *R = eye.rotation;
    float e[3][4];
    for (int c = 0; c < 4; c++)
    {
        float s[3];
        for (int r = 0; r < 3; r++)
            s[r] = A[r * 3] * d[0][c] + A[r * 3 + 1] * d[1][c] + A[r * 3 + 2] * d[2][c];
        for (int r = 0; r < 3; r++)
            e[r][c] = R[r] * s[0] + R[3 + r] * s[1] + R[6 + r] * s[2];
    }
    const float rl = eye.tanRight - eye.tanLeft, ud = eye.tanUp - eye.tanDown;
    for (int c = 0; c < 4; c++)
    {
        const float forward = -e[2][c];
        out[0][c] = (2 * e[0][c] - (eye.tanRight + eye.tanLeft) * forward) / rl;
        out[1][c] = (2 * e[1][c] - (eye.tanUp + eye.tanDown) * forward) / ud;
        out[2][c] = forward * 0.5f;
        out[3][c] = forward;
    }
}

void HudMatrix(const Eye& eye, float out[4][4], bool inCar)
{
    static const float scale = getenv("REGPU_VR_HUD_SCALE") ? std::clamp(float(atof(getenv("REGPU_VR_HUD_SCALE"))), 50.0f, 200.0f) / 100 : 1.0f;
    static const float menuDist = getenv("REGPU_VR_HUD_DIST") ? float(atof(getenv("REGPU_VR_HUD_DIST"))) : 2.0f;
    static const float menuWidth = getenv("REGPU_VR_HUD_WIDTH") ? float(atof(getenv("REGPU_VR_HUD_WIDTH"))) : 3.2f;
    static const float down = getenv("REGPU_VR_HUD_DOWN") ? float(atof(getenv("REGPU_VR_HUD_DOWN"))) : 0.0f;
    // (The race display's own distance, centimetres. It keeps its place and size in the view: nearer is smaller by as much.)
    static const float carDist = getenv("REGPU_VR_HUD_CAR_DIST") ? std::clamp(float(atof(getenv("REGPU_VR_HUD_CAR_DIST"))), 30.0f, 300.0f) / 100 : menuDist;
    const float dist = inCar ? carDist : menuDist;
    const float width = inCar ? menuWidth * scale * (carDist / menuDist) : menuWidth;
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

void SnapshotViews()
{
    if (!g_enabled)
        return;
    std::lock_guard lock(g_headMutex);
    g_views = g_latest;
    g_drawnViews[0] = g_latestXr[0];
    g_drawnViews[1] = g_latestXr[1];
}

bool BeginPublish(ID3D12Resource* like, EyeTargets& out)
{
    if (!g_running || !g_device)
        return false;
    std::lock_guard lock(g_publishMutex);
    const uint64_t copied = g_copyFence->GetCompletedValue();
    int chosen = -1;
    for (int i = 0; i < kSlots && chosen < 0; i++)
    {
        const int k = (g_nextSlot + i) % kSlots;
        // (Not the newest: it may be about to be shown. An older one the headset passed over can go.)
        if (!g_slots[k].reading && g_slots[k].doneValue <= copied && g_recent[0].slot != k)
            chosen = k;
    }
    if (chosen < 0)
        return false;
    g_nextSlot = (chosen + 1) % kSlots;
    for (Published& p : g_recent)
        if (p.slot == chosen)
            p = {};
    Slot& slot = g_slots[chosen];
    if (!slot.image[0])
    {
        D3D12_RESOURCE_DESC d = like->GetDesc();
        d.Width = g_eyeW;
        d.Height = g_eyeH;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET; // (the lens mask's black, renderer.cpp VrLensMaskBlack)
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        for (auto& image : slot.image)
            if (FAILED(g_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_SOURCE, nullptr, IID_PPV_ARGS(&image))))
                return false;
    }
    g_pendingSlot = chosen;
    out.image[0] = slot.image[0].Get();
    out.image[1] = slot.image[1].Get();
    return true;
}

void Publish(ID3D12Fence* frameFence, uint64_t frameValue)
{
    if (g_pendingSlot < 0)
        return;
    g_tPublish = NowMs();
    {
        std::lock_guard lock(g_publishMutex);
        // (The list keeps its order, newest first, with no gaps a reused slot left.)
        Published kept[2];
        int n = 0;
        for (const Published& p : g_recent)
            if (p.slot >= 0 && n < 2)
                kept[n++] = p;
        g_recent[1] = kept[0];
        g_recent[2] = kept[1];
        Published& p = g_recent[0];
        p = {};
        p.slot = g_pendingSlot;
        p.fence = frameFence;
        p.tick = frameValue;
        p.serial = ++g_publishedSerial;
        p.views[0] = g_drawnViews[0];
        p.views[1] = g_drawnViews[1];
        g_pendingSlot = -1;
    }
    g_publishCv.notify_all();
}

void PaceGameSwap()
{
    if (!g_enabled || !g_running)
        return;
    g_tSwapIn = NowMs();
    std::unique_lock lock(g_tokenMutex);
    // (A limit, so a headset thread held up in the runtime can't hold up the game.)
    g_tokenCv.wait_for(lock, std::chrono::milliseconds(50), [] { return g_token; });
    g_token = false;
    g_tSwapOut = NowMs();
}

void Recentre() { g_recentre = true; }
const std::vector<float>& HiddenMesh(int eye) { return g_hiddenMesh[eye]; }
uint64_t SubmittedFrames() { return g_submitted.load(std::memory_order_relaxed); }
double DisplayPeriodSeconds() { return double(g_displayPeriod) * 1e-9; }
} // namespace vr
