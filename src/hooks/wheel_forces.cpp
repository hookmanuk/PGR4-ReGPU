// The game's own wheel forces. sub_823105F0(effects, six floats) turns physics into the wheel's effect blocks using the
// Wheel.DrivingEffects.Feedback.* settings; sub_822DCB18(car, player, inputs) calls it, with zeros unless the car's
// driving flags allow. PGR4_WHEEL_FF_TRACE=1 logs what arrives.
#include <cstdlib>
#include <cstring>

#include "kernel/imports.h"
#include "log.h"
#include "memory.h"

namespace
{
float LoadFloat(uint32_t address)
{
    const uint32_t v = LoadBE32(address);
    float f;
    memcpy(&f, &v, 4);
    return f;
}
}

PPC_FUNC_IMPL(__imp__sub_823105F0);

PPC_FUNC(sub_823105F0)
{
    static const bool trace = getenv("PGR4_WHEEL_FF_TRACE") != nullptr;
    if (trace)
    {
        static uint32_t calls = 0;
        if (calls++ % 90 == 0)
        {
            const uint32_t in = ctx.r4.u32;
            Log("wheel forces: in %.3f %.3f %.3f %.3f %.3f %.3f (call %u, lr %08X)", LoadFloat(in), LoadFloat(in + 4), LoadFloat(in + 8), LoadFloat(in + 12),
                LoadFloat(in + 16), LoadFloat(in + 20), calls, uint32_t(ctx.lr));
        }
    }
    __imp__sub_823105F0(ctx, base);
}
