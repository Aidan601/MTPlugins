// Fast light and object pairing, see lightpairs.h. Radiant tests a new light frustum against every object sphere, and a new
// sphere against every frustum, one pair at a time. Copies of both sets are tested four at a time with the same float
// operations, and Radiant's loop only gets the pairs that pass, in its own order.
#include "modtools_plugin.hpp"
#include "lightpairs.h"
#include <windows.h>
#include <xmmintrin.h>
#include <emmintrin.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace br::lightpairs
{
namespace
{
    const uintptr_t kNewFrustum   = 0x141036D50;   // (shared_ptr<Frustum>* out, const float planes[24], int mask)
    const uintptr_t kNewSphere    = 0x141036A90;   // (const float center[3], float radius, int64 mask, shared_ptr<Sphere>* inout)
    const uintptr_t kListSpheres  = 0x14103D630;   // rebuilds the sphere pool's pair list
    const uintptr_t kListFrusta   = 0x14103D7B0;   // rebuilds the frustum pool's pair list
    const uintptr_t kSphereInside = 0x140FEC2A0;   // (frustum + 8, sphere + 8, radius)
    const uintptr_t kFrustumPool  = 0x14557FDB0;
    const uintptr_t kSpherePool   = 0x14557FE20;
    const uintptr_t kXyzMask      = 0x145418C30;

    // SharedPtrBlockAllocator, a slot is a 32-byte header (+0 next free or null, +8 mask) and the object
    const size_t off_Base = 0, off_List = 32, off_ListEnd = 40, off_Used = 64, off_Dirty = 68;
    const size_t kHeader = 32, kFrustumSlot = 144, kSphereSlot = 80;
    const size_t kMaxSlots = 0x1000000;

    struct Pair { uint32_t index, mask; };
    using NewFrustumFn = uint64_t* (__fastcall*)(uint64_t* out, const float* planes, int mask);
    using NewSphereFn = void* (__fastcall*)(const float* center, float radius, int64_t mask, uint64_t* inout);
    using ListFn = void (__fastcall*)(uint8_t* pool);
    using InsideFn = bool (__fastcall*)(const uint8_t* frustum, const uint8_t* sphere, float radius);
    NewFrustumFn g_oNewFrustum = nullptr;
    NewSphereFn g_oNewSphere = nullptr;
    ListFn g_oListSpheres = nullptr, g_oListFrusta = nullptr;
    InsideFn g_inside = nullptr;
    uint8_t *g_frusta = nullptr, *g_spheres = nullptr;

    bool g_enabled = true;                         // [performance] light_pairs
    bool g_hooked = false;
    bool g_verify = false;                         // the list is compared with Radiant's own test of every pair
    long long g_passes[2] = {}, g_kept[2] = {}, g_checked = 0, g_differ = 0, g_rebuilds = 0;

    struct Spheres4 { float x[4], y[4], z[4], r[4]; };
    struct Frusta4 { float p[6][4][4]; };          // [plane][component][frustum]

    // Copies by slot number. A freed slot keeps its old values, the slot itself says whether it is live.
    template <class Block> struct Copy
    {
        std::vector<Block> blocks;
        size_t high = 0;                           // slots in use so far
        uint32_t peakUsed = 0;
        bool valid = false;
        void Fit(size_t slot)
        {
            if (slot / 4 >= blocks.size()) blocks.resize((slot / 4 + 1) * 3 / 2 + 1024);
            if (slot >= high) high = slot + 1;
        }
    };
    Copy<Spheres4> g_s;
    Copy<Frusta4> g_f;

    // The object being registered, set by the outer hooks. Radiant registers on one thread at a time.
    struct Current { uint64_t* object = nullptr; int mask = 0; uint8_t* pool = nullptr; Pair *begin = nullptr, *end = nullptr; };
    thread_local Current* t_frustum = nullptr;
    thread_local Current* t_sphere = nullptr;
    std::vector<Pair> g_list[2];                   // for a new frustum, for a new sphere

    uint8_t* Base(uint8_t* pool) { return *reinterpret_cast<uint8_t**>(pool + off_Base); }
    uint32_t Used(uint8_t* pool) { return *reinterpret_cast<uint32_t*>(pool + off_Used); }
    Pair*& ListBegin(uint8_t* pool) { return *reinterpret_cast<Pair**>(pool + off_List); }
    Pair*& ListEnd(uint8_t* pool) { return *reinterpret_cast<Pair**>(pool + off_ListEnd); }
    bool Live(const uint8_t* slot) { return *reinterpret_cast<const uint64_t*>(slot) == 0; }
    uint32_t Mask(const uint8_t* slot) { return *reinterpret_cast<const uint32_t*>(slot + 8); }

    void PutSphere(size_t slot, const uint8_t* object)
    {
        g_s.Fit(slot);
        const float* v = reinterpret_cast<const float*>(object + 8);
        Spheres4& b = g_s.blocks[slot / 4];
        const size_t n = slot % 4;
        b.x[n] = v[0]; b.y[n] = v[1]; b.z[n] = v[2]; b.r[n] = v[3];
    }
    void PutFrustum(size_t slot, const uint8_t* object)
    {
        g_f.Fit(slot);
        const float* v = reinterpret_cast<const float*>(object + 8);
        Frusta4& b = g_f.blocks[slot / 4];
        for (int p = 0; p < 6; ++p)
            for (int c = 0; c < 4; ++c) b.p[p][c][slot % 4] = v[p * 4 + c];
    }

    // Reads the live slots again when the copy is new, or when most of what it covers was freed.
    template <class Block, class Put> void Refresh(Copy<Block>& c, uint8_t* pool, size_t slotSize, Put put)
    {
        const uint32_t used = Used(pool);
        if (used > c.peakUsed) c.peakUsed = used;
        if (c.valid && !(c.high > 4096 && used < c.peakUsed / 2)) return;
        c.high = 0;
        c.peakUsed = used;
        const uint8_t* base = Base(pool);
        uint32_t found = 0;
        for (size_t i = 0; found < used && i < kMaxSlots; ++i)
        {
            const uint8_t* slot = base + i * slotSize;
            if (!Live(slot)) continue;
            put(i, slot + kHeader);
            ++found;
        }
        c.valid = true;
        ++g_rebuilds;
    }

    void Keep(std::vector<Pair>& list, uint8_t* pool, size_t slotSize, size_t first, int outside, size_t high, uint32_t mask)
    {
        for (int n = 0; n < 4; ++n)
        {
            if (outside & (1 << n)) continue;
            const size_t i = first + n;
            if (i >= high) return;
            const uint8_t* slot = Base(pool) + i * slotSize;
            if (Live(slot) && (Mask(slot) & mask)) list.push_back({ static_cast<uint32_t>(i), Mask(slot) });
        }
    }

    // r < ((x * nx + y * ny) + (z * nz + 0)) - d puts the sphere outside, a NaN keeps it
    __m128 Outside(__m128 x, __m128 y, __m128 z, __m128 r, __m128 nx, __m128 ny, __m128 nz, __m128 d)
    {
        const __m128 dot = _mm_add_ps(_mm_add_ps(_mm_mul_ps(x, nx), _mm_mul_ps(y, ny)), _mm_mul_ps(z, nz));
        return _mm_cmplt_ps(r, _mm_sub_ps(dot, d));
    }

    void SpheresInFrustum(const uint8_t* frustum, uint32_t mask, std::vector<Pair>& list)
    {
        const float* v = reinterpret_cast<const float*>(frustum + 8);
        __m128 p[6][4];
        for (int i = 0; i < 6; ++i)
            for (int c = 0; c < 4; ++c) p[i][c] = _mm_set1_ps(v[i * 4 + c]);
        for (size_t b = 0; b * 4 < g_s.high; ++b)
        {
            const Spheres4& s = g_s.blocks[b];
            const __m128 x = _mm_loadu_ps(s.x), y = _mm_loadu_ps(s.y), z = _mm_loadu_ps(s.z), r = _mm_loadu_ps(s.r);
            int out = 0;
            for (int i = 0; i < 6 && out != 15; ++i) out |= _mm_movemask_ps(Outside(x, y, z, r, p[i][0], p[i][1], p[i][2], p[i][3]));
            if (out != 15) Keep(list, g_spheres, kSphereSlot, b * 4, out, g_s.high, mask);
        }
    }

    void FrustaOfSphere(const uint8_t* sphere, uint32_t mask, std::vector<Pair>& list)
    {
        const float* v = reinterpret_cast<const float*>(sphere + 8);
        const __m128 x = _mm_set1_ps(v[0]), y = _mm_set1_ps(v[1]), z = _mm_set1_ps(v[2]), r = _mm_set1_ps(v[3]);
        for (size_t b = 0; b * 4 < g_f.high; ++b)
        {
            const Frusta4& f = g_f.blocks[b];
            int out = 0;
            for (int i = 0; i < 6 && out != 15; ++i)
                out |= _mm_movemask_ps(Outside(x, y, z, r, _mm_loadu_ps(f.p[i][0]), _mm_loadu_ps(f.p[i][1]), _mm_loadu_ps(f.p[i][2]), _mm_loadu_ps(f.p[i][3])));
            if (out != 15) Keep(list, g_frusta, kFrustumSlot, b * 4, out, g_f.high, mask);
        }
    }

    // Radiant's list, then Radiant's test on each of its pairs
    void Check(uint8_t* pool, size_t slotSize, const uint8_t* object, bool objectIsFrustum, uint32_t mask, const std::vector<Pair>& list)
    {
        (objectIsFrustum ? g_oListSpheres : g_oListFrusta)(pool);
        size_t n = 0;
        bool same = true;
        for (Pair* p = ListBegin(pool); p != ListEnd(pool); ++p)
        {
            if (!(p->mask & mask)) continue;
            const uint8_t* other = Base(pool) + p->index * slotSize + kHeader;
            const uint8_t *frustum = objectIsFrustum ? object : other, *sphere = objectIsFrustum ? other : object;
            if (!g_inside(frustum + 8, sphere + 8, *reinterpret_cast<const float*>(sphere + 20))) continue;
            if (n >= list.size() || list[n].index != p->index || list[n].mask != p->mask) same = false;
            ++n;
        }
        if (n != list.size()) same = false;
        ++g_checked;
        if (!same && ++g_differ <= 5)
            rp::Log("lightpairs: list differs for a new %s, Radiant %zu pairs, ours %zu", objectIsFrustum ? "frustum" : "sphere", n, list.size());
    }

    // Puts our list in the pool for the loop that follows, the outer hook takes it out again.
    void Lend(Current& c, uint8_t* pool, std::vector<Pair>& list)
    {
        c.pool = pool;
        c.begin = ListBegin(pool);
        c.end = ListEnd(pool);
        ListBegin(pool) = list.data();
        ListEnd(pool) = list.data() + list.size();
    }
    void TakeBack(Current& c)
    {
        if (!c.pool) return;
        ListBegin(c.pool) = c.begin;
        ListEnd(c.pool) = c.end;
        c.pool[off_Dirty] = 1;                     // Radiant's own list was not rebuilt
        c.pool = nullptr;
    }

    // Slot number of the object just registered, false when it is not in its pool
    bool SlotOf(const uint8_t* object, uint8_t* pool, size_t slotSize, size_t& slot)
    {
        const uint8_t* base = Base(pool);
        if (!object || !base || object < base + kHeader) return false;
        const size_t bytes = object - kHeader - base;
        slot = bytes / slotSize;
        return bytes % slotSize == 0 && slot < kMaxSlots;
    }

    void __fastcall hk_ListSpheres(uint8_t* pool)
    {
        Current* c = t_frustum;
        t_frustum = nullptr;
        const uint8_t* frustum = c ? reinterpret_cast<const uint8_t*>(*c->object) : nullptr;
        size_t slot;
        if (!c || pool != g_spheres || !SlotOf(frustum, g_frusta, kFrustumSlot, slot)) { g_f.valid = g_f.valid && !c; return g_oListSpheres(pool); }
        try
        {
            if (g_f.valid) PutFrustum(slot, frustum);
            if (!g_enabled || *reinterpret_cast<const uint32_t*>(frustum + 104) != 6) return g_oListSpheres(pool);
            Refresh(g_s, g_spheres, kSphereSlot, &PutSphere);
            std::vector<Pair>& list = g_list[0];
            list.clear();
            SpheresInFrustum(frustum, static_cast<uint32_t>(c->mask), list);
            if (g_verify) Check(pool, kSphereSlot, frustum, true, static_cast<uint32_t>(c->mask), list);
            ++g_passes[0];
            g_kept[0] += static_cast<long long>(list.size());
            Lend(*c, pool, list);
        }
        catch (...) { g_f.valid = g_s.valid = false; g_oListSpheres(pool); }
    }

    void __fastcall hk_ListFrusta(uint8_t* pool)
    {
        Current* c = t_sphere;
        t_sphere = nullptr;
        const uint8_t* sphere = c ? reinterpret_cast<const uint8_t*>(*c->object) : nullptr;
        size_t slot;
        if (!c || pool != g_frusta || !SlotOf(sphere, g_spheres, kSphereSlot, slot)) { g_s.valid = g_s.valid && !c; return g_oListFrusta(pool); }
        try
        {
            if (g_s.valid) PutSphere(slot, sphere);
            if (!g_enabled) return g_oListFrusta(pool);
            Refresh(g_f, g_frusta, kFrustumSlot, &PutFrustum);
            std::vector<Pair>& list = g_list[1];
            list.clear();
            FrustaOfSphere(sphere, static_cast<uint32_t>(c->mask), list);
            if (g_verify) Check(pool, kFrustumSlot, sphere, false, static_cast<uint32_t>(c->mask), list);
            ++g_passes[1];
            g_kept[1] += static_cast<long long>(list.size());
            Lend(*c, pool, list);
        }
        catch (...) { g_f.valid = g_s.valid = false; g_oListFrusta(pool); }
    }

    uint64_t* __fastcall hk_NewFrustum(uint64_t* out, const float* planes, int mask)
    {
        Current c;
        c.object = out;
        c.mask = mask;
        t_frustum = &c;
        uint64_t* result = g_oNewFrustum(out, planes, mask);
        t_frustum = nullptr;
        TakeBack(c);
        return result;
    }

    void* __fastcall hk_NewSphere(const float* center, float radius, int64_t mask, uint64_t* inout)
    {
        Current c;
        c.object = inout;
        c.mask = static_cast<int>(mask);
        t_sphere = &c;
        void* result = g_oNewSphere(center, radius, mask, inout);
        t_sphere = nullptr;
        TakeBack(c);
        return result;
    }
}

void Setup()
{
    g_enabled = rp::ConfigGetBool("performance", "light_pairs", true);
    g_verify = rp::ConfigGetBool("debug", "light_pairs_verify", false);   // test key
    auto at = [](uintptr_t a) { return rp::host->RadiantAddress(rp::self, a); };
    g_frusta = static_cast<uint8_t*>(at(kFrustumPool));
    g_spheres = static_cast<uint8_t*>(at(kSpherePool));
    g_inside = reinterpret_cast<InsideFn>(at(kSphereInside));
    const uint32_t* m = static_cast<const uint32_t*>(at(kXyzMask));
    void *nf = at(kNewFrustum), *ns = at(kNewSphere), *ls = at(kListSpheres), *lf = at(kListFrusta);
    const bool known = g_frusta && g_spheres && g_inside && m && nf && ns && ls && lf
        && m[0] == 0xFFFFFFFF && m[1] == 0xFFFFFFFF && m[2] == 0xFFFFFFFF && m[3] == 0;
    auto hook = [](void* target, auto detour, auto& original) { return rp::host->Detour(rp::self, target, reinterpret_cast<void*>(detour), reinterpret_cast<void**>(&original)) != 0; };
    if (known) g_hooked = hook(ls, &hk_ListSpheres, g_oListSpheres) && hook(lf, &hk_ListFrusta, g_oListFrusta) && hook(ns, &hk_NewSphere, g_oNewSphere) && hook(nf, &hk_NewFrustum, g_oNewFrustum);
    if (!g_hooked) g_enabled = false;
    rp::Log("lightpairs: fast light and object pairing enabled=%d hook=%d", g_enabled ? 1 : 0, g_hooked ? 1 : 0);
}

bool Command(const std::string& c, std::string& reply)
{
    if (c.rfind("lightpairs", 0) != 0 || (c.size() > 10 && c[10] != ' ')) return false;
    const std::string arg = c.size() > 11 ? c.substr(11) : "status";
    if (arg == "0" || arg == "1")
    {
        g_enabled = arg == "1" && g_hooked;
        rp::ConfigSet("performance", "light_pairs", arg);
    }
    else if (arg == "verify 0" || arg == "verify 1") g_verify = arg.back() == '1';   // test: not saved
    else if (arg != "status")
    {
        reply = "lightpairs [status|0|1|verify 0|1]";
        return true;
    }
    char line[360];
    snprintf(line, sizeof line, "lightpairs: enabled=%d hook=%d verify=%d; %lld new frusta (%lld pairs), %lld new spheres (%lld pairs), copies cover %zu frusta and %zu spheres, read again %lld times; checked %lld, %lld differ",
             g_enabled ? 1 : 0, g_hooked ? 1 : 0, g_verify ? 1 : 0, g_passes[0], g_kept[0], g_passes[1], g_kept[1], g_f.high, g_s.high, g_rebuilds, g_checked, g_differ);
    reply = line;
    return true;
}
}
