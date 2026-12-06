// Racing wheels through SDL3. One thread owns SDL: every 2 ms it reads the wheel and its pedals
// (player 1 as an Xbox 360 wheel: steering on the left stick's X, the pedals on the triggers) and
// plays the game's force feedback (input/wheel_effects.h) on the wheel's DirectInput effects.
//
// For direct drive wheels, which show every step of a force: the game sets its steering force
// once or twice a frame, and the thread eases towards each new value (kSmoothSeconds) instead of
// jumping to it. Forces fade in when they start, fade out while the player is not driving (menus,
// pauses and replays: hooks/wheel_driving.cpp), the game's window is not in front or the game has
// stopped updating them (a hang), and stop for good on exit (WheelStop).
//
// Settings (settings.ini, from the launcher; PGR4_WHEEL_STRENGTH, _SPRING, _REVERSE and _ROTATION
// override them): the strength, the spring and damper on top of it, the steering force reversed,
// and the rotation the wheel is set to (steering is scaled to the 360 wheel's 270 degrees from it).
// Environment only:
//   PGR4_WHEEL_GAS=p0, PGR4_WHEEL_BRAKE=p1  the pedal axes: w (the wheel) or p (the pedals) and the
//                             axis number. By default a known wheel's or pedal set's (input/wheel_devices.h),
//                             else the pedals' first two resting axes, or the wheel's after steering when the
//                             pedals plug into the wheel.
//   PGR4_NO_WHEEL=1            SDL not started at all
// The log names every device, axis and button as they are first moved, to map a new wheel.
#include "input/wheel.h"

#include <SDL3/SDL.h>
#include <windows.h>
#include <Xinput.h>

#include <algorithm>
#include <atomic>
#include <fstream>
#include <chrono>
#include <condition_variable>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "log.h"
#include "settings.h"
#include "kernel/runtime.h"
#include "physics/ffb_settings.h"
#include "input/wheel_devices.h"

namespace
{
using namespace std::chrono;

constexpr float kSmoothSeconds = 0.010f; // the steering force eases to each new value over about this
constexpr float kFadeInSeconds = 0.5f, kFadeOutSeconds = 0.15f;
constexpr auto kStaleAfter = milliseconds(250); // no steering force update for this long: fade out
constexpr auto kDrivingOffAfter = milliseconds(50); // "not driving" this long before forces fade
// The game's steering force turns the wheel right when positive; an SDL level on the steering
// axis pulls left when positive (FH1's wheel_input_driver.cpp).
constexpr float kConstantToSdl = -1.0f;

// Vendors whose devices are wheels or pedals when SDL doesn't say (DirectInput often doesn't).
bool WheelVendor(uint16_t vid)
{
    switch (vid)
    {
    case 0x044F: // Thrustmaster
    case 0x046D: // Logitech
    case 0x0EB7: // Fanatec
    case 0x346E: // Moza
    case 0x3670: // Simagic
    case 0x16D0: // Simucube
    case 0x2433: // Asetek
    case 0x1DD2: // Leo Bodnar (pedal and button boxes)
        return true;
    default:
        return false;
    }
}

struct Device
{
    SDL_Joystick* joystick = nullptr;
    SDL_JoystickID id = 0;
    std::string name, guid; // guid: SDL's, as text (the bindings name devices by it)
    uint16_t vid = 0, pid = 0;
    int axes = 0, buttons = 0, hats = 0;
    std::vector<int16_t> rest, logged; // each axis at rest (from SDL) and as last logged
    std::vector<bool> down, restKnown; // restKnown: the axis has reported a value, so rest is real
    std::vector<bool> quiet, restMoved; // for the log: not reported after 3 s; rest moved out after it was known
    uint64_t opened = 0;
    // A known wheel or a pedal set, shifter or handbrake (input/wheel_devices.h), by USB id or else by name.
    const wheel_devices::WheelModel* model = nullptr;
    const wheel_devices::AuxModel* aux = nullptr;
    wheel_devices::Role role = wheel_devices::Role::Unknown;
};

// SDL reports every axis as 0 until the device's first report arrives, so an open-time rest of 0 made released
// pedals look pressed. A G29 reports a second after it opens; a Fanatec base in PC mode only once something on it
// changes, which can be 5 s or more (#73). So rest follows each axis until it reports something, however long that
// takes; an axis that never does rests at 0, as unused axes do.
// A pedal rests at an end of its range, but its first report can come with it pressed: a foot on it at launch, or the
// press that made a Fanatec base report at all. Its rest then moves out to the end as it's released, so it doesn't
// stay partly pressed. Axes that rest near the middle (steering, a combined pedal axis) are left alone, and so is a
// pedal pressed past the middle when it first reported.
void SettleRest(Device& dev)
{
    const bool late = SDL_GetTicks() - dev.opened > 3000;
    for (int i = 0; i < dev.axes; i++)
    {
        const int16_t v = SDL_GetJoystickAxis(dev.joystick, i);
        if (!dev.restKnown[i])
        {
            dev.rest[i] = v;
            if (v != 0)
            {
                dev.restKnown[i] = true;
                dev.logged[i] = v;
                Log("wheel: %s axis %d rests at %d%s", dev.name.c_str(), i, v, late ? " (reported late)" : "");
            }
            else if (late && !dev.quiet[i])
            {
                dev.quiet[i] = true;
                Log("wheel: %s axis %d still reads 0 (unused, or not reported yet: its rest is taken when it moves)", dev.name.c_str(), i);
            }
            continue;
        }
        const int r = dev.rest[i];
        if (std::abs(r) > 4096 && (v > 0) == (r > 0) && std::abs(v) > std::abs(r) + 256)
        {
            dev.rest[i] = v;
            if (!dev.restMoved[i])
            {
                dev.restMoved[i] = true;
                Log("wheel: %s axis %d was off its rest when it first reported (at %d); its rest moves out", dev.name.c_str(), i, r);
            }
        }
    }
}

// A pedal: an axis on the wheel or the pedals, pressed away from where it rests.
struct Axis
{
    char device = 0; // 'w' or 'p'
    int index = -1;
};

struct Driver
{
    std::mutex mutex; // everything below and every SDL call
    std::vector<Device> devices;
    int wheel = -1, pedals = -1, shifter = -1, handbrake = -1; // into devices
    SDL_Haptic* haptic = nullptr;
    uint32_t features = 0;
    WheelInput input;
    bool stopped = false;

    // The game's force feedback and what each block's SDL effect was last given.
    wheel::State game;
    int fx[wheel::kMaxBlocks];
    SDL_HapticEffect sent[wheel::kMaxBlocks];
    bool running[wheel::kMaxBlocks] = {};
    steady_clock::time_point started[wheel::kMaxBlocks]; // when each was last started (KeepPlaying)
    float steering = 0;              // the eased steering force, -1 to 1
    steady_clock::time_point updated; // the game's last steering force
    float fade = 0;
    bool driving = true; // from the game (FM2's hook): off in menus, pauses and replays; PGR4 has none
    // The game's rumble (WheelFfRumble), 0-1 per motor, and its two vibrations on the wheel.
    float rumbleLow = 0, rumbleHigh = 0;
    steady_clock::time_point rumbled;
    int rumbleFx[2] = { -1, -1 };
    SDL_HapticEffect rumbleSent[2];
    bool rumbleRunning[2] = {};
    steady_clock::time_point rumbleStarted[2];
    steady_clock::time_point stoppedDriving; // when it last went off
    // Force feedback from the handling (WheelPhysicsUpdate): the last step's layers, the eased level played, the
    // wheel's position and smoothed speed (full range per second) for damping, and the SDL effect.
    WheelPhysicsForce physics;
    steady_clock::time_point physicsAt;
    float physicsLevel = 0, wheelPos = 0, wheelSpeed = 0, scrubLevel = 0, scrubPhase = 0;
    // The engine's feel: the redline buzz's level and phase, the limiter's jolt phase, and the gear jolt in progress.
    float revLevel = 0, revPhase = 0, limiterPhase = 0, shiftTime = 1, shiftSign = 1;
    uint32_t shiftsSeen = 0;
    bool wheelPosKnown = false;
    int physicsFx = -1;
    SDL_HapticEffect physicsSent;
    bool physicsRunning = false;
    steady_clock::time_point physicsStarted;

    // From the settings when the thread starts.
    float strength = 0.5f, spring = 0.5f, reverse = 1, steerScale = 1;
};
Driver g_wheel;
std::atomic<bool> g_started{ false }, g_present{ false }, g_ff{ false };

// What the game's threads hand the wheel thread and read back from it, behind a lock of its own that is only held
// for a copy. The game never waits on g_wheel.mutex, which the wheel thread holds through its calls to the wheel: a
// DirectInput call that stalls in the driver then costs force feedback for a moment, not a frozen game (the game's
// input reads and the physics step used to wait on it, and froze with it).
struct Inbox
{
    std::mutex mutex;
    wheel::State game;
    steady_clock::time_point updated, rumbled, physicsAt, stoppedDriving;
    float rumbleLow = 0, rumbleHigh = 0;
    bool driving = true;
    WheelPhysicsForce physics;
    WheelInput input; // the other way: the wheel thread's latest reading
};
Inbox g_inbox;

// The wheel thread, at the start of each pass: the game's latest into the driver.
void TakeInbox(Driver& d)
{
    std::lock_guard lock(g_inbox.mutex);
    d.game = g_inbox.game;
    d.updated = g_inbox.updated, d.rumbled = g_inbox.rumbled, d.physicsAt = g_inbox.physicsAt;
    d.stoppedDriving = g_inbox.stoppedDriving;
    d.rumbleLow = g_inbox.rumbleLow, d.rumbleHigh = g_inbox.rumbleHigh;
    d.driving = g_inbox.driving;
    d.physics = g_inbox.physics;
}

// The first pass over the devices already plugged in, which WheelStart waits for: the game asks once, at start,
// whether player 1 has a wheel (XamInputGetCapabilities) and treats it as a pad for good if the answer is no.
std::mutex g_firstPassMutex;
std::condition_variable g_firstPassDone;
bool g_firstPass = false;
void FirstPassDone()
{
    {
        std::lock_guard lock(g_firstPassMutex);
        g_firstPass = true;
    }
    g_firstPassDone.notify_all();
}

Axis ParseAxis(const char* env)
{
    const char* v = getenv(env);
    if (!v || (v[0] != 'w' && v[0] != 'p'))
        return {};
    return { v[0], atoi(v + 1) };
}

const Device* Of(Driver& d, char which)
{
    const int i = which == 'w' ? d.wheel : which == 'p' ? d.pedals : which == 's' ? d.shifter : which == 'h' ? d.handbrake : -1;
    return i >= 0 ? &d.devices[i] : nullptr;
}

// 0-255: how far the pedal is pressed from its rest.
uint8_t Pedal(Driver& d, Axis a)
{
    const Device* dev = Of(d, a.device);
    if (!dev || a.index < 0 || a.index >= dev->axes)
        return 0;
    const int v = SDL_GetJoystickAxis(dev->joystick, a.index), rest = dev->rest[a.index];
    return uint8_t(std::clamp(std::abs(v - rest) * 255 / 65535, 0, 255));
}

// The pedal axes: from PGR4_WHEEL_GAS and PGR4_WHEEL_BRAKE, else the first two axes resting at one
// end of their range (a released pedal; unused axes rest at 0) on the pedals, or on the wheel
// after steering when the pedals plug into it (a T598: axes 1, 5 and 6).
void PedalAxes(Driver& d, Axis& gas, Axis& brake)
{
    gas = ParseAxis("PGR4_WHEEL_GAS");
    brake = ParseAxis("PGR4_WHEEL_BRAKE");
    const char which = d.pedals >= 0 ? 'p' : 'w';
    std::vector<int> resting;
    if (const Device* dev = Of(d, which))
        for (int i = which == 'w' ? 1 : 0; i < dev->axes; i++)
            if (std::abs(dev->rest[i]) > 30000)
                resting.push_back(i);
    // Known pedals: on the wheel (a T598 in PC mode, "Advanced Mode Racer"; Logitech and Thrustmaster wheels) or a
    // pedal set of their own (input/wheel_devices.h).
    int knownGas = -1, knownBrake = -1;
    if (const Device* dev = Of(d, which))
    {
        if (which == 'w' && dev->vid == 0x044F && dev->pid == 0xB696)
            knownGas = 5, knownBrake = 1;
        else if (which == 'w' && dev->model)
            knownGas = dev->model->throttle, knownBrake = dev->model->brake;
        else if (which == 'p' && dev->aux && dev->aux->axes == dev->axes)
            knownGas = dev->aux->throttle, knownBrake = dev->aux->brake;
    }
    if (gas.index < 0 && knownGas >= 0)
        gas = { which, knownGas };
    if (brake.index < 0 && knownBrake >= 0)
        brake = { which, knownBrake };
    if (gas.index < 0)
        gas = { which, resting.size() > 0 ? resting[0] : 1 };
    if (brake.index < 0)
        brake = { which, resting.size() > 1 ? resting[1] : 2 };
}

void LogMoves(Device& dev)
{
    static int lines = 0;
    for (int i = 0; i < dev.axes && lines < 300; i++)
    {
        const int v = SDL_GetJoystickAxis(dev.joystick, i);
        if (std::abs(v - dev.logged[i]) > 8000)
        {
            Log("wheel: %s axis %d = %d (rest %d)", dev.name.c_str(), i, v, dev.rest[i]);
            dev.logged[i] = int16_t(v);
            lines++;
        }
    }
    for (int i = 0; i < dev.buttons && lines < 300; i++)
    {
        const bool down = SDL_GetJoystickButton(dev.joystick, i);
        if (down != dev.down[i])
        {
            dev.down[i] = down;
            if (down)
            {
                Log("wheel: %s button %d", dev.name.c_str(), i);
                lines++;
            }
        }
    }
}

// Bindings (Documentspgr4wheel_bindings.ini, from the launcher's Bindings window): for each pad input,
// the wheel, pedal, shifter or button box inputs that drive it, as "<SDL GUID>/<source>" joined by
// commas. A source is an axis (a5; a0- reversed, or inverted for a pedal), a button (b12) or a hat direction (h0u, h0d, h0l,
// h0r). "default/d-" on throttle or brake is the pedal the game picks itself, inverted: the launcher's invert
// for a pedal left on the default that reads as fully pressed at rest (a G29 whose rest was taken wrong).
// Pad inputs without a binding keep the defaults (steering on the wheel's axis 0, the detected
// pedals, the T598 or generic button layout). Read when the wheel thread starts.
// After the pad's inputs, those it doesn't have (hooks/driver_inputs.cpp): an analog clutch and handbrake, and an
// H-shifter's gears (a button each; none held is neutral).
enum Target { kSteer, kThrottle, kBrake, kA, kB, kX, kY, kLB, kRB, kBack, kStart, kLS, kRS, kUp, kDown, kLeft, kRight,
    kClutch, kHandbrake, kGear1, kGear2, kGear3, kGear4, kGear5, kGear6, kGear7, kGearR, kTargets };
constexpr const char* kTargetNames[kTargets] = { "steer", "throttle", "brake", "a", "b", "x", "y", "lb", "rb", "back", "start", "ls", "rs",
    "up", "down", "left", "right", "clutch", "handbrake", "gear1", "gear2", "gear3", "gear4", "gear5", "gear6", "gear7", "gearr" };
constexpr uint16_t kTargetButtons[kTargets] = { 0, 0, 0, XINPUT_GAMEPAD_A, XINPUT_GAMEPAD_B, XINPUT_GAMEPAD_X, XINPUT_GAMEPAD_Y,
    XINPUT_GAMEPAD_LEFT_SHOULDER, XINPUT_GAMEPAD_RIGHT_SHOULDER, XINPUT_GAMEPAD_BACK, XINPUT_GAMEPAD_START, XINPUT_GAMEPAD_LEFT_THUMB,
    XINPUT_GAMEPAD_RIGHT_THUMB, XINPUT_GAMEPAD_DPAD_UP, XINPUT_GAMEPAD_DPAD_DOWN, XINPUT_GAMEPAD_DPAD_LEFT, XINPUT_GAMEPAD_DPAD_RIGHT };

struct Source
{
    std::string guid;
    char kind = 0; // 'a' axis, 'b' button, 'h' hat, 'd' the default pedal (inverted)
    int index = 0;
    bool reverse = false;
    uint8_t hat = 0; // SDL_HAT_* for a hat
};
std::vector<Source> g_bindings[kTargets];

std::string Trim(std::string v)
{
    v.erase(0, v.find_first_not_of(" \t\r"));
    v.erase(v.find_last_not_of(" \t\r") + 1);
    return v;
}

void LoadBindings()
{
    std::ifstream in(UserDir() / "wheel_bindings.ini");
    std::string line;
    int bound = 0;
    while (std::getline(in, line))
    {
        if (line.empty() || line[0] == '#' || line[0] == ';')
            continue;
        const size_t eq = line.find('=');
        if (eq == std::string::npos)
            continue;
        const std::string key = Trim(line.substr(0, eq));
        const int t = int(std::find_if(std::begin(kTargetNames), std::end(kTargetNames), [&](const char* n) { return key == n; }) -
            std::begin(kTargetNames));
        if (t >= kTargets)
            continue;
        const std::string rest = line.substr(eq + 1);
        for (size_t start = 0; start <= rest.size();)
        {
            const size_t comma = std::min(rest.find(',', start), rest.size());
            const std::string item = Trim(rest.substr(start, comma - start));
            start = comma + 1;
            const size_t slash = item.find('/');
            if (slash == std::string::npos || slash + 2 > item.size())
                continue;
            Source src;
            src.guid = item.substr(0, slash);
            // The keyboard and the controller: kernel/imports_xam.cpp reads those for the pad's inputs. The inputs a pad
            // doesn't have (clutch, handbrake, gears) take keys here ("keyboard/k<virtual key>", 0 or 1).
            if (src.guid == "pad" || (src.guid == "keyboard" && t < kClutch))
                continue;
            src.kind = item[slash + 1];
            src.index = atoi(item.c_str() + slash + 2);
            if (src.guid == "keyboard")
            {
                if (src.kind != 'k')
                    continue;
                g_bindings[t].push_back(src);
                continue;
            }
            if (src.kind == 'd')
            {
                if (t != kThrottle && t != kBrake)
                    continue;
                src.index = t;
                src.reverse = true;
            }
            else if (src.kind == 'a')
                src.reverse = item.back() == '-';
            else if (src.kind == 'h')
            {
                const char dir = item.back();
                src.hat = dir == 'u' ? SDL_HAT_UP : dir == 'd' ? SDL_HAT_DOWN : dir == 'l' ? SDL_HAT_LEFT : dir == 'r' ? SDL_HAT_RIGHT : 0;
            }
            else if (src.kind != 'b')
                continue;
            g_bindings[t].push_back(src);
        }
        bound += !g_bindings[t].empty();
    }
    if (bound)
        Log("wheel: %d pad inputs bound (wheel_bindings.ini)", bound);
}

// Two SDL GUIDs for the same device, the name's CRC (hex digits 4-7) aside: SDL names a device differently
// with its HIDAPI PlayStation and Switch drivers on (the game) or off (the launcher before 0.9.8), "44F B696"
// or "Thrustmaster Advanced Mode Racer" for a T598, and every binding the launcher saved missed (report #21).
bool SameDevice(const std::string& a, const std::string& b)
{
    return a.size() == b.size() && a.size() >= 8 && a.compare(0, 4, b, 0, 4) == 0 && a.compare(8, std::string::npos, b, 8) == 0;
}

bool Bound(const std::string& guid)
{
    for (const auto& list : g_bindings)
        for (const Source& s : list)
            if (SameDevice(s.guid, guid))
                return true;
    return false;
}

const Device* DeviceOf(Driver& d, const std::string& guid)
{
    for (const Device& dev : d.devices)
        if (SameDevice(dev.guid, guid))
            return &dev;
    return nullptr;
}

// A source's value: an axis from its centre (-1 to 1, steering) or from its rest (0 to 1, pedals),
// a button or hat direction 0 or 1.
bool Focused();

float Value(Driver& d, const Source& s, bool centred)
{
    if (s.guid == "keyboard") // a key, only while the game is in front
        return s.index > 0 && s.index < 256 && Focused() && (GetAsyncKeyState(s.index) & 0x8000) ? 1.0f : 0.0f;
    if (s.kind == 'd')
    {
        Axis gas, brake;
        PedalAxes(d, gas, brake);
        return 1.0f - Pedal(d, s.index == kThrottle ? gas : brake) / 255.0f;
    }
    const Device* dev = DeviceOf(d, s.guid);
    if (!dev)
        return 0;
    if (s.kind == 'b')
        return s.index < dev->buttons && SDL_GetJoystickButton(dev->joystick, s.index) ? 1.0f : 0.0f;
    if (s.kind == 'h')
        return s.index < dev->hats && (SDL_GetJoystickHat(dev->joystick, s.index) & s.hat) ? 1.0f : 0.0f;
    if (s.index >= dev->axes)
        return 0;
    const int v = SDL_GetJoystickAxis(dev->joystick, s.index);
    if (centred)
        return std::clamp(v / 32767.0f, -1.0f, 1.0f) * (s.reverse ? -1.0f : 1.0f);
    // Reversed (the launcher's invert, for pedals that read as fully pressed at rest): pressed is the other end.
    const float pressed = std::clamp(std::abs(v - dev->rest[s.index]) / 65535.0f, 0.0f, 1.0f);
    return s.reverse ? 1.0f - pressed : pressed;
}

// A released pedal or lever: the axis has reported and rests at an end of its range.
bool Released(const Device& dev, int axis)
{
    return axis >= 0 && axis < dev.axes && dev.restKnown[axis] && std::abs(dev.rest[axis]) > 30000;
}

uint8_t FromRest(const Device& dev, int axis)
{
    const int v = SDL_GetJoystickAxis(dev.joystick, axis);
    return uint8_t(std::clamp(std::abs(v - dev.rest[axis]) * 255 / 65535, 0, 255));
}

// The inputs a pad doesn't have, from known devices while they're not bound (input/wheel_devices.h): the clutch pedal
// of a known pedal set or wheel, a handbrake's lever, a known shifter's gears (and its sequential mode on the
// bumpers), or the Logitech Driving Force Shifter on a G29, G920 or G923.
void KnownExtras(Driver& d, WheelInput& in)
{
    static bool loggedClutch = false, loggedHandbrake = false, loggedShifter = false;
    const Device *w = Of(d, 'w'), *p = Of(d, 'p');
    const Device* clutchDev = nullptr;
    int clutch = -1;
    if (p && p->aux && p->aux->axes == p->axes && p->aux->clutch >= 0)
        clutchDev = p, clutch = p->aux->clutch;
    else if (!p && w && w->model && w->model->clutch >= 0)
        clutchDev = w, clutch = w->model->clutch;
    if (clutchDev && g_bindings[kClutch].empty() && Released(*clutchDev, clutch))
    {
        in.clutch = FromRest(*clutchDev, clutch), in.clutchBound = true;
        if (!loggedClutch)
            Log("wheel: clutch from %s axis %d (known)", clutchDev->name.c_str(), clutch), loggedClutch = true;
    }
    if (const Device* h = Of(d, 'h'); h && g_bindings[kHandbrake].empty())
        for (int i = 0; i < h->axes; i++)
            if (Released(*h, i))
            {
                in.handbrake = FromRest(*h, i), in.handbrakeBound = true;
                if (!loggedHandbrake)
                    Log("wheel: handbrake from %s axis %d", h->name.c_str(), i), loggedHandbrake = true;
                break;
            }
    for (int t = kGear1; t <= kGearR; t++)
        if (!g_bindings[t].empty())
            return;
    auto held = [](const Device& dev, int b) { return b >= 0 && b < dev.buttons && SDL_GetJoystickButton(dev.joystick, b); };
    const Device* gearsDev = nullptr;
    int first = -1, gears = 0, reverse = -1;
    if (const Device* s = Of(d, 's'); s && s->aux && s->aux->firstGear >= 0)
    {
        gearsDev = s, first = s->aux->firstGear, gears = s->aux->gears, reverse = s->aux->reverse;
        if (held(*s, s->aux->up))
            in.buttons |= XINPUT_GAMEPAD_RIGHT_SHOULDER;
        if (held(*s, s->aux->down))
            in.buttons |= XINPUT_GAMEPAD_LEFT_SHOULDER;
    }
    else if (w && w->model && w->model->shifterFirst >= 0 && w->buttons > w->model->shifterReverse)
        gearsDev = w, first = w->model->shifterFirst, gears = w->model->shifterGears, reverse = w->model->shifterReverse;
    if (!gearsDev)
        return;
    in.shifterBound = true;
    for (int g = 0; g < gears && g < 7; g++)
        if (held(*gearsDev, first + g))
            in.shifterGear = int8_t(g + 1);
    if (held(*gearsDev, reverse))
        in.shifterGear = -1;
    if (!loggedShifter)
        Log("wheel: H-shifter on %s, gears from button %d, reverse %d", gearsDev->name.c_str(), first, reverse), loggedShifter = true;
}

// The steering's scale: the wheel's rotation onto the game's 270 degrees (wheel_rotation), or on a bike, with
// bike_rotation set, that much of it (force feedback from the handling says when the player is on a bike).
float SteerScale(const Driver& d)
{
    if (d.physics.bike && steady_clock::now() - d.physicsAt < kStaleAfter)
        if (const float bikeRotation = FfbCurrentGains().bikeRotation; bikeRotation > 0)
            return d.steerScale * 270.0f / bikeRotation;
    return d.steerScale;
}

// Linear steering's scale (hooks/steering_linear.cpp): the wheel over car_rotation, or its whole range.
float LinearScale(const Driver& d)
{
    const float carRotation = FfbCurrentGains().carRotation;
    return carRotation > 0 ? d.steerScale * 270.0f / carRotation : 1.0f;
}

void ReadInput(Driver& d)
{
    for (Device& dev : d.devices)
    {
        SettleRest(dev);
        LogMoves(dev);
    }
    WheelInput in;
    if (d.wheel >= 0)
    {
        const Device& w = d.devices[d.wheel];
        in.present = true;
        const float axis = SDL_GetJoystickAxis(w.joystick, 0) / 32767.0f, steer = axis * SteerScale(d);
        in.steer = int16_t(std::lround(std::clamp(steer, -1.0f, 1.0f) * 32767.0f));
        in.steerFull = int16_t(std::lround(std::clamp(axis * LinearScale(d), -1.0f, 1.0f) * 32767.0f));
        Axis gas, brake;
        PedalAxes(d, gas, brake);
        in.gas = Pedal(d, gas);
        in.brake = Pedal(d, brake);
        // Known wheels' buttons (SDL button, pad button); the bumpers are the 360 wheel's shift
        // down (LB) and up (RB).
        struct Button
        {
            int sdl;
            uint16_t pad;
        };
        // T598 in PC mode, a PlayStation layout: Cross, Circle, Square, Triangle as A, B, X, Y,
        // the paddles and L2/R2 shift, Share and Options as Back and Start, L3/R3 as the stick clicks.
        static const Button t598[] = { { 5, XINPUT_GAMEPAD_A }, { 4, XINPUT_GAMEPAD_B }, { 3, XINPUT_GAMEPAD_X },
            { 2, XINPUT_GAMEPAD_Y }, { 0, XINPUT_GAMEPAD_LEFT_SHOULDER }, { 1, XINPUT_GAMEPAD_RIGHT_SHOULDER },
            { 9, XINPUT_GAMEPAD_LEFT_SHOULDER }, { 8, XINPUT_GAMEPAD_RIGHT_SHOULDER }, { 6, XINPUT_GAMEPAD_BACK },
            { 7, XINPUT_GAMEPAD_START }, { 21, XINPUT_GAMEPAD_LEFT_THUMB }, { 22, XINPUT_GAMEPAD_RIGHT_THUMB } };
        // Others, the usual wheel order (FH1's generic layout): face buttons, the right and left
        // paddle, then Back and Start.
        static const Button generic[] = { { 0, XINPUT_GAMEPAD_A }, { 1, XINPUT_GAMEPAD_B }, { 2, XINPUT_GAMEPAD_X },
            { 3, XINPUT_GAMEPAD_Y }, { 4, XINPUT_GAMEPAD_RIGHT_SHOULDER }, { 5, XINPUT_GAMEPAD_LEFT_SHOULDER },
            { 6, XINPUT_GAMEPAD_BACK }, { 7, XINPUT_GAMEPAD_START } };
        // Known Logitech and Thrustmaster wheels: their own (input/wheel_devices.h).
        Button known[10];
        if (const wheel_devices::WheelModel* m = w.model)
        {
            const wheel_devices::Buttons& k = m->buttons;
            const Button list[10] = { { k.a, XINPUT_GAMEPAD_A }, { k.b, XINPUT_GAMEPAD_B }, { k.x, XINPUT_GAMEPAD_X },
                { k.y, XINPUT_GAMEPAD_Y }, { k.lb, XINPUT_GAMEPAD_LEFT_SHOULDER }, { k.rb, XINPUT_GAMEPAD_RIGHT_SHOULDER },
                { k.back, XINPUT_GAMEPAD_BACK }, { k.start, XINPUT_GAMEPAD_START }, { k.ls, XINPUT_GAMEPAD_LEFT_THUMB },
                { k.rs, XINPUT_GAMEPAD_RIGHT_THUMB } };
            std::copy(std::begin(list), std::end(list), known);
        }
        const bool isT598 = w.vid == 0x044F && w.pid == 0xB696;
        // A wheel button bound to anything does only that: no default pad button as well (a G25's 2nd gear on button 9
        // was also Start, and paused the game).
        auto boundElsewhere = [&](int button) {
            for (const auto& list : g_bindings)
                for (const Source& s : list)
                    if (s.kind == 'b' && s.index == button && SameDevice(s.guid, w.guid))
                        return true;
            return false;
        };
        for (const Button& b : w.model ? std::span<const Button>(known) : isT598 ? std::span<const Button>(t598) : std::span<const Button>(generic))
            if (b.sdl >= 0 && b.sdl < w.buttons && SDL_GetJoystickButton(w.joystick, b.sdl) && !boundElsewhere(b.sdl))
                in.buttons |= b.pad;
        if (w.hats)
        {
            const Uint8 hat = SDL_GetJoystickHat(w.joystick, 0);
            in.buttons |= (hat & SDL_HAT_UP ? XINPUT_GAMEPAD_DPAD_UP : 0) | (hat & SDL_HAT_DOWN ? XINPUT_GAMEPAD_DPAD_DOWN : 0) |
                (hat & SDL_HAT_LEFT ? XINPUT_GAMEPAD_DPAD_LEFT : 0) | (hat & SDL_HAT_RIGHT ? XINPUT_GAMEPAD_DPAD_RIGHT : 0);
        }
    }
    KnownExtras(d, in);
    // Bindings override the defaults, input by input.
    bool any = false;
    for (int t = 0; t < kTargets; t++)
    {
        if (g_bindings[t].empty())
            continue;
        any = true;
        float v = 0;
        if (t == kSteer)
        {
            for (const Source& s : g_bindings[t])
                if (s.kind == 'a')
                    v += Value(d, s, true);
            in.steer = int16_t(std::lround(std::clamp(v * SteerScale(d), -1.0f, 1.0f) * 32767.0f));
            in.steerFull = int16_t(std::lround(std::clamp(v * LinearScale(d), -1.0f, 1.0f) * 32767.0f));
            continue;
        }
        for (const Source& s : g_bindings[t])
            v = std::max(v, Value(d, s, false));
        if (t == kThrottle)
            in.gas = uint8_t(std::lround(v * 255.0f));
        else if (t == kBrake)
            in.brake = uint8_t(std::lround(v * 255.0f));
        else if (t == kClutch)
            in.clutch = uint8_t(std::lround(v * 255.0f)), in.clutchBound = true;
        else if (t == kHandbrake)
            in.handbrake = uint8_t(std::lround(v * 255.0f)), in.handbrakeBound = true;
        else if (t >= kGear1 && t <= kGearR)
        {
            in.shifterBound = true;
            if (v >= 0.5f)
                in.shifterGear = int8_t(t == kGearR ? -1 : t - kGear1 + 1);
        }
        else
            in.buttons = uint16_t((in.buttons & ~kTargetButtons[t]) | (v >= 0.5f ? kTargetButtons[t] : 0));
    }
    // Bound devices play even without a wheel among them (pedals and a button box, say).
    if (any && !d.devices.empty())
        in.present = true;
    d.input = in;
}

void CloseHaptic(Driver& d)
{
    if (!d.haptic)
        return;
    SDL_StopHapticEffects(d.haptic);
    SDL_CloseHaptic(d.haptic);
    d.haptic = nullptr;
    d.features = 0;
    std::fill(std::begin(d.fx), std::end(d.fx), -1);
    std::fill(std::begin(d.running), std::end(d.running), false);
    // The rumble's and the handling's effects belonged to the closed device too.
    std::fill(std::begin(d.rumbleFx), std::end(d.rumbleFx), -1);
    std::fill(std::begin(d.rumbleRunning), std::end(d.rumbleRunning), false);
    d.physicsFx = -1;
    d.physicsRunning = false;
    g_ff = false;
}

void OpenHaptic(Driver& d)
{
    const Device& w = d.devices[d.wheel];
    if (!SDL_IsJoystickHaptic(w.joystick) || !(d.haptic = SDL_OpenHapticFromJoystick(w.joystick)))
    {
        Log("wheel: %s has no force feedback SDL can drive (%s)", w.name.c_str(), SDL_GetError());
        return;
    }
    d.features = SDL_GetHapticFeatures(d.haptic);
    std::fill(std::begin(d.fx), std::end(d.fx), -1);
    // The game centres the wheel itself (its spring); the wheel's own centring would fight it.
    if (d.features & SDL_HAPTIC_AUTOCENTER)
        SDL_SetHapticAutocenter(d.haptic, 0);
    if (d.features & SDL_HAPTIC_GAIN)
        SDL_SetHapticGain(d.haptic, 100);
    Log("wheel: force feedback:%s%s%s%s%s%s%s, %d effects at once", d.features & SDL_HAPTIC_CONSTANT ? " constant" : "",
        d.features & SDL_HAPTIC_SPRING ? " spring" : "", d.features & SDL_HAPTIC_DAMPER ? " damper" : "",
        d.features & SDL_HAPTIC_INERTIA ? " inertia" : "", d.features & SDL_HAPTIC_FRICTION ? " friction" : "",
        d.features & SDL_HAPTIC_GAIN ? " gain" : "", d.features & SDL_HAPTIC_AUTOCENTER ? " autocentre" : "",
        SDL_GetMaxHapticEffectsPlaying(d.haptic));
    Log("wheel: strength %.0f%%, spring and damper %.0f%% of that%s, steering x%.2f", d.strength * 100, d.spring * 100,
        d.reverse < 0 ? ", steering force reversed" : "", d.steerScale);
    g_ff = true;
}

// For the launcher's Racing wheel panel: the wheel the game found (name, vendor:product, whether it
// has force feedback), or an empty file for none.
void RecordWheel(const Device* w, bool ff)
{
    if (FILE* f = _wfopen((UserDir() / "wheel.txt").c_str(), L"w"))
    {
        if (w)
            fprintf(f, "%s\n%04X:%04X\n%s\n", w->name.c_str(), w->vid, w->pid, ff ? "force feedback" : "no force feedback");
        fclose(f);
    }
}

void Added(Driver& d, SDL_JoystickID id)
{
    const uint16_t vid = SDL_GetJoystickVendorForID(id), pid = SDL_GetJoystickProductForID(id);
    const SDL_JoystickType type = SDL_GetJoystickTypeForID(id);
    const char* name = SDL_GetJoystickNameForID(id);
    const bool wheelType = type == SDL_JOYSTICK_TYPE_WHEEL, pedalType = type == SDL_JOYSTICK_TYPE_THROTTLE;
    char guid[64] = {};
    SDL_GUIDToString(SDL_GetJoystickGUIDForID(id), guid, sizeof(guid));
    // Known pedals, shifters and handbrakes by USB id, else by name (input/wheel_devices.h).
    const wheel_devices::AuxModel* aux = wheel_devices::FindAux(vid, pid);
    const wheel_devices::Role role = aux ? aux->role : wheel_devices::RoleByName(name ? name : "");
    // A device the bindings name opens whatever it is (a shifter, a handbrake, a button box).
    if (!wheelType && !pedalType && !WheelVendor(vid) && !Bound(guid) && role == wheel_devices::Role::Unknown)
        return;
    Device dev;
    if (!(dev.joystick = SDL_OpenJoystick(id)))
        return;
    dev.id = id;
    dev.name = name ? name : "?";
    dev.guid = guid;
    dev.vid = vid, dev.pid = pid;
    dev.axes = SDL_GetNumJoystickAxes(dev.joystick);
    dev.buttons = SDL_GetNumJoystickButtons(dev.joystick);
    dev.hats = SDL_GetNumJoystickHats(dev.joystick);
    dev.aux = aux;
    dev.role = role;
    dev.model = role == wheel_devices::Role::Unknown ? wheel_devices::FindWheel(vid, pid, dev.axes) : nullptr;
    dev.rest.assign(std::max(dev.axes, 0), 0);
    for (int i = 0; i < dev.axes; i++)
        if (!SDL_GetJoystickAxisInitialState(dev.joystick, i, &dev.rest[i]))
            dev.rest[i] = SDL_GetJoystickAxis(dev.joystick, i);
    dev.logged = dev.rest;
    dev.opened = SDL_GetTicks();
    dev.restKnown.assign(std::max(dev.axes, 0), false);
    dev.quiet.assign(std::max(dev.axes, 0), false);
    dev.restMoved.assign(std::max(dev.axes, 0), false);
    dev.down.assign(std::max(dev.buttons, 0), false);
    const bool haptic = SDL_IsJoystickHaptic(dev.joystick);
    std::string rests;
    for (int16_t r : dev.rest)
        rests += " " + std::to_string(r);
    static constexpr const char* kRoles[] = { "", ", pedals", ", shifter", ", handbrake" };
    Log("wheel: found %s (%04X:%04X, type %d): %d axes (at rest:%s), %d buttons, %d hats%s%s%s%s", dev.name.c_str(), vid, pid, int(type),
        dev.axes, rests.c_str(), dev.buttons, dev.hats, haptic ? ", force feedback" : "", kRoles[int(role)],
        aux || dev.model ? ", known as " : "", aux ? aux->name : dev.model ? dev.model->name : "");
    d.devices.push_back(dev);
    const int index = int(d.devices.size()) - 1;
    // The wheel: the first with force feedback or SDL's wheel type that isn't known as something else (haptic pedals);
    // a known shifter or handbrake is that; any other is the pedals.
    if (d.wheel < 0 && (haptic || wheelType) && role == wheel_devices::Role::Unknown)
    {
        d.wheel = index;
        OpenHaptic(d);
    }
    else if (role == wheel_devices::Role::Shifter)
    {
        if (d.shifter < 0)
            d.shifter = index;
    }
    else if (role == wheel_devices::Role::Handbrake)
    {
        if (d.handbrake < 0)
            d.handbrake = index;
    }
    else if (dev.axes >= 2)
    {
        // The pedals the unbound throttle and brake read: separate devices each on their own USB port (a button
        // box, the pedals, a shifter...) come in any order, so a device known or named as pedals, or SDL's pedals
        // type, takes over from one that's only a guess. A device without axes (a button box) is never the pedals.
        const bool sure = role == wheel_devices::Role::Pedals || pedalType;
        auto isSure = [&](const Device& p) { return p.role == wheel_devices::Role::Pedals || SDL_GetJoystickType(p.joystick) == SDL_JOYSTICK_TYPE_THROTTLE; };
        if (d.pedals < 0 || (sure && !isSure(d.devices[d.pedals])))
            d.pedals = index;
    }
    if (d.wheel >= 0)
    {
        Axis gas, brake;
        PedalAxes(d, gas, brake);
        Log("wheel: steering %s axis 0, gas %c%d, brake %c%d", d.devices[d.wheel].name.c_str(), gas.device, gas.index, brake.device,
            brake.index);
        RecordWheel(&d.devices[d.wheel], d.haptic != nullptr);
    }
    g_present = d.wheel >= 0;
}

void Removed(Driver& d, SDL_JoystickID id)
{
    for (size_t i = 0; i < d.devices.size(); i++)
        if (d.devices[i].id == id)
        {
            Log("wheel: %s disconnected", d.devices[i].name.c_str());
            if (int(i) == d.wheel)
                CloseHaptic(d);
            SDL_CloseJoystick(d.devices[i].joystick);
            d.devices.erase(d.devices.begin() + i);
            auto fix = [&](int& which) { which = which == int(i) ? -1 : which > int(i) ? which - 1 : which; };
            fix(d.wheel);
            fix(d.pedals);
            fix(d.shifter);
            fix(d.handbrake);
            break;
        }
    g_present = d.wheel >= 0;
    d.input.present = g_present;
}

bool Focused()
{
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    return pid == GetCurrentProcessId();
}

// No effect is sent as endless (SDL_HAPTIC_INFINITY). SDL's DirectInput backend turns a length in ms into
// microseconds in 32 bits, so "endless" overflows to about 71 minutes, which wheels don't hold: they end the effect
// some seconds after it starts, and the force is gone until something restarts it. No length survives the x1000 as
// DirectInput's own INFINITE. So each effect lasts kEffectMs and is started again every kRestartEvery while it should
// play (a constant force restarted at the same level is seamless), which also stops the wheel within a second should
// the game hang.
constexpr Uint32 kEffectMs = 1000;
constexpr auto kRestartEvery = milliseconds(400);
// Starts the effect, or starts it again once kRestartEvery has passed; whether it plays.
bool KeepPlaying(SDL_Haptic* haptic, int id, bool& running, steady_clock::time_point& started)
{
    const auto now = steady_clock::now();
    if (running && now - started < kRestartEvery)
        return true;
    if ((running = SDL_RunHapticEffect(haptic, id, 1)))
        started = now;
    return running;
}

// The game's rumble as two sine vibrations on the steering axis: the low motor's slow and heavy, the high
// motor's fast and light. Scaled by the strength setting; kRumbleToForce keeps a full motor below a
// jolt on a direct drive wheel.
constexpr float kRumbleToForce = 0.35f;
constexpr Uint16 kRumblePeriodMs[2] = { 50, 15 };
void ApplyRumble(Driver& d)
{
    if (!(d.features & SDL_HAPTIC_SINE))
        return;
    // With force feedback from the handling, the rumble is a layer the player turns up (ffb_rumble, 0 by default).
    const float layer = FfbPhysicsMode() ? FfbCurrentGains().rumble : 1.0f;
    for (int m = 0; m < 2; m++)
    {
        const float level = (m ? d.rumbleHigh : d.rumbleLow) * kRumbleToForce * d.strength * d.fade * layer;
        int& id = d.rumbleFx[m];
        if (level < 0.005f)
        {
            if (id >= 0 && d.rumbleRunning[m])
            {
                SDL_StopHapticEffect(d.haptic, id);
                d.rumbleRunning[m] = false;
            }
            continue;
        }
        SDL_HapticEffect fx;
        memset(&fx, 0, sizeof(fx));
        fx.type = SDL_HAPTIC_SINE;
        fx.periodic.direction.type = SDL_HAPTIC_STEERING_AXIS;
        fx.periodic.length = kEffectMs;
        fx.periodic.period = kRumblePeriodMs[m];
        fx.periodic.magnitude = Sint16(std::lround(std::min(level, 1.0f) * 32767.0f));
        if (id < 0)
        {
            if ((id = SDL_CreateHapticEffect(d.haptic, &fx)) < 0)
            {
                static int warned = 0;
                if (warned++ < 4)
                    Log("wheel: the rumble vibration was refused: %s", SDL_GetError());
                return;
            }
            d.rumbleSent[m] = fx;
        }
        else if (std::abs(fx.periodic.magnitude - d.rumbleSent[m].periodic.magnitude) >= 64 && SDL_UpdateHapticEffect(d.haptic, id, &fx))
            d.rumbleSent[m] = fx;
        KeepPlaying(d.haptic, id, d.rumbleRunning[m], d.rumbleStarted[m]);
    }
}

// Force feedback from the handling (PGR4_FFB=physics): the physics step's layers eased over kPhysicsSmooth (they come
// at 60 Hz; a step each 16.7 ms is felt on a direct drive wheel), plus what needs the wheel's own movement: damping
// that rises with speed, and a centring spring that fades out by kSpringFadeSpeed (a parked car's tyres scrub, which
// the aligning torque doesn't cover). The sum is softly limited near full force, scaled by the strength setting.
// PGR4_FFB_DAMPING and PGR4_FFB_SPRING (percent) scale the two.
constexpr float kPhysicsSmooth = 0.015f;
constexpr float kDampLow = 0.02f, kDampHigh = 0.06f; // per (full range per second), at rest and from kDampSpeed
constexpr float kDampSpeed = 30.0f;                  // m/s
constexpr float kSpringLow = 0.4f, kSpringFadeSpeed = 4.2f; // 15 km/h
constexpr float kWheelSpeedSmooth = 0.008f;
constexpr float kScrubHz = 30.0f, kScrubAmplitude = 0.08f; // at full scrub (PGR4_FFB_SCRUB scales it)
// The engine, all on this thread's clock (every 2 ms), so none of it depends on the game's frame rate:
//   redline buzz  from kRevFrom of the redline, growing to kRevAmplitude at it, its pitch rising with the revs from
//                 kRevHzLow to kRevHzHigh (PGR4_FFB_ENGINE scales it);
//   limiter       on the rev limiter, the buzz at kLimiterAmplitude plus light jolts kLimiterHz times a second
//                 (PGR4_FFB_LIMITER);
//   gear jolt     a short kick each gear change, a push then a pull so it doesn't steer: kShiftAmplitude (downshifts
//                 kShiftDownBoost stronger) over kShiftSeconds (PGR4_FFB_SHIFT).
constexpr float kRevFrom = 0.85f, kRevAmplitude = 0.07f, kRevHzLow = 35.0f, kRevHzHigh = 65.0f;
constexpr float kLimiterAmplitude = 0.11f, kLimiterHz = 12.0f, kLimiterJolt = 0.10f;
constexpr float kShiftAmplitude = 0.22f, kShiftDownBoost = 1.25f, kShiftSeconds = 0.06f;
constexpr float kBumpRamp = 4.0f, kBumpDamping = 0.05f; // degrees to full force; per (full range per second)
void ApplyPhysics(Driver& d, float dt)
{
    if (!FfbPhysicsMode() || !(d.features & SDL_HAPTIC_CONSTANT) || d.wheel < 0 || dt <= 0)
        return;
    const FfbGains gains = FfbCurrentGains(); // physics/ffb_settings.h: settings.ini, live
    const float dampGain = gains.damping, springGain = gains.spring;
    // The wheel's position (-1 to 1 over its whole range) and speed.
    const float pos = SDL_GetJoystickAxis(d.devices[d.wheel].joystick, 0) / 32767.0f;
    if (d.wheelPosKnown)
    {
        const float raw = (pos - d.wheelPos) / dt;
        d.wheelSpeed += (raw - d.wheelSpeed) * std::min(1.0f, dt / kWheelSpeedSmooth);
    }
    d.wheelPos = pos, d.wheelPosKnown = true;

    const WheelPhysicsForce& p = d.physics;
    const float live = steady_clock::now() - d.physicsAt < kStaleAfter ? 1.0f : 0.0f;
    // Not in control (the AI drives after the finish): no handling, only the centring spring and light damping.
    const float target = p.control ? (p.aligning + p.oversteer + p.follow + p.texture + p.impact) * live : 0.0f;
    d.physicsLevel += (target - d.physicsLevel) * std::min(1.0f, dt / kPhysicsSmooth);
    // Scrub: a kScrubHz vibration on top, eased in and out like the rest.
    d.scrubLevel += ((p.control ? p.scrub * live : 0.0f) - d.scrubLevel) * std::min(1.0f, dt / kPhysicsSmooth);
    d.scrubPhase = std::fmod(d.scrubPhase + dt * kScrubHz, 1.0f);
    const float scrub = std::sin(d.scrubPhase * 6.2831853f) * d.scrubLevel * kScrubAmplitude;
    const float speedShare = p.control ? std::min(1.0f, p.speed / kDampSpeed) : 0.0f;
    const float damping = -(kDampLow + (kDampHigh - kDampLow) * speedShare) * d.wheelSpeed * dampGain;
    const float springShare = p.control ? std::max(0.0f, 1.0f - p.speed / kSpringFadeSpeed) : 1.0f;
    const float spring = -(kSpringLow * springShare + (p.control ? p.centring : 0.0f)) * pos * springGain * live;
    // The engine.
    const float engineGain = gains.engine, limiterGain = gains.limiter, shiftGain = gains.shift;
    const bool engineLive = p.control && live > 0;
    const float revShare = engineLive ? std::clamp((p.revs - kRevFrom) / (1.0f - kRevFrom), 0.0f, 1.0f) : 0.0f;
    const float revTarget = p.limiter && engineLive ? kLimiterAmplitude * limiterGain : revShare * revShare * kRevAmplitude * engineGain;
    d.revLevel += (revTarget - d.revLevel) * std::min(1.0f, dt / kPhysicsSmooth);
    const float revHz = kRevHzLow + (kRevHzHigh - kRevHzLow) * std::clamp(p.revs, 0.0f, 1.0f);
    d.revPhase = std::fmod(d.revPhase + dt * revHz, 1.0f);
    float engine = std::sin(d.revPhase * 6.2831853f) * d.revLevel;
    if (p.limiter && engineLive) // light jolts: the first quarter of each limiter cycle, one way then the other
    {
        d.limiterPhase = std::fmod(d.limiterPhase + dt * kLimiterHz, 2.0f);
        const float cycle = std::fmod(d.limiterPhase, 1.0f);
        if (cycle < 0.25f)
            engine += (d.limiterPhase < 1.0f ? 1.0f : -1.0f) * kLimiterJolt * limiterGain;
    }
    if (p.shifts != d.shiftsSeen) // a gear change: start a jolt
    {
        if (engineLive && d.shiftsSeen != 0)
            d.shiftTime = 0, d.shiftSign = -d.shiftSign;
        d.shiftsSeen = p.shifts;
    }
    if (d.shiftTime < kShiftSeconds)
    {
        const float half = kShiftSeconds * 0.5f;
        const float amplitude = kShiftAmplitude * (p.shiftDown ? kShiftDownBoost : 1.0f) * shiftGain;
        engine += (d.shiftTime < half ? 1.0f : -1.0f) * d.shiftSign * amplitude;
        d.shiftTime += dt;
    }
    float total = d.physicsLevel + damping + spring + scrub + engine;
    // Soft limit: linear to 0.9, then easing towards 1.
    if (std::fabs(total) > 0.9f)
        total = std::copysign(0.9f + 0.1f * std::tanh((std::fabs(total) - 0.9f) / 0.1f), total);
    // A bump stop where the steering ends, when the wheel turns further: cars at 270 degrees with the game's steering
    // (where it reaches full input) or car_rotation with linear steering (none at 0, the whole wheel); bikes at
    // bike_rotation, else as cars. Full force kBumpRamp degrees past it, with damping so it doesn't bounce. Added after
    // the strength setting (ffb_bumpstop is a share of the wheel's full force), so the stop holds even with the force
    // feedback turned down.
    float bump = 0;
    const float range = d.steerScale * 270.0f; // the wheel's rotation, degrees
    const float stop = p.bike ? (gains.bikeRotation > 0 ? gains.bikeRotation : 270.0f)
                              : FfbSettingSteerLinear() ? gains.carRotation : 270.0f;
    if (live > 0 && stop > 0 && stop < range - 1.0f)
    {
        const float past = (std::fabs(pos) - stop / range) * range * 0.5f; // degrees past the stop
        if (past > 0)
            bump = -std::copysign(std::min(1.0f, past / kBumpRamp), pos) * gains.bumpstop - kBumpDamping * d.wheelSpeed;
    }
    const float level = std::clamp(total * d.strength * d.fade + bump * d.fade, -1.0f, 1.0f);

    SDL_HapticEffect fx;
    memset(&fx, 0, sizeof(fx));
    fx.type = SDL_HAPTIC_CONSTANT;
    fx.constant.direction.type = SDL_HAPTIC_STEERING_AXIS;
    fx.constant.length = kEffectMs;
    fx.constant.level = Sint16(std::lround(std::clamp(kConstantToSdl * d.reverse * level, -1.0f, 1.0f) * 32767.0f));
    int& id = d.physicsFx;
    static int warned = 0;
    static uint32_t updates = 0, updateFails = 0;
    if (id < 0)
    {
        if ((id = SDL_CreateHapticEffect(d.haptic, &fx)) < 0)
        {
            if (warned++ < 10)
                Log("wheel: the handling's force was refused: %s", SDL_GetError());
            return;
        }
        Log("wheel: the handling's force is SDL effect %d", id);
        d.physicsSent = fx;
    }
    // Sent when it has moved enough to feel (a direct drive wheel's driver needn't take 500 updates a second of
    // damping noise), or at once when it goes to zero.
    else if (std::abs(fx.constant.level - d.physicsSent.constant.level) >= 16 || (fx.constant.level == 0 && d.physicsSent.constant.level != 0))
    {
        updates++;
        if (SDL_UpdateHapticEffect(d.haptic, id, &fx))
            d.physicsSent = fx;
        else if (updateFails++ < 10)
            Log("wheel: the handling's force could not be updated: %s", SDL_GetError());
    }
    // Played only while the forces are faded in, restarted every kRestartEvery (KeepPlaying): a restart also covers
    // DirectInput stopping effects when the device is acquired again (the game's window taking focus or changing mode).
    if (d.fade <= 0.0f)
    {
        if (d.physicsRunning)
        {
            SDL_StopHapticEffect(d.haptic, id);
            d.physicsRunning = false;
        }
        return;
    }
    const bool wasRunning = d.physicsRunning;
    if (!KeepPlaying(d.haptic, id, d.physicsRunning, d.physicsStarted))
    {
        if (warned++ < 10)
            Log("wheel: the handling's force could not be started (another program holding the wheel?): %s", SDL_GetError());
    }
    else if (!wasRunning)
        Log("wheel: the handling's force started");
    // Every 2 s: what is being played, to tell a silent wheel from a silent model.
    static auto lastLog = steady_clock::now();
    if (const auto now = steady_clock::now(); now - lastLog >= seconds(2))
    {
        lastLog = now;
        Log("wheel: handling force %+.2f (model %+.2f, damping %+.2f, spring %+.2f) x strength %.2f x fade %.2f -> SDL %d, %s, %u updates",
            level, d.physicsLevel, damping, spring, d.strength, d.fade, d.physicsSent.constant.level, d.physicsRunning ? "running" : "NOT running",
            updates);
        updates = 0;
    }
}

// One of the game's blocks onto its SDL effect: created, updated, started or stopped.
void Apply(Driver& d, uint32_t block, float dt)
{
    const uint32_t i = block - 1;
    SDL_HapticEffect fx;
    memset(&fx, 0, sizeof(fx)); // compared whole with the last one sent
    bool play = false;
    if (d.game.Defined(block))
    {
        const wheel::Effect& e = d.game.Get(block);
        const bool centring = e.type == wheel::kSpring || e.type == wheel::kDamper;
        const float scale = wheel::Scale(e, d.game.DeviceGain(), d.strength * (centring ? d.spring : 1.0f)) * d.fade;
        Uint16 condition = 0;
        switch (e.type)
        {
        case wheel::kSpring: condition = SDL_HAPTIC_SPRING; break;
        case wheel::kDamper: condition = SDL_HAPTIC_DAMPER; break;
        case wheel::kInertia: condition = SDL_HAPTIC_INERTIA; break;
        case wheel::kFriction: condition = SDL_HAPTIC_FRICTION; break;
        default: break;
        }
        if (e.type == wheel::kConstant && (d.features & SDL_HAPTIC_CONSTANT))
        {
            // Eased towards the game's value: a step every frame is felt on a direct drive wheel.
            const float target = d.game.Active(block) ? wheel::ConstantLevel(e, scale) : 0.0f;
            d.steering += (target - d.steering) * std::min(1.0f, dt / kSmoothSeconds);
            fx.type = SDL_HAPTIC_CONSTANT;
            fx.constant.direction.type = SDL_HAPTIC_STEERING_AXIS;
            fx.constant.length = kEffectMs;
            fx.constant.level = Sint16(std::lround(kConstantToSdl * d.reverse * d.steering * 32767.0f));
            play = d.game.Active(block);
            // Not resent for the last few units of easing.
            if (d.fx[i] >= 0 && std::abs(fx.constant.level - d.sent[i].constant.level) < 32 && fx.constant.level != 0)
                fx.constant.level = d.sent[i].constant.level;
        }
        else if (condition && (d.features & condition))
        {
            const wheel::Condition c = wheel::ConditionOf(e, scale);
            fx.type = condition;
            fx.condition.direction.type = SDL_HAPTIC_STEERING_AXIS;
            fx.condition.length = kEffectMs;
            fx.condition.right_sat[0] = Uint16(std::lround(c.rightSat * 65535.0f));
            fx.condition.left_sat[0] = Uint16(std::lround(c.leftSat * 65535.0f));
            fx.condition.right_coeff[0] = Sint16(std::lround(c.rightCoeff * 32767.0f));
            fx.condition.left_coeff[0] = Sint16(std::lround(c.leftCoeff * 32767.0f));
            fx.condition.deadband[0] = Uint16(std::lround(c.deadband * 65535.0f));
            fx.condition.center[0] = Sint16(std::lround(c.center * 32767.0f));
            play = d.game.Active(block) && wheel::Felt(c);
        }
    }
    if (FfbPhysicsMode()) // the handling's force instead (ApplyPhysics)
        play = false;
    int& id = d.fx[i];
    if (!play)
    {
        if (id >= 0 && d.running[i])
        {
            SDL_StopHapticEffect(d.haptic, id);
            d.running[i] = false;
        }
        return;
    }
    if (id >= 0 && d.sent[i].type != fx.type)
    {
        SDL_DestroyHapticEffect(d.haptic, id);
        id = -1;
        d.running[i] = false;
    }
    if (id < 0)
    {
        if ((id = SDL_CreateHapticEffect(d.haptic, &fx)) < 0)
        {
            static int warned = 0;
            if (warned++ < 10)
                Log("wheel: the game's effect block %u (SDL type %u) was refused: %s", block, fx.type, SDL_GetError());
            return;
        }
        d.sent[i] = fx;
    }
    else if (memcmp(&fx, &d.sent[i], sizeof(fx)) != 0 && SDL_UpdateHapticEffect(d.haptic, id, &fx))
        d.sent[i] = fx;
    KeepPlaying(d.haptic, id, d.running[i], d.started[i]);
}

// Controllers XInput doesn't see, through SDL's gamepad mapping (GamepadRead).
struct Pad
{
    SDL_Gamepad* gamepad = nullptr;
    SDL_JoystickID id = 0;
    bool playstation = false;
    GamepadInput input;
};
struct Pads
{
    std::mutex mutex;
    std::vector<Pad> pads;
    std::atomic<PromptStyle> style{ PromptStyle::Xbox360 };
    std::atomic<bool> modernXbox{ false }; // an Xbox One / Series pad is connected (ModernXboxConnected)
} g_pads;

void PadAdded(Driver& d, SDL_JoystickID id)
{
    // Wheels and pedals stay with the wheel; Xbox pads with XInput (read there).
    for (const Device& dev : d.devices)
        if (dev.id == id)
            return;
    const SDL_GamepadType type = SDL_GetGamepadTypeForID(id);
    const uint16_t vid = SDL_GetJoystickVendorForID(id);
    if (vid == 0x045E || type == SDL_GAMEPAD_TYPE_XBOX360 || type == SDL_GAMEPAD_TYPE_XBOXONE)
        return;
    Pad pad;
    if (!(pad.gamepad = SDL_OpenGamepad(id)))
        return;
    pad.id = id;
    pad.playstation = type == SDL_GAMEPAD_TYPE_PS3 || type == SDL_GAMEPAD_TYPE_PS4 || type == SDL_GAMEPAD_TYPE_PS5;
    const char* name = SDL_GetGamepadName(pad.gamepad);
    Log("gamepad: %s (%04X:%04X, type %d) as an Xbox 360 pad", name ? name : "?", vid, SDL_GetJoystickProductForID(id), int(type));
    std::lock_guard lock(g_pads.mutex);
    // The only controller (no XInput pad connected): its icons from the start, not only once it is used.
    XINPUT_STATE probe{};
    bool xinput = false;
    for (DWORD slot = 0; slot < XUSER_MAX_COUNT && !xinput; slot++)
        xinput = XInputGetState(slot, &probe) == ERROR_SUCCESS;
    if (!xinput && g_pads.pads.empty() && pad.playstation)
        g_pads.style = PromptStyle::PlayStation;
    g_pads.pads.push_back(pad);
}

void PadRemoved(SDL_JoystickID id)
{
    std::lock_guard lock(g_pads.mutex);
    for (auto it = g_pads.pads.begin(); it != g_pads.pads.end(); ++it)
        if (it->id == id)
        {
            Log("gamepad: disconnected");
            SDL_CloseGamepad(it->gamepad);
            g_pads.pads.erase(it);
            return;
        }
}

// Whether to show modern Xbox prompts for XInput pads: XInput doesn't say which pad it is, so Windows'
// device list is checked. Any XInput pad (an IG_ interface) that isn't a genuine Xbox 360 one (Microsoft's
// wired 028E, 028F and wireless receiver 0719, 0291) counts: Xbox One / Series pads and third-party pads,
// most of which are modern-style even when they report as a 360 pad (an 8BitDo in X-input mode).
bool ModernXboxConnected()
{
    UINT n = 0;
    if (GetRawInputDeviceList(nullptr, &n, sizeof(RAWINPUTDEVICELIST)) != 0 || !n)
        return false;
    std::vector<RAWINPUTDEVICELIST> list(n);
    if (GetRawInputDeviceList(list.data(), &n, sizeof(RAWINPUTDEVICELIST)) == UINT(-1))
        return false;
    for (UINT i = 0; i < n; i++)
    {
        if (list[i].dwType != RIM_TYPEHID)
            continue;
        char name[512] = {};
        UINT size = sizeof(name);
        if (GetRawInputDeviceInfoA(list[i].hDevice, RIDI_DEVICENAME, name, &size) == UINT(-1))
            continue;
        std::string s(name);
        for (char& c : s)
            c = char(toupper(uint8_t(c)));
        if (s.find("IG_") == std::string::npos)
            continue;
        const size_t at = s.find("PID_");
        const std::string pid = at == std::string::npos ? "" : s.substr(at + 4, 4);
        const bool genuine360 = s.find("VID_045E") != std::string::npos && (pid == "028E" || pid == "028F" || pid == "0719" || pid == "0291");
        if (!genuine360)
            return true;
    }
    return false;
}

void ReadPads()
{
    static auto checked = steady_clock::time_point{};
    if (steady_clock::now() - checked > seconds(2))
    {
        checked = steady_clock::now();
        const bool modern = ModernXboxConnected();
        if (modern != g_pads.modernXbox.exchange(modern))
        {
            Log("gamepad: %s", modern ? "an XInput pad other than a genuine Xbox 360 one: modern Xbox prompts" : "Xbox 360 prompts for XInput pads");
            if (g_pads.style != PromptStyle::PlayStation)
                g_pads.style = modern ? PromptStyle::XboxSeries : PromptStyle::Xbox360;
        }
    }
    static const std::pair<SDL_GamepadButton, uint16_t> kButtons[] = { { SDL_GAMEPAD_BUTTON_SOUTH, XINPUT_GAMEPAD_A },
        { SDL_GAMEPAD_BUTTON_EAST, XINPUT_GAMEPAD_B }, { SDL_GAMEPAD_BUTTON_WEST, XINPUT_GAMEPAD_X },
        { SDL_GAMEPAD_BUTTON_NORTH, XINPUT_GAMEPAD_Y }, { SDL_GAMEPAD_BUTTON_BACK, XINPUT_GAMEPAD_BACK },
        { SDL_GAMEPAD_BUTTON_START, XINPUT_GAMEPAD_START }, { SDL_GAMEPAD_BUTTON_LEFT_STICK, XINPUT_GAMEPAD_LEFT_THUMB },
        { SDL_GAMEPAD_BUTTON_RIGHT_STICK, XINPUT_GAMEPAD_RIGHT_THUMB }, { SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, XINPUT_GAMEPAD_LEFT_SHOULDER },
        { SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, XINPUT_GAMEPAD_RIGHT_SHOULDER }, { SDL_GAMEPAD_BUTTON_DPAD_UP, XINPUT_GAMEPAD_DPAD_UP },
        { SDL_GAMEPAD_BUTTON_DPAD_DOWN, XINPUT_GAMEPAD_DPAD_DOWN }, { SDL_GAMEPAD_BUTTON_DPAD_LEFT, XINPUT_GAMEPAD_DPAD_LEFT },
        { SDL_GAMEPAD_BUTTON_DPAD_RIGHT, XINPUT_GAMEPAD_DPAD_RIGHT },
        // The touchpad click as Back too (the DualSense's Create button is small and out of the way).
        { SDL_GAMEPAD_BUTTON_TOUCHPAD, XINPUT_GAMEPAD_BACK } };
    auto trigger = [](int16_t v) { return uint8_t(std::clamp(int(v) * 255 / 32767, 0, 255)); };
    auto flip = [](int16_t v) { return int16_t(std::clamp(-int(v), -32767, 32767)); }; // SDL: down is positive
    std::lock_guard lock(g_pads.mutex);
    for (Pad& pad : g_pads.pads)
    {
        GamepadInput in;
        in.present = true;
        for (auto [b, bit] : kButtons)
            if (SDL_GetGamepadButton(pad.gamepad, b))
                in.buttons |= bit;
        in.leftTrigger = trigger(SDL_GetGamepadAxis(pad.gamepad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER));
        in.rightTrigger = trigger(SDL_GetGamepadAxis(pad.gamepad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER));
        in.lx = SDL_GetGamepadAxis(pad.gamepad, SDL_GAMEPAD_AXIS_LEFTX);
        in.ly = flip(SDL_GetGamepadAxis(pad.gamepad, SDL_GAMEPAD_AXIS_LEFTY));
        in.rx = SDL_GetGamepadAxis(pad.gamepad, SDL_GAMEPAD_AXIS_RIGHTX);
        in.ry = flip(SDL_GetGamepadAxis(pad.gamepad, SDL_GAMEPAD_AXIS_RIGHTY));
        // Used: a button, a trigger or a stick well off centre.
        if (in.buttons || in.leftTrigger > 64 || in.rightTrigger > 64 || std::abs(in.lx) > 16000 || std::abs(in.ly) > 16000)
        {
            g_pads.style = pad.playstation ? PromptStyle::PlayStation : PromptStyle::Xbox360;
        }
        pad.input = in;
    }
}

void Thread()
{
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    // Wheels through DirectInput, where their force feedback is; Xbox controllers stay with XInput.
    // PlayStation and Switch pads through SDL's HID drivers (the right mapping, rumble, the type).
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI, "0");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS4, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS5, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_SWITCH, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_RAWINPUT, "0");
    SDL_SetHint(SDL_HINT_XINPUT_ENABLED, "0");
    LoadBindings();
    Driver& d = g_wheel;
    {
        const Settings& st = GetSettings();
        std::lock_guard lock(d.mutex);
        d.strength = st.wheelStrength / 100.0f;
        d.spring = st.wheelSpring / 100.0f;
        d.reverse = st.wheelReverse ? -1.0f : 1.0f;
        // The 360 wheel turns 270 degrees: a wheel set to 1080 needs a quarter of its turn for full lock.
        d.steerScale = st.wheelRotation ? st.wheelRotation / 270.0f : 1.0f;
    }
    if (!SDL_Init(SDL_INIT_JOYSTICK | SDL_INIT_HAPTIC | SDL_INIT_GAMEPAD))
    {
        Log("wheel: SDL did not start: %s", SDL_GetError());
        FirstPassDone();
        return;
    }
    Log("wheel: SDL %d.%d.%d, looking for wheels", SDL_VERSIONNUM_MAJOR(SDL_GetVersion()), SDL_VERSIONNUM_MINOR(SDL_GetVersion()),
        SDL_VERSIONNUM_MICRO(SDL_GetVersion()));
    auto last = steady_clock::now();
    for (bool first = true;; first = false)
    {
        const auto now = steady_clock::now();
        const float dt = duration<float>(now - last).count();
        last = now;
        {
            std::lock_guard lock(d.mutex);
            if (d.stopped)
                return;
            SDL_Event ev;
            while (SDL_PollEvent(&ev))
                if (ev.type == SDL_EVENT_JOYSTICK_ADDED)
                    Added(d, ev.jdevice.which);
                else if (ev.type == SDL_EVENT_JOYSTICK_REMOVED)
                    Removed(d, ev.jdevice.which);
                else if (ev.type == SDL_EVENT_GAMEPAD_ADDED)
                    PadAdded(d, ev.gdevice.which);
                else if (ev.type == SDL_EVENT_GAMEPAD_REMOVED)
                    PadRemoved(ev.gdevice.which);
            // The devices already plugged in come as events on the first pass.
            if (first && d.wheel < 0)
            {
                Log("wheel: no racing wheel connected");
                RecordWheel(nullptr, false);
            }
            ReadInput(d);
            {
                std::lock_guard inbox(g_inbox.mutex);
                g_inbox.input = d.input;
            }
            ReadPads();
            if (first)
                FirstPassDone();
            TakeInbox(d);
            if (d.haptic)
            {
                const auto hapticStart = steady_clock::now();
                // The game also turns driving off and back on within a fraction of a millisecond every
                // frame for a few seconds after a race loads; only an off that lasts counts.
                const bool driving = d.driving || now - d.stoppedDriving < kDrivingOffAfter;
                // Live while the game updates its steering force (FM2) or its rumble (PGR4).
                const bool live = driving && Focused() &&
                    (now - d.updated < kStaleAfter || now - d.rumbled < kStaleAfter || now - d.physicsAt < kStaleAfter);
                d.fade = live ? std::min(1.0f, d.fade + dt / kFadeInSeconds) : std::max(0.0f, d.fade - dt / kFadeOutSeconds);
                for (uint32_t b = 1; b <= wheel::kMaxBlocks; b++)
                    Apply(d, b, dt);
                ApplyRumble(d);
                ApplyPhysics(d, dt);
                // A pass's calls to the wheel normally take well under a millisecond; a slow one is the driver.
                if (const float ms = duration<float, std::milli>(steady_clock::now() - hapticStart).count(); ms > 50.0f)
                {
                    static int slow = 0;
                    if (slow++ < 20)
                        Log("wheel: the wheel's driver took %.0f ms to take this pass's force feedback", ms);
                }
            }
        }
        std::this_thread::sleep_until(now + milliseconds(2));
    }
}
}

void WheelStart()
{
    if (getenv("PGR4_NO_WHEEL") || g_started.exchange(true))
        return;
    std::fill(std::begin(g_wheel.fx), std::end(g_wheel.fx), -1);
    std::thread(Thread).detach();
    // Before the game starts: it asks whether player 1 has a wheel once, early (about 0.25 s after this
    // without the wait, before SDL had found a DirectInput wheel), and drives a pad's steering and no force
    // feedback for good when it hears no. At most 3 s, should a driver hang SDL's start.
    const auto start = steady_clock::now();
    std::unique_lock lock(g_firstPassMutex);
    if (g_firstPassDone.wait_for(lock, seconds(3), [] { return g_firstPass; }))
        Log("wheel: devices found in %.0f ms, before the game starts", duration<float, std::milli>(steady_clock::now() - start).count());
    else
        Log("wheel: SDL took over 3 s to list the devices; the game starts without waiting (a wheel found later is a pad to it)");
}

void WheelStop()
{
    if (!g_started)
        return;
    // try_lock: a crash on the wheel thread itself holds the mutex.
    std::unique_lock lock(g_wheel.mutex, std::try_to_lock);
    g_wheel.stopped = true;
    if (lock.owns_lock())
        CloseHaptic(g_wheel);
    else if (g_wheel.haptic)
        SDL_StopHapticEffects(g_wheel.haptic);
}

WheelInput WheelRead()
{
    if (!g_present)
        return {};
    std::lock_guard lock(g_inbox.mutex);
    return g_inbox.input;
}

bool WheelHasForceFeedback()
{
    return g_ff;
}

void WheelFfDefine(const wheel::Effect& e)
{
    std::lock_guard lock(g_inbox.mutex);
    g_inbox.game.Define(e);
    if (e.type == wheel::kConstant)
        g_inbox.updated = steady_clock::now();
}

void WheelFfRumble(uint16_t low, uint16_t high)
{
    std::lock_guard lock(g_inbox.mutex);
    g_inbox.rumbleLow = low / 65535.0f;
    g_inbox.rumbleHigh = high / 65535.0f;
    g_inbox.rumbled = steady_clock::now();
}

void WheelPhysicsUpdate(const WheelPhysicsForce& force)
{
    std::lock_guard lock(g_inbox.mutex);
    g_inbox.physics = force;
    g_inbox.physicsAt = steady_clock::now();
}

void WheelFfOperate(uint32_t block, uint32_t op)
{
    std::lock_guard lock(g_inbox.mutex);
    g_inbox.game.Operate(block, op);
}

void WheelFfControl(uint32_t command)
{
    std::lock_guard lock(g_inbox.mutex);
    g_inbox.game.Control(command);
}

void WheelSetDriving(bool driving)
{
    std::lock_guard lock(g_inbox.mutex);
    if (g_inbox.driving && !driving)
        g_inbox.stoppedDriving = steady_clock::now();
    g_inbox.driving = driving;
}

void WheelFfDeviceGain(uint32_t gain)
{
    std::lock_guard lock(g_inbox.mutex);
    g_inbox.game.SetDeviceGain(gain);
}

GamepadInput GamepadRead(uint32_t index)
{
    std::lock_guard lock(g_pads.mutex);
    return index < g_pads.pads.size() ? g_pads.pads[index].input : GamepadInput{};
}

void GamepadRumble(uint32_t index, uint16_t low, uint16_t high)
{
    std::lock_guard lock(g_pads.mutex);
    if (index < g_pads.pads.size())
        SDL_RumbleGamepad(g_pads.pads[index].gamepad, low, high, 1000); // renewed by the game's next call
}

PromptStyle PromptStyleInUse()
{
    return g_pads.style;
}

void NoteXInputPadUsed()
{
    g_pads.style = g_pads.modernXbox ? PromptStyle::XboxSeries : PromptStyle::Xbox360;
}
