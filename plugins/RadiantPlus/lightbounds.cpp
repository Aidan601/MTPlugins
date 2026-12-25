// Light shadow bounds on all cores, see lightbounds.h. Radiant unprojects every texel of every light's shadow map one by one
// to widen the light's box. The hook does the same float operations in SSE on several threads, then empties Radiant's loop.
#include "modtools_plugin.hpp"
#include "lightbounds.h"
#include <windows.h>
#include <intrin.h>
#include <xmmintrin.h>
#include <emmintrin.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace br::lightbounds
{
namespace
{
    const uintptr_t kBounds     = 0x1410B5F60;   // (vector<shared_ptr<Item>>*, bool wait)
    const uintptr_t kGetDepth   = 0x14100DB00;   // future<vector>::get (future, out)
    const uintptr_t kGetDepthRet = 0x1410B6108;  // its return address in kBounds
    const uintptr_t kResize     = 0x14010D750;   // vector<char>::resize, zero fills
    const uintptr_t kResizeRet  = 0x140FF913A;   // its return address in the readback copy, which overwrites every byte
    const uintptr_t kNew        = 0x140B894B0;   // Radiant's operator new
    const uintptr_t kAddend     = 0x145418B70;   // float4 added by Radiant's transform 0x140F42B80

    // One shadow map to read, the future lies at +96
    struct Item
    {
        float m[16];
        float* light;                            // box min at float 202, max at float 205
        int x0, y0, x1, y1;
        int face;
        uint32_t pitch;                          // in floats
    };
    static_assert(offsetof(Item, x0) == 72 && offsetof(Item, pitch) == 92, "Item layout");
    struct RawVector { char *begin, *end, *cap; };

    using BoundsFn = int64_t (__fastcall*)(void* items, uint8_t wait);
    using GetFn = void* (__fastcall*)(void* future, RawVector* out);
    using ResizeFn = char* (__fastcall*)(RawVector* v, uint64_t size);
    using NewFn = void* (__fastcall*)(size_t);
    BoundsFn g_oBounds = nullptr;
    GetFn g_oGet = nullptr;
    ResizeFn g_oResize = nullptr;
    NewFn g_new = nullptr;
    const float* g_addend = nullptr;
    void *g_getRet = nullptr, *g_resizeRet = nullptr;

    bool g_enabled = true;                       // [performance] light_bounds
    bool g_hooked = false;
    std::atomic<bool> g_verify{false};           // Radiant's loop runs too and its box is compared
    std::atomic<long long> g_maps{0}, g_texels{0}, g_checked{0}, g_differ{0}, g_left{0}, g_usOurs{0}, g_usAll{0};

    // The box the last map of this thread should have given (verify)
    thread_local float* t_light = nullptr;
    thread_local float t_expect[6];

    const int kRowsPerStep = 16;
    const int kSerialTexels = 32768;
    const int kMaxHelpers = 15;

    struct Job
    {
        const Item* item;
        const float* depth;
        int w, h;
        std::vector<float> col;                  // m0 * x + addend, four rows of w padded to a multiple of 4
        size_t stride;
        unsigned csr;
        std::atomic<int> nextRow{0};
        std::atomic<int> nextSlot{0};
        __m128 lo[kMaxHelpers + 1][3], hi[kMaxHelpers + 1][3];
    };

    void RunRows(Job& j, __m128 lo[3], __m128 hi[3])
    {
        const float* m = j.item->m;
        const __m128 zero = _mm_setzero_ps(), eps = _mm_castsi128_ps(_mm_set1_epi32(0x34000000));
        __m128 mz[4];
        for (int k = 0; k < 4; ++k) mz[k] = _mm_set1_ps(m[8 + k]);
        for (;;)
        {
            const int first = j.nextRow.fetch_add(kRowsPerStep, std::memory_order_relaxed);
            if (first >= j.h) return;
            const int last = first + kRowsPerStep < j.h ? first + kRowsPerStep : j.h;
            for (int i = first; i < last; ++i)
            {
                const __m128 t = _mm_div_ss(_mm_set_ss(static_cast<float>(i)), _mm_set_ss(static_cast<float>(j.h - 1)));
                const __m128 y1 = _mm_sub_ss(_mm_set_ss(1.0f), _mm_mul_ss(t, _mm_set_ss(2.0f)));
                const __m128 y = _mm_shuffle_ps(y1, y1, 0);
                __m128 row[4];
                for (int k = 0; k < 4; ++k)
                    row[k] = _mm_add_ps(_mm_mul_ps(_mm_set1_ps(m[12 + k]), _mm_set1_ps(1.0f)),
                                        _mm_add_ps(_mm_mul_ps(_mm_set1_ps(m[4 + k]), y), _mm_set1_ps(g_addend[k])));
                const float* d = j.depth + static_cast<size_t>(j.item->y0 + i) * j.item->pitch + j.item->x0;
                for (int x = 0; x < j.w; x += 4)
                {
                    __m128 z;
                    if (x + 4 <= j.w) z = _mm_loadu_ps(d + x);
                    else
                    {
                        float tail[4];
                        for (int n = 0; n < 4; ++n) tail[n] = d[x + n < j.w ? x + n : j.w - 1];
                        z = _mm_loadu_ps(tail);
                    }
                    const __m128 pos = _mm_cmpgt_ps(z, zero);
                    z = _mm_or_ps(_mm_and_ps(pos, z), _mm_andnot_ps(pos, eps));
                    __m128 p[4];
                    for (int k = 0; k < 4; ++k)
                        p[k] = _mm_add_ps(_mm_add_ps(_mm_loadu_ps(&j.col[k * j.stride + x]), _mm_mul_ps(mz[k], z)), row[k]);
                    for (int k = 0; k < 3; ++k)
                    {
                        const __m128 v = _mm_div_ps(p[k], p[3]);
                        hi[k] = _mm_max_ps(v, hi[k]);    // a NaN keeps the second operand, like Radiant's compare
                        lo[k] = _mm_min_ps(v, lo[k]);
                    }
                }
            }
        }
    }

    void Seed(__m128 lo[3], __m128 hi[3])
    {
        for (int k = 0; k < 3; ++k) { lo[k] = _mm_set1_ps(131072.0f); hi[k] = _mm_set1_ps(-131072.0f); }
    }

    void CALLBACK Helper(PTP_CALLBACK_INSTANCE, void* context, PTP_WORK)
    {
        Job& j = *static_cast<Job*>(context);
        const unsigned old = _mm_getcsr();
        _mm_setcsr(j.csr);
        const int slot = j.nextSlot.fetch_add(1);
        RunRows(j, j.lo[slot], j.hi[slot]);
        _mm_setcsr(old);
    }

    int HelperCount()
    {
        static const int n = [] { SYSTEM_INFO si; GetSystemInfo(&si); const int c = static_cast<int>(si.dwNumberOfProcessors) - 1; return c < 0 ? 0 : c > kMaxHelpers ? kMaxHelpers : c; }();
        return n;
    }

    // False when the map is not laid out as expected, Radiant's loop then does it.
    bool Compute(const Item* item, const RawVector& v, float lo[3], float hi[3])
    {
        const int w = item->x1 - item->x0, h = item->y1 - item->y0;
        if (item->x0 < 0 || item->y0 < 0 || w <= 0 || h <= 0 || w > 16384 || h > 16384 || !item->light) return false;
        const uint64_t need = (static_cast<uint64_t>(item->y1 - 1) * item->pitch + item->x1) * sizeof(float);
        if (!v.begin || v.end < v.begin || static_cast<uint64_t>(v.end - v.begin) < need) return false;

        Job j;
        j.item = item;
        j.depth = reinterpret_cast<const float*>(v.begin);
        j.w = w;
        j.h = h;
        j.stride = (static_cast<size_t>(w) + 3) & ~static_cast<size_t>(3);
        j.csr = _mm_getcsr();
        j.col.resize(j.stride * 4);
        for (size_t x = 0; x < j.stride; ++x)
        {
            const int c = static_cast<int>(x) < w ? static_cast<int>(x) : w - 1;
            const __m128 t = _mm_div_ss(_mm_set_ss(static_cast<float>(c)), _mm_set_ss(static_cast<float>(w - 1)));
            const __m128 px = _mm_sub_ss(_mm_mul_ss(t, _mm_set_ss(2.0f)), _mm_set_ss(1.0f));
            for (int k = 0; k < 4; ++k)
                _mm_store_ss(&j.col[k * j.stride + x], _mm_add_ss(_mm_mul_ss(_mm_set_ss(item->m[k]), px), _mm_set_ss(g_addend[k])));
        }

        __m128 l[3], u[3];
        Seed(l, u);
        int helpers = static_cast<int64_t>(w) * h < kSerialTexels ? 0 : HelperCount();
        if (helpers > (h - 1) / kRowsPerStep) helpers = (h - 1) / kRowsPerStep;
        for (int n = 0; n < helpers; ++n) Seed(j.lo[n], j.hi[n]);
        PTP_WORK work = helpers > 0 ? CreateThreadpoolWork(&Helper, &j, nullptr) : nullptr;
        for (int n = 0; work && n < helpers; ++n) SubmitThreadpoolWork(work);
        RunRows(j, l, u);
        if (work)
        {
            // Pending helpers have no rows left, running ones are waited for
            WaitForThreadpoolWorkCallbacks(work, TRUE);
            CloseThreadpoolWork(work);
        }
        const int used = j.nextSlot.load();
        for (int n = 0; n < used; ++n)
            for (int k = 0; k < 3; ++k) { l[k] = _mm_min_ps(j.lo[n][k], l[k]); u[k] = _mm_max_ps(j.hi[n][k], u[k]); }
        for (int k = 0; k < 3; ++k)
        {
            float a[4], b[4];
            _mm_storeu_ps(a, l[k]);
            _mm_storeu_ps(b, u[k]);
            lo[k] = a[0]; hi[k] = b[0];
            for (int n = 1; n < 4; ++n) { if (a[n] < lo[k]) lo[k] = a[n]; if (b[n] > hi[k]) hi[k] = b[n]; }
        }
        return true;
    }

    long long NowUs()
    {
        static const long long freq = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f.QuadPart; }();
        LARGE_INTEGER t;
        QueryPerformanceCounter(&t);
        return t.QuadPart * 1000000 / freq;
    }

    void CheckLast()
    {
        if (!t_light) return;
        g_checked.fetch_add(1);
        if (memcmp(t_light + 202, t_expect, sizeof t_expect) != 0 && g_differ.fetch_add(1) < 5)
            rp::Log("lightbounds: box differs, Radiant %.9g %.9g %.9g .. %.9g %.9g %.9g, ours %.9g %.9g %.9g .. %.9g %.9g %.9g",
                    t_light[202], t_light[203], t_light[204], t_light[205], t_light[206], t_light[207],
                    t_expect[0], t_expect[1], t_expect[2], t_expect[3], t_expect[4], t_expect[5]);
        t_light = nullptr;
    }

    void* __fastcall hk_Get(void* future, RawVector* out)
    {
        void* result = g_oGet(future, out);
        if (_ReturnAddress() != g_getRet) return result;
        CheckLast();
        if (!g_enabled) return result;
        const long long t0 = NowUs();
        Item* item = reinterpret_cast<Item*>(static_cast<char*>(future) - 96);
        float lo[3], hi[3];
        bool ok = false;
        try { ok = Compute(item, *out, lo, hi); } catch (...) {}
        if (!ok) { g_left.fetch_add(1); return result; }

        float box[6];
        memcpy(box, item->light + 202, sizeof box);
        for (int k = 0; k < 3; ++k)
        {
            if (box[k] > lo[k]) box[k] = lo[k];
            if (hi[k] > box[3 + k]) box[3 + k] = hi[k];
        }
        g_maps.fetch_add(1);
        g_texels.fetch_add(static_cast<long long>(item->x1 - item->x0) * (item->y1 - item->y0));
        if (g_verify)
        {
            t_light = item->light;
            memcpy(t_expect, box, sizeof box);
        }
        else
        {
            memcpy(item->light + 202, box, sizeof box);
            item->y1 = item->y0;                 // no rows left for Radiant's loop, the item is released after it
        }
        g_usOurs.fetch_add(NowUs() - t0);
        return result;
    }

    int64_t __fastcall hk_Bounds(void* items, uint8_t wait)
    {
        const long long t0 = NowUs();
        const int64_t result = g_oBounds(items, wait);
        CheckLast();
        g_usAll.fetch_add(NowUs() - t0);
        return result;
    }

    char* __fastcall hk_Resize(RawVector* v, uint64_t size)
    {
        if (_ReturnAddress() == g_resizeRet && g_enabled && !v->begin && size)
            if (char* p = static_cast<char*>(g_new(size)))
            {
                v->begin = p;
                v->end = v->cap = p + size;
                return p;
            }
        return g_oResize(v, size);
    }
}

void Setup()
{
    g_enabled = rp::ConfigGetBool("performance", "light_bounds", true);
    g_verify = rp::ConfigGetBool("debug", "light_bounds_verify", false);   // test key
    auto at = [](uintptr_t a) { return rp::host->RadiantAddress(rp::self, a); };
    void *bounds = at(kBounds), *get = at(kGetDepth), *resize = at(kResize);
    g_getRet = at(kGetDepthRet);
    g_resizeRet = at(kResizeRet);
    g_new = reinterpret_cast<NewFn>(at(kNew));
    g_addend = static_cast<const float*>(at(kAddend));
    if (bounds && get && resize && g_getRet && g_resizeRet && g_new && g_addend
        && rp::host->Detour(rp::self, bounds, reinterpret_cast<void*>(&hk_Bounds), reinterpret_cast<void**>(&g_oBounds)) != 0
        && rp::host->Detour(rp::self, resize, reinterpret_cast<void*>(&hk_Resize), reinterpret_cast<void**>(&g_oResize)) != 0)
        g_hooked = rp::host->Detour(rp::self, get, reinterpret_cast<void*>(&hk_Get), reinterpret_cast<void**>(&g_oGet)) != 0;
    rp::Log("lightbounds: light shadow bounds on all cores enabled=%d hook=%d", g_enabled ? 1 : 0, g_hooked ? 1 : 0);
}

bool Command(const std::string& c, std::string& reply)
{
    if (c.rfind("lightbounds", 0) != 0 || (c.size() > 11 && c[11] != ' ')) return false;
    const std::string arg = c.size() > 12 ? c.substr(12) : "status";
    if (arg == "0" || arg == "1")
    {
        g_enabled = arg == "1";
        rp::ConfigSet("performance", "light_bounds", arg);
    }
    else if (arg == "verify 0" || arg == "verify 1") g_verify = arg.back() == '1';   // test: not saved
    else if (arg != "status")
    {
        reply = "lightbounds [status|0|1|verify 0|1]";
        return true;
    }
    char line[320];
    snprintf(line, sizeof line, "lightbounds: enabled=%d hook=%d verify=%d; %lld shadow maps, %.1f M texels in %.0f ms, the whole step %.0f ms, %lld left to Radiant; checked %lld, %lld differ",
             g_enabled ? 1 : 0, g_hooked ? 1 : 0, g_verify ? 1 : 0, g_maps.load(), g_texels.load() / 1e6, g_usOurs.load() / 1000.0,
             g_usAll.load() / 1000.0, g_left.load(), g_checked.load(), g_differ.load());
    reply = line;
    return true;
}
}
