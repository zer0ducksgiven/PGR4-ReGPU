// PGR4_TELEMETRY=<file> (or 1: out/telemetry.bin): the player's car as raw memory, every physics step, to find where
// the game keeps its physics state (speed, yaw rate, tyre loads and forces) for force feedback built from the handling.
// Called from the gearbox step (hooks/gear_latch.cpp, sub_822DE628, 60 Hz on the physics thread) for the car whose
// control block player 1's pad writes (sub_822DC420). tools/telemetry.py reads the file.
//
// The file: a header, then one record per step. Header (little-endian u32s after the magic): "PGR4TEL1", version,
// then the byte counts below. Record: "REC1", step, seconds (f64), car, gearbox, controls, how many pointer targets,
// then the control block, the gearbox and the car as they are in guest memory (big-endian), then each target as
// (offset in the car, target address, its bytes). Targets: the structs the car's first kScanBytes point to (the
// physics may keep its rigid body or tyres in their own objects).
#include <windows.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "log.h"
#include "memory.h"

namespace
{
constexpr uint32_t kVersion = 1;
constexpr uint32_t kCarBytes = 0x2000, kGearboxBytes = 0x100, kControlsBytes = 0x40;
constexpr uint32_t kScanBytes = 0x400, kMaxTargets = 24, kTargetBytes = 0x400;
// Guest memory below this is committed (memory.cpp); the executable image's statics and vtables aren't followed.
constexpr uint32_t kCommittedEnd = 0xA0000000, kImageStart = 0x82000000, kImageEnd = 0x84000000, kHeapStart = 0x40000000;

struct Writer
{
    std::mutex mutex;
    std::condition_variable wake;
    std::vector<std::vector<uint8_t>> queue;
    FILE* file = nullptr;
};

Writer& TheWriter()
{
    static Writer w;
    return w;
}

void Put32(std::vector<uint8_t>& out, uint32_t v)
{
    out.insert(out.end(), reinterpret_cast<uint8_t*>(&v), reinterpret_cast<uint8_t*>(&v) + 4);
}

void PutGuest(std::vector<uint8_t>& out, uint32_t address, uint32_t bytes)
{
    const uint8_t* p = GuestPtr<uint8_t>(address);
    out.insert(out.end(), p, p + bytes);
}

bool Readable(uint32_t address, uint32_t bytes)
{
    return address >= kHeapStart && address < kCommittedEnd - bytes && !(address >= kImageStart && address < kImageEnd);
}

// The file, opened on the first record; a thread writes the records so the physics step never waits on the disk.
bool Open()
{
    static const bool on = [] {
        const char* v = getenv("PGR4_TELEMETRY");
        if (!v || !*v || !strcmp(v, "0"))
            return false;
        const std::string path = strcmp(v, "1") ? v : "out/telemetry.bin";
        Writer& w = TheWriter();
        if (!(w.file = fopen(path.c_str(), "wb")))
        {
            Log("telemetry: could not open %s", path.c_str());
            return false;
        }
        std::vector<uint8_t> header = { 'P', 'G', 'R', '4', 'T', 'E', 'L', '1' };
        for (uint32_t v : { kVersion, kCarBytes, kGearboxBytes, kControlsBytes, kScanBytes, kMaxTargets, kTargetBytes })
            Put32(header, v);
        fwrite(header.data(), 1, header.size(), w.file);
        std::thread([] {
            Writer& w = TheWriter();
            std::vector<std::vector<uint8_t>> batch;
            for (;;)
            {
                {
                    std::unique_lock lock(w.mutex);
                    w.wake.wait_for(lock, std::chrono::milliseconds(250), [&] { return !w.queue.empty(); });
                    batch.swap(w.queue);
                }
                for (const auto& r : batch)
                    fwrite(r.data(), 1, r.size(), w.file);
                if (!batch.empty())
                    fflush(w.file);
                batch.clear();
            }
        }).detach();
        Log("telemetry: recording the player's car to %s (%u + %u x %u bytes a step)", path.c_str(), kCarBytes, kMaxTargets, kTargetBytes);
        return true;
    }();
    return on;
}
}

// The pad's control block for each player, from sub_822DC420 (hooks/gear_latch.cpp).
std::atomic<uint32_t> g_padControls[4];

void TelemetryRecord(uint32_t gearbox, uint32_t car, uint32_t controls);

// From the car gearbox step, after the game's: car = gearbox+36, controls = car+808. Only player 1's car.
void TelemetryStep(uint32_t gearbox, uint32_t car, uint32_t controls)
{
    if (!controls || controls != g_padControls[0].load(std::memory_order_relaxed))
        return;
    TelemetryRecord(gearbox, car, controls);
}

// From the bike gearbox step (sub_822FB680), for player 1's bike: the bike in the car's place (its struct differs) and,
// as the "control block", the bike's bytes from +3200, which hold its gear presses (+3230, +3231).
void TelemetryBikeStep(uint32_t gearbox, uint32_t bike)
{
    TelemetryRecord(gearbox, bike, bike + 3200);
}

void TelemetryRecord(uint32_t gearbox, uint32_t car, uint32_t controls)
{
    if (!Readable(car, kCarBytes) || !Open())
        return;
    static uint32_t step = 0;
    static const auto start = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();

    // The distinct structs the start of the car points to.
    std::vector<std::pair<uint32_t, uint32_t>> targets;
    for (uint32_t off = 0; off < kScanBytes && targets.size() < kMaxTargets; off += 4)
    {
        const uint32_t v = __builtin_bswap32(*GuestPtr<uint32_t>(car + off));
        if ((v & 3) || !Readable(v, kTargetBytes) || v == car || (v >= car && v < car + kCarBytes))
            continue;
        bool seen = false;
        for (const auto& t : targets)
            seen |= t.second == v;
        if (!seen)
            targets.emplace_back(off, v);
    }
    // The player's car's render object (hooks/steering_anim.cpp), where the game keeps what it draws the car with: its
    // 2 KB as two targets (0xF000, 0xF400) and the structs its first 1 KB points to (0x10000 + their offset), to find
    // the steering wheel's animation.
    extern std::atomic<uint32_t> g_playerRender;
    if (const uint32_t render = g_playerRender.load(std::memory_order_relaxed); render && Readable(render, 0x800))
    {
        targets.emplace_back(0xF000, render);
        targets.emplace_back(0xF400, render + 0x400);
        uint32_t followed = 0;
        for (uint32_t off = 0; off < 0x400 && followed < 16; off += 4)
        {
            const uint32_t v = __builtin_bswap32(*GuestPtr<uint32_t>(render + off));
            if ((v & 3) || !Readable(v, kTargetBytes) || (v >= render && v < render + 0x800) || v == car)
                continue;
            bool seen = false;
            for (const auto& t : targets)
                seen |= t.second == v;
            if (!seen)
                targets.emplace_back(0x10000 + off, v), followed++;
        }
    }

    std::vector<uint8_t> r;
    r.reserve(48 + kControlsBytes + kGearboxBytes + kCarBytes + targets.size() * (8 + kTargetBytes));
    r.insert(r.end(), { 'R', 'E', 'C', '1' });
    Put32(r, step++);
    r.insert(r.end(), reinterpret_cast<const uint8_t*>(&seconds), reinterpret_cast<const uint8_t*>(&seconds) + 8);
    Put32(r, car);
    Put32(r, gearbox);
    Put32(r, controls);
    Put32(r, uint32_t(targets.size()));
    PutGuest(r, controls, kControlsBytes);
    PutGuest(r, gearbox, kGearboxBytes);
    PutGuest(r, car, kCarBytes);
    for (const auto& [off, address] : targets)
    {
        Put32(r, off);
        Put32(r, address);
        PutGuest(r, address, kTargetBytes);
    }
    Writer& w = TheWriter();
    {
        std::lock_guard lock(w.mutex);
        w.queue.push_back(std::move(r));
    }
    w.wake.notify_one();
}
