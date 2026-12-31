// Compute sprite atlas, see smokeatlas.h. Radiant packs the images of all smoke materials into shared textures, stores
// each sprite's place in them when it is added and repacks after the pass, so a repack moves images under stored places.
// Here the repack waits for a pass without stored sprites, and the materials in view are put back after a clear.
#include "modtools_plugin.hpp"
#include "smokeatlas.h"
#include "fxpreview.h"
#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <unordered_map>

namespace br::smokeatlas
{
namespace
{
    const uintptr_t kManager   = 0x145413950;   // the compute sprite manager, null before the renderer is up
    const uintptr_t kFxDraw    = 0x1405B2DA0;   // (pass): one fx pass of Cam_Draw
    const uintptr_t kAdd       = 0x140EC0EB0;   // (mgr, material handle, ...): one sprite, its image place read from the table
    const uintptr_t kRepack    = 0x140EBFD30;   // (mgr): packs the images again when the table is marked dirty
    const uintptr_t kClear     = 0x140EC2040;   // (mgr): empties the table and drops the textures, after any material load
    const uintptr_t kFindEntry = 0x140ED2110;   // (table, handle, out entry**) -> true when the entry is new
    const size_t off_Dirty = 256, off_Buffers = 264, off_WriteIndex = 401768, off_Table = 401776;
    const size_t kBufferSize = 401504, off_Buf_Sprites = 401488;
    const size_t kTableSize = 512 * 36, kEntrySize = 32, off_Entry_Size = 12, off_Entry_MaskSize = 24;
    const uint16_t kNoSize = 0x0A0A;
    const int kMaxWaits = 12;                   // passes a repack may wait: two frames
    const ULONGLONG kKeepMs = 30000;
    const size_t kMaxKept = 128;

    using FxDrawFn = __int64 (__fastcall*)(int pass);
    using AddFn = char (__fastcall*)(char* mgr, uint64_t handle, void* a3, void* a4, void* a5);
    using ManagerFn = __int64 (__fastcall*)(char* mgr);
    using FindEntryFn = char (__fastcall*)(char* table, uint64_t handle, char** entry);
    FxDrawFn g_oFxDraw = nullptr;
    AddFn g_oAdd = nullptr;
    ManagerFn g_oRepack = nullptr, g_oClear = nullptr;
    FindEntryFn g_findEntry = nullptr;
    char** g_manager = nullptr;

    bool g_enabled = true, g_ready = false, g_cleared = false;
    int g_waits = 0;
    std::unordered_map<uint32_t, ULONGLONG> g_inView;   // material handle -> the last user frame that drew it
    uint32_t g_lastHandle = 0;
    uint32_t g_leaveOut = 0;                            // "smokeatlas without <handle>": this one enters during the pass
    ULONGLONG g_now = 0, g_lastUser = 0;
    unsigned g_clears = 0, g_restores = 0, g_kept = 0, g_waited = 0, g_under = 0, g_moved = 0;

    uint32_t Sprites(const char* mgr)
    {
        const uint32_t index = *reinterpret_cast<const uint32_t*>(mgr + off_WriteIndex);
        return *reinterpret_cast<const uint32_t*>(mgr + off_Buffers + index * kBufferSize + off_Buf_Sprites);
    }

    bool NewEntry(char* mgr, uint32_t handle)
    {
        char* entry = nullptr;
        if (!g_findEntry(mgr + off_Table, handle, &entry) || !entry) return false;
        memset(entry, 0, kEntrySize);
        memcpy(entry + off_Entry_Size, &kNoSize, sizeof kNoSize);
        memcpy(entry + off_Entry_MaskSize, &kNoSize, sizeof kNoSize);
        mgr[off_Dirty] = 1;
        return true;
    }

    void PutBack(char* mgr)
    {
        g_cleared = false;
        size_t kept = 0;
        for (auto it = g_inView.begin(); it != g_inView.end();)
        {
            if (it->second + kKeepMs < g_lastUser) { it = g_inView.erase(it); continue; }
            if (kept < kMaxKept && it->first != g_leaveOut && NewEntry(mgr, it->first)) ++kept;
            ++it;
        }
        g_kept += unsigned(kept);
        if (kept) ++g_restores;
    }

    __int64 __fastcall hk_FxDraw(int pass)
    {
        char* const mgr = *g_manager;
        g_now = GetTickCount64();
        g_lastHandle = 0;
        if (!fxpreview::HiddenFrame()) g_lastUser = g_now;
        if ((g_enabled || g_leaveOut) && mgr && Sprites(mgr) == 0)
        {
            if (g_cleared) PutBack(mgr);
            g_leaveOut = 0;
            if (mgr[off_Dirty]) { g_waits = 0; g_oRepack(mgr); }
        }
        return g_oFxDraw(pass);
    }

    char __fastcall hk_Add(char* mgr, uint64_t handle, void* a3, void* a4, void* a5)
    {
        const uint32_t h = uint32_t(handle);
        if (h != g_lastHandle && !fxpreview::HiddenFrame()) { g_lastHandle = h; g_inView[h] = g_now; }
        return g_oAdd(mgr, handle, a3, a4, a5);
    }

    __int64 __fastcall hk_Repack(char* mgr)
    {
        if (mgr[off_Dirty] && Sprites(mgr) > 0)
        {
            if (g_enabled && ++g_waits <= kMaxWaits) { ++g_waited; return 0; }
            ++g_under;
            static char before[kTableSize];
            const char* const table = mgr + off_Table;
            memcpy(before, table, kTableSize);
            const __int64 r = g_oRepack(mgr);
            for (size_t at = 0; at < kTableSize; at += kEntrySize + 4)      // a handle, then its entry
            {
                const char *was = before + at, *is = table + at;
                if (memcmp(was, is, 4) == 0 && was[4] == 1 && memcmp(was + 12, is + 12, kEntrySize - 8) != 0) ++g_moved;
            }
            g_waits = 0;
            return r;
        }
        g_waits = 0;
        return g_oRepack(mgr);
    }

    __int64 __fastcall hk_Clear(char* mgr)
    {
        ++g_clears;
        g_cleared = true;
        return g_oClear(mgr);
    }

    template <class F> bool Hook(uintptr_t at, F detour, F& original)
    {
        void* const target = rp::host->RadiantAddress(rp::self, at);
        return target && rp::host->Detour(rp::self, target, reinterpret_cast<void*>(detour), reinterpret_cast<void**>(&original)) != 0;
    }
}

void Setup()
{
    g_enabled = rp::ConfigGetBool("fx", "smoke_atlas", true);
    g_manager = static_cast<char**>(rp::host->RadiantAddress(rp::self, kManager));
    g_findEntry = reinterpret_cast<FindEntryFn>(rp::host->RadiantAddress(rp::self, kFindEntry));
    // The frame hook last: without it nothing may wait.
    if (g_manager && g_findEntry && rp::host->Detour)
        g_ready = Hook(kClear, &hk_Clear, g_oClear) && Hook(kAdd, &hk_Add, g_oAdd) && Hook(kRepack, &hk_Repack, g_oRepack) && Hook(kFxDraw, &hk_FxDraw, g_oFxDraw);
    if (!g_ready) g_enabled = false;
    rp::Log("smokeatlas: enabled=%d hook=%d", g_enabled ? 1 : 0, g_ready ? 1 : 0);
}

bool Command(const std::string& c, std::string& reply)
{
    if (c.rfind("smokeatlas", 0) != 0 || (c.size() > 10 && c[10] != ' ')) return false;
    const std::string arg = c.size() > 11 ? c.substr(11) : "status";
    if (arg == "0" || arg == "1")
    {
        g_enabled = arg == "1" && g_ready;
        rp::ConfigSet("fx", "smoke_atlas", arg);
    }
    else if (arg == "clear") { if (g_ready && *g_manager) hk_Clear(*g_manager); }
    else if (arg.rfind("without ", 0) == 0) { g_leaveOut = uint32_t(strtoul(arg.c_str() + 8, nullptr, 10)); if (g_ready && *g_manager) hk_Clear(*g_manager); }
    else if (arg == "seen")
    {
        reply = "smokeatlas seen (handle:ms ago)";
        for (const auto& m : g_inView) reply += " " + std::to_string(m.first) + ":" + std::to_string(g_lastUser - m.second);
        return true;
    }
    else if (arg != "status") { reply = "smokeatlas [status|0|1|clear|seen|without <handle>]"; return true; }
    char b[320];
    snprintf(b, sizeof b, "smokeatlas: enabled=%d ready=%d; %u clears, %u put back with %u materials, %zu in view; repacks held %u passes, %u ran under stored sprites and moved %u images",
             g_enabled ? 1 : 0, g_ready ? 1 : 0, g_clears, g_restores, g_kept, g_inView.size(), g_waited, g_under, g_moved);
    reply = b;
    return true;
}
}
