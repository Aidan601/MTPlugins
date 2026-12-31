// MAP: hooks (drags do nothing, undo steps are counted), Revert (takes the counted steps back), Install, Tell.
// Main thread only.
#include "compat.h"
#include "viewonly.h"
#include "net.h"
#include "presence.h"

namespace
{
    constexpr uintptr_t kMoveSelection = 0x140C5CCC0;   // (origin, dir, float* delta, total): move, resize, vertices, scale, rotate
    constexpr uintptr_t kMouseRotate   = 0x140C605F0;   // (inst, int x, int y, origin, dir)
    constexpr uintptr_t kNewBrushDrag  = 0x140C32310;   // (CXYWnd*, x, y)
    constexpr uintptr_t kUndoEnd       = 0x140C16520;   // ()
    constexpr uintptr_t kUndoIsOpen    = 0x140C16ED0;   // () -> bool
    constexpr uintptr_t kUndoUndo      = 0x140C181D0;   // (from, to, ids, ids), undo and redo
    constexpr uintptr_t kUndo          = 0x140C16E00;   // () the Edit > Undo call
    constexpr uintptr_t kUndoCount     = 0x145216C40;   // int64: steps on the undo stack

    using MoveFn = double (__fastcall*)(void*, void*, float*, void*);
    using RotateFn = double (__fastcall*)(void*, int, int, void*, void*);
    using BrushDragFn = void (__fastcall*)(void*, long long, long long);
    using VoidFn = void (__fastcall*)();
    using IsOpenFn = bool (__fastcall*)();
    using UndoFn = double (__fastcall*)(void*, void*, void*, void*);
    MoveFn g_move = nullptr; RotateFn g_rotate = nullptr; BrushDragFn g_brushDrag = nullptr; VoidFn g_undoEnd = nullptr; UndoFn g_undoUndo = nullptr;
    VoidFn g_undo = nullptr; IsOpenFn g_isOpen = nullptr; const long long* g_count = nullptr;

    bool      g_reverting = false, g_posted = false;
    int       g_steps = 0;        // finished here while view only, to be taken back
    long long g_stack = 0;        // steps on the stack after the last of them
    unsigned long long g_told = 0;

    void Revert()
    {
        g_posted = false;
        if (g_isOpen()) return;                                       // the end of that step posts again
        if (!net::ViewOnly() || *g_count != g_stack) g_steps = 0;     // a map load emptied the stack
        g_reverting = true;
        for (; g_steps > 0; --g_steps) g_undo();
        g_reverting = false;
    }

    double __fastcall hk_Move(void* origin, void* dir, float* delta, void* total)
    {
        if (net::ViewOnly()) { if (delta && (delta[0] || delta[1] || delta[2])) viewonly::Tell(); return 0; }
        return g_move(origin, dir, delta, total);
    }
    double __fastcall hk_Rotate(void* inst, int x, int y, void* origin, void* dir)
    {
        if (net::ViewOnly()) { viewonly::Tell(); return 0; }
        return g_rotate(inst, x, y, origin, dir);
    }
    void __fastcall hk_BrushDrag(void* view, long long x, long long y)
    {
        if (net::ViewOnly()) { viewonly::Tell(); return; }
        g_brushDrag(view, x, y);
    }
    // Radiant's callers still use the selection after this returns, so the step is taken back from the message loop
    void __fastcall hk_UndoEnd()
    {
        const bool mine = net::ViewOnly() && !g_reverting && g_isOpen();
        g_undoEnd();
        if (!mine) return;
        ++g_steps; g_stack = *g_count;
        viewonly::Tell();
        if (!g_posted) { g_posted = true; mt::Post([] { Revert(); }); }
    }
    double __fastcall hk_UndoUndo(void* from, void* to, void* fromIds, void* toIds)
    {
        if (net::ViewOnly() && !g_reverting) { viewonly::Tell(); return 0; }
        return g_undoUndo(from, to, fromIds, toIds);
    }

    template <typename F> bool Hook(uintptr_t address, F detour, F& original)
    {
        void* target = rp::host->RadiantAddress(rp::self, address); void* o = nullptr;
        if (!target || !rp::host->Detour(rp::self, target, reinterpret_cast<void*>(detour), &o) || !o) return false;
        original = reinterpret_cast<F>(o);
        return true;
    }
}

namespace viewonly
{
    void Install()
    {
        if (!rp::Has(&rp::host->Detour) || !rp::host->Detour || !rp::host->RadiantAddress) return;
        g_undo = reinterpret_cast<VoidFn>(rp::host->RadiantAddress(rp::self, kUndo));
        g_isOpen = reinterpret_cast<IsOpenFn>(rp::host->RadiantAddress(rp::self, kUndoIsOpen));
        g_count = static_cast<const long long*>(rp::host->RadiantAddress(rp::self, kUndoCount));
        bool ok = Hook(kMoveSelection, &hk_Move, g_move) && Hook(kMouseRotate, &hk_Rotate, g_rotate) && Hook(kNewBrushDrag, &hk_BrushDrag, g_brushDrag);
        ok = ok && g_undo && g_isOpen && g_count && Hook(kUndoUndo, &hk_UndoUndo, g_undoUndo) && Hook(kUndoEnd, &hk_UndoEnd, g_undoEnd);
        if (!ok) LOG("view only: not every edit can be stopped here, the check with the host brings its version back");
    }

    void Tell()
    {
        const unsigned long long now = GetTickCount64();
        if (g_told && now - g_told < 30000) return;
        g_told = now;
        presence::Notice("The host set you to view only, so you can't change the map.");
    }
}
