// VR's hooks into the game (ReGPU's vr layer draws the eyes; these keep what it needs from the game right).
//
// Field of view: the game culls against its own camera's frustum, so what a headset sees beyond the flat game's 90
// degrees must be inside that frustum. Each camera's vertical field of view comes from sub_822C0638(camera), read
// by sub_822C2410 when it builds the projection; the eyes are worked out from the projection the draws then use.
// PGR4_VR_FOV=<scale>: that much wider (default below).
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <set>

#include "kernel/imports.h"
#include "log.h"
#include "memory.h"

namespace
{
bool VrOn()
{
    static const bool on = getenv("REGPU_VR") && atoi(getenv("REGPU_VR")) != 0;
    return on;
}
double FovScale()
{
    static const double scale = getenv("PGR4_VR_FOV") ? atof(getenv("PGR4_VR_FOV")) : 1.0;
    return scale;
}
}

PPC_FUNC_IMPL(__imp__sub_822C0638);

// sub_822C0638(camera): the camera's vertical field of view in radians.
PPC_FUNC(sub_822C0638)
{
    const uint32_t camera = ctx.r3.u32;
    __imp__sub_822C0638(ctx, base);
    if (!VrOn())
        return;
    static std::mutex mutex;
    static std::set<std::pair<uint32_t, int>> seen;
    {
        std::lock_guard lock(mutex);
        if (seen.size() < 64 && seen.insert({ camera, int(ctx.f1.f64 * 1000) }).second)
            Log("vr: camera %08X field of view %.4f (viewport index %u)", camera, ctx.f1.f64, LoadBE32(camera + 32));
    }
    ctx.f1.f64 = std::min(ctx.f1.f64 * FovScale(), 2.8);
}
