// Hosts Radiant+'s load modules without the plugin host: a host table with the few calls they make (see light_load.h).
#define MODTOOLS_PLUGIN_IMPL
#include "modtools_plugin.hpp"
#include "light_load.h"
#include <windows.h>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "assettouch.h"
#include "facearray.h"
#include "filesearch.h"
#include "filtercache.h"
#include "lightbounds.h"
#include "lightpairs.h"
#include "matpin.h"
#include "meshload.h"

namespace lightload
{
namespace
{
    const unsigned long long kMapLoadFile = 0x140CD1760;       // int64 Map_LoadFile(char* path)
    const unsigned long long kBrushCacheUpdate = 0x1402124B0;  // int64 BrushCache_Update()
    const unsigned long long kAssetOpen = 0x140FA0300;         // char(std::string* key, void* blob, char)
    const unsigned long long kTouchBranch = 0x140FA052E;       // JZ over the write reopen + SetFileTime
    const unsigned long long kCacheRoot = 0x14338F558;         // std::string, local asset cache folder
    const unsigned long long kToolboxSettings = 0x14081C750;   // void(toolbox*), restores recent, favorite and search settings

    void (__fastcall* g_oToolboxSettings)(int64_t) = nullptr;

    void* (*g_address)(unsigned long long) = nullptr;
    bool (*g_detour)(void*, void*, void**) = nullptr;
    void (*g_batch)(bool) = nullptr;
    void (*g_log)(const char*) = nullptr;
    std::string (*g_get)(const char*, const char*) = nullptr;
    bool g_on = false, g_verify = false, g_touch = false;
    double g_loadSeconds = 0;

    using MapLoadFn = int64_t(__fastcall*)(char*);
    using BrushCacheFn = int64_t(__fastcall*)();
    using AssetOpenFn = char(__fastcall*)(int64_t, int64_t, char);
    MapLoadFn g_oMapLoad = nullptr;
    BrushCacheFn g_oBrushCache = nullptr;
    AssetOpenFn g_oAssetOpen = nullptr;

    // ---- host table ----
    void HostLog(ModToolsPlugin*, const char* fmt, ...)
    {
        char line[2048];
        va_list ap; va_start(ap, fmt); vsnprintf(line, sizeof line, fmt, ap); va_end(ap);
        g_log(line);
    }
    size_t HostConfigGet(ModToolsPlugin*, const char* section, const char* key, const char* def, char* out, size_t cap)
    {
        std::string v = def ? def : "";
        if (g_verify && (!strcmp(key, "filter_cache") || !strcmp(key, "file_search_cache"))) v = "verify";
        if (g_verify && !strcmp(section, "debug")) v = "1";
        v = g_get(key, v.c_str());   // a [light] key of the same name wins (tests)
        if (out && cap)
        {
            const size_t n = v.size() < cap - 1 ? v.size() : cap - 1;
            memcpy(out, v.data(), n);
            out[n] = 0;
        }
        return v.size();
    }
    int HostConfigGetInt(ModToolsPlugin*, const char* section, const char* key, int def)
    {
        char buf[64];
        HostConfigGet(nullptr, section, key, def ? "1" : "0", buf, sizeof buf);
        return atoi(buf);
    }
    void HostConfigSet(ModToolsPlugin*, const char*, const char*, const char*) {}
    void* HostAddress(ModToolsPlugin*, uintptr_t ida) { return g_address(ida); }
    int HostDetour(ModToolsPlugin*, void* target, void* detour, void** original) { return g_detour(target, detour, original) ? 1 : 0; }

    // ---- hooks ----
    std::string RadiantString(int64_t object)   // MSVC 2012 std::string
    {
        const uint8_t* p = reinterpret_cast<const uint8_t*>(object);
        if (!p) return {};
        const uint64_t size = *reinterpret_cast<const uint64_t*>(p + 16), cap = *reinterpret_cast<const uint64_t*>(p + 24);
        if (size > (1u << 20)) return {};
        const char* text = cap >= 16 ? *reinterpret_cast<const char* const*>(p) : reinterpret_cast<const char*>(p);
        return text ? std::string(text, size_t(size)) : std::string();
    }

    int64_t Timed(char* path)
    {
        LARGE_INTEGER t0, t1, f;
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&t0);
        const int64_t r = g_oMapLoad(path);
        QueryPerformanceCounter(&t1);
        g_loadSeconds += double(t1.QuadPart - t0.QuadPart) / double(f.QuadPart);
        g_log("load: Map_LoadFile done");
        return r;
    }

    int64_t __fastcall hk_MapLoad(char* path)
    {
        static bool first = true;
        if (first) { first = false; g_log("load: Map_LoadFile starts"); }
        if (!g_on) return Timed(path);
        br::filesearch::LoadBegin();
        br::matpin::LoadBegin();
        br::filtercache::PassBegin();
        const int64_t r = Timed(path);
        br::filtercache::PassEnd();
        br::matpin::LoadEnd();
        return r;
    }

    int64_t __fastcall hk_BrushCache()
    {
        br::filtercache::PassBegin();
        const int64_t r = g_oBrushCache();
        br::filtercache::PassEnd();
        return r;
    }

    char __fastcall hk_AssetOpen(int64_t key, int64_t blob, char flag)
    {
        const std::string name = RadiantString(key);
        const char r = g_oAssetOpen(key, blob, flag);
        if (r && !name.empty())
        {
            // Radiant formats "%s/%s.lz4" into 256 bytes, so long names are cut on disk too
            std::string path = RadiantString(static_cast<int64_t>(reinterpret_cast<intptr_t>(g_address(kCacheRoot)))) + "/" + name + ".lz4";
            if (path.size() > 255) path.resize(255);
            br::assettouch::Queue(path);
        }
        return r;
    }

    // The Effects Browser's recent and favorite rows: one walk of the whole effect tree per saved name.
    // Skipped whole, never answered "not found": Radiant deletes a name it cannot find from the user's settings.
    void __fastcall hk_ToolboxSettings(int64_t) {}

    bool SkipTouch()
    {
        uint8_t* const branch = static_cast<uint8_t*>(g_address(kTouchBranch));
        if (*branch != 0x74 || !g_detour(g_address(kAssetOpen), reinterpret_cast<void*>(&hk_AssetOpen), reinterpret_cast<void**>(&g_oAssetOpen))) return false;
        DWORD old = 0;
        if (!VirtualProtect(branch, 1, PAGE_EXECUTE_READWRITE, &old)) return false;
        *branch = 0xEB;
        VirtualProtect(branch, 1, old, &old);
        FlushInstructionCache(GetCurrentProcess(), branch, 1);
        return true;
    }

    template <typename Fn> void LogStatus(const char* command, Fn fn)
    {
        std::string reply;
        if (fn(command, reply)) g_log(reply.c_str());
    }
}

void Start(const std::string& mode, void* (*address)(unsigned long long), bool (*detour)(void*, void*, void**),
           void (*batch)(bool), void (*log)(const char*), std::string (*get)(const char*, const char*))
{
    g_address = address; g_detour = detour; g_batch = batch; g_log = log; g_get = get;
    g_on = mode != "0";
    g_verify = mode == "verify";
    // the load time is measured either way
    static ModToolsHostApi api = {};
    api.size = sizeof api;
    api.apiVersion = MODTOOLS_PLUGIN_API_VERSION;
    api.Log = &HostLog;
    api.ConfigGet = &HostConfigGet;
    api.ConfigGetInt = &HostConfigGetInt;
    api.ConfigSet = &HostConfigSet;
    api.RadiantAddress = &HostAddress;
    api.Detour = &HostDetour;
    rp::host = &api;
    if (!g_on) return;
    br::filesearch::Setup();
    br::meshload::Setup();
    br::lightbounds::Setup();
    br::facearray::Setup();
    br::matpin::Setup();
    br::filtercache::Setup();
    g_detour(g_address(kBrushCacheUpdate), reinterpret_cast<void*>(&hk_BrushCache), reinterpret_cast<void**>(&g_oBrushCache));
    g_touch = SkipTouch();
    // only when the process ends without Radiant's teardown, so the unfilled widgets are never saved
    if (!g_verify && g_get("fast_exit", "1") == "1")
        g_detour(g_address(kToolboxSettings), reinterpret_cast<void*>(&hk_ToolboxSettings), reinterpret_cast<void**>(&g_oToolboxSettings));
}

void BeforeMaps()
{
    g_batch(true);
    if (!g_detour(g_address(kMapLoadFile), reinterpret_cast<void*>(&hk_MapLoad), reinterpret_cast<void**>(&g_oMapLoad))) g_log("load: Map_LoadFile hook failed");
    // checks a constant that Radiant's static initialisers fill, after our injection
    if (g_on) br::lightpairs::Setup();
    g_batch(false);
}

void BakeBegins()
{
    char line[96];
    snprintf(line, sizeof line, "load: Map_LoadFile %.2f s, load_fast %s", g_loadSeconds, !g_on ? "off" : g_verify ? "verify" : "on");
    g_log(line);
    if (!g_on) return;
    br::filesearch::LoadEnd();
    if (g_touch) br::assettouch::Flush();
    LogStatus("filtercache status", br::filtercache::Command);
    LogStatus("filesearch status", br::filesearch::Command);
    LogStatus("matpin status", br::matpin::Command);
    LogStatus("facearray status", br::facearray::Command);
    LogStatus("meshload status", br::meshload::Command);
    LogStatus("lightbounds status", br::lightbounds::Command);
    LogStatus("lightpairs status", br::lightpairs::Command);
}

void StopAfterLoad()
{
    if (g_get("load_only", "0") != "1") return;
    Finish();
    g_log("load: load_only, stopped before the bake");
    TerminateProcess(GetCurrentProcess(), 0);
}

void Finish()
{
    if (!g_on || !g_touch) return;
    g_touch = false;
    br::assettouch::Flush();
    br::assettouch::Shutdown();
    g_log(br::assettouch::Status().c_str());
}
}
