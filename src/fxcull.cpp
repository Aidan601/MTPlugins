#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>
#include "fxcull.h"
#include "detours.h"
#include "hooks.h"
#include "qt.h"
#include "scene.h"
#include "radiant_addrs.h"
#include "log.h"

namespace
{
    // What Radiant's playback update hands the fx step
    struct FxView { float origin[3], axis[9], tanX, tanY, zfar; int flags; void* unused; float width, height; char byte80; char pad[3]; int planeCount; float planes[24]; };
    static_assert(offsetof(FxView, tanX) == 48 && offsetof(FxView, unused) == 64 && offsetof(FxView, width) == 72 && offsetof(FxView, planeCount) == 84, "FxView layout");

    using StepFn  = void (__fastcall*)(unsigned timeMs, int dtMs, const FxView* view);
    using BuildFn = __int64 (__fastcall*)(void* dst, const float* size, void*, const float* origin, const float* axis, float tanX, float tanY, float zfar, int, unsigned char, int planes, const float*);
    using BoxFn   = unsigned (__fastcall*)(BYTE* sys, const float* mins, const float* maxs, unsigned char flags);
    using SpawnFn = bool (__fastcall*)(const BYTE* cam, const BYTE* elem, const float* origin);
    using FadeFn  = float (__fastcall*)(const BYTE* draw, const float* origin);
    using OutsideFn = bool (__fastcall*)(const BYTE* cam, unsigned planes, const float* mins, const float* maxs);
    using UpdateFn = __int64 (__fastcall*)(void* sys, const BYTE* effect, float);
    using OneShotFn = __int64 (__fastcall*)(void* sys, const BYTE* effect, void*, void*, __int64);
    using LoopingFn = __int64 (__fastcall*)(void* sys, const BYTE* effect, void*, void*, __int64, __int64, __int64, __int64, __int64, __int64);
    using TrailFn = __int64 (__fastcall*)(void* sys, const BYTE* effect, void*, void*, __int64, __int64, __int64, __int64, __int64, __int64, __int64);
    using PlayFn  = __int64 (__fastcall*)(BYTE* entityFx, void* matrix, float scale);
    StepFn o_step; BoxFn o_box; SpawnFn o_spawn; FadeFn o_fade;
    UpdateFn o_update; OneShotFn o_oneShot; LoopingFn o_looping; TrailFn o_trail; PlayFn o_play;

    template <class T> T* Global(uintptr_t a) { return reinterpret_cast<T*>(rt::Rva(a)); }
    template <class T> T Func(uintptr_t a) { return reinterpret_cast<T>(rt::Rva(a)); }
    template <class T> T At(const void* p, size_t off) { return *reinterpret_cast<const T*>(static_cast<const BYTE*>(p) + off); }

    struct alignas(16) Frozen { BYTE cam[384]; unsigned tests; bool one; };
    Frozen g_slots[8];                           // written in turn, a worker may still read the previous one
    unsigned g_nextSlot = 0;
    std::atomic<const Frozen*> g_frozen{ nullptr };

    // Origins of the user's last steps. A judging camera with another origin belongs to a plugin's own step (FX Browser).
    constexpr unsigned kUserOrigins = 4;
    std::atomic<uint32_t> g_userOrigin[kUserOrigins][3];
    unsigned g_nextOrigin = 0;

    struct Request { const void* owner; uint64_t instance; float view[14]; unsigned tests, unused; };
    std::vector<Request> g_requests;             // the first one is applied
    std::vector<const void*> g_expired;          // owners whose placement ended
    int  g_hooked = -1, g_hookedOne = -1;        // -1 = not tried yet, One: the hooks that know the effect
    int  g_routineDepth = 0;
    bool g_haveTickOrigin = false;
    float g_tickOrigin[3];                       // the user's view as the tick started, relative to the scope
    std::atomic<uint64_t> g_steps, g_otherSteps, g_spawnTests, g_boxTests, g_fadeTests, g_changed, g_leftAlone;

    // ---- one placement: its effect is found by the playback handle, never by a kept pointer ----
    std::atomic<uint32_t> g_target{ 0 };         // 0 = no live effect
    std::atomic<uint32_t> g_bounds{ 0 }, g_boundsLive{ 0 };
    uint32_t g_lastTarget = 0, g_starts = 0;
    int  g_lastSpawn = 0;
    bool g_playing = false;                      // false: stopped or burnt out, its handle is still good
    thread_local const BYTE* t_effect = nullptr; // the effect this thread is updating
    thread_local bool t_placing = false;         // the placement's effect is being started, it has no handle yet

    bool IsTarget(const BYTE* effect)            // the effect or one it spawned
    {
        const uint32_t t = g_target.load(std::memory_order_relaxed);
        return t && effect && (At<uint32_t>(effect, rt::off_FxEffect_Handle) == t || At<uint32_t>(effect, rt::off_FxEffect_Root) == t);
    }

    struct Effect
    {
        const BYTE* before;
        explicit Effect(const BYTE* e) : before(t_effect) { t_effect = e; }
        ~Effect() { t_effect = before; }
    };

    const int kHostOwner = 0;                    // the command channel's request

    uint32_t Bits(float f) { uint32_t b; memcpy(&b, &f, 4); return b; }

    bool ReadView(float out[14])
    {
        BYTE* cam = static_cast<BYTE*>(hooks::CamWndObject());
        if (!cam) return false;
        Func<float* (__fastcall*)(void*, float*)>(rt::Cam_ViewSetup)(cam, out);
        return true;
    }

    void ToScope(const float view[14], float origin[3], float axis[9])
    {
        Func<void (__fastcall*)(const float*, const float*, float*)>(rt::PointToLocal)(Global<float>(rt::g_scopePlacement), view, origin);
        memcpy(axis, view + 3, 9 * sizeof(float));
        for (int i = 0; i < 3; ++i) Func<void (__fastcall*)(float*)>(rt::AxisToLocal)(axis + i * 3);
    }

    bool Build(const float view[14], BYTE* dst)
    {
        BYTE* cam = static_cast<BYTE*>(hooks::CamWndObject());
        if (!cam) return false;
        float origin[3], axis[9];
        ToScope(view, origin, axis);
        const float size[2] = { float(*reinterpret_cast<int*>(cam + rt::off_CamWnd_HudW)), float(*reinterpret_cast<int*>(cam + rt::off_CamWnd_HudH)) };
        memset(dst, 0, rt::kFxCameraSize);
        Func<BuildFn>(rt::Fx_BuildCamera)(dst, size, nullptr, origin, axis, view[13], view[12], 131072.0f, 0, 0, 0, nullptr);
        *reinterpret_cast<int*>(dst + rt::off_FxCam_Valid) = 1;
        return true;
    }

    bool Usable(const float v[14])
    {
        for (int i = 0; i < 14; ++i) if (!std::isfinite(v[i]) || fabsf(v[i]) > 1e6f) return false;
        for (int a = 0; a < 3; ++a)
        {
            const float* x = v + 3 + a * 3; const float* y = v + 3 + (a + 1) % 3 * 3;
            if (fabsf(x[0] * x[0] + x[1] * x[1] + x[2] * x[2] - 1.0f) > 0.002f) return false;
            if (fabsf(x[0] * y[0] + x[1] * y[1] + x[2] * y[2]) > 0.01f) return false;
        }
        return v[12] > 0.0001f && v[13] > 0.0001f && v[12] < 1000.0f && v[13] < 1000.0f;
    }

    // Any thread. A camera without planes belongs to a spawn that asked for no culling.
    const Frozen* For(const BYTE* cam, unsigned test, const BYTE* effect)
    {
        const Frozen* f = g_frozen.load(std::memory_order_acquire);
        if (!f || !(f->tests & test) || *reinterpret_cast<const int*>(cam + rt::off_FxCam_Planes) <= 0) return nullptr;
        const uint32_t* o = reinterpret_cast<const uint32_t*>(cam);
        for (auto& u : g_userOrigin)
        {
            if (u[0].load(std::memory_order_relaxed) != o[0] || u[1].load(std::memory_order_relaxed) != o[1] || u[2].load(std::memory_order_relaxed) != o[2]) continue;
            if (!f->one || t_placing || IsTarget(effect)) return f;
            g_leftAlone.fetch_add(1, std::memory_order_relaxed);
            return nullptr;
        }
        return nullptr;
    }

    void NoteUserOrigin(const float origin[3])
    {
        const unsigned last = (g_nextOrigin + kUserOrigins - 1) % kUserOrigins;
        if (g_userOrigin[last][0] == Bits(origin[0]) && g_userOrigin[last][1] == Bits(origin[1]) && g_userOrigin[last][2] == Bits(origin[2])) return;
        for (int i = 0; i < 3; ++i) g_userOrigin[g_nextOrigin][i].store(Bits(origin[i]), std::memory_order_relaxed);
        g_nextOrigin = (g_nextOrigin + 1) % kUserOrigins;
    }

    void __fastcall hk_Step(unsigned timeMs, int dtMs, const FxView* view)
    {
        if (g_frozen.load(std::memory_order_relaxed) && view)
        {
            const bool user = g_routineDepth > 0 || (g_haveTickOrigin && !memcmp(view->origin, g_tickOrigin, sizeof g_tickOrigin));
            if (user) NoteUserOrigin(view->origin);
            ++(user ? g_steps : g_otherSteps);
        }
        o_step(timeMs, dtMs, view);
    }

    unsigned __fastcall hk_Box(BYTE* sys, const float* mins, const float* maxs, unsigned char flags)
    {
        const unsigned r = o_box(sys, mins, maxs, flags);
        const BYTE* cam = *reinterpret_cast<const int*>(sys + rt::off_FxCam_Valid) ? sys : sys + rt::kFxCameraSize;
        const Frozen* f = For(cam, MODTOOLS_FX_CULL_BOUNDS, t_effect);
        if (!f) return r;
        const bool outside = Func<OutsideFn>(rt::Fx_BoxOutside)(f->cam, *reinterpret_cast<const unsigned*>(f->cam + rt::off_FxCam_Planes), mins, maxs);
        const unsigned n = (r & ~1u) | (outside ? 1u : 0u);
        g_boxTests.fetch_add(1, std::memory_order_relaxed);
        if (f->one && t_effect && At<uint32_t>(t_effect, rt::off_FxEffect_Handle) == g_target.load(std::memory_order_relaxed))
        {
            g_bounds.store(outside ? MODTOOLS_FX_BOUNDS_OUTSIDE : MODTOOLS_FX_BOUNDS_INSIDE, std::memory_order_relaxed);
            g_boundsLive.store(r & 1 ? MODTOOLS_FX_BOUNDS_OUTSIDE : MODTOOLS_FX_BOUNDS_INSIDE, std::memory_order_relaxed);
        }
        if (n != r) g_changed.fetch_add(1, std::memory_order_relaxed);
        return n;
    }

    bool __fastcall hk_Spawn(const BYTE* cam, const BYTE* elem, const float* origin)
    {
        const Frozen* f = For(cam, MODTOOLS_FX_CULL_SPAWN, t_effect);
        if (!f) return o_spawn(cam, elem, origin);
        const bool r = o_spawn(f->cam, elem, origin);
        g_spawnTests.fetch_add(1, std::memory_order_relaxed);
        if (r != o_spawn(cam, elem, origin)) g_changed.fetch_add(1, std::memory_order_relaxed);
        return r;
    }

    float __fastcall hk_Fade(const BYTE* draw, const float* origin)
    {
        const BYTE* cam = *reinterpret_cast<const BYTE* const*>(draw + 88);
        const Frozen* f = cam ? For(cam, MODTOOLS_FX_CULL_FADE, At<const BYTE*>(draw, rt::off_FxDraw_Effect)) : nullptr;
        if (!f) return o_fade(draw, origin);
        alignas(16) BYTE state[96] = {};         // the two fields the fade reads
        memcpy(state + 72, draw + 72, 8);
        const BYTE* frozen = f->cam;
        memcpy(state + 88, &frozen, 8);
        const float r = o_fade(state, origin);
        g_fadeTests.fetch_add(1, std::memory_order_relaxed);
        if (r != o_fade(draw, origin)) g_changed.fetch_add(1, std::memory_order_relaxed);
        return r;
    }

    __int64 __fastcall hk_Update(void* sys, const BYTE* effect, float a3) { Effect e(effect); return o_update(sys, effect, a3); }
    __int64 __fastcall hk_OneShot(void* sys, const BYTE* effect, void* a3, void* a4, __int64 a5) { Effect e(effect); return o_oneShot(sys, effect, a3, a4, a5); }
    __int64 __fastcall hk_Looping(void* sys, const BYTE* effect, void* a3, void* a4, __int64 a5, __int64 a6, __int64 a7, __int64 a8, __int64 a9, __int64 a10)
    {
        Effect e(effect);
        return o_looping(sys, effect, a3, a4, a5, a6, a7, a8, a9, a10);
    }
    __int64 __fastcall hk_Trail(void* sys, const BYTE* effect, void* a3, void* a4, __int64 a5, __int64 a6, __int64 a7, __int64 a8, __int64 a9, __int64 a10, __int64 a11)
    {
        Effect e(effect);
        return o_trail(sys, effect, a3, a4, a5, a6, a7, a8, a9, a10, a11);
    }

    // The placement's EntityFx, null once the instance ended
    const BYTE* EntityFx(uint64_t instance)
    {
        const void* inst = scene::InstOf(instance);
        const BYTE* einst = inst ? At<const BYTE*>(inst, rt::off_BInst_EntityInst) : nullptr;
        return einst && At<const BYTE*>(einst, rt::off_EInst_Fx) == einst ? einst + rt::off_EInst_Fx : nullptr;
    }

    const BYTE* EffectOf(const BYTE* entityFx)
    {
        const uint32_t handle = At<uint32_t>(entityFx, rt::off_EntityFx_Handle);
        return handle ? Func<const BYTE* (__fastcall*)(int, unsigned)>(rt::Fx_ByHandle)(0, handle) : nullptr;
    }

    bool Playing(const BYTE* effect)
    {
        const uint64_t status = At<uint64_t>(effect, rt::off_FxEffect_Status);
        return (status & 0x10000) || (status & 0x3FFF) > 2;
    }

    bool PlaysEffects(const BYTE* entityFx)
    {
        const BYTE* ent = At<const BYTE*>(At<const BYTE*>(entityFx, 0), rt::off_EInst_Entity);
        const BYTE* eclass = ent ? At<const BYTE*>(ent, rt::off_Entity_EClass) : nullptr;
        return eclass && ((At<int>(eclass, rt::off_EClass_Flags) & 0x200) || At<const void*>(ent, rt::off_Entity_FxClass));
    }

    void FindTarget()
    {
        const BYTE* fx = !g_requests.empty() && g_requests[0].instance ? EntityFx(g_requests[0].instance) : nullptr;
        const BYTE* effect = fx ? EffectOf(fx) : nullptr;
        const uint32_t handle = effect ? At<uint32_t>(effect, rt::off_FxEffect_Handle) : 0;
        const int spawn = effect ? At<int>(effect, rt::off_FxEffect_SpawnMs) : 0;
        g_playing = effect && Playing(effect);
        if (handle && (handle != g_lastTarget || spawn != g_lastSpawn)) { g_lastTarget = handle; g_lastSpawn = spawn; ++g_starts; g_bounds = 0; g_boundsLive = 0; }
        g_target.store(handle, std::memory_order_relaxed);
    }

    __int64 __fastcall hk_Play(BYTE* entityFx, void* matrix, float scale)
    {
        if (g_requests.empty() || !g_requests[0].instance || EntityFx(g_requests[0].instance) != entityFx) return o_play(entityFx, matrix, scale);
        t_placing = true;
        const __int64 r = o_play(entityFx, matrix, scale);
        t_placing = false;
        FindTarget();
        return r;
    }

    bool InstallOne()
    {
        if (g_hookedOne >= 0) return g_hookedOne == 1;
        auto add = [](uintptr_t a, void* fn, void** o) { return detours::Add(nullptr, reinterpret_cast<void*>(rt::Rva(a)), fn, o, true); };
        const bool ok = add(rt::Fx_UpdateEffect, reinterpret_cast<void*>(&hk_Update), reinterpret_cast<void**>(&o_update))
            && add(rt::Fx_SpawnOneShot, reinterpret_cast<void*>(&hk_OneShot), reinterpret_cast<void**>(&o_oneShot))
            && add(rt::Fx_SpawnLooping, reinterpret_cast<void*>(&hk_Looping), reinterpret_cast<void**>(&o_looping))
            && add(rt::Fx_UpdateTrail, reinterpret_cast<void*>(&hk_Trail), reinterpret_cast<void**>(&o_trail))
            && add(rt::Fx_EntityPlay, reinterpret_cast<void*>(&hk_Play), reinterpret_cast<void**>(&o_play));
        detours::Apply();
        g_hookedOne = ok ? 1 : 0;
        LOG("fxcull: %s", ok ? "single effect hooks installed" : "single effect hooks refused");
        return ok;
    }

    bool Install()
    {
        if (g_hooked >= 0) return g_hooked == 1;
        auto add = [](uintptr_t a, void* fn, void** o) { return detours::Add(nullptr, reinterpret_cast<void*>(rt::Rva(a)), fn, o, true); };
        const bool ok = add(rt::Fx_Step, reinterpret_cast<void*>(&hk_Step), reinterpret_cast<void**>(&o_step))
            && add(rt::Fx_CullBox, reinterpret_cast<void*>(&hk_Box), reinterpret_cast<void**>(&o_box))
            && add(rt::Fx_CullForSpawn, reinterpret_cast<void*>(&hk_Spawn), reinterpret_cast<void**>(&o_spawn))
            && add(rt::Fx_DistanceFade, reinterpret_cast<void*>(&hk_Fade), reinterpret_cast<void**>(&o_fade));
        detours::Apply();
        g_hooked = ok ? 1 : 0;
        LOG("fxcull: %s", ok ? "hooks installed" : "hooks refused, no culling override");
        return ok;
    }

    void Publish()
    {
        if (g_requests.empty()) { g_frozen.store(nullptr, std::memory_order_release); return; }
        Frozen& f = g_slots[g_nextSlot++ % 8];
        f.tests = g_requests[0].tests;
        f.one = g_requests[0].instance != 0;
        if (!Build(g_requests[0].view, f.cam)) { g_frozen.store(nullptr, std::memory_order_release); return; }
        g_frozen.store(&f, std::memory_order_release);
    }

    void ResetCounters() { g_leftAlone = 0; g_lastTarget = 0; g_starts = 0; g_bounds = 0; g_boundsLive = 0; g_steps = 0; g_otherSteps = 0; g_spawnTests = 0; g_boxTests = 0; g_fadeTests = 0; g_changed = 0; }

    void SetExpired(const void* owner, bool on)
    {
        g_expired.erase(std::remove(g_expired.begin(), g_expired.end(), owner), g_expired.end());
        if (on) g_expired.push_back(owner);
    }

    void DropExpired()
    {
        for (size_t i = 0; i < g_requests.size();)
        {
            const Request r = g_requests[i];
            if (!r.instance || EntityFx(r.instance)) { ++i; continue; }
            LOG("fxcull: the placement %llx ended, its culling view is released", r.instance);
            fxcull::Forget(r.owner);
            SetExpired(r.owner, true);
        }
    }

    const BYTE* OutlineInst()
    {
        const BYTE* mainWin = *Global<const BYTE*>(rt::g_pMainWin);
        const BYTE* children = mainWin ? At<const BYTE*>(mainWin, 64) : nullptr;
        BYTE* pane = children ? At<BYTE*>(children, rt::off_Children_FxOutline) : nullptr;
        if (!pane || !qt::IsA(pane, "EffectOutlinePane")) return nullptr;
        const BYTE* ui = At<const BYTE*>(pane, rt::off_FxOutline_Ui);
        const void* node = ui ? qt::SelectedSourceNode(At<void*>(ui, 16), At<void*>(pane, rt::off_FxOutline_Proxy)) : nullptr;
        // The row of a child effect names no instance, a row above it does
        for (int up = 0; node && up < 64; ++up, node = At<const void*>(node, rt::off_FxNode_Parent))
            if (const BYTE* inst = At<const BYTE*>(node, rt::off_FxNode_Inst)) return inst;
        return nullptr;
    }

    uint64_t OutlineId()
    {
        __try
        {
            const uint64_t id = scene::IdOfInst(OutlineInst());
            const BYTE* fx = id ? EntityFx(id) : nullptr;
            return fx && PlaysEffects(fx) ? id : 0;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
    }

    struct ListOut { std::string s; size_t count; };
    int ListOne(const ModToolsRenderInstance* i, void* user)
    {
        const BYTE* fx = EntityFx(i->id);
        if (!fx || !PlaysEffects(fx)) return 1;
        ListOut& o = *static_cast<ListOut*>(user);
        if (++o.count > 40) return 1;
        const BYTE* e = EffectOf(fx);
        char l[300];
        snprintf(l, sizeof l, "%llx ent %s depth %u at %.0f %.0f %.0f handle %x cull %d%s%s\n", i->id, i->entityGuid, i->depth, i->origin[0], i->origin[1], i->origin[2],
            At<uint32_t>(fx, rt::off_EntityFx_Handle), e ? At<BYTE>(e, rt::off_FxEffect_Culled) : -1, e && !Playing(e) ? " stopped" : "", e && IsTarget(e) ? " <- frozen" : "");
        o.s += l;
        return 1;
    }
}

namespace fxcull
{
    bool GetView(float out[14]) { return rt::VerifyBinary() && ReadView(out); }

    uint64_t OutlineInstance() { return rt::VerifyBinary() ? OutlineId() : 0; }

    int Set(const void* owner, const float view[14], unsigned tests, uint64_t instance)
    {
        if (!view) { Forget(owner); return 1; }
        if (!tests) tests = MODTOOLS_FX_CULL_ALL;
        if ((tests & ~unsigned(MODTOOLS_FX_CULL_ALL)) || !Usable(view) || !Install()) return 0;
        if (instance)
        {
            const BYTE* fx = EntityFx(instance);
            if (!fx || !PlaysEffects(fx) || !InstallOne()) return 0;
        }
        SetExpired(owner, false);
        Request r{ owner, instance, {}, tests, 0 };
        memcpy(r.view, view, sizeof r.view);
        const uint64_t before = g_requests.empty() ? ~0ull : g_requests[0].instance;
        size_t i = 0;
        while (i < g_requests.size() && g_requests[i].owner != owner) ++i;
        if (i == g_requests.size()) g_requests.push_back(r);
        else if (!memcmp(&g_requests[i], &r, sizeof r)) return 1;
        else g_requests[i] = r;
        if (i == 0) { if (before != instance) ResetCounters(); FindTarget(); Publish(); }
        return g_frozen.load() ? 1 : 0;
    }

    int Status(const void* owner, ModToolsFxCullingStatus* out)
    {
        DropExpired();
        FindTarget();
        int state = MODTOOLS_FX_CULLING_OFF;
        const Request* mine = nullptr;
        for (size_t i = 0; i < g_requests.size(); ++i)
            if (g_requests[i].owner == owner)
            {
                mine = &g_requests[i];
                state = i ? MODTOOLS_FX_CULLING_BUSY : mine->instance && !g_playing ? MODTOOLS_FX_CULLING_NO_EFFECT : g_steps ? MODTOOLS_FX_CULLING_ACTIVE : MODTOOLS_FX_CULLING_WAITING;
            }
        if (std::find(g_expired.begin(), g_expired.end(), owner) != g_expired.end()) state = MODTOOLS_FX_CULLING_EXPIRED;
        if (state == MODTOOLS_FX_CULLING_OFF && g_hooked == 0) state = MODTOOLS_FX_CULLING_UNSUPPORTED;
        if (out && out->size >= offsetof(ModToolsFxCullingStatus, instance))      // the fields from instance on came with 1.5.0
        {
            ModToolsFxCullingStatus st = {};
            st.size = out->size;
            st.state = state;
            st.steps = g_steps; st.spawnTests = g_spawnTests; st.boundsTests = g_boxTests; st.fadeTests = g_fadeTests; st.changed = g_changed;
            st.instance = mine ? mine->instance : 0;
            if (mine == g_requests.data() && st.instance) { st.otherTests = g_leftAlone; st.effectStarts = g_starts; st.bounds = g_bounds; st.boundsLive = g_boundsLive; }
            memcpy(out, &st, std::min<size_t>(out->size, sizeof st));
        }
        return state;
    }

    int InstanceStatus(uint64_t instance, ModToolsFxInstance* out)
    {
        if (!out || out->size < sizeof *out || !rt::VerifyBinary()) return 0;
        const BYTE* fx = EntityFx(instance);
        if (!fx || !PlaysEffects(fx)) return 0;
        out->playing = out->bounds = out->overridden = 0;
        const BYTE* e = EffectOf(fx);
        if (!e || !Playing(e)) return 1;
        out->playing = 1;
        const Frozen* f = g_frozen.load(std::memory_order_acquire);
        out->overridden = f && (f->tests & MODTOOLS_FX_CULL_BOUNDS) && (!f->one || IsTarget(e)) ? 1 : 0;
        const BYTE* def = Func<const BYTE* (__fastcall*)(int)>(rt::Fx_DefByHandle)(At<int>(e, rt::off_FxEffect_Def));
        if (!def || !(At<uint16_t>(def, rt::off_FxDef_Flags) & 4)) return 1;
        // The update time stands still while an effect is culled, so only a clear bit needs it
        if (At<BYTE>(e, rt::off_FxEffect_Culled) & 1) out->bounds = MODTOOLS_FX_BOUNDS_OUTSIDE;
        else if (At<int>(e, rt::off_FxEffect_UpdatedMs) != At<int>(e, rt::off_FxEffect_SpawnMs)) out->bounds = MODTOOLS_FX_BOUNDS_INSIDE;
        return 1;
    }

    void Forget(const void* owner)
    {
        SetExpired(owner, false);
        for (size_t i = 0; i < g_requests.size(); ++i)
            if (g_requests[i].owner == owner)
            {
                g_requests.erase(g_requests.begin() + i);
                if (i == 0) { ResetCounters(); FindTarget(); Publish(); }
                return;
            }
    }

    void ClearAll(const char* why)
    {
        if (g_requests.empty()) return;
        LOG("fxcull: culling view released (%s)", why);
        for (const Request& r : g_requests) if (r.instance) SetExpired(r.owner, true);
        g_requests.clear();
        ResetCounters();
        FindTarget();
        Publish();
    }

    void BeginTick()
    {
        g_haveTickOrigin = false;
        if (!g_frozen.load(std::memory_order_relaxed) || g_routineDepth) return;
        DropExpired();
        FindTarget();
        if (g_requests.empty()) return;
        float v[14], axis[9];
        if (!ReadView(v)) return;
        ToScope(v, g_tickOrigin, axis);
        g_haveTickOrigin = true;
    }
    void EnterRoutine() { ++g_routineDepth; }
    void LeaveRoutine() { --g_routineDepth; }

    std::string Command(const std::string& args)
    {
        if (!rt::VerifyBinary()) return "unknown Radiant build";
        char b[900];
        float v[14];
        unsigned tests = 0;
        if (args == "off") { Forget(&kHostOwner); return "off"; }
        if (args.rfind("freeze", 0) == 0)
        {
            sscanf_s(args.c_str() + 6, "%u", &tests);
            if (!GetView(v)) return "no 3D view";
            if (!Set(&kHostOwner, v, tests)) return "refused";
        }
        else if (args.rfind("view ", 0) == 0)
        {
            if (sscanf_s(args.c_str() + 5, "%f %f %f %f %f %f %f %f %f %f %f %f %f %f", v, v + 1, v + 2, v + 3, v + 4, v + 5, v + 6, v + 7, v + 8, v + 9, v + 10, v + 11, v + 12, v + 13) != 14) return "14 numbers";
            if (!Set(&kHostOwner, v, 0)) return "refused";
        }
        else if (args.rfind("one", 0) == 0)      // the outline's selection, or an id of "list"
        {
            uint64_t id = 0;
            if (sscanf_s(args.c_str() + 3, "%llx %u", &id, &tests) < 1 || id < 16) { tests = unsigned(id); id = OutlineInstance(); }
            if (!id) return "no effect selected in the FX Outline";
            if (!GetView(v)) return "no 3D view";
            if (!Set(&kHostOwner, v, tests, id)) return "refused";
        }
        else if (args == "list")
        {
            ListOut o{};
            scene::ForEach(&ListOne, &o);
            snprintf(b, sizeof b, "%zu placed effects, FX Outline selection %llx", o.count, OutlineInstance());
            return o.s + b;
        }
        else if (args == "check")            // our build of the live view against the engine's own current camera
        {
            BYTE* sys = *Global<int>(rt::g_fxSystemCount) > 0 ? *Global<BYTE*>(rt::g_fxSystems) : nullptr;
            alignas(16) BYTE mine[384];
            if (!sys || !GetView(v) || !Build(v, mine)) return "no fx system or view";
            int diff = 0, first = -1;
            float worst = 0;
            for (int i = 0; i < 360; i += 4)
                if (memcmp(sys + i, mine + i, 4))
                {
                    ++diff;
                    if (first < 0) first = i;
                    worst = std::fmax(worst, fabsf(*reinterpret_cast<float*>(sys + i) - *reinterpret_cast<float*>(mine + i)));
                }
            snprintf(b, sizeof b, "camera check: %d of 90 words differ, first at +%d, worst %g; planes engine %d mine %d", diff, first, worst, *reinterpret_cast<int*>(sys + 148), *reinterpret_cast<int*>(mine + 148));
            return b;
        }
        else if (args != "status" && !args.empty()) return "fxcull freeze [tests] | one [id] [tests] | view <14 numbers> | off | status | list | check";
        const bool have = GetView(v);
        const char* names[] = { "off", "waiting", "active", "unsupported", "busy", "no live effect", "expired" };
        const Request* r = g_requests.empty() ? nullptr : &g_requests[0];
        snprintf(b, sizeof b, "fxcull: %s, %zu request(s), tests %u | user steps %llu, other steps %llu | substituted: spawn %llu, bounds %llu, fade %llu, %llu came out differently | frozen %.1f %.1f %.1f fwd %.3f %.3f %.3f | live %.1f %.1f %.1f fwd %.3f %.3f %.3f left %.3f %.3f %.3f up %.3f %.3f %.3f tan %.4f %.4f",
            names[Status(r ? r->owner : &kHostOwner, nullptr)], g_requests.size(), r ? r->tests : 0, g_steps.load(), g_otherSteps.load(), g_spawnTests.load(), g_boxTests.load(), g_fadeTests.load(), g_changed.load(),
            r ? r->view[0] : 0, r ? r->view[1] : 0, r ? r->view[2] : 0, r ? r->view[3] : 0, r ? r->view[4] : 0, r ? r->view[5] : 0,
            have ? v[0] : 0, have ? v[1] : 0, have ? v[2] : 0, have ? v[3] : 0, have ? v[4] : 0, have ? v[5] : 0, have ? v[6] : 0, have ? v[7] : 0, have ? v[8] : 0, have ? v[9] : 0, have ? v[10] : 0, have ? v[11] : 0, have ? v[12] : 0, have ? v[13] : 0);
        std::string s = b;
        if (r && r->instance)
        {
            snprintf(b, sizeof b, " | placement %llx handle %x starts %u, %llu tests of others left alone, bounds %u live %u", r->instance, g_target.load(), g_starts, g_leftAlone.load(), g_bounds.load(), g_boundsLive.load());
            s += b;
        }
        return s;
    }
}
