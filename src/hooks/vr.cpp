// VR's hooks into the game (ReGPU's vr layer draws the eyes; these keep what it needs from the game right).
//
// Field of view: the game culls against its own camera's frustum, so what a headset sees beyond the flat game's 90
// degrees must be inside that frustum. Each camera's vertical field of view comes from sub_822C0638(camera), read
// by sub_822C2410 when it builds the projection; the eyes are worked out from the projection the draws then use.
// Settings: vr_fov (PGR4_VR_FOV), how much wider.
//
// Screen shake: the game's own named settings (at their fixed addresses in this executable, the value at +32).
// Camera.Shake.Enable gates the speed shake in sub_827DD588, Camera.PassingShake.Enable the shake as a car passes
// in sub_824BA960. Settings: screen_shake (PGR4_SCREEN_SHAKE): 0 off, 1 on; by default off in VR, on flat.
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <set>
#include <string>

#include <regpu/regpu.h>

#include "kernel/imports.h"
#include "log.h"
#include "memory.h"
#include "settings.h"

namespace
{
constexpr uint32_t kCameraShakeEnable = 0x82C94460, kPassingShakeEnable = 0x82AB4638;
void SetBoolSetting(uint32_t setting, bool on) { *GuestPtr<uint8_t>(setting + 32) = on ? 1 : 0; }
// Applied each time a camera is built: the game's scripts may set them too.
void ApplyScreenShake()
{
    const Settings& s = GetSettings();
    const bool on = s.screenShake < 0 ? !regpu::VrActive() : s.screenShake != 0;
    if (on && s.screenShake < 0)
        return; // flat, not asked for: as the game has it
    SetBoolSetting(kCameraShakeEnable, on);
    SetBoolSetting(kPassingShakeEnable, on);
}
}

// Shaders that work out a place on the screen themselves. In VR the frame isn't drawn from the game's camera, so such a
// place must come from the eye's matrix (hlsl.cpp's veye) or it reads the wrong pixels.
// b42215dae1817893, the tyre smoke, spray and dust particles: the vertex shader fetches the scene's depth (t17) at the
// particle's screen position and fades it out when something is in front. With the game's position the smoke read the
// depth of some other place in the eye's image and vanished.
uint32_t VrRewriteShader(uint64_t hash, std::string& hlsl, bool pixel)
{
    if (!regpu::VrActive() || pixel || hash != 0xb42215dae1817893ull)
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
    constexpr uint32_t kMainCamera = 0x82C91D00;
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
    static std::mutex mutex;
    static std::set<std::pair<uint32_t, int>> seen;
    {
        std::lock_guard lock(mutex);
        if (seen.size() < 64 && seen.insert({ camera, int(ctx.f1.f64 * 1000) }).second)
            Log("vr: camera %08X field of view %.4f (viewport index %u)", camera, ctx.f1.f64, LoadBE32(camera + 32));
    }
    ctx.f1.f64 = std::min(ctx.f1.f64 * double(settings.vrFov), 2.8);
}
