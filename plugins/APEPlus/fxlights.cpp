// The effects' lights as real lights of APE's preview scene.
#include "fxlights.h"
#include "fxplayer.h"
#include "previewfix.h"
#include "modtools_plugin.hpp"
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace ba::fxlights
{
namespace
{
    // IDA addresses (base 0x140000000), rebased through ApeAddress, with the first bytes they must have
    struct Site { uintptr_t at; uint8_t head[8]; };
    const Site kBeginScene = {0x14055EC30, {0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x10, 0x48}};    // (scene desc)
    const Site kAddLight = {0x140563280, {0x48, 0x89, 0x5C, 0x24, 0x18, 0x55, 0x48, 0x8B}};      // (light), between scene start and end
    const Site kCreate = {0x1404432B0, {0x48, 0x8B, 0xC4, 0x55, 0x41, 0x56, 0x41, 0x57}};        // (shared_ptr out, config)
    const Site kUpdate = {0x1404435A0, {0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74}};        // (light, config)
    const Site kConfigInit = {0x1402484A0, {0xC7, 0x41, 0x40, 0x04, 0x00, 0x00, 0x00, 0x33}};    // (config)
    const Site kSpotCone = {0x140252FB0, {0x40, 0x53, 0x48, 0x83, 0xEC, 0x60, 0x83, 0x79}};      // (config): before the other two
    const Site kShadowXform = {0x1402530E0, {0x40, 0x53, 0x48, 0x81, 0xEC, 0x40, 0x01, 0x00}};   // (config)
    const Site kReach = {0x140253340, {0x8B, 0x41, 0x40, 0x83, 0xF8, 0x02, 0x75, 0x43}};         // (config): the culling radius

    const size_t kDescType = 48, kDescMode = 56, kDescExposure = 0x6C;   // scene desc
    const int kSceneCamera = 1, kModeLit = 3;
    const size_t kConfigSize = 0x400;            // the config is 0x230 bytes, the update reads the enabled byte after it
    const size_t kMaxLights = 32;

    struct Shared { uint8_t* light; uint8_t* ctrl; };
    using BeginFn = int64_t (*)(uint8_t* desc);
    using LightFn = void (*)(uint8_t* light);
    using CreateFn = Shared* (*)(Shared* out, const uint8_t* config);
    using UpdateFn = int64_t (*)(uint8_t* light, const uint8_t* config);
    using ConfigFn = int64_t (*)(uint8_t* config);
    BeginFn g_origBegin = nullptr;
    LightFn g_add = nullptr;
    CreateFn g_create = nullptr;
    UpdateFn g_update = nullptr;
    ConfigFn g_init = nullptr, g_spotCone = nullptr, g_shadowXform = nullptr, g_reach = nullptr;
    bool g_ready = false, g_broken = false;
    DWORD g_mainThread = 0;
    std::vector<Shared> g_held;                  // one APE light per fx light, valid until released here
    uint64_t g_added = 0, g_scenes = 0;
    float g_exposure = 0;
    int g_mode = 0;

    void* At(const Site& s)
    {
        void* p = rp::Ape() ? rp::Ape()->ApeAddress(rp::self, s.at) : nullptr;
        return p && memcmp(p, s.head, sizeof s.head) == 0 ? p : nullptr;
    }

    void Drop(Shared& s)
    {
        uint8_t* c = s.ctrl;
        s = Shared{};
        if (!c || InterlockedDecrement(reinterpret_cast<volatile LONG*>(c + 8)) != 0) return;
        void** vt = *reinterpret_cast<void***>(c);
        reinterpret_cast<void (*)(void*)>(vt[0])(c);
        if (InterlockedDecrement(reinterpret_cast<volatile LONG*>(c + 12)) == 0) reinterpret_cast<void (*)(void*)>(vt[1])(c);
    }

    void Fill(uint8_t* c, const fxplayer::Light& l, float exposure)
    {
        g_init(c);
        auto f = [&](size_t at, float v) { memcpy(c + at, &v, 4); };
        auto n = [&](size_t at, int v) { memcpy(c + at, &v, 4); };
        n(64, l.spot ? 2 : 4);
        memcpy(c + 72, l.origin, 12);
        f(84, l.falloff);
        for (int i = 0; i < 3; ++i) f(88 + size_t(i) * 4, l.color[i] * (l.exposed ? exposure : 1.0f));
        f(104, l.cutOn); f(108, l.radius); f(112, l.nearEdge); f(116, l.farEdge);
        if (l.spot) memcpy(c + 156, l.dir, 12);
        f(268, l.cosHalfFov); f(276, l.roundness); f(296, l.ortho); f(308, l.bulb);
        memcpy(c + 280, l.super, 16);
        g_spotCone(c);
        g_shadowXform(c);
        g_reach(c);
        float reach; memcpy(&reach, c + 332, 4);
        for (int i = 0; i < 3; ++i) { f(496 + size_t(i) * 4, l.origin[i] - reach); f(508 + size_t(i) * 4, l.origin[i] + reach); }
        c[560] = 1;                              // enabled
    }

    void AddLights(uint8_t* desc)
    {
        const std::vector<fxplayer::Light>& lights = fxplayer::Lights();
        memcpy(&g_mode, desc + kDescMode, 4);
        const size_t count = g_mode == kModeLit ? std::min(lights.size(), kMaxLights) : 0;
        while (g_held.size() > count) { Drop(g_held.back()); g_held.pop_back(); }
        if (!count) return;
        memcpy(&g_exposure, desc + kDescExposure, 4);
        const float exposure = std::isfinite(g_exposure) && g_exposure > 0 ? g_exposure : 1.0f;
        ++g_scenes;
        for (size_t i = 0; i < count; ++i)
        {
            alignas(16) uint8_t config[kConfigSize] = {};
            Fill(config, lights[i], exposure);
            if (i < g_held.size()) g_update(g_held[i].light, config);
            else
            {
                Shared s{};
                g_create(&s, config);
                if (!s.light) return;
                g_held.push_back(s);
            }
            g_add(g_held[i].light);
            ++g_added;
        }
    }

    void Guarded(uint8_t* desc)
    {
        __try
        {
            if (*reinterpret_cast<int*>(desc + kDescType) == kSceneCamera) AddLights(desc);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { g_broken = true; rp::Log("fxlights: exception, effect lights off until the plugin reloads"); }
    }

    int64_t hk_BeginScene(uint8_t* desc)
    {
        const int64_t r = g_origBegin(desc);
        if (g_ready && !g_broken && GetCurrentThreadId() == g_mainThread && previewfix::InFrame()) Guarded(desc);
        return r;
    }
}

bool Install()
{
    if (g_ready) return true;
    g_mainThread = GetCurrentThreadId();
    void* begin = At(kBeginScene);
    g_add = reinterpret_cast<LightFn>(At(kAddLight));
    g_create = reinterpret_cast<CreateFn>(At(kCreate));
    g_update = reinterpret_cast<UpdateFn>(At(kUpdate));
    g_init = reinterpret_cast<ConfigFn>(At(kConfigInit));
    g_spotCone = reinterpret_cast<ConfigFn>(At(kSpotCone));
    g_shadowXform = reinterpret_cast<ConfigFn>(At(kShadowXform));
    g_reach = reinterpret_cast<ConfigFn>(At(kReach));
    const bool found = begin && g_add && g_create && g_update && g_init && g_spotCone && g_shadowXform && g_reach;
    g_ready = found && rp::host->Detour(rp::self, begin, reinterpret_cast<void*>(&hk_BeginScene), reinterpret_cast<void**>(&g_origBegin));
    rp::Log("fxlights: %s", !found ? "APE binary not recognised, effects have no lights" : g_ready ? "detour ok" : "detour FAILED");
    return g_ready;
}

void Shutdown()
{
    g_ready = false;
    if (g_broken) return;
    for (Shared& s : g_held) Drop(s);
    g_held.clear();
}

std::string Status()
{
    char b[256];
    snprintf(b, sizeof b, "fx lights%s: %s, %zu now, %zu held, %llu added in %llu scenes, lighting mode %d, exposure %.4g", g_broken ? " BROKEN (exception)" : "", g_ready ? "on" : "OFF",
             fxplayer::Lights().size(), g_held.size(), (unsigned long long)g_added, (unsigned long long)g_scenes, g_mode, g_exposure);
    return b;
}
}
