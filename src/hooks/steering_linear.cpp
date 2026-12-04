// steer_linear=1 (PGR4_STEER_LINEAR=1): the player's front wheels turn with the steering input at a fixed ratio, full
// input full lock, with nothing of the game's in between.
//
// The game's own steering: once a physics step, before the step is integrated, the steering controller sub_822E3DA8
// (r3 the car's steering, car+0xA98: +0 the car, +4 the fronts' angle, car+0xA9C; f1 the step's time; called from
// sub_822E52C0) moves the angle towards the input times the car's full lock (the spec, car+804 -> +292), but by a
// limited amount each step that shrinks with speed: in recorded drives the angle per unit of input dropped from about
// 0.5 rad at 30-60 km/h to 0.13-0.28 at 100-200, and slow driving never got past about 0.39 of a 0.63 full lock. Then
// the Runge-Kutta step (sub_822E5850) works the tyres' forces out at its in-between points (sub_822E4820), moving the
// car there with sub_822E30A8, which also clamps the angle to full lock. Here, after the controller and after each
// sub_822E30A8 on the player's car, the angle is the input times the full lock (found with a watchpoint on the angle:
// setting it only in sub_822E30A8 was undone by the controller each step). The input's speed sensitivity, smoothing
// and countersteer are the player's own. The ratio: full lock at car_rotation lock to lock, or the wheel's whole range
// (WheelInput::steerFull, not scaled to the game's 270 degrees, which would reach full lock a third of the way round on
// a 900 degree wheel); input/wheel.cpp puts a bump stop there. Cars only: bikes steer in their own code.
//
// The input: the player's wheel (read every 2 ms) while the game's control block agrees with it (within the last
// kAgreeFor, so a quick turn the block trails doesn't count as disagreeing), so nothing adds a delay; else the
// control block's steering (+0xC: a pad, or the game driving the car itself after a race, when the two disagree). In
// the game's sense, -1 to 1: the opposite of the wheel's and of the fronts' angle.
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include "input/wheel.h"
#include "kernel/imports.h"
#include "log.h"
#include "memory.h"
#include "physics/ffb_settings.h"

PPC_FUNC_IMPL(__imp__sub_822E30A8);
PPC_FUNC_IMPL(__imp__sub_822E3DA8);

// hooks/telemetry.cpp
extern std::atomic<uint32_t> g_padControls[4];

namespace
{
constexpr float kAgree = 0.12f; // the wheel and the control block's steering, of the full range
constexpr auto kAgreeFor = std::chrono::milliseconds(400);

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

bool On()
{
    static const bool on = [] {
        const bool linear = FfbSettingSteerLinear();
        if (linear)
            Log("steering: linear, the player's front wheels turn with the input at a fixed ratio (steer_linear=1)");
        return linear;
    }();
    return on;
}

// The player's car's fronts at the input times full lock; other cars are left alone.
void Linear(uint32_t car)
{
    if (car - 0x40000000u > 0x60000000u - 0x1000u)
        return;
    const uint32_t controls = __builtin_bswap32(*GuestPtr<uint32_t>(car + 808));
    if (!controls || controls != g_padControls[0].load(std::memory_order_relaxed))
        return;
    const uint32_t spec = __builtin_bswap32(*GuestPtr<uint32_t>(car + 804));
    if (spec - 0x40000000u > 0x60000000u - 0x1000u)
        return;
    const float lock = LoadFloat(spec + 292);
    // Each car the player drives: its full lock, to see how much it differs between cars (per car steering rotation).
    static uint32_t loggedSpec = 0;
    if (spec != loggedSpec)
    {
        loggedSpec = spec;
        Log("steering: player's car %08X (spec %08X): full lock %.3f rad, %.1f degrees at the front wheels", car, spec, lock,
            lock * 57.29578f);
    }
    if (!On())
        return;
    float input = LoadFloat(controls + 0xC);
    if (!(lock > 0.05f && lock < 1.6f) || input != input)
        return;
    static std::chrono::steady_clock::time_point agreed;
    const WheelInput wheel = WheelRead();
    if (wheel.present)
    {
        // Agreement is checked on the scaled steering (what the game's control block gets), then the full range used.
        const float w = -wheel.steer / 32767.0f;
        const auto now = std::chrono::steady_clock::now();
        if (std::fabs(w - input) < kAgree)
            agreed = now;
        if (now - agreed < kAgreeFor)
            input = -wheel.steerFull / 32767.0f;
    }
    input = input > 1.0f ? 1.0f : input < -1.0f ? -1.0f : input;
    StoreFloat(car + 0xA9C, -input * lock);
}
}

// The steering controller (r3 the car's steering, car+0xA98).
PPC_FUNC(sub_822E3DA8)
{
    const uint32_t car = ctx.r3.u32 - 0xA98;
    __imp__sub_822E3DA8(ctx, base);
    Linear(car);
}

// The car moved through part of the step (r3 the car).
PPC_FUNC(sub_822E30A8)
{
    const uint32_t car = ctx.r3.u32;
    __imp__sub_822E30A8(ctx, base);
    Linear(car);
}
