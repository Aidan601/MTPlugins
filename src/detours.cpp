#include <windows.h>
#include <algorithm>
#include <memory>
#include <mutex>
#include <vector>
#include "MinHook.h"
#include "detours.h"
#include "log.h"

namespace
{
    // One "jmp [slot]" per stub. Stubs are never reused: an unloaded plugin's thread may still be about to run one.
    constexpr size_t kStubBytes = 16, kPage = 4096, kStubsPerPage = kPage / kStubBytes;
    struct Stub { void* code = nullptr; void* volatile* slot = nullptr; };

    Stub NewStub()
    {
        static BYTE* page = nullptr;
        static size_t used = kStubsPerPage;
        if (used == kStubsPerPage)
        {
            // code page, then its slots (8 of every 16 bytes)
            BYTE* mem = static_cast<BYTE*>(VirtualAlloc(nullptr, kPage * 2, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
            if (!mem) return {};
            for (size_t i = 0; i < kStubsPerPage; ++i)
            {
                BYTE* c = mem + i * kStubBytes;
                const int rel = int(kPage) - 6;
                memset(c, 0xCC, kStubBytes);
                c[0] = 0xFF; c[1] = 0x25;
                memcpy(c + 2, &rel, 4);
            }
            DWORD old = 0;
            if (!VirtualProtect(mem, kPage, PAGE_EXECUTE_READ, &old)) { VirtualFree(mem, 0, MEM_RELEASE); return {}; }
            FlushInstructionCache(GetCurrentProcess(), mem, kPage);
            page = mem;
            used = 0;
        }
        BYTE* c = page + used++ * kStubBytes;
        return { c, reinterpret_cast<void* volatile*>(c + kPage) };
    }

    void Point(const Stub& s, void* to) { InterlockedExchangePointer(const_cast<void**>(s.slot), to); }

    struct Link { ModToolsPlugin* owner; void* detour; Stub next; bool pending; };
    struct Chain { void* target; void* trampoline; Stub entry; std::vector<Link> links; bool enableQueued; };   // links: oldest first
    std::vector<std::unique_ptr<Chain>> g_chains;
    std::mutex g_mutex;

    // From the oldest out, so a call that arrives meanwhile always finds a complete path
    void Relink(Chain& c)
    {
        void* below = c.trampoline;
        for (Link& l : c.links)
        {
            Point(l.next, below);
            if (!l.pending) below = l.detour;
        }
        Point(c.entry, below);
    }
}

namespace detours
{
    bool Add(ModToolsPlugin* owner, void* target, void* detour, void** original, bool queue)
    {
        if (!target || !detour) return false;
        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = std::find_if(g_chains.begin(), g_chains.end(), [&](const std::unique_ptr<Chain>& c) { return c->target == target; });
        Link link{ owner, detour, NewStub(), queue };
        if (!link.next.code) return false;
        if (it != g_chains.end())
        {
            Chain& c = **it;
            for (const Link& l : c.links) if (l.owner == owner) return false;      // one per owner and target
            Point(link.next, c.trampoline);
            if (original) *original = link.next.code;
            c.links.push_back(link);
            Relink(c);
            LOG("detours: 0x%p now has %zu detours, the newest runs first", target, c.links.size());
            return true;
        }
        std::unique_ptr<Chain> c(new Chain{ target, nullptr, NewStub(), {}, queue });
        if (!c->entry.code) return false;
        if (MH_CreateHook(target, c->entry.code, &c->trampoline) != MH_OK) return false;     // the host's own hooks stay exclusive
        Point(link.next, c->trampoline);
        if (original) *original = link.next.code;
        c->links.push_back(link);
        Relink(*c);
        if ((queue ? MH_QueueEnableHook(target) : MH_EnableHook(target)) != MH_OK) { MH_RemoveHook(target); return false; }
        g_chains.push_back(std::move(c));
        return true;
    }

    size_t Apply()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        size_t n = 0;
        bool enable = false;
        for (auto& c : g_chains)
        {
            bool changed = false;
            for (Link& l : c->links) if (l.pending) { l.pending = false; changed = true; ++n; }
            if (changed) Relink(*c);
            enable |= c->enableQueued;
            c->enableQueued = false;
        }
        if (enable)
        {
            const MH_STATUS st = MH_ApplyQueued();
            if (st != MH_OK) LOG("detours: enabling failed: %s", MH_StatusToString(st));
        }
        return n;
    }

    void Release(ModToolsPlugin* owner)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        std::vector<void*> gone;
        for (auto& c : g_chains)
        {
            const size_t before = c->links.size();
            c->links.erase(std::remove_if(c->links.begin(), c->links.end(), [&](const Link& l) { return l.owner == owner; }), c->links.end());
            if (c->links.size() == before) continue;
            Relink(*c);
            if (c->links.empty()) { gone.push_back(c->target); MH_QueueDisableHook(c->target); }
        }
        if (gone.empty()) return;
        // one thread freeze for all of them, removing a disabled hook needs none
        MH_ApplyQueued();
        for (void* t : gone) MH_RemoveHook(t);
        g_chains.erase(std::remove_if(g_chains.begin(), g_chains.end(), [](const std::unique_ptr<Chain>& c) { return c->links.empty(); }), g_chains.end());
    }

    size_t Count(const ModToolsPlugin* owner)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        size_t n = 0;
        for (const auto& c : g_chains) for (const Link& l : c->links) if (l.owner == owner) ++n;
        return n;
    }
}
