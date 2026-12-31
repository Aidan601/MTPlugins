// Traced-hit cache (see bake_tracecache.h). Trace job 0x1411341D0, pass 0x1411237B0 and SceneObj (0x1411A0F70) are in
// The pass writes +1504 hit store, +1552/+1576 hits,
// +1648 voxel flags, +1672 reference radiance, +1696 positions, +1720 AO (6 per voxel, not grids), +1752 cube, +1784 quality.
#include "bake_tracecache.h"
#include "bake_lowrays.h"
#include "bake_reach.h"
#include "../common/diskcap.h"
#include <windows.h>
#include <atomic>
#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace br::baketrace
{
namespace
{
const uintptr_t kTracePass   = 0x1411237B0;   // void(probe*, SceneObj** scene, int quality, char grid, int* debugVoxel, char freeSpace)
const uintptr_t kEmbreeLoad  = 0x1411A19C0;   // loads (avx\\)embree64r.dll
const uintptr_t kRayParams   = 0x141121E30;   // void(probe*): +10176..+10255 from the probe's quality and bounds
const uintptr_t kStoreClear  = 0x1411202C0;   // void(store*): frees the blocks and the unpacked +1552/+1576
const uintptr_t kBlockResize = 0x141165750;   // vector<Block>::resize(vec*, n), value-initialised
const uintptr_t kMalloc      = 0x140B894B0;   // Radiant's malloc / free wrappers (std::vector storage)
const uintptr_t kFree        = 0x140B894F0;
const uintptr_t kBlockMalloc = 0x140B89520;   // block data (the store clear frees it with 0x140B89560)
const uintptr_t kBlockFree   = 0x140B89560;
const uintptr_t kFixup       = 0x141124790;   // void(probe*, args*, volumes*, a4, char grid): hit fix-up driver
const uintptr_t kPack        = 0x141120450;   // void(store*, voxel flags*): packs the hit store, frees the unpacked arrays
const uintptr_t kLz4         = 0x140E95120;   // int(src, dst, size): LZ4_compress, dst >= size + size/255 + 16
const uintptr_t kUnLz4       = 0x140E920C0;   // int(src, dst, compressed, maxOut): LZ4_decompress_safe

const size_t off_ProbeIndex = 388, off_ExtraScene = 1048, off_Slot = 1056, off_Store = 1504, off_Voxels = 1632,
             off_Rays = 1636, off_StoreEmpty = 1640, off_Flags = 1648, off_Ref = 1672, off_Pos = 1696, off_AO = 1720,
             off_Cube = 1752, off_Quality = 1784, off_Dims = 96;
const size_t kProbeBytes = 10256;   // through the clip plane vector at +10232

br::bakeguide::Env g_env{};
std::wstring g_dir;
std::atomic<int> g_mode{0};   // 0 off, 1 on, 2 verify, 3 diag
std::atomic<uint64_t> g_passes{0}, g_hits{0}, g_misses{0}, g_saved{0}, g_verified{0}, g_mismatches{0}, g_bypassed{0}, g_rejected{0},
    g_restoreFailed{0}, g_lowSkips{0};
uint64_t g_capMB = 4096;

// Low-memory guard, same floor as the fill caches: a snapshot or a save payload is hundreds of MB per in-flight job, and
// a worker's bad_alloc kills the bake (it comes back out of UpdateGI uncaught). Checked at most every 500 ms.
uint64_t g_floorBytes = uint64_t(3) << 30;
std::atomic<uint64_t> g_memTick{0};
std::atomic<bool> g_memLow{false};
bool MemoryLow()
{
    const uint64_t now = GetTickCount64();
    if (now - g_memTick.load(std::memory_order_relaxed) >= 500)
    {
        g_memTick.store(now, std::memory_order_relaxed);
        MEMORYSTATUSEX m{}; m.dwLength = sizeof m;
        if (GlobalMemoryStatusEx(&m)) g_memLow = m.ullAvailPageFile < g_floorBytes;
    }
    return g_memLow.load(std::memory_order_relaxed);
}

void Log(const char* fmt, ...)
{
    if (!g_env.log) return;
    char buf[1024];
    va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
    g_env.log(buf);
}

template <class T> T At(const void* base, size_t off) { return *reinterpret_cast<const T*>(static_cast<const uint8_t*>(base) + off); }

// ---- hashing ----
inline uint64_t Rotl(uint64_t x, int r) { return (x << r) | (x >> (64 - r)); }
inline uint64_t Fin(uint64_t h)
{
    h ^= h >> 33; h *= 0xff51afd7ed558ccdULL; h ^= h >> 33; h *= 0xc4ceb9fe1a85ec53ULL; h ^= h >> 33;
    return h;
}
inline uint64_t Mix(uint64_t h, uint64_t v) { return Fin(h ^ (v + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2))); }
uint64_t Hash(const void* data, size_t n, uint64_t seed = 0)
{
    const uint8_t* p = static_cast<const uint8_t*>(data);
    const uint64_t K1 = 0x9E3779B185EBCA87ULL, K2 = 0xC2B2AE3D27D4EB4FULL;
    uint64_t a = seed ^ K1, b = seed + K2, c = Rotl(seed, 17) ^ K2, d = seed - K1;
    size_t i = 0;
    for (; i + 32 <= n; i += 32)
    {
        uint64_t w[4];
        std::memcpy(w, p + i, 32);
        a = Rotl(a + w[0] * K2, 31) * K1; b = Rotl(b + w[1] * K2, 31) * K1;
        c = Rotl(c + w[2] * K2, 31) * K1; d = Rotl(d + w[3] * K2, 31) * K1;
    }
    uint64_t h = Rotl(a, 1) + Rotl(b, 7) + Rotl(c, 12) + Rotl(d, 18) + n;
    for (; i + 8 <= n; i += 8) { uint64_t w; std::memcpy(&w, p + i, 8); h = Rotl(h ^ (w * K2), 27) * K1 + 0x52dce729; }
    for (; i < n; ++i) h = Rotl(h ^ (p[i] * K1), 11) * K2;
    return Fin(h);
}
uint64_t HashVec(const uint8_t* probe, size_t off, uint64_t seed = 0)
{
    const uint8_t* b = At<const uint8_t*>(probe, off);
    const uint8_t* e = At<const uint8_t*>(probe, off + 8);
    if (!b || e <= b) return Mix(seed, 0);
    return Hash(b, size_t(e - b), seed);
}

// ---- Embree scene fingerprints ----
enum : int { kIndexBuffer = 0x01000000, kVertexBuffer = 0x02000000 };
struct Geom
{
    size_t tris = 0, verts = 0;
    void* mapIdx = nullptr;
    void* mapVtx = nullptr;
    uint64_t idx = 0, vtx = 0, xfm = 0;
    void* source = nullptr;   // instanced RTCScene
    bool instance = false;
    float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};   // vertex bounds
    float m[12] = {1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0};                      // instance placement, column by column
};
std::mutex g_sceneLock;
std::unordered_map<void*, std::vector<Geom>> g_scenes;   // RTCScene -> geometries by geomID
std::unordered_map<void*, uint64_t> g_fpMemo;           // RTCScene -> fingerprint of its geometry (without records)

using NewSceneFn = void*(__cdecl*)(int, int);
using DeleteSceneFn = void(__cdecl*)(void*);
using NewTriMeshFn = unsigned(__cdecl*)(void*, int, size_t, size_t, size_t);
using MapBufferFn = void*(__cdecl*)(void*, unsigned, int);
using UnmapBufferFn = void(__cdecl*)(void*, unsigned, int);
using NewInstanceFn = unsigned(__cdecl*)(void*, void*);
using SetTransformFn = void(__cdecl*)(void*, unsigned, int, const float*);
NewSceneFn o_NewScene = nullptr;
DeleteSceneFn o_DeleteScene = nullptr;
NewTriMeshFn o_NewTriMesh = nullptr;
MapBufferFn o_MapBuffer = nullptr;
UnmapBufferFn o_UnmapBuffer = nullptr;
NewInstanceFn o_NewInstance = nullptr;
SetTransformFn o_SetTransform = nullptr;
std::atomic<bool> g_embreeHooked{false};

Geom& GeomAt(void* scene, unsigned id)   // g_sceneLock held
{
    std::vector<Geom>& v = g_scenes[scene];
    if (v.size() <= id) v.resize(size_t(id) + 1);
    g_fpMemo.erase(scene);
    return v[id];
}

void* __cdecl hk_NewScene(int flags, int aflags)
{
    void* s = o_NewScene(flags, aflags);
    std::lock_guard<std::mutex> lk(g_sceneLock);
    g_scenes[s].clear();
    g_fpMemo.erase(s);
    return s;
}
void __cdecl hk_DeleteScene(void* s)
{
    {
        std::lock_guard<std::mutex> lk(g_sceneLock);
        g_scenes.erase(s);
        g_fpMemo.erase(s);
    }
    o_DeleteScene(s);
}
unsigned __cdecl hk_NewTriMesh(void* s, int flags, size_t tris, size_t verts, size_t steps)
{
    const unsigned id = o_NewTriMesh(s, flags, tris, verts, steps);
    std::lock_guard<std::mutex> lk(g_sceneLock);
    Geom& g = GeomAt(s, id);
    g = Geom{};
    g.tris = tris; g.verts = verts;
    return id;
}
void* __cdecl hk_MapBuffer(void* s, unsigned id, int type)
{
    void* p = o_MapBuffer(s, id, type);
    std::lock_guard<std::mutex> lk(g_sceneLock);
    Geom& g = GeomAt(s, id);
    (type == kIndexBuffer ? g.mapIdx : g.mapVtx) = p;
    return p;
}
void __cdecl hk_UnmapBuffer(void* s, unsigned id, int type)
{
    void* p = nullptr;
    size_t bytes = 0;
    {
        std::lock_guard<std::mutex> lk(g_sceneLock);
        Geom& g = GeomAt(s, id);
        p = type == kIndexBuffer ? g.mapIdx : g.mapVtx;
        bytes = type == kIndexBuffer ? g.tris * 12 : g.verts * 16;
    }
    const uint64_t h = p && bytes ? Hash(p, bytes, uint64_t(type)) : Mix(uint64_t(type), 0);
    Geom b;
    if (p && type != kIndexBuffer)
        for (const float *v = static_cast<const float*>(p), *e = v + bytes / 4; v < e; v += 4)
            for (int a = 0; a < 3; ++a) { b.lo[a] = std::min(b.lo[a], v[a]); b.hi[a] = std::max(b.hi[a], v[a]); }
    {
        std::lock_guard<std::mutex> lk(g_sceneLock);
        Geom& g = GeomAt(s, id);
        (type == kIndexBuffer ? g.idx : g.vtx) = h;
        if (type != kIndexBuffer) { std::memcpy(g.lo, b.lo, sizeof g.lo); std::memcpy(g.hi, b.hi, sizeof g.hi); }
    }
    o_UnmapBuffer(s, id, type);
}
unsigned __cdecl hk_NewInstance(void* s, void* source)
{
    const unsigned id = o_NewInstance(s, source);
    std::lock_guard<std::mutex> lk(g_sceneLock);
    Geom& g = GeomAt(s, id);
    g = Geom{};
    g.instance = true; g.source = source;
    return id;
}
void __cdecl hk_SetTransform(void* s, unsigned id, int layout, const float* m)
{
    const size_t n = layout == 0 ? 12 : layout == 1 ? 12 : 16;
    const uint64_t h = m ? Hash(m, n * 4, 0x7F + uint64_t(layout)) : 0;
    {
        std::lock_guard<std::mutex> lk(g_sceneLock);
        Geom& g = GeomAt(s, id);
        g.xfm = h;
        for (int c = 0; m && c < 4; ++c)
            for (int a = 0; a < 3; ++a) g.m[3 * c + a] = layout == 0 ? m[4 * a + c] : layout == 1 ? m[3 * c + a] : m[4 * c + a];
    }
    o_SetTransform(s, id, layout, m);
}

// Fingerprint of one RTCScene's geometry, order-independent over its geometries (g_sceneLock held). 0 = unknown scene.
uint64_t GeometryFp(void* scene, int depth = 0)
{
    if (!scene || depth > 4) return 0;
    auto memo = g_fpMemo.find(scene);
    if (memo != g_fpMemo.end()) return memo->second;
    auto it = g_scenes.find(scene);
    if (it == g_scenes.end()) return 0;
    uint64_t sum = 0, x = 0, count = 0;
    for (const Geom& g : it->second)
    {
        uint64_t h;
        if (g.instance) h = Mix(Mix(0x1157, GeometryFp(g.source, depth + 1)), g.xfm);
        else if (g.tris || g.verts) h = Mix(Mix(Mix(0x3E5, g.tris), g.verts), Mix(g.idx, g.vtx));
        else continue;
        sum += Fin(h); x ^= Fin(h * 0x9E3779B97F4A7C15ULL); ++count;
    }
    const uint64_t fp = Mix(Mix(sum, x), count);
    g_fpMemo[scene] = fp;
    return fp;
}

// Fingerprint of a SceneObj: its RTCScene's geometry plus the per-geometry records the tracer reads through the hit.
// Returns 0 when the scene was not seen being built (hooks installed late): such a probe is never cached.
uint64_t SceneFp(const uint8_t* obj)
{
    if (!obj) return 0x5EED;   // "no scene" is a valid, stable input (probes without an extra scene)
    void* rtc = At<void*>(obj, 0);
    std::lock_guard<std::mutex> lk(g_sceneLock);
    const uint64_t geo = GeometryFp(rtc);
    if (!geo) return 0;
    uint64_t h = geo;
    for (size_t off : {size_t(24), size_t(48)})
        h = Mix(h, HashVec(obj, off, off));
    return Mix(h, At<uint8_t>(obj, 16));
}

// ---- what an edit changed ----
struct Piece { uint64_t h; br::bakereach::Box box; };   // one geometry of a scene
struct Manifest { uint64_t tag = 0; std::vector<Piece> pieces; };   // sorted by h

void SceneBounds(void* scene, br::bakereach::Box& b, int depth);
void GeomBounds(const Geom& g, br::bakereach::Box& b, int depth)   // g_sceneLock held, grows b
{
    if (!g.instance)
    {
        for (int a = 0; a < 3; ++a) { b.lo[a] = std::min(b.lo[a], g.lo[a]); b.hi[a] = std::max(b.hi[a], g.hi[a]); }
        return;
    }
    br::bakereach::Box s{{1e30f, 1e30f, 1e30f}, {-1e30f, -1e30f, -1e30f}};
    SceneBounds(g.source, s, depth + 1);
    if (s.lo[0] > s.hi[0]) return;
    for (int k = 0; k < 8; ++k)
    {
        const float c[3] = {k & 1 ? s.hi[0] : s.lo[0], k & 2 ? s.hi[1] : s.lo[1], k & 4 ? s.hi[2] : s.lo[2]};
        for (int a = 0; a < 3; ++a)
        {
            const float v = g.m[a] * c[0] + g.m[3 + a] * c[1] + g.m[6 + a] * c[2] + g.m[9 + a];
            b.lo[a] = std::min(b.lo[a], v); b.hi[a] = std::max(b.hi[a], v);
        }
    }
}
void SceneBounds(void* scene, br::bakereach::Box& b, int depth)
{
    auto it = g_scenes.find(scene);
    if (it == g_scenes.end() || depth > 4) return;
    for (const Geom& g : it->second) GeomBounds(g, b, depth);
}

// The scene's geometries with the records the tracer reads through a hit. Null when a geometry has no record.
std::shared_ptr<const Manifest> BuildManifest(const uint8_t* obj)
{
    auto out = std::make_shared<Manifest>();
    if (!obj) return out;
    std::lock_guard<std::mutex> lk(g_sceneLock);
    auto it = g_scenes.find(At<void*>(obj, 0));
    if (it == g_scenes.end()) return nullptr;
    const std::vector<Geom>& geoms = it->second;
    out->tag = At<uint8_t>(obj, 16);
    // three bytes per geomID, meshes in the first vector and instances in the second, each as long as its last entry
    const uint8_t* rec[2]; size_t count[2];
    for (int v = 0; v < 2; ++v)
    {
        rec[v] = At<const uint8_t*>(obj, v ? 48 : 24);
        const uint8_t* e = At<const uint8_t*>(obj, (v ? 48 : 24) + 8);
        count[v] = rec[v] && e > rec[v] ? size_t(e - rec[v]) / 3 : 0;
    }
    out->pieces.reserve(geoms.size());
    for (size_t i = 0; i < geoms.size(); ++i)
    {
        const Geom& g = geoms[i];
        if (!g.instance && !g.tris && !g.verts) continue;
        const int v = g.instance ? 1 : 0;
        if (i >= count[v]) { Log("bake: trace cache: object %zu of %zu has no record, no reuse after an edit", i, geoms.size()); return nullptr; }
        Piece p{};
        p.h = g.instance ? Mix(Mix(0x1157, GeometryFp(g.source, 1)), g.xfm) : Mix(Mix(Mix(0x3E5, g.tris), g.verts), Mix(g.idx, g.vtx));
        p.h = Mix(p.h, Hash(rec[v] + 3 * i, 3, uint64_t(v)));
        p.box = {{1e30f, 1e30f, 1e30f}, {-1e30f, -1e30f, -1e30f}};
        GeomBounds(g, p.box, 0);
        if (p.box.lo[0] <= p.box.hi[0]) out->pieces.push_back(p);
    }
    std::sort(out->pieces.begin(), out->pieces.end(), [](const Piece& a, const Piece& b) { return a.h < b.h; });
    return out;
}

// Bounds of every geometry only one of the two scenes has
std::vector<br::bakereach::Box> Changed(const Manifest& a, const Manifest& b)
{
    std::vector<br::bakereach::Box> out;
    size_t i = 0, j = 0;
    while (i < a.pieces.size() || j < b.pieces.size())
    {
        if (j == b.pieces.size() || (i < a.pieces.size() && a.pieces[i].h < b.pieces[j].h)) out.push_back(a.pieces[i++].box);
        else if (i == a.pieces.size() || b.pieces[j].h < a.pieces[i].h) out.push_back(b.pieces[j++].box);
        else { ++i; ++j; }
    }
    return out;
}

// ---- Embree rays for the guard ----
struct alignas(16) Ray4
{
    float orgx[4], orgy[4], orgz[4], dirx[4], diry[4], dirz[4], tnear[4], tfar[4], time[4];
    int mask[4];
    float Ngx[4], Ngy[4], Ngz[4], u[4], v[4];
    int geomID[4], primID[4], instID[4];
};
using Intersect4Fn = void(__cdecl*)(const void* valid, void* scene, Ray4& ray);
Intersect4Fn g_intersect4 = nullptr;

// ---- ray recording ----
// The grids are never freed: a ray of another probe can still be marking one when its trace ends, which only adds cells.
struct Recording { std::unique_ptr<br::bakereach::Reach> reach; void* scene = nullptr; float radius = 0; };
std::mutex g_recLock;
const int kRecordings = 8;   // Radiant runs at most two traces at once
Recording g_rec[kRecordings];
std::atomic<int> g_recording{0};
std::atomic<uint32_t> g_recUsed{0};

template <int N> void Record(const int* valid, void* scene, const float* ray)   // the ray packet's first eight rows are org, dir, tnear, tfar
{
    // a probe's extra scene is not recorded: rays run through walls there, and any change to it traces the probe again
    const uint32_t used = g_recUsed.load(std::memory_order_acquire);
    int slots[kRecordings], n = 0;
    for (int k = 0; k < kRecordings; ++k) if (used >> k & 1 && g_rec[k].scene == scene) slots[n++] = k;
    if (!n) return;
    for (int l = 0; l < N; ++l)
    {
        if (!valid[l]) continue;
        const float org[3] = {ray[l], ray[N + l], ray[2 * N + l]}, dir[3] = {ray[3 * N + l], ray[4 * N + l], ray[5 * N + l]};
        const float t = std::min(ray[7 * N + l], 1e6f);
        // two overlapping probes both get the ray, which only makes them more careful
        bool found = false;
        for (int pass = 0; pass < 2 && !found; ++pass)
            for (int i = 0; i < n; ++i)
            {
                const int k = slots[i];
                const float* c = g_rec[k].reach->Center();
                const float d[3] = {org[0] - c[0], org[1] - c[1], org[2] - c[2]}, r = g_rec[k].radius;
                if (!pass && d[0] * d[0] + d[1] * d[1] + d[2] * d[2] > r * r) continue;
                g_rec[k].reach->Mark(org, dir, t);
                found = true;
            }
    }
}
using IntersectNFn = void(__cdecl*)(const int* valid, void* scene, float* ray);
IntersectNFn o_Intersect4 = nullptr, o_Intersect8 = nullptr;
void __cdecl hk_Intersect4(const int* valid, void* scene, float* ray)
{
    o_Intersect4(valid, scene, ray);
    if (g_recording.load(std::memory_order_relaxed)) Record<4>(valid, scene, ray);
}
void __cdecl hk_Intersect8(const int* valid, void* scene, float* ray)
{
    o_Intersect8(valid, scene, ray);
    if (g_recording.load(std::memory_order_relaxed)) Record<8>(valid, scene, ray);
}
br::bakereach::Reach* StartRecording(const float center[3], void* scene, float radius, int& slot)
{
    std::lock_guard<std::mutex> lk(g_recLock);
    for (slot = 0; slot < kRecordings; ++slot)
    {
        if (g_recUsed.load() >> slot & 1) continue;
        if (!g_rec[slot].reach) g_rec[slot].reach = std::make_unique<br::bakereach::Reach>();
        g_rec[slot].reach->Reset(center);
        g_rec[slot].scene = scene;
        g_rec[slot].radius = radius;
        g_recUsed.fetch_or(1u << slot, std::memory_order_release);
        ++g_recording;
        return g_rec[slot].reach.get();
    }
    return nullptr;
}
void FreeRecording(int slot) { g_recUsed.fetch_and(~(1u << slot), std::memory_order_acq_rel); }

bool g_partial = true;   // [trace_partial]
bool HookEmbree()
{
    if (g_embreeHooked) return true;
    HMODULE m = GetModuleHandleW(L"embree64r.dll");
    if (!m || !g_env.detour) return false;
    struct { const char* name; void* detour; void** original; } hooks[] = {
        {"rtcNewScene", reinterpret_cast<void*>(&hk_NewScene), reinterpret_cast<void**>(&o_NewScene)},
        {"rtcDeleteScene", reinterpret_cast<void*>(&hk_DeleteScene), reinterpret_cast<void**>(&o_DeleteScene)},
        {"rtcNewTriangleMesh", reinterpret_cast<void*>(&hk_NewTriMesh), reinterpret_cast<void**>(&o_NewTriMesh)},
        {"rtcMapBuffer", reinterpret_cast<void*>(&hk_MapBuffer), reinterpret_cast<void**>(&o_MapBuffer)},
        {"rtcUnmapBuffer", reinterpret_cast<void*>(&hk_UnmapBuffer), reinterpret_cast<void**>(&o_UnmapBuffer)},
        {"rtcNewInstance", reinterpret_cast<void*>(&hk_NewInstance), reinterpret_cast<void**>(&o_NewInstance)},
        {"rtcSetTransform", reinterpret_cast<void*>(&hk_SetTransform), reinterpret_cast<void**>(&o_SetTransform)},
    };
    for (auto& h : hooks)
    {
        void* target = reinterpret_cast<void*>(GetProcAddress(m, h.name));
        if (!target || !g_env.detour(target, h.detour, h.original))
        {
            Log("bake: trace cache unavailable (Embree hook %s failed)", h.name);
            return false;
        }
    }
    void* i4 = reinterpret_cast<void*>(GetProcAddress(m, "rtcIntersect4"));
    void* i8 = reinterpret_cast<void*>(GetProcAddress(m, "rtcIntersect8"));
    g_intersect4 = reinterpret_cast<Intersect4Fn>(i4);
    if (g_partial && i4 && i8 && g_env.detour(i4, reinterpret_cast<void*>(&hk_Intersect4), reinterpret_cast<void**>(&o_Intersect4)))
    {
        g_intersect4 = reinterpret_cast<Intersect4Fn>(o_Intersect4);
        g_partial = g_env.detour(i8, reinterpret_cast<void*>(&hk_Intersect8), reinterpret_cast<void**>(&o_Intersect8));
    }
    else g_partial = false;
    g_embreeHooked = true;
    Log("bake: trace cache: Embree scene hooks installed");
    return true;
}

using EmbreeLoadFn = int64_t(__fastcall*)();
EmbreeLoadFn o_EmbreeLoad = nullptr;
int64_t __fastcall hk_EmbreeLoad()
{
    const int64_t r = o_EmbreeLoad();
    try { HookEmbree(); } catch (...) {}
    return r;
}

// ---- probe snapshots (diagnostics) ----
bool SafeCopy(void* dst, const void* src, size_t n)
{
    __try { std::memcpy(dst, src, n); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// Hash of everything the pass is known to write.
uint64_t OutputHash(const uint8_t* probe, bool grid, uint64_t parts[8])
{
    parts[0] = Mix(Mix(At<uint32_t>(probe, off_Voxels), At<uint32_t>(probe, off_Rays)), Mix(At<uint8_t>(probe, off_StoreEmpty), At<uint32_t>(probe, off_Quality)));
    parts[1] = HashVec(probe, off_Flags);
    parts[2] = HashVec(probe, off_Ref);
    parts[3] = HashVec(probe, off_Pos);
    parts[4] = grid ? 0 : HashVec(probe, off_AO);
    parts[5] = HashVec(probe, off_Cube);
    uint64_t store = 0;
    for (size_t vec : {size_t(0), size_t(24)})
    {
        const uint8_t* b = At<const uint8_t*>(probe, off_Store + vec);
        const uint8_t* e = At<const uint8_t*>(probe, off_Store + vec + 8);
        for (const uint8_t* blk = b; blk && blk + 24 <= e; blk += 24)
        {
            const uint8_t* data = At<const uint8_t*>(blk, 0);
            const int comp = At<int>(blk, 8), raw = At<int>(blk, 12), first = At<int>(blk, 16);
            store = Mix(store, Mix(Mix(comp, raw), first));
            if (data && comp > 0) store = Mix(store, Hash(data, size_t(comp)));
        }
    }
    parts[6] = store;
    parts[7] = HashVec(probe, off_Store + 96);   // +1600
    uint64_t h = 0;
    for (int i = 0; i < 8; ++i) h = Mix(h, parts[i]);
    return h;
}

std::mutex g_diffLock;
std::vector<uint8_t> g_changedUnion(kProbeBytes / 8, 0);
std::atomic<int> g_diffLogged{0};

void LogDiff(int index, const uint8_t* before, const uint8_t* after)
{
    std::string ranges;
    int start = -1;
    std::lock_guard<std::mutex> lk(g_diffLock);
    for (size_t w = 0; w <= kProbeBytes / 8; ++w)
    {
        const bool changed = w < kProbeBytes / 8 && std::memcmp(before + w * 8, after + w * 8, 8) != 0;
        if (changed) g_changedUnion[w] = 1;
        if (changed && start < 0) start = int(w);
        if (!changed && start >= 0)
        {
            char r[32];
            snprintf(r, sizeof r, " %d-%d", start * 8, int(w) * 8 - 1);
            ranges += r;
            start = -1;
        }
    }
    if (g_diffLogged.fetch_add(1) < 3) Log("bake: trace diag probe %d changed bytes:%s", index, ranges.c_str());
}

std::string UnionRanges()
{
    std::lock_guard<std::mutex> lk(g_diffLock);
    std::string ranges;
    int start = -1;
    for (size_t w = 0; w <= g_changedUnion.size(); ++w)
    {
        const bool c = w < g_changedUnion.size() && g_changedUnion[w];
        if (c && start < 0) start = int(w);
        if (!c && start >= 0) { char r[32]; snprintf(r, sizeof r, " %d-%d", start * 8, int(w) * 8 - 1); ranges += r; start = -1; }
    }
    return ranges;
}

// ---- Radiant functions the restore uses ----
using ProbeFn = void(__fastcall*)(uint8_t*);
using BlockResizeFn = uint64_t(__fastcall*)(void* vec, uint64_t n);
using MallocFn = void*(__fastcall*)(size_t);
using FreeFn = void(__fastcall*)(void*);
using Lz4CompressFn = int(__fastcall*)(const char* src, char* dst, int size);
using Lz4DecompressFn = int(__fastcall*)(const char* src, char* dst, int compressed, int maxOut);
ProbeFn g_rayParams = nullptr, g_storeClear = nullptr;
BlockResizeFn g_blockResize = nullptr;
MallocFn g_malloc = nullptr, g_blockMalloc = nullptr;
FreeFn g_free = nullptr;
Lz4CompressFn g_lz4 = nullptr;
Lz4DecompressFn g_unlz4 = nullptr;


// The guard's rays: from kGuardVoxels voxels spread over the grid along 8 fixed diagonals, against the bake's scene and
// the probe's extra scene. Same origins, directions and triangles give the same hit distances bit for bit.
const int kGuardVoxels = 64, kGuardDirs = 8;
struct Sample { float org[3]; uint32_t dir; float tMain, tExtra; };
static_assert(sizeof(Sample) == 24, "sample layout");
const float kDiag = 0.57735026f;
const float kDirs[kGuardDirs][3] = {{kDiag, kDiag, kDiag}, {-kDiag, kDiag, kDiag}, {kDiag, -kDiag, kDiag}, {-kDiag, -kDiag, kDiag},
                                    {kDiag, kDiag, -kDiag}, {-kDiag, kDiag, -kDiag}, {kDiag, -kDiag, -kDiag}, {-kDiag, -kDiag, -kDiag}};

void Shoot(void* rtc, Sample* s, size_t n, bool extra)
{
    for (size_t i = 0; i < n; i += 4)
    {
        Ray4 r{};
        alignas(16) int valid[4] = {0, 0, 0, 0};
        for (int l = 0; l < 4; ++l)
        {
            r.mask[l] = -1; r.geomID[l] = -1; r.primID[l] = -1; r.instID[l] = -1;
            r.tfar[l] = 1e30f;
            if (i + l >= n) continue;
            const Sample& x = s[i + l];
            valid[l] = -1;
            r.orgx[l] = x.org[0]; r.orgy[l] = x.org[1]; r.orgz[l] = x.org[2];
            r.dirx[l] = kDirs[x.dir][0]; r.diry[l] = kDirs[x.dir][1]; r.dirz[l] = kDirs[x.dir][2];
        }
        if (rtc) g_intersect4(valid, rtc, r);
        for (int l = 0; l < 4 && i + l < n; ++l)
            (extra ? s[i + l].tExtra : s[i + l].tMain) = r.geomID[l] == -1 ? -1.0f : r.tfar[l];
    }
}

void* RtcOf(const uint8_t* sceneObj) { return sceneObj ? At<void*>(sceneObj, 0) : nullptr; }

void MakeSamples(const uint8_t* probe, std::vector<Sample>& out)
{
    out.clear();
    const uint8_t* pb = At<const uint8_t*>(probe, off_Pos);
    const uint8_t* pe = At<const uint8_t*>(probe, off_Pos + 8);
    const size_t n = pb && pe > pb ? size_t(pe - pb) / 12 : 0;
    if (!n) return;
    const size_t voxels = n < size_t(kGuardVoxels) ? n : size_t(kGuardVoxels);
    for (size_t i = 0; i < voxels; ++i)
    {
        const size_t v = (i * n) / voxels + (n / voxels) / 2;
        for (int d = 0; d < kGuardDirs; ++d)
        {
            Sample s{};
            std::memcpy(s.org, pb + 12 * (v < n ? v : n - 1), 12);
            s.dir = uint32_t(d);
            out.push_back(s);
        }
    }
}

// ---- cache files ----
const uint32_t kMagic = 0x43545242;   // "BRTC"
const uint32_t kVersion = 2;
struct Header
{
    uint32_t magic, version;
    uint64_t key, outHash;
    uint32_t voxels, rays;
    int32_t quality;
    uint32_t grid, blocks, samples;
    uint64_t payloadBytes, payloadHash;
    uint64_t parts[8];   // OutputHash parts, for the restore check's log
};
static_assert(sizeof(Header) == 128, "header layout");
const size_t kVecOffs[5] = {off_Flags, off_Ref, off_Pos, off_AO, off_Cube};
const size_t kVecElem[5] = {8, 12, 12, 4, 12};
const size_t kVecPer[5] = {1, 1, 1, 6, 6};   // elements per voxel
const size_t kChunk = 1 << 20;

std::wstring FilePath(uint64_t key)
{
    wchar_t name[40];
    swprintf(name, 40, L"\\%016llx.bth", (unsigned long long)key);
    return g_dir + name;
}

void Put(std::vector<uint8_t>& b, const void* p, size_t n) { b.insert(b.end(), static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + n); }
template <class T> void PutV(std::vector<uint8_t>& b, T v) { Put(b, &v, sizeof v); }

void PutLz4(std::vector<uint8_t>& b, const uint8_t* data, size_t bytes)
{
    PutV<uint64_t>(b, bytes);
    std::vector<char> tmp(kChunk + kChunk / 255 + 64);
    for (size_t off = 0; off < bytes; off += kChunk)
    {
        const int raw = int(bytes - off < kChunk ? bytes - off : kChunk);
        const int comp = g_lz4(reinterpret_cast<const char*>(data + off), tmp.data(), raw);
        if (comp <= 0 || comp >= raw) { PutV<int32_t>(b, raw); PutV<int32_t>(b, 0); Put(b, data + off, size_t(raw)); }
        else { PutV<int32_t>(b, raw); PutV<int32_t>(b, comp); Put(b, tmp.data(), size_t(comp)); }
    }
}

struct Reader
{
    const uint8_t* p;
    const uint8_t* e;
    bool ok = true;
    bool Get(void* dst, size_t n)
    {
        if (!ok || size_t(e - p) < n) return ok = false;
        std::memcpy(dst, p, n); p += n;
        return true;
    }
    template <class T> T V() { T v{}; Get(&v, sizeof v); return v; }
    const uint8_t* Skip(size_t n)
    {
        if (!ok || size_t(e - p) < n) { ok = false; return nullptr; }
        const uint8_t* r = p; p += n;
        return r;
    }
};

bool GetLz4(Reader& r, std::vector<uint8_t>& out)
{
    const uint64_t bytes = r.V<uint64_t>();
    if (!r.ok || bytes > (uint64_t(1) << 34)) return false;
    out.resize(size_t(bytes));
    for (size_t off = 0; off < bytes; )
    {
        const int raw = r.V<int32_t>(), comp = r.V<int32_t>();
        if (!r.ok || raw <= 0 || size_t(raw) > kChunk || off + size_t(raw) > bytes) return false;
        if (comp == 0) { if (!r.Get(out.data() + off, size_t(raw))) return false; }
        else
        {
            const uint8_t* src = r.Skip(size_t(comp));
            if (!src || g_unlz4(reinterpret_cast<const char*>(src), reinterpret_cast<char*>(out.data() + off), comp, raw) != raw) return false;
        }
        off += size_t(raw);
    }
    return true;
}

struct Snapshot
{
    Header h{};
    std::vector<uint8_t> vec[5];
    struct Block { int32_t comp, raw, first; const uint8_t* data; };
    std::vector<Block> blocks[2];
    std::vector<Sample> samples;
    std::vector<uint8_t> file;   // backing store for the block data
};

uint64_t g_bytesSaved = 0, g_bytesLoaded = 0;

const unsigned kUnusedDays = 30;
std::mutex g_roomLock;
uint64_t g_folderBytes = 0, g_bakeStart = 0;   // both under g_roomLock
std::atomic<bool> g_full{false};               // no room left for this bake's files

struct CacheFile { std::wstring name; uint64_t size, time; };

// The cache files, longest unused first (a load stamps its file's write time)
std::vector<CacheFile> ListCache(bool dropTemp)
{
    std::vector<CacheFile> files;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((g_dir + L"\\*.bth*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return files;
    do
    {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        const std::wstring name = fd.cFileName;
        if (name.size() > 4 && name.compare(name.size() - 4, 4, L".tmp") == 0)
        {
            if (dropTemp) DeleteFileW((g_dir + L"\\" + name).c_str());
            continue;
        }
        files.push_back({name, (uint64_t(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow,
                         (uint64_t(fd.ftLastWriteTime.dwHighDateTime) << 32) | fd.ftLastWriteTime.dwLowDateTime});
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    std::sort(files.begin(), files.end(), [](const CacheFile& a, const CacheFile& b) { return a.time < b.time; });
    return files;
}

// Reserves room for a file. Over the cap, files this bake has not used make way, but only when that is enough for the new one.
// When the bake's own files fill the folder the rest is not saved: evicting those would leave the next bake with nothing to load.
bool Reserve(uint64_t need)
{
    std::lock_guard<std::mutex> lk(g_roomLock);
    const uint64_t cap = diskcap::CacheCap(g_dir, g_capMB << 20, g_folderBytes);
    if (g_folderBytes + need > cap)
    {
        const std::vector<CacheFile> files = ListCache(false);
        uint64_t evictable = 0;
        for (const CacheFile& f : files) if (f.time < g_bakeStart) evictable += f.size;
        if (g_folderBytes - std::min(g_folderBytes, evictable) + need > cap)
        {
            if (!evictable && g_folderBytes > cap - cap / 10 && !g_full.exchange(true))
                Log("bake: trace cache: full at %llu MB, the rest of this bake is not saved", (unsigned long long)(g_folderBytes >> 20));
            return false;
        }
        for (const CacheFile& f : files)
        {
            if (g_folderBytes + need <= cap - cap / 5 || f.time >= g_bakeStart) break;
            if (DeleteFileW((g_dir + L"\\" + f.name).c_str())) g_folderBytes -= std::min(g_folderBytes, f.size);
        }
        if (g_folderBytes + need > cap) return false;
    }
    g_folderBytes += need;
    return true;
}
void Release(uint64_t bytes) { std::lock_guard<std::mutex> lk(g_roomLock); g_folderBytes -= std::min(g_folderBytes, bytes); }
std::mutex g_statLock;
double g_msTraced = 0, g_msLoaded = 0;

bool Save(uint8_t* probe, uint64_t key, uint64_t outHash, const uint64_t parts[8], int quality, bool grid, const uint8_t* sceneObj)
{
    std::vector<uint8_t> payload;
    const uint32_t voxels = At<uint32_t>(probe, off_Voxels);
    for (int i = 0; i < 5; ++i)
    {
        const uint8_t* b = At<const uint8_t*>(probe, kVecOffs[i]);
        const uint8_t* e = At<const uint8_t*>(probe, kVecOffs[i] + 8);
        const size_t bytes = b && e > b ? size_t(e - b) : 0;
        if (i == 3 && grid) { PutV<uint64_t>(payload, 0); continue; }   // grids keep whatever AO they had
        if (bytes != size_t(voxels) * kVecElem[i] * kVecPer[i]) return false;
        PutLz4(payload, b, bytes);
    }
    uint32_t blocks = 0;
    for (size_t vec : {size_t(0), size_t(24)})
    {
        const uint8_t* b = At<const uint8_t*>(probe, off_Store + vec);
        const uint8_t* e = At<const uint8_t*>(probe, off_Store + vec + 8);
        const uint32_t n = b && e > b ? uint32_t(size_t(e - b) / 24) : 0;
        if (vec == 0) blocks = n;
        else if (n != blocks) return false;
        for (uint32_t k = 0; k < n; ++k)
        {
            const uint8_t* blk = b + 24 * size_t(k);
            const int32_t comp = At<int32_t>(blk, 8), raw = At<int32_t>(blk, 12), first = At<int32_t>(blk, 16);
            const uint8_t* data = At<const uint8_t*>(blk, 0);
            if (comp <= 0 || !data) return false;
            PutV(payload, comp); PutV(payload, raw); PutV(payload, first);
            Put(payload, data, size_t(comp));
        }
    }
    std::vector<Sample> samples;
    MakeSamples(probe, samples);
    Shoot(RtcOf(sceneObj), samples.data(), samples.size(), false);
    Shoot(RtcOf(At<const uint8_t*>(probe, off_ExtraScene)), samples.data(), samples.size(), true);
    if (!samples.empty()) Put(payload, samples.data(), samples.size() * sizeof(Sample));

    Header h{};
    h.magic = kMagic; h.version = kVersion; h.key = key; h.outHash = outHash;
    h.voxels = voxels; h.rays = At<uint32_t>(probe, off_Rays); h.quality = quality; h.grid = grid ? 1 : 0;
    h.blocks = blocks; h.samples = uint32_t(samples.size());
    h.payloadBytes = payload.size(); h.payloadHash = Hash(payload.data(), payload.size(), key);
    std::memcpy(h.parts, parts, sizeof h.parts);

    CreateDirectoryW(g_dir.c_str(), nullptr);
    const uint64_t bytes = sizeof h + payload.size();
    if (!Reserve(bytes)) return false;
    const std::wstring path = FilePath(key), tmp = path + L".tmp";
    HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) { Release(bytes); return false; }
    DWORD w1 = 0, w2 = 0;
    const bool ok = WriteFile(f, &h, sizeof h, &w1, nullptr) && w1 == sizeof h &&
                    WriteFile(f, payload.data(), DWORD(payload.size()), &w2, nullptr) && w2 == payload.size();
    CloseHandle(f);
    if (!ok || !MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) { DeleteFileW(tmp.c_str()); Release(bytes); return false; }
    std::lock_guard<std::mutex> lk(g_statLock);
    g_bytesSaved += bytes;
    return true;
}

// Reads and checks a cache file, the snapshot's block pointers point into snap.file.
bool Load(uint64_t key, Snapshot& snap)
{
    const std::wstring path = FilePath(key);
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ | FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    bool ok = GetFileSizeEx(f, &size) && size.QuadPart >= LONGLONG(sizeof(Header)) && size.QuadPart < (LONGLONG(1) << 32);
    if (ok)
    {
        snap.file.resize(size_t(size.QuadPart));
        DWORD got = 0;
        ok = ReadFile(f, snap.file.data(), DWORD(snap.file.size()), &got, nullptr) && got == snap.file.size();
    }
    if (ok)
    {
        FILETIME now;   // last use, for the size cap's oldest-first pruning
        GetSystemTimeAsFileTime(&now);
        SetFileTime(f, nullptr, nullptr, &now);
    }
    CloseHandle(f);
    if (!ok) return false;
    std::memcpy(&snap.h, snap.file.data(), sizeof(Header));
    const Header& h = snap.h;
    if (h.magic != kMagic || h.version != kVersion || h.key != key || h.payloadBytes != snap.file.size() - sizeof(Header)) return false;
    const uint8_t* payload = snap.file.data() + sizeof(Header);
    if (Hash(payload, size_t(h.payloadBytes), key) != h.payloadHash) return false;
    Reader r{payload, payload + h.payloadBytes};
    for (int i = 0; i < 5; ++i)
    {
        if (i == 3 && h.grid) { if (r.V<uint64_t>() != 0) return false; continue; }
        if (!GetLz4(r, snap.vec[i]) || snap.vec[i].size() != size_t(h.voxels) * kVecElem[i] * kVecPer[i]) return false;
    }
    for (int s = 0; s < 2; ++s)
    {
        snap.blocks[s].resize(h.blocks);
        for (Snapshot::Block& b : snap.blocks[s])
        {
            b.comp = r.V<int32_t>(); b.raw = r.V<int32_t>(); b.first = r.V<int32_t>();
            if (!r.ok || b.comp <= 0) return false;
            b.data = r.Skip(size_t(b.comp));
            if (!b.data) return false;
        }
    }
    snap.samples.resize(h.samples);
    if (h.samples && !r.Get(snap.samples.data(), h.samples * sizeof(Sample))) return false;
    return r.ok && r.p == r.e;
}

// The guard: saved rays must hit at the same distances in today's scenes. Radiant rebuilds the BVH every run, which
// moves a hit by an ulp or two, so distances match within 1e-5 relative and at most kGuardSlack rays may differ.
const int kGuardSlack = 2;
bool SameHit(float a, float b)
{
    if ((a < 0) != (b < 0)) return false;
    if (a < 0) return true;
    return std::fabs(a - b) <= 1e-5f * std::max(1.0f, std::fabs(a));
}
int GuardMismatches(const Snapshot& snap, const uint8_t* sceneObj, const uint8_t* probe, std::string* detail = nullptr)
{
    std::vector<Sample> now = snap.samples;
    Shoot(RtcOf(sceneObj), now.data(), now.size(), false);
    Shoot(RtcOf(At<const uint8_t*>(probe, off_ExtraScene)), now.data(), now.size(), true);
    int bad = 0;
    for (size_t i = 0; i < now.size(); ++i)
        if (!SameHit(now[i].tMain, snap.samples[i].tMain) || !SameHit(now[i].tExtra, snap.samples[i].tExtra))
        {
            if (detail && bad < 6)
            {
                char b[96];
                snprintf(b, sizeof b, " [%zu: %.9g/%.9g %.9g/%.9g]", i, snap.samples[i].tMain, now[i].tMain, snap.samples[i].tExtra, now[i].tExtra);
                *detail += b;
            }
            ++bad;
        }
    return bad;
}

bool AssignVec(uint8_t* probe, size_t off, const std::vector<uint8_t>& data)
{
    uint8_t** v = reinterpret_cast<uint8_t**>(probe + off);   // {first, last, end}
    const size_t bytes = data.size();
    if (!v[0] || size_t(v[2] - v[0]) < bytes)
    {
        uint8_t* p = static_cast<uint8_t*>(g_malloc(bytes ? bytes : 16));
        if (!p) return false;
        if (v[0]) g_free(v[0]);
        v[0] = p;
        v[2] = p + bytes;
    }
    if (bytes) std::memcpy(v[0], data.data(), bytes);
    v[1] = v[0] + bytes;
    return true;
}

// Puts the probe in the state the trace pass leaves it in (see the file comment for what the pass writes).
bool Restore(uint8_t* probe, int quality, bool grid, const Snapshot& snap)
{
    *reinterpret_cast<int*>(probe + off_Quality) = quality;   // the pass sets it first: the ray count derives from it
    g_rayParams(probe);
    if (At<uint32_t>(probe, 10176) != snap.h.rays) return false;
    uint8_t* store = probe + off_Store;
    g_storeClear(store);
    *reinterpret_cast<uint32_t*>(probe + off_Rays) = snap.h.rays;
    *reinterpret_cast<uint32_t*>(probe + off_Voxels) = snap.h.voxels;
    *(probe + off_StoreEmpty) = 0;
    for (int i = 0; i < 5; ++i)
    {
        if (i == 3 && grid) continue;
        if (!AssignVec(probe, kVecOffs[i], snap.vec[i])) return false;
    }
    for (int s = 0; s < 2; ++s)
    {
        void* vec = store + 24 * s;
        g_blockResize(vec, snap.h.blocks);
        uint8_t* b = At<uint8_t*>(store, 24 * s);
        const uint8_t* e = At<uint8_t*>(store, 24 * s + 8);
        if (size_t(e - b) != size_t(snap.h.blocks) * 24) return false;
        for (uint32_t k = 0; k < snap.h.blocks; ++k)
        {
            const Snapshot::Block& src = snap.blocks[s][k];
            uint8_t* blk = b + 24 * size_t(k);
            void* data = g_blockMalloc(size_t(src.comp));
            if (!data) return false;
            std::memcpy(data, src.data, size_t(src.comp));
            *reinterpret_cast<void**>(blk) = data;
            *reinterpret_cast<int32_t*>(blk + 8) = src.comp;
            *reinterpret_cast<int32_t*>(blk + 12) = src.raw;
            *reinterpret_cast<int32_t*>(blk + 16) = src.first;
        }
    }
    *(probe + off_StoreEmpty) = snap.h.blocks == 0 ? 1 : 0;
    return true;
}

// ---- the trace pass ----
using TracePassFn = int64_t(__fastcall*)(uint8_t* probe, uint8_t** scene, int quality, char grid, int* debugVoxel, char freeSpace);
TracePassFn o_TracePass = nullptr;

struct Key
{
    uint64_t value = 0;
    uint64_t scene = 0, extra = 0;
    uint64_t place = 0;   // everything but the scenes
    bool usable = false;
};

Key MakeKey(uint8_t* probe, const uint8_t* sceneObj, int quality, char grid, const int* debugVoxel, char freeSpace)
{
    Key k;
    k.scene = sceneObj ? SceneFp(sceneObj) : 0;
    k.extra = SceneFp(At<const uint8_t*>(probe, off_ExtraScene));
    uint64_t h = Mix(0x7ACEC0DE0000ULL + kVersion, Hash(probe, 120));   // placement, rotation, bounds, dims, spacing
    h = Mix(h, Mix(Mix(uint64_t(uint32_t(quality)), uint8_t(grid)), uint8_t(freeSpace)));
    h = Mix(h, At<uint8_t>(probe, 363));
    if (debugVoxel) h = Mix(h, Hash(debugVoxel, 12));
    if (const uint32_t salt = br::bakell::KeySalt(quality)) h = Mix(h, salt);   // the draft tier's ray count and direction sets
    k.place = h;
    h = Mix(Mix(h, k.scene), k.extra);
    k.value = h;
    k.usable = k.scene && k.extra;
    return k;
}

// The distances and flags of one hit store, block data in place
struct StoreView { std::vector<uint8_t> raw[2]; bool ok = true; };
void Unpack(StoreView& v, int s, const uint8_t* data, int32_t comp, int32_t raw)
{
    if (!v.ok || raw <= 0 || comp <= 0) { v.ok = false; return; }
    const size_t at = v.raw[s].size();
    v.raw[s].resize(at + size_t(raw));
    if (g_unlz4(reinterpret_cast<const char*>(data), reinterpret_cast<char*>(v.raw[s].data() + at), comp, raw) != raw) v.ok = false;
}
struct RayStats { uint64_t voxels = 0, rays = 0, off = 0; };
// Rays of voxels both traces put at the same place: how many end elsewhere now (more than one step of the 16-bit distance)
RayStats CompareRays(const uint8_t* probe, const Snapshot& snap)
{
    RayStats st;
    StoreView was, now;
    for (int s = 0; s < 2; ++s)
    {
        for (const Snapshot::Block& b : snap.blocks[s]) Unpack(was, s, b.data, b.comp, b.raw);
        const uint8_t *b = At<const uint8_t*>(probe, off_Store + 24 * size_t(s)), *e = At<const uint8_t*>(probe, off_Store + 24 * size_t(s) + 8);
        for (; b && b + 24 <= e; b += 24) Unpack(now, s, At<const uint8_t*>(b, 0), At<int32_t>(b, 8), At<int32_t>(b, 12));
    }
    const uint32_t rays = snap.h.rays, voxels = snap.h.voxels;
    const uint8_t* flags = At<const uint8_t*>(probe, off_Flags);
    const uint8_t* pos = At<const uint8_t*>(probe, off_Pos);
    if (!was.ok || !now.ok || !flags || !pos || At<uint32_t>(probe, off_Rays) != rays) return st;
    size_t i = 0, j = 0;   // traced voxels so far in each store
    for (uint32_t v = 0; v < voxels; ++v)
    {
        const bool a = At<uint64_t>(snap.vec[0].data(), 8 * size_t(v)) >> 40 & 1, b = At<uint64_t>(flags, 8 * size_t(v)) >> 40 & 1;
        const size_t x = i * rays * 2, y = j * rays * 2;
        i += a; j += b;
        if (!a || !b || std::memcmp(snap.vec[2].data() + 12 * size_t(v), pos + 12 * size_t(v), 12)) continue;
        if (was.raw[1].size() < x + rays * 2 || now.raw[1].size() < y + rays * 2 || was.raw[0].size() < x + rays * 2 || now.raw[0].size() < y + rays * 2) return st;
        ++st.voxels; st.rays += rays;
        for (uint32_t k = 0; k < rays; ++k)
        {
            const int d0 = At<uint16_t>(was.raw[1].data(), x + 2 * k), d1 = At<uint16_t>(now.raw[1].data(), y + 2 * k);
            const bool m0 = (At<uint16_t>(was.raw[0].data(), x + 2 * k) & 0x3000) == 0x3000, m1 = (At<uint16_t>(now.raw[0].data(), y + 2 * k) & 0x3000) == 0x3000;
            if (m0 != m1 || (!m0 && std::abs(d0 - d1) > 1)) ++st.off;
        }
    }
    return st;
}

struct VerifyStats { uint64_t flagsDiff = 0; double posMax = 0, aoMean = 0; int64_t storeCached = 0, storeFresh = 0; };
VerifyStats Compare(const uint8_t* probe, const Snapshot& snap, bool grid)
{
    VerifyStats s;
    const uint64_t* f = At<const uint64_t*>(probe, off_Flags);
    const uint64_t* c = reinterpret_cast<const uint64_t*>(snap.vec[0].data());
    for (uint32_t v = 0; v < snap.h.voxels; ++v) if (f[v] != c[v]) ++s.flagsDiff;
    const float* p = At<const float*>(probe, off_Pos);
    const float* q = reinterpret_cast<const float*>(snap.vec[2].data());
    for (size_t i = 0; i < size_t(snap.h.voxels) * 3; ++i) { const double d = std::fabs(double(p[i]) - q[i]); if (d > s.posMax) s.posMax = d; }
    if (!grid)
    {
        const float* a = At<const float*>(probe, off_AO);
        const float* b = reinterpret_cast<const float*>(snap.vec[3].data());
        double sum = 0;
        for (size_t i = 0; i < size_t(snap.h.voxels) * 6; ++i) sum += std::fabs(double(a[i]) - b[i]);
        s.aoMean = snap.h.voxels ? sum / (double(snap.h.voxels) * 6) : 0;
    }
    for (const Snapshot::Block& b : snap.blocks[0]) s.storeCached += b.comp;
    for (const uint8_t* b = At<const uint8_t*>(probe, off_Store), *e = At<const uint8_t*>(probe, off_Store + 8); b && b + 24 <= e; b += 24)
        s.storeFresh += At<int32_t>(b, 8);
    return s;
}

double Ms(LARGE_INTEGER a, LARGE_INTEGER b)
{
    LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
    return double(b.QuadPart - a.QuadPart) * 1000.0 / double(fq.QuadPart);
}

int64_t Diag(uint8_t* probe, uint8_t** scene, int quality, char grid, int* debugVoxel, char freeSpace, const Key& key)
{
    std::vector<uint8_t> before(kProbeBytes), after(kProbeBytes);
    const bool snap = SafeCopy(before.data(), probe, kProbeBytes);
    const int slot = At<int>(probe, off_Slot);
    const ULONGLONG t0 = GetTickCount64();
    const int64_t r = o_TracePass(probe, scene, quality, grid, debugVoxel, freeSpace);
    const ULONGLONG t1 = GetTickCount64();
    const int index = int(g_passes.load());
    if (snap && SafeCopy(after.data(), probe, kProbeBytes)) LogDiff(index, before.data(), after.data());
    uint64_t parts[8];
    const uint64_t out = OutputHash(probe, grid != 0, parts);
    Log("bake: trace diag probe %p dims %dx%dx%d q%d grid%d fs%d slot %d extra %p key %016llx%s scenefp %016llx extrafp %016llx out %016llx "
        "[%016llx %016llx %016llx %016llx %016llx %016llx %016llx %016llx] %llu ms",
        probe, At<int>(probe, off_Dims), At<int>(probe, off_Dims + 4), At<int>(probe, off_Dims + 8), quality, int(grid), int(freeSpace), slot,
        At<void*>(probe, off_ExtraScene), (unsigned long long)key.value, key.usable ? "" : " (unusable)",
        (unsigned long long)key.scene, (unsigned long long)key.extra, (unsigned long long)out,
        (unsigned long long)parts[0], (unsigned long long)parts[1], (unsigned long long)parts[2], (unsigned long long)parts[3],
        (unsigned long long)parts[4], (unsigned long long)parts[5], (unsigned long long)parts[6], (unsigned long long)parts[7],
        (unsigned long long)(t1 - t0));
    return r;
}

// probes whose current trace is in the cache: only their fix-up can be found again by a later bake
std::mutex g_keptLock;
std::unordered_set<const void*> g_kept;
void KeepTrace(const void* probe, bool kept)
{
    std::lock_guard<std::mutex> lk(g_keptLock);
    if (kept) g_kept.insert(probe);
    else g_kept.erase(probe);
}
bool TraceKept(const void* probe) { std::lock_guard<std::mutex> lk(g_keptLock); return g_kept.count(probe) != 0; }

// ---- reuse after an edit ----
std::mutex g_manLock;
std::unordered_map<uint64_t, std::shared_ptr<const Manifest>> g_manifests;   // by scene fingerprint
std::unordered_map<uint64_t, std::shared_ptr<const std::vector<br::bakereach::Box>>> g_changes;
std::atomic<uint64_t> g_reused{0}, g_touched{0};
std::atomic<int> g_noPartial{0};
const size_t kMaxChanges = 20000;

std::wstring SidePath(uint64_t key, wchar_t kind)
{
    wchar_t name[40];
    swprintf(name, 40, L"\\%016llx_%c.bth", (unsigned long long)key, kind);
    return g_dir + name;
}
void Touch(const std::wstring& path)
{
    HANDLE f = CreateFileW(path.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    FILETIME now; GetSystemTimeAsFileTime(&now);
    SetFileTime(f, nullptr, nullptr, &now);
    CloseHandle(f);
}
// payload: u32 magic, u32 version, u64 hash of the rest, the rest
bool WriteSide(const std::wstring& path, const std::vector<uint8_t>& body)
{
    std::vector<uint8_t> b;
    PutV(b, kMagic); PutV(b, kVersion); PutV(b, Hash(body.data(), body.size(), 0x51DE));
    b.insert(b.end(), body.begin(), body.end());
    WIN32_FILE_ATTRIBUTE_DATA was{};
    const uint64_t old = GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &was) ? was.nFileSizeLow : 0;
    if (!Reserve(b.size())) return false;
    const std::wstring tmp = path + L"." + std::to_wstring(GetCurrentThreadId()) + L".tmp";
    HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    DWORD w = 0;
    const bool ok = f != INVALID_HANDLE_VALUE && WriteFile(f, b.data(), DWORD(b.size()), &w, nullptr) && w == b.size();
    if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
    if (ok && MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) { Release(old); return true; }
    DeleteFileW(tmp.c_str());
    Release(b.size());
    return false;
}
bool ReadSide(const std::wstring& path, std::vector<uint8_t>& body)
{
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    std::vector<uint8_t> b;
    DWORD got = 0;
    bool ok = GetFileSizeEx(f, &size) && size.QuadPart > 16 && size.QuadPart < (LONGLONG(1) << 30);
    if (ok) { b.resize(size_t(size.QuadPart)); ok = ReadFile(f, b.data(), DWORD(b.size()), &got, nullptr) && got == b.size(); }
    CloseHandle(f);
    if (!ok || At<uint32_t>(b.data(), 0) != kMagic || At<uint32_t>(b.data(), 4) != kVersion) return false;
    body.assign(b.begin() + 16, b.end());
    return Hash(body.data(), body.size(), 0x51DE) == At<uint64_t>(b.data(), 8);
}

// The manifest of a scene of this bake, saved once so a later bake can compare against it
std::shared_ptr<const Manifest> SceneManifest(uint64_t fp, const uint8_t* obj)
{
    std::lock_guard<std::mutex> lk(g_manLock);
    auto it = g_manifests.find(fp);
    if (it != g_manifests.end()) return it->second;
    std::shared_ptr<const Manifest> m = BuildManifest(obj);
    const std::wstring path = SidePath(fp, L's');
    if (m && GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES)
    {
        std::vector<uint8_t> body;
        PutV(body, m->tag);
        PutLz4(body, reinterpret_cast<const uint8_t*>(m->pieces.data()), m->pieces.size() * sizeof(Piece));
        if (!WriteSide(path, body)) m = nullptr;
    }
    else if (m) Touch(path);
    return g_manifests[fp] = m;
}
std::shared_ptr<const Manifest> SavedManifest(uint64_t fp)
{
    std::lock_guard<std::mutex> lk(g_manLock);
    auto it = g_manifests.find(fp);
    if (it != g_manifests.end()) return it->second;
    auto m = std::make_shared<Manifest>();
    std::vector<uint8_t> body, raw;
    const std::wstring path = SidePath(fp, L's');
    bool ok = ReadSide(path, body);
    Reader r{body.data(), body.data() + body.size()};
    ok = ok && r.Get(&m->tag, 8) && GetLz4(r, raw) && raw.size() % sizeof(Piece) == 0;
    if (ok && !raw.empty()) { m->pieces.resize(raw.size() / sizeof(Piece)); std::memcpy(m->pieces.data(), raw.data(), raw.size()); }
    if (ok) Touch(path);
    return g_manifests[fp] = ok ? m : nullptr;
}
std::shared_ptr<const std::vector<br::bakereach::Box>> SceneChanges(uint64_t was, uint64_t now, const uint8_t* obj)
{
    const auto a = SavedManifest(was), b = SceneManifest(now, obj);
    if (!a || !b || a->tag != b->tag) return nullptr;
    const uint64_t pair = Mix(was, now);
    std::lock_guard<std::mutex> lk(g_manLock);
    auto it = g_changes.find(pair);
    if (it != g_changes.end()) return it->second;
    auto c = std::make_shared<const std::vector<br::bakereach::Box>>(Changed(*a, *b));
    if (!c->empty())
    {
        br::bakereach::Box u = c->front();
        for (const br::bakereach::Box& x : *c)
            for (int k = 0; k < 3; ++k) { u.lo[k] = std::min(u.lo[k], x.lo[k]); u.hi[k] = std::max(u.hi[k], x.hi[k]); }
        Log("bake: trace cache: %zu of %zu objects differ from the traced scene, inside (%.0f %.0f %.0f) (%.0f %.0f %.0f)", c->size(),
            b->pieces.size(), u.lo[0], u.lo[1], u.lo[2], u.hi[0], u.hi[1], u.hi[2]);
    }
    return g_changes[pair] = c;
}

struct LastTrace { uint64_t key = 0; bool touched = true; };
// The last saved trace at this placement, and whether today's scene differs anywhere its rays went
bool FindLastTrace(const uint8_t* probe, const uint8_t* sceneObj, const Key& key, LastTrace& last)
{
    std::vector<uint8_t> body, bits;
    const std::wstring path = SidePath(key.place, L'r');
    if (!ReadSide(path, body)) return false;
    Reader r{body.data(), body.data() + body.size()};
    uint64_t scene = 0, extra = 0;
    float center[3];
    if (!r.Get(&last.key, 8) || !r.Get(&scene, 8) || !r.Get(&extra, 8) || !r.Get(center, 12) || !GetLz4(r, bits) ||
        bits.size() != br::bakereach::Reach::Bytes()) return false;
    if (extra != key.extra) return last.touched = true;
    const auto changes = SceneChanges(scene, key.scene, sceneObj);
    if (!changes || changes->size() > kMaxChanges) return false;
    br::bakereach::Reach reach;
    reach.Reset(center);
    reach.CopyFrom(reinterpret_cast<const uint64_t*>(bits.data()));
    last.touched = false;
    for (const br::bakereach::Box& box : *changes)
        if (reach.Touches(box)) { last.touched = true; return true; }
    Touch(path);
    return true;
}
// Rays are given to a probe by the distance of their origin, so every voxel has to lie inside the radius
bool VoxelsInside(const uint8_t* probe, const float c[3], float radius)
{
    const float* p = At<const float*>(probe, off_Pos);
    const float* e = At<const float*>(probe, off_Pos + 8);
    for (; p && p + 3 <= e; p += 3)
    {
        if (p[0] == 0 && p[1] == 0 && p[2] == 0) continue;   // never placed
        const float d[3] = {p[0] - c[0], p[1] - c[1], p[2] - c[2]};
        if (!(d[0] * d[0] + d[1] * d[1] + d[2] * d[2] <= radius * radius)) return false;
    }
    return true;
}
void SaveReach(const br::bakereach::Reach& reach, float radius, const uint8_t* probe, const uint8_t* sceneObj, const Key& key)
{
    const bool open = reach.Open(), inside = VoxelsInside(probe, reach.Center(), radius);
    if (open || !inside) Log("bake: trace cache: probe %p not recorded (%s)", probe, open ? "a ray starts too far out" : "a voxel lies outside its radius");
    if (open || !inside || !SceneManifest(key.scene, sceneObj)) { ++g_noPartial; return; }
    std::vector<uint64_t> bits(br::bakereach::Reach::Bytes() / 8);
    reach.CopyTo(bits.data());
    // an empty grid would call every edit harmless
    if (std::all_of(bits.begin(), bits.end(), [](uint64_t w) { return !w; })) { ++g_noPartial; Log("bake: trace cache: probe %p not recorded (no rays seen)", probe); return; }
    std::vector<uint8_t> body;
    PutV(body, key.value); PutV(body, key.scene); PutV(body, key.extra);
    Put(body, reach.Center(), 12);
    PutLz4(body, reinterpret_cast<const uint8_t*>(bits.data()), bits.size() * 8);
    if (!WriteSide(SidePath(key.place, L'r'), body)) ++g_noPartial;
}

int64_t __fastcall hk_TracePass(uint8_t* probe, uint8_t** scene, int quality, char grid, int* debugVoxel, char freeSpace)
{
    if (probe) KeepTrace(probe, false);
    const int mode = g_mode.load(std::memory_order_relaxed);
    if (!mode || !probe) return o_TracePass(probe, scene, quality, grid, debugVoxel, freeSpace);
    ++g_passes;
    const uint8_t* sceneObj = scene ? *scene : nullptr;
    Key key;
    try { key = MakeKey(probe, sceneObj, quality, grid, debugVoxel, freeSpace); } catch (...) { key = Key{}; }
    if (mode == 3) return Diag(probe, scene, quality, grid, debugVoxel, freeSpace, key);

    if (MemoryLow())
    {
        // Too little free commit for a snapshot or a save payload: trace the probe the stock way, same result, slower.
        ++g_lowSkips;
        return o_TracePass(probe, scene, quality, grid, debugVoxel, freeSpace);
    }
    const int slot = At<int>(probe, off_Slot);
    if (!key.usable || (slot >= 0 && slot <= 3) || !g_intersect4)
    {
        // Unknown scene (hooks installed after it was built), or a render slot whose brush filter the rays honour.
        ++g_bypassed;
        return o_TracePass(probe, scene, quality, grid, debugVoxel, freeSpace);
    }
    LARGE_INTEGER t0, t1, t2;
    QueryPerformanceCounter(&t0);
    Snapshot snap;
    bool have = false;
    bool partial = false, touched = false;
    try
    {
        have = Load(key.value, snap);
        if (have && g_partial) Touch(SidePath(key.place, L'r'));
        LastTrace last;
        if (!have && g_partial && FindLastTrace(probe, sceneObj, key, last))
        {
            touched = last.touched;
            if (touched) ++g_touched;
            if (!touched || mode == 2) partial = have = Load(last.key, snap);
        }
        have = have && snap.h.quality == quality && snap.h.grid == uint32_t(grid ? 1 : 0);
    }
    catch (...) { have = false; }
    if (have && mode == 1)
    {
        std::string detail;
        const int bad = GuardMismatches(snap, sceneObj, probe, &detail);
        if (bad > kGuardSlack)
        {
            ++g_rejected;
            Log("bake: trace cache: probe %p key %016llx rejected, %d of %u guard rays hit differently:%s; tracing it", probe,
                (unsigned long long)key.value, bad, snap.h.samples, detail.c_str());
            if (!partial) DeleteFileW(FilePath(key.value).c_str());
        }
        else
        {
            bool ok = false;
            try { ok = Restore(probe, quality, grid != 0, snap); } catch (...) { ok = false; }
            uint64_t parts[8];
            if (ok && OutputHash(probe, grid != 0, parts) == snap.h.outHash)
            {
                QueryPerformanceCounter(&t1);
                ++g_hits;
                if (partial) ++g_reused;
                KeepTrace(probe, true);
                std::lock_guard<std::mutex> lk(g_statLock);
                g_bytesLoaded += snap.file.size();
                g_msLoaded += Ms(t0, t1);
                return 0;
            }
            ++g_restoreFailed;
            std::string which;
            for (int i = 0; i < 8; ++i) if (ok && parts[i] != snap.h.parts[i]) which += " " + std::to_string(i);
            Log("bake: trace cache: probe %p key %016llx dims %dx%dx%d grid %d restore check failed (%s%s), tracing it", probe,
                (unsigned long long)key.value, At<int>(probe, off_Dims), At<int>(probe, off_Dims + 4), At<int>(probe, off_Dims + 8), int(grid),
                ok ? "parts" : "restore", which.c_str());
        }
    }
    QueryPerformanceCounter(&t1);
    br::bakereach::Reach* reach = nullptr;
    float radius = 0;
    int rec = -1;
    if (g_partial && !g_full)
    {
        const float* f = reinterpret_cast<const float*>(probe);   // the volume reaches +48 and +60 to either side of the origin at +72
        for (int a = 0; a < 3; ++a) { const float h = std::max(std::fabs(f[12 + a]), std::fabs(f[15 + a])); radius += h * h; }
        radius = std::sqrt(radius) * 1.25f + 64.0f;
        try { reach = StartRecording(f + 18, RtcOf(sceneObj), radius, rec); } catch (...) {}
    }
    const int64_t r = o_TracePass(probe, scene, quality, grid, debugVoxel, freeSpace);
    if (reach) --g_recording;
    QueryPerformanceCounter(&t2);
    ++g_misses;
    {
        std::lock_guard<std::mutex> lk(g_statLock);
        g_msTraced += Ms(t1, t2);
    }
    try
    {
        uint64_t parts[8];
        const uint64_t out = OutputHash(probe, grid != 0, parts);
        if (have && mode == 2)
        {
            ++g_verified;
            const VerifyStats s = Compare(probe, snap, grid != 0);
            const RayStats rays = CompareRays(probe, snap);
            const int bad = GuardMismatches(snap, sceneObj, probe);
            if (bad > kGuardSlack) ++g_mismatches;
            Log("bake: trace verify%s probe %p dims %dx%dx%d: %s, guard %d/%u rays differ, flags differ on %llu of %u voxels, positions max %.3g, AO mean %.4g, store %lld vs %lld bytes, %llu of %llu rays end elsewhere",
                !partial ? "" : touched ? " (edit in reach)" : " (edit out of reach)", probe, At<int>(probe, off_Dims), At<int>(probe, off_Dims + 4), At<int>(probe, off_Dims + 8),
                out == snap.h.outHash ? "identical" : "differs", bad, snap.h.samples, (unsigned long long)s.flagsDiff, snap.h.voxels,
                s.posMax, s.aoMean, (long long)s.storeCached, (long long)s.storeFresh, (unsigned long long)rays.off, (unsigned long long)rays.rays);
        }
        else if (!g_full && Save(probe, key.value, out, parts, quality, grid != 0, sceneObj))
        {
            ++g_saved;
            KeepTrace(probe, true);
            if (reach) SaveReach(*reach, radius, probe, sceneObj, key);
        }
    }
    catch (...) {}
    if (reach) FreeRecording(rec);
    return r;
}

// ---- the hit fix-up ----
// Runs once per probe after the trace: the volume and detail level of every hit, then the hole fill of the AO.
struct Volume { const uint8_t* data; float m[9]; int pad; };   // Radiant's neighbour table entry
static_assert(sizeof(Volume) == 48, "volume entry");
struct VolumeTable { const Volume* first; const Volume* last; };
using FixupFn = void(__fastcall*)(uint8_t* probe, void* args, VolumeTable* volumes, int64_t a4, char grid);
using PackFn = void(__fastcall*)(uint8_t* store, uint8_t* flags);
FixupFn o_Fixup = nullptr;
PackFn o_Pack = nullptr;
void (*g_beforePack)(uint8_t* store) = nullptr;   // bake_probes.cpp
void Pack(uint8_t* store, uint8_t* flags) { if (g_beforePack) g_beforePack(store); o_Pack(store, flags); }
FreeFn g_blockFree = nullptr;
std::atomic<int> g_fixMode{0};   // 0 off, 1 on, 2 verify
std::atomic<uint64_t> g_fixHits{0}, g_fixMisses{0}, g_fixSaved{0}, g_fixVerified{0}, g_fixMismatches{0};
std::atomic<uint64_t> g_fixUsRun{0}, g_fixUsLoad{0};   // summed over the probes, microseconds

const size_t off_Volumes = 408, off_VolumeCount = 1008, off_Depth = 1928, off_Unused = 1600;
const uint32_t kFixMagic = 0x46485442, kFixVersion = 1;   // "BTHF"
struct FixHeader
{
    uint32_t magic, version;
    uint64_t key, payloadBytes, payloadHash;
    uint32_t voxels, blocks, marks, grid;
};
struct Fixed
{
    FixHeader h{};
    std::vector<uint8_t> flags, ao, file;
    std::vector<Snapshot::Block> blocks;
};
// the driver's hook leaves the rest of the work to the pack that follows it on the same thread
struct FixJob { uint8_t* probe = nullptr; uint64_t key = 0, depth = 0; bool grid = false, skipPack = false, verify = false; VolumeTable volumes{}; Fixed was; };
thread_local FixJob t_fix;

uint32_t VolumeMarks(const uint8_t* probe)
{
    uint32_t marks = 0;
    const int n = std::min(At<int>(probe, off_VolumeCount), 15);
    for (int i = 0; i < n; ++i) if (At<uint8_t>(probe, off_Volumes + 40 * size_t(i) + 8)) marks |= 1u << i;
    return marks;
}

uint64_t DepthHash(const uint8_t* data)
{
    uint64_t h = 0;
    for (size_t face = 0; face < 6; ++face) h = HashVec(data, off_Depth + 24 * face, h);
    return h;
}

// All depth cubes of a job, compared before and after the run: a cube that changed meanwhile is not saved.
uint64_t DepthState(const uint8_t* probe, const VolumeTable& volumes)
{
    uint64_t h = DepthHash(probe);
    for (const Volume* v = volumes.first; v != volumes.last; ++v) h = Mix(h, v->data ? DepthHash(v->data) : 0);
    return h;
}

// Everything the driver reads. The neighbours count by placement and depth cube, not by address.
uint64_t FixKey(const uint8_t* probe, const VolumeTable& volumes, bool grid, uint64_t depth)
{
    uint64_t parts[8];
    uint64_t h = Mix(0xF1C5B00000ULL + kFixVersion, OutputHash(probe, grid, parts));
    h = Mix(h, Hash(probe, 120));
    h = Mix(h, Mix(Mix(At<uint32_t>(probe, 1780), At<uint32_t>(probe, off_Quality)), Mix(grid, At<uint32_t>(probe, off_VolumeCount))));
    h = Mix(Mix(h, VolumeMarks(probe)), depth);
    if (const uint32_t salt = br::bakell::KeySalt(At<int>(probe, off_Quality))) h = Mix(h, salt);
    for (const Volume* v = volumes.first; v != volumes.last; ++v)
        h = v->data ? Mix(Mix(h, Hash(v->data, 12)), Hash(v->m, sizeof v->m)) : Mix(h, 0);
    return h ? h : 1;
}

std::wstring FixPath(uint64_t key)
{
    wchar_t name[40];
    swprintf(name, 40, L"\\%016llx_f.bth", (unsigned long long)key);
    return g_dir + name;
}

bool LoadFixed(uint64_t key, Fixed& fx)
{
    HANDLE f = CreateFileW(FixPath(key).c_str(), GENERIC_READ | FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    bool ok = GetFileSizeEx(f, &size) && size.QuadPart >= LONGLONG(sizeof(FixHeader)) && size.QuadPart < (LONGLONG(1) << 31);
    if (ok)
    {
        fx.file.resize(size_t(size.QuadPart));
        DWORD got = 0;
        ok = ReadFile(f, fx.file.data(), DWORD(fx.file.size()), &got, nullptr) && got == fx.file.size();
    }
    if (ok)
    {
        FILETIME now;
        GetSystemTimeAsFileTime(&now);
        SetFileTime(f, nullptr, nullptr, &now);
    }
    CloseHandle(f);
    if (!ok) return false;
    std::memcpy(&fx.h, fx.file.data(), sizeof fx.h);
    const FixHeader& h = fx.h;
    const uint8_t* payload = fx.file.data() + sizeof h;
    if (h.magic != kFixMagic || h.version != kFixVersion || h.key != key || h.payloadBytes != fx.file.size() - sizeof h ||
        Hash(payload, size_t(h.payloadBytes), key) != h.payloadHash) return false;
    Reader r{payload, payload + h.payloadBytes};
    if (!GetLz4(r, fx.flags) || fx.flags.size() != size_t(h.voxels) * 8) return false;
    if (!GetLz4(r, fx.ao) || fx.ao.size() != (h.grid ? 0 : size_t(h.voxels) * 24)) return false;
    if (h.blocks > (1u << 20)) return false;
    fx.blocks.resize(h.blocks);
    for (Snapshot::Block& b : fx.blocks)
    {
        b.comp = r.V<int32_t>(); b.raw = r.V<int32_t>(); b.first = r.V<int32_t>();
        if (!r.ok || b.comp <= 0 || !(b.data = r.Skip(size_t(b.comp)))) return false;
    }
    return r.ok && r.p == r.e;
}

// The state the driver and the pack leave, false (nothing changed) when the saved blocks do not line up with the probe's.
bool ApplyFixed(uint8_t* probe, const Fixed& fx)
{
    uint8_t* b = At<uint8_t*>(probe, off_Store);
    uint8_t* flags = At<uint8_t*>(probe, off_Flags);
    uint8_t* ao = At<uint8_t*>(probe, off_AO);
    if (fx.h.voxels != At<uint32_t>(probe, off_Voxels) || size_t(At<uint8_t*>(probe, off_Store + 8) - b) != fx.blocks.size() * 24 ||
        size_t(At<uint8_t*>(probe, off_Flags + 8) - flags) != fx.flags.size() ||
        (!fx.h.grid && size_t(At<uint8_t*>(probe, off_AO + 8) - ao) != fx.ao.size())) return false;
    for (size_t k = 0; k < fx.blocks.size(); ++k)
        if (At<int32_t>(b, 24 * k + 12) != fx.blocks[k].raw || At<int32_t>(b, 24 * k + 16) != fx.blocks[k].first) return false;
    std::vector<void*> fresh(fx.blocks.size(), nullptr);
    for (size_t k = 0; k < fresh.size(); ++k)
        if (!(fresh[k] = g_blockMalloc(size_t(fx.blocks[k].comp))))
        {
            for (void* p : fresh) if (p) g_blockFree(p);
            return false;
        }
    for (size_t k = 0; k < fresh.size(); ++k)
    {
        uint8_t* blk = b + 24 * k;
        std::memcpy(fresh[k], fx.blocks[k].data, size_t(fx.blocks[k].comp));
        g_blockFree(At<void*>(blk, 0));
        *reinterpret_cast<void**>(blk) = fresh[k];
        *reinterpret_cast<int32_t*>(blk + 8) = fx.blocks[k].comp;
    }
    std::memcpy(flags, fx.flags.data(), fx.flags.size());
    if (!fx.ao.empty()) std::memcpy(ao, fx.ao.data(), fx.ao.size());
    for (size_t i = 0; i < 15; ++i) if (fx.h.marks >> i & 1) *(probe + off_Volumes + 40 * i + 8) = 1;
    void** spare = reinterpret_cast<void**>(probe + off_Unused);
    if (spare[0]) g_free(spare[0]);
    spare[0] = spare[1] = spare[2] = nullptr;
    return true;
}

bool SameFixed(const uint8_t* probe, const Fixed& fx)
{
    const uint8_t* b = At<const uint8_t*>(probe, off_Store);
    if (VolumeMarks(probe) != fx.h.marks || size_t(At<const uint8_t*>(probe, off_Store + 8) - b) != fx.blocks.size() * 24 ||
        std::memcmp(At<const uint8_t*>(probe, off_Flags), fx.flags.data(), fx.flags.size()) ||
        (!fx.ao.empty() && std::memcmp(At<const uint8_t*>(probe, off_AO), fx.ao.data(), fx.ao.size()))) return false;
    for (size_t k = 0; k < fx.blocks.size(); ++k)
        if (At<int32_t>(b, 24 * k + 8) != fx.blocks[k].comp || std::memcmp(At<const void*>(b, 24 * k), fx.blocks[k].data, size_t(fx.blocks[k].comp))) return false;
    return true;
}

bool SaveFixed(const uint8_t* probe, uint64_t key, bool grid)
{
    const uint8_t* flags = At<const uint8_t*>(probe, off_Flags);
    const uint8_t* ao = At<const uint8_t*>(probe, off_AO);
    const uint8_t* b = At<const uint8_t*>(probe, off_Store);
    FixHeader h{};
    h.magic = kFixMagic; h.version = kFixVersion; h.key = key;
    h.voxels = At<uint32_t>(probe, off_Voxels); h.grid = grid ? 1 : 0; h.marks = VolumeMarks(probe);
    h.blocks = uint32_t(size_t(At<const uint8_t*>(probe, off_Store + 8) - b) / 24);
    if (size_t(At<const uint8_t*>(probe, off_Flags + 8) - flags) != size_t(h.voxels) * 8 ||
        (!grid && size_t(At<const uint8_t*>(probe, off_AO + 8) - ao) != size_t(h.voxels) * 24)) return false;
    std::vector<uint8_t> payload;
    PutLz4(payload, flags, size_t(h.voxels) * 8);
    if (grid) PutV<uint64_t>(payload, 0);
    else PutLz4(payload, ao, size_t(h.voxels) * 24);
    for (uint32_t k = 0; k < h.blocks; ++k)
    {
        const uint8_t* blk = b + 24 * size_t(k);
        const int32_t comp = At<int32_t>(blk, 8);
        if (comp <= 0 || !At<const void*>(blk, 0)) return false;
        PutV(payload, comp); PutV(payload, At<int32_t>(blk, 12)); PutV(payload, At<int32_t>(blk, 16));
        Put(payload, At<const void*>(blk, 0), size_t(comp));
    }
    h.payloadBytes = payload.size(); h.payloadHash = Hash(payload.data(), payload.size(), key);
    CreateDirectoryW(g_dir.c_str(), nullptr);
    const uint64_t bytes = sizeof h + payload.size();
    if (!Reserve(bytes)) return false;
    const std::wstring path = FixPath(key), tmp = path + L".tmp";
    HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) { Release(bytes); return false; }
    DWORD w1 = 0, w2 = 0;
    const bool ok = WriteFile(f, &h, sizeof h, &w1, nullptr) && w1 == sizeof h &&
                    WriteFile(f, payload.data(), DWORD(payload.size()), &w2, nullptr) && w2 == payload.size();
    CloseHandle(f);
    if (!ok || !MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) { DeleteFileW(tmp.c_str()); Release(bytes); return false; }
    return true;
}

uint64_t Us(const LARGE_INTEGER& a, const LARGE_INTEGER& b) { return uint64_t(Ms(a, b) * 1000.0); }

void __fastcall hk_Fixup(uint8_t* probe, void* args, VolumeTable* volumes, int64_t a4, char grid)
{
    FixJob& job = t_fix;
    job.probe = nullptr;
    LARGE_INTEGER t0, t1;
    QueryPerformanceCounter(&t0);
    const int mode = g_fixMode.load(std::memory_order_relaxed);
    if (mode && probe && volumes && !At<uint8_t>(probe, off_StoreEmpty) && TraceKept(probe) && !MemoryLow())
    {
        try
        {
            job.volumes = *volumes;
            job.grid = grid != 0;
            job.skipPack = false;
            job.depth = DepthState(probe, job.volumes);
            job.key = FixKey(probe, job.volumes, job.grid, job.depth);
            job.was = Fixed{};
            const bool have = LoadFixed(job.key, job.was);
            job.verify = have && mode == 2;
            if (have && mode == 1 && ApplyFixed(probe, job.was))
            {
                job.was = Fixed{};
                job.probe = probe;
                job.skipPack = true;
                ++g_fixHits;
                QueryPerformanceCounter(&t1);
                g_fixUsLoad += Us(t0, t1);
                return;
            }
            job.probe = probe;
        }
        catch (...) { job.probe = nullptr; }
    }
    QueryPerformanceCounter(&t0);
    o_Fixup(probe, args, volumes, a4, grid);
    QueryPerformanceCounter(&t1);
    g_fixUsRun += Us(t0, t1);
    ++g_fixMisses;
}

void __fastcall hk_Pack(uint8_t* store, uint8_t* flags)
{
    FixJob& job = t_fix;
    if (!job.probe || store != job.probe + off_Store) { Pack(store, flags); return; }
    if (job.skipPack) { job.probe = nullptr; return; }
    LARGE_INTEGER t0, t1;
    QueryPerformanceCounter(&t0);
    Pack(store, flags);
    QueryPerformanceCounter(&t1);
    g_fixUsRun += Us(t0, t1);
    try
    {
        if (job.verify)
        {
            ++g_fixVerified;
            if (!SameFixed(job.probe, job.was)) { ++g_fixMismatches; Log("bake: fix-up verify: probe %p key %016llx differs", job.probe, (unsigned long long)job.key); }
        }
        else if (!g_full && DepthState(job.probe, job.volumes) == job.depth && SaveFixed(job.probe, job.key, job.grid)) ++g_fixSaved;
    }
    catch (...) {}
    job.was = Fixed{};
    job.probe = nullptr;
}

bool InstallPack(const br::bakeguide::Env& env)
{
    if (o_Pack) return true;
    const auto pack = env.address(kPack);
    return pack && env.detour(pack, reinterpret_cast<void*>(&hk_Pack), reinterpret_cast<void**>(&o_Pack));
}
bool InstallFixup()
{
    if (o_Fixup) return true;
    g_blockFree = reinterpret_cast<FreeFn>(g_env.address(kBlockFree));
    const auto fixup = g_env.address(kFixup);
    return g_blockFree && fixup && InstallPack(g_env) && g_env.detour(fixup, reinterpret_cast<void*>(&hk_Fixup), reinterpret_cast<void**>(&o_Fixup));
}

const char* ModeName(int m) { return m == 1 ? "on" : m == 2 ? "verify" : m == 3 ? "diag" : "off"; }
int ParseMode(const std::string& v) { return v == "0" ? 0 : v == "verify" ? 2 : v == "diag" ? 3 : 1; }

bool g_installed = false;
bool Install()
{
    if (g_installed) return true;
    if (!g_env.address || !g_env.detour) return false;
    g_rayParams = reinterpret_cast<ProbeFn>(g_env.address(kRayParams));
    g_storeClear = reinterpret_cast<ProbeFn>(g_env.address(kStoreClear));
    g_blockResize = reinterpret_cast<BlockResizeFn>(g_env.address(kBlockResize));
    g_malloc = reinterpret_cast<MallocFn>(g_env.address(kMalloc));
    g_free = reinterpret_cast<FreeFn>(g_env.address(kFree));
    g_blockMalloc = reinterpret_cast<MallocFn>(g_env.address(kBlockMalloc));
    g_lz4 = reinterpret_cast<Lz4CompressFn>(g_env.address(kLz4));
    g_unlz4 = reinterpret_cast<Lz4DecompressFn>(g_env.address(kUnLz4));
    if (!g_rayParams || !g_storeClear || !g_blockResize || !g_malloc || !g_free || !g_blockMalloc || !g_lz4 || !g_unlz4) return false;
    if (!g_env.detour(g_env.address(kTracePass), reinterpret_cast<void*>(&hk_TracePass), reinterpret_cast<void**>(&o_TracePass)))
    {
        Log("bake: trace cache unavailable (trace pass hook failed)");
        return false;
    }
    if (!HookEmbree() &&
        !g_env.detour(g_env.address(kEmbreeLoad), reinterpret_cast<void*>(&hk_EmbreeLoad), reinterpret_cast<void**>(&o_EmbreeLoad)))
        Log("bake: trace cache: Embree load hook failed, every probe will be traced");
    g_installed = true;
    return true;
}

// Bake module start: files unused for kUnusedDays go, then the longest unused until the folder is under its cap
void Prune()
{
    std::lock_guard<std::mutex> lk(g_roomLock);
    const std::vector<CacheFile> files = ListCache(true);
    uint64_t total = 0, removed = 0, count = 0;
    for (const CacheFile& f : files) total += f.size;
    const uint64_t cap = diskcap::CacheCap(g_dir, g_capMB << 20, total), now = diskcap::Now();
    const uint64_t target = total > cap ? cap - cap / 5 : total;
    for (const CacheFile& f : files)
    {
        const bool unused = f.time < now && now - f.time > diskcap::Days(kUnusedDays);
        if (!unused && total <= target) break;
        if (DeleteFileW((g_dir + L"\\" + f.name).c_str())) { total -= f.size; removed += f.size; ++count; }
    }
    g_folderBytes = total;
    g_bakeStart = now;
    if (count) Log("bake: trace cache: pruned %llu files (%.0f MB), unused for %u days or over the %llu MB cap", (unsigned long long)count,
                   double(removed) / 1048576.0, kUnusedDays, (unsigned long long)(cap >> 20));
}
}

bool BeforePack(const br::bakeguide::Env& env, void (*fn)(uint8_t* store))
{
    if (!InstallPack(env)) return false;
    g_beforePack = fn;
    return true;
}

std::string Status()
{
    char buf[768];
    double msTraced, msLoaded; uint64_t saved, loaded;
    {
        std::lock_guard<std::mutex> lk(g_statLock);
        msTraced = g_msTraced; msLoaded = g_msLoaded; saved = g_bytesSaved; loaded = g_bytesLoaded;
    }
    snprintf(buf, sizeof buf,
             "trace cache %s%s: %llu probe traces, %llu loaded from the cache (%.1f s, %.0f MB), %llu traced (%.1f s), %llu saved (%.0f MB), "
             "%llu rejected by the guard rays, %llu restore failures, %llu bypassed, %llu skipped on low memory (floor %llu MB free commit), "
             "%llu verified (%llu guard mismatches)",
             ModeName(g_mode.load()), g_installed ? "" : " (unavailable)", (unsigned long long)g_passes.load(), (unsigned long long)g_hits.load(),
             msLoaded / 1000.0, double(loaded) / 1048576.0, (unsigned long long)g_misses.load(), msTraced / 1000.0,
             (unsigned long long)g_saved.load(), double(saved) / 1048576.0, (unsigned long long)g_rejected.load(),
             (unsigned long long)g_restoreFailed.load(), (unsigned long long)g_bypassed.load(), (unsigned long long)g_lowSkips.load(),
             (unsigned long long)(g_floorBytes >> 20), (unsigned long long)g_verified.load(), (unsigned long long)g_mismatches.load());
    std::string s = buf;
    snprintf(buf, sizeof buf, "; reuse after an edit %s: %llu probes out of its reach, %llu in reach, %d not recorded", g_partial ? "on" : "off",
             (unsigned long long)g_reused.load(), (unsigned long long)g_touched.load(), g_noPartial.load());
    s += buf;
    if (o_Pack)
    {
        snprintf(buf, sizeof buf, "; fix-up cache %s: %llu loaded (%.1f s), %llu run (%.1f s), %llu saved, %llu verified, %llu mismatches",
                 ModeName(g_fixMode.load()), (unsigned long long)g_fixHits.load(), double(g_fixUsLoad.load()) / 1e6,
                 (unsigned long long)g_fixMisses.load(), double(g_fixUsRun.load()) / 1e6, (unsigned long long)g_fixSaved.load(),
                 (unsigned long long)g_fixVerified.load(), (unsigned long long)g_fixMismatches.load());
        s += buf;
    }
    if (g_mode.load() == 3) s += "; changed probe bytes" + UnionRanges();
    return s;
}

void ClearStats()
{
    g_passes = 0; g_hits = 0; g_misses = 0; g_saved = 0; g_verified = 0; g_mismatches = 0; g_bypassed = 0; g_rejected = 0; g_restoreFailed = 0;
    g_lowSkips = 0; g_full = false; g_reused = 0; g_touched = 0; g_noPartial = 0;
    { std::lock_guard<std::mutex> man(g_manLock); g_manifests.clear(); g_changes.clear(); }
    g_fixHits = 0; g_fixMisses = 0; g_fixSaved = 0; g_fixVerified = 0; g_fixMismatches = 0; g_fixUsRun = 0; g_fixUsLoad = 0;
    { std::lock_guard<std::mutex> room(g_roomLock); g_bakeStart = diskcap::Now(); }
    std::lock_guard<std::mutex> lk(g_statLock);
    g_msTraced = 0; g_msLoaded = 0; g_bytesSaved = 0; g_bytesLoaded = 0;
}

void Setup(const br::bakeguide::Env& env, const std::wstring& cacheDir)
{
    g_env = env;
    g_dir = cacheDir;
    const int mode = ParseMode(env.get ? env.get("trace_cache", "1") : std::string("1"));
    const std::string cap = env.get ? env.get("trace_cache_mb", "4096") : std::string("4096");
    g_capMB = std::max<uint64_t>(64, std::strtoull(cap.c_str(), nullptr, 10));
    const int floorMb = env.get ? atoi(env.get("trace_min_free_mb", "3072").c_str()) : 3072;
    g_floorBytes = uint64_t(floorMb < 0 ? 0 : floorMb) << 20;
    g_partial = !env.get || env.get("trace_partial", "1") != "0";
    g_mode = mode && Install() ? mode : 0;
    const int fix = g_mode ? ParseMode(env.get ? env.get("fixup_cache", "1") : std::string("1")) : 0;
    g_fixMode = fix && InstallFixup() ? (fix == 2 ? 2 : 1) : 0;
    try { Prune(); } catch (...) {}
    Log("bake: %s", Status().c_str());
}

bool Command(const std::string& c, std::string& reply)
{
    if (c.rfind("bake tracecache", 0) != 0) return false;
    const std::string arg = c.size() > 16 ? c.substr(16) : "";
    if (arg == "0" || arg == "1" || arg == "verify" || arg == "diag")
    {
        const int mode = ParseMode(arg);
        if (mode && !Install()) { reply = "trace cache unavailable"; return true; }
        g_mode = mode;
        if (g_env.set) g_env.set("trace_cache", arg.c_str());
    }
    reply = Status();
    return true;
}
}
