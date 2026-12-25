// Bigger render record arenas, see recordarena.h. Radiant keeps one slot per brush or mesh instance in two fixed block
// allocators of 1,048,576 slots each, addressed by index. Before the first slot is used each arena moves to a larger
// reserved block that is committed as it fills, and the checks of the old size are set to the new one.
#include "modtools_plugin.hpp"
#include "recordarena.h"
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace br::recordarena
{
namespace
{
    // SharedPtrBlockAllocator layout, both pools
    const size_t off_Base = 0, off_Storage = 8, off_FreeHead = 56, off_Used = 64, off_Dirty = 68, off_Lock = 72;
    const size_t kStockSlots = 0x100000;
    const size_t kChunkSlots = 65536;        // committed per grow, a whole number of pages for both slot sizes
    const size_t kUnloadSlots = 262144;      // committed on unload, room while the grow hook is gone
    const size_t kHeader = 65536;            // in front of the arena, lets a reloaded Radiant+ find it again
    const uint64_t kMagic = 0x414E455241434552ull;
    struct Header { uint64_t magic, capSlots, committedSlots, slot; };

    // An immediate holding the arena size, after the bytes that must precede it
    struct Site { uintptr_t imm; uint8_t before[2]; };

    using AllocFn = int64_t* (__fastcall*)(uint8_t* pool, int64_t* out);

    struct Pool
    {
        const char* name;
        uintptr_t pool, alloc;
        size_t slot;
        Site sites[6];
        int siteCount;
        Site countSite;                      // slot count of the exit destructor's release walk: mov esi, imm32
        AllocFn orig;
        uint8_t* p;
        uint8_t* base;                       // the moved arena, never released
        Header* hdr;
        size_t capSlots, committedSlots;
        bool active, fullLogged;
        std::atomic<uint32_t> peak;
        std::atomic<long long> grows;
        std::mutex lock;
        std::string state;
    };

    Pool g_pools[2] = {
        // RadiantBrushInstance records, alloc asserts on an empty free list
        { "records", 0x1444877C0, 0x14022AA00, 208, {
            { 0x14022A394, { 0x81, 0xFD } },     // compaction walk bound: cmp ebp, imm32
            { 0x14022A52D, { 0x48, 0x05 } },     // clear-flags range check: add rax, imm32
            { 0x14022ABED, { 0x48, 0x05 } },     // set-flags range check
            { 0x14022ABAA, { 0x48, 0x05 } },     // contains check
            { 0x140214297, { 0x48, 0x05 } },     // BrushCache_Add range check
            { 0x140214537, { 0x48, 0x05 } } }, 6, { 0x140221546, { 0xF9, 0xBE } } },
        // GfxFrustumRegisterEntry, one per record the frustum register tracks
        { "frustum entries", 0x14557FE20, 0x14103DC80, 80, {
            { 0x14103D733, { 0x81, 0xFD } },     // compaction walk bound
            { 0x14103DF6A, { 0x48, 0x05 } },     // contains check
            { 0x14103DFBD, { 0x48, 0x05 } },     // set-flags range check
            { 0x141036B5F, { 0x48, 0x05 } } }, 4, { 0x14103B7B6, { 0xD9, 0xBE } } },
    };

    void*& FreeHead(Pool& q) { return *reinterpret_cast<void**>(q.p + off_FreeHead); }
    uint32_t Used(const Pool& q) { return q.p ? *reinterpret_cast<volatile uint32_t*>(q.p + off_Used) : 0; }

    // Radiant holds the arena size and slot count as immediates in its own code; the host checks the binary, these
    // check the bytes of each site before a write.
    bool MatchImm(const Pool& q, const Site& s, uint32_t value)
    {
        const auto* imm = static_cast<const uint8_t*>(rp::host->RadiantAddress(rp::self, s.imm));
        if (imm && !std::memcmp(imm - 2, s.before, 2) && !std::memcmp(imm, &value, 4)) return true;
        rp::Log("recordarena: %s check at 0x%llX does not match", q.name, static_cast<unsigned long long>(s.imm));
        return false;
    }

    void WriteImm(const Site& s, uint32_t value)
    {
        void* imm = rp::host->RadiantAddress(rp::self, s.imm);
        if (!imm) return;
        DWORD old = 0;
        VirtualProtect(imm, 4, PAGE_EXECUTE_READWRITE, &old);
        std::memcpy(imm, &value, 4);
        VirtualProtect(imm, 4, old, &old);
        FlushInstructionCache(GetCurrentProcess(), imm, 4);
    }

    // Commits slots [from, to) above every committed slot and appends them to the free list. The compaction walk counts
    // a slot whose next pointer is null as live, so the list's null end must stay the highest committed slot.
    bool LinkSlots(Pool& q, size_t from, size_t to)
    {
        if (from >= to) return true;
        uint8_t* first = q.base + from * q.slot;
        if (!VirtualAlloc(first, (to - from) * q.slot, MEM_COMMIT, PAGE_READWRITE)) return false;
        for (size_t i = from; i < to; ++i)
        {
            uint8_t* s = q.base + i * q.slot;
            *reinterpret_cast<void**>(s) = i + 1 < to ? s + q.slot : nullptr;
        }
        void** tail = &FreeHead(q);
        for (size_t n = 0; *tail && n < q.capSlots; ++n) tail = reinterpret_cast<void**>(*tail);
        *tail = first;
        q.committedSlots = to;
        q.hdr->committedSlots = to;
        // The pool's destructor releases a reference per slot over its whole slot count, so that count must never
        // reach a slot that is still reserved only (it runs at Radiant's exit, after main returns).
        WriteImm(q.countSite, static_cast<uint32_t>(to));
        return true;
    }

    // Keeps the free list non-empty, so a slot is never freed onto an empty list (that would end it mid-arena).
    void Grow(Pool& q)
    {
        std::lock_guard<std::mutex> lock(q.lock);
        if (FreeHead(q)) return;
        if (q.committedSlots >= q.capSlots)
        {
            if (!q.fullLogged) rp::Log("recordarena: all %zu %s slots in use, Radiant's assert follows", q.capSlots, q.name);
            q.fullLogged = true;
            return;
        }
        const size_t to = q.committedSlots + kChunkSlots < q.capSlots ? q.committedSlots + kChunkSlots : q.capSlots;
        if (!LinkSlots(q, q.committedSlots, to))
        {
            rp::Log("recordarena: commit of %zu more %s slots failed (error %lu)", to - q.committedSlots, q.name, GetLastError());
            return;
        }
        q.grows.fetch_add(1, std::memory_order_relaxed);
    }

    int64_t* AllocVia(Pool& q, uint8_t* pool, int64_t* out)
    {
        if (pool != q.p || !q.active) return q.orig(pool, out);
        if (!FreeHead(q)) Grow(q);
        int64_t* r = q.orig(pool, out);
        if (!FreeHead(q)) Grow(q);
        uint32_t used = Used(q), peak = q.peak.load(std::memory_order_relaxed);
        while (used > peak && !q.peak.compare_exchange_weak(peak, used, std::memory_order_relaxed)) {}
        return r;
    }
    int64_t* __fastcall hk_Alloc0(uint8_t* pool, int64_t* out) { return AllocVia(g_pools[0], pool, out); }
    int64_t* __fastcall hk_Alloc1(uint8_t* pool, int64_t* out) { return AllocVia(g_pools[1], pool, out); }
    void* const kHooks[2] = { reinterpret_cast<void*>(&hk_Alloc0), reinterpret_cast<void*>(&hk_Alloc1) };

    bool SitesMatch(const Pool& q, uint32_t value)
    {
        for (int i = 0; i < q.siteCount; ++i)
            if (!MatchImm(q, q.sites[i], value)) return false;
        return true;
    }

    void WriteSites(const Pool& q, uint32_t value)
    {
        for (int i = 0; i < q.siteCount; ++i)
            WriteImm(q.sites[i], value);
    }

    bool Hook(Pool& q, int index)
    {
        void* alloc = rp::host->RadiantAddress(rp::self, q.alloc);
        return alloc && rp::host->Detour(rp::self, alloc, kHooks[index], reinterpret_cast<void**>(&q.orig)) != 0;
    }

    void SetupPool(Pool& q, int index, size_t want)
    {
        char b[240];
        q.p = static_cast<uint8_t*>(rp::host->RadiantAddress(rp::self, q.pool));
        if (!q.p) { q.state = "not available"; return; }
        const size_t stockBytes = kStockSlots * q.slot;
        const size_t maxSlots = 0x7FFFFFFF / q.slot;            // the checks add the size as a sign-extended imm32
        const size_t cap = want < maxSlots ? want : maxSlots;

        auto* lock = reinterpret_cast<CRITICAL_SECTION*>(q.p + off_Lock);
        EnterCriticalSection(lock);
        uint8_t* curBase = *reinterpret_cast<uint8_t**>(q.p + off_Base);
        if (curBase != *reinterpret_cast<uint8_t**>(q.p + off_Storage))
        {
            // moved by an earlier load of Radiant+ in this process
            auto* hdr = reinterpret_cast<Header*>(curBase - kHeader);
            MEMORY_BASIC_INFORMATION mbi{};
            const bool ok = VirtualQuery(hdr, &mbi, sizeof mbi) && mbi.State == MEM_COMMIT && hdr->magic == kMagic && hdr->slot == q.slot;
            if (ok)
            {
                q.hdr = hdr; q.base = curBase; q.capSlots = size_t(hdr->capSlots); q.committedSlots = size_t(hdr->committedSlots);
                WriteImm(q.countSite, static_cast<uint32_t>(q.committedSlots));
                q.active = Hook(q, index);
                snprintf(b, sizeof b, "%zu slots, moved earlier in this session, grow hook=%d", q.capSlots, q.active ? 1 : 0);
            }
            else
                snprintf(b, sizeof b, "moved by something else, left alone");
            LeaveCriticalSection(lock);
            q.state = b;
            return;
        }
        const uint32_t used = Used(q);
        if (used != 0 || !SitesMatch(q, static_cast<uint32_t>(stockBytes)) || !MatchImm(q, q.countSite, static_cast<uint32_t>(kStockSlots)))
        {
            LeaveCriticalSection(lock);
            if (used) snprintf(b, sizeof b, "not moved: %u slots already in use (Radiant+ loaded after a map)", used);
            else snprintf(b, sizeof b, "not moved: binary differs");
            q.state = b;
            return;
        }
        uint8_t* region = static_cast<uint8_t*>(VirtualAlloc(nullptr, kHeader + cap * q.slot, MEM_RESERVE, PAGE_READWRITE));
        if (!region || !VirtualAlloc(region, 4096, MEM_COMMIT, PAGE_READWRITE))
        {
            if (region) VirtualFree(region, 0, MEM_RELEASE);
            LeaveCriticalSection(lock);
            snprintf(b, sizeof b, "not moved: address space reserve failed (error %lu)", GetLastError());
            q.state = b;
            return;
        }
        q.hdr = reinterpret_cast<Header*>(region);
        *q.hdr = { kMagic, cap, 0, q.slot };
        q.base = region + kHeader;
        q.capSlots = cap;
        q.committedSlots = 0;
        void* oldHead = FreeHead(q);
        FreeHead(q) = nullptr;
        if (!LinkSlots(q, 0, kChunkSlots))
        {
            FreeHead(q) = oldHead;
            LeaveCriticalSection(lock);
            VirtualFree(region, 0, MEM_RELEASE);
            q.base = nullptr; q.hdr = nullptr;
            q.state = "not moved: first commit failed";
            return;
        }
        uint8_t* oldBase = curBase;
        *reinterpret_cast<uint8_t**>(q.p + off_Base) = q.base;
        *reinterpret_cast<uint8_t*>(q.p + off_Dirty) = 1;            // the pair list is rebuilt before its next walk
        WriteSites(q, static_cast<uint32_t>(cap * q.slot));
        q.active = Hook(q, index);
        if (!q.active) LinkSlots(q, kChunkSlots, cap);                 // no grow hook: commit the whole arena now
        LeaveCriticalSection(lock);

        // the old block stays owned by Radiant's vector (freed at exit), its pages are no longer needed
        if (oldBase)
        {
            const uintptr_t lo = (reinterpret_cast<uintptr_t>(oldBase) + 0xFFF) & ~uintptr_t(0xFFF);
            const uintptr_t hi = (reinterpret_cast<uintptr_t>(oldBase) + stockBytes) & ~uintptr_t(0xFFF);
            if (hi > lo) VirtualAlloc(reinterpret_cast<void*>(lo), hi - lo, MEM_RESET, PAGE_READWRITE);
        }
        snprintf(b, sizeof b, "%zu slots (%zu MB reserved, Radiant's 1,048,576), grow hook=%d", cap, cap * q.slot >> 20, q.active ? 1 : 0);
        q.state = b;
    }
}

void Setup()
{
    const long long want = rp::ConfigGetInt("performance", "record_arena", 4194304);
    for (int i = 0; i < 2; ++i)
    {
        Pool& q = g_pools[i];
        if (want <= static_cast<long long>(kStockSlots)) q.state = "off (Radiant's 1,048,576)";
        else SetupPool(q, i, static_cast<size_t>(want));
        rp::Log("recordarena: %s: %s", q.name, q.state.c_str());
    }
}

void Shutdown()
{
    for (Pool& q : g_pools)
    {
        if (!q.active) continue;
        std::lock_guard<std::mutex> lock(q.lock);
        q.active = false;
        const size_t to = q.committedSlots + kUnloadSlots < q.capSlots ? q.committedSlots + kUnloadSlots : q.capSlots;
        LinkSlots(q, q.committedSlots, to);
        rp::Log("recordarena: %s grow hook removed, %zu slots committed", q.name, q.committedSlots);
    }
}

bool Command(const std::string& c, std::string& reply)
{
    if (c.rfind("recordarena", 0) != 0 || (c.size() > 11 && c[11] != ' ')) return false;
    reply.clear();
    for (Pool& q : g_pools)
    {
        char line[400];
        snprintf(line, sizeof line, "%srecordarena %s: %s; in use %u, peak %u, committed %zu slots (%zu MB), %lld grows",
                 reply.empty() ? "" : "\n", q.name, q.state.c_str(), Used(q), q.peak.load(), q.committedSlots,
                 q.committedSlots * q.slot >> 20, q.grows.load());
        reply += line;
    }
    return true;
}
}
