// Worldspawn search cache, see bake_worldspawn.h.
#include "bake_worldspawn.h"
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <string>

namespace br::bakeworld
{
namespace
{
const uintptr_t kFindWorld  = 0x140555A70;   // Entity**(Entity** out): walks the whole entity list, the last worldspawn wins
const uintptr_t kProbeStage = 0x1402FC020;   // int(CCamWnd*): sorts the objects around every probe, called once by BakeStart

using FindWorldFn  = void**(__fastcall*)(void**);
using ProbeStageFn = int(__fastcall*)(void*);
FindWorldFn  o_FindWorld = nullptr;
ProbeStageFn o_ProbeStage = nullptr;
br::bakeguide::Env g_env{};
int g_mode = 1;                      // 0 off, 1 on, 2 on + run Radiant's own search every time and compare

// Per thread: only the one inside the probe stage is served from the cache.
struct Stage { bool active = false; void* world = nullptr; uint64_t searches = 0, wrong = 0; };
thread_local Stage t_stage;
std::atomic<uint64_t> g_searches{0}, g_wrong{0};
std::atomic<unsigned> g_stages{0}, g_lastMs{0};

void Log(const std::string& line) { if (g_env.log) g_env.log(line.c_str()); }

void** __fastcall hk_FindWorld(void** out)
{
    Stage& s = t_stage;
    if (!s.active) return o_FindWorld(out);
    ++s.searches;
    if (s.world && g_mode == 1) { *out = s.world; return out; }
    void** r = o_FindWorld(out);
    if (s.world && *out != s.world) ++s.wrong;
    s.world = *out;
    return r;
}

struct StageScope
{
    StageScope() { t_stage = Stage{}; t_stage.active = true; }
    ~StageScope() { g_searches += t_stage.searches; g_wrong += t_stage.wrong; t_stage = Stage{}; }
};

int __fastcall hk_ProbeStage(void* cam)
{
    const uint64_t start = GetTickCount64();
    int r;
    { StageScope scope; r = o_ProbeStage(cam); }
    g_lastMs = unsigned(GetTickCount64() - start);
    ++g_stages;
    Log("bake: " + Status());
    return r;
}
}

std::string Status()
{
    char buf[256];
    snprintf(buf, sizeof buf, "worldspawn cache %s: %llu searches in %u stages, last stage %u ms, %llu wrong",
             g_mode == 0 ? "off" : g_mode == 2 ? "verify" : "on", (unsigned long long)g_searches.load(), g_stages.load(), g_lastMs.load(),
             (unsigned long long)g_wrong.load());
    return buf;
}

void Setup(const br::bakeguide::Env& env)
{
    g_env = env;
    const std::string v = env.get ? env.get("world_cache", "1") : std::string("1");
    g_mode = v == "0" ? 0 : v == "verify" ? 2 : 1;
    if (g_mode)
    {
        void* find = env.address(kFindWorld);
        void* stage = env.address(kProbeStage);
        // The search hook alone changes nothing, so a failure of the second one is harmless.
        if (!find || !stage || !env.detour(find, reinterpret_cast<void*>(&hk_FindWorld), reinterpret_cast<void**>(&o_FindWorld)) ||
            !env.detour(stage, reinterpret_cast<void*>(&hk_ProbeStage), reinterpret_cast<void**>(&o_ProbeStage)))
        { g_mode = 0; Log("bake: worldspawn cache unavailable (addresses or detours)"); }
    }
    Log("bake: " + Status());
}
}
