// Known racing wheels, pedals, shifters and handbrakes: which axis and button is which, so nothing is guessed from
// where the axes rest. Ported from Forza Motorsport 3 ReGPU's src/input/wheel/wheel_logic.h, which ports them from
// Forza Horizon 1: ReImagined's racing wheel driver (BSD 3-Clause, see NOTICE-wheel.md). Their sources:
// JacKeTUs/simracing-hwdb, Project Motor Racing's device maps (Apkallu-Industries/Pitwall), gotzl/hid-fanatecff,
// mherbold/SimagicHPR, and Logitech's and PCGamingWiki's button tables.
// Numbering is SDL's on Windows: axes in HID usage order (X, Y, Z, Rx, Ry, Rz, sliders), buttons from 0.
#pragma once

#include <cctype>
#include <cstdint>
#include <string>
#include <string_view>

namespace wheel_devices
{
// The pad buttons a wheel's buttons press, by wheel button (-1: none).
struct Buttons
{
    int a, b, x, y, lb, rb, back, start, ls, rs;
};

// A wheel whose axes and buttons are known. axes: the axis count the layout holds for (0: any).
struct WheelModel
{
    uint16_t vid, pid;
    const char* name;
    int axes;
    int throttle, brake, clutch; // on the wheel, for pedals that plug into it
    Buttons buttons;
    // An H-shifter on the wheel: the button of gear 1 (the others follow), how many gears, reverse's button; -1 none.
    // The Logitech Driving Force Shifter on a G29/G920/G923: 1-6 on 12-17; the G25's own: 1-6 on 8-13, reverse 14.
    int shifterFirst, shifterGears, shifterReverse;
};

// Logitech: pedals on axes 1-3 that rest at the maximum. The PlayStation layout (G29, G923 for PlayStation): cross,
// square, circle, triangle, the right and left paddle, R2, L2, Share, Options, R3, L3. The Xbox one (G920, G923 for
// Xbox): A, B, X, Y, the paddles, Menu, View, RSB, LSB. Thrustmaster (Project Motor Racing's maps): steering X, brake
// Y, throttle Rz, clutch slider, the paddles on 0 and 1, only with the axis count the map was made for.
constexpr Buttons kPlayStation = { 0, 2, 1, 3, 5, 4, 8, 9, 11, 10 };
constexpr Buttons kXbox = { 0, 1, 2, 3, 5, 4, 7, 6, 9, 8 };
constexpr Buttons kLogitechOlder = { 0, 1, 2, 3, 5, 4, 8, 9, 11, 10 }; // Driving Force GT
// The G25 (and G27): the shifter's four black buttons 0-3, the paddles 4 (right) and 5 (left), the wheel's two buttons
// 6 and 7, the H-shifter's gears 8-14 (so nothing there by default: Back and Start on 8 and 9 made 1st gear hold Back
// and 2nd pause the game), the red buttons 15-18. Pedals on axes 1 (throttle), 2 (brake) and 4 (clutch), from a G25.
constexpr Buttons kG25 = { 0, 1, 2, 3, 5, 4, 6, 7, -1, -1 };
inline constexpr WheelModel kWheels[] = {
    { 0x046D, 0xC24F, "Logitech G29", 0, 1, 2, 3, kPlayStation, 12, 6, 18 },
    { 0x046D, 0xC266, "Logitech G923", 0, 1, 2, 3, kPlayStation, 12, 6, 18 },
    { 0x046D, 0xC267, "Logitech G923", 0, 1, 2, 3, kPlayStation, 12, 6, 18 },
    { 0x046D, 0xC262, "Logitech G920", 0, 1, 2, 3, kXbox, 12, 6, 11 },
    { 0x046D, 0xC26E, "Logitech G923 (Xbox)", 0, 1, 2, 3, kXbox, 12, 6, 11 },
    { 0x046D, 0xC26D, "Logitech G923 (Xbox)", 0, 1, 2, 3, kXbox, 12, 6, 11 },
    { 0x046D, 0xC29A, "Logitech Driving Force GT", 0, 1, 2, 3, kLogitechOlder, -1, 0, -1 },
    { 0x046D, 0xC29B, "Logitech G27", 0, 1, 2, 3, kG25, -1, 0, -1 },
    { 0x046D, 0xC299, "Logitech G25", 0, 1, 2, 4, kG25, 8, 6, 14 },
    { 0x044F, 0xB67F, "Thrustmaster TMX", 4, 2, 1, 3, { 4, 8, 2, 9, 0, 1, 6, 7, 5, 10 }, -1, 0, -1 },
    { 0x044F, 0xB669, "Thrustmaster TX", 4, 2, 1, 3, { 4, 8, 2, 9, 0, 1, 3, 5, -1, -1 }, -1, 0, -1 },
    { 0x044F, 0xB692, "Thrustmaster TS-XW", 4, 2, 1, 3, { 12, 8, 2, 9, 0, 1, 6, 7, -1, -1 }, -1, 0, -1 },
    { 0x044F, 0xB689, "Thrustmaster TS-PC Racer", 4, 2, 1, 3, { 12, 8, 2, 9, 0, 1, 6, 7, -1, -1 }, -1, 0, -1 },
    { 0x044F, 0xB66E, "Thrustmaster T300 RS", 4, 2, 1, 3, { 5, 4, 3, 2, 0, 1, 6, 7, 10, 11 }, -1, 0, -1 },
    { 0x044F, 0xB677, "Thrustmaster T150", 4, 2, 1, 3, { 5, 4, 3, 2, 0, 1, 6, 7, 10, 11 }, -1, 0, -1 },
    { 0x044F, 0xB684, "Thrustmaster T-GT", 8, 5, 1, 6, { 5, 4, 3, 2, 0, 1, 6, 7, 10, 11 }, -1, 0, -1 },
};

inline const WheelModel* FindWheel(uint16_t vid, uint16_t pid, int axes)
{
    for (const auto& m : kWheels)
        if (m.vid == vid && m.pid == pid && (!m.axes || m.axes == axes))
            return &m;
    return nullptr;
}

// Pedals, shifters and handbrakes on their own USB device.
enum class Role : uint8_t { Unknown, Pedals, Shifter, Handbrake };
struct AuxModel
{
    uint16_t vid, pid;
    Role role;
    const char* name;
    int axes = 0; // pedals: the axis count the layout below holds for (0: not known)
    int throttle = -1, brake = -1, clutch = -1;
    int firstGear = -1; // shifter: the button of gear 1; the others follow
    int gears = 0;
    int reverse = -1;
    int up = -1, down = -1; // a sequential shifter (or the sequential mode)
};
inline constexpr AuxModel kAux[] = {
    { 0x0483, 0x0525, Role::Pedals, "Simagic P1000", 3, 2, 1, 0 },
    { 0x0483, 0x0524, Role::Pedals, "Simagic P2000", 3, 2, 1, 0 },
    { 0x3670, 0x0902, Role::Pedals, "Simagic P2000 (haptic)", 3, 2, 1, 0 },
    { 0x3670, 0x0903, Role::Pedals, "Simagic P500" },
    { 0x3670, 0x0905, Role::Pedals, "Simagic P700" },
    { 0x0483, 0x0531, Role::Shifter, "Simagic DS-8X", 0, -1, -1, -1, 0, 7, 8, 10, 9 },
    { 0x0483, 0x0530, Role::Handbrake, "Simagic TB-1 handbrake" },
    { 0x3670, 0x0A04, Role::Handbrake, "Simagic TB-RS handbrake" },
    { 0x0EB7, 0x6204, Role::Pedals, "Fanatec CSL Elite Pedals LC", 3, 0, 1, 2 },
    { 0x0EB7, 0x6205, Role::Pedals, "Fanatec CSL Pedals" },
    { 0x0EB7, 0x6206, Role::Pedals, "Fanatec CSL Elite Pedals LC V2", 3, 0, 1, 2 },
    { 0x0EB7, 0x183B, Role::Pedals, "Fanatec ClubSport Pedals V3", 3, 0, 1, 2 },
    { 0x0EB7, 0x1A92, Role::Shifter, "Fanatec ClubSport Shifter SQ", 0, -1, -1, -1, 1, 7, 0, 9, 8 },
    { 0x0EB7, 0x1A93, Role::Handbrake, "Fanatec ClubSport Handbrake" },
    { 0x044F, 0xB371, Role::Pedals, "Thrustmaster T-LCM", 3, 0, 2, 1 },
    { 0x044F, 0xB660, Role::Shifter, "Thrustmaster TH8 RS", 0, -1, -1, -1, 0, 7, 7, 9, 8 },
    { 0x044F, 0xB695, Role::Handbrake, "Thrustmaster TSS handbrake" },
    { 0x046D, 0xC26A, Role::Pedals, "Logitech G PRO Racing Pedals", 3, 0, 1, 2 },
    { 0x046D, 0xC277, Role::Pedals, "Logitech RS Pedals" },
    { 0x046D, 0xC278, Role::Shifter, "Logitech RS Shifter and Handbrake" },
    { 0x046D, 0xC273, Role::Shifter, "Logitech Driving Force Shifter (USB adapter)", 0, -1, -1, -1, 0, 6, 6 },
    { 0x30B7, 0x1001, Role::Pedals, "Heusinkveld Sprint", 3, 0, 1, 2 },
    { 0x30B7, 0x1003, Role::Pedals, "Heusinkveld Ultimate", 3, 0, 1, 2 },
    { 0x30B7, 0x1004, Role::Pedals, "Heusinkveld Race Center", 3, 0, 1, 2 },
    { 0x10C4, 0x8B02, Role::Pedals, "Heusinkveld Pedals (DC)", 3, 0, 1, 2 },
    { 0xA020, 0x3142, Role::Shifter, "Heusinkveld Sequential Shifter" },
    { 0x30B7, 0x1005, Role::Shifter, "Heusinkveld Shifter" },
    { 0x30B7, 0x1006, Role::Shifter, "Heusinkveld Shifter" },
    { 0x346E, 0x0003, Role::Pedals, "Moza SR-P", 3, 0, 1, 2 },
    { 0x346E, 0x0001, Role::Pedals, "Moza CRP", 3, 0, 1, 2 },
    { 0x346E, 0x0008, Role::Pedals, "Moza mBooster", 3, 0, 1, 2 },
    { 0x346E, 0x0013, Role::Pedals, "Moza mBooster", 3, 0, 1, 2 },
    { 0x346E, 0x001E, Role::Shifter, "Moza HGP", 0, -1, -1, -1, 5, 7, 4 },
    { 0x346E, 0x0023, Role::Shifter, "Moza SGP" },
};

inline const AuxModel* FindAux(uint16_t vid, uint16_t pid)
{
    for (const auto& m : kAux)
        if (m.vid == vid && m.pid == pid)
            return &m;
    return nullptr;
}

// What a device's name says it is; a name that also says "wheel" is a wheel base.
inline Role RoleByName(std::string_view name)
{
    std::string n;
    for (unsigned char c : name)
        n += char(std::tolower(c));
    auto has = [&](std::string_view w) { return n.find(w) != std::string::npos; };
    if (has("wheel"))
        return Role::Unknown;
    if (has("pedal"))
        return Role::Pedals;
    if (has("shifter") || has("th8a") || has("th8 rs") || has("gear shift"))
        return Role::Shifter;
    if (has("handbrake") || has("hand brake"))
        return Role::Handbrake;
    return Role::Unknown;
}
} // namespace wheel_devices
