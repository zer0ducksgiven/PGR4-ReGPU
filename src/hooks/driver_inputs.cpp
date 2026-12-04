// Driving inputs a 360 pad doesn't have, from a wheel's bindings (input/wheel.cpp: clutch, handbrake, gear1-gear7 and
// gearr), for player 1's car, each only when bound so the game's own controls are untouched otherwise.
//
//   Handbrake   The game's is on or off: control block +18 (action 10 of the pad's map, filled in sub_822DC420), which
//               each wheel's brake (sub_822E63C0, wheel r3, its car at +272) applies as the spec's handbrake torque
//               (car+804 -> +316) times a factor. Analog: for the player's car's wheels the byte is set while the lever
//               is past kHandbrakeFrom, and the torque scaled by the lever for that call, then put back (the cars are
//               stepped one after another on the physics thread, so no other car sees it).
//   Clutch      The game's own: the gearbox's +0x10 is how far the clutch is out. A gear change sets it to 2 and the
//               engine update (sub_822DE7F0) counts it down, and the handbrake holds it at 1 or more (the burnout).
//               The drivetrain (sub_822E4820) couples the engine to the driven wheels (sub_822DDFF8, a rigid link)
//               scaled by 1 - min(it, 1). The pedal: after the engine update it is held at the pedal's travel or more,
//               so the drive slips and goes. And the engine revs freely by the same share: its speed blended towards
//               a free-revving engine on the throttle (idle to the redline in kFreeRevUp, back in kFreeRevDown,
//               bouncing off the redline), its momentum (+0xC) made to match (inertia: the spec's +344); let out, the
//               coupling takes the revs to the wheels. The engagement at +0x14 (its base from sub_822E22B0) is only
//               the engine's load: scaling it alone held the revs down. Idle and redline are the spec's +380 and +408
//               (rpm). Cars only: bikes' engines are their own code.
//   H-shifter   No gate in the game, which shifts sequentially: when the shifter moves to a gear, one press up or down
//               each physics step (the gear latch's bytes) until the gearbox is in it (needs the game's manual
//               gearbox), then the paddles are free again until the shifter moves. Neutral holds the clutch out, while
//               the car is still in the gear the shifter chose (after a paddle shift it does nothing).
#include <atomic>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

#include "input/wheel.h"
#include "kernel/imports.h"
#include "log.h"
#include "memory.h"

PPC_FUNC_IMPL(__imp__sub_822E63C0);
PPC_FUNC_IMPL(__imp__sub_822DE7F0);

// hooks/telemetry.cpp
extern std::atomic<uint32_t> g_padControls[4];

namespace
{
constexpr float kHandbrakeFrom = 0.02f; // of the lever's travel
constexpr float kFreeRevUp = 0.6f, kFreeRevDown = 1.2f; // s from idle to the redline and back, flat out and off
constexpr float kRpm = 0.10471976f;                     // rad/s per rpm
constexpr float kStep = 1.0f / 60.0f;

// The shifter's last chosen gear (ShifterPress): neutral declutches only while the car is still in it.
std::atomic<int> g_shifterGear{ 0 };
// The free-revving engine while declutched (player 1's car).
float g_freeRev = 0;
bool g_freeRevOn = false;

bool PlayerCar(uint32_t car)
{
    if (car - 0x40000000u > 0x60000000u - 0x1000u)
        return false;
    const uint32_t controls = LoadBE32(car + 808);
    return controls && controls == g_padControls[0].load(std::memory_order_relaxed);
}

float LoadFloat(uint32_t address)
{
    const uint32_t v = LoadBE32(address);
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

void LogOnce(const char* what)
{
    static std::atomic<uint32_t> logged{ 0 };
    const uint32_t bit = what[0] == 'h' ? 1 : what[0] == 'c' ? 2 : 4;
    if (!(logged.fetch_or(bit) & bit))
        Log("driver inputs: %s", what);
}
}

// How far the clutch is out for player 1's car, 0-1: the pedal, or the shifter in neutral (in the gear it chose).
float ClutchShare(uint32_t car, const WheelInput& in)
{
    float share = in.clutchBound ? in.clutch / 255.0f : 0.0f;
    if (in.shifterBound && in.shifterGear == 0)
        if (const int chosen = g_shifterGear.load(std::memory_order_relaxed); chosen && chosen == *GuestPtr<int8_t>(car + 0xA70 + 30))
            share = 1.0f;
    return share;
}

// The engine update (gearbox r3): after it, the engine revs freely by how far the clutch is out.
PPC_FUNC(sub_822DE7F0)
{
    const uint32_t gearbox = ctx.r3.u32, car = LoadBE32(gearbox + 36);
    __imp__sub_822DE7F0(ctx, base);
    if (!PlayerCar(car))
        return;
    const float share = ClutchShare(car, WheelRead());
    const float engine = LoadFloat(gearbox + 0);
    if (share <= 0.01f)
    {
        g_freeRevOn = false;
        return;
    }
    LogOnce("clutch: the drive slips and goes, the engine revs freely");
    // The clutch out by the pedal's travel (the game's own declutch from a gear change or the handbrake stays).
    if (LoadFloat(gearbox + 16) < share)
        StoreFloat(gearbox + 16, share);
    const uint32_t spec = LoadBE32(car + 804), controls = LoadBE32(car + 808);
    const float idleRpm = LoadFloat(spec + 380), redlineRpm = LoadFloat(spec + 408), inertia = LoadFloat(spec + 344);
    const float idle = idleRpm > 300.0f && idleRpm < 3000.0f ? idleRpm * kRpm : 83.8f;
    const float redline = redlineRpm > 2000.0f && redlineRpm < 25000.0f ? redlineRpm * kRpm : 750.0f;
    if (!g_freeRevOn)
        g_freeRev = engine, g_freeRevOn = true;
    const float throttle = std::clamp(LoadFloat(controls + 4), 0.0f, 1.0f);
    const float span = redline - idle;
    g_freeRev += (throttle * span / kFreeRevUp - (1.0f - throttle) * span / kFreeRevDown) * kStep;
    if (g_freeRev >= redline) // the limiter: a bounce
        g_freeRev = redline * 0.97f;
    g_freeRev = std::clamp(g_freeRev, idle, redline);
    const float revs = engine + (g_freeRev - engine) * share;
    StoreFloat(gearbox + 0, revs);
    if (inertia > 0.0f && std::isfinite(inertia))
        StoreFloat(gearbox + 12, revs * inertia);
}

// A wheel's brake.
PPC_FUNC(sub_822E63C0)
{
    const uint32_t car = LoadBE32(ctx.r3.u32 + 272);
    const WheelInput in = PlayerCar(car) ? WheelRead() : WheelInput{};
    if (!in.handbrakeBound)
    {
        __imp__sub_822E63C0(ctx, base);
        return;
    }
    LogOnce("handbrake from the bound lever, analog");
    const uint32_t controls = LoadBE32(car + 808), spec = LoadBE32(car + 804);
    const float lever = in.handbrake / 255.0f;
    *GuestPtr<uint8_t>(controls + 18) = lever > kHandbrakeFrom ? 1 : 0;
    const float torque = LoadFloat(spec + 316);
    StoreFloat(spec + 316, torque * lever);
    __imp__sub_822E63C0(ctx, base);
    StoreFloat(spec + 316, torque);
}

// For the gearbox hooks (hooks/gear_latch.cpp), before the game's step: the press that moves the gear towards the
// shifter's, or 0; current and the gears in the gearbox's terms (-1 reverse). Only after the shifter moves, until the
// gearbox gets there (or kShifterGiveUp passes, as with the game's automatic gearbox), so the paddles work in between.
int ShifterPress(int current)
{
    constexpr auto kShifterGiveUp = std::chrono::seconds(2);
    static int8_t selected = 0;
    static int target = 0;
    static std::chrono::steady_clock::time_point since;
    const WheelInput in = WheelRead();
    if (!in.shifterBound)
        return 0;
    if (in.shifterGear != selected)
    {
        selected = in.shifterGear;
        target = selected; // neutral: nothing to do
        since = std::chrono::steady_clock::now();
        if (target)
        {
            LogOnce("shifter: to the selected gear");
            g_shifterGear.store(target, std::memory_order_relaxed);
        }
    }
    if (!target)
        return 0;
    if (target == current || std::chrono::steady_clock::now() - since > kShifterGiveUp)
    {
        target = 0;
        return 0;
    }
    return target > current ? 1 : -1;
}
