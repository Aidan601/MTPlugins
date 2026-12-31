// Preview fixes for xanims. APE adds each bone's bind offset to the anim's translation, right for useBones 1 anims
// (stored as deltas) and doubled for useBones 0 ones (full offsets, the viewmodel kind). The Preview Options attach
// ignores the child tag and hides the model for good when the parent tag is missing.
#include "modtools_plugin.hpp"
#include "previewfix.h"
#include "weaponpreview.h"
#include "xanimbin.h"
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

namespace ba::previewfix
{
namespace
{
    // IDA addresses (base 0x140000000), rebased through ApeAddress
    const uintptr_t kConvert = 0x1406368B0;      // (shared_ptr<Anim>* out, const std::string& name, int mode), mode 1 = stub
    const uintptr_t kLocalPose = 0x140481070;    // ModelInst local pose from an anim, a8 = the model's bone vector
    const uintptr_t kAttach = 0x140632170;       // (entries, parent entry, model, parent tag, child tag): the Preview Options attach
    const uintptr_t kPlace = 0x1406331D0;        // (entry, ?, bool): per-frame placement on the parent's tag, false = not drawn
    const uintptr_t kSetPlacement = 0x140647FD0; // (holder, const Xform*, float scale)
    const uintptr_t kSetAnim = 0x14047EA90;      // (holder, const std::string& anim name, int mode)
    const uintptr_t kSetTime = 0x14047EDD0;      // (holder, float time 0 to 1, bool, bool): poses the model again when the time changed
    const uintptr_t kRender = 0x140145740;       // (widget data, ...): poses, placement and draw, the frame labels follow it
    const uintptr_t kGdtAsset = 0x14012C5E0;     // (shared_ptr<GdtAsset>* out, const std::string& name, const std::string& type)
    const uintptr_t kNeedChildTag = 0x14012F2D6;
    const uintptr_t kAssign = 0x140050060;       // std::string::assign(const char*, size_t) with APE's allocator // selection handler: cmp [child tag size], 0 then jz, no attach without a child tag

    // preview entry (32 x 1336 bytes from previewWindowOpts + 2440)
    const size_t kEntryFlags = 4;                // 1 shown, 2 parented, 4 tag missing (sticky in APE)
    const size_t kEntryParentTag = 264, kEntryChildTag = 520;   // char[256]
    const size_t kEntryInUse = 777;
    const size_t kEntryHolder = 792;             // shared_ptr<ModelInst>
    const size_t kEntryTagXform = 1240;          // the parent tag's world transform from the last placement
    const size_t kEntryParent = 1312;
    const size_t kEntryAnimNames = 1080, kEntryAnimIndex = 1304;   // std::string[], int: APE advances an entry's play time only when its current name is set
    const size_t kEntryStride = 1336;
    // ModelInst
    const size_t kInstOrigin = 16, kInstAxis = 28, kInstScale = 64, kInstAnim = 104;
    // model data (*(*ModelInst + 104)), anim
    const size_t kInstT = 224;                   // float play position 0..1
    const size_t kInstPose = 144;                // the last pose: a vector of quat, vec3, 2/|q|^2 per non-root bone, model space
    const size_t kInstRoot = 192;                // the anim's root motion from the last pose: quat, vec3, parent of the bones without one
    const size_t kModelBones = 120;              // non-root bones, 64 bytes: std::string name, int parent, quat, vec3 bind offset
    const size_t kModelBind = 144;               // bind pose, 32 bytes per bone (roots first): quat, vec3, 2/|q|^2
    const size_t kModelNames = 216;              // bone names in bind pose order, std::string
    const size_t kBoneSize = 64, kBoneParent = 32, kBoneOffset = 52, kPoseSize = 32;   // bone: std::string name, int parent (-1 = the model root), quat, vec3 bind offset
    const size_t kAnimType = 64, kAnimFrames = 76, kAnimParts = 208, kPartSize = 104;
    const size_t kPartQuats = 32, kPartTrans = 56;   // vectors of quat and vec3 per frame
    const int kTypeAdditive = 4;

    struct Xform { float o[3]; float a[9]; };     // row vectors: world = p * a + o

    // an MSVC std::string over our own characters, read only by APE
    struct MsvcStr
    {
        union { char buf[16]; const char* ptr; };
        size_t size, cap;
    };
    MsvcStr Str(const char* s)
    {
        MsvcStr m; memset(&m, 0, sizeof m);
        m.size = strlen(s);
        if (m.size < 16) { memcpy(m.buf, s, m.size); m.cap = 15; } else { m.ptr = s; m.cap = m.size; }
        return m;
    }

    using ConvertFn = int64_t* (*)(int64_t* out, void* name, int mode);
    using LocalPoseFn = int64_t (*)(void*, void*, void*, void*, uint64_t, uint64_t, void*, void*);
    using AttachFn = char (*)(uint8_t* entries, uint8_t* parent, void* model, void* ptag, void* ctag);
    using PlaceFn = bool (*)(uint8_t* entry, void* a2, char a3);
    using SetPlacementFn = void (*)(void* holder, const Xform* x, float scale);
    using SetAnimFn = void* (*)(void* holder, const MsvcStr* name, unsigned mode);
    using RenderFn = int64_t (*)(void*, void*, void*);
    using GdtAssetFn = int64_t* (*)(int64_t* out, const MsvcStr* name, const MsvcStr* type);
    using GetIntFn = unsigned (*)(void* asset, const MsvcStr* key);

    ConvertFn g_origConvert = nullptr;
    LocalPoseFn g_origPose = nullptr;
    AttachFn g_origAttach = nullptr;
    PlaceFn g_origPlace = nullptr;
    RenderFn g_origRender = nullptr;
    SetPlacementFn g_setPlacement = nullptr;
    SetAnimFn g_setAnim = nullptr;
    using SetTimeFn = void (__fastcall*)(void*, float, bool, bool);
    SetTimeFn g_setTime = nullptr;
    GdtAssetFn g_gdtAsset = nullptr;
    using AssignFn = void* (*)(void* str, const char* s, size_t n);
    AssignFn g_assign = nullptr;
    bool g_ready = false;
    bool g_on = true;                 // [xanimpreview] enabled
    bool g_attachAnim = true;         // [xanimpreview] attach_anim
    bool g_attachStill = false;       // SetAttachStill: attached models take no anim

    // ---- useBones per anim object (converter, any thread) ----
    struct AnimInfo
    {
        bool fullOffsets;
        std::string name;
        bool known = false;                  // the Model File was read, the lists below hold
        std::vector<std::string> roots;      // parts without an exported ancestor in the Model File
        std::vector<std::string> rebased;    // parts RebaseExported changed
        const float* keyAt[2] = {};          // the first rebased part's first key and its values after the change
        float key[7] = {};
        unsigned loads = 0;                  // how many anims were loaded before it, tells a new anim at a reused address
    };
    SRWLOCK g_lock = SRWLOCK_INIT;
    std::unordered_map<void*, AnimInfo> g_anims;
    unsigned g_fullCount = 0, g_poseCalls = 0;

    std::string ReadStr(const void* s)
    {
        const uint8_t* p = static_cast<const uint8_t*>(s);
        const size_t size = *reinterpret_cast<const size_t*>(p + 16), cap = *reinterpret_cast<const size_t*>(p + 24);
        const char* c = cap >= 16 ? *reinterpret_cast<const char* const*>(p) : reinterpret_cast<const char*>(p);
        return size < 4096 ? std::string(c, size) : std::string();
    }

    void Release(int64_t ctrl)
    {
        if (!ctrl) return;
        if (InterlockedDecrement(reinterpret_cast<volatile LONG*>(ctrl + 8)) == 0)
        {
            void** vt = *reinterpret_cast<void***>(ctrl);
            reinterpret_cast<void (*)(int64_t)>(vt[0])(ctrl);
            if (InterlockedDecrement(reinterpret_cast<volatile LONG*>(ctrl + 12)) == 0) reinterpret_cast<void (*)(int64_t)>(vt[1])(ctrl);
        }
    }

    // 1 = useBones on, 0 = off, -1 = unknown, from the same gdt accessor the converter uses
    int UseBones(const char* name)
    {
        __try
        {
            MsvcStr n = Str(name), type = Str("xanim"), key = Str("useBones");
            int64_t sp[2] = {0, 0};
            g_gdtAsset(sp, &n, &type);
            int r = -1;
            if (sp[0])
            {
                void** vt = *reinterpret_cast<void***>(sp[0]);
                r = reinterpret_cast<GetIntFn>(vt[3])(reinterpret_cast<void*>(sp[0]), &key) != 0 ? 1 : 0;
            }
            Release(sp[1]);
            return r;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
    }

    DWORD g_mainThread = 0;
    unsigned g_rebased = 0, g_offThread = 0;
    void RebaseExported(void* anim, AnimInfo& info);

    int64_t* hk_Convert(int64_t* out, void* name, int mode)
    {
        int64_t* r = g_origConvert(out, name, mode);
        void* anim = out ? reinterpret_cast<void*>(out[0]) : nullptr;
        if (!anim) return r;
        AnimInfo info{false, name ? ReadStr(name) : std::string()};
        if (mode != 1 && info.name.size() < 256)
            info.fullOffsets = UseBones(info.name.c_str()) == 0 && *reinterpret_cast<int*>(static_cast<uint8_t*>(anim) + kAnimType) != kTypeAdditive;
        if (info.fullOffsets && g_on)
        {
            if (GetCurrentThreadId() == g_mainThread) RebaseExported(anim, info);
            else ++g_offThread;
        }
        AcquireSRWLockExclusive(&g_lock);
        if (g_anims.size() > 4096) g_anims.clear();
        static unsigned loads = 0;
        info.loads = ++loads;
        g_anims[anim] = info;
        if (info.fullOffsets) ++g_fullCount;
        ReleaseSRWLockExclusive(&g_lock);
        return r;
    }

    bool FullOffsets(void* anim)
    {
        AcquireSRWLockShared(&g_lock);
        auto it = g_anims.find(anim);
        const bool r = it != g_anims.end() && it->second.fullOffsets;
        ReleaseSRWLockShared(&g_lock);
        return r;
    }

    std::string AnimName(void* anim)
    {
        AcquireSRWLockShared(&g_lock);
        auto it = g_anims.find(anim);
        std::string r = it != g_anims.end() ? it->second.name : std::string();
        ReleaseSRWLockShared(&g_lock);
        return r;
    }

    unsigned AnimLoads(void* anim)
    {
        AcquireSRWLockShared(&g_lock);
        const auto it = g_anims.find(anim);
        const unsigned r = it != g_anims.end() ? it->second.loads : 0;
        ReleaseSRWLockShared(&g_lock);
        return r;
    }

    struct Track { const float* q = nullptr; const float* v = nullptr; const float* w = nullptr; size_t nq = 0, nv = 0, nw = 0; };
    Track TrackOf(const uint8_t* part)
    {
        Track t;
        t.q = *reinterpret_cast<float* const*>(part + 32);
        t.v = *reinterpret_cast<float* const*>(part + 56);
        t.w = *reinterpret_cast<float* const*>(part + 80);
        t.nq = t.q ? size_t(*reinterpret_cast<float* const*>(part + 40) - t.q) / 4 : 0;
        t.nv = t.v ? size_t(*reinterpret_cast<float* const*>(part + 64) - t.v) / 3 : 0;
        t.nw = t.w ? size_t(*reinterpret_cast<float* const*>(part + 88) - t.w) / 4 : 0;
        return t;
    }

    // whether a part is in the anim's list, -1 when its Model File was not read
    int Listed(void* anim, std::vector<std::string> AnimInfo::* list, const std::string& part)
    {
        AcquireSRWLockShared(&g_lock);
        const auto it = g_anims.find(anim);
        int r = -1;
        if (it != g_anims.end() && it->second.known)
        {
            const std::vector<std::string>& names = it->second.*list;
            r = std::find(names.begin(), names.end(), part) != names.end() ? 1 : 0;
        }
        ReleaseSRWLockShared(&g_lock);
        return r;
    }

    // ---- layers: a torso anim (pt_) over a base anim (pb_) for the bones it does not move ----
    struct Layer
    {
        std::string base;                    // base anim name
        void* baseAnim = nullptr; int64_t baseCtrl = 0;
        void* top = nullptr; uint8_t* bones = nullptr;   // the combined anim below was built for these
        unsigned loads = 0;                  // the top anim's: APE frees an anim nothing plays, the next one can get its address
        std::vector<uint8_t> header, parts;  // combined anim: header copy, top parts then base parts (104 bytes each)
        std::vector<std::vector<float>> bufs;
        std::vector<int> map; int* mapVec[3] = {};
        void* headerPtr = nullptr;
        int roots = 0;                       // torso roots placed by the base pose
    };
    std::unordered_map<std::string, Layer> g_layers;   // top anim name -> layer, main thread
    unsigned g_layerCalls = 0, g_layerStale = 0;
    std::vector<std::string> g_seen;     // anim names the local pose saw while layers were set (status)

    bool CopyBytes(void* dst, const void* src, size_t n)
    {
        __try { memcpy(dst, src, n); return true; }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }
    const char* NameAt(const uint8_t* s, size_t& n)
    {
        n = *reinterpret_cast<const size_t*>(s + 16);
        return *reinterpret_cast<const size_t*>(s + 24) >= 16 ? *reinterpret_cast<const char* const*>(s) : reinterpret_cast<const char*>(s);
    }
    // a vector<T> (begin, end, cap) over our own buffer
    void PutVec(uint8_t* at, const float* b, size_t floats)
    {
        const float* e = b + floats;
        memcpy(at, &b, 8); memcpy(at + 8, &e, 8); memcpy(at + 16, &e, 8);
    }

    void Mul(const float* x, const float* y, float* r);
    void Transpose(const float* x, float* r);
    void QuatAxis(const float* q, float* m);
    void AxisQuat(const float* m, float* q);
    void VecMul(const float* v, const float* m, float* r);
    uint8_t* ModelOf(uint8_t* entry);
    uint8_t* Inst(uint8_t* entry);
    // rows forward, left, up of pitch, yaw, roll in degrees
    void AnglesRows(const float* pyr, float* m)
    {
        const float d = 0.017453292f;
        const float sp = std::sin(pyr[0] * d), cp = std::cos(pyr[0] * d), sy = std::sin(pyr[1] * d), cy = std::cos(pyr[1] * d), sr = std::sin(pyr[2] * d), cr = std::cos(pyr[2] * d);
        m[0] = cp * cy; m[1] = cp * sy; m[2] = -sp;
        m[3] = sr * sp * cy - cr * sy; m[4] = sr * sp * sy + cr * cy; m[5] = sr * cp;
        m[6] = cr * sp * cy + sr * sy; m[7] = cr * sp * sy - sr * cy; m[8] = cr * cp;
    }

    std::string LowerName(const char* p, size_t n) { std::string s(p, n); for (char& c : s) c = char(tolower(static_cast<unsigned char>(c))); return s; }
    bool BindInRig(const std::string& anim, const std::string& bone, float* m);

    // A top part whose parent has no top part was converted against its own bind pose. Each frame its rotation is redone
    // against the parent as the combined anim poses it, so it keeps the model-space turn the torso anim gives it.
    void RebaseRoots(Layer& L, uint8_t* const* bv, const std::vector<size_t>& roots, int frames)
    {
        const size_t nb = size_t(bv[1] - bv[0]) / kBoneSize;
        std::vector<int> parent(nb), order;
        std::vector<char> isRoot(nb, 0), done(nb, 0);
        for (size_t r : roots) isRoot[r] = 1;
        for (size_t i = 0; i < nb; ++i) parent[i] = *reinterpret_cast<const int*>(bv[0] + i * kBoneSize + kBoneParent);
        for (size_t pass = 0; pass < 64 && order.size() < nb; ++pass)
            for (size_t i = 0; i < nb; ++i)
                if (!done[i] && (parent[i] < 0 || size_t(parent[i]) >= nb || done[size_t(parent[i])])) { done[i] = 1; order.push_back(int(i)); }
        std::vector<float> bindMS(nb * 9), ms(nb * 9);
        const float id[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
        auto parentOf = [&](std::vector<float>& m, int i) -> const float* { return parent[i] >= 0 && size_t(parent[i]) < nb ? &m[size_t(parent[i]) * 9] : id; };
        for (int i : order)
        {
            float bl[9]; QuatAxis(reinterpret_cast<const float*>(bv[0] + size_t(i) * kBoneSize + 36), bl);
            Mul(bl, parentOf(bindMS, i), &bindMS[size_t(i) * 9]);
        }
        const std::string anim = AnimName(L.header.data());
        for (size_t r : roots)               // the rig the anim was converted with, else the body's own bind
        {
            size_t n; const char* s = NameAt(bv[0] + r * kBoneSize, n);
            float rig[9];
            if (BindInRig(anim, LowerName(s, n), rig)) memcpy(&bindMS[r * 9], rig, sizeof rig);
        }
        for (int f = 0; f < frames; ++f)
            for (int i : order)
            {
                float loc[9];
                const int pi = L.map[size_t(i)];
                const Track t = pi >= 0 ? TrackOf(L.parts.data() + size_t(pi) * kPartSize) : Track{};
                if (isRoot[size_t(i)] && t.nq)
                {
                    float* q = const_cast<float*>(t.q) + std::min(size_t(f), t.nq - 1) * 4;
                    float top[9], a[9], inv[9];
                    QuatAxis(q, top);
                    Mul(top, &bindMS[size_t(i) * 9], a);
                    Transpose(parentOf(ms, i), inv);
                    Mul(a, inv, loc);
                    AxisQuat(loc, q);
                }
                else if (t.nq) QuatAxis(t.q + std::min(size_t(f), t.nq - 1) * 4, loc);
                else QuatAxis(reinterpret_cast<const float*>(bv[0] + size_t(i) * kBoneSize + 36), loc);
                Mul(loc, parentOf(ms, i), &ms[size_t(i) * 9]);
            }
    }

    bool BuildLayer(Layer& L, void* top, const int* topMap, uint8_t* const* bv)
    {
        const uint8_t* ta = static_cast<const uint8_t*>(top);
        const uint8_t* ba = static_cast<const uint8_t*>(L.baseAnim);
        L.header.assign(240, 0);
        if (!CopyBytes(L.header.data(), ta, 240)) return false;
        const int topFrames = std::max(1, *reinterpret_cast<const int*>(ta + kAnimFrames));
        const float topFps = *reinterpret_cast<const float*>(ta + 72), baseFps = *reinterpret_cast<const float*>(ba + 72);
        const int baseFrames = std::max(1, *reinterpret_cast<const int*>(ba + kAnimFrames));
        uint8_t* const* tp = reinterpret_cast<uint8_t* const*>(ta + kAnimParts);
        uint8_t* const* bp = reinterpret_cast<uint8_t* const*>(ba + kAnimParts);
        const size_t ntp = size_t(tp[1] - tp[0]) / kPartSize, nbp = size_t(bp[1] - bp[0]) / kPartSize;
        const size_t nb = size_t(bv[1] - bv[0]) / kBoneSize;
        L.parts.assign(tp[0], tp[0] + ntp * kPartSize);
        L.map.assign(nb, -1);
        L.bufs.clear();
        L.bufs.reserve(nb * 3);
        L.roots = 0;
        // the base part of a bone, resampled to the top anim's frames at the base's own speed
        auto basePart = [&](size_t i, std::vector<float>& Q, std::vector<float>& V, std::vector<float>& W) -> const uint8_t*
        {
            size_t bn; const char* bname = NameAt(bv[0] + i * kBoneSize, bn);
            for (size_t k = 0; k < nbp; ++k)
            {
                const uint8_t* part = bp[0] + k * kPartSize;
                size_t pn; const char* pname = NameAt(part, pn);
                if (pn != bn || memcmp(pname, bname, bn)) continue;
                const float* q = *reinterpret_cast<float* const*>(part + 32);
                const float* v = *reinterpret_cast<float* const*>(part + 56);
                const float* w = *reinterpret_cast<float* const*>(part + 80);
                const size_t nq = size_t(*reinterpret_cast<float* const*>(part + 40) - q) / 4, nv = size_t(*reinterpret_cast<float* const*>(part + 64) - v) / 3;
                const size_t nw = w ? size_t(*reinterpret_cast<float* const*>(part + 88) - w) / 4 : 0;
                if (!nq || !nv) return nullptr;
                Q.assign(size_t(topFrames) * 4, 0.0f); V.assign(size_t(topFrames) * 3, 0.0f); W.assign(size_t(topFrames) * 4, 0.0f);
                for (int f = 0; f < topFrames; ++f)
                {
                    const double sec = topFps > 0 ? f / double(topFps) : 0.0;
                    const size_t bf = size_t(llround(sec * (baseFps > 0 ? baseFps : 30.0))) % size_t(baseFrames);
                    memcpy(&Q[size_t(f) * 4], q + std::min(bf, nq - 1) * 4, 16);
                    memcpy(&V[size_t(f) * 3], v + std::min(bf, nv - 1) * 3, 12);
                    if (nw) memcpy(&W[size_t(f) * 4], w + std::min(bf, nw - 1) * 4, 16);
                }
                return part;
            }
            return nullptr;
        };
        auto add = [&](size_t i, const uint8_t* part, std::vector<float>& Q, std::vector<float>& V, std::vector<float>& W)
        {
            std::vector<uint8_t> np(part, part + kPartSize);
            L.bufs.push_back(std::move(Q)); PutVec(np.data() + 32, L.bufs.back().data(), L.bufs.back().size());
            L.bufs.push_back(std::move(V)); PutVec(np.data() + 56, L.bufs.back().data(), L.bufs.back().size());
            L.bufs.push_back(std::move(W)); PutVec(np.data() + 80, L.bufs.back().data(), L.bufs.back().size());
            L.map[i] = int(L.parts.size() / kPartSize);
            L.parts.insert(L.parts.end(), np.begin(), np.end());
        };
        std::vector<size_t> roots;
        for (size_t i = 0; i < nb; ++i)
        {
            std::vector<float> Q, V, W;
            if (topMap[i] < 0)
            {
                if (const uint8_t* part = basePart(i, Q, V, W)) add(i, part, Q, V, W);
                continue;
            }
            L.map[i] = topMap[i];
            // a torso root sits where the base pose puts it: the game lays torso anims on torso_stabilizer at the pelvis
            const int parent = *reinterpret_cast<const int*>(bv[0] + i * kBoneSize + kBoneParent);
            if (parent >= 0 && size_t(parent) < nb && topMap[parent] >= 0) continue;
            if (!basePart(i, Q, V, W)) continue;
            const uint8_t* top = tp[0] + size_t(topMap[i]) * kPartSize;
            const float* tq = *reinterpret_cast<float* const*>(top + 32);
            const float* tw = *reinterpret_cast<float* const*>(top + 80);
            const size_t ntq = size_t(*reinterpret_cast<float* const*>(top + 40) - tq) / 4;
            const size_t ntw = tw ? size_t(*reinterpret_cast<float* const*>(top + 88) - tw) / 4 : 0;
            if (!ntq) continue;
            for (int f = 0; f < topFrames; ++f)
            {
                memcpy(&Q[size_t(f) * 4], tq + std::min(size_t(f), ntq - 1) * 4, 16);
                if (ntw) memcpy(&W[size_t(f) * 4], tw + std::min(size_t(f), ntw - 1) * 4, 16);
            }
            add(i, top, Q, V, W);
            roots.push_back(i);
            ++L.roots;
        }
        RebaseRoots(L, bv, roots, topFrames);
        uint8_t* pb = L.parts.data(); uint8_t* pe = pb + L.parts.size();
        memcpy(L.header.data() + kAnimParts, &pb, 8); memcpy(L.header.data() + kAnimParts + 8, &pe, 8); memcpy(L.header.data() + kAnimParts + 16, &pe, 8);
        L.mapVec[0] = L.map.data(); L.mapVec[1] = L.map.data() + L.map.size(); L.mapVec[2] = L.mapVec[1];
        L.headerPtr = L.header.data();
        L.top = top; L.bones = bv[0];
        return true;
    }
    bool BuildLayerSafe(Layer& L, void* top, const int* topMap, uint8_t* const* bv)
    {
        __try { return BuildLayer(L, top, topMap, bv); }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }
    // ---- ADS nodes: ADS Up and Down blended 1:1 per bone with the playing anim, as the game's viewmodel tree does ----
    struct Overlaid
    {
        std::vector<uint8_t> header, parts;
        std::vector<std::vector<float>> bufs;
        std::vector<int> map; int* mapVec[3] = {};
        void* headerPtr = nullptr;
    };
    struct AdsNode
    {
        std::string name;
        void* anim = nullptr; int64_t ctrl = 0;
        float weight = 0, time = 0;          // time 0 to 1 over the anim, set each frame
        AdsTracks tracks; bool hasTracks = false;
    };
    struct AdsState
    {
        AdsNode node[2];                     // ADS Up, ADS Down
        Overlaid built;                      // rebuilt on every pose call, an anim address can be freed and reused
        unsigned calls = 0, hits = 0;
        std::string note;                    // how the playing anim's bones under the ADS anims counted (status)
        bool lerp = false;                   // the playing anim keeps 1 - the node weights on every bone (a pose crossfade)
    };
    AdsState g_ads;

    // ---- the other hand of a dual wield pair: its anim on the bones the playing anim leaves out, on its own clock ----
    struct Side
    {
        uint8_t* gun = nullptr;              // the other hand's gun entry
        std::string name;
        void* anim = nullptr; int64_t ctrl = 0;
        float time = 0;                      // 0 to 1 over the anim, set each frame
        bool both = false;                   // the playing anim moves both hands, the gun follows it too
    };
    Side g_side;
    bool SideOn() { return g_side.anim && !g_side.both; }

    // the track at time 0 to 1 (first key to last), linear between keys
    void Sample(const Track& t, float time, float* q, float* v)
    {
        const float fq = std::clamp(time, 0.0f, 1.0f) * float(t.nq - 1), fv = std::clamp(time, 0.0f, 1.0f) * float(t.nv - 1);
        const size_t q0 = size_t(fq), q1 = std::min(q0 + 1, t.nq - 1), v0 = size_t(fv), v1 = std::min(v0 + 1, t.nv - 1);
        const float aq = fq - float(q0), av = fv - float(v0);
        const float* A = t.q + q0 * 4; const float* B = t.q + q1 * 4;
        const float sgn = A[0] * B[0] + A[1] * B[1] + A[2] * B[2] + A[3] * B[3] < 0 ? -1.0f : 1.0f;
        float len = 0;
        for (int c = 0; c < 4; ++c) { q[c] = A[c] * (1 - aq) + B[c] * sgn * aq; len += q[c] * q[c]; }
        len = len > 0 ? 1.0f / std::sqrt(len) : 1.0f;
        for (int c = 0; c < 4; ++c) q[c] *= len;
        for (int c = 0; c < 3; ++c) v[c] = t.v[v0 * 3 + c] * (1 - av) + t.v[v1 * 3 + c] * av;
    }

    void SampleKeys(const std::vector<AdsKey>& keys, float time, float* q, float* v)
    {
        const float f = std::clamp(time, 0.0f, 1.0f) * float(keys.size() - 1);
        const size_t k0 = size_t(f), k1 = std::min(k0 + 1, keys.size() - 1);
        const float a = f - float(k0);
        const AdsKey& A = keys[k0]; const AdsKey& B = keys[k1];
        const float sgn = A.q[0] * B.q[0] + A.q[1] * B.q[1] + A.q[2] * B.q[2] + A.q[3] * B.q[3] < 0 ? -1.0f : 1.0f;
        float len = 0;
        for (int c = 0; c < 4; ++c) { q[c] = A.q[c] * (1 - a) + B.q[c] * sgn * a; len += q[c] * q[c]; }
        len = len > 0 ? 1.0f / std::sqrt(len) : 1.0f;
        for (int c = 0; c < 4; ++c) q[c] *= len;
        for (int c = 0; c < 3; ++c) v[c] = A.v[c] * (1 - a) + B.v[c] * a;
    }


    const uint8_t* FindPart(const void* anim, const char* name, size_t n)
    {
        uint8_t* const* pp = reinterpret_cast<uint8_t* const*>(static_cast<const uint8_t*>(anim) + kAnimParts);
        const size_t np = size_t(pp[1] - pp[0]) / kPartSize;
        for (size_t k = 0; k < np; ++k)
        {
            size_t pn; const char* pname = NameAt(pp[0] + k * kPartSize, pn);
            if (pn == n && !memcmp(pname, name, n)) return pp[0] + k * kPartSize;
        }
        return nullptr;
    }

    // ---- parts below bones the export leaves out ----
    // APE stores them local to the rig parent's bind pose, the game local to the nearest exported ancestor.
    Xform Then(const Xform& l, const Xform& p);
    Xform Inverse(const Xform& x)
    {
        Xform r{};
        Transpose(x.a, r.a);
        VecMul(x.o, r.a, r.o);
        for (float& v : r.o) v = -v;
        return r;
    }
    bool IsIdentity(const Xform& x)
    {
        for (int k = 0; k < 3; ++k) if (std::fabs(x.o[k]) > 0.01f) return false;
        for (int k = 0; k < 9; ++k) if (std::fabs(x.a[k] - (k % 4 ? 0.0f : 1.0f)) > 0.001f) return false;
        return true;
    }
    using Skeleton = std::vector<ba::xanimbin::Bone>;
    bool RebaseParts(void* anim, const Skeleton& rig, AnimInfo& info, const AnimInfo* last)
    {
        uint8_t* const* pp = reinterpret_cast<uint8_t* const*>(static_cast<const uint8_t*>(anim) + kAnimParts);
        const size_t np = size_t(pp[1] - pp[0]) / kPartSize;
        std::unordered_map<std::string, int> partOf;
        for (size_t k = 0; k < np; ++k) { size_t n; const char* s = NameAt(pp[0] + k * kPartSize, n); partOf.emplace(LowerName(s, n), int(k)); }
        std::vector<Track> track(rig.size());
        for (size_t i = 0; i < rig.size(); ++i)
            if (const auto it = partOf.find(rig[i].name); it != partOf.end()) track[i] = TrackOf(pp[0] + size_t(it->second) * kPartSize);
        auto has = [&](int i) { return track[size_t(i)].nq && track[size_t(i)].nv; };
        auto bind = [&](int i) { Xform x{}; memcpy(x.o, rig[size_t(i)].bind.o, 12); memcpy(x.a, rig[size_t(i)].bind.axis, 36); return x; };
        auto key = [&](int i, size_t f)
        {
            const Track& t = track[size_t(i)];
            Xform x{};
            QuatAxis(t.q + std::min(f, t.nq - 1) * 4, x.a);
            memcpy(x.o, t.v + std::min(f, t.nv - 1) * 3, 12);
            return x;
        };
        // APE's key is local to the parent's part, without one it is against the bone's own bind
        auto world = [&](int i, size_t f)
        {
            Xform w = key(i, f);
            for (int p = rig[size_t(i)].parent; p >= 0; i = p, p = rig[size_t(p)].parent)
            {
                if (!has(p)) return Then(w, bind(i));
                w = Then(w, key(p, f));
            }
            return w;
        };
        struct Change { size_t bone; std::vector<float> q, v; };
        std::vector<Change> changes;
        for (size_t i = 0; i < rig.size(); ++i)
        {
            const int parent = rig[i].parent;
            if (!has(int(i))) continue;
            int above = parent;
            bool plain = true;               // the bones between rest on their parent, so both ways of storing agree on them
            for (; above >= 0 && !has(above); above = rig[size_t(above)].parent)
                if (const int p = rig[size_t(above)].parent; p >= 0) plain = plain && IsIdentity(Then(bind(above), Inverse(bind(p))));
            if (above < 0) info.roots.push_back(rig[i].name);
            if (parent < 0 || above == parent || !plain || (above < 0 && IsIdentity(bind(int(i))))) continue;
            const Track& t = track[i];
            Change c{i, std::vector<float>(t.nq * 4), std::vector<float>(t.nv * 3)};
            for (size_t f = 0; f < std::max(t.nq, t.nv); ++f)
            {
                Xform x = Then(key(int(i), f), bind(int(i)));   // APE's key is against the bone's own bind
                if (above >= 0) x = Then(x, Inverse(world(above, f)));
                if (f < t.nv) memcpy(&c.v[f * 3], x.o, 12);
                if (f >= t.nq) continue;
                float* q = &c.q[f * 4];
                AxisQuat(x.a, q);
                if (f && q[0] * q[-4] + q[1] * q[-3] + q[2] * q[-2] + q[3] * q[-1] < 0) for (int k = 0; k < 4; ++k) q[k] = -q[k];
            }
            changes.push_back(std::move(c));
        }
        info.known = true;
        for (const Change& c : changes) info.rebased.push_back(rig[c.bone].name);
        if (changes.empty()) return false;
        const Track& first = track[changes[0].bone];
        info.keyAt[0] = first.q; info.keyAt[1] = first.v;
        // APE can hand out an anim again that already has the change
        const bool again = last && last->name == info.name && last->keyAt[0] == first.q && last->keyAt[1] == first.v
                        && !memcmp(last->key, first.q, 16) && !memcmp(last->key + 4, first.v, 12);
        if (!again)
            for (const Change& c : changes)
            {
                memcpy(const_cast<float*>(track[c.bone].q), c.q.data(), c.q.size() * 4);
                memcpy(const_cast<float*>(track[c.bone].v), c.v.data(), c.v.size() * 4);
            }
        memcpy(info.key, first.q, 16); memcpy(info.key + 4, first.v, 12);
        return !again;
    }
    bool RebasePartsSafe(void* anim, const Skeleton& rig, AnimInfo& info, const AnimInfo* last)
    {
        __try { return RebaseParts(anim, rig, info, last); }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }
    // the skeleton of a Model File, read again when the file changes, main thread
    const Skeleton* ModelFile(const std::string& path)
    {
        struct File { FILETIME stamp{}; Skeleton bones; };
        static std::unordered_map<std::string, File> files;
        WIN32_FILE_ATTRIBUTE_DATA fa{};
        if (path.empty() || !GetFileAttributesExA(path.c_str(), GetFileExInfoStandard, &fa)) return nullptr;
        if (files.size() > 256) files.clear();
        File& file = files[path];
        if (CompareFileTime(&file.stamp, &fa.ftLastWriteTime) != 0)
        {
            std::string err;
            file.stamp = fa.ftLastWriteTime;
            if (!ba::xanimbin::LoadSkeleton(path, file.bones, err)) rp::Log("xanimpreview: %s", err.c_str());
        }
        return file.bones.empty() ? nullptr : &file.bones;
    }
    // a bone's bind rotation in the anim's Model File, relative to the rig's root
    bool BindInRig(const std::string& anim, const std::string& bone, float* m)
    {
        const Skeleton* rig = ModelFile(ba::weaponpreview::AnimModelFile(anim));
        if (!rig) return false;
        for (size_t i = 0; i < rig->size(); ++i)
        {
            if ((*rig)[i].name != bone) continue;
            size_t root = i;
            while ((*rig)[root].parent >= 0) root = size_t((*rig)[root].parent);
            float inv[9];
            Transpose(&(*rig)[root].bind.axis[0][0], inv);
            Mul(&(*rig)[i].bind.axis[0][0], inv, m);
            return true;
        }
        return false;
    }
    void RebaseExported(void* anim, AnimInfo& info)
    {
        const Skeleton* rig = ModelFile(ba::weaponpreview::AnimModelFile(info.name));
        if (!rig) return;
        AnimInfo last{};
        AcquireSRWLockShared(&g_lock);
        const auto it = g_anims.find(anim);
        const bool seen = it != g_anims.end();
        if (seen) last = it->second;
        ReleaseSRWLockShared(&g_lock);
        g_rebased += RebasePartsSafe(anim, *rig, info, seen ? &last : nullptr);
    }

    bool BuildAds(Overlaid& O, void* top, const int* topMap, uint8_t* const* bv, const Side* side, std::string* note)
    {
        const uint8_t* ta = static_cast<const uint8_t*>(top);
        O.header.assign(240, 0);
        if (!CopyBytes(O.header.data(), ta, 240)) return false;
        const size_t frames = size_t(std::max(1, *reinterpret_cast<const int*>(ta + kAnimFrames)));
        uint8_t* const* tp = reinterpret_cast<uint8_t* const*>(ta + kAnimParts);
        const size_t ntp = size_t(tp[1] - tp[0]) / kPartSize;
        const size_t nb = size_t(bv[1] - bv[0]) / kBoneSize;
        O.parts.assign(tp[0], tp[0] + ntp * kPartSize);
        O.map.assign(topMap, topMap + nb);
        O.bufs.clear();
        O.bufs.reserve(nb * 3);
        bool any = false;
        for (size_t i = 0; i < nb; ++i)
        {
            const uint8_t* bone = bv[0] + i * kBoneSize;
            size_t bn; const char* bname = NameAt(bone, bn);
            float nq[2][4], nv[2][3], nw[2] = {0, 0};
            const uint8_t* npart = nullptr;
            bool fromExport = false;
            for (int k = 0; k < 2; ++k)
            {
                const AdsNode& N = g_ads.node[k];
                if (!N.anim || N.weight <= 0.0001f) continue;
                const uint8_t* part = FindPart(N.anim, bname, bn);
                if (N.hasTracks)
                {
                    auto it = N.tracks.find(LowerName(bname, bn));
                    if (it == N.tracks.end() || it->second.empty()) continue;
                    SampleKeys(it->second, N.time, nq[k], nv[k]);
                    fromExport = true;
                }
                else
                {
                    if (!part) continue;
                    const Track t = TrackOf(part);
                    if (!t.nq || !t.nv) continue;
                    Sample(t, N.time, nq[k], nv[k]);
                }
                nw[k] = N.weight;
                if (!npart) npart = part;
            }
            const uint8_t* tpart = topMap[i] >= 0 && size_t(topMap[i]) < ntp ? tp[0] + size_t(topMap[i]) * kPartSize : nullptr;
            const uint8_t* spart = side && !tpart ? FindPart(side->anim, bname, bn) : nullptr;
            const Track S = spart ? TrackOf(spart) : Track{};
            if (!S.nq || !S.nv) spart = nullptr;
            float sq[4] = {}, sv[3] = {};
            if (spart) Sample(S, side->time, sq, sv);
            const uint8_t* own = tpart ? tpart : spart;
            if (!npart && (fromExport || spart)) npart = own;
            if (!npart)
            {
                // the game's converter drops the playing anim's roots, one no ADS anim moves keeps its bind (tag_cambone)
                if (tpart && !g_ads.lerp && Listed(top, &AnimInfo::roots, LowerName(bname, bn)) == 1) { O.map[i] = -1; any = true; }
                continue;
            }
            const Track T = tpart ? TrackOf(tpart) : Track{};
            // the converter drops an export's root bones, a bone with no ancestor that has a track in the anim
            bool rooted = false;
            for (int p = *reinterpret_cast<const int*>(bone + kBoneParent), guard = 0; p >= 0 && size_t(p) < nb && guard < 64 && !rooted; ++guard)
            {
                size_t pn; const char* pname = NameAt(bv[0] + size_t(p) * kBoneSize, pn);
                rooted = spart ? FindPart(side->anim, pname, pn) != nullptr : topMap[p] >= 0;
                p = *reinterpret_cast<const int*>(bv[0] + size_t(p) * kBoneSize + kBoneParent);
            }
            // the Model File decides it, its hierarchy can differ from the arms'
            if (own) if (const int root = Listed(spart ? side->anim : top, &AnimInfo::roots, LowerName(bname, bn)); root >= 0) rooted = !root;
            const bool joins = T.nq && T.nv && (rooted || g_ads.lerp);
            const bool sideJoins = spart && (rooted || nw[0] + nw[1] <= 0);
            if (note && !spart) *note += std::string(bname, bn) + (joins ? " in the playing anim (1:1 with ADS)" : tpart ? " a root of the playing anim, dropped by the converter (ADS alone)" : " not in the playing anim (ADS alone)")
                             + (fromExport ? ", ADS from the export; " : "; ");
            const size_t keys = std::max({frames + 1, T.nq, T.nv});
            std::vector<float> Q(keys * 4), V(keys * 3), Wt(keys * 4, 0.0f);
            for (size_t f = 0; f < keys; ++f)
            {
                float q[4] = {0, 0, 0, 0}, v[3] = {0, 0, 0}, wsum = 0;
                const float* ref = nullptr;
                auto add = [&](const float* aq, const float* av, float w)
                {
                    if (!ref) ref = aq;
                    const float sgn = aq[0] * ref[0] + aq[1] * ref[1] + aq[2] * ref[2] + aq[3] * ref[3] < 0 ? -1.0f : 1.0f;
                    for (int c = 0; c < 4; ++c) q[c] += aq[c] * sgn * w;
                    for (int c = 0; c < 3; ++c) v[c] += av[c] * w;
                    wsum += w;
                };
                if (joins) add(T.q + std::min(f, T.nq - 1) * 4, T.v + std::min(f, T.nv - 1) * 3, g_ads.lerp ? std::max(0.0f, 1.0f - nw[0] - nw[1]) : 1.0f);
                if (sideJoins) add(sq, sv, 1.0f);
                for (int k = 0; k < 2; ++k) if (nw[k] > 0) add(nq[k], nv[k], nw[k]);
                float len = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
                len = len > 0 ? 1.0f / std::sqrt(len) : 1.0f;
                for (int c = 0; c < 4; ++c) Q[f * 4 + c] = q[c] * len;
                for (int c = 0; c < 3; ++c) V[f * 3 + c] = wsum > 0 ? v[c] / wsum : 0.0f;
                if (T.nw) memcpy(&Wt[f * 4], T.w + std::min(f, T.nw - 1) * 4, 16);
                else if (S.nw) memcpy(&Wt[f * 4], S.w + size_t(side->time * float(S.nw - 1)) * 4, 16);
            }
            std::vector<uint8_t> np(own ? own : npart, (own ? own : npart) + kPartSize);
            O.bufs.push_back(std::move(Q)); PutVec(np.data() + 32, O.bufs.back().data(), O.bufs.back().size());
            O.bufs.push_back(std::move(V)); PutVec(np.data() + 56, O.bufs.back().data(), O.bufs.back().size());
            O.bufs.push_back(std::move(Wt)); PutVec(np.data() + 80, O.bufs.back().data(), O.bufs.back().size());
            if (tpart) memcpy(O.parts.data() + size_t(topMap[i]) * kPartSize, np.data(), kPartSize);
            else { O.map[i] = int(O.parts.size() / kPartSize); O.parts.insert(O.parts.end(), np.begin(), np.end()); }
            any = true;
        }
        if (!any) return false;
        uint8_t* pb = O.parts.data(); uint8_t* pe = pb + O.parts.size();
        memcpy(O.header.data() + kAnimParts, &pb, 8); memcpy(O.header.data() + kAnimParts + 8, &pe, 8); memcpy(O.header.data() + kAnimParts + 16, &pe, 8);
        O.mapVec[0] = O.map.data(); O.mapVec[1] = O.map.data() + O.map.size(); O.mapVec[2] = O.mapVec[1];
        O.headerPtr = O.header.data();
        return true;
    }
    bool BuildAdsSafe(Overlaid& O, void* top, const int* topMap, uint8_t* const* bv, const Side* side, std::string* note)
    {
        __try { return BuildAds(O, top, topMap, bv, side, note); }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    std::string AnimName(void* anim);

    // ---- local pose: a bone copy without the bind offset on animated bones ----
    thread_local std::vector<uint8_t> t_bones;

    struct Hidden
    {
        uint8_t* entry;
        std::vector<std::string> tags;
        uint8_t* bones = nullptr;            // the model's bone vector `index` was found in
        std::vector<int> index;
        std::vector<std::string> parked;     // of `index`: put there by HideParked
        bool posed = false, still = false;   // still: it got an anim that moves none of its bones, so that APE computes its pose
    };
    std::vector<Hidden> g_hiddenTags;
    bool g_hideTags = true;              // test harness
    bool HideBones(uint8_t* begin, size_t n, const int* map, void* anim, float t);
    const size_t kInstCenter = 232, kInstRadius = 256;   // the model's sphere in world space
    const size_t kModelSurfaces = 96, kSurfaceSize = 64, kSurfaceVerts = 16, kSurfaceIndices = 40, kVertSize = 64;   // a vertex starts with its position
    uint8_t* g_bindEntry = nullptr;      // SetBindPose
    bool InBindPose(const uint8_t* begin);
    uint8_t* g_parkEntry = nullptr;      // HideParked
    const float kParkedAway = 10, kParkedGap = 2;
    std::string g_parkedModels;
    float g_gunBox[6] = {};              // HideParkedModels: the gun model without its loose pieces, low and high corner
    bool g_haveGunBox = false;
    void FindParked(Hidden& h, const uint8_t* begin, size_t n, const int* map, void* anim);
    bool StillGun(const uint8_t* begin)
    {
        for (const Hidden& h : g_hiddenTags) if (h.still && h.bones == begin) return true;
        return false;
    }
    // ---- left hand grip: the body's left arm brought to the weapon's grip offsets, as the game's IK does ----
    struct GripState
    {
        bool on = false;
        uint8_t* entry = nullptr;
        Grip grip;
        uint8_t* bones = nullptr;            // the bone vector `index` was found in
        int index[6] = {-1, -1, -1, -1, -1, -1};   // upper arm, forearm, hand, wrist twist, weapon tag, clavicle
        unsigned calls = 0;
        float dist = 0, lerp = 0, reach = 0, moved = 0;
    };
    GripState g_grip;
    const float kGripReach = 2.3f;           // hand origin to the middle of the grip, along the hand
    const float kGripNear = 3.0f, kGripFar = 8.0f;   // full IK up to near, none from far on
    const float kArmSlack = 0.1f;            // the arm stops this short of straight
    const float kTwistShare = 0.9f;          // the roll the wrist twist bone gives back

    struct Joint { float o[3]; float a[9]; };
    float Dot(const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
    void Cross(const float* a, const float* b, float* r) { r[0] = a[1] * b[2] - a[2] * b[1]; r[1] = a[2] * b[0] - a[0] * b[2]; r[2] = a[0] * b[1] - a[1] * b[0]; }
    float Unit(float* v) { const float n = std::sqrt(Dot(v, v)); if (n > 1e-6f) for (int c = 0; c < 3; ++c) v[c] /= n; return n; }

    void ReadJoint(const uint8_t* at, Joint& j) { QuatAxis(reinterpret_cast<const float*>(at), j.a); memcpy(j.o, at + 16, 12); }
    void WriteJoint(uint8_t* at, const Joint& j) { AxisQuat(j.a, reinterpret_cast<float*>(at)); memcpy(at + 16, j.o, 12); const float two = 2.0f; memcpy(at + 28, &two, 4); }
    Joint Under(const Joint& local, const Joint& parent)
    {
        Joint r;
        Mul(local.a, parent.a, r.a);
        for (int c = 0; c < 3; ++c) r.o[c] = parent.o[c] + local.o[0] * parent.a[c] + local.o[1] * parent.a[3 + c] + local.o[2] * parent.a[6 + c];
        return r;
    }
    // j as rigid with a joint that went from `was` to `now`
    Joint Moved(const Joint& j, const Joint& was, const Joint& now)
    {
        Joint local; float inv[9], d[3];
        Transpose(was.a, inv);
        for (int c = 0; c < 3; ++c) d[c] = j.o[c] - was.o[c];
        VecMul(d, inv, local.o);
        Mul(j.a, inv, local.a);
        return Under(local, now);
    }
    Joint JointAt(const uint8_t* pose, int bone) { Joint r; ReadJoint(pose + size_t(bone) * kPoseSize, r); return r; }
    // rows along a bone and its hinge
    void HingeFrame(const float* along, const float* hinge, float* m)
    {
        memcpy(m, along, 12);
        const float d = Dot(hinge, along);
        for (int c = 0; c < 3; ++c) m[6 + c] = hinge[c] - along[c] * d;
        Unit(m + 6);
        Cross(m + 6, m, m + 3);
    }
    // turns `axis` by what brings one frame onto the other
    void TurnFrame(const float* axis, const float* from, const float* to, float* r)
    {
        float inv[9], turn[9];
        Transpose(from, inv);
        Mul(inv, to, turn);
        Mul(axis, turn, r);
    }

    bool FindGripBones(const uint8_t* bones, size_t nb)
    {
        static const char* const names[6] = {"j_shoulder_le", "j_elbow_le", "j_wrist_le", "j_wristtwist_le", "tag_weapon_right", "j_clavicle_le"};
        for (int& i : g_grip.index) i = -1;
        for (size_t i = 0; i < nb; ++i)
        {
            size_t n; const char* name = NameAt(bones + i * kBoneSize, n);
            for (int k = 0; k < 6; ++k) if (g_grip.index[k] < 0 && strlen(names[k]) == n && !_strnicmp(name, names[k], n)) g_grip.index[k] = int(i);
        }
        return true;
    }

    void ApplyGrip(uint8_t* pose, const uint8_t* bones, size_t nb)
    {
        const int* ix = g_grip.index;
        if (ix[0] < 0 || ix[1] < 0 || ix[2] < 0 || ix[4] < 0) return;
        auto parentOf = [&](int i) { return *reinterpret_cast<const int*>(bones + size_t(i) * kBoneSize + kBoneParent); };
        if (parentOf(ix[1]) != ix[0] || parentOf(ix[2]) != ix[1]) return;
        const Joint S = JointAt(pose, ix[0]), E = JointAt(pose, ix[1]), H = JointAt(pose, ix[2]), W = JointAt(pose, ix[4]);   // model space

        // the hand in the weapon's space, and how far its grip is from where the weapon is held
        float inv[9], rel[3], la[9], lo[3], dist = 0;
        Transpose(W.a, inv);
        for (int c = 0; c < 3; ++c) rel[c] = H.o[c] - W.o[c];
        VecMul(rel, inv, lo);
        Mul(H.a, inv, la);
        for (int c = 0; c < 3; ++c) { const float d = lo[c] + kGripReach * la[c] - g_grip.grip.center[c]; dist += d * d; }
        dist = std::sqrt(dist);
        const float lerp = std::clamp(1.0f - (dist - kGripNear) / (kGripFar - kGripNear), 0.0f, 1.0f);
        ++g_grip.calls; g_grip.dist = dist; g_grip.lerp = lerp; g_grip.moved = g_grip.reach = 0;
        if (lerp <= 0.01f) return;

        Joint local, goal;
        float turn[9];
        AnglesRows(g_grip.grip.rotation, turn);
        Mul(la, turn, local.a);
        for (int c = 0; c < 3; ++c) local.o[c] = lo[c] + g_grip.grip.offset[c];
        goal = Under(local, W);
        float hq[4], gq[4];
        AxisQuat(H.a, hq); AxisQuat(goal.a, gq);
        const float sgn = hq[0] * gq[0] + hq[1] * gq[1] + hq[2] * gq[2] + hq[3] * gq[3] < 0 ? -1.0f : 1.0f;
        for (int c = 0; c < 4; ++c) hq[c] += (gq[c] * sgn - hq[c]) * lerp;
        QuatAxis(hq, goal.a);
        for (int c = 0; c < 3; ++c) goal.o[c] = H.o[c] + (goal.o[c] - H.o[c]) * lerp;

        // two bones and a hinge: the elbow stays on the side the anim bends it to
        float up[3], fore[3], dir[3];
        for (int c = 0; c < 3; ++c) { up[c] = E.o[c] - S.o[c]; fore[c] = H.o[c] - E.o[c]; dir[c] = goal.o[c] - S.o[c]; }
        const float l1 = Unit(up), l2 = Unit(fore);
        float d = Unit(dir);
        if (l1 < 0.1f || l2 < 0.1f || d < 0.1f) return;
        d = std::clamp(d, std::fabs(l1 - l2) + kArmSlack, l1 + l2 - kArmSlack);
        g_grip.reach = d / (l1 + l2);
        float hinge[3], mid[3];
        const float along = Dot(S.a + 6, dir);
        for (int c = 0; c < 3; ++c) hinge[c] = S.a[6 + c] - dir[c] * along;
        if (Unit(hinge) < 1e-3f) return;
        Cross(hinge, dir, mid);
        if (Dot(mid, up) < 0) for (float& c : mid) c = -c;
        const float x = (l1 * l1 + d * d - l2 * l2) / (2 * d), y = std::sqrt(std::max(0.0f, l1 * l1 - x * x));
        float newUp[3], newFore[3];
        for (int c = 0; c < 3; ++c) { newUp[c] = dir[c] * x + mid[c] * y; newFore[c] = dir[c] * d - newUp[c]; }
        Unit(newUp); Unit(newFore);
        Joint was[4] = {S, E, H, Joint{}}, now[4] = {S, E, H, Joint{}};
        float from[9], to[9];
        HingeFrame(up, S.a + 6, from); HingeFrame(newUp, hinge, to); TurnFrame(S.a, from, to, now[0].a);
        HingeFrame(fore, S.a + 6, from); HingeFrame(newFore, hinge, to); TurnFrame(E.a, from, to, now[1].a);
        memcpy(now[2].a, goal.a, sizeof goal.a);
        for (int c = 0; c < 3; ++c) { now[1].o[c] = S.o[c] + newUp[c] * l1; now[2].o[c] = now[1].o[c] + newFore[c] * l2; }
        if (ix[3] >= 0)
        {
            const float back[3] = {0, 0, -kTwistShare * lerp * g_grip.grip.rotation[2]};
            was[3] = JointAt(pose, ix[3]);
            now[3] = Moved(was[3], E, now[1]);
            float t[9]; AnglesRows(back, turn); Mul(turn, now[3].a, t); memcpy(now[3].a, t, sizeof t);
        }
        // every bone below a moved joint goes with the nearest one
        for (size_t i = 0; i < nb; ++i)
            for (int p = int(i), guard = 0; p >= 0 && size_t(p) < nb && guard < 64; p = parentOf(p), ++guard)
            {
                int k = 0;
                while (k < 4 && ix[k] != p) ++k;
                if (k == 4) continue;
                WriteJoint(pose + i * kPoseSize, Moved(JointAt(pose, int(i)), was[k], now[k]));
                break;
            }
        for (int c = 0; c < 3; ++c) rel[c] = now[2].o[c] - H.o[c];
        g_grip.moved = std::sqrt(Dot(rel, rel));
    }
    void GripPose(void* out, void* bones)
    {
        __try
        {
            uint8_t* const* pv = static_cast<uint8_t* const*>(out);
            uint8_t* const* bv = static_cast<uint8_t* const*>(bones);
            uint8_t* model = Inst(g_grip.entry) ? ModelOf(g_grip.entry) : nullptr;
            if (!model || *reinterpret_cast<uint8_t**>(model + kModelBones) != bv[0]) return;
            const size_t nb = size_t(bv[1] - bv[0]) / kBoneSize;
            if (!nb || size_t(pv[1] - pv[0]) / kPoseSize < nb) return;
            if (g_grip.bones != bv[0] && FindGripBones(bv[0], nb)) g_grip.bones = bv[0];
            ApplyGrip(pv[0], bv[0], nb);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { g_grip.on = false; }
    }

    // ---- a crossfade out of the last drawn pose, bone by bone in parent space ----
    struct FadeState
    {
        void* entry = nullptr;
        uint8_t* bones = nullptr;            // the bone vector `last` was drawn with
        std::vector<uint8_t> last, from;     // model space poses
        float at = 1;                        // the new anim's weight
        unsigned calls = 0, seen = 0, starts = 0, stilled = 0, faults = 0;   // status
        size_t bonesN = 0, posesN = 0;
    } g_fade;

    void BlendPose(uint8_t* pose, const uint8_t* bones, size_t nb)
    {
        static std::vector<Joint> to;
        to.resize(nb);
        for (size_t i = 0; i < nb; ++i) to[i] = JointAt(pose, int(i));
        const auto local = [](const Joint& j, const Joint& parent)
        {
            Joint r; float inv[9], d[3];
            Transpose(parent.a, inv);
            for (int c = 0; c < 3; ++c) d[c] = j.o[c] - parent.o[c];
            VecMul(d, inv, r.o);
            Mul(j.a, inv, r.a);
            return r;
        };
        for (size_t i = 0; i < nb; ++i)
        {
            const int p = *reinterpret_cast<const int*>(bones + i * kBoneSize + kBoneParent);
            const bool child = p >= 0 && size_t(p) < i;
            Joint a = JointAt(g_fade.from.data(), int(i)), b = to[i];
            if (child) { a = local(a, JointAt(g_fade.from.data(), p)); b = local(b, to[size_t(p)]); }
            float qa[4], qb[4];
            AxisQuat(a.a, qa); AxisQuat(b.a, qb);
            const float sgn = qa[0] * qb[0] + qa[1] * qb[1] + qa[2] * qb[2] + qa[3] * qb[3] < 0 ? -1.0f : 1.0f;
            for (int c = 0; c < 4; ++c) qa[c] += (qb[c] * sgn - qa[c]) * g_fade.at;
            Joint r;
            QuatAxis(qa, r.a);
            for (int c = 0; c < 3; ++c) r.o[c] = a.o[c] + (b.o[c] - a.o[c]) * g_fade.at;
            WriteJoint(pose + i * kPoseSize, child ? Under(r, JointAt(pose, p)) : r);
        }
    }
    std::unordered_map<std::string, std::vector<AdsKey>> g_travel;   // anim name -> its export's tag_origin
    // The game poses a player relative to the anim's tag_origin: the player's own movement carries the body.
    void DropTravel(void* anim, float t, uint8_t* pose, size_t nb)
    {
        if (g_travel.empty() || !anim) return;
        const auto it = g_travel.find(AnimName(anim));
        if (it == g_travel.end()) return;
        const std::vector<AdsKey>& k = it->second;
        const float f = float(k.size() - 1) * std::clamp(t, 0.0f, 1.0f);
        const size_t i0 = size_t(f), i1 = std::min(i0 + 1, k.size() - 1);
        const float u = f - float(i0);
        float q[4], inv[9]; Joint o;
        const float sgn = k[i0].q[0] * k[i1].q[0] + k[i0].q[1] * k[i1].q[1] + k[i0].q[2] * k[i1].q[2] + k[i0].q[3] * k[i1].q[3] < 0 ? -1.0f : 1.0f;
        for (int c = 0; c < 4; ++c) q[c] = k[i0].q[c] * (1 - u) + k[i1].q[c] * sgn * u;
        QuatAxis(q, o.a);
        for (int c = 0; c < 3; ++c) o.o[c] = k[i0].v[c] * (1 - u) + k[i1].v[c] * u;
        Transpose(o.a, inv);
        for (size_t i = 0; i < nb; ++i)
        {
            const Joint j = JointAt(pose, int(i));
            Joint r; float d[3];
            for (int c = 0; c < 3; ++c) d[c] = j.o[c] - o.o[c];
            VecMul(d, inv, r.o);
            Mul(j.a, inv, r.a);
            WriteJoint(pose + i * kPoseSize, r);
        }
        ++g_fade.stilled;
    }
    void FadePose(void* out, void* anim, float t, void* bones)
    {
        __try
        {
            uint8_t* const* pv = static_cast<uint8_t* const*>(out);
            uint8_t* const* bv = static_cast<uint8_t* const*>(bones);
            uint8_t* model = Inst(static_cast<uint8_t*>(g_fade.entry)) ? ModelOf(static_cast<uint8_t*>(g_fade.entry)) : nullptr;
            if (!model || *reinterpret_cast<uint8_t**>(model + kModelBones) != bv[0]) return;
            const size_t nb = size_t(bv[1] - bv[0]) / kBoneSize, size = nb * kPoseSize;
            ++g_fade.seen; g_fade.bonesN = nb; g_fade.posesN = size_t(pv[1] - pv[0]) / kPoseSize;
            if (!nb || size_t(pv[1] - pv[0]) < size) return;
            DropTravel(anim, t, pv[0], nb);
            if (g_fade.at < 1 && g_fade.bones == bv[0] && g_fade.from.size() == size) { BlendPose(pv[0], bv[0], nb); ++g_fade.calls; }
            else g_fade.at = 1;
            g_fade.bones = bv[0];
            g_fade.last.resize(size);
            memcpy(g_fade.last.data(), pv[0], size);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { ++g_fade.faults; g_fade.entry = nullptr; g_fade.at = 1; }
    }

    int64_t PoseLocal(void* a1, void* a2, void* a3, void* animRef, uint64_t t, uint64_t flag, void* partMap, void* bones)
    {
        void* anim = animRef ? *static_cast<void**>(animRef) : nullptr;
        if (g_bindEntry && anim && bones && partMap && InBindPose(*static_cast<uint8_t* const*>(bones)))
        {
            // a bone without a part keeps its bind
            const int* const* map = static_cast<const int* const*>(partMap);
            static std::vector<int> none;
            static int* vec[3];
            none.assign(size_t(map[1] - map[0]), -1);
            vec[0] = none.data(); vec[1] = vec[2] = vec[0] + none.size();
            partMap = vec;
        }
        bool layered = bones && StillGun(*static_cast<uint8_t* const*>(bones));   // its bones take no layer
        if (g_on && !layered && anim && bones && partMap && !g_layers.empty())
        {
            const std::string nm = AnimName(anim);
            if (g_seen.size() < 8 && std::find(g_seen.begin(), g_seen.end(), nm) == g_seen.end()) g_seen.push_back(nm);
            auto it = g_layers.find(nm);
            uint8_t* const* bv = static_cast<uint8_t* const*>(bones);
            if (it != g_layers.end() && it->second.baseAnim)
            {
                Layer& L = it->second;
                const unsigned loads = AnimLoads(anim);
                if (L.top == anim && L.loads != loads) { L.top = nullptr; ++g_layerStale; }
                L.loads = loads;
                if ((L.top != anim || L.bones != bv[0]) && !BuildLayerSafe(L, anim, *static_cast<int* const*>(partMap), bv)) L.top = nullptr;
                if (L.top == anim) { animRef = &L.headerPtr; partMap = L.mapVec; ++g_layerCalls; layered = true; }
            }
        }
        if (!layered && g_on && anim && bones && partMap && (g_ads.node[0].anim || g_ads.node[1].anim || SideOn()))
        {
            const std::string nm = AnimName(anim);
            const bool sideGun = SideOn() && nm == g_side.name;
            if (sideGun) memcpy(&t, &g_side.time, 4);   // the low half of the stack slot is the float
            if (nm != g_ads.node[0].name && nm != g_ads.node[1].name)
            {
                ++g_ads.calls;
                std::string note;
                if (BuildAdsSafe(g_ads.built, anim, *static_cast<int* const*>(partMap), static_cast<uint8_t* const*>(bones), SideOn() && !sideGun ? &g_side : nullptr, &note))
                {
                    animRef = &g_ads.built.headerPtr; partMap = g_ads.built.mapVec; ++g_ads.hits;
                    g_ads.note = nm + ": " + note;
                }
            }
        }
        const bool full = anim && FullOffsets(anim);
        if (!g_on || !bones || (!full && g_hiddenTags.empty())) return g_origPose(a1, a2, a3, animRef, t, flag, partMap, bones);
        uint8_t* const* v = static_cast<uint8_t* const*>(bones);
        const int* map = partMap ? *static_cast<int* const*>(partMap) : nullptr;
        const size_t n = v[0] && v[1] > v[0] ? size_t(v[1] - v[0]) / kBoneSize : 0;
        if (!n || (full && !map) || n > 4096) return g_origPose(a1, a2, a3, animRef, t, flag, partMap, bones);
        t_bones.clear();
        if (full)
        {
            t_bones.assign(v[0], v[0] + n * kBoneSize);
            for (size_t i = 0; i < n; ++i)
                if (map[i] >= 0) memset(t_bones.data() + i * kBoneSize + kBoneOffset, 0, 12);
        }
        float at; memcpy(&at, &t, 4);
        if (!g_hiddenTags.empty() && g_hideTags) HideBones(v[0], n, map, anim, at);
        if (t_bones.empty()) return g_origPose(a1, a2, a3, animRef, t, flag, partMap, bones);
        uint8_t* copy[3] = {t_bones.data(), t_bones.data() + n * kBoneSize, t_bones.data() + n * kBoneSize};
        ++g_poseCalls;
        return g_origPose(a1, a2, a3, animRef, t, flag, partMap, copy);
    }
    int64_t hk_LocalPose(void* a1, void* a2, void* a3, void* animRef, uint64_t t, uint64_t flag, void* partMap, void* bones)
    {
        const int64_t r = PoseLocal(a1, a2, a3, animRef, t, flag, partMap, bones);
        if (g_on && g_fade.entry && a1 && bones) { float at; memcpy(&at, &t, 4); FadePose(a1, animRef ? *static_cast<void**>(animRef) : nullptr, at, bones); }
        if (g_on && g_grip.on && g_grip.entry && a1 && bones) GripPose(a1, bones);
        return r;
    }

    // ---- attach: tag check, swapped tags, child tag offset, the anim on the attached model ----
    struct Att
    {
        uint8_t* entry = nullptr;
        uint8_t* parent = nullptr;
        std::string model, ptag, ctag;       // as typed in the asset
        std::string usePtag;                 // the parent tag the placement uses ("" = none)
        std::string animPart;                // the anim part that drives an anim-driven attach
        std::string useCtag;
        Xform child{};                       // the child tag in the attached model's bind pose
        bool haveChild = false, childIsRoot = false, animDriven = false;
        bool onParentBone = false;           // parent is itself attached: placed on its bone as the parent's anim poses it
        bool resolved = false, animated = false, swapped = false;
        ULONGLONG lastTry = 0;
        void* partAnim = nullptr;            // the anim partIndex was found in
        int partIndex = -1;
        std::string note;
        int slot = 0;                        // a weapon's attachment slot (SetSlot), 1 to 5
        Xform offset{};                      // its offset from the parent tag
        std::string idle;                    // the anim its root bone rests in
        std::vector<std::string> gunTags;    // the parent tags tried when the asset names none
        bool ownRoot = false;                // no earlier model has a bone of its root's name, so the anim's part moves it
        Xform parentRoot{};                  // the parent tag is a root bone: its bind pose
        bool onParentRoot = false;
        float rest[3] = {};                  // the anim part's origin at rest
    };
    std::vector<Att> g_atts;
    struct Rest { void* anim = nullptr; int64_t ctrl = 0; };
    std::unordered_map<std::string, Rest> g_rest;   // idle anims of the slots, by name
    std::unordered_map<std::string, bool> g_told;

    void* Holder(uint8_t* entry) { return entry + kEntryHolder; }
    uint8_t* Inst(uint8_t* entry) { return *reinterpret_cast<uint8_t**>(entry + kEntryHolder); }

    void Mul(const float* x, const float* y, float* r)   // 3x3, r = x * y
    {
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 3; ++j) r[i * 3 + j] = x[i * 3] * y[j] + x[i * 3 + 1] * y[3 + j] + x[i * 3 + 2] * y[6 + j];
    }
    void Transpose(const float* x, float* r) { for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) r[i * 3 + j] = x[j * 3 + i]; }
    void VecMul(const float* v, const float* m, float* r) { for (int j = 0; j < 3; ++j) r[j] = v[0] * m[j] + v[1] * m[3 + j] + v[2] * m[6 + j]; }

    // quaternion (x, y, z, w) to axis rows, the same matrix as APE's com_math
    void QuatAxis(const float* q, float* m)
    {
        const float n = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
        const float s = n > 1e-12f ? 2.0f / n : 0.0f;
        const float xx = q[0] * q[0] * s, yy = q[1] * q[1] * s, zz = q[2] * q[2] * s;
        const float xy = q[0] * q[1] * s, xz = q[0] * q[2] * s, yz = q[1] * q[2] * s;
        const float wx = q[3] * q[0] * s, wy = q[3] * q[1] * s, wz = q[3] * q[2] * s;
        m[0] = 1 - (yy + zz); m[1] = xy + wz;       m[2] = xz - wy;
        m[3] = xy - wz;       m[4] = 1 - (xx + zz); m[5] = yz + wx;
        m[6] = xz + wy;       m[7] = yz - wx;       m[8] = 1 - (xx + yy);
    }

    // axis rows back to a quaternion (x, y, z, w), the inverse of QuatAxis
    void AxisQuat(const float* m, float* q)
    {
        const float tr = m[0] + m[4] + m[8];
        if (tr > 0) { const float s = std::sqrt(tr + 1.0f) * 2; q[3] = 0.25f * s; q[0] = (m[5] - m[7]) / s; q[1] = (m[6] - m[2]) / s; q[2] = (m[1] - m[3]) / s; }
        else if (m[0] > m[4] && m[0] > m[8]) { const float s = std::sqrt(1.0f + m[0] - m[4] - m[8]) * 2; q[3] = (m[5] - m[7]) / s; q[0] = 0.25f * s; q[1] = (m[3] + m[1]) / s; q[2] = (m[6] + m[2]) / s; }
        else if (m[4] > m[8]) { const float s = std::sqrt(1.0f + m[4] - m[0] - m[8]) * 2; q[3] = (m[6] - m[2]) / s; q[0] = (m[3] + m[1]) / s; q[1] = 0.25f * s; q[2] = (m[7] + m[5]) / s; }
        else { const float s = std::sqrt(1.0f + m[8] - m[0] - m[4]) * 2; q[3] = (m[1] - m[3]) / s; q[0] = (m[6] + m[2]) / s; q[1] = (m[7] + m[5]) / s; q[2] = 0.25f * s; }
    }

    bool StrAt(const uint8_t* s, const char*& p, size_t& n)
    {
        n = *reinterpret_cast<const size_t*>(s + 16);
        p = *reinterpret_cast<const size_t*>(s + 24) >= 16 ? *reinterpret_cast<const char* const*>(s) : reinterpret_cast<const char*>(s);
        return n < 512;
    }
    bool StrIs(const uint8_t* s, const char* want, size_t wn)
    {
        const char* p; size_t n;
        return StrAt(s, p, n) && n == wn && !memcmp(p, want, n);
    }

    uint8_t* ModelOf(uint8_t* entry)
    {
        __try
        {
            const uint8_t* inst = Inst(entry);
            const uint8_t* wrap = inst ? *reinterpret_cast<uint8_t* const*>(inst) : nullptr;
            return wrap ? *reinterpret_cast<uint8_t* const*>(wrap + 104) : nullptr;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
    }

    // the model's bind pose is filled once its conversion finished, a model of one bone has no child bones
    bool ModelReady(uint8_t* entry)
    {
        uint8_t* model = ModelOf(entry);
        __try
        {
            uint8_t* const* pv = model ? reinterpret_cast<uint8_t* const*>(model + kModelBind) : nullptr;
            uint8_t* const* nv = model ? reinterpret_cast<uint8_t* const*>(model + kModelNames) : nullptr;
            return pv && pv[1] > pv[0] && nv[1] > nv[0];
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    // index into the bind pose (roots first), -1 when the model has no such bone
    int BoneIndex(uint8_t* model, const std::string& name, bool* isRoot)
    {
        __try
        {
            uint8_t* const* nv = reinterpret_cast<uint8_t* const*>(model + kModelNames);
            uint8_t* const* bv = reinterpret_cast<uint8_t* const*>(model + kModelBones);
            uint8_t* const* pv = reinterpret_cast<uint8_t* const*>(model + kModelBind);
            const size_t nn = nv[1] > nv[0] ? size_t(nv[1] - nv[0]) / 32 : 0;
            const size_t nb = bv[1] > bv[0] ? size_t(bv[1] - bv[0]) / kBoneSize : 0;
            const size_t np = pv[1] > pv[0] ? size_t(pv[1] - pv[0]) / kPoseSize : 0;
            const size_t nr = np > nb ? np - nb : 0;
            for (size_t i = 0; i < nn && i < np && i < 1024; ++i)
                if (StrIs(nv[0] + i * 32, name.data(), name.size())) { if (isRoot) *isRoot = i < nr; return int(i); }
            for (size_t i = 0; i < nb && i < 1024; ++i)
                if (StrIs(bv[0] + i * kBoneSize, name.data(), name.size())) { if (isRoot) *isRoot = false; return int(nr + i); }
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {}
        return -1;
    }
    int RootCount(uint8_t* model)
    {
        __try
        {
            uint8_t* const* bv = reinterpret_cast<uint8_t* const*>(model + kModelBones);
            uint8_t* const* pv = reinterpret_cast<uint8_t* const*>(model + kModelBind);
            return int(size_t(pv[1] - pv[0]) / kPoseSize) - int(size_t(bv[1] - bv[0]) / kBoneSize);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
    }
    bool RootNameRaw(uint8_t* model, const char*& p, size_t& n)
    {
        __try
        {
            uint8_t* const* nv = reinterpret_cast<uint8_t* const*>(model + kModelNames);
            return nv[1] > nv[0] && StrAt(nv[0], p, n);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }
    std::string RootName(uint8_t* model)
    {
        const char* p = nullptr; size_t n = 0;
        return model && RootNameRaw(model, p, n) ? std::string(p, n) : std::string();
    }

    bool HasTag(uint8_t* entry, const std::string& tag)
    {
        uint8_t* model = ModelOf(entry);
        return tag == "tag_origin" || (model && BoneIndex(model, tag, nullptr) >= 0);
    }

    bool BindXform(uint8_t* model, int index, Xform& x)
    {
        __try
        {
            uint8_t* const* pv = reinterpret_cast<uint8_t* const*>(model + kModelBind);
            if (index < 0 || size_t(pv[1] - pv[0]) / kPoseSize <= size_t(index)) return false;
            const float* e = reinterpret_cast<const float*>(pv[0] + size_t(index) * kPoseSize);
            QuatAxis(e, x.a);
            x.o[0] = e[4]; x.o[1] = e[5]; x.o[2] = e[6];
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    int PartIndexRaw(void* anim, const char* name, size_t n)
    {
        uint8_t* const* pv = reinterpret_cast<uint8_t* const*>(static_cast<uint8_t*>(anim) + kAnimParts);
        const size_t np = pv[1] > pv[0] ? size_t(pv[1] - pv[0]) / kPartSize : 0;
        for (size_t k = 0; k < np && k < 1024; ++k)
            if (StrIs(pv[0] + k * kPartSize, name, n)) return int(k);
        return -1;
    }
    int PartIndex(void* anim, const std::string& name)
    {
        __try
        {
            uint8_t* const* pv = reinterpret_cast<uint8_t* const*>(static_cast<uint8_t*>(anim) + kAnimParts);
            const size_t np = pv[1] > pv[0] ? size_t(pv[1] - pv[0]) / kPartSize : 0;
            for (size_t k = 0; k < np && k < 1024; ++k)
                if (StrIs(pv[0] + k * kPartSize, name.data(), name.size())) return int(k);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {}
        return -1;
    }

    // the part's local transform at play position t (0..1), interpolated like ModelInst.cpp
    bool PartLocal(void* anim, int part, float t, Xform& x)
    {
        __try
        {
            const uint8_t* a = static_cast<const uint8_t*>(anim);
            const int frames = *reinterpret_cast<const int*>(a + kAnimFrames);
            const uint8_t* p = *reinterpret_cast<uint8_t* const*>(a + kAnimParts) + size_t(part) * kPartSize;
            const float* qv = *reinterpret_cast<float* const*>(p + kPartQuats);
            const float* qe = *reinterpret_cast<float* const*>(p + kPartQuats + 8);
            const float* tv = *reinterpret_cast<float* const*>(p + kPartTrans);
            const float* te = *reinterpret_cast<float* const*>(p + kPartTrans + 8);
            const size_t nq = size_t(qe - qv) / 4, nt = size_t(te - tv) / 3;
            if (frames <= 0 || !nq || !nt) return false;
            const float f = float(frames - 1) * (t < 0 ? 0 : t > 1 ? 1 : t);
            size_t i0 = size_t(f), i1 = i0 + 1 < size_t(frames) ? i0 + 1 : i0;
            const float u = f - float(i0);
            if (i0 >= nq || i0 >= nt) i0 = (nq < nt ? nq : nt) - 1;
            if (i1 >= nq || i1 >= nt) i1 = i0;
            const float* q0 = qv + i0 * 4; const float* q1 = qv + i1 * 4;
            const float sign = q0[0] * q1[0] + q0[1] * q1[1] + q0[2] * q1[2] + q0[3] * q1[3] < 0 ? -1.0f : 1.0f;
            float q[4];
            for (int k = 0; k < 4; ++k) q[k] = q0[k] * (1 - u) + q1[k] * sign * u;
            QuatAxis(q, x.a);
            for (int k = 0; k < 3; ++k) x.o[k] = tv[i0 * 3 + k] * (1 - u) + tv[i1 * 3 + k] * u;
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    bool SharesBones(uint8_t* modelInst, void* anim)
    {
        __try
        {
            const uint8_t* model = *reinterpret_cast<uint8_t* const*>(*reinterpret_cast<uint8_t* const*>(modelInst) + 104);
            uint8_t* const* bv = reinterpret_cast<uint8_t* const*>(model + kModelBones);
            uint8_t* const* pv = reinterpret_cast<uint8_t* const*>(static_cast<uint8_t*>(anim) + kAnimParts);
            const size_t nb = bv[1] > bv[0] ? size_t(bv[1] - bv[0]) / kBoneSize : 0;
            const size_t np = pv[1] > pv[0] ? size_t(pv[1] - pv[0]) / kPartSize : 0;
            for (size_t i = 0; i < nb && i < 1024; ++i)
            {
                const char* b; size_t bn;
                if (!StrAt(bv[0] + i * kBoneSize, b, bn)) continue;
                for (size_t k = 0; k < np && k < 1024; ++k)
                    if (StrIs(pv[0] + k * kPartSize, b, bn)) return true;
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {}
        return false;
    }

    bool CallSetAnim(void* holder, const MsvcStr* name)
    {
        __try { g_setAnim(holder, name, 0); return true; }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    void CallSetTime(void* holder, float time)
    {
        __try { g_setTime(holder, time, false, false); }
        __except (EXCEPTION_EXECUTE_HANDLER) { g_setTime = nullptr; }
    }

    // the entry's anim name, without which its play position stays at 0 (the joints of an attached gun never move)
    bool SetEntryAnimName(uint8_t* entry, const char* name, size_t n)
    {
        if (!g_assign) return false;
        __try
        {
            const int idx = *reinterpret_cast<int*>(entry + kEntryAnimIndex);
            if (idx < 0 || idx > 5) return false;
            g_assign(entry + kEntryAnimNames + size_t(idx) * 32, name, n);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    void Tell(const Att& a, const std::string& text)
    {
        const std::string key = a.model + "|" + a.ptag + "|" + a.ctag + "|" + text;
        if (g_told.count(key)) return;
        g_told[key] = true;
        rp::Log("xanimpreview: %s", text.c_str());
        if (rp::Ape()) rp::Ape()->Print(rp::self, ("Preview: " + text).c_str());
    }

    // a bone of an entry as the entry's anim poses it: anim locals up the bone chain (bind pose where the anim has no
    // track) on the entry's placement. APE's own tag transform is wrong for a model that is itself attached.
    bool RootMotionRaw(const uint8_t* inst, Xform& x)
    {
        const float* r = reinterpret_cast<const float*>(inst + kInstRoot);
        const float n = r[0] * r[0] + r[1] * r[1] + r[2] * r[2] + r[3] * r[3];
        if (!*reinterpret_cast<void* const*>(inst + kInstAnim) || !(n > 0.5f && n < 2.0f)) return false;   // not posed yet
        QuatAxis(r, x.a);
        memcpy(x.o, r + 4, 12);
        return true;
    }
    Xform Then(const Xform& l, const Xform& p)   // l in the space of p
    {
        Xform w{};
        Mul(l.a, p.a, w.a);
        VecMul(l.o, p.a, w.o);
        for (int k = 0; k < 3; ++k) w.o[k] += p.o[k];
        return w;
    }
    bool IsSideAnim(void* anim) { return SideOn() && anim && AnimName(anim) == g_side.name; }
    bool AnimTagWorldRaw(uint8_t* entry, const char* tag, size_t tagLen, Xform& out)
    {
        __try
        {
            uint8_t* model = ModelOf(entry);
            uint8_t* inst = Inst(entry);
            if (!model || !inst) return false;
            uint8_t* const* bv = reinterpret_cast<uint8_t* const*>(model + kModelBones);
            uint8_t* const* pv = reinterpret_cast<uint8_t* const*>(model + kModelBind);
            const size_t nb = bv[1] > bv[0] ? size_t(bv[1] - bv[0]) / kBoneSize : 0;
            const size_t np = pv[1] > pv[0] ? size_t(pv[1] - pv[0]) / kPoseSize : 0;
            const size_t nr = np > nb ? np - nb : 0;
            int bi = -1;
            for (size_t i = 0; i < nb && i < 1024 && bi < 0; ++i) if (StrIs(bv[0] + i * kBoneSize, tag, tagLen)) bi = int(i);
            if (bi < 0) return false;
            void* anim = *reinterpret_cast<void**>(inst + kInstAnim);
            const bool full = anim && FullOffsets(anim);   // else the keys are minus the bind offset, as APE's local pose adds it back
            const bool sideGun = IsSideAnim(anim);
            const float t = sideGun ? g_side.time : *reinterpret_cast<const float*>(inst + kInstT);
            void* other = anim && !sideGun && SideOn() ? g_side.anim : nullptr;   // fills the bones the playing anim leaves out
            const bool otherFull = other && FullOffsets(other);
            Xform acc{}; acc.a[0] = acc.a[4] = acc.a[8] = 1;
            for (int guard = 0; bi >= 0 && size_t(bi) < nb && guard < 64; ++guard)
            {
                const uint8_t* bone = bv[0] + size_t(bi) * kBoneSize;
                const char* bn; size_t bl;
                if (!StrAt(bone, bn, bl)) return false;
                const int parent = *reinterpret_cast<const int*>(bone + kBoneParent);
                Xform l{};
                const int part = anim ? PartIndexRaw(anim, bn, bl) : -1;
                const int otherPart = part < 0 && other ? PartIndexRaw(other, bn, bl) : -1;
                if (part >= 0 ? PartLocal(anim, part, t, l) : otherPart >= 0 && PartLocal(other, otherPart, g_side.time, l))
                {
                    if (!(part >= 0 ? full : otherFull)) { const float* off = reinterpret_cast<const float*>(bone + kBoneOffset); for (int k = 0; k < 3; ++k) l.o[k] += off[k]; }
                }
                else
                {
                    Xform b{}, pb{};
                    if (!BindXform(model, int(nr) + bi, b) || !BindXform(model, parent >= 0 ? int(nr) + parent : 0, pb)) return false;
                    float pt[9]; Transpose(pb.a, pt);
                    Mul(b.a, pt, l.a);
                    const float d[3] = {b.o[0] - pb.o[0], b.o[1] - pb.o[1], b.o[2] - pb.o[2]};
                    VecMul(d, pt, l.o);
                }
                Xform n{};
                Mul(acc.a, l.a, n.a);
                VecMul(acc.o, l.a, n.o);
                for (int k = 0; k < 3; ++k) n.o[k] += l.o[k];
                acc = n;
                bi = parent;
            }
            Xform root{};
            if (RootMotionRaw(inst, root)) acc = Then(acc, root);
            Xform p{};
            memcpy(p.o, inst + kInstOrigin, 12); memcpy(p.a, inst + kInstAxis, 36);
            Mul(acc.a, p.a, out.a);
            VecMul(acc.o, p.a, out.o);
            for (int k = 0; k < 3; ++k) out.o[k] += p.o[k];
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    Att* Find(uint8_t* entry);

    // A weapon's attachment as the game places it: its root bone at the slot's offset from the gun tag, moved by the
    // anim part of that bone's name when no earlier model (arms, gun, slot) has such a bone.
    void ResolveSlot(Att& a)
    {
        uint8_t* gun = ModelOf(a.parent);
        uint8_t* model = ModelOf(a.entry);
        std::string tag = a.ptag;
        if (tag.empty() || tag == "tag_origin")
        {
            tag = "tag_origin";
            for (const std::string& t : a.gunTags) if (BoneIndex(gun, t, nullptr) >= 0) { tag = t; break; }
        }
        bool root = false;
        const int gi = tag == "tag_origin" ? -1 : BoneIndex(gun, tag, &root);
        if (gi < 0 && tag != "tag_origin")
        {
            a.note = "the gun has no tag '" + tag + "' for the attachment " + a.model + ", it is shown at the gun's origin";
            tag = "tag_origin";
        }
        a.onParentRoot = gi >= 0 && root && BindXform(gun, gi, a.parentRoot);
        a.onParentBone = gi >= 0 && !root;
        a.usePtag = a.onParentBone ? tag : "tag_origin";
        a.useCtag = RootName(model);
        a.haveChild = BindXform(model, 0, a.child);
        a.ownRoot = !a.useCtag.empty();
        for (Att* up = &a; up && a.ownRoot; up = Find(up->parent)) if (BoneIndex(ModelOf(up->parent), a.useCtag, nullptr) >= 0) a.ownRoot = false;
        for (const Att& b : g_atts)
        {
            if (&b == &a) break;
            if (a.slot == 2 && b.slot == 1) continue;   // never drawn together
            if (b.slot && b.parent == a.parent && b.entry[kEntryInUse] && ModelOf(b.entry) && BoneIndex(ModelOf(b.entry), a.useCtag, nullptr) >= 0) a.ownRoot = false;
        }
        strncpy_s(reinterpret_cast<char*>(a.entry + kEntryParentTag), 256, "tag_origin", _TRUNCATE);
        a.resolved = true;
        if (!a.note.empty()) Tell(a, a.note);
    }

    // shares the playing anim with an attached model that has bones of its own in it
    void ShareAnim(Att& a, void* anim)
    {
        if (*reinterpret_cast<void**>(Inst(a.entry) + kInstAnim) || !SharesBones(Inst(a.entry), anim)) return;
        const std::string name = AnimName(anim);
        const MsvcStr s = Str(name.c_str());
        a.animated = !name.empty() && CallSetAnim(Holder(a.entry), &s);
        if (a.animated) SetEntryAnimName(a.entry, name.c_str(), name.size());
    }

    void Resolve(Att& a)
    {
        a.lastTry = GetTickCount64();
        if (!ModelReady(a.entry) || !ModelReady(a.parent)) return;
        if (a.slot)
        {
            ResolveSlot(a);
            void* anim = *reinterpret_cast<void**>(Inst(a.parent) + kInstAnim);
            if (g_attachAnim && !g_attachStill && anim) ShareAnim(a, anim);
            return;
        }
        std::string ptag = a.ptag, ctag = a.ctag;
        const bool pOk = ptag.empty() || HasTag(a.parent, ptag);
        const bool cOk = ctag.empty() || HasTag(a.entry, ctag);
        a.note.clear();
        if (!(pOk && cOk) && !ptag.empty() && !ctag.empty() && HasTag(a.parent, ctag) && HasTag(a.entry, ptag))
        {
            std::swap(ptag, ctag);
            a.swapped = true;
            a.note = "Align Parent Tag '" + a.ptag + "' is a tag of " + a.model + " and Align Child Tag '" + a.ctag
                   + "' one of the preview Model, so the preview uses them the other way round (Parent Tag: preview Model, Child Tag: Attach Model)";
        }
        else
        {
            if (!pOk)
            {
                a.note = "Align Parent Tag '" + a.ptag + "' is not a tag of the preview Model, " + a.model + " is shown at its origin";
                ptag = "tag_origin";
            }
            if (!cOk)
            {
                // a gun whose root bone has another name (j_gun in older ports) is held by that root, as in game
                const std::string root = RootName(ModelOf(a.entry));
                if (!root.empty() && root != "tag_origin")
                {
                    a.note += std::string(a.note.empty() ? "" : "; ") + "Align Child Tag '" + a.ctag + "' is not a tag of " + a.model + ", its root bone '" + root + "' is used";
                    a.animPart = ctag;
                    ctag = root;
                }
                else
                {
                    a.note += std::string(a.note.empty() ? "" : "; ") + "Align Child Tag '" + a.ctag + "' is not a tag of " + a.model + ", its origin is used";
                    ctag.clear();
                }
            }
        }
        // APE's tag lookup only knows non-root bones: a root of the preview Model is placed like its origin
        bool parentRoot = false;
        if (!ptag.empty() && ptag != "tag_origin" && BoneIndex(ModelOf(a.parent), ptag, &parentRoot) >= 0 && parentRoot) ptag = "tag_origin";
        a.usePtag = ptag;
        a.useCtag = ctag;
        bool childRoot = false;
        const int ci = ctag.empty() || ctag == "tag_origin" ? -1 : BoneIndex(ModelOf(a.entry), ctag, &childRoot);
        a.haveChild = ci >= 0 && BindXform(ModelOf(a.entry), ci, a.child);
        a.childIsRoot = a.haveChild && childRoot;
        a.onParentBone = Find(a.parent) != nullptr && !ptag.empty() && ptag != "tag_origin";
        strncpy_s(reinterpret_cast<char*>(a.entry + kEntryParentTag), 256, ptag.c_str(), _TRUNCATE);
        a.resolved = true;
        if (!a.note.empty()) Tell(a, a.note);

        void* anim = *reinterpret_cast<void**>(Inst(a.parent) + kInstAnim);
        if (!g_attachAnim || g_attachStill || !anim) return;
        // the attached model's root follows the anim's bone of that name (a gun's tag_weapon in a viewmodel anim)
        // the anim's part of the child tag's name moves the attached model (the requested tag when the root stood in for it)
        auto drives = [&](void* by) { return by && FullOffsets(by) && PartIndex(by, a.animPart) >= 0; };
        if (a.animPart.empty() || (PartIndex(anim, a.animPart) < 0 && !drives(g_side.anim))) a.animPart = ctag;
        a.animDriven = a.childIsRoot && !ptag.empty() && (drives(anim) || drives(g_side.anim));
        ShareAnim(a, anim);
    }

    Att* Find(uint8_t* entry)
    {
        for (Att& a : g_atts) if (a.entry == entry) return &a;
        return nullptr;
    }

    Xform Compose(const Xform& l, const Xform& p)   // l in the space of p
    {
        Xform r{};
        Mul(l.a, p.a, r.a);
        VecMul(l.o, p.a, r.o);
        for (int k = 0; k < 3; ++k) r.o[k] += p.o[k];
        return r;
    }

    void PlaceSlot(Att& a)
    {
        Xform t{};
        memcpy(t.o, Inst(a.parent) + kInstOrigin, 12); memcpy(t.a, Inst(a.parent) + kInstAxis, 36);
        if (a.onParentRoot) t = Compose(a.parentRoot, t);
        else if (a.onParentBone && !AnimTagWorldRaw(a.parent, a.usePtag.data(), a.usePtag.size(), t)) return;
        Xform l = a.offset;
        if (a.ownRoot && g_attachAnim && !g_attachStill)
        {
            uint8_t* top = a.parent;
            for (Att* up = Find(top); up; up = Find(top)) top = up->parent;
            void* anim = Inst(top) ? *reinterpret_cast<void**>(Inst(top) + kInstAnim) : nullptr;
            float at = Inst(top) ? *reinterpret_cast<const float*>(Inst(top) + kInstT) : 0.0f;
            if (SideOn() && a.parent == g_side.gun) { anim = g_side.anim; at = g_side.time; }
            if (anim != a.partAnim)
            {
                a.partAnim = anim;
                a.partIndex = anim ? PartIndex(anim, a.useCtag) : -1;
                memset(a.rest, 0, sizeof a.rest);
                Xform x{};
                if (a.partIndex >= 0 && FullOffsets(anim))
                {
                    const auto it = g_rest.find(a.idle);
                    void* idle = it != g_rest.end() && it->second.anim && FullOffsets(it->second.anim) ? it->second.anim : nullptr;
                    const int ip = idle ? PartIndex(idle, a.useCtag) : -1;
                    if ((ip >= 0 && PartLocal(idle, ip, 0, x)) || PartLocal(anim, a.partIndex, 0, x)) memcpy(a.rest, x.o, 12);
                }
            }
            Xform m{};
            if (a.partIndex >= 0 && PartLocal(anim, a.partIndex, at, m))
            {
                Mul(m.a, a.offset.a, l.a);
                for (int k = 0; k < 3; ++k) l.o[k] += m.o[k] - a.rest[k];
            }
        }
        const Xform w = Compose(l, t);
        Xform p = w;
        if (a.haveChild)
        {
            float ct[9]; Transpose(a.child.a, ct);
            Mul(ct, w.a, p.a);
            float off[3]; VecMul(a.child.o, p.a, off);
            for (int k = 0; k < 3; ++k) p.o[k] = w.o[k] - off[k];
        }
        g_setPlacement(Holder(a.entry), &p, 1.0f);
    }

    // A hidden bone is moved out of sight and its visible children back by the same amount: the game skips only the
    // surfaces of the bone itself.
    const float kFarAway = -20000.0f;
    void FindHidden(Hidden& h, uint8_t* begin, size_t n)
    {
        h.bones = begin;
        h.index.clear();
        for (size_t i = 0; i < n; ++i)
            for (const std::string& tag : h.tags) if (StrIs(begin + i * kBoneSize, tag.data(), tag.size())) h.index.push_back(int(i));
    }
    // APE draws a model without an anim in its bind pose and never asks for its local pose
    void PoseHidden(uint8_t* entry, void* parentAnim)
    {
        for (Hidden& h : g_hiddenTags)
        {
            if (h.entry != entry || h.posed || !parentAnim || !ModelReady(entry)) continue;
            h.posed = true;
            uint8_t* const* bv = reinterpret_cast<uint8_t* const*>(ModelOf(entry) + kModelBones);
            FindHidden(h, bv[0], size_t(bv[1] - bv[0]) / kBoneSize);
            if (h.index.empty() || *reinterpret_cast<void**>(Inst(entry) + kInstAnim) || SharesBones(Inst(entry), parentAnim)) continue;
            const std::string name = AnimName(parentAnim);
            const MsvcStr s = Str(name.c_str());
            h.still = !name.empty() && CallSetAnim(Holder(entry), &s);
            if (Att* a = Find(entry)) a->animated = a->animated || h.still;
        }
    }
    void FindParked(Hidden& h, const uint8_t* begin, size_t n, const int* map, void* anim)
    {
        const bool full = FullOffsets(anim);
        std::vector<int> away;
        size_t moved = 0;
        for (size_t i = 0; i < n; ++i)
        {
            Xform x{};
            if (map[i] < 0 || !PartLocal(anim, map[i], 0, x)) continue;
            ++moved;
            const float* bind = reinterpret_cast<const float*>(begin + i * kBoneSize + kBoneOffset);
            float d2 = 0;
            for (int k = 0; k < 3; ++k) { const float d = full ? x.o[k] - bind[k] : x.o[k]; d2 += d * d; }
            if (d2 > kParkedAway * kParkedAway) away.push_back(int(i));
        }
        h.parked.clear();
        if (away.size() * 2 > moved) return;   // the anim puts the gun together
        for (int i : away)
        {
            const char* p = nullptr; size_t len = 0;
            if (StrAt(begin + size_t(i) * kBoneSize, p, len)) h.parked.emplace_back(p, len);
            if (std::find(h.index.begin(), h.index.end(), i) == h.index.end()) h.index.push_back(i);
        }
    }
    // every LOD 0 vertex of an entry's model at rest, in world space
    template <class F> void EachVertex(uint8_t* entry, F&& point)
    {
        const uint8_t* inst = entry[kEntryInUse - 1] ? Inst(entry) : nullptr;
        const uint8_t* model = inst ? ModelOf(entry) : nullptr;
        if (!model) return;
        Xform w{};
        memcpy(w.o, inst + kInstOrigin, 12); memcpy(w.a, inst + kInstAxis, 36);
        uint8_t* const* sv = reinterpret_cast<uint8_t* const*>(model + kModelSurfaces);
        for (const uint8_t* s = sv[0]; s && s + kSurfaceSize <= sv[1]; s += kSurfaceSize)
        {
            uint8_t* const* vv = reinterpret_cast<uint8_t* const*>(s + kSurfaceVerts);
            for (const uint8_t* v = vv[0]; v && v + kVertSize <= vv[1]; v += kVertSize)
            {
                float at[3];
                VecMul(reinterpret_cast<const float*>(v), w.a, at);
                for (int k = 0; k < 3; ++k) at[k] += w.o[k];
                point(at);
            }
        }
    }
    struct Box
    {
        float lo[3] = {1e9f, 1e9f, 1e9f}, hi[3] = {-1e9f, -1e9f, -1e9f};
        void Add(const float* p) { for (int k = 0; k < 3; ++k) { lo[k] = (std::min)(lo[k], p[k]); hi[k] = (std::max)(hi[k], p[k]); } }
        bool Empty() const { return lo[0] > hi[0]; }
        bool Near(const Box& b, float gap) const
        {
            for (int k = 0; k < 3; ++k) if (lo[k] > b.hi[k] + gap || b.lo[k] > hi[k] + gap) return false;
            return true;
        }
    };
    // the boxes of a model's connected pieces at rest, in world space
    void Pieces(uint8_t* entry, std::vector<Box>& out)
    {
        std::vector<float> at;
        EachVertex(entry, [&](const float* p) { at.insert(at.end(), p, p + 3); });
        std::vector<int> up(at.size() / 3);
        for (size_t i = 0; i < up.size(); ++i) up[i] = int(i);
        auto top = [&](int i) { while (up[i] != i) i = up[i] = up[up[i]]; return i; };
        uint8_t* const* sv = reinterpret_cast<uint8_t* const*>(ModelOf(entry) + kModelSurfaces);
        size_t base = 0;
        for (const uint8_t* s = sv[0]; s && s + kSurfaceSize <= sv[1]; s += kSurfaceSize)
        {
            uint8_t* const* vv = reinterpret_cast<uint8_t* const*>(s + kSurfaceVerts);
            const uint16_t* const* iv = reinterpret_cast<const uint16_t* const*>(s + kSurfaceIndices);
            const size_t verts = size_t(vv[1] - vv[0]) / kVertSize, count = size_t(iv[1] - iv[0]);
            for (size_t t = 0; t + 2 < count; t += 3)
            {
                const uint16_t* tri = iv[0] + t;
                if (tri[0] >= verts || tri[1] >= verts || tri[2] >= verts) continue;
                const int a = top(int(base + tri[0]));
                up[top(int(base + tri[1]))] = a;
                up[top(int(base + tri[2]))] = a;
            }
            base += verts;
        }
        std::unordered_map<int, size_t> index;
        for (size_t i = 0; i < up.size(); ++i)
        {
            const auto it = index.emplace(top(int(i)), out.size()).first;
            if (it->second == out.size()) out.emplace_back();
            out[it->second].Add(&at[i * 3]);
        }
    }
    bool PiecesSafe(uint8_t* entry, std::vector<Box>& out)
    {
        __try { Pieces(entry, out); return true; }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }
    // splits the pieces into what holds together with the longest one, and the rest
    void SplitLoose(std::vector<Box> pieces, Box& body, std::vector<Box>& loose)
    {
        auto length = [](const Box& b) { float d = 0; for (int k = 0; k < 3; ++k) d += (b.hi[k] - b.lo[k]) * (b.hi[k] - b.lo[k]); return d; };
        if (pieces.empty()) return;
        std::vector<Box> open{*std::max_element(pieces.begin(), pieces.end(), [&](const Box& a, const Box& b) { return length(a) < length(b); })};
        while (!open.empty())
        {
            const Box b = open.back(); open.pop_back();
            body.Add(b.lo); body.Add(b.hi);
            for (size_t i = 0; i < pieces.size();)
            {
                if (!pieces[i].Near(b, kParkedGap)) { ++i; continue; }
                open.push_back(pieces[i]);
                pieces[i] = pieces.back(); pieces.pop_back();
            }
        }
        loose = std::move(pieces);
    }
    // the bones that sit in a loose piece are hidden with it
    void ParkLoose(uint8_t* gun, const Box& body, const std::vector<Box>& loose)
    {
        for (Hidden& h : g_hiddenTags)
        {
            if (h.entry != gun) continue;
            uint8_t* const* bv = reinterpret_cast<uint8_t* const*>(ModelOf(gun) + kModelBones);
            const size_t n = size_t(bv[1] - bv[0]) / kBoneSize;
            for (size_t i = 0; i < n; ++i)
            {
                const char* p = nullptr; size_t len = 0;
                float at[12];
                if (!StrAt(bv[0] + i * kBoneSize, p, len)) continue;
                const std::string name(p, len);
                if (!TagWorld(gun, name.c_str(), at)) continue;
                Box b; b.Add(at);
                if (b.Near(body, 0) || std::none_of(loose.begin(), loose.end(), [&](const Box& l) { return b.Near(l, kParkedGap); })) continue;
                if (std::find(h.index.begin(), h.index.end(), int(i)) != h.index.end()) continue;
                h.index.push_back(int(i));
                h.parked.push_back(name);
            }
        }
    }
    void HideLoose(uint8_t* gun, Box& body)
    {
        std::vector<Box> pieces, loose;
        if (!PiecesSafe(gun, pieces)) return;
        SplitLoose(std::move(pieces), body, loose);
        if (body.Empty()) return;
        memcpy(g_gunBox, body.lo, 12); memcpy(g_gunBox + 3, body.hi, 12);
        g_haveGunBox = true;
        if (!loose.empty()) ParkLoose(gun, body, loose);
    }
    void NoteParked(uint8_t* e, const bool* joined, const Box* box)
    {
        for (int i = 1; i < 32; ++i)
        {
            uint8_t* entry = e + size_t(i) * kEntryStride;
            if (joined[i] || box[i].Empty()) continue;
            entry[kEntryInUse - 1] = 0;
            const Att* a = Find(entry);
            g_parkedModels += " model " + (a ? a->model : std::to_string(i));
        }
    }
    bool InBindPose(const uint8_t* begin)
    {
        uint8_t* model = g_bindEntry[kEntryInUse] && Inst(g_bindEntry) ? ModelOf(g_bindEntry) : nullptr;
        return model && *reinterpret_cast<uint8_t**>(model + kModelBones) == begin;
    }
    bool HideBones(uint8_t* begin, size_t n, const int* map, void* anim, float t)
    {
        for (Hidden& h : g_hiddenTags)
        {
            uint8_t* model = h.entry && h.entry[kEntryInUse] && Inst(h.entry) ? ModelOf(h.entry) : nullptr;
            if (!model || *reinterpret_cast<uint8_t**>(model + kModelBones) != begin) continue;
            if (h.bones != begin)
            {
                FindHidden(h, begin, n);
                if (h.entry == g_parkEntry && anim && map) FindParked(h, begin, n, map, anim);
            }
            if (h.index.empty()) return false;
            if (t_bones.empty()) t_bones.assign(begin, begin + n * kBoneSize);
            auto hidden = [&](int i) { return std::find(h.index.begin(), h.index.end(), i) != h.index.end(); };
            for (int i : h.index)
            {
                uint8_t* bone = t_bones.data() + size_t(i) * kBoneSize;
                float local[9];
                Xform x{};
                if (anim && map && map[i] >= 0 && PartLocal(anim, map[i], t, x)) memcpy(local, x.a, sizeof local);
                else QuatAxis(reinterpret_cast<const float*>(bone + 36), local);
                const int parent = *reinterpret_cast<const int*>(bone + kBoneParent);
                if (parent < 0 || !hidden(parent)) reinterpret_cast<float*>(bone + kBoneOffset)[2] += kFarAway;
                else continue;
                const float back[3] = {-kFarAway * local[2], -kFarAway * local[5], -kFarAway * local[8]};
                for (size_t c = 0; c < n; ++c)
                {
                    uint8_t* child = t_bones.data() + c * kBoneSize;
                    if (*reinterpret_cast<const int*>(child + kBoneParent) != i || hidden(int(c))) continue;
                    for (int k = 0; k < 3; ++k) reinterpret_cast<float*>(child + kBoneOffset)[k] += back[k];
                }
            }
            return true;
        }
        return false;
    }

    unsigned g_attachCalls = 0, g_attachRecorded = 0, g_freed = 0;
    char hk_Attach(uint8_t* entries, uint8_t* parent, void* model, void* ptag, void* ctag)
    {
        ++g_attachCalls;
        // APE's selection reset clears an entry's enabled byte and model but not its in-use byte, so 31 attaches use up every slot
        for (int i = 1; i < 32 && entries && g_on; ++i)
        {
            uint8_t* e = entries + i * kEntryStride;
            if (e[kEntryInUse] && !e[kEntryInUse - 1] && !*reinterpret_cast<void**>(e + kEntryHolder)) { e[kEntryInUse] = 0; ++g_freed; }
        }
        uint8_t* slot = nullptr;
        for (int i = 1; i < 32 && entries; ++i)
            if (!entries[i * kEntryStride + kEntryInUse]) { slot = entries + i * kEntryStride; break; }
        const char r = g_origAttach(entries, parent, model, ptag, ctag);
        if (!g_ready || !slot || !slot[kEntryInUse] || *reinterpret_cast<uint8_t**>(slot + kEntryParent) != parent) return r;
        ++g_attachRecorded;
        Att* a = Find(slot);
        if (!a) { g_atts.push_back(Att{}); a = &g_atts.back(); }
        *a = Att{};
        a->entry = slot; a->parent = parent;
        a->model = ReadStr(model); a->ptag = ReadStr(ptag); a->ctag = ReadStr(ctag);
        if (a->ptag.empty()) a->ptag = "tag_origin";   // APE's default, "clear" means no placement
        else if (a->ptag == "clear") a->ptag.clear();
        if (g_on) Resolve(*a);
        return r;
    }

    std::unordered_map<uint8_t*, Xform> g_free;   // entries placed by another feature (the weapon preview's shells)

    // an entry moved as a whole (the view arms under the recoil): APE's own placement of it, then the move
    struct MovedEntry { uint8_t* entry = nullptr; void* inst = nullptr; Xform move{}, rest{}, drawn{}; } g_moved;
    bool PlacementOf(uint8_t* inst, Xform& x)
    {
        __try { memcpy(x.o, inst + kInstOrigin, 12); memcpy(x.a, inst + kInstAxis, 36); return true; }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }
    void PlaceMoved()
    {
        uint8_t* inst = Inst(g_moved.entry);
        Xform now{};
        if (!inst || !PlacementOf(inst, now)) return;
        // APE leaves the placement alone between frames, so the last move can still be in it
        if (g_moved.inst != inst || memcmp(&now, &g_moved.drawn, sizeof now)) g_moved.rest = now;
        const Xform x = Then(g_moved.rest, g_moved.move);
        g_setPlacement(Holder(g_moved.entry), &x, 1.0f);
        g_moved.inst = inst;
        if (!PlacementOf(inst, g_moved.drawn)) g_moved.inst = nullptr;
    }

    bool hk_Place(uint8_t* entry, void* a2, char a3)
    {
        if (entry == g_moved.entry && entry)
        {
            const bool r = g_origPlace(entry, a2, a3);
            if (r) PlaceMoved();
            return r;
        }
        auto fr = g_free.empty() ? g_free.end() : g_free.find(entry);
        if (fr != g_free.end())
        {
            g_origPlace(entry, a2, a3);
            if (!entry[kEntryInUse - 1] || !Inst(entry)) return false;
            *reinterpret_cast<uint32_t*>(entry + kEntryFlags) &= ~4u;
            g_setPlacement(Holder(entry), &fr->second, 1.0f);
            return true;
        }
        Att* a = g_on ? Find(entry) : nullptr;
        if (!a || *reinterpret_cast<uint8_t**>(entry + kEntryParent) != a->parent || !entry[kEntryInUse]) return g_origPlace(entry, a2, a3);
        if (!a->resolved && GetTickCount64() - a->lastTry >= 50) Resolve(*a);
        if (a->resolved && !g_hiddenTags.empty() && Inst(a->parent)) PoseHidden(entry, *reinterpret_cast<void**>(Inst(a->parent) + kInstAnim));
        *reinterpret_cast<uint32_t*>(entry + kEntryFlags) &= ~4u;
        const bool r = g_origPlace(entry, a2, a3);
        *reinterpret_cast<uint32_t*>(entry + kEntryFlags) &= ~4u;
        if (!r || a->usePtag.empty() || !Inst(entry) || !Inst(a->parent)) return r;
        if (a->slot) { if (a->resolved) PlaceSlot(*a); return r; }
        Xform t = *reinterpret_cast<const Xform*>(entry + kEntryTagXform);
        if (a->onParentBone && !AnimTagWorldRaw(a->parent, a->usePtag.data(), a->usePtag.size(), t)) return r;
        if (!a->onParentBone && !a->haveChild && !a->animDriven) return r;
        if (a->animDriven)
        {
            void* anim = *reinterpret_cast<void**>(Inst(a->parent) + kInstAnim);
            float at = *reinterpret_cast<const float*>(Inst(a->parent) + kInstT);
            const std::string& part = a->animPart.empty() ? a->useCtag : a->animPart;
            // the other hand's gun follows that hand's anim
            if (SideOn() && a->entry == g_side.gun && FullOffsets(g_side.anim)) { anim = g_side.anim; at = g_side.time; }
            if (anim != a->partAnim) { a->partAnim = anim; a->partIndex = anim ? PartIndex(anim, part) : -1; }
            Xform l{};
            if (a->partIndex >= 0 && PartLocal(anim, a->partIndex, at, l))
            {
                Xform w{};
                Mul(l.a, t.a, w.a);
                VecMul(l.o, t.a, w.o);
                for (int i = 0; i < 3; ++i) w.o[i] += t.o[i];
                t = w;
            }
        }
        Xform p = t;
        if (a->haveChild)
        {
            float ct[9]; Transpose(a->child.a, ct);
            Mul(ct, t.a, p.a);
            float off[3]; VecMul(a->child.o, p.a, off);
            for (int i = 0; i < 3; ++i) p.o[i] = t.o[i] - off[i];
        }
        g_setPlacement(Holder(entry), &p, 1.0f);
        return r;
    }

    // ---- frame labels: APE draws "Frame: N" and the notes for every slot with an anim ----
    bool g_inFrame = false;
    void* g_widget = nullptr;                    // apePreviewWidget, from the frame function
    const uintptr_t kOpts = 0x14118D620;         // previewWindowOpts (pointer)
    const size_t kOptsTime = 0xB528, kOptsPaused = 0xB530, kSlot0 = 0xCA0;
    std::vector<std::pair<uint8_t*, void*>> g_hidden;

    void (*g_posedCallback)() = nullptr;

    int64_t hk_Render(void* a1, void* a2, void* a3)
    {
        const int64_t r = g_origRender(a1, a2, a3);
        if (g_posedCallback) g_posedCallback();
        if (!g_inFrame || !g_on) return r;
        for (Att& a : g_atts)
        {
            uint8_t* inst = a.animated && a.entry && a.entry[kEntryInUse] ? Inst(a.entry) : nullptr;
            void** anim = inst ? reinterpret_cast<void**>(inst + kInstAnim) : nullptr;
            if (!anim || !*anim) continue;
            g_hidden.emplace_back(inst, *anim);
            *anim = nullptr;
        }
        return r;
    }

    void* Ape(uintptr_t ida) { return rp::Ape() ? rp::Ape()->ApeAddress(rp::self, ida) : nullptr; }

    // an Attach Model without an Align Child Tag is attached too (its origin on the parent tag)
    uint8_t* g_jz = nullptr;
    bool WriteCode(uint8_t* at, const uint8_t* bytes, size_t n)
    {
        DWORD old = 0;
        if (!VirtualProtect(at, n, PAGE_EXECUTE_READWRITE, &old)) return false;
        memcpy(at, bytes, n);
        VirtualProtect(at, n, old, &old);
        FlushInstructionCache(GetCurrentProcess(), at, n);
        return true;
    }
    void PatchChildTagCheck(bool on)
    {
        static const uint8_t cmp[8] = {0x48, 0x83, 0xBD, 0x50, 0x01, 0x00, 0x00, 0x00};
        static const uint8_t jz[2] = {0x74, 0x37}, nop[2] = {0x66, 0x90};
        uint8_t* p = static_cast<uint8_t*>(Ape(kNeedChildTag));
        if (!p || memcmp(p, cmp, 8) != 0) return;
        if (on && !memcmp(p + 8, jz, 2) && WriteCode(p + 8, nop, 2)) g_jz = p + 8;
        else if (!on && g_jz == p + 8 && !memcmp(p + 8, nop, 2) && WriteCode(p + 8, jz, 2)) g_jz = nullptr;
    }
    bool StartsFunction(void* target)
    {
        DWORD64 base = 0;
        PRUNTIME_FUNCTION fn = target ? RtlLookupFunctionEntry(DWORD64(target), &base, nullptr) : nullptr;
        return fn && DWORD64(fn->BeginAddress) + base == DWORD64(target);
    }
}

void Install()
{
    g_mainThread = GetCurrentThreadId();
    g_on = rp::host->ConfigGetInt(rp::self, "xanimpreview", "enabled", 1) != 0;
    g_attachAnim = rp::host->ConfigGetInt(rp::self, "xanimpreview", "attach_anim", 1) != 0;
    void* convert = Ape(kConvert);
    void* pose = Ape(kLocalPose);
    void* attach = Ape(kAttach);
    void* place = Ape(kPlace);
    void* render = Ape(kRender);
    g_setPlacement = reinterpret_cast<SetPlacementFn>(Ape(kSetPlacement));
    g_setAnim = reinterpret_cast<SetAnimFn>(Ape(kSetAnim));
    g_setTime = reinterpret_cast<SetTimeFn>(Ape(kSetTime));
    if (!StartsFunction(reinterpret_cast<void*>(g_setTime))) g_setTime = nullptr;
    g_gdtAsset = reinterpret_cast<GdtAssetFn>(Ape(kGdtAsset));
    g_assign = reinterpret_cast<AssignFn>(Ape(kAssign));
    if (!StartsFunction(reinterpret_cast<void*>(g_assign))) g_assign = nullptr;
    const bool found = StartsFunction(convert) && StartsFunction(pose) && StartsFunction(attach) && StartsFunction(place) && StartsFunction(render)
                    && StartsFunction(reinterpret_cast<void*>(g_setPlacement))
                    && StartsFunction(reinterpret_cast<void*>(g_setAnim)) && StartsFunction(reinterpret_cast<void*>(g_gdtAsset));
    if (found)
        g_ready = rp::host->Detour(rp::self, convert, reinterpret_cast<void*>(&hk_Convert), reinterpret_cast<void**>(&g_origConvert))
               && rp::host->Detour(rp::self, pose, reinterpret_cast<void*>(&hk_LocalPose), reinterpret_cast<void**>(&g_origPose))
               && rp::host->Detour(rp::self, attach, reinterpret_cast<void*>(&hk_Attach), reinterpret_cast<void**>(&g_origAttach))
               && rp::host->Detour(rp::self, place, reinterpret_cast<void*>(&hk_Place), reinterpret_cast<void**>(&g_origPlace))
               && rp::host->Detour(rp::self, render, reinterpret_cast<void*>(&hk_Render), reinterpret_cast<void**>(&g_origRender));
    if (g_ready && g_on) PatchChildTagCheck(true);
    rp::Log("xanimpreview: %s%s", !found ? "APE binary not recognised, off" : g_ready ? "detours ok" : "detour FAILED",
            g_ready && !g_on ? " (disabled in ini)" : "");
}

void Shutdown()
{
    PatchChildTagCheck(false);
    ClearLayers();
    ClearAds();
    ClearSide();
    ClearSlots();
    g_free.clear();
}

void SetFree(void* entry, const float* xform12)
{
    uint8_t* e = static_cast<uint8_t*>(entry);
    if (!xform12) { g_free.erase(e); return; }
    Xform x; memcpy(&x, xform12, sizeof x);
    g_free[e] = x;
}
void ClearFree() { g_free.clear(); }

void SetMoved(void* entry, const float* xform12)
{
    uint8_t* e = static_cast<uint8_t*>(entry);
    if (g_moved.entry && (!xform12 || g_moved.entry != e))
    {
        uint8_t* inst = Inst(g_moved.entry);
        Xform now{};
        if (inst && inst == g_moved.inst && PlacementOf(inst, now) && !memcmp(&now, &g_moved.drawn, sizeof now)) g_setPlacement(Holder(g_moved.entry), &g_moved.rest, 1.0f);
        g_moved = MovedEntry{};
    }
    if (!xform12 || !e || !g_setPlacement) return;
    g_moved.entry = e;
    memcpy(&g_moved.move, xform12, sizeof g_moved.move);
}

bool Placed()
{
    if (!g_on) return true;
    for (const Att& a : g_atts) if (a.entry && a.entry[kEntryInUse] && !a.resolved) return false;
    return true;
}

static size_t BoneListRaw(uint8_t* model, void* anim, char* out, size_t cap)
{
    size_t at = 0;
    __try
    {
        uint8_t* const* nv = reinterpret_cast<uint8_t* const*>(model + kModelNames);
        uint8_t* const* bv = reinterpret_cast<uint8_t* const*>(model + kModelBones);
        uint8_t* const* pv = reinterpret_cast<uint8_t* const*>(model + kModelBind);
        const size_t nn = size_t(nv[1] - nv[0]) / 32, nb = size_t(bv[1] - bv[0]) / kBoneSize, np = size_t(pv[1] - pv[0]) / kPoseSize;
        at += size_t(snprintf(out, cap, "%zu bones, %zu roots: ", nn, np - nb));
        for (size_t i = 0; i < nn && i < 60 && at + 80 < cap; ++i)
        {
            const char* p; size_t n;
            if (!StrAt(nv[0] + i * 32, p, n) || n > 60) continue;
            bool moved = false;
            if (anim)
            {
                uint8_t* const* av = reinterpret_cast<uint8_t* const*>(static_cast<uint8_t*>(anim) + kAnimParts);
                const size_t na = size_t(av[1] - av[0]) / kPartSize;
                for (size_t k = 0; k < na && !moved; ++k) moved = StrIs(av[0] + k * kPartSize, p, n);
            }
            at += size_t(snprintf(out + at, cap - at, "%.*s%s%s ", int(n), p, i < np - nb ? "(root)" : "", moved ? "*" : ""));
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { at += size_t(snprintf(out + at, cap - at, "?")); }
    return at;
}

static size_t BoneParentsRaw(uint8_t* model, char* out, size_t cap)
{
    size_t at = 0;
    __try
    {
        uint8_t* const* bv = reinterpret_cast<uint8_t* const*>(model + kModelBones);
        const size_t nb = size_t(bv[1] - bv[0]) / kBoneSize;
        for (size_t i = 0; i < nb && i < 16 && at + 80 < cap; ++i)
        {
            const char* p; size_t n;
            if (!StrAt(bv[0] + i * kBoneSize, p, n) || n > 60) continue;
            const float* q = reinterpret_cast<const float*>(bv[0] + i * kBoneSize + 36);
            const float* o = reinterpret_cast<const float*>(bv[0] + i * kBoneSize + kBoneOffset);
            at += size_t(snprintf(out + at, cap - at, "%zu %.*s parent %d q %.3f %.3f %.3f %.3f o %.2f %.2f %.2f\n", i, int(n), p, *reinterpret_cast<const int*>(bv[0] + i * kBoneSize + kBoneParent),
                                  q[0], q[1], q[2], q[3], o[0], o[1], o[2]));
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { at += size_t(snprintf(out + at, cap - at, "?")); }
    return at;
}

static bool HierarchyRaw(uint8_t* model, std::vector<std::pair<const char*, size_t>>& names, std::vector<int>& parents)
{
    __try
    {
        uint8_t* const* bv = reinterpret_cast<uint8_t* const*>(model + kModelBones);
        const size_t nb = bv[1] > bv[0] ? size_t(bv[1] - bv[0]) / kBoneSize : 0;
        for (size_t i = 0; i < nb && i < 1024; ++i)
        {
            const char* p; size_t n;
            if (!StrAt(bv[0] + i * kBoneSize, p, n) || n > 128) return false;
            names.push_back({p, n});
            parents.push_back(*reinterpret_cast<const int*>(bv[0] + i * kBoneSize + kBoneParent));
        }
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool Hierarchy(void* entry, std::vector<std::pair<std::string, std::string>>& out)
{
    out.clear();
    uint8_t* model = entry ? ModelOf(static_cast<uint8_t*>(entry)) : nullptr;
    if (!model) return false;
    std::vector<std::pair<const char*, size_t>> names;
    std::vector<int> parents;
    if (!HierarchyRaw(model, names, parents)) return false;
    const std::string root = RootName(model);
    auto lower = [](std::string s) { for (char& c : s) c = char(tolower(static_cast<unsigned char>(c))); return s; };
    if (!root.empty()) out.push_back({lower(root), std::string()});
    for (size_t i = 0; i < names.size(); ++i)
    {
        const int p = parents[i];
        out.push_back({lower(std::string(names[i].first, names[i].second)),
                       p >= 0 && size_t(p) < names.size() ? lower(std::string(names[size_t(p)].first, names[size_t(p)].second)) : lower(root)});
    }
    return true;
}

std::string BoneParents(void* entry)
{
    uint8_t* model = entry ? ModelOf(static_cast<uint8_t*>(entry)) : nullptr;
    if (!model) return "no model";
    std::vector<char> buf(4096);
    BoneParentsRaw(model, buf.data(), buf.size());
    return buf.data();
}

std::string BoneList(void* entry, void* animOrNull)
{
    uint8_t* model = entry ? ModelOf(static_cast<uint8_t*>(entry)) : nullptr;
    if (!model) return "no model";
    std::vector<char> buf(4096);
    BoneListRaw(model, animOrNull, buf.data(), buf.size());
    return buf.data();
}

std::string NameOfAnim(void* anim) { return anim ? AnimName(anim) : std::string(); }
void SetPosedCallback(void (*fn)()) { g_posedCallback = fn; }

// a root bone: its bind, moved by the anim's root motion, on the placement
static bool RootTagWorldRaw(uint8_t* inst, const Xform& bind, Xform& out)
{
    __try
    {
        Xform root{}, p{};
        memcpy(p.o, inst + kInstOrigin, 12); memcpy(p.a, inst + kInstAxis, 36);
        out = Then(RootMotionRaw(inst, root) ? Then(bind, root) : bind, p);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool AnimTagWorld(void* entry, const char* tag, float* out12)
{
    uint8_t* e = static_cast<uint8_t*>(entry);
    if (!e || !tag || !ModelReady(e)) return false;
    Xform x{};
    if (AnimTagWorldRaw(e, tag, strlen(tag), x)) { memcpy(out12, &x, sizeof x); return true; }
    uint8_t* model = ModelOf(e);
    bool isRoot = false;
    if (!model || (_stricmp(tag, "tag_origin") != 0 && (BoneIndex(model, tag, &isRoot) < 0 || !isRoot))) return false;
    Xform bind{};
    if (!BindXform(model, (std::max)(BoneIndex(model, tag, nullptr), 0), bind) || !RootTagWorldRaw(Inst(e), bind, x)) return false;
    memcpy(out12, &x, sizeof x);
    return true;
}

static bool DrawnRaw(uint8_t* inst, int bone, Xform& out)
{
    __try
    {
        uint8_t* const* pv = reinterpret_cast<uint8_t* const*>(inst + kInstPose);
        if (!*reinterpret_cast<void**>(inst + kInstAnim) || !pv[0] || pv[1] <= pv[0] || size_t(pv[1] - pv[0]) / kPoseSize <= size_t(bone)) return false;
        const float* e = reinterpret_cast<const float*>(pv[0] + size_t(bone) * kPoseSize);
        Xform l{}, p{};
        QuatAxis(e, l.a); memcpy(l.o, e + 4, 12);
        memcpy(p.o, inst + kInstOrigin, 12); memcpy(p.a, inst + kInstAxis, 36);
        out = Then(l, p);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool DrawnTagWorld(void* entry, const char* tag, float* out12)
{
    uint8_t* e = static_cast<uint8_t*>(entry);
    if (!e || !tag || !ModelReady(e) || !Inst(e)) return false;
    bool root = false;
    const int i = BoneIndex(ModelOf(e), tag, &root), roots = RootCount(ModelOf(e));
    Xform x{};
    if (i < 0 || root || roots < 0 || i < roots || !DrawnRaw(Inst(e), i - roots, x)) return false;
    memcpy(out12, &x, sizeof x);
    return true;
}

bool DrawnTagUnmoved(void* entry, const char* tag, float* out12)
{
    if (!DrawnTagWorld(entry, tag, out12)) return false;
    Xform now{}, x{};
    uint8_t* inst = entry == g_moved.entry && entry ? Inst(g_moved.entry) : nullptr;
    if (!inst || inst != g_moved.inst || !PlacementOf(inst, now) || memcmp(&now, &g_moved.drawn, sizeof now)) return true;
    memcpy(&x, out12, sizeof x);
    x = Then(Then(x, Inverse(now)), g_moved.rest);
    memcpy(out12, &x, sizeof x);
    return true;
}

static void* InstAnim(uint8_t* entry)
{
    __try { uint8_t* inst = Inst(entry); return inst ? *reinterpret_cast<void**>(inst + kInstAnim) : nullptr; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}

bool AnimTagWorldFromSource(void* entry, const char* tag, float* out12)
{
    uint8_t* e = static_cast<uint8_t*>(entry);
    if (!e || !tag || !ModelReady(e)) return false;
    void* anim = InstAnim(e);
    const std::string name = anim ? AnimName(anim) : std::string();
    if (name.empty()) return false;
    const Skeleton* rig = ModelFile(ba::weaponpreview::AnimModelFile(name));
    if (!rig) return false;
    const Skeleton& bones = *rig;
    int bi = -1;
    for (size_t i = 0; i < bones.size() && bi < 0; ++i) if (_stricmp(bones[i].name.c_str(), tag) == 0) bi = int(i);
    if (bi < 0) return false;
    float t = 0;
    CopyBytes(&t, Inst(e) + kInstT, 4);
    auto bindOf = [&](int i) { Xform x{}; memcpy(x.o, bones[i].bind.o, 12); memcpy(x.a, bones[i].bind.axis, 36); return x; };
    Xform acc{}; acc.a[0] = acc.a[4] = acc.a[8] = 1;
    while (bi >= 0)
    {
        int parent = bones[bi].parent;
        Xform l = bindOf(bi);
        if (parent >= 0)
        {
            const Xform p = bindOf(parent);
            float pt[9]; Transpose(p.a, pt);
            const float d[3] = {l.o[0] - p.o[0], l.o[1] - p.o[1], l.o[2] - p.o[2]};
            Xform b{}; Mul(l.a, pt, b.a); VecMul(d, pt, b.o);
            l = b;
        }
        Xform key{};
        const int part = PartIndex(anim, bones[bi].name);
        if (part >= 0 && PartLocal(anim, part, t, key))
        {
            if (!FullOffsets(anim)) for (int k = 0; k < 3; ++k) key.o[k] += l.o[k];
            l = key;
            if (Listed(anim, &AnimInfo::rebased, bones[bi].name) == 1)
                while (parent >= 0 && PartIndex(anim, bones[parent].name) < 0) parent = bones[parent].parent;
        }
        acc = Then(acc, l);
        bi = parent;
        Xform w{};
        if (AnimTagWorld(e, bi >= 0 ? bones[bi].name.c_str() : "tag_origin", w.o)) { w = Then(acc, w); memcpy(out12, &w, sizeof w); return true; }
    }
    return false;
}

bool TagWorld(void* entry, const char* tag, float* out12)
{
    uint8_t* e = static_cast<uint8_t*>(entry);
    uint8_t* model = e ? ModelOf(e) : nullptr;
    uint8_t* inst = e ? Inst(e) : nullptr;
    if (!model || !inst) return false;
    const int idx = BoneIndex(model, tag, nullptr);
    Xform b{};
    if (idx < 0 || !BindXform(model, idx, b)) return false;
    Xform p{}, w{};
    if (!CopyBytes(p.o, inst + kInstOrigin, 12) || !CopyBytes(p.a, inst + kInstAxis, 36)) return false;
    Mul(b.a, p.a, w.a);
    VecMul(b.o, p.a, w.o);
    for (int i = 0; i < 3; ++i) w.o[i] += p.o[i];
    memcpy(out12, &w, sizeof w);
    return true;
}

// an anim's length in seconds, as APE times it
static float AnimSeconds(void* anim)
{
    int frames = 0; float fps = 0;
    if (!anim || !CopyBytes(&frames, static_cast<uint8_t*>(anim) + kAnimFrames, 4) || !CopyBytes(&fps, static_cast<uint8_t*>(anim) + 72, 4)) return 0;
    return frames > 0 && fps > 0 ? float(frames) / fps : 0;
}

bool ConvertSafe(int64_t* sp, const MsvcStr* name)
{
    __try { hk_Convert(sp, const_cast<MsvcStr*>(name), 0); return sp[0] != 0; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool SetLayer(const std::string& top, const std::string& base)
{
    if (!g_ready || top.empty() || base.empty()) return false;
    auto it = g_layers.find(top);
    if (it != g_layers.end() && it->second.base == base && it->second.baseAnim) return true;
    if (it != g_layers.end()) { Release(it->second.baseCtrl); g_layers.erase(it); }
    int64_t sp[2] = {0, 0};
    const MsvcStr n = Str(base.c_str());
    if (!ConvertSafe(sp, &n)) return false;
    Layer& L = g_layers[top];
    L.base = base; L.baseAnim = reinterpret_cast<void*>(sp[0]); L.baseCtrl = sp[1];
    return true;
}
bool SetAds(const std::string& up, float upWeight, float upTime, const AdsTracks* upTracks,
            const std::string& down, float downWeight, float downTime, const AdsTracks* downTracks)
{
    if (!g_ready) return false;
    const std::string* names[2] = {&up, &down};
    const float weights[2] = {upWeight, downWeight}, times[2] = {upTime, downTime};
    const AdsTracks* tracks[2] = {upTracks, downTracks};
    bool any = false;
    for (int k = 0; k < 2; ++k)
    {
        AdsNode& N = g_ads.node[k];
        if (N.name != *names[k] || !N.anim)
        {
            if (N.ctrl) Release(N.ctrl);
            N = AdsNode{};
            if (!names[k]->empty())
            {
                int64_t sp[2] = {0, 0};
                const MsvcStr n = Str(names[k]->c_str());
                if (ConvertSafe(sp, &n) && sp[0]) { N.name = *names[k]; N.anim = reinterpret_cast<void*>(sp[0]); N.ctrl = sp[1]; }
                else Release(sp[1]);
            }
        }
        if (tracks[k] != nullptr) { if (!N.hasTracks) { N.tracks = *tracks[k]; N.hasTracks = true; } }
        else if (N.hasTracks) { N.tracks.clear(); N.hasTracks = false; }
        N.weight = std::clamp(weights[k], 0.0f, 1.0f);
        N.time = std::clamp(times[k], 0.0f, 1.0f);
        any = any || N.anim;
    }
    return any;
}
void SetAdsLerp(bool on) { g_ads.lerp = on; }

void SetFadeEntry(void* entry)
{
    if (g_fade.entry == entry) return;
    g_fade.entry = entry;
    g_fade.bones = nullptr;
    g_fade.at = 1;
}
void SetTravel(const std::string& anim, std::vector<AdsKey> tagOrigin)
{
    if (tagOrigin.empty()) g_travel.erase(anim);
    else g_travel[anim] = std::move(tagOrigin);
}
void StartFade()
{
    if (!g_fade.entry || !g_fade.bones || g_fade.last.empty()) return;
    ++g_fade.starts;
    g_fade.from = g_fade.last;
    g_fade.at = 0;
}
std::string FadeStatus()
{
    char b[200];
    snprintf(b, sizeof b, "body poses %u, fades %u, blended %u, travel dropped %u, faults %u, bones %zu, poses %zu", g_fade.seen, g_fade.starts, g_fade.calls, g_fade.stilled, g_fade.faults, g_fade.bonesN, g_fade.posesN);
    return b;
}
void SetFade(float weight) { g_fade.at = std::clamp(weight, 0.0f, 1.0f); }

void ClearAds()
{
    for (AdsNode& N : g_ads.node) { if (N.ctrl) Release(N.ctrl); N = AdsNode{}; }
    g_ads.built = Overlaid{};
    g_ads.note.clear();
}
bool SetSide(const std::string& anim)
{
    if (!g_ready || anim.empty()) { ClearSide(); return false; }
    if (g_side.anim && g_side.name == anim) return true;
    int64_t sp[2] = {0, 0};
    const MsvcStr n = Str(anim.c_str());
    if (!ConvertSafe(sp, &n) || !sp[0]) { Release(sp[1]); return false; }
    Release(g_side.ctrl);
    g_side.name = anim; g_side.anim = reinterpret_cast<void*>(sp[0]); g_side.ctrl = sp[1]; g_side.time = 0;
    for (Att& a : g_atts) a.partAnim = nullptr;
    return true;
}
void SetSideGun(void* entry) { g_side.gun = static_cast<uint8_t*>(entry); }
float SideLength() { return AnimSeconds(g_side.anim); }
void* SideAnim(float& time, int& frames)
{
    if (!SideOn()) return nullptr;
    time = g_side.time;
    return CopyBytes(&frames, static_cast<uint8_t*>(g_side.anim) + kAnimFrames, 4) ? g_side.anim : nullptr;
}
void ClearSide()
{
    Release(g_side.ctrl);
    g_side = Side{};
}

// the other hand's gun and what is attached to it: that hand's anim, or the playing one when it moves both hands
static void SyncSide()
{
    uint8_t* gun = g_side.gun;
    Att* a = gun ? Find(gun) : nullptr;
    if (!a || !gun[kEntryInUse] || !Inst(gun) || !ModelReady(gun) || !Inst(a->parent)) return;
    void* playing = *reinterpret_cast<void**>(Inst(a->parent) + kInstAnim);
    if (!playing) return;
    const std::string main = AnimName(playing);
    g_side.both = main == g_side.name || (PartIndex(playing, "j_wrist_le") >= 0 && PartIndex(playing, "j_wrist_ri") >= 0);
    const std::string want = g_side.both || !g_side.anim ? main : g_side.name;
    const MsvcStr s = Str(want.c_str());
    for (Att& b : g_atts)
    {
        if ((b.entry != gun && b.parent != gun) || !b.entry[kEntryInUse] || !Inst(b.entry)) continue;
        void* cur = *reinterpret_cast<void**>(Inst(b.entry) + kInstAnim);
        if (b.entry != gun && !cur) continue;
        if ((!cur || AnimName(cur) != want) && !CallSetAnim(Holder(b.entry), &s)) continue;
        b.animated = true;
        // only an anim shared with the preview model is timed by APE, the other hand's has its own clock
        SetEntryAnimName(b.entry, g_side.both ? want.c_str() : "", g_side.both ? want.size() : 0);
    }
}
// APE never times an entry without an anim name, so the other hand's gun is posed here.
void SetSideTime(float time)
{
    g_side.time = std::clamp(time, 0.0f, 1.0f);
    if (!g_side.gun) return;
    SyncSide();
    if (!SideOn()) return;
    for (Att& b : g_atts)
        if (g_setTime && (b.entry == g_side.gun || b.parent == g_side.gun) && b.entry[kEntryInUse] && Inst(b.entry) && IsSideAnim(*reinterpret_cast<void**>(Inst(b.entry) + kInstAnim)))
            CallSetTime(Holder(b.entry), g_side.time);
}
void SetSlot(void* entry, int slot, const float* offset6, const std::vector<std::string>& gunTags, const std::string& idle)
{
    Att* a = entry ? Find(static_cast<uint8_t*>(entry)) : nullptr;
    if (!a || !g_ready) return;
    a->slot = slot;
    a->resolved = false; a->lastTry = 0; a->animDriven = false; a->note.clear();
    memcpy(a->offset.o, offset6, 12);
    const float d = 0.017453292f;
    const float sp = sinf(offset6[3] * d), cp = cosf(offset6[3] * d), sy = sinf(offset6[4] * d), cy = cosf(offset6[4] * d), sr = sinf(offset6[5] * d), cr = cosf(offset6[5] * d);
    const float m[9] = {cp * cy, cp * sy, -sp, sr * sp * cy - cr * sy, sr * sp * sy + cr * cy, sr * cp, cr * sp * cy + sr * sy, cr * sp * sy - sr * cy, cr * cp};
    memcpy(a->offset.a, m, sizeof m);
    a->gunTags = gunTags;
    a->idle = idle;
    if (idle.empty() || g_rest.count(idle)) return;
    int64_t sp2[2] = {0, 0};
    const MsvcStr n = Str(idle.c_str());
    Rest& rest = g_rest[idle];
    if (ConvertSafe(sp2, &n) && sp2[0]) { rest.anim = reinterpret_cast<void*>(sp2[0]); rest.ctrl = sp2[1]; }
    else Release(sp2[1]);
}
void SetHiddenTags(void* entry, const std::vector<std::string>& tags)
{
    if (entry && (!tags.empty() || entry == g_parkEntry)) g_hiddenTags.push_back(Hidden{static_cast<uint8_t*>(entry), tags});
}
void SetBindPose(void* entry) { g_bindEntry = static_cast<uint8_t*>(entry); }
void HideParked(void* entry) { g_parkEntry = static_cast<uint8_t*>(entry); }
void HideParkedModels(void* entries)
{
    uint8_t* e = static_cast<uint8_t*>(entries);
    if (!g_ready || !e || !ModelReady(e)) return;
    Box box[32];
    __try { for (int i = 1; i < 32; ++i) EachVertex(e + size_t(i) * kEntryStride, [&](const float* p) { box[i].Add(p); }); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return; }
    HideLoose(e, box[0]);
    if (box[0].Empty()) return;
    bool joined[32] = {true};
    for (bool more = true; more;)
    {
        more = false;
        for (int i = 1; i < 32; ++i)
            for (int j = 0; j < 32 && !joined[i]; ++j)
                if (joined[j] && !box[i].Empty() && box[i].Near(box[j], kParkedGap)) joined[i] = more = true;
    }
    NoteParked(e, joined, box);
}
std::string ParkedList()
{
    std::string s = g_parkedModels;
    for (const Hidden& h : g_hiddenTags) for (const std::string& b : h.parked) s += " bone " + b;
    return s.empty() ? "nothing" : s;
}
bool SceneSphere(void* entries, float* center3, float& radius)
{
    uint8_t* e = static_cast<uint8_t*>(entries);
    if (!g_ready || !e || !ModelReady(e)) return false;
    Box box;
    auto each = [&](auto&& point)
    {
        for (int i = 0; i < 32; ++i)
            EachVertex(e + size_t(i) * kEntryStride, [&](const float* p)
            {
                for (int k = 0; k < 3; ++k) if (i == 0 && g_haveGunBox && (p[k] < g_gunBox[k] || p[k] > g_gunBox[k + 3])) return;
                point(p);
            });
    };
    float r2 = 0;
    __try
    {
        each([&](const float* at) { box.Add(at); });
        if (box.Empty()) return false;
        for (int k = 0; k < 3; ++k) center3[k] = (box.lo[k] + box.hi[k]) / 2;
        each([&](const float* at) { const float d[3] = {at[0] - center3[0], at[1] - center3[1], at[2] - center3[2]}; r2 = (std::max)(r2, d[0] * d[0] + d[1] * d[1] + d[2] * d[2]); });
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    radius = std::sqrt(r2);
    return radius > 0;
}
void SetSphere(void* entry, const float* center3, float radius)
{
    uint8_t* inst = entry ? Inst(static_cast<uint8_t*>(entry)) : nullptr;
    if (!inst) return;
    memcpy(inst + kInstCenter, center3, 12);
    *reinterpret_cast<float*>(inst + kInstRadius) = radius;
}
void ClearSlots()
{
    g_bindEntry = nullptr;
    g_parkEntry = nullptr;
    g_parkedModels.clear();
    g_haveGunBox = false;
    for (auto& [k, r] : g_rest) Release(r.ctrl);
    g_rest.clear();
    g_hiddenTags.clear();
}
void SetGrip(void* entry, const Grip* grip)
{
    g_grip.on = grip && entry;
    if (!g_grip.on) return;
    g_grip.entry = static_cast<uint8_t*>(entry);
    g_grip.grip = *grip;
}

std::string GripStatus()
{
    if (!g_grip.on) return "off";
    char b[320];
    const float* o = g_grip.grip.offset; const float* r = g_grip.grip.rotation; const float* c = g_grip.grip.center; const int* i = g_grip.index;
    snprintf(b, sizeof b, "on, offset %.2f %.2f %.2f rotation %.1f %.1f %.1f center %.2f %.2f %.2f; bones %d %d %d %d %d; poses %u, grip %.2f from the center, weight %.2f, hand moved %.2f, arm at %.0f %%",
             o[0], o[1], o[2], r[0], r[1], r[2], c[0], c[1], c[2], i[0], i[1], i[2], i[3], i[4], g_grip.calls, g_grip.dist, g_grip.lerp, g_grip.moved, g_grip.reach * 100);
    return b;
}

void SetAttachStill(bool still)
{
    g_attachStill = still;
}

void ClearLayers()
{
    for (auto& [k, L] : g_layers) Release(L.baseCtrl);
    g_layers.clear();
    g_grip.on = false;
}

void BeforeFrame(void* widget) { g_widget = widget; g_inFrame = true; if (g_side.gun) SyncSide(); }

bool InFrame() { return g_inFrame; }

void AfterFrame()
{
    for (auto& h : g_hidden) *reinterpret_cast<void**>(h.first + kInstAnim) = h.second;
    g_hidden.clear();
    g_inFrame = false;
}

namespace
{
    // posedump reads APE's own anim structs, and an anim pointer not kept alive by a control block dies
    // when the preview reloads, so the reads run under SEH and an impossible part count counts as dead.
    bool DumpAnim(const char* label, const void* anim, bool last, std::string& reply)
    {
        const uint8_t* a = static_cast<const uint8_t*>(anim);
        uint8_t* const* pp = reinterpret_cast<uint8_t* const*>(a + kAnimParts);
        const size_t span = size_t(pp[1] - pp[0]);
        const size_t n = span % kPartSize ? SIZE_MAX : span / kPartSize;
        if (n > 1024) return false;
        char b[300];
        snprintf(b, sizeof b, "%s '%s' type %d frames %d parts %zu\n", label, AnimName(const_cast<void*>(anim)).c_str(), *reinterpret_cast<const int*>(a + kAnimType), *reinterpret_cast<const int*>(a + kAnimFrames), n);
        reply += b;
        for (size_t k = 0; k < n; ++k)
        {
            const uint8_t* part = pp[0] + k * kPartSize;
            size_t pn; const char* nm = NameAt(part, pn);
            const std::string name(nm, pn);
            if (!last && name.rfind("tag_", 0) != 0) continue;
            const Track t = TrackOf(part);
            for (int end = last ? 1 : 0; end < 2; ++end)
            {
                const float* q = t.nq ? t.q + (end ? t.nq - 1 : 0) * 4 : nullptr;
                const float* v = t.nv ? t.v + (end ? t.nv - 1 : 0) * 3 : nullptr;
                const float* w = t.nw ? t.w + (end ? t.nw - 1 : 0) * 4 : nullptr;
                snprintf(b, sizeof b, "  %s %s nq %zu nv %zu nw %zu q %.3f %.3f %.3f %.3f v %.2f %.2f %.2f w %.3f %.3f %.3f %.3f\n", name.c_str(), end ? "last" : "first", t.nq, t.nv, t.nw,
                         q ? q[0] : 0, q ? q[1] : 0, q ? q[2] : 0, q ? q[3] : 0, v ? v[0] : 0, v ? v[1] : 0, v ? v[2] : 0, w ? w[0] : 0, w ? w[1] : 0, w ? w[2] : 0, w ? w[3] : 0);
                reply += b;
            }
        }
        return true;
    }
    bool PartNames(const void* anim, std::string& reply)
    {
        uint8_t* const* pp = reinterpret_cast<uint8_t* const*>(static_cast<const uint8_t*>(anim) + kAnimParts);
        const size_t n = size_t(pp[1] - pp[0]) / kPartSize;
        if (n > 1024) return false;
        for (size_t k = 0; k < n; ++k)
        {
            const uint8_t* part = pp[0] + k * kPartSize;
            size_t pn; const char* nm = NameAt(part, pn);
            const Track t = TrackOf(part);
            bool rq = true, rv = true;
            for (size_t i = 1; i < t.nq && rq; ++i) for (int c = 0; c < 4; ++c) if (std::fabs(t.q[i * 4 + c] - t.q[c]) > 1e-5f) rq = false;
            for (size_t i = 1; i < t.nv && rv; ++i) for (int c = 0; c < 3; ++c) if (std::fabs(t.v[i * 3 + c] - t.v[c]) > 1e-4f) rv = false;
            char b[200];
            snprintf(b, sizeof b, "%s %s%s q %.3f %.3f %.3f %.3f v %.2f %.2f %.2f\n", std::string(nm, pn).c_str(), rq ? "Cq" : "-", rv ? "Cv" : "-",
                     t.nq ? t.q[0] : 0, t.nq ? t.q[1] : 0, t.nq ? t.q[2] : 0, t.nq ? t.q[3] : 0, t.nv ? t.v[0] : 0, t.nv ? t.v[1] : 0, t.nv ? t.v[2] : 0);
            reply += b;
        }
        return true;
    }
    bool PartNamesSafe(const void* anim, std::string& reply)
    {
        __try { return PartNames(anim, reply); }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }
    bool DumpAnimSafe(const char* label, const void* anim, bool last, std::string& reply)
    {
        __try { return DumpAnim(label, anim, last, reply); }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }
}

bool Command(const std::string& command, std::string& reply)
{
    if (command.compare(0, 12, "xanimpreview") != 0) return false;
    const std::string arg = command.size() > 13 ? command.substr(13) : std::string();
    if (!g_ready) { reply = "xanimpreview unavailable"; return true; }
    if (arg.compare(0, 10, "partnames ") == 0)   // test harness: every part of an anim, C when its rotation and translation never change
    {
        reply.clear();
        int64_t sp[2] = {0, 0};
        const MsvcStr n = Str(arg.c_str() + 10);
        if (!ConvertSafe(sp, &n) || !sp[0]) { Release(sp[1]); reply = "no anim " + arg.substr(10); return true; }
        if (!PartNamesSafe(reinterpret_cast<void*>(sp[0]), reply)) reply += "partnames: read failed\n";
        Release(sp[1]);
        return true;
    }
    if (arg.compare(0, 9, "posedump ") == 0)   // test harness: any anim's tag_ tracks at the first and last key
    {
        reply.clear();
        int64_t sp[2] = {0, 0};
        const MsvcStr n = Str(arg.c_str() + 9);
        if (!ConvertSafe(sp, &n) || !sp[0]) { Release(sp[1]); reply = "no anim " + arg.substr(9); return true; }
        if (!DumpAnimSafe("anim", reinterpret_cast<void*>(sp[0]), false, reply)) reply += "posedump: read failed\n";
        Release(sp[1]);
        return true;
    }
    if (arg == "posedump")   // test harness: the ADS anims' tracks at their last key
    {
        reply.clear();
        if (!g_ads.node[0].anim && !g_ads.node[1].anim) { reply = "no ADS anims set"; return true; }
        for (const AdsNode& N : g_ads.node)
            if (N.anim && !DumpAnimSafe("ads", N.anim, true, reply)) reply += "posedump: the ADS anim is gone (stale pointer)\n";
        return true;
    }
    if (arg == "on" || arg == "off")
    {
        g_on = arg == "on";
        PatchChildTagCheck(g_on);
        rp::ConfigSet("xanimpreview", "enabled", g_on ? "1" : "0");
        reply = std::string("xanimpreview ") + arg + " (select the xanim again to reload the preview)";
        return true;
    }
    if (arg.compare(0, 9, "hidetags ") == 0)   // test harness: hidetags on|off, lists the tags found per gun
    {
        g_hideTags = arg != "hidetags off";
        reply = arg;
        for (const Hidden& h : g_hiddenTags)
        {
            reply += "\n" + std::to_string(h.index.size()) + " bones of";
            for (const std::string& t : h.tags) reply += " " + t;
        }
        return true;
    }
    if (arg.compare(0, 6, "frame ") == 0)   // test harness: a paused preview to frame n
    {
        uint8_t** opts = static_cast<uint8_t**>(Ape(kOpts));
        uint8_t* o = opts ? *opts : nullptr;
        uint8_t* inst = o ? *reinterpret_cast<uint8_t**>(o + kSlot0) : nullptr;
        uint8_t* anim = inst ? *reinterpret_cast<uint8_t**>(inst + kInstAnim) : nullptr;
        HMODULE w = GetModuleHandleW(L"Qt5Widgets64r.dll");
        auto update = w ? reinterpret_cast<void (*)(void*)>(GetProcAddress(w, "?update@QWidget@@QEAAXXZ")) : nullptr;
        if (!anim || !g_widget || !update) { reply = "no preview anim"; return true; }
        if (!o[kOptsPaused]) { reply = "the preview is playing (pause it first)"; return true; }
        const float fps = *reinterpret_cast<float*>(anim + 72);
        *reinterpret_cast<double*>(o + kOptsTime) = atof(arg.c_str() + 6) / (fps > 0 ? fps : 30.0f);
        update(g_widget);
        reply = "preview at frame " + arg.substr(6);
        return true;
    }
    char line[320];
    uint8_t** opts = static_cast<uint8_t**>(Ape(kOpts));
    const double time = opts && *opts ? *reinterpret_cast<double*>(*opts + kOptsTime) : -1.0;
    snprintf(line, sizeof line, "xanimpreview %s, attach_anim %d, empty child tag attaches %d; %u anims with full offsets seen, %u rebased (%u left, off the main thread), %u pose calls rebuilt; time %.3f s%s\n",
             g_on ? "on" : "off", g_attachAnim ? 1 : 0, g_jz ? 1 : 0, g_fullCount, g_rebased, g_offThread, g_poseCalls, time, opts && *opts && (*opts)[kOptsPaused] ? " (paused)" : "");
    reply = line;
    int inUse = 0, enabled = 0, withObj = 0;
    if (opts && *opts)
        for (int i = 0; i < 32; ++i)
        {
            const uint8_t* e = *opts + 2440 + size_t(i) * kEntryStride;
            inUse += e[kEntryInUse] != 0; enabled += e[kEntryInUse - 1] != 0; withObj += *reinterpret_cast<void* const*>(e + kEntryHolder) != nullptr;
        }
    reply += "entries in use " + std::to_string(inUse) + ", enabled " + std::to_string(enabled) + ", with a model " + std::to_string(withObj) + "\n";
    for (const auto& [k, L] : g_layers)
        reply += "layer " + k + " over " + L.base + ": " + std::to_string(L.parts.size() / kPartSize) + " parts, " + std::to_string(std::count_if(L.map.begin(), L.map.end(), [](int v) { return v >= 0; })) + " bones moved, "
               + std::to_string(L.roots) + " torso roots at the base position\n";
    {
        char b[300]; snprintf(b, sizeof b, "ads up '%s' weight %.2f time %.2f, down '%s' weight %.2f time %.2f, %u pose calls, %u blended\n",
                              g_ads.node[0].name.c_str(), g_ads.node[0].weight, g_ads.node[0].time, g_ads.node[1].name.c_str(), g_ads.node[1].weight, g_ads.node[1].time, g_ads.calls, g_ads.hits);
        reply += b;
        if (!g_ads.note.empty()) reply += "ads bones: " + g_ads.note + "\n";
    }
    reply += "layered pose calls " + std::to_string(g_layerCalls) + ", rebuilt for an anim at a reused address " + std::to_string(g_layerStale) + ", anims seen:";
    for (const std::string& n : g_seen) reply += " '" + n + "'";
    reply += "\n";
    reply += "attach calls " + std::to_string(g_attachCalls) + ", recorded " + std::to_string(g_attachRecorded) + ", stale slots freed " + std::to_string(g_freed) + ", entries " + std::to_string(g_atts.size()) + "\n";
    for (const Att& a : g_atts)
    {
        if (!a.entry || !a.entry[kEntryInUse]) continue;
        reply += "attach " + a.model + ": parent tag '" + a.ptag + "' child tag '" + a.ctag + "' -> uses '" + a.usePtag + "'"
               + (a.haveChild ? ", child offset" : "") + (a.childIsRoot ? " (root)" : "") + (a.animDriven ? ", follows the anim's '" + a.useCtag + "'" : "")
               + (a.swapped ? ", swapped" : "") + (a.animated ? ", animated" : "")
               + (a.resolved ? "" : ", waiting for models") + (a.note.empty() ? "" : "\n  " + a.note) + "\n";
    }
    return true;
}
}
