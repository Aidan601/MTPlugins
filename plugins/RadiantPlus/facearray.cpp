// Brush parse face array, see facearray.h. Brush_Parse keeps 512 faces on its stack and runs the face constructor
// and destructor on all of them for every brush and mesh. Here a face is constructed (from one image of a
// constructed face) when the parse loop reaches it, and only those faces are destroyed.
#include "modtools_plugin.hpp"
#include "facearray.h"
#include <windows.h>
#include <intrin.h>
#include <emmintrin.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace br::facearray
{
namespace
{
    const uintptr_t kVecCtor  = 0x1418F5940;   // eh vector constructor iterator (array, size, count, ctor, dtor)
    const uintptr_t kVecDtor  = 0x1418F59A4;   // eh vector destructor iterator (array, size, count, dtor)
    const uintptr_t kFaceCtor = 0x14001262F;   // face constructor
    const uintptr_t kFaceDtor = 0x14009CA46;   // face destructor
    const uintptr_t kCtorRet  = 0x1401E4056;   // return address of Brush_Parse's constructor iterator call
    const uintptr_t kDtorRet  = 0x1401E4908;   // return address of Brush_Parse's destructor iterator call
    const uintptr_t kUnget    = 0x140D3D150;   // UngetToken
    const uintptr_t kFaceRet  = 0x1401E4475;   // return address of the UngetToken call at the top of Brush_Parse's face loop
    const size_t kFaceSize = 864;
    const int kFaces = 512;
    const int kChunks = kFaceSize / 16;

    using ElemFn = void (__fastcall*)(void*);
    using VecCtorFn = void (__fastcall*)(char* array, size_t size, int count, ElemFn ctor, ElemFn dtor);
    using VecDtorFn = void (__fastcall*)(char* array, size_t size, int count, ElemFn dtor);
    VecCtorFn g_oCtor = nullptr;
    VecDtorFn g_oDtor = nullptr;
    using UngetFn = __int64 (__fastcall*)();
    UngetFn g_oUnget = nullptr;
    void* g_faceRet = nullptr;
    ElemFn g_faceDtor = nullptr;
    void* g_ctorRet = nullptr;
    void* g_dtorRet = nullptr;

    bool g_enabled = true;                      // [performance] parse_face_array
    bool g_ready = false;                       // image built and checked, hooks installed
    int g_written = 0;                          // bytes of a face the constructor writes
    alignas(16) uint8_t g_image[kFaceSize];     // constructed face, zero where the constructor writes nothing
    alignas(16) uint8_t g_mask[kFaceSize];      // 0xFF where the constructor writes
    std::atomic<long long> g_arrays{0}, g_destroyed{0};

    // Writes the constructor's bytes and keeps the others.
    inline void Construct(char* face)
    {
        for (int c = 0; c < kChunks; ++c)
        {
            const __m128i m = _mm_load_si128(reinterpret_cast<const __m128i*>(g_mask + c * 16));
            const __m128i t = _mm_load_si128(reinterpret_cast<const __m128i*>(g_image + c * 16));
            __m128i* p = reinterpret_cast<__m128i*>(face + c * 16);
            _mm_storeu_si128(p, _mm_or_si128(t, _mm_andnot_si128(m, _mm_loadu_si128(p))));
        }
    }

    // True when every byte the constructor writes still has the constructed value.
    inline bool Pristine(const char* face)
    {
        __m128i diff = _mm_setzero_si128();
        for (int c = 0; c < kChunks; ++c)
        {
            const __m128i m = _mm_load_si128(reinterpret_cast<const __m128i*>(g_mask + c * 16));
            const __m128i t = _mm_load_si128(reinterpret_cast<const __m128i*>(g_image + c * 16));
            const __m128i d = _mm_loadu_si128(reinterpret_cast<const __m128i*>(face + c * 16));
            diff = _mm_or_si128(diff, _mm_and_si128(_mm_xor_si128(d, t), m));
        }
        return _mm_movemask_epi8(_mm_cmpeq_epi8(diff, _mm_setzero_si128())) == 0xFFFF;
    }

    // One entry per Brush_Parse running on this thread: its face array and how many faces its loop has started.
    struct Parse { char* array; int started; bool lazy; };
    const int kMaxParses = 8;
    thread_local Parse t_parse[kMaxParses];
    thread_local int t_depth = 0;
    thread_local char* t_untracked = nullptr;   // a parse beyond kMaxParses, left to Radiant

    // Faces are made one at a time as the parse loop reaches them (hk_Unget), so nothing is written here.
    void __fastcall hk_Ctor(char* array, size_t size, int count, ElemFn ctor, ElemFn dtor)
    {
        if (g_ready && _ReturnAddress() == g_ctorRet && size == kFaceSize && count == kFaces)
        {
            while (t_depth > 0 && t_parse[t_depth - 1].array <= array) --t_depth;   // frames that are gone
            if (t_depth < kMaxParses)
            {
                const bool lazy = g_enabled;
                t_parse[t_depth++] = { array, 0, lazy };
                if (lazy) { g_arrays.fetch_add(1, std::memory_order_relaxed); return; }
            }
            else t_untracked = array;
        }
        g_oCtor(array, size, count, ctor, dtor);
    }

    // Brush_Parse calls UngetToken at the top of every face, before it writes the face.
    __int64 __fastcall hk_Unget()
    {
        if (_ReturnAddress() == g_faceRet && t_depth > 0 && !t_untracked)
        {
            Parse& p = t_parse[t_depth - 1];
            if (p.lazy && p.started < kFaces)
            {
                char* const face = p.array + p.started * kFaceSize;
                if (!Pristine(face)) Construct(face);
                ++p.started;
            }
        }
        return g_oUnget();
    }

    // Only the started faces were constructed, in any caller (the parse's exit or an unwind).
    void __fastcall hk_Dtor(char* array, size_t size, int count, ElemFn dtor)
    {
        if (array == t_untracked) t_untracked = nullptr;
        else if (size == kFaceSize && count == kFaces)
        {
            for (int d = t_depth - 1; d >= 0; --d)
            {
                if (t_parse[d].array != array) continue;
                const Parse p = t_parse[d];
                t_depth = d;
                if (!p.lazy) break;
                for (int i = p.started - 1; i >= 0; --i) g_faceDtor(array + i * kFaceSize);
                if (p.started) g_destroyed.fetch_add(p.started, std::memory_order_relaxed);
                return;
            }
        }
        g_oDtor(array, size, count, dtor);
    }

    // Builds the image from Radiant's own constructor. False when a face is not a plain block of bytes.
    bool BuildImage(ElemFn faceCtor)
    {
        alignas(16) static uint8_t a[kFaceSize], b[kFaceSize], f[kFaceSize];
        memset(a, 0x00, sizeof a);
        memset(b, 0x00, sizeof b);
        memset(f, 0xFF, sizeof f);
        faceCtor(a);
        faceCtor(b);
        faceCtor(f);
        if (memcmp(a, b, kFaceSize) != 0) return false;     // an address of its own or a heap block inside
        g_written = 0;
        for (size_t i = 0; i < kFaceSize; ++i)
        {
            const bool written = a[i] == f[i];
            g_mask[i] = written ? 0xFF : 0x00;
            g_image[i] = written ? a[i] : 0x00;
            g_written += written ? 1 : 0;
        }
        if (g_written < 64) return false;
        // The destructor must leave a constructed face as it is, then skipping it changes nothing.
        g_faceDtor(b);
        if (!Pristine(reinterpret_cast<const char*>(b))) return false;
        memset(f, 0xA5, sizeof f);
        Construct(reinterpret_cast<char*>(f));
        return Pristine(reinterpret_cast<const char*>(f)) && Pristine(reinterpret_cast<const char*>(a));
    }
}

void Setup()
{
    g_enabled = rp::ConfigGetBool("performance", "parse_face_array", true);
    void* vecCtor = rp::host->RadiantAddress(rp::self, kVecCtor);
    void* vecDtor = rp::host->RadiantAddress(rp::self, kVecDtor);
    ElemFn faceCtor = reinterpret_cast<ElemFn>(rp::host->RadiantAddress(rp::self, kFaceCtor));
    g_faceDtor = reinterpret_cast<ElemFn>(rp::host->RadiantAddress(rp::self, kFaceDtor));
    g_ctorRet = rp::host->RadiantAddress(rp::self, kCtorRet);
    g_dtorRet = rp::host->RadiantAddress(rp::self, kDtorRet);
    g_faceRet = rp::host->RadiantAddress(rp::self, kFaceRet);
    void* unget = rp::host->RadiantAddress(rp::self, kUnget);
    bool image = false, hooked = false;
    if (vecCtor && vecDtor && unget && faceCtor && g_faceDtor && g_ctorRet && g_dtorRet && g_faceRet)
    {
        image = BuildImage(faceCtor);
        // The constructor hook goes in last: it is the one that starts leaving faces to the other two.
        if (image && rp::host->Detour(rp::self, vecDtor, reinterpret_cast<void*>(&hk_Dtor), reinterpret_cast<void**>(&g_oDtor)) != 0 &&
            rp::host->Detour(rp::self, unget, reinterpret_cast<void*>(&hk_Unget), reinterpret_cast<void**>(&g_oUnget)) != 0)
            hooked = rp::host->Detour(rp::self, vecCtor, reinterpret_cast<void*>(&hk_Ctor), reinterpret_cast<void**>(&g_oCtor)) != 0;
    }
    g_ready = image && hooked;
    rp::Log("facearray: parse face array enabled=%d image=%d (%d of %d bytes written) hook=%d",
            g_enabled ? 1 : 0, image ? 1 : 0, g_written, static_cast<int>(kFaceSize), hooked ? 1 : 0);
}

bool Command(const std::string& c, std::string& reply)
{
    if (c.rfind("facearray", 0) != 0 || (c.size() > 9 && c[9] != ' ')) return false;
    const std::string arg = c.size() > 10 ? c.substr(10) : "status";
    if (arg == "0" || arg == "1")
    {
        g_enabled = arg == "1";
        rp::ConfigSet("performance", "parse_face_array", arg);
    }
    else if (arg != "status")
    {
        reply = "facearray [status|0|1]";
        return true;
    }
    char line[240];
    snprintf(line, sizeof line, "facearray: enabled=%d ready=%d; %lld arrays, %lld faces constructed and destroyed",
             g_enabled ? 1 : 0, g_ready ? 1 : 0, g_arrays.load(), g_destroyed.load());
    reply = line;
    return true;
}
}
