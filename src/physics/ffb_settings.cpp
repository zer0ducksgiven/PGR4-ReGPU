// Force feedback settings (physics/ffb_settings.h): settings.ini's ffb_* keys, re-read when the file changes (checked
// at most once a second, so the wheel thread's 500 passes a second never touch the disk), the environment over them.
#include "physics/ffb_settings.h"

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>

#include "kernel/runtime.h"
#include "log.h"

namespace
{
struct Key
{
    const char* ini;
    const char* env;
    float FfbGains::*gain;
};
const Key kKeys[] = {
    { "ffb_align", "PGR4_FFB_ALIGN", &FfbGains::align },
    { "ffb_oversteer", "PGR4_FFB_OVERSTEER", &FfbGains::oversteer },
    { "ffb_follow", "PGR4_FFB_FOLLOW", &FfbGains::follow },
    { "ffb_bike", "PGR4_FFB_BIKE", &FfbGains::bike },
    { "ffb_scrub", "PGR4_FFB_SCRUB", &FfbGains::scrub },
    { "ffb_texture", "PGR4_FFB_TEXTURE", &FfbGains::texture },
    { "ffb_impact", "PGR4_FFB_IMPACT", &FfbGains::impact },
    { "ffb_damping", "PGR4_FFB_DAMPING", &FfbGains::damping },
    { "ffb_spring", "PGR4_FFB_SPRING", &FfbGains::spring },
    { "ffb_engine", "PGR4_FFB_ENGINE", &FfbGains::engine },
    { "ffb_limiter", "PGR4_FFB_LIMITER", &FfbGains::limiter },
    { "ffb_shift", "PGR4_FFB_SHIFT", &FfbGains::shift },
    { "ffb_rumble", "PGR4_FFB_RUMBLE", &FfbGains::rumble },
    { "ffb_bumpstop", "PGR4_FFB_BUMPSTOP", &FfbGains::bumpstop },
};

float Percent(const char* text)
{
    const float v = float(atof(text)) / 100.0f;
    return v < 0.0f ? 0.0f : v > 2.0f ? 2.0f : v;
}

// settings.ini's value for a key ("" if absent).
std::string IniValue(const std::string& text, const char* key)
{
    const size_t n = strlen(key);
    for (size_t at = 0; at < text.size();)
    {
        const size_t end = std::min(text.find('\n', at), text.size());
        if (text.compare(at, n, key) == 0 && at + n < end && text[at + n] == '=')
        {
            std::string v = text.substr(at + n + 1, end - at - n - 1);
            while (!v.empty() && (v.back() == '\r' || v.back() == ' '))
                v.pop_back();
            return v;
        }
        at = end + 1;
    }
    return "";
}

std::string IniText()
{
    std::ifstream in(UserDir() / "settings.ini", std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

std::mutex g_mutex;
FfbGains g_gains;
std::filesystem::file_time_type g_stamp{};
auto g_checked = std::chrono::steady_clock::time_point{};
bool g_read = false;
}

FfbGains FfbCurrentGains()
{
    std::lock_guard lock(g_mutex);
    const auto now = std::chrono::steady_clock::now();
    if (g_read && now - g_checked < std::chrono::seconds(1))
        return g_gains;
    g_checked = now;
    std::error_code ec;
    const auto stamp = std::filesystem::last_write_time(UserDir() / "settings.ini", ec);
    if (g_read && (ec || stamp == g_stamp))
        return g_gains;
    g_stamp = stamp;
    const std::string text = IniText();
    FfbGains gains;
    std::string changed;
    for (const Key& k : kKeys)
    {
        if (const char* v = getenv(k.env); v && *v)
            gains.*k.gain = Percent(v);
        else if (const std::string v = IniValue(text, k.ini); !v.empty())
            gains.*k.gain = Percent(v.c_str());
        if (gains.*k.gain != g_gains.*k.gain || !g_read)
            changed += std::string(changed.empty() ? "" : ", ") + (k.ini + 4) + " " + std::to_string(int(gains.*k.gain * 100.0f + 0.5f)) + "%";
    }
    // The bikes' and (with linear steering) the cars' rotation, degrees.
    struct Rotation
    {
        const char *env, *ini, *what;
        float FfbGains::*value;
    };
    static const Rotation rotations[] = { { "PGR4_BIKE_ROTATION", "bike_rotation", "bike rotation ", &FfbGains::bikeRotation },
        { "PGR4_CAR_ROTATION", "car_rotation", "car rotation ", &FfbGains::carRotation } };
    for (const Rotation& r : rotations)
    {
        if (const char* v = getenv(r.env); v && *v)
            gains.*r.value = float(atof(v));
        else if (const std::string v = IniValue(text, r.ini); !v.empty())
            gains.*r.value = float(atof(v.c_str()));
        gains.*r.value = gains.*r.value < 0 ? 0 : gains.*r.value > 3600 ? 3600 : gains.*r.value;
        if (gains.*r.value != g_gains.*r.value || !g_read)
            changed += std::string(changed.empty() ? "" : ", ") + r.what + std::to_string(int(gains.*r.value)) + " degrees";
    }
    if (!changed.empty())
        Log("ffb: strengths %s%s", g_read ? "now " : "", changed.c_str());
    g_gains = gains;
    g_read = true;
    return g_gains;
}

bool FfbSettingPhysics()
{
    static const bool on = [] {
        if (const char* v = getenv("PGR4_FFB"); v && *v)
            return _stricmp(v, "physics") == 0;
        // ffb_model, not the older ffb_mode: every launcher save wrote ffb_mode=game while the game's own was the default,
        // so with that key nobody would get the new default.
        return IniValue(IniText(), "ffb_model") != "game";
    }();
    return on;
}

bool FfbSettingSteerLinear()
{
    static const bool on = [] {
        if (const char* v = getenv("PGR4_STEER_LINEAR"); v && *v)
            return strcmp(v, "1") == 0;
        return IniValue(IniText(), "steer_linear") == "1";
    }();
    return on;
}

bool FfbSettingShifterClutch()
{
    static const bool on = [] {
        if (const char* v = getenv("PGR4_SHIFTER_CLUTCH"); v && *v)
            return strcmp(v, "1") == 0;
        return IniValue(IniText(), "shifter_clutch") == "1";
    }();
    return on;
}

bool FfbSettingSteerAnim()
{
    static const bool on = [] {
        if (const char* v = getenv("PGR4_STEER_ANIM"); v && *v)
            return _stricmp(v, "input") == 0 || strcmp(v, "1") == 0;
        return IniValue(IniText(), "steer_anim") == "1";
    }();
    return on;
}
