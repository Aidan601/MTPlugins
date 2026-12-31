// Lean light export, see bake_export.h.
#include "bake_export.h"
#include <windows.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace br::bakeexport
{
namespace
{
// The program's own containers (its C++ library lays them out like this).
struct Bytes  { char* begin; char* end; char* cap; };
struct String { union { char text[16]; char* ptr; }; size_t size, cap; const char* c_str() const { return cap >= 16 ? ptr : text; } };
struct Lump   { String name; int version; int pad; Bytes data; };
struct Lumps  { Lump* begin; Lump* end; Lump* cap; };
static_assert(sizeof(String) == 32 && offsetof(Lump, data) == 0x28 && sizeof(Lump) == 0x40);

const uintptr_t kExport = 0x140F74680;   // bool(String* path, void* lighting): writes the .led
const uintptr_t kPush   = 0x140F88CD0;   // void(Lumps*, Lump*): only called by the export, which destroys its lump right after
const uintptr_t kResize = 0x14000C99B;   // void(Bytes*, size_t): the jump to the program's vector<unsigned char>::resize, how a lump grows. Not the function itself (0x14010D750), which lightbounds.cpp hooks
const uintptr_t kWrite  = 0x140F80610;   // void(file*, const void*, unsigned size): fwrite
const uintptr_t kNew    = 0x140B894B0, kDelete = 0x140B894F0;

struct Check { uintptr_t at; unsigned char bytes[12]; };
const Check kChecks[] = {
    { kExport, { 0x40, 0x55, 0x48, 0x8B, 0xEC, 0x48, 0x83, 0xEC, 0x50, 0x48, 0xC7, 0x45 } },
    { kPush,   { 0x40, 0x57, 0x48, 0x83, 0xEC, 0x30, 0x48, 0xC7, 0x44, 0x24, 0x20, 0xFE } },
    { kResize, { 0xE9, 0xB0, 0x0D, 0x10, 0x00, 0xE9, 0x5B, 0x9E, 0x91, 0x00, 0xE9, 0xE6 } },
    { kWrite,  { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C, 0x24, 0x10, 0x48, 0x89 } },
    { kNew,    { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B } },
    { kDelete, { 0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x80, 0x3D, 0x84, 0xD4, 0x68, 0x04 } },
};

using ExportFn = bool(__fastcall*)(String*, void*);
using PushFn   = void(__fastcall*)(Lumps*, Lump*);
using ResizeFn = void(__fastcall*)(Bytes*, size_t);
using WriteFn  = void(__fastcall*)(void*, const void*, unsigned);
ExportFn o_Export = nullptr; PushFn o_Push = nullptr; ResizeFn o_Resize = nullptr; WriteFn o_Write = nullptr;
void* (__fastcall* g_new)(size_t) = nullptr; void (__fastcall* g_delete)(void*) = nullptr;

br::bakeguide::Env g_env{};
int g_mode = 1;                                  // 0 off, 1 on, 2 on + export again with Radiant's own code and compare the files
const size_t kLarge = size_t(16) << 20;          // a lump past this size leaves the heap for a range that grows in place
const size_t kRange = size_t(64) << 30;          // address space of that range, not memory
const size_t kStep  = size_t(16) << 20;

std::atomic<unsigned> g_exports{0}, g_moved{0}, g_differ{0}, g_same{0};
std::atomic<uint64_t> g_grown{0};

// One export at a time and on one thread: only that thread is served.
thread_local bool t_active = false;
thread_local Lumps* t_lumps = nullptr;            // the list, which belongs to the export's caller and lives on after it
thread_local size_t t_before = 0;                 // lumps in it before this export
thread_local std::vector<char*>* t_ranges = nullptr;

void Log(const std::string& line) { if (g_env.log) g_env.log(line.c_str()); }
bool Ours(const char* p) { if (t_ranges && p) for (char* r : *t_ranges) if (r == p) return true; return false; }
void Release(char* p)
{
    for (size_t i = 0; i < t_ranges->size(); ++i) if ((*t_ranges)[i] == p) { VirtualFree(p, 0, MEM_RELEASE); t_ranges->erase(t_ranges->begin() + i); return; }
}

// Room for "size" bytes without a second copy of the lump. False: Radiant's own growth goes on.
bool Room(Bytes* v, size_t size)
{
    const size_t used = v->end - v->begin, want = (size + kStep - 1) / kStep * kStep;
    if (want > kRange) return false;
    if (Ours(v->begin))
    {
        const size_t have = v->cap - v->begin;
        if (!VirtualAlloc(v->begin + have, want - have, MEM_COMMIT, PAGE_READWRITE)) return false;
        v->cap = v->begin + want; g_grown += want - have; return true;
    }
    char* p = static_cast<char*>(VirtualAlloc(nullptr, kRange, MEM_RESERVE, PAGE_READWRITE));
    if (!p) return false;
    if (!VirtualAlloc(p, want, MEM_COMMIT, PAGE_READWRITE)) { VirtualFree(p, 0, MEM_RELEASE); return false; }
    t_ranges->push_back(p);
    if (used) memcpy(p, v->begin, used);
    if (v->begin) g_delete(v->begin);
    *v = { p, p + used, p + want }; g_grown += want; return true;
}

void __fastcall hk_Resize(Bytes* v, size_t size)
{
    if (t_active && size >= kLarge && size > size_t(v->cap - v->begin) && !Room(v, size) && Ours(v->begin))
    {   // no memory left: the lump goes back to the heap, so that Radiant's code fails (or not) the way it always did
        const size_t used = v->end - v->begin; char* mine = v->begin;
        if (char* heap = static_cast<char*>(g_new(used ? used : 1))) { memcpy(heap, mine, used); *v = { heap, heap + used, heap + used }; Release(mine); }
    }
    o_Resize(v, size);
}

void __fastcall hk_Push(Lumps* list, Lump* lump)
{
    if (!t_active || (lump >= list->begin && lump < list->end)) return o_Push(list, lump);
    if (!t_lumps) { t_lumps = list; t_before = list->end - list->begin; }
    if (list->end == list->cap)
    {   // the list grows: its lumps are moved as they are (a short name lives inside its string, nothing points to itself)
        const size_t n = list->end - list->begin, room = n + 8;
        Lump* p = static_cast<Lump*>(g_new(room * sizeof(Lump)));
        if (!p) return o_Push(list, lump);
        if (n) memcpy(static_cast<void*>(p), list->begin, n * sizeof(Lump));
        if (list->begin) g_delete(list->begin);
        *list = { p, p + n, p + room };
    }
    memcpy(static_cast<void*>(list->end), lump, sizeof(Lump)); ++list->end;
    lump->data = {}; lump->name.size = 0; lump->name.cap = 15; lump->name.text[0] = 0;   // the export destroys an empty lump
    ++g_moved;
}

void __fastcall hk_Write(void* file, const void* data, unsigned size)
{
    o_Write(file, data, size);
    if (!t_active || !t_lumps || !Ours(static_cast<const char*>(data))) return;
    for (Lump* l = t_lumps->begin; l != t_lumps->end; ++l)
        if (l->data.begin == data) { Release(l->data.begin); l->data = {}; return; }
}

void (*g_before)() = nullptr;
bool SameFiles(const char* a, const char* b)
{
    FILE *f = nullptr, *g = nullptr; fopen_s(&f, a, "rb"); fopen_s(&g, b, "rb"); bool same = f && g;
    std::unique_ptr<char[]> p(new char[2 << 20]); char* q = p.get() + (1 << 20);
    while (same) { const size_t n = fread(p.get(), 1, 1 << 20, f), m = fread(q, 1, 1 << 20, g); same = n == m && !memcmp(p.get(), q, n); if (!n) break; }
    if (f) fclose(f); if (g) fclose(g); return same;
}

// Serves this thread for the length of one export; no range outlives it, whatever way it ends.
struct Scope
{
    std::vector<char*> ranges;
    Scope() { t_ranges = &ranges; t_lumps = nullptr; t_before = 0; t_active = true; }
    ~Scope()
    {
        if (t_lumps) for (Lump* l = t_lumps->begin; l != t_lumps->end; ++l) if (Ours(l->data.begin)) l->data = {};
        t_active = false; t_lumps = nullptr; t_ranges = nullptr;
        for (char* p : ranges) VirtualFree(p, 0, MEM_RELEASE);
    }
};

bool Verify(const char* path, void* lighting, Lumps* list, size_t before)
{
    // The list goes back to what it was: Radiant's own export fills it again.
    for (Lump* l = list->begin + before; l != list->end; ++l) { if (l->data.begin) g_delete(l->data.begin); if (l->name.cap >= 16) g_delete(l->name.ptr); }
    list->end = list->begin + before;
    const std::string stock = std::string(path) + ".stock"; String s{}; s.ptr = const_cast<char*>(stock.c_str()); s.size = stock.size(); s.cap = stock.size() < 16 ? 16 : stock.size();
    const uint64_t t0 = GetTickCount64(); const bool wrote = o_Export(&s, lighting); const double sec = (GetTickCount64() - t0) / 1000.0;
    const bool same = wrote && SameFiles(path, stock.c_str()); DeleteFileA(stock.c_str());
    char line[160]; snprintf(line, sizeof line, "bake: Radiant's own export took %.1f s, files %s", sec, same ? "identical" : "DIFFERENT"); Log(line);
    return same;
}

bool __fastcall hk_Export(String* path, void* lighting)
{
    if (t_active) return o_Export(path, lighting);
    if (g_before && g_mode != 2) g_before();
    const uint64_t t0 = GetTickCount64(); bool ok; Lumps* list; size_t before;
    { Scope scope; ok = o_Export(path, lighting); list = t_lumps; before = t_before; }
    ++g_exports;
    char line[120]; snprintf(line, sizeof line, "bake: light file written in %.1f s", (GetTickCount64() - t0) / 1000.0); Log(line);
    if (ok && g_mode == 2 && list) { if (g_before) g_before(); ++(Verify(path->c_str(), lighting, list, before) ? g_same : g_differ); }
    return ok;
}
}

void OnExport(void (*before)()) { g_before = before; }

std::string Status()
{
    char buf[256];
    snprintf(buf, sizeof buf, "lean export %s: %u exports, %u lumps moved, %llu MB grown in place, %u verified identical, %u different",
             g_mode == 0 ? "off" : g_mode == 2 ? "verify" : "on", g_exports.load(), g_moved.load(), (unsigned long long)(g_grown.load() >> 20), g_same.load(), g_differ.load());
    return buf;
}

void Setup(const br::bakeguide::Env& env)
{
    g_env = env;
    const std::string v = env.get ? env.get("export_lean", "1") : std::string("1");
    g_mode = v == "0" ? 0 : v == "verify" ? 2 : 1;
    if (g_mode)
    {
        bool ok = true;
        for (const Check& c : kChecks) { const void* p = env.address(c.at); ok = ok && p && !memcmp(p, c.bytes, sizeof c.bytes); }
        if (ok)
        {
            g_new = reinterpret_cast<decltype(g_new)>(env.address(kNew)); g_delete = reinterpret_cast<decltype(g_delete)>(env.address(kDelete));
            // Only the last hook starts anything, so a failure of an earlier one is harmless.
            ok = env.detour(env.address(kPush), reinterpret_cast<void*>(&hk_Push), reinterpret_cast<void**>(&o_Push)) &&
                 env.detour(env.address(kResize), reinterpret_cast<void*>(&hk_Resize), reinterpret_cast<void**>(&o_Resize)) &&
                 env.detour(env.address(kWrite), reinterpret_cast<void*>(&hk_Write), reinterpret_cast<void**>(&o_Write)) &&
                 env.detour(env.address(kExport), reinterpret_cast<void*>(&hk_Export), reinterpret_cast<void**>(&o_Export));
        }
        if (!ok) { g_mode = 0; Log("bake: lean export unavailable (code or detours)"); }
    }
    Log("bake: " + Status());
}
}
