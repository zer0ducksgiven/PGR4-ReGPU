#pragma once
// Racing wheels through SDL3 (input/wheel.cpp): the wheel and its pedals as an Xbox 360 wheel on
// player 1, and the game's force feedback played on it.
#include <cstdint>

#include "input/wheel_effects.h"

// Starts the wheel thread (once; PGR4_NO_WHEEL=1 never does).
void WheelStart();
// Every force off now, for good (exits and crashes).
void WheelStop();

struct WheelInput
{
    bool present = false; // a wheel is connected
    int16_t steer = 0;    // the left stick's X
    int16_t steerFull = 0; // linear steering's: the wheel over car_rotation (or its whole range), not scaled to 270 degrees
    uint8_t gas = 0, brake = 0;
    uint16_t buttons = 0; // XINPUT_GAMEPAD_* bits
    // Inputs a 360 pad doesn't have (hooks/driver_inputs.cpp drives the game with them), each only when bound:
    // an analog clutch and handbrake (0-255), and an H-shifter's gear (1-7, -1 reverse, 0 neutral).
    bool clutchBound = false, handbrakeBound = false, shifterBound = false;
    uint8_t clutch = 0, handbrake = 0;
    int8_t shifterGear = 0;
};
WheelInput WheelRead();
bool WheelHasForceFeedback();

// The game's XInputdFF* calls (kernel/wheel_ff.cpp).
void WheelFfDefine(const wheel::Effect& e);
void WheelFfOperate(uint32_t block, uint32_t op);
void WheelFfControl(uint32_t command);
void WheelFfDeviceGain(uint32_t gain);
// The game's rumble for the wheel (XInputdFFSetRumble: the 360 controller's two motor speeds), played as
// vibration on the steering axis. PGR4's effects carry no steering force (zero-strength springs and
// friction); its rumble is the wheel's feel.
void WheelFfRumble(uint16_t low, uint16_t high);
// Whether the player is driving, from the game (FM2 has a hook; PGR4 has none and counts as driving, its
// rumble stopping by itself in menus): forces fade out when not.
void WheelSetDriving(bool driving);

// Force feedback from the handling (physics/ffb_model.cpp, PGR4_FFB=physics): each physics step's torque layers,
// -1 to 1, positive turning the wheel right. The wheel thread eases between steps, adds damping and a low-speed
// centring spring from the wheel's own movement, and plays the sum instead of the game's effects (its rumble only
// with PGR4_FFB_RUMBLE=1).
struct WheelPhysicsForce
{
    float aligning = 0, oversteer = 0, texture = 0, impact = 0;
    float follow = 0;     // towards the game's own countersteer in a slide
    float scrub = 0;      // 0 to 1: tyres past their grip, played by the wheel thread as a vibration
    float centring = 0;   // an extra centring spring's stiffness (bikes), on the wheel's position
    bool bike = false;    // a bike: its own steering rotation and bump stop (bike_rotation)
    // The engine: revs as a fraction of the redline, whether the rev limiter is cutting in, and a count of gear
    // changes (the wheel thread plays a jolt when it moves; shiftDown says which way the last one went).
    float revs = 0;
    bool limiter = false, shiftDown = false;
    uint32_t shifts = 0;
    float speed = 0;      // m/s
    bool control = true;  // the player drives the car; off (AI after the finish, inputs ignored): centring only
};
void WheelPhysicsUpdate(const WheelPhysicsForce& force);
bool FfbPhysicsMode();

// Controllers XInput doesn't see (DualSense, DualShock 4, Switch Pro and other DirectInput pads),
// through SDL's gamepad mapping, in the order they connected: the players after the XInput pads.
struct GamepadInput
{
    bool present = false;
    uint16_t buttons = 0; // XINPUT_GAMEPAD_* bits
    uint8_t leftTrigger = 0, rightTrigger = 0;
    int16_t lx = 0, ly = 0, rx = 0, ry = 0; // XInput's directions (up is positive)
};
GamepadInput GamepadRead(uint32_t index);
void GamepadRumble(uint32_t index, uint16_t low, uint16_t high);
// Which controller's button prompts to show: the last one used (gpu/renderer.cpp swaps the game's
// Xbox 360 icons for PlayStation or Xbox One / Series ones; hooks/lua.cpp relabels for the DualSense).
enum class PromptStyle { Xbox360, PlayStation, XboxSeries };
PromptStyle PromptStyleInUse();
inline bool PlayStationPadInUse() { return PromptStyleInUse() == PromptStyle::PlayStation; }
// The last XInput pad use (kernel/imports_xam.cpp): Xbox prompts, 360 or Series by what is connected.
void NoteXInputPadUsed();
