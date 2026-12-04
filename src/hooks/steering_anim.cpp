// PGR4_STEER_ANIM=input: the player's steering wheel on screen turns with their own wheel, not with the car's front
// wheels. The game draws it from the front wheels' angle as a fraction of the car's full lock: sub_82445CB8(render
// object r3, car r4) stores car+0xA9C (the fronts' angle) / the car spec's +292 (full lock, 0.63 rad for a recorded
// car) at render object+348. But the game's steering is speed-sensitive (the angle per unit of input drops from about
// 0.5 rad at 30-60 km/h to 0.28 at 150-200) and never reaches full lock from the input alone (about 0.39 rad in slow
// driving), and in a slide it adds its own countersteer. So with a 270-degree wheel matched to the game's 270 degrees,
// the one on screen turned only about half as far as the player's, less at speed, and moved by itself in slides.
// After the game's update, the player's car (its control block the one player 1's pad writes) gets the input
// itself: full input, full lock on screen. The front wheels' angle at render object+348 has the opposite sign to the
// game's processed steering input.
#include <atomic>
#include <cstdlib>
#include <cstring>

#include "kernel/imports.h"
#include "log.h"
#include "memory.h"
#include "input/wheel.h"
#include "physics/ffb_settings.h"

PPC_FUNC_IMPL(__imp__sub_82445CB8);
PPC_FUNC_IMPL(__imp__sub_82484C60);
PPC_FUNC_IMPL(__imp__sub_824AB168);

// hooks/telemetry.cpp
extern std::atomic<uint32_t> g_padControls[4];

namespace
{
bool Enabled()
{
    static const bool on = [] {
        const bool input = FfbSettingSteerAnim();
        if (input)
            Log("steering anim: the player's steering wheel follows their input (steer_anim=1)");
        return input;
    }();
    return on;
}

float LoadFloat(uint32_t address)
{
    const uint32_t v = __builtin_bswap32(*GuestPtr<uint32_t>(address));
    float f;
    memcpy(&f, &v, 4);
    return f;
}

void StoreFloat(uint32_t address, float f)
{
    uint32_t v;
    memcpy(&v, &f, 4);
    *GuestPtr<uint32_t>(address) = __builtin_bswap32(v);
}
}

// The player's car's render object, for the telemetry recorder (hooks/telemetry.cpp).
std::atomic<uint32_t> g_playerRender{ 0 };

PPC_FUNC(sub_82445CB8)
{
    const uint32_t render = ctx.r3.u32, car = ctx.r4.u32;
    __imp__sub_82445CB8(ctx, base);
    if (car - 0x40000000u > 0x60000000u - 0x1000u)
        return;
    const uint32_t controls = __builtin_bswap32(*GuestPtr<uint32_t>(car + 808));
    if (!controls || controls != g_padControls[0].load(std::memory_order_relaxed))
        return;
    g_playerRender.store(render, std::memory_order_relaxed);
    // PGR4_WATCH_STEER=<hex offset> (debugging): a watchpoint on that offset of the player's render object, to log the
    // code that writes it (with PGR4_WATCHRW=1, reads it too), e.g. 15C for the steering fraction.
    static const char* watch = getenv("PGR4_WATCH_STEER");
    if (watch)
    {
        void WatchGuestNow(uint32_t guest); // crash.cpp
        WatchGuestNow(render + uint32_t(strtoul(watch, nullptr, 16)));
    }
    if (!Enabled())
        return;
    // The wheel's own position (read every 2 ms) when there is a wheel, so nothing between it and the screen adds a
    // delay; else the game's processed steering. In the game's sense: -1 to 1, the opposite of the wheel's.
    const WheelInput wheel = WheelRead();
    // With linear steering (steer_linear) the fronts follow the wheel's whole range, so the wheel on screen does too:
    // it reaches its end at full lock, as the fronts do, rather than stopping where the scaled steering does.
    const bool linear = FfbSettingSteerLinear();
    float input = wheel.present ? -(linear ? wheel.steerFull : wheel.steer) / 32767.0f : LoadFloat(controls + 0xC);
    if (input != input)
        return;
    input = input > 1.0f ? 1.0f : input < -1.0f ? -1.0f : input;
    // +332 the steering input and +336 the game's smoothed copy of it (a blend with its last value each update), then
    // +348 the front wheels' angle as a fraction of full lock, which has the opposite sign.
    StoreFloat(render + 332, input);
    StoreFloat(render + 336, input);
    StoreFloat(render + 348, -input);
    // (render object+0xB0 is not steering: it is the car's angular velocity, copied at the end of sub_82445CB8; its
    // +4 is the yaw rate, which trails the steering by about 0.37 s.)
}

// The player's draw parameters (sub_82484C60), for sub_824AB168 below.
std::atomic<uint32_t> g_playerParams{ 0 };

// sub_82484C60(r3, draw parameters r4, r5 whose +736 is the render object): copies the render object's steering
// values into the draw parameters (+44 the steering fraction) before the car is drawn. PGR4_WATCH_PARAMS=<hex offset>
// (debugging): a watchpoint (reads too with PGR4_WATCHRW=1) on that offset of the player's draw parameters, to find
// what animates the steering wheel and the driver's hands from it.
PPC_FUNC(sub_82484C60)
{
    const uint32_t params = ctx.r4.u32, owner = ctx.r5.u32;
    __imp__sub_82484C60(ctx, base);
    if (owner + 736 == g_playerRender.load(std::memory_order_relaxed))
        g_playerParams.store(params, std::memory_order_relaxed);
    static const char* watch = getenv("PGR4_WATCH_PARAMS");
    if (watch && owner + 736 == g_playerRender.load(std::memory_order_relaxed))
    {
        void WatchGuestNow(uint32_t guest); // crash.cpp
        WatchGuestNow(params + uint32_t(strtoul(watch, nullptr, 16)));
    }
}

// sub_824AB168(r3, r4, r5): poses the steering wheel and the driver's hands. It looks up its state (r30 =
// *(*(r4+124)) + the halfword at r3+234, through sub_8249FBE0) and smooths the steering it reads from the draw
// parameters (*(r4+116), their +44) into state+368 each frame: new = (1 - f) x target + f x previous, f a decay from
// the frame time. That is what trailed the player's wheel on screen and overshot in quick turns (found with a
// watchpoint on the draw parameters' +44, PGR4_WATCH_PARAMS=2C). For the player's car the previous value is set to
// the target first, so the blend gives the target and the rest of the posing runs as the game wrote it.
PPC_FUNC(sub_824AB168)
{
    const uint32_t params = __builtin_bswap32(*GuestPtr<uint32_t>(ctx.r4.u32 + 116));
    if (Enabled() && params && params == g_playerParams.load(std::memory_order_relaxed))
    {
        const uint32_t table = __builtin_bswap32(*GuestPtr<uint32_t>(ctx.r4.u32 + 124));
        if (table)
        {
            const uint32_t state = __builtin_bswap32(*GuestPtr<uint32_t>(table)) +
                                   __builtin_bswap16(*GuestPtr<uint16_t>(ctx.r3.u32 + 234));
            if (state - 0x40000000u < 0x60000000u - 0x400u)
                *GuestPtr<uint32_t>(state + 368) = *GuestPtr<uint32_t>(params + 44); // both big-endian: copied as is
        }
    }
    __imp__sub_824AB168(ctx, base);
}
