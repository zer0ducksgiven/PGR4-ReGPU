#pragma once
// Where PGR4 keeps a car's physics state, found with the telemetry recorder (hooks/telemetry.cpp, tools/telemetry.py)
// from a 95 s drive (a Ford, standing start with a burnout, braking, corners both ways, into a barrier) and correlated
// against speed and yaw rate derived from the car's own position and orientation. Offsets into the car struct
// (gearbox+36, as hooks/gear_latch.cpp finds it); big-endian floats; vectors are 16-byte slots (x, y, z, pad), world
// frame unless noted. Units are SI as far as checked: metres, m/s, rad, N.
//
// Confirmed by behaviour (r = Pearson correlation over the drive):
//   speed matches the change of position exactly; yaw rate matches the change of heading; the front steer angle
//   follows the steering input (r = -0.97); each wheel's load swaps side to side in corners and sums to the car's
//   weight at rest (4310 + 4310 + 3386 + 3386 N: 1570 kg, a front-heavy car); wheel spin x 0.305 m = road speed;
//   the tyre force projected on the wheel's lateral axis follows cornering with the same sign on all four wheels.
// Not yet confirmed: which of wheel 0 and 1 is left; slip angle (wheel +154 is a candidate); the units of the
//   longitudinal slip candidates.
#include <cstdint>

namespace car_layout
{
// The rigid body
constexpr uint32_t kAccel = 0x40;       // vector: linear acceleration (spikes into the thousands on impact)
constexpr uint32_t kAngAccel = 0x50;    // vector: angular acceleration
constexpr uint32_t kVelocity = 0x60;    // vector: m/s
constexpr uint32_t kAngVelocity = 0x70; // vector: rad/s; +4 (y) is the yaw rate
constexpr uint32_t kYawRate = 0x74;
constexpr uint32_t kRotation = 0x80;    // 3 rows of 16 bytes: +0x80 the car's X (side) axis, +0x90 up, +0xA0 its Z axis,
                                        // which points to the rear (the front wheels sit at -1.35 m along it)
constexpr uint32_t kAxisSide = 0x80, kAxisUp = 0x90, kAxisRear = 0xA0;
constexpr uint32_t kPosition = 0xB0;    // vector: m
constexpr uint32_t kSpeed = 0xC0;       // m/s (copies at 0x1D0, 0x3DC)
constexpr uint32_t kForce = 0x390;      // vector: force on the body this step (N, large)
constexpr uint32_t kTorque = 0x3A0;     // vector: torque on the body this step
constexpr uint32_t kGearbox = 0xA70;    // the gearbox struct sits inside the car (each step's gearbox - car); +0 the engine (rad/s),
                                        // +4 the throttle, +30 the gear (a byte, -1 reverse)
constexpr uint32_t kControls = 0x328;   // pointer to the control block (also at car+808 = 0x328)

// The wheels: four blocks of kWheelStride from kWheels. 0 and 1 front (they steer), 2 and 3 rear; 0 and 2 on the
// side of the car's +X axis. Some of a wheel's fields sit at the start of the next block (kWheelTail).
constexpr uint32_t kWheels = 0x440, kWheelStride = 0x170, kWheelCount = 4;
constexpr uint32_t kWheelAngle = 0x90;       // rotation, 0 to 2 pi
constexpr uint32_t kWheelSteer = 0x98;       // steer angle, rad (front only: about +-0.27 at full input)
constexpr uint32_t kWheelLoad = 0xA4;        // vertical load, N (0 in the air)
constexpr uint32_t kWheelSpin = 0xAC;        // angular speed, rad/s
constexpr uint32_t kWheelPosition = 0xB0;    // vector: the wheel's position
constexpr uint32_t kWheelNormal = 0xC0;      // vector: the contact normal (tilts on kerbs and walls)
constexpr uint32_t kWheelAxisLat = 0xD0;     // vector: the wheel's lateral axis (turns with steering)
constexpr uint32_t kWheelAxisLong = 0xE0;    // vector: the wheel's longitudinal axis
constexpr uint32_t kWheelSpring = 0x150;     // suspension force, N (can go negative)
// In the next block (wheel k's at kWheels + (k + 1) * kWheelStride + ...):
constexpr uint32_t kWheelTailLoadRatio = 0x18; // load / some reference (r = 1.000 with kWheelLoad)
constexpr uint32_t kWheelTailForce = 0x40;     // vector: the tyre's force; dot kWheelAxisLat = lateral force,
                                               // dot kWheelAxisLong = longitudinal force (N, about +-15000)
constexpr uint32_t kWheelTailSlip = 0x60;      // longitudinal slip candidate (rears reach 2.5 in a burnout)

constexpr uint32_t Wheel(uint32_t k) { return kWheels + k * kWheelStride; }
constexpr uint32_t WheelTail(uint32_t k) { return kWheels + (k + 1) * kWheelStride; }

// The control block (car+0x328 -> it), floats after the game's own processing
constexpr uint32_t kCtlThrottle = 0x4; // 0 to 1
constexpr uint32_t kCtlBrake = 0x8;    // 0 to 1
constexpr uint32_t kCtlSteer = 0xC;    // about -0.48 to 0.42 in the recording: already limited by the game
constexpr uint32_t kCtlGearUp = 0x10, kCtlGearDown = 0x11;
}
