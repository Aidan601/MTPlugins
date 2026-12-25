// Load material pin, see matpin.h. The material registry keeps weak references, so an entry dies when its last user
// lets go and the next lookup of that name builds it again. During a load each returned entry gets one more
// reference, released when the load ends.
#include "modtools_plugin.hpp"
#include "matpin.h"
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <unordered_map>

namespace br::matpin
{
namespace
{
    const uintptr_t kLookup = 0x1409C0A00;      // registry lookup (registry*, shared_ptr* out, const char* name, char reload)
    const uintptr_t kCreate = 0x1409C0DF0;      // new entry for a name the registry does not hold alive
    const size_t off_Ctrl_Uses = 8, off_Ctrl_Weaks = 12;   // shared_ptr control block: vtable (destroy, delete this), counts

    using LookupFn = void** (__fastcall*)(void* registry, void** out, const char* name, char reload);
    using CreateFn = void** (__fastcall*)(void* registry, void** out, void* key, void* asset, void* assetPtr);
    LookupFn g_oLookup = nullptr;
    CreateFn g_oCreate = nullptr;

    bool g_enabled = true;                      // [performance] load_material_pin
    bool g_hook = false;
    DWORD g_loadThread = 0;                     // the thread inside a map load, 0 = none
    std::unordered_map<void*, void*> g_pins;    // entry -> control block, load thread only
    std::atomic<uint64_t> g_lookups{0}, g_created{0};
    uint64_t g_loads = 0, g_lastPins = 0, g_lastLookups = 0, g_lastCreated = 0;
    uint64_t g_loadLookups = 0, g_loadCreated = 0;

    volatile long* Count(void* ctrl, size_t off) { return reinterpret_cast<volatile long*>(static_cast<uint8_t*>(ctrl) + off); }

    void Release(void* ctrl)
    {
        using Fn = void (__fastcall*)(void*);
        Fn* const vt = *static_cast<Fn**>(ctrl);
        if (InterlockedDecrement(Count(ctrl, off_Ctrl_Uses)) != 0) return;
        vt[0](ctrl);
        if (InterlockedDecrement(Count(ctrl, off_Ctrl_Weaks)) == 0) vt[1](ctrl);
    }

    void ReleaseAll()
    {
        std::unordered_map<void*, void*> pins;
        pins.swap(g_pins);
        for (auto& p : pins) Release(p.second);
    }

    void** __fastcall hk_Lookup(void* registry, void** out, const char* name, char reload)
    {
        void** const r = g_oLookup(registry, out, name, reload);
        g_lookups.fetch_add(1, std::memory_order_relaxed);
        if (g_enabled && g_loadThread && GetCurrentThreadId() == g_loadThread && out && out[0] && out[1] &&
            g_pins.emplace(out[0], out[1]).second)
            InterlockedIncrement(Count(out[1], off_Ctrl_Uses));
        return r;
    }

    void** __fastcall hk_Create(void* registry, void** out, void* key, void* asset, void* assetPtr)
    {
        g_created.fetch_add(1, std::memory_order_relaxed);
        return g_oCreate(registry, out, key, asset, assetPtr);
    }
}

void Setup()
{
    g_enabled = rp::ConfigGetBool("performance", "load_material_pin", true);
    void* const lookup = rp::host->RadiantAddress(rp::self, kLookup);
    void* const create = rp::host->RadiantAddress(rp::self, kCreate);
    g_hook = lookup && rp::host->Detour(rp::self, lookup, reinterpret_cast<void*>(&hk_Lookup), reinterpret_cast<void**>(&g_oLookup));
    if (g_hook && create) rp::host->Detour(rp::self, create, reinterpret_cast<void*>(&hk_Create), reinterpret_cast<void**>(&g_oCreate));
    rp::Log("matpin: load material pin enabled=%d hook=%d", g_enabled ? 1 : 0, g_hook ? 1 : 0);
}

void LoadBegin()
{
    if (!g_hook) return;
    ReleaseAll();
    g_loadLookups = g_lookups.load();
    g_loadCreated = g_created.load();
    g_loadThread = GetCurrentThreadId();
}

void LoadEnd()
{
    if (!g_loadThread) return;
    g_loadThread = 0;
    ++g_loads;
    g_lastPins = g_pins.size();
    g_lastLookups = g_lookups.load() - g_loadLookups;
    g_lastCreated = g_created.load() - g_loadCreated;
    ReleaseAll();
}

void Shutdown()
{
    g_loadThread = 0;
    ReleaseAll();
}

bool Command(const std::string& c, std::string& reply)
{
    if (c.rfind("matpin", 0) != 0 || (c.size() > 6 && c[6] != ' ')) return false;
    const std::string arg = c.size() > 7 ? c.substr(7) : "status";
    if (arg == "0" || arg == "1")
    {
        g_enabled = arg == "1";
        rp::ConfigSet("performance", "load_material_pin", arg);
    }
    else if (arg != "status")
    {
        reply = "matpin [status|0|1]";
        return true;
    }
    char b[320];
    snprintf(b, sizeof b, "matpin: enabled=%d hook=%d; loads %llu, last load: %llu lookups, %llu entries built, %llu held; all: %llu lookups, %llu built",
             g_enabled ? 1 : 0, g_hook ? 1 : 0, (unsigned long long)g_loads, (unsigned long long)g_lastLookups,
             (unsigned long long)g_lastCreated, (unsigned long long)g_lastPins, (unsigned long long)g_lookups.load(),
             (unsigned long long)g_created.load());
    reply = b;
    return true;
}
}
