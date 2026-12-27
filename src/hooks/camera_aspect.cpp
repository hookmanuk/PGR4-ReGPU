// Ultrawide: the game's own camera aspect. sub_822C2410(camera, out) builds a camera's projection
// matrix (sub_826E32F0) with the aspect width / height x the viewport's factor at +440 (16/9 over
// 1280/720: 1). On an output wider than 16:9 the 16:9 cameras get the wider aspect instead, so the
// game's projection and its frustum culling cover the wide view: objects past the 16:9 edge were
// culled while ReGPU widened the view itself. ReGPU then leaves perspective geometry alone
// (SetGameWidescreen). Cameras at any other aspect (square maps, reflections) are not touched.
// PGR4_NO_CAMERA_ASPECT=1: ReGPU widens the view alone, as before (A/B).
#include <cmath>
#include <cstring>
#include <utility>

#include <regpu/regpu.h>

#include "kernel/imports.h"
#include "live_switch.h"
#include "log.h"

PPC_FUNC_IMPL(__imp__sub_822C2410);
bool VrCameraProjection(PPCContext& ctx, uint8_t* base); // hooks/vr.cpp

PPC_FUNC(sub_822C2410)
{
    if (VrCameraProjection(ctx, base))
        return;
    static LiveSwitch off("PGR4_NO_CAMERA_ASPECT");
    const uint32_t cam = ctx.r3.u32;
    const float wide = regpu::WideAspect();
    const bool widen = !off && wide > 16.0f / 9.0f + 1e-3f;
    regpu::SetGameWidescreen(widen);
    const uint32_t saved = PPC_LOAD_U32(cam + 440);
    if (widen)
    {
        float factor;
        memcpy(&factor, &saved, 4);
        const int32_t w = int32_t(PPC_LOAD_U32(cam + 8)), h = int32_t(PPC_LOAD_U32(cam + 12));
        const float aspect = h ? float(w) / float(h) * factor : 0.0f;
        if (std::fabs(aspect - 16.0f / 9.0f) < 1e-2f)
        {
            const float widened = factor * wide / aspect;
            uint32_t u;
            memcpy(&u, &widened, 4);
            PPC_STORE_U32(cam + 440, u);
            static bool logged = false;
            if (!std::exchange(logged, true))
                Log("camera: aspect %.4f -> %.4f (camera %08X, %dx%d)", aspect, wide, cam, w, h);
        }
    }
    __imp__sub_822C2410(ctx, base);
    PPC_STORE_U32(cam + 440, saved);
}
