#pragma once
// Force feedback from the handling: its switches and the strength of each effect, from settings.ini (the launcher's
// wheel page) or the environment, which wins. The strengths are a share of each effect's default (settings.ini in
// percent, 0-200; 100 the default), re-read within a second of the file changing, so they can be tuned with the game
// running. The switches are read once, at start.
//
//   settings.ini     environment            what
//   ffb_model        PGR4_FFB               physics (default): force feedback from the handling; game: the game's own
//                                           rumble (the older ffb_mode key is ignored)
//   steer_anim       PGR4_STEER_ANIM        1 (input): the on-screen steering wheel follows the player's wheel
//   shifter_clutch   PGR4_SHIFTER_CLUTCH    1: the H-shifter's gears go in only with the clutch pressed (hooks/driver_inputs.cpp)
//   steer_linear     PGR4_STEER_LINEAR      1: the front wheels turn with the input at a fixed ratio (hooks/steering_linear.cpp)
//   ffb_align        PGR4_FFB_ALIGN         cars: the front tyres' aligning torque (weight, the grip limit, understeer)
//   ffb_oversteer    PGR4_FFB_OVERSTEER     cars: the pull towards opposite lock when the rear slides
//   ffb_follow       PGR4_FFB_FOLLOW        cars: in a slide, the spring towards the direction of travel
//   ffb_bike         PGR4_FFB_BIKE          bikes: the centring that stiffens with speed and cornering
//   ffb_scrub        PGR4_FFB_SCRUB         the vibration of tyres past their grip
//   ffb_texture      PGR4_FFB_TEXTURE       kerbs and bumps
//   ffb_impact       PGR4_FFB_IMPACT        walls and contact
//   ffb_damping      PGR4_FFB_DAMPING       damping, rising with speed
//   ffb_spring       PGR4_FFB_SPRING        the centring spring at low speed, and while not in control
//   ffb_engine       PGR4_FFB_ENGINE        the buzz near the redline
//   ffb_limiter      PGR4_FFB_LIMITER       the rev limiter's buzz and jolts
//   ffb_shift        PGR4_FFB_SHIFT         the jolt of a gear change
//   ffb_rumble       PGR4_FFB_RUMBLE        the game's own rumble on top (default 0)
//   ffb_bumpstop     PGR4_FFB_BUMPSTOP      the bump stop at the end of the steering's range (cars: 270 degrees with
//                                           the game's steering, car_rotation with linear steering; bikes:
//                                           bike_rotation), as a share of the wheel's full force (not scaled by the
//                                           strength setting, so it can reach the wheel's maximum)
//   bike_rotation    PGR4_BIKE_ROTATION     degrees of the wheel's rotation that steer a bike lock to lock (0: as cars)
//   car_rotation     PGR4_CAR_ROTATION      with linear steering, degrees that steer a car lock to lock (0: the whole
//                                           wheel)
struct FfbGains
{
    float align = 1, oversteer = 1, follow = 1, bike = 1, scrub = 1, texture = 1, impact = 1, damping = 1, spring = 1,
          engine = 1, limiter = 1, shift = 1, rumble = 0, bumpstop = 1;
    float bikeRotation = 0; // degrees, 0 off
    float carRotation = 0;  // degrees, 0 the whole wheel (linear steering)
};

// The current strengths (each 1 at its default).
FfbGains FfbCurrentGains();
// The switches.
bool FfbSettingPhysics();
bool FfbSettingSteerAnim();
bool FfbSettingSteerLinear();
bool FfbSettingShifterClutch();
