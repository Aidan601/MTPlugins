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
#include <algorithm>
#include <vector>
#include <emmintrin.h>

namespace br::reccull
{
namespace
{
    const uintptr_t kDispatch   = 0x140214E20;  // per record: (ctx, record, mask)
    const uintptr_t kRunner     = 0x140215170;  // one walk over the records: (parallel, category or mask, ctx)
    const uintptr_t kListReady  = 0x14022A280;  // (pool): rebuilds the list of all records when it is out of date
    const uintptr_t kVectors    = 0x144487830;  // six category vectors, 24 bytes each: begin, end, capacity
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
    using RecordAddFn = __int64 (__fastcall*)(__int64, __int64, float, __int64, int, char);
    using BoxTestFn = __int64 (__fastcall*)(const void* planes, unsigned count, const float* mins, const float* maxs);
    DispatchFn g_oDispatch = nullptr;
    RecordAddFn g_oRecordAdd = nullptr;
    BoxTestFn g_boxTest = nullptr;
    const uint8_t* g_frustum = nullptr;
    const uint8_t* const* g_pool = nullptr;

    enum : uint8_t { kNone = 0, kEmpty = 1, kBox = 2 };
    struct Entry { float mins[3], maxs[3]; float imins[3], imaxs[3]; uint32_t epoch; uint8_t state, hasMesh, instOk, pad; uint32_t pad2[2]; };
    Entry* g_table = nullptr;                   // by record index, zero = never filled
    std::atomic<uint32_t> g_epoch{1};           // raised to drop every box

    // The same boxes apart, for the scan of a whole walk
    enum : uint8_t { kKnown = 1, kSpecial = 2, kAlways = 4, kNothing = 8 };
    float* g_lo[3] = {};
    float* g_hi[3] = {};
    uint8_t* g_kind = nullptr;                  // by record index, zero = not read yet
    std::atomic<uint64_t> g_healed{0};          // boxes that had changed without a write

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

    // The entity classes a walk without a list draws whatever their mask says.
    bool Special(const uint8_t* record)
    {
        __try
        {
            const uint8_t* const inst = At<const uint8_t*>(record, off_Rec_Inst);
            const uint8_t* const* const owner = inst ? At<const uint8_t* const*>(inst, 16) : nullptr;
            const uint8_t* const cls = owner && *owner ? At<const uint8_t*>(*owner, 240) : nullptr;
            return cls && (At<uint32_t>(cls, 384) & 0x200000);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return true; }
    }

    // Adds the boxes of the record's models, tested by 0x140263A40 with center +232 and extent +244. False = cannot tell.
    bool AddModels(const uint8_t* record, float* lo, float* hi)
    {
        __try
        {
            const auto one = [&](const uint8_t* model)
            {
                if (!model || model[264]) return false;
                const float* const c = reinterpret_cast<const float*>(model + 232);
                for (int a = 0; a < 3; ++a)
                {
                    const float l = c[a] - c[3 + a], h = c[a] + c[3 + a];
                    if (!(l <= h)) return false;
                    if (l < lo[a]) lo[a] = l;
                    if (h > hi[a]) hi[a] = h;
                }
                return true;
            };
            const uint8_t* const inst = At<const uint8_t*>(record, off_Rec_Inst);
            const uint8_t* const owner = inst ? At<const uint8_t*>(inst, 16) : nullptr;
            if (!owner || At<const void*>(owner, 552)) return false;    // another model may stand in for it
            if (const uint8_t* const model = At<const uint8_t*>(record, off_Rec_Model)) return one(model);
            for (const uint8_t* m = At<const uint8_t*>(record, off_Rec_Meshes); m != At<const uint8_t*>(record, off_Rec_MeshesEnd); m += 16)
                if (!one(At<const uint8_t*>(m, 0))) return false;
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    void Keep(size_t index, const uint8_t* record, const Entry& e)
    {
        uint8_t kind = kKnown;
        float lo[3] = { 3.0e38f, 3.0e38f, 3.0e38f }, hi[3] = { -3.0e38f, -3.0e38f, -3.0e38f };
        if (e.state == kBox) for (int a = 0; a < 3; ++a) { lo[a] = e.mins[a]; hi[a] = e.maxs[a]; }
        if (Special(record)) kind |= kSpecial;
        if (e.state == kNone || (e.hasMesh && !AddModels(record, lo, hi))) kind |= kAlways;
        else if (e.state == kEmpty && !e.hasMesh) kind |= kNothing;
        if (g_kind[index] && (g_kind[index] != kind || (!(kind & (kAlways | kNothing)) && (g_lo[0][index] != lo[0] || g_lo[1][index] != lo[1] ||
            g_lo[2][index] != lo[2] || g_hi[0][index] != hi[0] || g_hi[1][index] != hi[1] || g_hi[2][index] != hi[2])))) ++g_healed;
        for (int a = 0; a < 3; ++a) { g_lo[a][index] = lo[a]; g_hi[a][index] = hi[a]; }
        g_kind[index] = kind;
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
            Keep(index, record, e);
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

    // ---- Whole walks ----

    // A shadow pass walks every record on all cores to draw a few. Here one scan over the masks and boxes finds
    // those few, and they are drawn on this thread.
    using RunnerFn = void (__fastcall*)(char parallel, int mask, void** ctx);
    using ListReadyFn = __int64 (__fastcall*)(void* pool);
    RunnerFn g_oRunner = nullptr;
    ListReadyFn g_listReady = nullptr;
    DispatchFn g_dispatch = nullptr;            // the dispatcher with everyone's hooks
    const uint8_t* const* g_vectors = nullptr;
    DWORD g_mainThread = 0;
    bool g_walks = true;                        // [performance] shadow_walks
    size_t g_serial = 300;                      // more records than this go to Radiant's threads
    const int kFlatPass = 0x20200;              // few records have it, the scan costs more than it saves
    const size_t kFillsPerWalk = 4000, kRereads = 150;
    struct Found { uint8_t* record; int mask; };    // laid out like an entry of a category vector
    size_t g_reread = 0;
    std::vector<Found> g_found;
    struct WalkStat { int mask, wanted; uint64_t calls, few, found; double ms; };
    WalkStat g_stats[16] = {};
    bool g_timed = false, g_check = false;
    uint64_t g_checks = 0, g_differ[2] = {}, g_drawnAll[2] = {};  // models, surfaces
    long g_worst = 0;

    // True when the box is outside one plane by more than the float error. Radiant's own test decides the rest.
    bool Outside(const __m128* planes, unsigned count, size_t i)
    {
        const __m128 lo = _mm_setr_ps(g_lo[0][i], g_lo[1][i], g_lo[2][i], 0), hi = _mm_setr_ps(g_hi[0][i], g_hi[1][i], g_hi[2][i], 0);
        for (unsigned p = 0; p < count; ++p)
        {
            const __m128 neg = _mm_cmplt_ps(planes[p], _mm_setzero_ps());
            const __m128 m = _mm_mul_ps(planes[p], _mm_or_ps(_mm_and_ps(neg, hi), _mm_andnot_ps(neg, lo)));
            const __m128 s = _mm_add_ss(_mm_add_ss(m, _mm_shuffle_ps(m, m, 1)), _mm_movehl_ps(m, m));
            if (_mm_cvtss_f32(s) - reinterpret_cast<const float*>(&planes[p])[3] > 0.5f) return true;
        }
        return false;
    }

    // Finds what the walk can draw. False = too many boxes to read first.
    bool Scan(int category, void** ctx)
    {
        const uint8_t* const pool = *g_pool;
        const int wanted = *static_cast<const int*>(ctx[0]);
        const bool listed = *static_cast<const uint8_t*>(ctx[1]) && At<const void*>(ctx[2], 0);
        const bool classes = *static_cast<const uint8_t*>(ctx[1]) != 0;
        const unsigned count = At<uint32_t>(g_frustum, off_Frustum_Count);
        __m128 planes[8];
        if (count > 8) return false;
        for (unsigned p = 0; p < count; ++p) planes[p] = _mm_loadu_ps(reinterpret_cast<const float*>(g_frustum) + p * 4);
        size_t fills = 0;
        g_found.clear();
        const auto take = [&](uint8_t* record, size_t index, int mask)
        {
            if (index < kMaxRecords)
            {
                uint8_t kind = g_kind[index];
                if (!kind)
                {
                    Entry e = {};
                    if (++fills > kFillsPerWalk) return false;
                    if (ReadRecord(record, e)) { e.epoch = g_epoch.load(std::memory_order_relaxed); g_table[index] = e; Keep(index, record, e); kind = g_kind[index]; }
                    else kind = kKnown | kSpecial | kAlways;
                }
                if (!listed && wanted && !(mask & wanted) && !(classes && (kind & kSpecial))) return true;
                if (!(kind & kAlways) && ((kind & kNothing) || Outside(planes, count, index))) return true;
            }
            g_found.push_back({ record, mask });
            return true;
        };
        if (category >= 0)
        {
            const uint8_t* const end = g_vectors[3 * category + 1];
            for (const uint8_t* e = g_vectors[3 * category]; e != end; e += 16)
            {
                uint8_t* const record = At<uint8_t*>(e, 0);
                if (!take(record, size_t(record - (pool + kPoolHeader)) / kRecordSize, At<int>(e, 8))) return false;
            }
            return true;
        }
        g_listReady(const_cast<void*>(static_cast<const void*>(g_pool)));
        const uint32_t* const first = At<const uint32_t*>(g_pool, 32);
        const uint32_t* const end = At<const uint32_t*>(g_pool, 40);
        // a few are read again each time, for a box that changed without a write
        for (size_t n = 0, all = size_t(end - first) / 2; n < kRereads && all; ++n)
        {
            const size_t index = first[2 * (g_reread++ % all)];
            const uint8_t* const record = pool + kPoolHeader + kRecordSize * index;
            Entry e = {};
            if (index < kMaxRecords && g_kind[index] && ReadRecord(record, e)) { e.epoch = g_epoch.load(std::memory_order_relaxed); g_table[index] = e; Keep(index, record, e); }
        }
        for (const uint32_t* e = first; e != end; e += 2)
            if (!take(const_cast<uint8_t*>(pool) + kPoolHeader + kRecordSize * size_t(e[0]), e[0], int(e[1]))) return false;
        return true;
    }

    int Category(int mask)
    {
        switch (mask) { case 0x10: return 0; case 0x40: return 1; case 0x100: return 2; case 0x1100: return 3; case 0x40000: return 4; case 0x600: return 5; }
        return -1;
    }

    void DrawFound(void** ctx)
    {
        if (g_found.size() <= g_serial) { for (const Found& r : g_found) g_dispatch(ctx, r.record, r.mask); return; }
        // the short list stands in for a category while Radiant's threads walk it
        const uint8_t** const v = const_cast<const uint8_t**>(g_vectors);
        const uint8_t* const b0 = v[0]; const uint8_t* const e0 = v[1];
        v[0] = reinterpret_cast<const uint8_t*>(g_found.data()); v[1] = v[0] + g_found.size() * sizeof(Found);
        g_oRunner(1, 0x10, ctx);
        v[0] = b0; v[1] = e0;
    }

    // Draws both ways, in turns first, and compares what Radiant's callbacks counted as drawn.
    void Check(char parallel, int mask, void** ctx)
    {
        const auto drawn = [&](int which) -> long { const void* const fn = At<const void*>(ctx[which], 24); return fn ? *At<const long*>(fn, 32) : 0; };
        const bool shortFirst = ++g_checks & 1;
        long c[3][2];
        for (int step = 0; step < 3; ++step)
        {
            if (step && (step == 1) == shortFirst) DrawFound(ctx);
            else if (step) g_oRunner(parallel, mask, ctx);
            c[step][0] = drawn(5); c[step][1] = drawn(6);
        }
        for (int k = 0; k < 2; ++k)
        {
            const long first = c[1][k] - c[0][k], second = c[2][k] - c[1][k], few = shortFirst ? first : second, all = shortFirst ? second : first;
            g_drawnAll[k] += uint64_t(all);
            if (few != all) { ++g_differ[k]; g_worst = (std::max)(g_worst, labs(all - few)); }
        }
    }

    void __fastcall hk_Runner(char parallel, int mask, void** ctx)
    {
        LARGE_INTEGER a = {}, b = {}, f = {};
        const bool main = GetCurrentThreadId() == g_mainThread;
        if (g_timed && main) QueryPerformanceCounter(&a);
        bool few = false;
        if (parallel && main && g_walks && g_enabled && g_ready && !g_mode.load(std::memory_order_relaxed))
        {
            const void* const surf = At<const void*>(ctx[6], 24);
            const uintptr_t vt = surf ? At<uintptr_t>(surf, 0) : 0;
            few = (vt == kVtSurfScene || vt == kVtSurfDraw) && mask != kFlatPass && Scan(Category(mask), ctx);
        }
        if (few && g_check && At<uintptr_t>(At<const void*>(ctx[6], 24), 0) == kVtSurfDraw) Check(parallel, mask, ctx);
        else if (few) DrawFound(ctx);
        else g_oRunner(parallel, mask, ctx);
        if (!g_timed || !main) return;
        QueryPerformanceCounter(&b); QueryPerformanceFrequency(&f);
        const int wanted = *static_cast<const int*>(ctx[0]);
        for (WalkStat& s : g_stats)
        {
            if (s.calls && (s.mask != mask || s.wanted != wanted)) continue;
            s.mask = mask; s.wanted = wanted; ++s.calls; s.ms += 1000.0 * double(b.QuadPart - a.QuadPart) / double(f.QuadPart);
            if (few) { ++s.few; s.found += g_found.size(); }
            break;
        }
    }

    // A record's slot is dropped before and after it is written, the slot may be a new one.
    void Forget(__int64 inst)
    {
        const uint8_t* const record = *reinterpret_cast<const uint8_t* const*>(inst + 176);
        if (!record || !g_kind) return;
        const size_t index = size_t(record - (*g_pool + kPoolHeader)) / kRecordSize;
        if (index < kMaxRecords) { g_table[index].epoch = 0; g_kind[index] = 0; }
    }

    __int64 __fastcall hk_RecordAdd(__int64 a1, __int64 a2, float a3, __int64 a4, int a5, char a6)
    {
        Forget(a1);
        const __int64 r = g_oRecordAdd(a1, a2, a3, a4, a5, a6);
        Forget(a1);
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
        bool scan = true;
        for (float** p : { &g_lo[0], &g_lo[1], &g_lo[2], &g_hi[0], &g_hi[1], &g_hi[2] })
        {
            if (!*p) *p = static_cast<float*>(VirtualAlloc(nullptr, size_t(kMaxRecords) * sizeof(float), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
            scan = scan && *p;
        }
        if (!g_kind) g_kind = static_cast<uint8_t*>(VirtualAlloc(nullptr, kMaxRecords, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        // The writer hook first: the cull must never run without its invalidation.
        if (g_table && scan && g_kind && rp::host->Detour(rp::self, add, reinterpret_cast<void*>(&hk_RecordAdd), reinterpret_cast<void**>(&g_oRecordAdd)) != 0)
            hooked = rp::host->Detour(rp::self, dispatch, reinterpret_cast<void*>(&hk_Dispatch), reinterpret_cast<void**>(&g_oDispatch)) != 0;
    }
    g_ready = hooked;
    g_mainThread = GetCurrentThreadId();
    g_walks = rp::ConfigGetBool("performance", "shadow_walks", true);
    g_dispatch = reinterpret_cast<DispatchFn>(dispatch);
    g_vectors = static_cast<const uint8_t* const*>(rp::host->RadiantAddress(rp::self, kVectors));
    g_listReady = reinterpret_cast<ListReadyFn>(rp::host->RadiantAddress(rp::self, kListReady));
    void* const runner = rp::host->RadiantAddress(rp::self, kRunner);
    const bool walks = hooked && runner && g_vectors && g_listReady && rp::host->Detour(rp::self, runner, reinterpret_cast<void*>(&hk_Runner), reinterpret_cast<void**>(&g_oRunner)) != 0;
    rp::Log("reccull: shadow walks enabled=%d hook=%d", g_walks ? 1 : 0, walks ? 1 : 0);
    rp::Log("reccull: record cull enabled=%d hook=%d", g_enabled ? 1 : 0, hooked ? 1 : 0);
}

void Shutdown()
{
    g_ready = false;
    if (g_table) { VirtualFree(g_table, 0, MEM_RELEASE); g_table = nullptr; }
    if (g_kind) { VirtualFree(g_kind, 0, MEM_RELEASE); g_kind = nullptr; }
    for (float** p : { &g_lo[0], &g_lo[1], &g_lo[2], &g_hi[0], &g_hi[1], &g_hi[2] }) if (*p) { VirtualFree(*p, 0, MEM_RELEASE); *p = nullptr; }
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
    else if (arg == "walks 0" || arg == "walks 1")
    {
        g_walks = arg == "walks 1";
        rp::ConfigSet("performance", "shadow_walks", g_walks ? "1" : "0");
    }
    else if (arg.rfind("walks limit ", 0) == 0) g_serial = size_t(atoi(arg.c_str() + 12));
    else if (arg == "walks check 1") { g_checks = 0; g_worst = 0; memset(g_differ, 0, sizeof g_differ); memset(g_drawnAll, 0, sizeof g_drawnAll); g_check = true; }
    else if (arg == "walks check 0" || arg == "walks check")
    {
        char line[240];
        snprintf(line, sizeof line, "checked %llu walks: models %llu drawn, %llu walks differ; surfaces %llu drawn, %llu walks differ; worst by %ld; healed %llu", (unsigned long long)g_checks,
                 (unsigned long long)g_drawnAll[0], (unsigned long long)g_differ[0], (unsigned long long)g_drawnAll[1], (unsigned long long)g_differ[1], g_worst, (unsigned long long)g_healed.load());
        reply = line; g_check = arg == "walks check";
        return true;
    }
    else if (arg == "walks time") { memset(g_stats, 0, sizeof g_stats); g_timed = true; }
    else if (arg == "walks")
    {
        reply = (g_walks ? "walks on, healed " : "walks off, healed ") + std::to_string(g_healed.load());
        for (const WalkStat& s : g_stats)
        {
            if (!s.calls) break;
            char line[200];
            snprintf(line, sizeof line, " | mask %X wanted %X: %llu walks, %.3f ms each, %llu short with %.0f records", s.mask, s.wanted,
                     (unsigned long long)s.calls, s.ms / double(s.calls), (unsigned long long)s.few, s.few ? double(s.found) / double(s.few) : 0.0);
            reply += line;
        }
        g_timed = false;
        return true;
    }
    else if (arg == "count" || arg == "verify" || arg == "run")
    {
        g_calls = 0; g_skipped = 0; g_fills = 0; g_staleBox = 0; g_wrongCull = 0; g_cubicSkipped = 0;
        g_mode = arg == "count" ? 1 : arg == "verify" ? 2 : 0;
    }
    else if (arg != "status")
    {
        reply = "reccull [status|0|1|cubic 0|cubic 1|count|verify|run|walks|walks 0|walks 1|walks time|walks check|walks limit <n>]";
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
