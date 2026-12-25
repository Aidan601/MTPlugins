// Record pre-cull, see reccull.h. The two record passes of a camera frame call the dispatcher for every record, and
// each surface is then dropped by its own frustum test after record, brush and mesh memory was read. Here a union
// box per record is kept in a side table and tested first, with Radiant's own test and frustum. Opt-in: Radiant's
// Cubic Clipping, which only clips the wireframe pass, clips these passes too.
#include "modtools_plugin.hpp"
#include "reccull.h"
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstdio>

namespace br::reccull
{
namespace
{
    const uintptr_t kDispatch   = 0x140214E20;  // per record: (ctx, record, mask)
    const uintptr_t kRecordAdd  = 0x140214140;  // BrushCache_Add: the only writer of a record's content
    const uintptr_t kBoxTest    = 0x140F40410;  // (planes, count, mins, maxs): 0 = outside one plane
    const uintptr_t kFrustum    = 0x145B0CE2C;  // camera frustum planes, count at +96
    const uintptr_t kRecordPool = 0x1444877C0;  // records are 208 bytes from *pool + 32
    const uintptr_t kVtSurfScene = 0x1422B3568; // surface callback 0x14025DE30 (pass without a mesh callback)
    const uintptr_t kVtSurfDraw  = 0x1422B3A68; // surface callback 0x1402AEA20
    const size_t kRecordSize = 208, kPoolHeader = 32;
    const size_t off_Rec_Items = 112, off_Rec_ItemsEnd = 120, off_Rec_Model = 136, off_Rec_Meshes = 152, off_Rec_MeshesEnd = 160;
    const size_t kItemSize = 64, off_Item_Mesh = 24, off_Mesh_Center = 80, off_Mesh_Extent = 92;
    const size_t off_Frustum_Count = 96;
    // Radiant's Cubic Clipping, as its own test 0x1402513E0(inst, 1) reads it
    const uintptr_t kCubicOn     = 0x1453A1DC0; // byte: Cubic Clipping ticked
    const uintptr_t kCubicScale  = 0x1453A1DC4; // int: distance = scale * 64 units
    const uintptr_t kCubicCenter = 0x144487C28; // float[3]: the camera position the cube is around
    const size_t off_Rec_Inst = 32, off_Inst_Center = 480, off_Inst_Extent = 492;
    const uint32_t kMaxRecords = 2000000;

    using DispatchFn = void (__fastcall*)(void** ctx, uint8_t* record, int mask);
    using RecordAddFn = __int64 (__fastcall*)(__int64, __int64, __int64, __int64, int, char);
    using BoxTestFn = __int64 (__fastcall*)(const void* planes, unsigned count, const float* mins, const float* maxs);
    DispatchFn g_oDispatch = nullptr;
    RecordAddFn g_oRecordAdd = nullptr;
    BoxTestFn g_boxTest = nullptr;
    const uint8_t* g_frustum = nullptr;
    const uint8_t* const* g_pool = nullptr;

    enum : uint8_t { kNone = 0, kEmpty = 1, kBox = 2 };
    struct Entry { float mins[3], maxs[3]; float imins[3], imaxs[3]; uint32_t epoch; uint8_t state, hasMesh, instOk, pad; uint32_t pad2[2]; };
    Entry* g_table = nullptr;                   // by record index, zero = never filled
    std::atomic<uint32_t> g_epoch{1};           // bumped whenever a record is written

    bool g_enabled = true;                      // [performance] record_cull
    bool g_ready = false;
    bool g_cubicLit = false;                    // [performance] cubic_clip_lit: Cubic Clipping also hides records in the lit passes
    const uint8_t* g_cubicOn = nullptr;
    const int* g_cubicScale = nullptr;
    const float* g_cubicCenter = nullptr;
    std::atomic<uint64_t> g_cubicSkipped{0};
    std::atomic<int> g_mode{0};                 // 0 = cull, 1 = count, 2 = verify (nothing skipped)
    std::atomic<uint64_t> g_calls{0}, g_skipped{0}, g_fills{0}, g_staleBox{0}, g_wrongCull{0}, g_faults{0};

    template <class T> T At(const void* p, size_t off) { return *reinterpret_cast<const T*>(static_cast<const uint8_t*>(p) + off); }

    // Union of the surface boxes with the float steps of Radiant's own test (center - extent, center + extent).
    bool ReadRecord(const uint8_t* record, Entry& e)
    {
        __try
        {
            // the instance box, center - extent and center + extent as the cubic test forms them
            const uint8_t* const inst = At<const uint8_t*>(record, off_Rec_Inst);
            e.instOk = 0;
            if (inst)
            {
                const float* const ic = reinterpret_cast<const float*>(inst + off_Inst_Center);
                const float* const ix = reinterpret_cast<const float*>(inst + off_Inst_Extent);
                bool ok = true;
                for (int a = 0; a < 3; ++a) { e.imins[a] = ic[a] - ix[a]; e.imaxs[a] = ic[a] + ix[a]; if (!(e.imins[a] <= e.imaxs[a])) ok = false; }
                e.instOk = ok ? 1 : 0;
            }
            e.hasMesh = (At<uint64_t>(record, off_Rec_Model) || At<uint64_t>(record, off_Rec_Meshes) != At<uint64_t>(record, off_Rec_MeshesEnd)) ? 1 : 0;
            const uint8_t* item = At<const uint8_t*>(record, off_Rec_Items);
            const uint8_t* const end = At<const uint8_t*>(record, off_Rec_ItemsEnd);
            if (item == end) { e.state = kEmpty; return true; }
            float mins[3] = { 3.0e38f, 3.0e38f, 3.0e38f }, maxs[3] = { -3.0e38f, -3.0e38f, -3.0e38f };
            for (; item < end; item += kItemSize)
            {
                const uint8_t* const mesh = At<const uint8_t*>(item, off_Item_Mesh);
                if (!mesh) { e.state = kNone; return true; }
                const float* const c = reinterpret_cast<const float*>(mesh + off_Mesh_Center);
                const float* const x = reinterpret_cast<const float*>(mesh + off_Mesh_Extent);
                for (int a = 0; a < 3; ++a)
                {
                    const float lo = c[a] - x[a], hi = c[a] + x[a];
                    if (!(lo <= hi)) { e.state = kNone; return true; }      // NaN or a negative extent
                    if (lo < mins[a]) mins[a] = lo;
                    if (hi > maxs[a]) maxs[a] = hi;
                }
            }
            for (int a = 0; a < 3; ++a) { e.mins[a] = mins[a]; e.maxs[a] = maxs[a]; }
            e.state = kBox;
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            g_faults.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
    }

    // Verify: the cached box against the live record, and each surface's own test against the skip decision.
    void Verify(const uint8_t* record, const Entry& cached, unsigned planes)
    {
        Entry live = {};
        if (!ReadRecord(record, live)) return;
        if (live.state != cached.state || live.hasMesh != cached.hasMesh || live.instOk != cached.instOk ||
            (live.instOk && memcmp(live.imins, cached.imins, sizeof(float) * 6) != 0) ||
            (live.state == kBox && memcmp(live.mins, cached.mins, sizeof(float) * 6) != 0))
        {
            g_staleBox.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        if (live.state != kBox || !planes) return;
        __try
        {
            for (const uint8_t* item = At<const uint8_t*>(record, off_Rec_Items); item < At<const uint8_t*>(record, off_Rec_ItemsEnd); item += kItemSize)
            {
                const uint8_t* const mesh = At<const uint8_t*>(item, off_Item_Mesh);
                const float* const c = reinterpret_cast<const float*>(mesh + off_Mesh_Center);
                const float* const x = reinterpret_cast<const float*>(mesh + off_Mesh_Extent);
                const float mins[3] = { c[0] - x[0], c[1] - x[1], c[2] - x[2] }, maxs[3] = { c[0] + x[0], c[1] + x[1], c[2] + x[2] };
                if (g_boxTest(g_frustum, planes, mins, maxs) == 1) { g_wrongCull.fetch_add(1, std::memory_order_relaxed); return; }
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { g_faults.fetch_add(1, std::memory_order_relaxed); }
    }

    void __fastcall hk_Dispatch(void** ctx, uint8_t* record, int mask)
    {
        if (!g_enabled || !g_ready) { g_oDispatch(ctx, record, mask); return; }
        // Only the two passes whose surface callback starts with the frustum test.
        const void* const surf = At<const void*>(ctx[6], 24);
        const uintptr_t vt = surf ? At<uintptr_t>(surf, 0) : 0;
        const size_t index = size_t(record - (*g_pool + kPoolHeader)) / kRecordSize;
        if ((vt != kVtSurfScene && vt != kVtSurfDraw) || index >= kMaxRecords) { g_oDispatch(ctx, record, mask); return; }
        Entry& e = g_table[index];
        const uint32_t epoch = g_epoch.load(std::memory_order_relaxed);
        if (e.epoch != epoch)
        {
            Entry fresh = {};
            if (!ReadRecord(record, fresh)) { g_oDispatch(ctx, record, mask); return; }
            fresh.epoch = epoch;
            e = fresh;
            if (g_mode.load(std::memory_order_relaxed)) g_fills.fetch_add(1, std::memory_order_relaxed);
        }
        // Opt-in: Radiant's Cubic Clipping with its own box, cube and comparisons, in these passes too.
        if (g_cubicLit && *g_cubicOn && e.instOk)
        {
            const float d = float(*g_cubicScale << 6);
            const float* const c = g_cubicCenter;
            if (e.imins[0] > c[0] + d || e.imaxs[0] < c[0] - d || e.imins[1] > c[1] + d || e.imaxs[1] < c[1] - d ||
                e.imins[2] > c[2] + d || e.imaxs[2] < c[2] - d)
            {
                if (g_mode.load(std::memory_order_relaxed)) { g_calls.fetch_add(1, std::memory_order_relaxed); g_cubicSkipped.fetch_add(1, std::memory_order_relaxed); }
                return;
            }
        }
        const bool meshCallback = At<const void*>(ctx[5], 24) != nullptr;
        bool skip = false;
        unsigned planes = 0;
        if (!(meshCallback && e.hasMesh))
        {
            if (e.state == kEmpty) skip = true;
            else if (e.state == kBox)
            {
                planes = At<uint32_t>(g_frustum, off_Frustum_Count);
                skip = g_boxTest(g_frustum, planes, e.mins, e.maxs) != 1;
            }
        }
        const int mode = g_mode.load(std::memory_order_relaxed);
        if (mode)
        {
            g_calls.fetch_add(1, std::memory_order_relaxed);
            if (skip) g_skipped.fetch_add(1, std::memory_order_relaxed);
            if (mode == 2) { if (skip || g_cubicLit) Verify(record, e, skip ? planes : 0); skip = false; }
        }
        if (!skip) g_oDispatch(ctx, record, mask);
    }

    __int64 __fastcall hk_RecordAdd(__int64 a1, __int64 a2, __int64 a3, __int64 a4, int a5, char a6)
    {
        g_epoch.fetch_add(1, std::memory_order_relaxed);
        const __int64 r = g_oRecordAdd(a1, a2, a3, a4, a5, a6);
        g_epoch.fetch_add(1, std::memory_order_relaxed);
        return r;
    }
}

void Setup()
{
    g_enabled = rp::ConfigGetBool("performance", "record_cull", true);
    void* const dispatch = rp::host->RadiantAddress(rp::self, kDispatch);
    void* const add = rp::host->RadiantAddress(rp::self, kRecordAdd);
    g_boxTest = reinterpret_cast<BoxTestFn>(rp::host->RadiantAddress(rp::self, kBoxTest));
    g_frustum = static_cast<const uint8_t*>(rp::host->RadiantAddress(rp::self, kFrustum));
    g_pool = static_cast<const uint8_t* const*>(rp::host->RadiantAddress(rp::self, kRecordPool));
    g_cubicOn = static_cast<const uint8_t*>(rp::host->RadiantAddress(rp::self, kCubicOn));
    g_cubicScale = static_cast<const int*>(rp::host->RadiantAddress(rp::self, kCubicScale));
    g_cubicCenter = static_cast<const float*>(rp::host->RadiantAddress(rp::self, kCubicCenter));
    g_cubicLit = rp::ConfigGetBool("performance", "cubic_clip_lit", false) && g_cubicOn && g_cubicScale && g_cubicCenter;
    bool hooked = false;
    if (dispatch && add && g_boxTest && g_frustum && g_pool)
    {
        if (!g_table) g_table = static_cast<Entry*>(VirtualAlloc(nullptr, size_t(kMaxRecords) * sizeof(Entry), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        // The writer hook first: the cull must never run without its invalidation.
        if (g_table && rp::host->Detour(rp::self, add, reinterpret_cast<void*>(&hk_RecordAdd), reinterpret_cast<void**>(&g_oRecordAdd)) != 0)
            hooked = rp::host->Detour(rp::self, dispatch, reinterpret_cast<void*>(&hk_Dispatch), reinterpret_cast<void**>(&g_oDispatch)) != 0;
    }
    g_ready = hooked;
    rp::Log("reccull: record cull enabled=%d hook=%d", g_enabled ? 1 : 0, hooked ? 1 : 0);
}

void Shutdown()
{
    g_ready = false;
    if (g_table) { VirtualFree(g_table, 0, MEM_RELEASE); g_table = nullptr; }
}

bool Command(const std::string& c, std::string& reply)
{
    if (c.rfind("reccull", 0) != 0 || (c.size() > 7 && c[7] != ' ')) return false;
    const std::string arg = c.size() > 8 ? c.substr(8) : "status";
    if (arg == "0" || arg == "1")
    {
        g_enabled = arg == "1";
        rp::ConfigSet("performance", "record_cull", arg);
    }
    else if (arg == "cubic 0" || arg == "cubic 1")
    {
        g_cubicLit = arg == "cubic 1" && g_cubicOn && g_cubicScale && g_cubicCenter;
        rp::ConfigSet("performance", "cubic_clip_lit", g_cubicLit ? "1" : "0");
    }
    else if (arg == "count" || arg == "verify" || arg == "run")
    {
        g_calls = 0; g_skipped = 0; g_fills = 0; g_staleBox = 0; g_wrongCull = 0; g_cubicSkipped = 0;
        g_mode = arg == "count" ? 1 : arg == "verify" ? 2 : 0;
    }
    else if (arg != "status")
    {
        reply = "reccull [status|0|1|cubic 0|cubic 1|count|verify|run]";
        return true;
    }
    char b[520];
    const uint64_t calls = g_calls.load(), skipped = g_skipped.load();
    snprintf(b, sizeof b, "reccull: enabled=%d ready=%d mode=%s epoch=%u; counted %llu dispatches, %llu skipped (%.1f%%), %llu boxes read; verify stale=%llu wrong=%llu faults=%llu | cubic_clip_lit=%d (Radiant's Cubic Clipping %s, %d units), %llu skipped by it",
             g_enabled ? 1 : 0, g_ready ? 1 : 0, g_mode.load() == 0 ? "run" : g_mode.load() == 1 ? "count" : "verify", g_epoch.load(),
             (unsigned long long)calls, (unsigned long long)skipped, calls ? 100.0 * double(skipped) / double(calls) : 0.0,
             (unsigned long long)g_fills.load(), (unsigned long long)g_staleBox.load(), (unsigned long long)g_wrongCull.load(), (unsigned long long)g_faults.load(),
             g_cubicLit ? 1 : 0, g_cubicOn && *g_cubicOn ? "on" : "off", g_cubicScale ? *g_cubicScale << 6 : 0, (unsigned long long)g_cubicSkipped.load());
    reply = b;
    return true;
}
}
