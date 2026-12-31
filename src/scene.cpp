#include <windows.h>
#include <intrin.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "scene.h"
#include "detours.h"
#include "hooks.h"
#include "plugins.h"
#include "radiant_addrs.h"
#include "log.h"

namespace
{
    template <class T> T At(const void* p, size_t off) { return *reinterpret_cast<const T*>(static_cast<const BYTE*>(p) + off); }
    template <class T> T* Global(uintptr_t a) { return reinterpret_cast<T*>(rt::Rva(a)); }
    template <class T> T Func(uintptr_t a) { return reinterpret_cast<T>(rt::Rva(a)); }

    constexpr size_t kSlots = rt::kRecordSlots, kStride = rt::kBrushCacheArenaRecordStride, kHeader = rt::kBrushCacheArenaRecordOffset;
    constexpr unsigned kSlotBits = 20;

    using MeshesFn   = __int64 (__fastcall*)(char parallel, int category, char, int, char, void*, void*, void*);
    using DispatchFn = void (__fastcall*)(void** ctx, BYTE* record, int mask);
    using AddFn      = __int64 (__fastcall*)(BYTE* inst, const float* placement, float scale, void* args, int mask, char hidden);
    using SceneFn    = __int64 (__fastcall*)(void* cam, unsigned, int);
    MeshesFn o_meshes; DispatchFn o_dispatch; AddFn o_add; SceneFn o_scene;
    int g_hooked = -1;                           // -1 = not tried yet

    // ---- records: identity and what counts as a change ----
    struct Slot { uint64_t content; uint32_t generation; uint32_t pad; };
    Slot* g_slots = nullptr;                     // by arena slot
    std::atomic<uint64_t> g_revision{ 1 };
    int g_live = -1;                             // live records at the last look, a removal shows only there

    const BYTE* Pool() { return *Global<const BYTE*>(rt::g_BrushCacheArena); }
    size_t SlotOf(const BYTE* record) { return size_t(record - Pool() - kHeader) / kStride; }
    const BYTE* RecordAt(size_t slot) { return Pool() + slot * kStride + kHeader; }
    bool Live(size_t slot) { return At<uint64_t>(Pool() + slot * kStride, 0) == 0; }
    uint64_t IdOf(size_t slot) { return uint64_t(g_slots[slot].generation) << kSlotBits | slot; }

    uint64_t Mix(uint64_t h, const void* p, size_t n)
    {
        for (const BYTE* b = static_cast<const BYTE*>(p), *e = b + n; b != e; ++b) h = (h ^ *b) * 1099511628211ull;
        return h;
    }

    // Geometry and material revisions, placement, scale, model. Selection, passes and the hidden bit are left out.
    uint64_t Content(const BYTE* record)
    {
        uint64_t h = Mix(14695981039346656037ull, record + rt::off_Rec_Revisions, 5 * sizeof(int));
        h = Mix(h, record + rt::off_Rec_Placement, 13 * sizeof(float));
        h = Mix(h, record + rt::off_Rec_Inst, sizeof(void*));
        return Mix(h, record + rt::off_Rec_Model, sizeof(void*));
    }

    __int64 __fastcall hk_Add(BYTE* inst, const float* placement, float scale, void* args, int mask, char hidden)
    {
        const bool fresh = !At<const BYTE*>(inst, rt::off_BInst_RootCacheRecord);
        const __int64 r = o_add(inst, placement, scale, args, mask, hidden);
        const BYTE* record = At<const BYTE*>(inst, rt::off_BInst_RootCacheRecord);
        const size_t slot = record ? SlotOf(record) : kSlots;
        if (slot < kSlots)
        {
            const uint64_t c = Content(record);
            if (fresh) ++g_slots[slot].generation;
            if (fresh || c != g_slots[slot].content) g_revision.fetch_add(1, std::memory_order_relaxed);
            g_slots[slot].content = c;
        }
        return r;
    }

    template <class F> void EachRecord(F f)      // f(slot, record), false stops
    {
        const int live = At<int>(Global<BYTE>(rt::g_BrushCacheArena), rt::off_RecordPool_Live);
        int seen = 0;
        for (size_t slot = 0; slot < kSlots && seen < live; ++slot)
            if (Live(slot)) { ++seen; if (!f(slot, RecordAt(slot))) return; }
    }

    uint64_t CurrentRevision()
    {
        const int live = At<int>(Global<BYTE>(rt::g_BrushCacheArena), rt::off_RecordPool_Live);
        if (live != g_live) { g_live = live; g_revision.fetch_add(1, std::memory_order_relaxed); }
        return g_revision.load(std::memory_order_relaxed);
    }

    // ---- prefab nesting: BrushInst inside an interior -> the BrushInst of the placed prefab around it ----
    struct Parent { const BYTE* outer; const BYTE* root; uint32_t depth; };
    std::unordered_map<const BYTE*, Parent> g_parents;
    std::unordered_set<const BYTE*> g_ownBrushes;  // BrushInsts of the open prefab's own file, empty outside prefabs
    bool g_inPrefab = false;
    uint64_t g_parentsRevision = 0;

    void WalkInterior(const BYTE* prefabInst, const BYTE* root, uint32_t depth)
    {
        const BYTE* interior = At<const BYTE*>(At<const BYTE*>(prefabInst, rt::off_BInst_EntityInst), rt::off_EInst_Interior);
        if (!interior || depth > 32) return;
        const BYTE* const sentinel = interior + 16;
        size_t guard = 0;
        for (const BYTE* i = At<const BYTE*>(sentinel, rt::off_BInst_Next); i && i != sentinel && guard++ < 1000000; i = At<const BYTE*>(i, rt::off_BInst_Next))
        {
            g_parents[i] = Parent{ prefabInst, root, depth };
            WalkInterior(i, root, depth + 1);
        }
    }

    void WalkWorld()
    {
        using ListFn = BYTE** (__fastcall*)(void* world, BYTE** out);
        void* world = Global<void>(rt::g_world);
        BYTE *first = nullptr, *tmp = nullptr;
        Func<ListFn>(rt::EntityInst_Begin)(world, &first);
        BYTE** end = Func<ListFn>(rt::EntityInst_End)(world, &tmp);
        size_t guard = 0;
        for (const BYTE* e = first; e && e != (end ? *end : nullptr) && guard++ < 1000000; e = At<const BYTE*>(e, rt::off_EInst_Next))
        {
            const bool prefab = At<const BYTE*>(e, rt::off_EInst_Interior) != nullptr;
            if (!prefab && !g_inPrefab) continue;
            const BYTE* const sentinel = e + rt::off_EInst_ListSentinel;
            const BYTE* inst = At<const BYTE*>(sentinel, rt::off_BInst_ListNext);
            if (g_inPrefab) for (const BYTE* b = inst; b && b != sentinel && guard++ < 1000000; b = At<const BYTE*>(b, rt::off_BInst_ListNext)) g_ownBrushes.insert(b);
            if (!prefab) continue;
            if (inst && inst != sentinel) WalkInterior(inst, inst, 1);
        }
    }

    bool Guarded(void (*fn)(void*), void* arg)
    {
        __try { fn(arg); return true; }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    void RefreshParents()
    {
        const uint64_t rev = CurrentRevision();
        if (g_parentsRevision == rev) return;
        g_parents.clear();
        g_ownBrushes.clear();
        g_inPrefab = hooks::PrefabDepth() > 0;
        if (!Guarded([](void*) { WalkWorld(); }, nullptr)) { LOG("scene: the prefab walk faulted, nested instances have no parent"); g_parents.clear(); }
        g_parentsRevision = rev;
    }

    const BYTE* RootOf(const BYTE* inst) { auto it = g_parents.find(inst); return it == g_parents.end() ? inst : it->second.root; }
    bool Selected(const BYTE* inst) { return (At<uint32_t>(inst, rt::off_BInst_Flags) & 0x80) != 0; }

    // ---- hidden instances ----
    struct Request { const void* owner; std::vector<uint64_t> ids; uint64_t revision; unsigned flags; ModToolsHiddenStatus st; };
    std::vector<std::unique_ptr<Request>> g_requests;
    std::vector<uint32_t> g_bits;                // by slot, written between passes only
    std::vector<uint32_t> g_words;               // words of g_bits that are set
    std::atomic<const uint32_t*> g_filter{ nullptr };   // set while a filtered pass runs
    std::atomic<uintptr_t> g_filterFrame{ 0 };          // that pass's stack frame, a light build's pass runs beside it
    constexpr uintptr_t kPassFrames = 0x10000;
    bool     g_bitsDirty = true;
    uint64_t g_bitsRevision = 0, g_bitsSelection = 0;
    std::atomic<unsigned> g_skipped{ 0 };
    unsigned g_lastSkipped = 0;
    unsigned g_shadowPasses = 0, g_lastShadowPasses = 0;     // mesh passes left whole because they draw a shadow map

    uint64_t SelectionHash()
    {
        const BYTE* sentinel = At<const BYTE*>(Global<BYTE>(rt::g_selectedBrushes), rt::off_Collection_List);
        uint64_t h = 1;
        size_t guard = 0;
        if (sentinel) for (const BYTE* n = At<const BYTE*>(sentinel, rt::off_BInst_Next); n && n != sentinel && guard++ < 1000000; n = At<const BYTE*>(n, rt::off_BInst_Next)) h = (h ^ uint64_t(n)) * 1099511628211ull;
        return h;
    }

    void BuildBits()
    {
        for (uint32_t w : g_words) g_bits[w] = 0;
        g_words.clear();
        for (auto& r : g_requests)
        {
            ModToolsHiddenStatus& st = r->st;
            st.hidden = st.keptSelected = st.unknown = 0;
            if (r->revision != g_bitsRevision) { st.state = MODTOOLS_HIDDEN_STALE; continue; }
            RefreshParents();
            for (uint64_t id : r->ids)
            {
                const size_t slot = size_t(id & (kSlots - 1));
                if (IdOf(slot) != id || !Live(slot)) { ++st.unknown; continue; }
                const BYTE* inst = At<const BYTE*>(RecordAt(slot), rt::off_Rec_Inst);
                if (!(r->flags & MODTOOLS_HIDE_SELECTED_TOO) && (Selected(inst) || Selected(RootOf(inst)))) { ++st.keptSelected; continue; }
                const uint32_t w = uint32_t(slot >> 5);
                if (!g_bits[w]) g_words.push_back(w);
                g_bits[w] |= 1u << (slot & 31);
                ++st.hidden;
            }
            st.state = MODTOOLS_HIDDEN_ACTIVE;
        }
    }

    // ---- the user's camera frame ----
    BYTE* g_userCam = nullptr;
    bool  g_frameStarted = false;
    int   g_sceneDepth = 0;                      // inside Cam_ProcessAllBrushes
    uint64_t g_frames = 0;
    ModToolsCameraFrame g_frame = {};

    void ReadFrame(BYTE* cam)
    {
        ModToolsCameraFrame& f = g_frame;
        f = {};
        f.size = sizeof f;
        const bool game = *Global<char>(rt::g_gameView) != 0, probe = *Global<char>(rt::g_probeView) != 0;
        f.mode = probe ? MODTOOLS_CAMERA_PROBE_VIEW : game ? MODTOOLS_CAMERA_GAME_VIEW : MODTOOLS_CAMERA_EDITOR;
        f.frame = ++g_frames;
        f.mapRevision = CurrentRevision();
        Func<float* (__fastcall*)(void*, float*)>(rt::Cam_ViewSetup)(cam, f.origin);
        memcpy(f.viewProjection, cam + rt::off_CamWnd_ViewProj, sizeof f.viewProjection);
        f.paneWidth = At<int>(cam, rt::off_CamWnd_HudW);
        f.paneHeight = At<int>(cam, rt::off_CamWnd_HudH);
        const int* fit = reinterpret_cast<const int*>(cam + rt::off_CamWnd_FitRect);
        f.viewport[2] = f.paneWidth; f.viewport[3] = f.paneHeight;
        if ((game || probe) && fit[4] > 0 && fit[5] > 0) { f.viewport[0] = fit[0]; f.viewport[1] = fit[1]; f.viewport[2] = fit[4]; f.viewport[3] = fit[5]; }
        // clip z = a * w + b, the planes are where the depth is 0 and 1
        const float* m = f.viewProjection;
        const float ww = m[3] * m[3] + m[7] * m[7] + m[11] * m[11];
        if (ww > 0.5f)
        {
            const float a = (m[2] * m[3] + m[6] * m[7] + m[10] * m[11]) / ww, b = m[14] - a * m[15];
            const float d0 = fabsf(a) > 1e-7f ? -b / a : 0, d1 = fabsf(1 - a) > 1e-7f ? b / (1 - a) : 0;
            f.zNear = d0 > 0 && (d0 < d1 || d1 <= 0) ? d0 : d1;
            f.zFar = f.zNear == d0 ? d1 : d0;
            if (!(f.zFar > f.zNear)) f.zFar = 0;
        }
    }

    // The first mesh pass of a user frame: camera and projection are final and no pass has filtered anything
    void StartFrame()
    {
        g_frameStarted = true;
        ReadFrame(g_userCam);
        plugins::DispatchCameraFrame(g_frame);
        g_lastSkipped = g_skipped.exchange(0);
        g_lastShadowPasses = g_shadowPasses; g_shadowPasses = 0;
        if (g_requests.empty()) return;
        const uint64_t rev = CurrentRevision(), sel = SelectionHash();
        if (!g_bitsDirty && rev == g_bitsRevision && sel == g_bitsSelection) return;
        g_bitsRevision = rev; g_bitsSelection = sel; g_bitsDirty = false;
        if (!Guarded([](void*) { BuildBits(); }, nullptr))
        {
            LOG("scene: hiding instances faulted, everything is drawn");
            for (uint32_t w : g_words) g_bits[w] = 0;
            g_words.clear();
        }
    }

    __int64 __fastcall hk_Meshes(char parallel, int category, char a3, int a4, char a5, void* a6, void* a7, void* a8)
    {
        const uintptr_t ret = reinterpret_cast<uintptr_t>(_ReturnAddress());
        const bool visibility = ret - rt::Rva(rt::Cam_VisibilityPass) < rt::kCamVisibilityPassSize, brushes = ret - rt::Rva(rt::Cam_DrawBrushPass) < rt::kCamDrawBrushPassSize;
        // light builds come here too
        if (!g_userCam || !(visibility || brushes)) return o_meshes(parallel, category, a3, a4, a5, a6, a7, a8);
        if (!g_frameStarted) StartFrame();
        const bool shadows = brushes && !g_sceneDepth;
        if (shadows) ++g_shadowPasses;
        if (g_words.empty() || shadows) return o_meshes(parallel, category, a3, a4, a5, a6, a7, a8);
        g_filterFrame.store(reinterpret_cast<uintptr_t>(_AddressOfReturnAddress()), std::memory_order_relaxed);
        g_filter.store(g_bits.data(), std::memory_order_release);
        const __int64 r = o_meshes(parallel, category, a3, a4, a5, a6, a7, a8);
        g_filter.store(nullptr, std::memory_order_release);
        return r;
    }

    void __fastcall hk_Dispatch(void** ctx, BYTE* record, int mask)
    {
        const uint32_t* bits = g_filter.load(std::memory_order_acquire);
        if (bits && g_filterFrame.load(std::memory_order_relaxed) - reinterpret_cast<uintptr_t>(ctx) < kPassFrames)
        {
            const size_t slot = SlotOf(record);
            if (slot < kSlots && (bits[slot >> 5] >> (slot & 31) & 1)) { g_skipped.fetch_add(1, std::memory_order_relaxed); return; }
        }
        o_dispatch(ctx, record, mask);
    }

    __int64 __fastcall hk_Scene(void* cam, unsigned a2, int a3)
    {
        ++g_sceneDepth;
        const __int64 r = o_scene(cam, a2, a3);
        --g_sceneDepth;
        return r;
    }

    bool Install()
    {
        if (g_hooked >= 0) return g_hooked == 1;
        g_slots = static_cast<Slot*>(VirtualAlloc(nullptr, kSlots * sizeof(Slot), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        g_bits.assign(kSlots / 32, 0);
        auto add = [](uintptr_t a, void* fn, void** o) { return detours::Add(nullptr, reinterpret_cast<void*>(rt::Rva(a)), fn, o, true); };
        // the writer first: ids and revisions must never miss a change
        const bool ok = g_slots && Pool()
            && add(rt::BrushCache_Add, reinterpret_cast<void*>(&hk_Add), reinterpret_cast<void**>(&o_add))
            && add(rt::Cam_ProcessAllBrushes, reinterpret_cast<void*>(&hk_Scene), reinterpret_cast<void**>(&o_scene))
            && add(rt::BrushCache_Dispatch, reinterpret_cast<void*>(&hk_Dispatch), reinterpret_cast<void**>(&o_dispatch))
            && add(rt::BrushCache_ProcessMeshes, reinterpret_cast<void*>(&hk_Meshes), reinterpret_cast<void**>(&o_meshes));
        detours::Apply();
        if (ok) for (size_t i = 0; i < kSlots; ++i) g_slots[i].generation = 1;
        if (ok) EachRecord([](size_t slot, const BYTE* rec) { g_slots[slot].content = Content(rec); return true; });
        g_hooked = ok ? 1 : 0;
        LOG("scene: %s", ok ? "hooks installed" : "hooks refused, no render instances");
        return ok;
    }

    // ---- enumeration ----
    void GuidText(const BYTE* g, char out[40])
    {
        static const char* hex = "0123456789ABCDEF";
        static const signed char order[] = { 3, 2, 1, 0, -1, 5, 4, -1, 7, 6, -1, 8, 9, -1, 10, 11, 12, 13, 14, 15 };
        char* p = out;
        *p++ = '{';
        for (signed char i : order) if (i < 0) *p++ = '-'; else { *p++ = hex[g[i] >> 4]; *p++ = hex[g[i] & 15]; }
        *p++ = '}'; *p = 0;
    }

    void Unit(float v[3], float& len)
    {
        len = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
        if (len > 1e-6f) for (int i = 0; i < 3; ++i) v[i] /= len;
    }

    // The box around a box placed somewhere else
    void PlaceBox(const float place[12], float mins[3], float maxs[3])
    {
        float c[3], h[3];
        for (int i = 0; i < 3; ++i) { c[i] = (mins[i] + maxs[i]) / 2; h[i] = (maxs[i] - mins[i]) / 2; }
        for (int i = 0; i < 3; ++i)
        {
            const float at = place[i] + c[0] * place[3 + i] + c[1] * place[6 + i] + c[2] * place[9 + i];
            const float half = h[0] * fabsf(place[3 + i]) + h[1] * fabsf(place[6 + i]) + h[2] * fabsf(place[9 + i]);
            mins[i] = at - half; maxs[i] = at + half;
        }
    }

    // In the root map's space: the box of the record's meshes or the model, else the BrushInst's looser cull box
    void WorldBox(const BYTE* rec, const BYTE* inst, const BYTE* model, float mins[3], float maxs[3])
    {
        const float* c = reinterpret_cast<const float*>(inst + rt::off_BInst_CullMins);     // center, half size
        if (model && At<float>(model, rt::off_Model_BoxCenter + 12) > 0) c = reinterpret_cast<const float*>(model + rt::off_Model_BoxCenter);
        for (int i = 0; i < 3; ++i) { mins[i] = c[i] - c[i + 3]; maxs[i] = c[i] + c[i + 3]; }
        if (model) return;
        bool any = false;
        for (const BYTE* it = At<const BYTE*>(rec, rt::off_Rec_Items), *end = At<const BYTE*>(rec, rt::off_Rec_ItemsEnd); it < end; it += 64)
        {
            const BYTE* mesh = At<const BYTE*>(it, 24);
            if (!mesh) continue;
            const float* mc = reinterpret_cast<const float*>(mesh + 80); const float* mx = mc + 3;
            for (int i = 0; i < 3; ++i)
            {
                const float lo = mc[i] - mx[i], hi = mc[i] + mx[i];
                mins[i] = any ? std::min(mins[i], lo) : lo;
                maxs[i] = any ? std::max(maxs[i], hi) : hi;
            }
            any = true;
        }
    }

    const char* XModelName(const BYTE* model)
    {
        __try
        {
            const char* n = At<const char*>(At<const BYTE*>(model, 0), 0);
            for (int i = 0; i < 256; ++i) { if (!n[i]) return i ? n : ""; if (n[i] < 32 || n[i] > 126) return ""; }
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {}
        return "";
    }

    struct Walk { ModToolsRenderInstanceFn fn; void* user; size_t count; };

    bool Describe(size_t slot, const BYTE* rec, ModToolsRenderInstance& o, std::string& model)
    {
        const BYTE* inst = At<const BYTE*>(rec, rt::off_Rec_Inst);
        const BYTE* einst = inst ? At<const BYTE*>(inst, rt::off_BInst_EntityInst) : nullptr;
        BYTE* brush = inst ? At<BYTE*>(inst, rt::off_BInst_Brush) : nullptr;
        BYTE* ent = einst ? At<BYTE*>(einst, rt::off_EInst_Entity) : nullptr;
        if (!ent || !brush) return false;
        const BYTE* eclass = At<const BYTE*>(ent, rt::off_Entity_EClass);
        const bool fixed = eclass && At<char>(eclass, rt::off_EClass_FixedSize);
        const BYTE* xmodel = fixed ? At<const BYTE*>(einst, rt::off_EInst_Model) : nullptr;
        o = {};
        o.size = sizeof o;
        o.kind = At<const BYTE*>(inst, rt::off_BInst_Patch) ? MODTOOLS_INSTANCE_PATCH : !fixed ? MODTOOLS_INSTANCE_BRUSH : xmodel ? MODTOOLS_INSTANCE_MODEL : MODTOOLS_INSTANCE_ENTITY;
        o.id = IdOf(slot);
        o.entity = ent; o.brush = brush;
        const auto parent = g_parents.find(inst);
        const BYTE* root = parent == g_parents.end() ? nullptr : parent->second.root;
        o.depth = root ? parent->second.depth : 0;
        if (Selected(inst) || (root && Selected(root))) o.flags |= MODTOOLS_INSTANCE_SELECTED;
        if (g_inPrefab && !root && !g_ownBrushes.count(inst)) o.flags |= MODTOOLS_INSTANCE_OUTER;
        if (!At<char>(inst, rt::off_BInst_Visible) || At<char>(rec, 28)) o.flags |= MODTOOLS_INSTANCE_HIDDEN;

        uint64_t key = Mix(14695981039346656037ull, brush + rt::off_Brush_Guid, 16);
        key = Mix(key, ent + rt::off_Entity_Guid, 16);
        for (auto p = parent; p != g_parents.end(); p = g_parents.find(p->second.outer))
        {
            const BYTE* outer = At<const BYTE*>(At<const BYTE*>(p->second.outer, rt::off_BInst_EntityInst), rt::off_EInst_Entity);
            key = Mix(key, outer + rt::off_Entity_Guid, 16);
        }
        o.key = key;
        GuidText(brush + rt::off_Brush_Guid, o.brushGuid);
        GuidText(ent + rt::off_Entity_Guid, o.entityGuid);
        if (root) GuidText(At<const BYTE*>(At<const BYTE*>(root, rt::off_BInst_EntityInst), rt::off_EInst_Entity) + rt::off_Entity_Guid, o.rootGuid);

        float place[12];
        memcpy(place, rec + rt::off_Rec_Placement, sizeof place);
        o.scale = 1;
        if (fixed)
        {
            float local[12], parentPlace[12];
            memcpy(parentPlace, place, sizeof place);
            memcpy(local, ent + rt::off_Entity_Origin, 3 * sizeof(float));
            Func<void (__fastcall*)(const float*, float*)>(rt::AnglesToAxis)(reinterpret_cast<const float*>(ent + rt::off_Entity_Angles), local + 3);
            Func<double (__fastcall*)(const float*, const float*, float*)>(rt::Placement_Compose)(local, parentPlace, place);
        }
        memcpy(o.origin, place, sizeof place);
        float len = 1, unused;
        Unit(o.forward, len); Unit(o.left, unused); Unit(o.up, unused);
        model.clear();
        if (o.kind == MODTOOLS_INSTANCE_MODEL)
        {
            std::string v;
            if (!hooks::EntityKeyValue(ent, "model", model) || model.empty()) model = XModelName(xmodel);
            if (hooks::EntityKeyValue(ent, "modelscale", v)) { const float s = float(atof(v.c_str())); if (s > 0) o.scale = s; }
        }
        if (len > 1e-6f) o.scale *= len;
        o.modelName = model.c_str();
        const float* brushBox = reinterpret_cast<const float*>(brush + rt::off_Brush_Mins);
        if (g_inPrefab && !fixed && brushBox[3] >= brushBox[0])
        {
            memcpy(o.mins, brushBox, sizeof o.mins); memcpy(o.maxs, brushBox + 3, sizeof o.maxs);
            PlaceBox(place, o.mins, o.maxs);
        }
        else
        {
            WorldBox(rec, inst, o.kind == MODTOOLS_INSTANCE_MODEL ? xmodel : nullptr, o.mins, o.maxs);
            if (g_inPrefab) PlaceBox(Global<float>(rt::g_scopePlacement), o.mins, o.maxs);
        }
        return true;
    }

    bool DescribeGuarded(size_t slot, const BYTE* rec, ModToolsRenderInstance& o, std::string& model)
    {
        __try { return Describe(slot, rec, o, model); }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }
}

namespace scene
{
    size_t ForEach(ModToolsRenderInstanceFn fn, void* user)
    {
        if (!Install()) return 0;
        RefreshParents();
        size_t count = 0;
        std::string model;
        ModToolsRenderInstance o;
        EachRecord([&](size_t slot, const BYTE* rec) {
            if (!DescribeGuarded(slot, rec, o, model)) return true;
            ++count;
            return fn(&o, user) != 0;
        });
        return count;
    }

    uint64_t IdOfInst(const void* inst)
    {
        const BYTE* record = inst && Install() ? At<const BYTE*>(inst, rt::off_BInst_RootCacheRecord) : nullptr;
        const size_t slot = record ? SlotOf(record) : kSlots;
        return slot < kSlots && Live(slot) && At<const void*>(record, rt::off_Rec_Inst) == inst ? IdOf(slot) : 0;
    }

    const void* InstOf(uint64_t id)
    {
        const size_t slot = size_t(id & (kSlots - 1));
        if (!id || g_hooked != 1 || IdOf(slot) != id) return nullptr;
        __try { return Live(slot) ? At<const void*>(RecordAt(slot), rt::off_Rec_Inst) : nullptr; }
        __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }      // a made-up id can name a slot the arena never committed
    }

    uint64_t Revision() { return Install() ? CurrentRevision() : 0; }

    int SetHidden(const void* owner, const uint64_t* ids, size_t count, uint64_t revision, unsigned flags)
    {
        if (!ids || !count) { Forget(owner); return 1; }
        if (!Install() || (flags & ~unsigned(MODTOOLS_HIDE_SELECTED_TOO))) return 0;
        auto it = std::find_if(g_requests.begin(), g_requests.end(), [&](const std::unique_ptr<Request>& r) { return r->owner == owner; });
        if (revision != CurrentRevision()) { Forget(owner); return 0; }
        if (it == g_requests.end()) { g_requests.emplace_back(new Request{ owner }); it = g_requests.end() - 1; }
        Request& r = **it;
        if (r.revision == revision && r.flags == flags && r.ids.size() == count && !memcmp(r.ids.data(), ids, count * sizeof *ids)) return 1;
        r.ids.assign(ids, ids + count);
        r.revision = revision;
        r.flags = flags;
        r.st = {};
        r.st.requested = uint32_t(count);
        r.st.state = MODTOOLS_HIDDEN_WAITING;
        g_bitsDirty = true;
        return 1;
    }

    int HiddenStatus(const void* owner, ModToolsHiddenStatus* out)
    {
        ModToolsHiddenStatus st = {};
        for (auto& r : g_requests)
            if (r->owner == owner) { st = r->st; if (r->revision != CurrentRevision()) { st.state = MODTOOLS_HIDDEN_STALE; st.hidden = st.keptSelected = st.unknown = 0; } }
        if (out && out->size >= sizeof *out) { st.size = out->size; *out = st; }
        return int(st.state);
    }

    void Forget(const void* owner)
    {
        const size_t before = g_requests.size();
        g_requests.erase(std::remove_if(g_requests.begin(), g_requests.end(), [&](const std::unique_ptr<Request>& r) { return r->owner == owner; }), g_requests.end());
        if (g_requests.size() == before) return;
        g_bitsDirty = true;
        if (g_requests.empty()) { for (uint32_t w : g_words) g_bits[w] = 0; g_words.clear(); }
    }

    void MapReplaced()
    {
        if (g_hooked != 1) return;
        g_revision.fetch_add(1, std::memory_order_relaxed);
        g_requests.clear();
        for (uint32_t w : g_words) g_bits[w] = 0;
        g_words.clear();
        g_bitsDirty = true;
    }

    void BeginUserFrame(void* camWnd)
    {
        if (g_hooked != 1 && !(g_hooked < 0 && plugins::WantCameraFrame() && Install())) return;
        g_frameStarted = false;
        g_userCam = static_cast<BYTE*>(camWnd);
    }
    void EndUserFrame() { g_userCam = nullptr; g_sceneDepth = 0; }

    std::string Command(const std::string& args)
    {
        if (!rt::VerifyBinary()) return "unknown Radiant build";
        static const int kOwner = 0;
        char b[700];
        if (args == "show") { Forget(&kOwner); return "shown"; }
        if (args.rfind("hide ", 0) == 0)         // a kind number, or text of a model name
        {
            struct Pick { int kind; std::string text; std::vector<uint64_t> ids; } pick{ atoi(args.c_str() + 5), args.substr(5), {} };
            ForEach([](const ModToolsRenderInstance* i, void* u) {
                Pick& p = *static_cast<Pick*>(u);
                if (p.kind ? int(i->kind) == p.kind : strstr(i->modelName, p.text.c_str()) != nullptr) p.ids.push_back(i->id);
                return 1; }, &pick);
            const int ok = SetHidden(&kOwner, pick.ids.data(), pick.ids.size(), Revision(), 0);
            snprintf(b, sizeof b, "%zu instances, %s", pick.ids.size(), ok ? "accepted" : "refused");
            return b;
        }
        if (args.rfind("list", 0) == 0)
        {
            struct Out { std::string s; int left; int skip; } out{ "", 20, 0 };
            sscanf_s(args.c_str() + 4, "%d %d", &out.left, &out.skip);
            const size_t n = ForEach([](const ModToolsRenderInstance* i, void* u) {
                Out& o = *static_cast<Out*>(u);
                if (o.skip-- > 0) return 1;
                if (o.left-- <= 0) return 0;
                char l[600];
                snprintf(l, sizeof l, "%llx kind %u flags %u depth %u key %016llx '%s' at %.1f %.1f %.1f f %.3f %.3f %.3f l %.3f %.3f %.3f x%.3f box %.1f %.1f %.1f .. %.1f %.1f %.1f ent %s root %s\n", i->id, i->kind, i->flags, i->depth, i->key, i->modelName,
                    i->origin[0], i->origin[1], i->origin[2], i->forward[0], i->forward[1], i->forward[2], i->left[0], i->left[1], i->left[2], i->scale, i->mins[0], i->mins[1], i->mins[2], i->maxs[0], i->maxs[1], i->maxs[2], i->entityGuid, i->rootGuid);
                o.s += l;
                return 1; }, &out);
            return out.s + std::to_string(n) + " walked";
        }
        if (args == "time")                      // what one enumeration and one hidden list cost, microseconds
        {
            if (!Install()) return "hooks refused";
            std::vector<uint64_t> ids;
            auto collect = [](const ModToolsRenderInstance* i, void* u) { static_cast<std::vector<uint64_t>*>(u)->push_back(i->id); return 1; };
            LARGE_INTEGER f, t[4];
            QueryPerformanceFrequency(&f);
            g_parentsRevision = 0;
            QueryPerformanceCounter(&t[0]); ForEach(collect, &ids);
            QueryPerformanceCounter(&t[1]); ids.clear(); ForEach(collect, &ids);
            QueryPerformanceCounter(&t[2]); SetHidden(&kOwner, ids.data(), ids.size(), CurrentRevision(), 0); g_bitsRevision = CurrentRevision(); BuildBits();
            QueryPerformanceCounter(&t[3]); Forget(&kOwner);
            auto us = [&](int i) { return double(t[i + 1].QuadPart - t[i].QuadPart) * 1e6 / double(f.QuadPart); };
            snprintf(b, sizeof b, "%zu instances: first walk %.0f us, next %.0f us, hiding all of them %.0f us", ids.size(), us(0), us(1), us(2));
            return b;
        }
        if (args == "frame")
        {
            const ModToolsCameraFrame& f = g_frame;
            snprintf(b, sizeof b, "frame %llu mode %u rev %llu at %.1f %.1f %.1f f %.3f %.3f %.3f l %.3f %.3f %.3f u %.3f %.3f %.3f tan y %.4f x %.4f near %.3f far %.1f viewport %d %d %d %d pane %d %d", f.frame, f.mode, f.mapRevision,
                f.origin[0], f.origin[1], f.origin[2], f.forward[0], f.forward[1], f.forward[2], f.left[0], f.left[1], f.left[2], f.up[0], f.up[1], f.up[2], f.tanHalfY, f.tanHalfX, f.zNear, f.zFar, f.viewport[0], f.viewport[1], f.viewport[2], f.viewport[3], f.paneWidth, f.paneHeight);
            return b;
        }
        if (args != "status" && !args.empty()) return "scene status | list [n] [skip] | hide <kind 1-4 | model name text> | show | frame | time";
        if (g_hooked != 1) return g_hooked < 0 ? "scene: not used yet" : "scene: hooks refused";
        ModToolsHiddenStatus st = {};
        unsigned hidden = 0;
        for (auto& r : g_requests) hidden += r->st.hidden;
        st.size = sizeof st;
        const int s = HiddenStatus(&kOwner, &st);
        snprintf(b, sizeof b, "scene: revision %llu, %d records, %zu nested, %llu frames | %zu request(s), %u hidden, %u dispatches skipped and %u shadow passes left whole last frame | console request: state %d, %u asked, %u hidden, %u kept selected, %u unknown",
            CurrentRevision(), g_live, g_parents.size(), g_frames, g_requests.size(), hidden, g_lastSkipped, g_lastShadowPasses, s, st.requested, st.hidden, st.keptSelected, st.unknown);
        return b;
    }
}
