// Force feedback from the handling: the player's car read every physics step (60 Hz, on the physics thread, from the
// gearbox step in hooks/gear_latch.cpp) and turned into a steering torque for input/wheel.cpp to play. PGR4 itself
// sends no steering force (input/wheel.h); this replaces its feel when PGR4_FFB=physics.
//
// The layers, each about -1 to 1 (positive turns the wheel right, as the game's constant force does):
//   aligning   the front tyres' self-aligning torque: each tyre's lateral force times a trail that shrinks with its
//              slip angle. The torque builds into a corner, peaks before the tyre does and falls away as the front
//              reaches and passes the limit: the wheel going light is the grip limit and understeer.
//   oversteer  the rear axle slipping more than the front, as a pull towards opposite lock from the moment the rear
//              lets go (the front tyres alone feel a slide only once the car has turned well into it).
//   texture    the difference between the front tyres' loads, high-passed: kerbs and bumps under one side.
//   impact     a decaying jolt when the body's acceleration spikes (walls, cars).
// Damping and the low-speed centring spring need the wheel's own position and speed, so the wheel thread adds them.
//
// The game's tyres, from recordings (tools/telemetry.py): front lateral force rises with slip angle to about 1.7 x the
// load around 0.15 rad. With the trail gone at kTrailZero the torque peaks near 0.10 rad, half again before that.
// The oversteer layer's direction was checked against recorded slides: it pulls the way the driver countersteered.
//
// Control: when the game's processed steering and throttle stop following the player's wheel and pedal (the AI drives
// the car after the finish, or the game ignores the inputs), the force is only a centring spring until they agree
// again.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include "input/wheel.h"
#include "log.h"
#include "memory.h"
#include "physics/car_layout.h"
#include "physics/ffb_settings.h"

namespace
{
using namespace car_layout;

constexpr float kStep = 1.0f / 60.0f;
constexpr float kGrip = 1.7f;             // front lateral force / load at the limit
constexpr float kTrailZero = 0.19f;       // rad: slip angle where the pneumatic trail is gone
constexpr float kMechanicalTrail = 0.08f; // caster's share of the trail, kept in a slide
// In a slide the caster's share rises by up to kSlideCaster: replayed on a recorded drive this takes the aligning torque
// in slides from a median of 0.39 to 0.67, and leaves it unchanged outside them. Too little was felt as the wheel not
// following the slide until the slide ended.
constexpr float kSlideCaster = 0.3f;
// Normal cornering (no slide, front below its limit) reads about 0.4 at 4-8 m/s^2 of lateral acceleration and 0.75
// at 12-16; the heaviest corners reach the soft limit near full force. (At 1 / (kGrip * 0.67) it was 0.3 and 0.55,
// which felt too light.)
constexpr float kAlignScale = 1.4f / (kGrip * 0.67f);
constexpr float kMinSlipSpeed = 2.0f;     // m/s: below this a slip angle means nothing (taken as 0)
// Oversteer: the rear's slip angle beyond the front's, both taken in the direction the rear slides, so that
// countersteering (the front's slip turning the other way) adds to it rather than hiding it. In recorded slides this
// rises with the rear letting go (the layer reaches 0.1 within a step of the rear's slip reaching 0.10 rad) and pulls
// the way the driver countersteered in 92% of the time it was strong.
// It rises over kOversteerEase rather than within a few steps: at 0.4 over 0.06 s it went from nothing to full in
// about 50 ms, which felt violent.
constexpr float kOversteerFrom = 0.02f, kOversteerFull = 0.15f; // rad
constexpr float kOversteerPull = 0.25f, kOversteerEase = 0.15f; // s
// Follow: in a slide, a spring from the player's wheel to the input that would point the front wheels along the
// direction the front axle travels, as caster does in a real car: quiet when the driver countersteers just right,
// pulling back when they countersteer too far, and resisting hard when they steer into the slide. (The game also
// countersteers by itself: in a recorded drive it added about 0.015 rad of opposite lock in small slides, 0.07 in
// medium ones and 0.27 in big ones, so the fronts' own slip and force stay small and the tyre forces alone pulled the
// wheel little until the slide was violent.) The front wheels' heading per unit of the game's input, and its centre,
// are learnt in calm driving per car. It only acts in a slide (full from kFollowGate of slide): in normal cornering the
// fronts need their slip angle, and a spring towards zero slip would only fight the driver. Replayed on a drive it
// pushed back 0.3 on average when the wheel was more than 0.3 of its range from the travel direction, 0.05 when within
// 0.1 of it, and 0.015 outside slides (at a stiffness of 0.8; kFollowSpring is firmer).
constexpr float kFollowSpring = 1.2f, kFollowMax = 0.8f, kFollowGate = 0.03f; // rad of slide
constexpr float kFollowEase = 0.06f;                    // s
constexpr float kHeadingPerInputStart = -0.25f;         // rad of front heading per unit of the game's input
constexpr float kHeadingCentreStart = -1.5707963f;      // rad: the front heading at no input, against the side axis
// Scrub: a tyre past its grip peak (the fronts' lateral force tops out about 0.12-0.15 rad, the rears' about 0.09) as
// a vibration, growing to full kScrubRange past the peak.
constexpr float kFrontPeak = 0.12f, kRearPeak = 0.09f, kScrubRange = 0.15f;
float SmoothStep(float x)
{
    x = std::clamp(x, 0.0f, 1.0f);
    return x * x * (3.0f - 2.0f * x);
}
constexpr float kLoadAverage = 5.0f;      // s: how slowly the front load reference follows
constexpr float kTextureCut = 0.05f;      // s: the texture's high-pass
constexpr float kImpactThreshold = 40.0f, kImpactFull = 250.0f; // m/s^2 of body acceleration
constexpr float kImpactDecay = 0.08f;     // s
// Control: how far the game's steering and throttle may be from the wheel's before they disagree, and for how long.
constexpr float kSteerMismatch = 0.12f, kThrottleMismatch = 0.35f;
constexpr float kLoseControlAfter = 0.4f, kRegainControlAfter = 1.0f; // s

struct Vec
{
    float x, y, z;
    Vec operator+(Vec o) const { return { x + o.x, y + o.y, z + o.z }; }
    Vec operator-(Vec o) const { return { x - o.x, y - o.y, z - o.z }; }
    float Dot(Vec o) const { return x * o.x + y * o.y + z * o.z; }
    Vec Cross(Vec o) const { return { y * o.z - z * o.y, z * o.x - x * o.z, x * o.y - y * o.x }; }
    float Length() const { return std::sqrt(Dot(*this)); }
};

float F(uint32_t address)
{
    uint32_t v = __builtin_bswap32(*GuestPtr<uint32_t>(address));
    float f;
    memcpy(&f, &v, 4);
    return std::isfinite(f) ? f : 0.0f;
}

Vec V(uint32_t address)
{
    return { F(address), F(address + 4), F(address + 8) };
}

float Gain(const char* env, float fallback)
{
    const char* v = getenv(env);
    return v && *v ? float(atof(v)) / 100.0f : fallback;
}

// The engine for the wheel thread's redline buzz, limiter and gear jolts: gear changes counted here, revs as a
// fraction of the redline.
struct Engine
{
    int gear = 0;
    uint32_t shifts = 0;
    bool down = false;
    float maxEngine = 0;           // cars: the fastest the engine has turned, should the spec's redline be missing
    float topSpeed[10] = {};       // bikes: the fastest seen in each gear, m/s
    float lastSpeed = 0, limiting = 0; // bikes: s at the top of the gear on full throttle without gaining speed
    bool logged = false;

    void Gear(int g)
    {
        if (g != gear && gear != 0 && g != 0)
            shifts++, down = g < gear;
        gear = g;
    }
};
constexpr float kLimiterRevs = 0.985f, kLimiterThrottle = 0.5f;

struct State
{
    Engine engine;
    uint32_t car = 0;
    float frontLoad = 0;  // the averaged reference, N
    float textureLow = 0; // the texture's slow part
    float impact = 0;
    float oversteerShare = 0; // how much the car oversteers, 0 to 1, eased
    float headingPerInput = kHeadingPerInputStart, headingCentre = kHeadingCentreStart, follow = 0;
    bool control = true;
    float disagree = 0, agree = 0; // s the game's inputs have disagreed or agreed with the wheel's
    // The last 2 s, for the log.
    float lo = 1e9f, hi = -1e9f, slip = 0, over = 0, fol = 0;
    int steps = 0;
};
State g_state;
}

bool FfbPhysicsMode()
{
    static const bool on = [] {
        const bool physics = FfbSettingPhysics();
        Log("ffb: %s", physics ? "from the handling (ffb_model=physics, the default)" : "the game's own rumble (ffb_model=game)");
        return physics;
    }();
    return on;
}

// The player's car after the game's physics step, and its control block.
void FfbPhysicsStep(uint32_t car, uint32_t controls)
{
    if (!FfbPhysicsMode() || car - 0x40000000u > 0x60000000u - 0x1000u || controls - 0x40000000u > 0x60000000u - 0x100u)
        return;
    // The strengths (physics/ffb_settings.h): texture's default is 0.3 and impact's 0.5 of their raw size.
    const FfbGains g = FfbCurrentGains();
    const float alignGain = g.align, oversteerGain = g.oversteer, textureGain = 0.3f * g.texture, impactGain = 0.5f * g.impact,
                scrubGain = g.scrub, followGain = g.follow;
    State& s = g_state;
    if (s.car != car) // a new race, car or restart
    {
        s = State{};
        s.car = car;
    }

    // Who drives: the game's processed inputs against the wheel's.
    const WheelInput in = WheelRead();
    const bool disagree = std::fabs(F(controls + kCtlSteer) + in.steer / 32767.0f) > kSteerMismatch ||
                          std::fabs(F(controls + kCtlThrottle) - in.gas / 255.0f) > kThrottleMismatch;
    s.disagree = disagree ? s.disagree + kStep : 0.0f;
    s.agree = disagree ? 0.0f : s.agree + kStep;
    if (s.control && s.disagree >= kLoseControlAfter)
    {
        s.control = false;
        Log("ffb: the game's inputs no longer follow the wheel (the AI drives, or the inputs are ignored): centring only");
    }
    else if (!s.control && s.agree >= kRegainControlAfter)
    {
        s.control = true;
        Log("ffb: the player drives again");
    }

    const Vec velocity = V(car + kVelocity), spin = V(car + kAngVelocity), position = V(car + kPosition);
    const float speed = F(car + kSpeed);

    // Each tyre's slip angle at its contact point (signed: the contact's sideways speed along the wheel's lateral
    // axis); the fronts' lateral force and load.
    float slip[4], lateralForce[2] = {}, loads[2] = {};
    for (uint32_t k = 0; k < 4; k++)
    {
        const uint32_t w = car + Wheel(k);
        const Vec lateral = V(w + kWheelAxisLat), longitudinal = V(w + kWheelAxisLong);
        const Vec contact = velocity + spin.Cross(V(w + kWheelPosition) - position);
        const float along = contact.Dot(longitudinal), across = contact.Dot(lateral);
        slip[k] = std::fabs(along) > kMinSlipSpeed ? std::atan2(across, std::fabs(along)) : 0.0f;
        if (k < 2)
        {
            loads[k] = std::max(0.0f, F(w + kWheelLoad));
            lateralForce[k] = V(car + WheelTail(k) + kWheelTailForce).Dot(lateral);
        }
    }
    const float frontLoad = loads[0] + loads[1];
    s.frontLoad = s.frontLoad <= 0 ? std::max(frontLoad, 1000.0f) : s.frontLoad + (frontLoad - s.frontLoad) * (kStep / kLoadAverage);

    // How much the car oversteers, 0 to 1: the rear's slip beyond the front's (eased).
    const float frontSlip = (slip[0] + slip[1]) * 0.5f, rearSlip = (slip[2] + slip[3]) * 0.5f;
    const float rearSide = std::copysign(1.0f, rearSlip);
    const float excess = std::fabs(rearSlip) - frontSlip * rearSide;
    s.oversteerShare += (SmoothStep((excess - kOversteerFrom) / (kOversteerFull - kOversteerFrom)) - s.oversteerShare) *
                        std::min(1.0f, kStep / kOversteerEase);

    // The fronts' aligning torque. The force follows the processed steering's sign, the opposite of the wheel's (right is
    // positive on the wheel, left in the game's steering): force times trail resists the wheel's turn. In a slide the
    // caster's share grows (kSlideCaster): the pneumatic trail is gone, but the saturated tyres still turn the wheel
    // towards the direction of travel until the fronts point along it.
    const float caster = kMechanicalTrail + kSlideCaster * s.oversteerShare;
    float aligning = 0;
    for (uint32_t k = 0; k < 2; k++)
        aligning += lateralForce[k] * (std::max(0.0f, 1.0f - std::fabs(slip[k]) / kTrailZero) + caster);
    aligning *= kAlignScale / std::max(s.frontLoad, 1000.0f);

    // Oversteer also pulls towards opposite lock (against the rear's slip).
    const float oversteer = -rearSide * s.oversteerShare * kOversteerPull;

    // Follow: angles around the car's up axis, from its side axis. The fronts' heading (their longitudinal axis) and the
    // way their contact points travel, turned to the same sense as the heading (the axis points backwards for some
    // cars), averaged over the two.
    const float gameInput = F(controls + kCtlSteer);
    const Vec sideAxis = V(car + kAxisSide), upAxis = V(car + kAxisUp);
    auto angle = [&](Vec v) { return std::atan2(sideAxis.Cross(v).Dot(upAxis), sideAxis.Dot(v)); };
    auto wrap = [](float a) { return std::remainder(a, 6.2831853f); };
    float heading = 0, travel = 0;
    bool travelKnown = true;
    for (uint32_t k = 0; k < 2; k++)
    {
        const uint32_t w = car + Wheel(k);
        const Vec longitudinal = V(w + kWheelAxisLong);
        const Vec contact = velocity + spin.Cross(V(w + kWheelPosition) - position);
        const float h = angle(longitudinal);
        heading += h;
        if (contact.Length() < kMinSlipSpeed)
            travelKnown = false;
        else // the travel's angle in the heading's sense, kept within half a turn of the heading
            travel += h + wrap(angle(contact) + (contact.Dot(longitudinal) < 0 ? 3.1415927f : 0.0f) - h);
    }
    heading *= 0.5f, travel *= 0.5f;
    // The heading against the input, learnt in calm driving (no slide, moving): its centre with the input near zero,
    // its rate with a clear input.
    if (excess < 0.0f && speed > 8.0f)
    {
        if (std::fabs(gameInput) < 0.02f)
            s.headingCentre += wrap(heading - s.headingCentre) * 0.01f;
        else if (std::fabs(gameInput) > 0.05f)
        {
            const float rate = wrap(heading - s.headingCentre) / gameInput;
            if (rate * kHeadingPerInputStart > 0 && std::fabs(rate) < 1.0f) // same sign, sane size
                s.headingPerInput += (rate - s.headingPerInput) * 0.01f;
        }
    }
    float followTarget = 0;
    if (travelKnown && speed > 10.0f)
    {
        // The input that would point the fronts along their travel; towards it on the wheel (whose sign is the
        // opposite of the game's input).
        const float travelInput = wrap(travel - s.headingCentre) / s.headingPerInput;
        followTarget = std::clamp(kFollowSpring * (gameInput - travelInput) * SmoothStep(excess / kFollowGate), -kFollowMax, kFollowMax);
    }
    s.follow += (followTarget - s.follow) * std::min(1.0f, kStep / kFollowEase);

    // Scrub: the tyre furthest past its peak.
    float past = 0;
    for (uint32_t k = 0; k < 4; k++)
        past = std::max(past, (std::fabs(slip[k]) - (k < 2 ? kFrontPeak : kRearPeak)) / kScrubRange);
    const float scrub = SmoothStep(past);

    // Texture: one side's load against the other's, the slow part taken out.
    const float side = (loads[0] - loads[1]) / std::max(s.frontLoad, 1000.0f);
    s.textureLow += (side - s.textureLow) * std::min(1.0f, kStep / kTextureCut);
    const float texture = side - s.textureLow;

    // Impacts: the body's acceleration well past anything driving makes, as a jolt to the side it came from.
    const Vec accel = V(car + kAccel);
    const float a = accel.Length();
    s.impact *= std::exp(-kStep / kImpactDecay);
    if (a > kImpactThreshold)
    {
        const float hit = std::min(1.0f, (a - kImpactThreshold) / (kImpactFull - kImpactThreshold));
        const float sideways = accel.Dot(V(car + kAxisSide)) / a;
        if (std::fabs(hit * sideways) > std::fabs(s.impact))
            s.impact = hit * sideways;
    }

    // The engine: its speed (gearbox+0, rad/s) against the redline in the car's spec (car+804 -> +408, which the engine
    // update compares it with, and the dashboard shows); the gear at gearbox+30.
    Engine& e = s.engine;
    const uint32_t gearbox = car + kGearbox;
    const float engineSpeed = F(gearbox + 0);
    e.Gear(*GuestPtr<int8_t>(gearbox + 30));
    e.maxEngine = std::max(e.maxEngine, engineSpeed);
    const uint32_t spec = __builtin_bswap32(*GuestPtr<uint32_t>(car + 804));
    // The spec's redline: in rpm when it reads like rpm (the engine update scales it before comparing), else rad/s;
    // anything else and the fastest the engine has turned stands in.
    const float specRedline = spec - 0x40000000u < 0x60000000u - 0x200u ? F(spec + 408) : 0.0f;
    float redline = specRedline > 2000.0f && specRedline < 25000.0f ? specRedline * 0.10471976f
                  : specRedline > 100.0f && specRedline < 2000.0f ? specRedline
                  : std::max(e.maxEngine, 100.0f);
    if (!e.logged && speed > 5.0f)
    {
        e.logged = true;
        Log("ffb: engine redline %.0f rad/s (%.0f rpm; the spec says %.1f), the engine at %.0f rad/s so far", redline,
            redline * 9.5493f, specRedline, e.maxEngine);
    }
    const float revs = engineSpeed / redline;

    WheelPhysicsForce out;
    out.control = s.control;
    out.speed = speed;
    out.revs = revs;
    out.limiter = revs >= kLimiterRevs && F(controls + kCtlThrottle) > kLimiterThrottle;
    out.shifts = e.shifts, out.shiftDown = e.down;
    if (s.control)
    {
        out.aligning = std::clamp(aligning * alignGain, -1.5f, 1.5f);
        out.oversteer = std::clamp(oversteer * oversteerGain, -1.0f, 1.0f);
        out.texture = std::clamp(texture * textureGain, -0.5f, 0.5f);
        out.impact = std::clamp(s.impact * impactGain, -1.0f, 1.0f);
        out.scrub = std::clamp(scrub * scrubGain, 0.0f, 2.0f);
        out.follow = std::clamp(s.follow * followGain, -1.0f, 1.0f);
    }
    WheelPhysicsUpdate(out);

    s.lo = std::min(s.lo, out.aligning), s.hi = std::max(s.hi, out.aligning);
    s.slip = std::max(s.slip, std::max(std::fabs(slip[0]), std::fabs(slip[1]))), s.over = std::max(s.over, std::fabs(out.oversteer)), s.fol = std::max(s.fol, std::fabs(out.follow));
    if (++s.steps >= 120)
    {
        Log("ffb: last 2 s: aligning %+.2f..%+.2f, oversteer up to %.2f, follow up to %.2f, front slip up to %.3f rad, front load %.0f N (average %.0f), %.0f km/h, gear %d, revs %.2f%s, %u shifts%s",
            s.lo, s.hi, s.over, s.fol, s.slip, frontLoad, s.frontLoad, speed * 3.6f, e.gear, revs, out.limiter ? " (limiter)" : "",
            e.shifts, s.control ? "" : ", not in control");
        s.lo = 1e9f, s.hi = -1e9f, s.slip = 0, s.over = 0, s.fol = 0, s.steps = 0;
    }
}

// Bikes (from the bike gearbox step, hooks/gear_latch.cpp, player 1's bike): a bike shares the car's rigid body
// (velocity +0x60, angular velocity +0x70, orientation +0x80, position +0xB0, speed +0xC0, body acceleration +0x40,
// confirmed in a recorded ride) but not its wheels, which are not mapped yet. So its force comes from the body alone:
//   centring   a spring on the wheel's position that stiffens with speed (a bike's gyroscopic and trail stability)
//              and with cornering (lateral acceleration, speed x yaw rate);
//   scrub      the vibration of a slide: the body moving sideways against where it points (body slip angle);
//   texture    the body's vertical acceleration, high-passed: bumps and kerbs;
//   impact     as for cars.
// Not in control (bike+20 non-zero: the AI rides it, as after the finish; hooks/gear_latch.cpp counts a player as
// riding only when it is zero): centring only, as for cars. PGR4_FFB_BIKE (percent) scales the centring.
namespace
{
constexpr float kBikeCentringRest = 0.10f, kBikeCentringSpeed = 0.35f, kBikeCentringPerG = 0.30f;
constexpr float kBikeSpeedFull = 30.0f;                      // m/s
constexpr float kBikeSlideFrom = 0.12f, kBikeSlideRange = 0.20f; // rad of body slip (above 0.08 in 23% of a recorded ride, 0.12 is past the 85th percentile)
constexpr float kBikeLimiterAfter = 0.3f;                    // s at the top of a gear, flat out, before it counts as the limiter
constexpr float kBikeTextureGain = 0.010f;                   // per m/s^2 of vertical acceleration, high-passed

struct BikeState
{
    uint32_t bike = 0;
    float verticalLow = 0, impact = 0;
    Engine engine;
    int steps = 0;
    float maxCentring = 0, maxSlip = 0;
};
BikeState g_bike;
}

void FfbBikeStep(uint32_t bike, uint32_t gearbox)
{
    if (!FfbPhysicsMode() || bike - 0x40000000u > 0x60000000u - 0x1000u)
        return;
    const FfbGains g = FfbCurrentGains();
    const float bikeGain = g.bike, textureGain = g.texture, impactGain = 0.5f * g.impact, scrubGain = g.scrub;
    BikeState& s = g_bike;
    if (s.bike != bike)
    {
        s = BikeState{};
        s.bike = bike;
    }
    const bool control = __builtin_bswap32(*GuestPtr<uint32_t>(bike + 20)) == 0;
    const float speed = F(bike + kSpeed), yawRate = F(bike + kYawRate);
    const Vec velocity = V(bike + kVelocity), side = V(bike + kAxisSide), rear = V(bike + kAxisRear), up = V(bike + kAxisUp);

    // Centring: stiffer with speed and with cornering.
    const float lateralG = std::fabs(speed * yawRate) / 9.81f;
    const float centring = (kBikeCentringRest + kBikeCentringSpeed * std::min(1.0f, speed / kBikeSpeedFull) +
                            kBikeCentringPerG * std::min(1.5f, lateralG)) * bikeGain;

    // Slide: the body slip angle.
    const float along = velocity.Dot(rear), across = velocity.Dot(side);
    const float slip = speed > kMinSlipSpeed ? std::atan2(std::fabs(across), std::fabs(along)) : 0.0f;
    const float scrub = SmoothStep((slip - kBikeSlideFrom) / kBikeSlideRange);

    // Texture: vertical acceleration with its slow part (gravity, long dips) taken out.
    const Vec accel = V(bike + kAccel);
    const float vertical = accel.Dot(up);
    s.verticalLow += (vertical - s.verticalLow) * std::min(1.0f, kStep / kTextureCut);
    const float texture = (vertical - s.verticalLow) * kBikeTextureGain * textureGain;

    // Impacts: as for cars.
    const float a = accel.Length();
    s.impact *= std::exp(-kStep / kImpactDecay);
    if (a > kImpactThreshold)
    {
        const float hit = std::min(1.0f, (a - kImpactThreshold) / (kImpactFull - kImpactThreshold));
        const float sideways = accel.Dot(side) / a;
        if (std::fabs(hit * sideways) > std::fabs(s.impact))
            s.impact = hit * sideways;
    }

    // The engine: bikes keep no engine speed where it was found, so the revs are the speed against the fastest seen in
    // the gear (the bike shifts or limits there), the limiter that top on full throttle (the bike's throttle input at
    // +3216) without gaining speed for kBikeLimiterAfter. The gear is at the bike gearbox's +12.
    Engine& e = s.engine;
    const int gear = int32_t(__builtin_bswap32(*GuestPtr<uint32_t>(gearbox + 12)));
    e.Gear(gear);
    float revs = 0;
    bool limiter = false;
    if (gear >= 1 && gear < 10)
    {
        float& top = e.topSpeed[gear];
        top = std::max(top, speed);
        if (top > 5.0f)
            revs = speed / top;
        const bool flatOut = F(bike + 3216) > 0.9f && revs > 0.99f && speed - e.lastSpeed < 0.01f;
        e.limiting = flatOut ? e.limiting + kStep : 0.0f;
        limiter = e.limiting > kBikeLimiterAfter;
    }
    e.lastSpeed = speed;

    WheelPhysicsForce out;
    out.bike = true;
    out.control = control;
    out.speed = speed;
    out.revs = revs;
    out.limiter = limiter;
    out.shifts = e.shifts, out.shiftDown = e.down;
    if (control)
    {
        out.centring = centring;
        out.scrub = std::clamp(scrub * scrubGain, 0.0f, 2.0f);
        out.texture = std::clamp(texture, -0.3f, 0.3f);
        out.impact = std::clamp(s.impact * impactGain, -1.0f, 1.0f);
    }
    WheelPhysicsUpdate(out);

    s.maxCentring = std::max(s.maxCentring, out.centring), s.maxSlip = std::max(s.maxSlip, slip);
    if (++s.steps >= 120)
    {
        Log("ffb: bike, last 2 s: centring up to %.2f, body slip up to %.3f rad, %.0f km/h%s", s.maxCentring, s.maxSlip,
            speed * 3.6f, control ? "" : ", not in control");
        s.maxCentring = 0, s.maxSlip = 0, s.steps = 0;
    }
}
