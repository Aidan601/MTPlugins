// Memory of the sun stage given back early, see bake_sun.h.
#include "bake_sun.h"
#include <windows.h>
#include <intrin.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace br::bakesun
{
namespace
{
using u32 = uint32_t; using u64 = uint64_t; using Byte = unsigned char;
br::bakeguide::Env g_env{};

void Log(const std::string& line) { if (g_env.log) g_env.log(line.c_str()); }
Byte* At(uintptr_t ida) { return static_cast<Byte*>(g_env.address(ida)); }
template <class T> T Read(const void* p, size_t o) { T v; memcpy(&v, static_cast<const Byte*>(p) + o, sizeof v); return v; }
bool g_on = false;
std::atomic<unsigned> g_dropped{0}, g_kept{0}, g_tables{0};
std::atomic<u64> g_tableBytes{0};
struct Code { uintptr_t at; Byte bytes[12]; };
template <size_t N> bool Known(const Code (&list)[N])
{
    for (const Code& c : list) { const Byte* p = At(c.at); if (!p || memcmp(p, c.bytes, sizeof c.bytes)) return false; }
    return true;
}
template <class F> bool Hook(uintptr_t at, F* to, F** old) { return g_env.detour(At(at), reinterpret_cast<void*>(to), reinterpret_cast<void**>(old)); }

// ---- the sun ----
const uintptr_t kUpdateGI = 0x1402F38B0;   // int64(CCamWnd*, char): one step of the bake
const uintptr_t kSunEnd   = 0x140301F60;   // writes the sun's result from the mapper, the last time the stage reads it
const uintptr_t kMapper   = 0x1410F6CE0;   // the mapper's constructor
const uintptr_t kFillA = 0x1412552D0, kFillB = 0x141255780, kNodes = 0x14123EB10;   // "n default entries" of its three tables
const uintptr_t kWriteA = 0x141248C50, kWriteB = 0x141248500;                         // the only writers of the first two
const uintptr_t kEntry = 0x141243106;      // in the task of one square: its entry's index times 32
const uintptr_t kMalloc = 0x146D327F0, kFree = 0x146D327E8, kTracked = 0x145216981;   // imports, "allocations are tracked" flag
const Code kSunCode[] = {
    { kSunEnd, { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C, 0x24, 0x10, 0x48, 0x89 } }, { kMapper, { 0x48, 0x8B, 0xC4, 0x48, 0x89, 0x48, 0x08, 0x55, 0x53, 0x56, 0x57, 0x41 } },
    { kFillA, { 0x4C, 0x89, 0x44, 0x24, 0x18, 0x48, 0x89, 0x54, 0x24, 0x10, 0x53, 0x56 } }, { kFillB, { 0x4C, 0x89, 0x44, 0x24, 0x18, 0x48, 0x89, 0x54, 0x24, 0x10, 0x53, 0x56 } },
    { kNodes, { 0x48, 0x89, 0x4C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x40, 0x48, 0xC7 } },
    { kWriteA, { 0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x08, 0x48, 0x89, 0x50, 0x10, 0x55 } }, { kWriteB, { 0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x08, 0x48, 0x89, 0x50, 0x10, 0x55 } },
    { kEntry - 4, { 0x48, 0x8D, 0x0C, 0x49, 0x48, 0xC1, 0xE1, 0x05, 0x4C, 0x03, 0xC1, 0x48 } } };

struct Table { Byte *begin, *end, *cap; };
using SunEndFn = void(__fastcall)(Byte*, int, float*, float*, int*, bool*);
using MapperFn = void*(__fastcall)(void*, float, float, float, float, char, void*, void*, void*);
using FillFn   = Byte**(__fastcall)(Table*, Byte**, Byte*, u64, const Byte*);
using NodesFn  = void(__fastcall)(Table*, u64);
using WriteFn  = void(__fastcall)(void*, void*, void*, void*);
SunEndFn* o_SunEnd; MapperFn* o_Mapper; FillFn *o_FillA, *o_FillB; NodesFn* o_Nodes; WriteFn *o_WriteA, *o_WriteB;
void* (__cdecl* g_calloc)(size_t, size_t);
std::vector<void**> g_finished;            // slots of the mappers whose stage is over (main thread)

// Every entry of a table starts empty, and an empty entry is all zeros. Asked zeroed from the same C library, a block of this size is made of
// fresh pages, which take memory when first touched. Radiant's code then reads, writes and frees it as its own.
bool Zeroed(Table* t, u64 count, u64 size)
{
    if (t->begin || t->end || t->cap || count > (1ull << 32) || count * size < (8u << 20) || *At(kTracked)) return false;
    Byte* p = static_cast<Byte*>(g_calloc(count * size, 1));
    if (!p) return false;
    *t = { p, p + count * size, p + count * size }; ++g_tables; g_tableBytes += count * size; return true;
}
Byte** __fastcall hk_FillA(Table* t, Byte** r, Byte* where, u64 n, const Byte* entry)
{
    bool zero = !Read<u32>(entry, 0);      // the bytes between are padding
    for (int i = 0x10; i < 0x5C; i += 4) zero = zero && !Read<u32>(entry, i);
    if (!zero || !Zeroed(t, n, 96)) return o_FillA(t, r, where, n, entry);
    *r = t->begin; return r;
}
Byte** __fastcall hk_FillB(Table* t, Byte** r, Byte* where, u64 n, const Byte* entry)
{
    if (*entry || !Zeroed(t, n, 96)) return o_FillB(t, r, where, n, entry);   // the rest of an entry is read only when its first byte is set
    *r = t->begin; return r;
}
void __fastcall hk_Nodes(Table* t, u64 n) { if (!Zeroed(t, n, 32)) o_Nodes(t, n); }

// The first two tables hold something only on maps whose sun has light volumes. Until an entry is written they are all alike, so each square may
// read the first one instead of its own and the tables stay out of memory: the index times 32 (shl rcx, 5) becomes 0 (and rcx, 0).
// The first entry ever written puts the instruction back for good.
const u32 kOwn = 0x05E1C148, kFirst = 0x00E18348;
std::atomic<bool> g_written{false}; std::mutex g_entryLock;
void Entry(bool own)
{
    std::lock_guard<std::mutex> l(g_entryLock);
    if (!own && g_written) return;
    Byte* p = At(kEntry); const u32 want = own ? kOwn : kFirst; DWORD old;
    if (Read<u32>(p, 0) == want || !VirtualProtect(p, 8, PAGE_EXECUTE_READWRITE, &old)) return;
    for (;;)
    {
        const long long was = Read<long long>(p, 0);
        if (_InterlockedCompareExchange64(reinterpret_cast<volatile long long*>(p), (was & ~0xFFFFFFFFll) | want, was) == was) break;
    }
    VirtualProtect(p, 8, old, &old); FlushInstructionCache(GetCurrentProcess(), p, 8);
}
void __fastcall hk_WriteA(void* a, void* b, void* c, void* d) { if (!g_written.exchange(true)) Entry(true); o_WriteA(a, b, c, d); }
void __fastcall hk_WriteB(void* a, void* b, void* c, void* d) { if (!g_written.exchange(true)) Entry(true); o_WriteB(a, b, c, d); }
void* __fastcall hk_Mapper(void* self, float a, float b, float c, float d, char e, void* f, void* g, void* h)
{
    void* r = o_Mapper(self, a, b, c, d, e, f, g, h); if (!g_written) Entry(false); return r;
}

void __fastcall hk_SunEnd(Byte* volume, int state, float* a, float* b, int* c, bool* d)
{
    o_SunEnd(volume, state, a, b, c, d);
    if (state >= 0 && state < 4) g_finished.push_back(reinterpret_cast<void**>(volume + 0x4A0 + 16 * state));
}
int64_t (__fastcall* o_Update)(Byte*, char);
int64_t __fastcall hk_Update(Byte* cam, char mode) { const int64_t r = o_Update(cam, mode); AfterUpdate(); return r; }

// The stage draws its tiles on the card and reads each back through a 64 MB texture. Radiant lets 16 of them wait at a time, a gigabyte
// that Windows makes and destroys all along. Three keep the card busy, with one new tile a step. Same tiles, same order.
const struct { uintptr_t at; Byte stock, ours; } kLimits[] = {
    { 0x14123F438, 4, 1 }, { 0x14123F427, 16, 3 }, { 0x14123F430, 16, 3 }, { 0x141242177, 4, 3 } };   // new tiles a step, tiles waiting (twice), tiles packed at once
bool g_limited = false;
void Limit(bool ours)
{
    if (!ours && !g_limited) return;
    for (auto& l : kLimits) if (ours && *At(l.at) != l.stock) { Log("bake: the sun stage's tiles are left as they are"); return; }
    for (auto& l : kLimits)
    {
        DWORD old; Byte* p = At(l.at);
        if (!VirtualProtect(p, 1, PAGE_EXECUTE_READWRITE, &old)) continue;
        *p = ours ? l.ours : l.stock; VirtualProtect(p, 1, old, &old); FlushInstructionCache(GetCurrentProcess(), p, 1);
    }
    g_limited = ours;
}

bool SetupSun(bool hookUpdate)
{
    if (!Known(kSunCode)) return false;
    const HMODULE crt = GetModuleHandleA("MSVCR110.dll");
    if (!crt || Read<void*>(At(kMalloc), 0) != reinterpret_cast<void*>(GetProcAddress(crt, "malloc")) || Read<void*>(At(kFree), 0) != reinterpret_cast<void*>(GetProcAddress(crt, "free")))
        return false;                      // another allocator is in place: not ours to mix with
    g_calloc = reinterpret_cast<decltype(g_calloc)>(GetProcAddress(crt, "calloc"));
    // The writers come first: no table is left out of memory before they are watched.
    return g_calloc && Hook(kWriteA, &hk_WriteA, &o_WriteA) && Hook(kWriteB, &hk_WriteB, &o_WriteB) && Hook(kFillA, &hk_FillA, &o_FillA) && Hook(kFillB, &hk_FillB, &o_FillB) &&
           Hook(kNodes, &hk_Nodes, &o_Nodes) && Hook(kMapper, &hk_Mapper, &o_Mapper) && (!hookUpdate || Hook(kUpdateGI, &hk_Update, &o_Update)) && Hook(kSunEnd, &hk_SunEnd, &o_SunEnd);
}
}

// Radiant empties the same pointer itself at 0x1402F68AC and makes a mapper when there is none: a later edit of the sun
// draws all of its tiles again instead of the changed ones.
void AfterUpdate()
{
    for (void** slot : g_finished)
    {
        long* use = static_cast<long*>(slot[1]); slot[0] = slot[1] = nullptr;
        if (!use) continue;                // a shared pointer: +8 its owners, +12 its watchers
        auto call = [&](int k) { (*reinterpret_cast<void(__fastcall***)(void*)>(use))[k](use); };
        if (InterlockedDecrement(use + 2)) { ++g_kept; continue; }
        call(0); if (!InterlockedDecrement(use + 3)) call(1);
        ++g_dropped;
    }
    g_finished.clear();
}

void Shutdown()
{
    if (!g_on) return;
    AfterUpdate();
    g_written = true; Entry(true); Limit(false); g_on = false;
}

std::string Status()
{
    char buf[200];
    snprintf(buf, sizeof buf, "sun memory %s: %u stages let go, %u still held, %u tables, %llu MB only where used", g_on ? "on" : "off", g_dropped.load(), g_kept.load(), g_tables.load(), (unsigned long long)(g_tableBytes.load() >> 20));
    return buf;
}

void Setup(const br::bakeguide::Env& env, bool hookUpdate)
{
    g_env = env;
    if (env.get && env.get("sun_memory", "1") == "0") return;
    if ((g_on = SetupSun(hookUpdate))) Limit(true); else Log("bake: sun_memory unavailable (code or detours)");
    Log("bake: " + Status());
}
}
