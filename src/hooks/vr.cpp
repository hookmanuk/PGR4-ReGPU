// VR's hooks into the game (ReGPU's vr layer draws the eyes; these keep what it needs from the game right).
//
// Field of view: the game culls against its own camera's frustum, so everything an eye can see must be inside it (road
// sections below it were left out: black holes in the road near the car). The camera's frustum is made the shape
// of the eyes' reach: sub_822C0638(camera) is its vertical field of view, camera+440 scales its aspect, both read by
// sub_822C2410 when it builds the projection; the eyes are worked out from the projection the draws then use, which
// also takes out the game's zoom with speed. Settings: vr_fov (PGR4_VR_FOV), the margin past the eyes.
//
// Screen shake: the game's own named settings (at their fixed addresses in this executable, the value at +32).
// Camera.Shake.Enable gates the speed shake in sub_827DD588, Camera.PassingShake.Enable the shake as a car passes
// in sub_824BA960. Always off; PGR4_SCREEN_SHAKE=1 brings it back, for testing.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <set>
#include <string>

#include <regpu/regpu.h>

#include "kernel/imports.h"
#include "live_switch.h"
#include "log.h"
#include "memory.h"
#include "settings.h"

namespace
{
constexpr uint32_t kCameraShakeEnable = 0x82C94460, kPassingShakeEnable = 0x82AB4638;
constexpr uint32_t kMainCamera = 0x82C91D00;
// The world's cameras are static (82AB61A0, 82ADF240): shaped to the eyes. The menus' 3D medals use one on the heap (0x4...): flat in their panels, so it keeps its own view.
bool ShapedCamera(uint32_t camera) { return camera >= 0x82000000u; }
void SetBoolSetting(uint32_t setting, bool on) { *GuestPtr<uint8_t>(setting + 32) = on ? 1 : 0; }
// Applied each time a camera is built: the game's scripts may set them too.
void ApplyScreenShake()
{
    const Settings& s = GetSettings();
    const bool on = s.screenShake != 0;
    SetBoolSetting(kCameraShakeEnable, on);
    SetBoolSetting(kPassingShakeEnable, on);
}
// The driver's body is a ragdoll thrown about by the car's acceleration times Character.Ragdoll.VehicleForceScale (18; the value at
// +32, the game's own at +36). Looking down in a hard corner the chest jumped up to 24 pixels of 1280 in a frame, against 0.4 at
// zero. Off with the road bumps, from the driver's seat only.
constexpr uint32_t kVehicleForceScale = 0x82AB3BA0;
void ApplyDriverForce()
{
    static LiveSwitch keep("PGR4_VR_BUMPS");
    const bool still = !keep && !GetSettings().roadBumps && regpu::VrSeated();
    *GuestPtr<uint32_t>(kVehicleForceScale + 32) = still ? 0 : *GuestPtr<uint32_t>(kVehicleForceScale + 36);
}
}

// The view from the driver's seat, without the jolts. In a hard corner the game's camera is kicked about a third of a degree up or
// down within a frame, four or five times a second (on a straight it is still), and the headset shows the whole world jump. The nod
// and the tilt go through a slow follower instead: a kick is spread out to nothing, a hill comes through a moment later.
// The turning is left alone. Setting: road_bumps (PGR4_ROAD_BUMPS) 1 keeps the jolts; PGR4_VR_BUMPS=1, live.
// m: the camera's world matrix, as sub_827D4DB8 below gives it.
namespace
{
struct SteadyTrack
{
    // The game's own figures for the last frames, and what became of them: the game works on the next frame while the last is
    // drawn, and asks for either several times.
    struct Seen { float raw[12], out[12]; };
    Seen seen[4]{};
    uint32_t count = 0;
    std::chrono::steady_clock::time_point last{};
    float pitch = 0, pitchSpeed = 0, roll = 0, rollSpeed = 0;
    float amount = 0; // 0 to 1: eased in and out as the seat is taken and left
};
SteadyTrack g_steady[3];
std::mutex g_steadyLock;

// A critically damped follower, exact for a target that holds during dt.
void Follow(float& at, float& speed, float target, float w, float dt)
{
    const float x = at - target, c = speed + w * x, e = std::exp(-w * dt);
    at = target + (x + c * dt) * e;
    speed = (speed - w * c * dt) * e;
}
float Limit(float x, float most) { return most * std::tanh(x / most); }

void SteadyCamera(float m[12])
{
    static LiveSwitch keep("PGR4_VR_BUMPS");
    std::lock_guard lock(g_steadyLock);
    const auto now = std::chrono::steady_clock::now();
    const auto away = [&](const SteadyTrack& t) {
        const float* p = t.seen[(t.count - 1) % 4].raw;
        const float x = p[3] - m[3], y = p[7] - m[7], z = p[11] - m[11];
        return x * x + y * y + z * z;
    };
    SteadyTrack* track = nullptr;
    for (SteadyTrack& t : g_steady)
        if (t.count && now - t.last < std::chrono::milliseconds(300) && away(t) < 3.0f * 3.0f && (!track || away(t) < away(*track)))
            track = &t;
    if (track)
        for (uint32_t i = 0; i < std::min(track->count, 4u); i++)
        {
            const SteadyTrack::Seen& s = track->seen[i];
            bool same = true;
            for (int k = 0; k < 12 && same; k++)
                same = std::fabs(s.raw[k] - m[k]) < 1e-4f;
            if (same)
            {
                memcpy(m, s.out, sizeof(s.out));
                return;
            }
        }
    const float pitch = std::asin(std::clamp(m[6], -1.0f, 1.0f)), roll = std::atan2(m[4], m[5]);
    float dt = track ? std::chrono::duration<float>(now - track->last).count() : 0;
    // A cut to another place or direction starts again.
    if (track)
    {
        const float* p = track->seen[(track->count - 1) % 4].raw;
        if (p[2] * m[2] + p[6] * m[6] + p[10] * m[10] < 0.97f)
            dt = 0;
    }
    if (!track)
    {
        track = &g_steady[0];
        for (SteadyTrack& t : g_steady)
            if (t.last < track->last)
                track = &t;
    }
    SteadyTrack& t = *track;
    if (dt <= 0)
    {
        t = {};
        t.pitch = pitch, t.roll = roll;
    }
    dt = std::min(dt, 0.05f);
    Follow(t.pitch, t.pitchSpeed, pitch, 4.0f, dt);
    Follow(t.roll, t.rollSpeed, roll, 4.0f, dt);
    const bool steady = !keep && !GetSettings().roadBumps && regpu::VrSeated() && std::fabs(pitch) < 0.7f && std::fabs(roll) < 0.7f;
    t.amount = std::clamp(t.amount + (steady ? dt : -dt) * 2.0f, 0.0f, 1.0f);
    SteadyTrack::Seen& s = t.seen[t.count % 4];
    memcpy(s.raw, m, sizeof(s.raw));
    if (t.amount > 0)
    {
        // The camera's right, up and forward by yaw, then pitch, then roll. Never far from the game's own: 3 degrees.
        // (Not its height: the game's rear-view mirror looks from this place at a point on the car, and tilted with every centimetre.)
        const float a = t.amount * t.amount * (3 - 2 * t.amount);
        const float p = pitch + a * Limit(t.pitch - pitch, 0.052f), r = roll + a * Limit(t.roll - roll, 0.052f);
        const float flat = std::sqrt(m[2] * m[2] + m[10] * m[10]);
        const float fx = m[2] / flat, fz = m[10] / flat, cp = std::cos(p), sp = std::sin(p), cr = std::cos(r), sr = std::sin(r);
        const float forward[3] = { fx * cp, sp, fz * cp }, level[3] = { fz, 0, -fx }, over[3] = { -fx * sp, cp, -fz * sp };
        for (int i = 0; i < 3; i++)
        {
            m[i * 4 + 0] = level[i] * cr + over[i] * sr;
            m[i * 4 + 1] = over[i] * cr - level[i] * sr;
            m[i * 4 + 2] = forward[i];
        }
    }
    memcpy(s.out, m, sizeof(s.out));
    t.count++;
    t.last = now;
}
}

// Shaders that work out a place on the screen themselves. In VR the frame isn't drawn from the game's camera, so such a
// place must come from the eye's matrix (hlsl.cpp's veye) or it reads the wrong pixels.
// b42215dae1817893, the tyre smoke, spray and dust particles: the vertex shader fetches the scene's depth (t17) at the
// particle's screen position and fades it out when something is in front. With the game's position the smoke read the
// depth of some other place in the eye's image and vanished.
uint32_t VrRewriteShader(uint64_t hash, std::string& hlsl, bool pixel)
{
    // Motion blur (setting motion_blur, VR only: off unless asked for): a full-screen draw after the scene that puts back the
    // resolved colour and depth, smearing the colour along each pixel's movement against the last camera, 14 fetches a pixel.
    // A quarter of a frame at 5120 per eye (12.6 -> 10.9 ms). Off: only what it puts back.
    if (pixel && hash == 0x7a9187ce7e737c35ull && regpu::VrActive() && GetSettings().motionBlur <= 0)
    {
        const std::string start = "        if (cfpc == 0u)\n        {\n";
        const size_t at = hlsl.find(start);
        if (at == std::string::npos)
        {
            Log("vr: motion blur shader: its start wasn't found");
            return 0;
        }
        hlsl.insert(at + start.size(),
            "            oC0 = TFetch2D(0, float3(r0.x, r0.y, r0.x), false, tbias[0].x, float2(0.0, 0.0));\n"
            "            oD.x = saturate(TFetch2D(1, float3(r0.x, r0.y, r0.x), false, tbias[1].x, float2(0.0, 0.0)).x);\n"
            "            cfpc = 0xFFFFu; continue;\n");
        Log("vr: motion blur off");
        return regpu::Host::kShaderPutsSceneBack;
    }
    // The panels' glass, its pixel shader: the place on the frame it samples came from its vertices, and interpolated along a panel
    // seen at an angle (the head turned) it is no longer the pixel's own: the text it shows through the glass slid and squashed
    // against the same text beneath (a player: "another layer underneath with the same text and the top layer squashes down").
    // The pixel's position instead. REGPU_VR_GLASS_INTERPOLATED=1: as before.
    if (pixel && hash == 0xb52fda521e70fc9dull && regpu::VrActive() && !getenv("REGPU_VR_GLASS_INTERPOLATED"))
    {
        const std::string from = "    float4 r2 = input.o[2];\n";
        const size_t at = hlsl.find(from);
        if (at == std::string::npos)
        {
            Log("vr: panel glass pixel shader: its input wasn't found");
            return 0;
        }
        hlsl.replace(at, from.size(), "    float4 r2 = float4(input.pos.xy * pinfo2.yz / float2(1280.0, 720.0), input.o[2].zw);\n");
        Log("vr: panel glass pixel shader: samples the frame at the pixel's position");
        return 0;
    }
    if (!regpu::VrActive() || pixel)
        return 0;
    // The menu panels' glass: it samples the frame (with the panel's contents already drawn on it) at the flat screen position it hands on in o[2].
    // In VR the frame image is the whole eye and the panel sits in the HUD box: the same point of the eye's image instead (else a small copy of the view).
    if (hash == 0xc8c72c62732db4c1ull)
    {
        const std::string ret = "    return r;\n}\n";
        const size_t at = hlsl.rfind(ret);
        if (at == std::string::npos)
        {
            Log("vr: panel glass shader: its end wasn't found");
            return 0;
        }
        hlsl.insert(at, "    r.o[2].xy = float2(r.pos.x / r.pos.w * 0.5 + 0.5, 0.5 - r.pos.y / r.pos.w * 0.5);\n");
        Log("vr: panel glass shader: samples the frame at the eye's position");
        return 0;
    }
    if (hash != 0xb42215dae1817893ull)
        return 0;
    const std::string from = "v = Mul9((r4.xyyy), (r2.wwww)); r4.xy = v.xy;";
    const size_t at = hlsl.find(from);
    if (at == std::string::npos)
    {
        Log("vr: smoke shader: its screen position wasn't found");
        return 0;
    }
    hlsl.replace(at, from.size(),
        "float4 q = float4(r4.x, r4.y, dot(vc[6], r5), r0.y); const uint m = gVrEye * 4u; "
        "const float4 e = float4(dot(veye[m], q), dot(veye[m + 1u], q), dot(veye[m + 2u], q), dot(veye[m + 3u], q)); r4.xy = e.xy / e.w;");
    Log("vr: smoke shader: depth read at the eye's position");
    return 0;
}

PPC_FUNC_IMPL(__imp__sub_827D4DB8);

// sub_827D4DB8(out, camera, flag): the camera's world matrix, three rows: columns right, up, forward, position, from its
// orientation and position. The main camera (82C91D00) comes back turned by the head, so everything that works from
// it (culling, detail, billboards) follows where the player looks; the game's own camera logic keeps its orientation.
// The eyes then only add what's left (regpu::VrCameraTurned). PGR4_VR_NO_TURN=1: not turned (A/B).
PPC_FUNC(sub_827D4DB8)
{
    const uint32_t out = ctx.r3.u32, camera = ctx.r4.u32;
    __imp__sub_827D4DB8(ctx, base);
    if (camera != kMainCamera || !regpu::VrActive())
        return;
    static const bool off = getenv("PGR4_VR_NO_TURN") != nullptr;
    float h[9];
    if (off || !regpu::VrHeadRotation(h))
        return;
    float m[12];
    for (int i = 0; i < 12; i++)
    {
        const uint32_t v = LoadBE32(out + i * 4);
        memcpy(&m[i], &v, 4);
    }
    SteadyCamera(m);
    // In the camera's axes (x right, y up, z forward) the head's z flips: g = s h s, s = diag(1, 1, -1).
    const float g[9] = { h[0], h[1], -h[2], h[3], h[4], -h[5], -h[6], -h[7], h[8] };
    float t[9];
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 3; c++)
            t[r * 3 + c] = m[r * 4 + 0] * g[0 + c] + m[r * 4 + 1] * g[3 + c] + m[r * 4 + 2] * g[6 + c];
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 3; c++)
        {
            uint32_t v;
            memcpy(&v, &t[r * 3 + c], 4);
            StoreBE32(out + (r * 4 + c) * 4, v);
        }
    const float forward[3] = { t[2], t[5], t[8] };
    regpu::VrCameraTurned(forward, h);
}

PPC_FUNC_IMPL(__imp__sub_822C0638);

// sub_822C0638(camera): the camera's vertical field of view in radians.
PPC_FUNC(sub_822C0638)
{
    const uint32_t camera = ctx.r3.u32;
    __imp__sub_822C0638(ctx, base);
    ApplyScreenShake();
    const Settings& settings = GetSettings();
    if (!regpu::VrActive())
        return;
    ApplyDriverForce();
    float across, down;
    {
        static std::set<uint32_t> seen;
        static std::mutex seenLock;
        std::lock_guard lock(seenLock);
        if (seen.size() < 32 && seen.insert(camera).second)
            Log("vr: camera %08X, vertical field of view %.3f", camera, ctx.f1.f64);
    }
    if (ShapedCamera(camera) && regpu::VrEyeReach(across, down) && ctx.f1.f64 > 0.2 && ctx.f1.f64 < 2.2)
        ctx.f1.f64 = 2.0 * std::atan(double(down) * double(settings.vrFov));
}

PPC_FUNC_IMPL(__imp__sub_822C2410);

// sub_822C2410(camera, out): the camera's projection, with the aspect (camera+8 / camera+12) x camera+440. Hooked in
// hooks/camera_aspect.cpp (ultrawide), which asks here first; false: not a camera the headset shapes.
bool VrCameraProjection(PPCContext& ctx, uint8_t* base)
{
    float across, down;
    const uint32_t camera = ctx.r3.u32;
    const int32_t w = int32_t(LoadBE32(camera + 8)), h = int32_t(LoadBE32(camera + 12));
    if (!ShapedCamera(camera) || !regpu::VrEyeReach(across, down) || w <= 0 || h <= 0)
        return false;
    const uint32_t saved = LoadBE32(camera + 440);
    const float scale = (across / down) * float(h) / float(w);
    uint32_t bits;
    memcpy(&bits, &scale, 4);
    StoreBE32(camera + 440, bits);
    __imp__sub_822C2410(ctx, base);
    StoreBE32(camera + 440, saved);
    return true;
}

PPC_FUNC_IMPL(__imp__sub_824B9BC8);

// sub_824B9BC8: a race being set up: every player's view goes back to the first; the race's scripts (SetRaceCam,
// sub_825CD060) then set the view the player's profile holds (+356: 0 and 1 behind the car, 2 the cockpit, bikes too), and LB
// (SetNextCamera, sub_825CD408) writes each change there. In VR every race starts in the cockpit; LB still changes the view.
PPC_FUNC(sub_824B9BC8)
{
    __imp__sub_824B9BC8(ctx, base);
    if (!regpu::VrActive())
        return;
    constexpr uint32_t kProfiles = 0x82BFE2A8, kFirstPlayer = 0x8ABA8, kProfileSize = 0x22AA0, kView = 356;
    constexpr uint32_t kCockpit = 2;
    const uint32_t profile = LoadBE32(kProfiles + kFirstPlayer);
    if (profile >= 4)
        return;
    const uint32_t view = kProfiles + profile * kProfileSize + kView;
    Log("vr: race set up: the view was %u, starting in the cockpit", LoadBE32(view));
    StoreBE32(view, kCockpit);
}
