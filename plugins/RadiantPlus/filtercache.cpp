// Filter cache, see filtercache.h. Three exact changes to the Filters-pane evaluation (0x140591AD0): the entity key leaf test (0x1405944A0) kept per
// (owner, revision, node) inside one BrushCache_Update pass, the name pattern test (0x140594BF0) compared in place, and the per-filter loop
// walked without copying each map entry. Inside a pass one answer is kept per distinct set of inputs.
// `filtercache verify` runs Radiant's own functions next to all of them and counts any difference.
#include "modtools_plugin.hpp"
#include "filtercache.h"
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

namespace br::filtercache
{
namespace
{
    // IDA addresses (no ASLR), resolved through host->RadiantAddress
    const uintptr_t kKeyTest   = 0x1405944A0;   // expression leaf 5: entity key/value test (brush_t*, node*)
    const uintptr_t kNameMatch = 0x140594BF0;   // pattern test (pattern*, const char* name)
    const uintptr_t kEvalAll   = 0x140591AD0;   // one bit per filter (brush_t*, bitset*)
    const uintptr_t kEvalExpr  = 0x140594F10;   // expression evaluator (brush_t*, root node*)
    const uintptr_t kBitResize = 0x140599930;   // bitset resize (bitset*, count, const bool* fill)
    const uintptr_t kFilterMap = 0x1453A1890;   // std::map of filters: head node* +0, size +8
    const size_t off_Node_Left = 0, off_Node_Parent = 8, off_Node_Right = 16, off_Node_IsNil = 25;
    const size_t off_Node_Filter   = 72;        // filter*: flags byte +0 (bit 4 = skipped), expression root +24
    const size_t off_Filter_Expr   = 24;
    // Everything the leaf tests read of an object, for the answer memo.
    const uintptr_t kMatName   = 0x1406FB170;   // the name a material ref answers with (ref*)
    const uintptr_t kWorldBase = 0x14522B130;   // +776: current world*, its first qword the worldspawn
    const size_t off_World_Cur = 776;
    const size_t off_Brush_Flags = 112, off_Brush_Ref = 120, off_Brush_Faces = 144, off_Brush_FacesEnd = 152, off_Brush_Patch = 224;
    const size_t kFaceSize = 864, off_Face_Ref = 40, off_Face_Flags = 776, off_Face_Decal = 840;
    const size_t off_Patch_Type = 8, off_Patch_Ref = 24;
    const size_t off_Ref_Flags = 68, off_Ref_Handle = 120;
    const size_t off_Entity_Class = 240, off_Class_Flags = 384;
    const size_t kMemoMaxFaces = 48, kMemoKeyMax = 8192, kMemoMaxWords = 16, kMemoMaxEntries = 400000;
    const size_t off_Brush_Owner   = 16;
    const size_t off_Entity_Rev    = 320;       // revision ints (+320, +328, +332 move on edits)
    const size_t off_Entity_Keys   = 304;       // key/value std::map: head node +0, size +8 (in the identity: memory can be reused in one pass)
    const size_t off_Pattern_Text  = 0;
    const size_t off_Pattern_Flags = 8;

    using KeyTestFn = __int64 (__fastcall*)(const void* brush, const void* node);
    using NameMatchFn = __int64 (__fastcall*)(const void* pattern, const char* name);
    using EvalAllFn = void (__fastcall*)(const void* brush, void* bits);
    using EvalExprFn = char (__fastcall*)(const void* brush, const void* root);
    using BitResizeFn = void (__fastcall*)(void* bits, size_t count, const bool* fill);

    bool g_enabled = true;                      // [performance] filter_cache
    bool g_verify = false;                      // test: run Radiant's own next to both, count differences
    KeyTestFn g_oKeyTest = nullptr;
    NameMatchFn g_oNameMatch = nullptr;
    bool g_keyHook = false, g_matchHook = false, g_evalHook = false;
    EvalAllFn g_oEvalAll = nullptr;
    EvalExprFn g_evalExpr = nullptr;
    BitResizeFn g_bitResize = nullptr;
    const uint8_t* const* g_filterMap = nullptr;
    using MatNameFn = const char* (__fastcall*)(const void* ref);
    MatNameFn g_matName = nullptr;
    const uint8_t* g_worldBase = nullptr;
    bool g_memo = true;                         // [performance] filter_memo
    bool g_memoReady = false;

    // Each key node gets a dense index per pass (small open-addressing table), each owner an answer array by that
    // index (-1 = not asked yet), looked up only when the owner changes. A hash map per test cost as much as the test.
    const int kMaxNodes = 512;
    const int kNodeSlots = 2048;                // power of two
    struct NodeSlot { const void* node; int index; uint32_t stamp; };
    NodeSlot g_nodes[kNodeSlots];
    int      g_nodeCount = 0;
    struct OwnerAnswers { const void* owner; const void* keys; int rev[4]; int8_t answer[kMaxNodes]; };
    std::vector<OwnerAnswers*> g_pool;          // reused between passes
    size_t   g_poolUsed = 0;
    std::unordered_map<const void*, OwnerAnswers*> g_owners;
    OwnerAnswers* g_cur = nullptr;              // the last owner asked about
    uint32_t g_stamp = 1;                       // bumped to empty the node table

    DWORD g_passThread = 0;                     // the thread inside BrushCache_Update, 0 = no pass
    int   g_passDepth = 0;

    // Answer memo: one stored bitset per distinct set of inputs inside a pass, pass thread only.
    struct MemoEntry { uint32_t keyOff, keyLen, wordOff, nWords; int next; };
    std::vector<MemoEntry> g_memoEntries;
    std::vector<uint8_t>   g_memoKeys;
    std::vector<uint32_t>  g_memoWords;
    std::unordered_map<uint64_t, int> g_memoIndex;   // key hash -> first entry
    uint8_t g_memoKey[kMemoKeyMax];

    void ClearTable()
    {
        g_memoEntries.clear(); g_memoKeys.clear(); g_memoWords.clear(); g_memoIndex.clear();
        g_nodeCount = 0;
        if (++g_stamp == 0) { for (NodeSlot& n : g_nodes) n.stamp = 0; g_stamp = 1; }
        g_owners.clear();
        g_poolUsed = 0;
        g_cur = nullptr;
    }

    int NodeIndex(const void* node)
    {
        uint32_t i = uint32_t((reinterpret_cast<uintptr_t>(node) >> 4) * 0x9E3779B1u) & (kNodeSlots - 1);
        for (int probe = 0; probe < kNodeSlots; ++probe, i = (i + 1) & (kNodeSlots - 1))
        {
            NodeSlot& n = g_nodes[i];
            if (n.stamp != g_stamp)
            {
                if (g_nodeCount >= kMaxNodes) return -1;
                n.node = node; n.index = g_nodeCount++; n.stamp = g_stamp;
                return n.index;
            }
            if (n.node == node) return n.index;
        }
        return -1;
    }

    OwnerAnswers* Answers(const void* owner, const void* keys, const int rev[4])
    {
        if (g_cur && g_cur->owner == owner && g_cur->keys == keys && g_cur->rev[0] == rev[0] && g_cur->rev[1] == rev[1] && g_cur->rev[2] == rev[2] && g_cur->rev[3] == rev[3])
            return g_cur;
        OwnerAnswers*& slot = g_owners[owner];
        if (!slot)
        {
            if (g_poolUsed == g_pool.size()) g_pool.push_back(new OwnerAnswers);
            slot = g_pool[g_poolUsed++];
            slot->owner = owner;
            slot->rev[0] = rev[0] - 1;          // forces the reset below
        }
        if (slot->keys != keys || slot->rev[0] != rev[0] || slot->rev[1] != rev[1] || slot->rev[2] != rev[2] || slot->rev[3] != rev[3])
        {
            slot->keys = keys;
            slot->rev[0] = rev[0]; slot->rev[1] = rev[1]; slot->rev[2] = rev[2]; slot->rev[3] = rev[3];
            std::memset(slot->answer, -1, sizeof slot->answer);
        }
        g_cur = slot;
        return slot;
    }

    uint64_t g_passes = 0, g_keyCalls = 0, g_keyHits = 0, g_keyBypass = 0, g_matchCalls = 0;
    uint64_t g_keyMismatch = 0, g_matchMismatch = 0, g_faults = 0;
    std::atomic<uint64_t> g_evalCalls{0}, g_evalMismatch{0};
    uint64_t g_memoHits = 0, g_memoMisses = 0, g_memoBypass = 0, g_memoMismatch = 0;
    double   g_lastPassMs = 0, g_maxPassMs = 0;
    LARGE_INTEGER g_passBegin = {};

    // brush->owner and its revision ints, false without an owner or on a fault
    bool ReadOwner(const void* brush, const void*& owner, const void*& keys, int rev[4])
    {
        __try
        {
            const uint8_t* const o = *reinterpret_cast<const uint8_t* const*>(static_cast<const uint8_t*>(brush) + off_Brush_Owner);
            if (!o) return false;
            const int* const r = reinterpret_cast<const int*>(o + off_Entity_Rev);
            owner = o;
            keys = *reinterpret_cast<const void* const*>(o + off_Entity_Keys);
            rev[0] = r[0]; rev[1] = r[2]; rev[2] = r[3];
            rev[3] = int(*reinterpret_cast<const uint64_t*>(o + off_Entity_Keys + 8));   // key count
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            ++g_faults;
            return false;
        }
    }

    __int64 __fastcall hk_KeyTest(const void* brush, const void* node)
    {
        if (!g_enabled) return g_oKeyTest(brush, node);
        if (!g_passThread || g_passThread != GetCurrentThreadId() || !brush || !node)
        {
            ++g_keyBypass;
            return g_oKeyTest(brush, node);
        }
        ++g_keyCalls;
        const void* owner = nullptr;
        const void* keys = nullptr;
        int rev[4];
        if (!ReadOwner(brush, owner, keys, rev))
        {
            ++g_keyBypass;
            return g_oKeyTest(brush, node);
        }
        const int idx = NodeIndex(node);
        if (idx < 0) return g_oKeyTest(brush, node);
        OwnerAnswers* const answers = Answers(owner, keys, rev);
        const int8_t known = answers->answer[idx];
        if (known >= 0)
        {
            ++g_keyHits;
            if (!g_verify) return known;
            const __int64 real = g_oKeyTest(brush, node);
            if (uint8_t(real) != uint8_t(known)) ++g_keyMismatch;
            return real;
        }
        const __int64 r = g_oKeyTest(brush, node);
        answers->answer[idx] = int8_t(uint8_t(r) != 0 ? 1 : 0);
        return r;
    }

    // Radiant's pattern test without the std::string copy of the name.
    bool Matches(const char* pattern, unsigned flags, const char* name)
    {
        if ((flags & 1) && (flags & 2)) return std::strstr(name, pattern) != nullptr;
        if (!(flags & 1) && !(flags & 2)) return std::strcmp(name, pattern) == 0;
        const size_t lp = std::strlen(pattern), ln = std::strlen(name);
        if (lp > ln) return false;
        if (flags & 1) return std::memcmp(name, pattern, lp) == 0;    // prefix
        return std::memcmp(name + (ln - lp), pattern, lp) == 0;       // suffix
    }

    __int64 __fastcall hk_NameMatch(const void* pattern, const char* name)
    {
        if (!g_enabled || !pattern || !name) return g_oNameMatch(pattern, name);
        ++g_matchCalls;
        bool mine;
        __try
        {
            const uint8_t* const p = static_cast<const uint8_t*>(pattern);
            const char* const text = *reinterpret_cast<const char* const*>(p + off_Pattern_Text);
            if (!text) return g_oNameMatch(pattern, name);
            mine = Matches(text, *reinterpret_cast<const unsigned*>(p + off_Pattern_Flags), name);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            ++g_faults;
            return g_oNameMatch(pattern, name);
        }
        if (g_verify)
        {
            const __int64 real = g_oNameMatch(pattern, name);
            if ((uint8_t(real) != 0) != mine) ++g_matchMismatch;
            return real;
        }
        return mine ? 1 : 0;
    }

    template <class T> T At(const uint8_t* p, size_t off) { return *reinterpret_cast<const T*>(p + off); }

    // In-order successor in the filter map, the head node is the end.
    const uint8_t* NextNode(const uint8_t* n)
    {
        const uint8_t* r = At<const uint8_t*>(n, off_Node_Right);
        if (!At<uint8_t>(r, off_Node_IsNil))
        {
            for (const uint8_t* l = At<const uint8_t*>(r, off_Node_Left); !At<uint8_t>(l, off_Node_IsNil); l = At<const uint8_t*>(l, off_Node_Left)) r = l;
            return r;
        }
        const uint8_t* p = At<const uint8_t*>(n, off_Node_Parent);
        while (!At<uint8_t>(p, off_Node_IsNil) && n == At<const uint8_t*>(p, off_Node_Right)) { n = p; p = At<const uint8_t*>(p, off_Node_Parent); }
        return p;
    }

    // Radiant's loop without its copy of each map entry (a std::string key per filter and object).
    void EvalAll(const void* brush, void* bits)
    {
        const bool fill = false;
        g_bitResize(bits, At<size_t>(reinterpret_cast<const uint8_t*>(g_filterMap), 8), &fill);
        const uint8_t* const head = *g_filterMap;
        uint32_t* const words = *reinterpret_cast<uint32_t**>(bits);
        unsigned index = 0;
        for (const uint8_t* n = At<const uint8_t*>(head, off_Node_Left); n != head; n = NextNode(n), ++index)
        {
            const uint8_t* const filter = At<const uint8_t*>(n, off_Node_Filter);
            if (*filter & 4) continue;
            const uint32_t bit = 1u << (index & 31);
            if (g_evalExpr(brush, At<const void*>(filter, off_Filter_Expr))) words[index >> 5] |= bit;
            else words[index >> 5] &= ~bit;
        }
    }

    struct KeyWriter
    {
        size_t n = 0; bool ok = true;
        void Bytes(const void* p, size_t len) { if (n + len > kMemoKeyMax) { ok = false; return; } std::memcpy(g_memoKey + n, p, len); n += len; }
        template <class T> void Put(T v) { Bytes(&v, sizeof v); }
    };

    // What the tests read of a material ref: the answered name, whether it has a handle, its flags.
    void PutRef(KeyWriter& k, const uint8_t* ref)
    {
        if (!ref) { k.Put<uint8_t>(0xFF); return; }
        const char* const name = g_matName(ref);
        const uint32_t len = uint32_t(std::strlen(name));
        k.Put<uint8_t>(At<const void*>(ref, off_Ref_Handle) ? 1 : 0);
        k.Put<uint32_t>(At<uint32_t>(ref, off_Ref_Flags));
        k.Put<uint32_t>(len);
        k.Bytes(name, len);
    }

    // Key bytes into g_memoKey, 0 when this object is left to the plain loop.
    size_t BuildKey(const void* brushPtr)
    {
        const void* owner = nullptr;
        const void* keys = nullptr;
        int rev[4];
        if (!ReadOwner(brushPtr, owner, keys, rev)) return 0;
        __try
        {
            const uint8_t* const brush = static_cast<const uint8_t*>(brushPtr);
            KeyWriter k;
            k.Put(owner); k.Put(keys); k.Bytes(rev, sizeof(int) * 4);
            const uint8_t* const cls = At<const uint8_t*>(static_cast<const uint8_t*>(owner), off_Entity_Class);
            if (!cls) return 0;
            k.Put(cls); k.Put<uint32_t>(At<uint32_t>(cls, off_Class_Flags));
            const uint8_t* const world = At<const uint8_t*>(g_worldBase, off_World_Cur);
            k.Put(world); k.Put(world ? At<const void*>(world, 0) : nullptr);
            k.Put(*g_filterMap); k.Put(At<size_t>(reinterpret_cast<const uint8_t*>(g_filterMap), 8));
            k.Put<uint32_t>(At<uint32_t>(brush, off_Brush_Flags));
            const uint8_t* const patch = At<const uint8_t*>(brush, off_Brush_Patch);
            k.Put<uint8_t>(patch ? 1 : 0);
            if (patch) { k.Put<uint32_t>(At<uint32_t>(patch, off_Patch_Type)); PutRef(k, patch + off_Patch_Ref); }
            PutRef(k, At<const uint8_t*>(brush, off_Brush_Ref));
            const uint8_t* const faces = At<const uint8_t*>(brush, off_Brush_Faces);
            const size_t count = size_t(At<const uint8_t*>(brush, off_Brush_FacesEnd) - faces) / kFaceSize;
            if (count > kMemoMaxFaces) return 0;
            k.Put<uint32_t>(uint32_t(count));
            for (size_t f = 0; f < count && k.ok; ++f)
            {
                const uint8_t* const face = faces + f * kFaceSize;
                PutRef(k, face + off_Face_Ref);
                k.Put<uint32_t>(At<uint32_t>(face, off_Face_Flags));
                k.Put<uint8_t>(At<uint64_t>(face, off_Face_Decal) ? 1 : 0);
            }
            return k.ok ? k.n : 0;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            ++g_faults;
            return 0;
        }
    }

    uint64_t HashKey(size_t len)
    {
        uint64_t h = 0xCBF29CE484222325ull ^ len;
        size_t i = 0;
        for (; i + 8 <= len; i += 8) { uint64_t v; std::memcpy(&v, g_memoKey + i, 8); h = (h ^ v) * 0x9E3779B97F4A7C15ull; h ^= h >> 29; }
        for (; i < len; ++i) h = (h ^ g_memoKey[i]) * 0x100000001B3ull;
        return h ^ (h >> 32);
    }

    void __fastcall hk_EvalAll(const void* brush, void* bits)
    {
        if (!g_enabled || !brush || !bits) { g_oEvalAll(brush, bits); return; }
        g_evalCalls.fetch_add(1, std::memory_order_relaxed);
        const size_t count = At<size_t>(reinterpret_cast<const uint8_t*>(g_filterMap), 8), nWords = (count + 31) / 32;
        // Inside a pass the same inputs give the same bits, so an answer is kept per distinct input set.
        const bool memo = g_memo && g_memoReady && g_passThread && g_passThread == GetCurrentThreadId() && nWords && nWords <= kMemoMaxWords;
        const size_t keyLen = memo ? BuildKey(brush) : 0;
        uint64_t hash = 0;
        if (keyLen)
        {
            hash = HashKey(keyLen);
            const auto it = g_memoIndex.find(hash);
            for (int e = it == g_memoIndex.end() ? -1 : it->second; e >= 0; e = g_memoEntries[e].next)
            {
                const MemoEntry& m = g_memoEntries[e];
                if (m.keyLen != keyLen || m.nWords != nWords || std::memcmp(g_memoKeys.data() + m.keyOff, g_memoKey, keyLen) != 0) continue;
                ++g_memoHits;
                if (g_verify)
                {
                    g_oEvalAll(brush, bits);
                    if (std::memcmp(g_memoWords.data() + m.wordOff, *reinterpret_cast<uint32_t**>(bits), nWords * 4) != 0) ++g_memoMismatch;
                    return;
                }
                const bool fill = false;
                g_bitResize(bits, count, &fill);
                std::memcpy(*reinterpret_cast<uint32_t**>(bits), g_memoWords.data() + m.wordOff, nWords * 4);
                return;
            }
            ++g_memoMisses;
        }
        else if (memo) ++g_memoBypass;
        if (!g_verify) EvalAll(brush, bits);
        else
        {
            g_oEvalAll(brush, bits);
            uint32_t real[64];
            if (nWords <= 64)
            {
                std::memcpy(real, *reinterpret_cast<uint32_t**>(bits), nWords * 4);
                EvalAll(brush, bits);
                if (std::memcmp(real, *reinterpret_cast<uint32_t**>(bits), nWords * 4) != 0) g_evalMismatch.fetch_add(1, std::memory_order_relaxed);
            }
        }
        if (keyLen && g_memoEntries.size() < kMemoMaxEntries)
        {
            MemoEntry m;
            m.keyOff = uint32_t(g_memoKeys.size()); m.keyLen = uint32_t(keyLen);
            m.wordOff = uint32_t(g_memoWords.size()); m.nWords = uint32_t(nWords);
            g_memoKeys.insert(g_memoKeys.end(), g_memoKey, g_memoKey + keyLen);
            const uint32_t* const words = *reinterpret_cast<uint32_t**>(bits);
            g_memoWords.insert(g_memoWords.end(), words, words + nWords);
            int& head = g_memoIndex.emplace(hash, -1).first->second;
            m.next = head;
            head = int(g_memoEntries.size());
            g_memoEntries.push_back(m);
        }
    }

    std::string Status()
    {
        char b[1000];
        snprintf(b, sizeof b,
                 "filter_cache=%d%s hooks key=%d match=%d loop=%d | passes %llu, last %.1f ms, longest %.1f ms | key tests %llu in passes, "
                 "%llu answered from the cache (%.1f%%), %llu outside | name tests %llu | loops %llu | memo=%d: %llu answered, %llu evaluated, %llu left out, %zu kept | verify differences key=%llu name=%llu loop=%llu memo=%llu faults=%llu",
                 g_enabled ? 1 : 0, g_verify ? " VERIFY" : "", g_keyHook ? 1 : 0, g_matchHook ? 1 : 0, g_evalHook ? 1 : 0,
                 (unsigned long long)g_passes, g_lastPassMs, g_maxPassMs, (unsigned long long)g_keyCalls,
                 (unsigned long long)g_keyHits, g_keyCalls ? 100.0 * double(g_keyHits) / double(g_keyCalls) : 0.0,
                 (unsigned long long)g_keyBypass, (unsigned long long)g_matchCalls, (unsigned long long)g_evalCalls.load(),
                 g_memo && g_memoReady ? 1 : 0, (unsigned long long)g_memoHits, (unsigned long long)g_memoMisses, (unsigned long long)g_memoBypass, g_memoEntries.size(),
                 (unsigned long long)g_keyMismatch, (unsigned long long)g_matchMismatch, (unsigned long long)g_evalMismatch.load(), (unsigned long long)g_memoMismatch,
                 (unsigned long long)g_faults);
        return b;
    }
}

void Setup()
{
    const std::string mode = rp::ConfigGet("performance", "filter_cache", "1");
    g_enabled = mode != "0";
    g_verify = mode == "verify";
    void* const key = rp::host->RadiantAddress(rp::self, kKeyTest);
    void* const match = rp::host->RadiantAddress(rp::self, kNameMatch);
    g_keyHook = key && rp::host->Detour(rp::self, key, reinterpret_cast<void*>(&hk_KeyTest), reinterpret_cast<void**>(&g_oKeyTest));
    g_matchHook = match && rp::host->Detour(rp::self, match, reinterpret_cast<void*>(&hk_NameMatch), reinterpret_cast<void**>(&g_oNameMatch));
    void* const evalAll = rp::host->RadiantAddress(rp::self, kEvalAll);
    g_evalExpr = reinterpret_cast<EvalExprFn>(rp::host->RadiantAddress(rp::self, kEvalExpr));
    g_bitResize = reinterpret_cast<BitResizeFn>(rp::host->RadiantAddress(rp::self, kBitResize));
    g_filterMap = reinterpret_cast<const uint8_t* const*>(rp::host->RadiantAddress(rp::self, kFilterMap));
    g_memo = rp::ConfigGetBool("performance", "filter_memo", true);
    g_matName = reinterpret_cast<MatNameFn>(rp::host->RadiantAddress(rp::self, kMatName));
    g_worldBase = static_cast<const uint8_t*>(rp::host->RadiantAddress(rp::self, kWorldBase));
    g_memoReady = g_matName && g_worldBase;
    g_evalHook = evalAll && g_evalExpr && g_bitResize && g_filterMap &&
                 rp::host->Detour(rp::self, evalAll, reinterpret_cast<void*>(&hk_EvalAll), reinterpret_cast<void**>(&g_oEvalAll));
    rp::Log("filtercache: enabled=%d hooks key=%d match=%d loop=%d", g_enabled ? 1 : 0, g_keyHook ? 1 : 0, g_matchHook ? 1 : 0, g_evalHook ? 1 : 0);
}

void PassBegin()
{
    const DWORD self = GetCurrentThreadId();
    if (g_passDepth++ > 0) return;          // nested: the outer pass owns the cache
    g_passThread = self;
    ClearTable();
    QueryPerformanceCounter(&g_passBegin);
}

void PassEnd()
{
    if (g_passDepth <= 0 || --g_passDepth > 0) return;
    g_passThread = 0;
    ClearTable();
    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    g_lastPassMs = double(now.QuadPart - g_passBegin.QuadPart) * 1000.0 / double(freq.QuadPart);
    if (g_lastPassMs > g_maxPassMs) g_maxPassMs = g_lastPassMs;
    ++g_passes;
}

bool Command(const std::string& c, std::string& reply)
{
    if (c.rfind("filtercache", 0) != 0 || (c.size() > 11 && c[11] != ' ')) return false;
    const std::string arg = c.size() > 12 ? c.substr(12) : "status";
    if (arg == "0" || arg == "1")
    {
        g_enabled = arg == "1";
        g_verify = false;
        rp::ConfigSet("performance", "filter_cache", arg);
    }
    else if (arg == "verify")
    {
        g_enabled = true;
        g_verify = true;    // not saved
    }
    else if (arg == "memo 0" || arg == "memo 1")
    {
        g_memo = arg == "memo 1";
        rp::ConfigSet("performance", "filter_memo", g_memo ? "1" : "0");
    }
    else if (arg == "reset")
    {
        g_passes = g_keyCalls = g_keyHits = g_keyBypass = g_matchCalls = g_keyMismatch = g_matchMismatch = g_faults = 0;
        g_evalCalls = 0; g_evalMismatch = 0;
        g_memoHits = g_memoMisses = g_memoBypass = g_memoMismatch = 0;
        g_lastPassMs = g_maxPassMs = 0;
    }
    else if (arg != "status")
    {
        reply = "filtercache [status|0|1|verify|reset|memo 0|memo 1]";
        return true;
    }
    reply = Status();
    return true;
}
}
