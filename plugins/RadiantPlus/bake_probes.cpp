// Memory of the probes given back early, see bake_probes.h.
#include "bake_probes.h"
#include "bake_halfimages.h"
#include "bake_export.h"
#include "bake_tracecache.h"
#include <windows.h>
#include <intrin.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <new>
#include <string>
#include <unordered_map>
#include <vector>

namespace br::bakeprobes
{
namespace
{
using u32 = uint32_t; using u64 = uint64_t; using Byte = unsigned char;
br::bakeguide::Env g_env{};

void Log(const std::string& line) { if (g_env.log) g_env.log(line.c_str()); }
Byte* At(uintptr_t ida) { return static_cast<Byte*>(g_env.address(ida)); }
template <class T> T Read(const void* p, size_t o) { T v; memcpy(&v, static_cast<const Byte*>(p) + o, sizeof v); return v; }
struct Code { uintptr_t at; Byte bytes[12]; };
template <size_t N> bool Known(const Code (&list)[N])
{
    for (const Code& c : list) { const Byte* p = At(c.at); if (!p || memcmp(p, c.bytes, sizeof c.bytes)) return false; }
    return true;
}
template <class F> bool Hook(uintptr_t at, F* to, F** old) { return g_env.detour(At(at), reinterpret_cast<void*>(to), reinterpret_cast<void**>(old)); }

struct Table { Byte *begin, *end, *cap; };

// ---- the traced hits ----
// The job of a probe's first bounce packs its hits again and writes the new blocks' pointers over the old ones without freeing them.
// The old blocks are freed here first.
const uintptr_t kPack   = 0x141120450;   // void(store*, voxels*)
const uintptr_t kClear  = 0x1411202C0;   // void(store*): a new trace, or the end of the probe
const uintptr_t kBlockMalloc = 0x140B89520, kBlockFree = 0x140B89560;
const Code kHitCode[] = { { kPack, { 0x40, 0x53, 0x55, 0x48, 0x83, 0xEC, 0x68, 0x4C, 0x8B, 0x41, 0x38, 0x48 } }, { kClear, { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C, 0x24, 0x10, 0x48, 0x89 } }, { kBlockMalloc, { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B } }, { kBlockFree, { 0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x80, 0x3D, 0x14, 0xD4, 0x68, 0x04 } } };
struct Block { char* data; int packed, raw, first, pad; };
static_assert(sizeof(Block) == 24, "block layout");
void (__fastcall* o_Clear)(Byte*);
void* (__fastcall* g_blockMalloc)(size_t); void (__fastcall* g_blockFree)(void*);
bool g_hits = false;
std::atomic<u64> g_lost{0};
template <class F> void Blocks(Byte* store, F&& f)
{
    for (int s = 0; s < 2; ++s) for (Block *b = Read<Block*>(store, 24 * s), *e = Read<Block*>(store, 24 * s + 8); b != e; ++b) f(*b);
}
// Called by bake_tracecache.cpp, which owns the pack hook: never for blocks its cache has just put there.
void FreeLost(Byte* store) { Blocks(store, [](Block& b) { if (b.data) { g_lost += b.packed; g_blockFree(b.data); b.data = nullptr; } }); }
void DropPacked(Byte* probe);
void __fastcall hk_Clear(Byte* store) { DropPacked(store - 0x5E0); o_Clear(store); }

// ---- the probes' working arrays, in the Light step ----
// One entry a voxel each, and three sets of images (9 sizes of 6 faces). The export does not read them, and the Light step ends with it.
// In an open Radiant they stay: an edited light starts from them.
const size_t kProbes = 6664, kProbeSize = 112, kProbeData = 0x28;   // CCamWnd: vector of probes, each with its ProbeBakeData*
const struct { size_t at, size; } kArrays[] = { { 0x550, 72 }, { 0x6D8, 72 }, { 0x6B8, 24 }, { 0x688, 12 }, { 0x6A0, 12 }, { 0x5C8, 4 } };
const struct { size_t at, texel; } kImages[] = { { 0x11A8, 16 }, { 0x788, 4 }, { 0xC98, 4 } };
const uintptr_t kDelete = 0x140B894F0;
std::atomic<u64> g_freed{0}, g_freedImages{0}, g_strange{0};
// Radiant empties its list of probes when the bake is over, before the export: the list is kept here, each probe held by its shared pointer.
struct Held { Byte* data; long* use; };
std::vector<Held> g_probes; bool g_keepProbes = false;
void LetGo(long* use)                      // a shared pointer's counters: +8 its owners, +12 its watchers
{
    auto call = [&](int k) { (*reinterpret_cast<void(__fastcall***)(void*)>(use))[k](use); };
    if (InterlockedDecrement(use + 2)) return;
    call(0); if (!InterlockedDecrement(use + 3)) call(1);
}
void KeepProbes()
{
    Byte* cam = g_env.camWnd ? static_cast<Byte*>(g_env.camWnd()) : nullptr;
    if (!cam) return;
    Byte *p = Read<Byte*>(cam, kProbes), *e = Read<Byte*>(cam, kProbes + 8);
    if (p == e || size_t(e - p) / kProbeSize == g_probes.size()) return;
    std::vector<Held> now;
    for (; p != e; p += kProbeSize)
    {
        Held h{ Read<Byte*>(p, kProbeData), Read<long*>(p, kProbeData + 8) };
        if (!h.data || !h.use || reinterpret_cast<Byte*>(h.use) + 16 != h.data) { now.push_back({}); continue; }   // counters and probe are one block, or this is something else
        InterlockedIncrement(h.use + 2); now.push_back(h);
    }
    for (Held& h : g_probes) if (h.use) LetGo(h.use);
    g_probes.swap(now);
}

// ---- the same arrays, packed between the jobs ----
// Between two jobs an array keeps one bit a voxel, "not the same as the one before", and the entries of those voxels.
// Each job finds its arrays as the last one left them, byte for byte.
const uintptr_t kTraceCall = 0x140079181, kFinal = 0x1411830A0;   // a jump to the trace (0x1411237B0, which bake_tracecache.cpp hooks); the final pass, void(ctx*, char): probe at ctx+0x1E8
const uintptr_t kUpload = 0x1411823A0;                                 // void(volume*, probe*, char, final*, int): final light to a volume; final = probe + 0x488, may be null, light at final + 0xC8
const uintptr_t kBounceJob = 0x141134310;                              // void(ctx*): ctx's first field is the probe
const Code kPackCode[] = { { kTraceCall, { 0xE9, 0x2A, 0xA6, 0x0A, 0x01, 0xE9, 0x55, 0x21, 0xD0, 0x00, 0xE9, 0x70 } }, { kFinal, { 0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x8B } }, { kUpload, { 0x48, 0x8B, 0xC4, 0x4C, 0x89, 0x48, 0x20, 0x48, 0x89, 0x48, 0x08, 0x55 } }, { kBounceJob, { 0x48, 0x8B, 0xC4, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41 } } };
struct Packed { Byte* data; u64 count; };
struct PackedProbe { Packed a[6]; };
const int kFirstPacked = 1;                // not the final light (0x550): the smoothing between the bounces and the final pass skips a probe without it
std::mutex g_packLock; std::unordered_map<Byte*, PackedProbe> g_packed; bool g_pack = false;
bool g_editor = false; std::atomic<int> g_inside{0};
struct Inside { Inside() { ++g_inside; } ~Inside() { --g_inside; } };
std::atomic<u64> g_rawBytes{0}, g_packBytes{0}, g_packTicks{0}; std::atomic<unsigned> g_packs{0};
int64_t (__fastcall* o_Trace)(Byte*, void*, int, char, int*, char); int64_t (__fastcall* o_Final)(Byte*, char); int64_t (__fastcall* o_Bounce)(Byte**);
int64_t (__fastcall* o_Upload)(Byte*, void*, char, Byte*, int);

// No memory for 10 s: the Light step ends, an open Radiant gets the exception its own allocations throw in these jobs.
Byte* Room(u64 size)
{
    for (int tries = 0;; Sleep(200))
    {
        if (Byte* p = static_cast<Byte*>(g_blockMalloc(size))) return p;
        if (++tries < 50) continue;
        Log("bake: out of memory");
        if (g_editor) throw std::bad_alloc();
        TerminateProcess(GetCurrentProcess(), 3);
    }
}
// bare: the bounce light was let go, so Shutdown has to know the probe even when nothing was worth packing.
void PackArrays(Byte* probe, bool bare = false)
{
    if (!g_pack && !bare) return;
    const u64 t0 = __rdtsc(); PackedProbe k{}; u64 raw = 0, small = 0;
    if (g_pack) for (int i = kFirstPacked; i < 6; ++i)
    {
        Table t = Read<Table>(probe, kArrays[i].at); const size_t z = kArrays[i].size; const u64 bytes = t.end - t.begin, n = bytes / z;
        if (bytes < 65536 || t.cap != t.end || bytes % z) continue;
        u64 kept = 1; for (u64 v = 1; v < n; ++v) kept += memcmp(t.begin + v * z, t.begin + (v - 1) * z, z) != 0;
        const u64 bits = (n + 7) / 8, size = bits + kept * z;
        if (size > bytes / 8 * 7) continue;
        Byte* p = static_cast<Byte*>(g_blockMalloc(size));
        if (!p) continue;                  // the array stays as it is
        Byte* e = p + bits; memset(p, 0, bits);
        for (u64 v = 0; v < n; ++v) if (!v || memcmp(t.begin + v * z, t.begin + (v - 1) * z, z)) { p[v >> 3] |= Byte(1 << (v & 7)); memcpy(e, t.begin + v * z, z); e += z; }
        g_blockFree(t.begin); t = {}; memcpy(probe + kArrays[i].at, &t, sizeof t);
        k.a[i] = { p, n }; raw += bytes; small += size;
    }
    if (!raw && !bare) return;
    { std::lock_guard<std::mutex> l(g_packLock); g_packed[probe] = k; }
    g_rawBytes += raw; g_packBytes += small; g_packs += raw != 0; g_packTicks += __rdtsc() - t0;
}
bool TakePacked(Byte* probe, PackedProbe& k)
{
    std::lock_guard<std::mutex> l(g_packLock); auto i = g_packed.find(probe);
    if (i == g_packed.end()) return false;
    k = i->second; g_packed.erase(i); return true;
}
bool UnpackArrays(Byte* probe)
{
    const u64 t0 = __rdtsc(); PackedProbe k;
    if (!TakePacked(probe, k)) return false;
    for (int i = 0; i < 6; ++i) if (Byte* p = k.a[i].data)
    {
        const size_t z = kArrays[i].size; const u64 n = k.a[i].count; const Byte* e = p + (n + 7) / 8 - z; Byte* to = Room(n * z);
        for (u64 v = 0; v < n; ++v) { if (p[v >> 3] >> (v & 7) & 1) e += z; memcpy(to + v * z, e, z); }
        const Table t{ to, to + n * z, to + n * z }; memcpy(probe + kArrays[i].at, &t, sizeof t); g_blockFree(p);
    }
    g_packTicks += __rdtsc() - t0; return true;
}
void DropPacked(Byte* probe) { PackedProbe k; if (TakePacked(probe, k)) for (Packed& a : k.a) if (a.data) g_blockFree(a.data); }
int64_t __fastcall hk_Trace(Byte* p, void* b, int c, char d, int* e, char f) { Inside in; UnpackArrays(p); const int64_t r = o_Trace(p, b, c, d, e, f); PackArrays(p); return r; }
// The light of a bounce, all zeros when the last one was let go: the only array the jobs do not size themselves.
void NeedLight(Byte* p, size_t at = 0x6D8)
{
    if (Read<Byte*>(p, at)) return;
    const u64 bytes = u64(Read<u32>(p, 0x60)) * Read<u32>(p, 0x64) * Read<u32>(p, 0x68) * 72;
    if (!bytes) return;
    Byte* a = Room(bytes); memset(a, 0, bytes);
    const Table t{ a, a + bytes, a + bytes }; memcpy(p + at, &t, sizeof t);
}
int64_t __fastcall hk_Final(Byte* ctx, char b)
{
    Inside in; Byte* p = Read<Byte*>(ctx, 0x1E8);
    if (p) { UnpackArrays(p); NeedLight(p); }
    const int64_t r = o_Final(ctx, b);
    if (p) PackArrays(p);
    return r;
}
int64_t __fastcall hk_Upload(Byte* volume, void* probe, char b, Byte* final, int c)
{
    Inside in; Byte* p = final ? final - 0x488 : nullptr; const bool packed = p && UnpackArrays(p);   // inside a job they are there already
    // A bake stopped between two bounces has no final light: Radiant's own way for a probe without any.
    if (final && !Read<Byte*>(final, 0xC8)) final = nullptr;
    const int64_t r = o_Upload(volume, probe, b, final, c);
    if (packed) PackArrays(p);
    return r;
}
// A bounce makes three of the arrays again from nothing (light, final light and convergence, 148 of the 196 bytes a voxel) and sends the final
// light to the card itself. Only the last bounce's are read later, by the smoothing and the final pass: those of the others go at once.
const size_t kLight = 0x6D8, kMade[] = { 0x550, 0x6D8, 0x5C8 };
const size_t kLightState = 3960, kBounce = 6660, kStates = 0x11 * 0xF4, kStateSize = 0xF4;   // CCamWnd; a state's first field is its last bounce
std::atomic<u64> g_letGo{0};
bool LastBounce()
{
    Byte* cam = g_env.camWnd ? static_cast<Byte*>(g_env.camWnd()) : nullptr;
    if (!cam) return true;
    const int state = Read<int>(cam, kLightState), bounce = Read<int>(cam, kBounce);
    return state < 0 || state > 3 || bounce < 0 || bounce + 1 >= Read<int>(cam, kStates + state * kStateSize);
}
int64_t __fastcall hk_Bounce(Byte** ctx)
{
    Inside in; Byte* p = *ctx; const bool last = LastBounce();
    UnpackArrays(p);
    NeedLight(p);
    const int64_t r = o_Bounce(ctx);
    const bool bare = !last && g_pack;
    if (bare) for (size_t at : kMade)
    {
        Table t = Read<Table>(p, at); if (!t.begin) continue;
        g_letGo += t.cap - t.begin; g_blockFree(t.begin); t = {}; memcpy(p + at, &t, sizeof t);
    }
    PackArrays(p, bare);
    return r;
}

void FreeArrays()
{
    const auto release = reinterpret_cast<void(__fastcall*)(void*)>(At(kDelete)); unsigned held = 0;
    for (Held& h : g_probes)
    {
        if (!h.use) continue;
        ++held; Byte* d = h.data; DropPacked(d); br::halfimages::Unshare(d);
        const u64 voxels = u64(Read<u32>(d, 0x60)) * Read<u32>(d, 0x64) * Read<u32>(d, 0x68);
        auto let = [&](size_t at, u64 bytes, std::atomic<u64>& sum)
        {
            Table t = Read<Table>(d, at);
            if (!t.begin) return;
            if (t.end < t.begin || t.cap < t.end || u64(t.end - t.begin) != bytes)   // not what it is taken for: left alone
            {
                if (at < 0x11A8 + 0x510 && at >= 0x11A8 && u64(t.end - t.begin) * 2 == bytes) { sum += t.end - t.begin; release(t.begin); t = {}; memcpy(d + at, &t, sizeof t); return; }   // bake_halfimages.h
                if (!g_strange++) Log("bake: array +" + std::to_string(at) + " of " + std::to_string(t.end - t.begin) + " bytes, not " + std::to_string(bytes));
                return;
            }
            sum += t.cap - t.begin; release(t.begin); t = {}; memcpy(d + at, &t, sizeof t);
        };
        for (auto& a : kArrays) let(a.at, voxels * a.size, g_freed);
        for (auto& m : kImages) for (u32 size = 0; size < 9; ++size) for (u32 face = 0; face < 6; ++face)
            let(m.at + 0x90 * size + 0x18 * face, u64(256 >> size) * (256 >> size) * m.texel, g_freedImages);
        LetGo(h.use);
    }
    Log("bake: " + std::to_string(held) + " of " + std::to_string(g_probes.size()) + " probes held"); g_probes.clear();
    Log("bake: " + std::to_string(g_freed.load() >> 20) + " MB of the probes' working arrays and " + std::to_string(g_freedImages.load() >> 20) + " MB of their images freed before the export, " + std::to_string(g_strange.load()) + " arrays of another size left");
}

bool SetupHits()
{
    if (!Known(kHitCode)) return false;
    g_blockMalloc = reinterpret_cast<decltype(g_blockMalloc)>(At(kBlockMalloc)); g_blockFree = reinterpret_cast<decltype(g_blockFree)>(At(kBlockFree));
    return Hook(kClear, &hk_Clear, &o_Clear) && br::baketrace::BeforePack(g_env, &FreeLost);
}
}

void AfterUpdate() { if (g_keepProbes) KeepProbes(); }

// Radiant goes on without the hooks: every packed probe gets its arrays back.
void Shutdown()
{
    if (!g_hits) return;
    g_pack = false;
    for (int i = 0; g_inside && i < 1000; ++i) Sleep(10);
    std::vector<Byte*> all;
    { std::lock_guard<std::mutex> l(g_packLock); for (auto& k : g_packed) all.push_back(k.first); }
    try { for (Byte* p : all) { UnpackArrays(p); NeedLight(p); NeedLight(p, 0x550); } } catch (...) { Log("bake: some probes stay without their arrays"); }
    Log("bake: " + std::to_string(all.size()) + " packed probes given back");
}

std::string Status()
{
    char buf[400];
    snprintf(buf, sizeof buf, "probe memory: traced hits %s (%llu MB of lost copies freed), arrays %s (packed %u times, on average to %llu %%, %.1f s of a core; %llu MB made again by the bounces)",
             g_hits ? "on" : "off", (unsigned long long)(g_lost.load() >> 20), g_pack ? "packed" : "as they are", g_packs.load(), (unsigned long long)(g_rawBytes ? g_packBytes * 100 / g_rawBytes : 0),
             double(g_packTicks) / 3.4e9, (unsigned long long)(g_letGo.load() >> 20));
    return buf;
}

void Setup(const br::bakeguide::Env& env, bool lightStep)
{
    g_env = env; g_editor = !lightStep;
    auto on = [&](const char* key) { return !env.get || env.get(key, "1") != "0"; };
    if (lightStep && on("probe_memory")) g_keepProbes = true, br::bakeexport::OnExport(&FreeArrays);
    if (on("hits_memory") && !(g_hits = SetupHits())) Log("bake: hits_memory unavailable (code or detours)");
    // It lives on the hooks above, which say when a probe ends.
    if (on("probe_pack") && g_hits && Known(kPackCode)) g_pack = Hook(kUpload, &hk_Upload, &o_Upload) && Hook(kBounceJob, &hk_Bounce, &o_Bounce) && Hook(kFinal, &hk_Final, &o_Final) && Hook(kTraceCall, &hk_Trace, &o_Trace);
    Log("bake: " + Status());
}
}
