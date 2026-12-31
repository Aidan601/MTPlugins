// Playback speed of the preview's anims, see playspeed.h.
#include "modtools_plugin.hpp"
#include "playspeed.h"
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace ba::playspeed
{
namespace
{
    const uintptr_t kOpts = 0x14118D620;         // previewWindowOpts (pointer)
    const uintptr_t kClockCall = 0x14012A197;    // the frame function's call [clock]
    const size_t kOptsTime = 0xB528, kOptsPaused = 0xB530, kOptsClock = 0xB534;
    using ClockFn = long (*)();

    uint8_t** g_opts = nullptr;
    ClockFn g_clock = nullptr;
    double g_speed = 1;
    double g_carry = 0;        // the part of a millisecond the integer clock cannot hold
    int g_set = 0, g_add = 0;  // the clock value First wrote and the milliseconds it stands for
    int g_end = 0, g_gap = 0;  // the last frame: the clock at Last, the time between First and Last
    bool g_open = false;

    double g_ticks = 0, g_tickAt = 0;
    double Millis()
    {
        static const LARGE_INTEGER hz = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f; }();
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        return double(now.QuadPart) * 1000.0 / double(hz.QuadPart);
    }
    uint8_t* Opts() { return g_opts ? *g_opts : nullptr; }
}

void Install()
{
    const ModToolsApeApi* ape = rp::Ape();
    if (!ape) return;
    const uint8_t* p = static_cast<const uint8_t*>(ape->ApeAddress(rp::self, kClockCall));
    if (!p || p[0] != 0xFF || p[1] != 0x15) { rp::Log("playspeed: APE's clock call not found, no playback speed"); return; }
    g_clock = *reinterpret_cast<ClockFn const*>(p + 6 + *reinterpret_cast<const int32_t*>(p + 2));
    g_opts = static_cast<uint8_t**>(ape->ApeAddress(rp::self, kOpts));
}

double Speed() { return g_speed; }

void Set(double speed)
{
    if (!g_clock || !g_opts) return;
    Ticks();                   // the time so far passed at the old speed
    g_speed = std::clamp(speed, 0.01, 10.0);
    g_carry = 0;
}

unsigned long long Ticks()
{
    const double now = Millis();
    if (g_tickAt == 0) { g_tickAt = now; g_ticks = 1000000; }
    g_ticks += (now - g_tickAt) * g_speed;
    g_tickAt = now;
    return static_cast<unsigned long long>(g_ticks);
}

void First()
{
    g_open = false;
    uint8_t* o = Opts();
    if (g_speed == 1 || !o || o[kOptsPaused]) { g_gap = 0; return; }
    int& clock = *reinterpret_cast<int*>(o + kOptsClock);
    const int now = int(g_clock());
    const int real = std::max(0, now - clock + (std::abs(clock - g_end) <= 2 ? g_gap : 0));
    const double want = real * g_speed + g_carry;
    g_add = int(want);
    g_carry = want - g_add;
    g_set = clock = now - g_add;
    g_end = now;
    g_open = true;
}

// The frame function reads the clock itself: the work since First would pass at full speed.
void Last()
{
    uint8_t* o = Opts();
    if (!g_open || !o || o[kOptsPaused]) return;
    int& clock = *reinterpret_cast<int*>(o + kOptsClock);
    const int now = int(g_clock());
    if (clock == g_set) *reinterpret_cast<double*>(o + kOptsTime) += g_add / 1000.0;   // else the weapon preview has used it
    clock = now;
    g_gap = now - g_end;
    g_end = now;
}

bool Command(const std::string& c, std::string& reply)
{
    if (c.rfind("playspeed", 0) != 0) return false;
    if (c.size() > 10) Set(atof(c.c_str() + 10));
    char b[80];
    snprintf(b, sizeof b, "playback speed %.2fx%s", g_speed, g_clock ? "" : " (not available)");
    reply = b;
    return true;
}
}
