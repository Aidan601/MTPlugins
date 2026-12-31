#include <windows.h>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>
#include "fxcull.h"
#include "detours.h"
#include "hooks.h"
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
    StepFn o_step; BoxFn o_box; SpawnFn o_spawn; FadeFn o_fade;

    template <class T> T* Global(uintptr_t a) { return reinterpret_cast<T*>(rt::Rva(a)); }
    template <class T> T Func(uintptr_t a) { return reinterpret_cast<T>(rt::Rva(a)); }

    struct alignas(16) Frozen { BYTE cam[384]; unsigned tests; };
    Frozen g_slots[8];                           // written in turn, a worker may still read the previous one
    unsigned g_nextSlot = 0;
    std::atomic<const Frozen*> g_frozen{ nullptr };

    // Origins of the user's last steps. A judging camera with another origin belongs to a plugin's own step (FX Browser).
    constexpr unsigned kUserOrigins = 4;
    std::atomic<uint32_t> g_userOrigin[kUserOrigins][3];
    unsigned g_nextOrigin = 0;

    struct Request { const void* owner; float view[14]; unsigned tests; };
    std::vector<Request> g_requests;             // the first one is applied
    int  g_hooked = -1;                          // -1 = not tried yet
    int  g_routineDepth = 0;
    bool g_haveTickOrigin = false;
    float g_tickOrigin[3];                       // the user's view as the tick started, relative to the scope
    std::atomic<uint64_t> g_steps, g_otherSteps, g_spawnTests, g_boxTests, g_fadeTests, g_changed;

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
    const Frozen* For(const BYTE* cam, unsigned test)
    {
        const Frozen* f = g_frozen.load(std::memory_order_acquire);
        if (!f || !(f->tests & test) || *reinterpret_cast<const int*>(cam + rt::off_FxCam_Planes) <= 0) return nullptr;
        const uint32_t* o = reinterpret_cast<const uint32_t*>(cam);
        for (auto& u : g_userOrigin)
            if (u[0].load(std::memory_order_relaxed) == o[0] && u[1].load(std::memory_order_relaxed) == o[1] && u[2].load(std::memory_order_relaxed) == o[2]) return f;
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
        const Frozen* f = For(cam, MODTOOLS_FX_CULL_BOUNDS);
        if (!f) return r;
        const bool outside = Func<OutsideFn>(rt::Fx_BoxOutside)(f->cam, *reinterpret_cast<const unsigned*>(f->cam + rt::off_FxCam_Planes), mins, maxs);
        const unsigned n = (r & ~1u) | (outside ? 1u : 0u);
        g_boxTests.fetch_add(1, std::memory_order_relaxed);
        if (n != r) g_changed.fetch_add(1, std::memory_order_relaxed);
        return n;
    }

    bool __fastcall hk_Spawn(const BYTE* cam, const BYTE* elem, const float* origin)
    {
        const Frozen* f = For(cam, MODTOOLS_FX_CULL_SPAWN);
        if (!f) return o_spawn(cam, elem, origin);
        const bool r = o_spawn(f->cam, elem, origin);
        g_spawnTests.fetch_add(1, std::memory_order_relaxed);
        if (r != o_spawn(cam, elem, origin)) g_changed.fetch_add(1, std::memory_order_relaxed);
        return r;
    }

    float __fastcall hk_Fade(const BYTE* draw, const float* origin)
    {
        const BYTE* cam = *reinterpret_cast<const BYTE* const*>(draw + 88);
        const Frozen* f = cam ? For(cam, MODTOOLS_FX_CULL_FADE) : nullptr;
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
        if (!Build(g_requests[0].view, f.cam)) { g_frozen.store(nullptr, std::memory_order_release); return; }
        g_frozen.store(&f, std::memory_order_release);
    }

    void ResetCounters() { g_steps = 0; g_otherSteps = 0; g_spawnTests = 0; g_boxTests = 0; g_fadeTests = 0; g_changed = 0; }
}

namespace fxcull
{
    bool GetView(float out[14]) { return rt::VerifyBinary() && ReadView(out); }

    int Set(const void* owner, const float view[14], unsigned tests)
    {
        if (!view) { Forget(owner); return 1; }
        if (!tests) tests = MODTOOLS_FX_CULL_ALL;
        if ((tests & ~unsigned(MODTOOLS_FX_CULL_ALL)) || !Usable(view) || !Install()) return 0;
        Request r{ owner, {}, tests };
        memcpy(r.view, view, sizeof r.view);
        const bool wasEmpty = g_requests.empty();
        size_t i = 0;
        while (i < g_requests.size() && g_requests[i].owner != owner) ++i;
        if (i == g_requests.size()) g_requests.push_back(r);
        else if (!memcmp(&g_requests[i], &r, sizeof r)) return 1;
        else g_requests[i] = r;
        if (i == 0) { if (wasEmpty) ResetCounters(); Publish(); }
        return g_frozen.load() ? 1 : 0;
    }

    int Status(const void* owner, ModToolsFxCullingStatus* out)
    {
        int state = MODTOOLS_FX_CULLING_OFF;
        for (size_t i = 0; i < g_requests.size(); ++i)
            if (g_requests[i].owner == owner) state = i ? MODTOOLS_FX_CULLING_BUSY : g_steps ? MODTOOLS_FX_CULLING_ACTIVE : MODTOOLS_FX_CULLING_WAITING;
        if (state == MODTOOLS_FX_CULLING_OFF && g_hooked == 0) state = MODTOOLS_FX_CULLING_UNSUPPORTED;
        if (out && out->size >= sizeof *out)
        {
            out->state = state;
            out->steps = g_steps; out->spawnTests = g_spawnTests; out->boundsTests = g_boxTests; out->fadeTests = g_fadeTests; out->changed = g_changed;
        }
        return state;
    }

    void Forget(const void* owner)
    {
        for (size_t i = 0; i < g_requests.size(); ++i)
            if (g_requests[i].owner == owner)
            {
                g_requests.erase(g_requests.begin() + i);
                if (i == 0) { ResetCounters(); Publish(); }
                return;
            }
    }

    void ClearAll(const char* why)
    {
        if (g_requests.empty()) return;
        LOG("fxcull: culling view released (%s)", why);
        g_requests.clear();
        ResetCounters();
        Publish();
    }

    void BeginTick()
    {
        g_haveTickOrigin = false;
        if (!g_frozen.load(std::memory_order_relaxed) || g_routineDepth) return;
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
        else if (args != "status" && !args.empty()) return "fxcull freeze [tests] | view <14 numbers> | off | status | check";
        const bool have = GetView(v);
        const char* names[] = { "off", "waiting", "active", "unsupported", "busy" };
        const Request* r = g_requests.empty() ? nullptr : &g_requests[0];
        snprintf(b, sizeof b, "fxcull: %s, %zu request(s), tests %u | user steps %llu, other steps %llu | substituted: spawn %llu, bounds %llu, fade %llu, %llu came out differently | frozen %.1f %.1f %.1f fwd %.3f %.3f %.3f | live %.1f %.1f %.1f fwd %.3f %.3f %.3f left %.3f %.3f %.3f up %.3f %.3f %.3f tan %.4f %.4f",
            names[Status(r ? r->owner : &kHostOwner, nullptr)], g_requests.size(), r ? r->tests : 0, g_steps.load(), g_otherSteps.load(), g_spawnTests.load(), g_boxTests.load(), g_fadeTests.load(), g_changed.load(),
            r ? r->view[0] : 0, r ? r->view[1] : 0, r ? r->view[2] : 0, r ? r->view[3] : 0, r ? r->view[4] : 0, r ? r->view[5] : 0,
            have ? v[0] : 0, have ? v[1] : 0, have ? v[2] : 0, have ? v[3] : 0, have ? v[4] : 0, have ? v[5] : 0, have ? v[6] : 0, have ? v[7] : 0, have ? v[8] : 0, have ? v[9] : 0, have ? v[10] : 0, have ? v[11] : 0, have ? v[12] : 0, have ? v[13] : 0);
        return b;
    }
}
