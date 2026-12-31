// The probes' light images as 16-bit floats (see bake_halfimages.h).
#include "bake_halfimages.h"
#include "bake_gather.h"
#include <windows.h>
#include <immintrin.h>
#include <intrin.h>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <unordered_set>
#include <vector>

namespace br::halfimages
{
void Unshare(void* probe);
namespace
{
using Byte = uint8_t;
// std::vector<float[4]>. The size tells the format: 16 bytes a texel, or 8.
struct Image { Byte *begin, *end, *cap; };
const uintptr_t kKeep     = 0x14114B5E0;   // void(Image* to, Image* from, int res): takes over or copies the image read back from the card
const uintptr_t kKeepLight = 0x141129015;  // its return address in 0x141128E90 for the light images; the other caller keeps a 4 x 4 image for itself
const uintptr_t kSample   = 0x141190700;   // float*(float out[3], const Image images[54], int face, float u, float v, float mip)
const uintptr_t kTable    = 0x141174810;   // void(probe*, const Image faces[6]): sampling table from the largest size
const uintptr_t kNew = 0x140B894B0, kDelete = 0x140B894F0;
const struct { uintptr_t at; Byte code[12]; } kCode[] = {
    { kKeep, { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48 } },
    { kSample, { 0x40, 0x55, 0x41, 0x56, 0x48, 0x8D, 0x6C, 0x24, 0xC1, 0x48, 0x81, 0xEC } },
    { kTable, { 0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x10, 0x55, 0x56, 0x57, 0x41, 0x54 } },
};

// The depth pictures: two pyramids of 9 sizes, the nearest and the farthest depth. Their largest size is the same picture, so the second keeps the
// first one's block. Whatever frees them (0x14115CCD0, or the probe's end) is told first, by an empty second one.
const uintptr_t kDepth = 0x141181AD0;      // int64(Image pyramids[2 x 54], int face, const float* depth): fills both, sizing them when they are not
const uintptr_t kDepthClear = 0x14115CCD0; // int64(Image pyramids[2 x 54])
const uintptr_t kProbeEnd = 0x14033CAA0;   // int64(shared block*): the probe's destructor, probe = block + 0x10
const size_t kDepthAt = 0x788, kFar = 54;
const struct { uintptr_t at; Byte code[9]; } kDepthCode[] = {
    { kDepth, { 0x48, 0x89, 0x5C, 0x24, 0x18, 0x55, 0x56, 0x57, 0x41 } },
    { kDepthClear, { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C, 0x24 } },
    { kProbeEnd, { 0x48, 0x83, 0xC1, 0x10, 0xE9, 0x45, 0x71, 0xD0, 0xFF } },
};
int64_t (__fastcall* o_Depth)(Image*, int, void*); int64_t (__fastcall* o_DepthClear)(Image*); int64_t (__fastcall* o_ProbeEnd)(Byte*);
bool g_known = false, g_share = false; std::atomic<uint64_t> g_shared{0};

br::bakeguide::Env g_env; bool g_on = false, g_verify = false;
std::atomic<uint64_t> g_compared{0}, g_different{0};
std::atomic<uint64_t> g_saved{0}; std::atomic<unsigned> g_images{0}, g_whole{0};
void (__fastcall* o_Keep)(Image*, Image*, int);
float* (__fastcall* o_Sample)(float*, const Image*, int, float, float, float);
void (__fastcall* o_Table)(void*, const Image*);

void* At(uintptr_t a) { return g_env.address(a); }

const size_t kLightAt = 0x11A8;            // Image[9 sizes][6 faces]
std::mutex g_probeLock; std::unordered_set<Byte*> g_probes;   // probes with pictures, for Shutdown

void Apart(Image* depth) { for (int f = 0; f < 6; ++f) if (depth[f].begin && depth[f + kFar].begin == depth[f].begin) depth[f + kFar] = {}; }
int64_t __fastcall hk_Depth(Image* depth, int face, void* from)
{
    const int64_t r = o_Depth(depth, face, from);
    { std::lock_guard<std::mutex> l(g_probeLock); g_probes.insert(reinterpret_cast<Byte*>(depth) - kDepthAt); }
    Image &a = depth[face], &b = depth[face + kFar]; const size_t size = a.end - a.begin;
    if (g_share && a.begin && a.begin != b.begin && size == size_t(b.end - b.begin) && !memcmp(a.begin, b.begin, size))
    {
        reinterpret_cast<void(__fastcall*)(void*)>(At(kDelete))(b.begin); b = a; g_shared += size;
    }
    return r;
}
int64_t __fastcall hk_DepthClear(Image* depth) { Apart(depth); return o_DepthClear(depth); }
int64_t __fastcall hk_ProbeEnd(Byte* block) { Unshare(block + 0x10); { std::lock_guard<std::mutex> l(g_probeLock); g_probes.erase(block + 0x10); } return o_ProbeEnd(block); }

bool ToHalf(const float* from, size_t texels, Byte* to)
{
    int same = 0xF;
    for (size_t i = 0; i < texels && same == 0xF; ++i)
    {
        const __m128 v = _mm_loadu_ps(from + 4 * i); const __m128i h = _mm_cvtps_ph(v, _MM_FROUND_TO_NEAREST_INT);
        _mm_storel_epi64(reinterpret_cast<__m128i*>(to + 8 * i), h);
        same = _mm_movemask_ps(_mm_castsi128_ps(_mm_cmpeq_epi32(_mm_castps_si128(_mm_cvtph_ps(h)), _mm_castps_si128(v))));
    }
    return same == 0xF;
}

void __fastcall hk_Keep(Image* to, Image* from, int res)
{
    const size_t texels = size_t(res) * res;
    if (!g_on || g_verify || _ReturnAddress() != At(kKeepLight) || size_t(from->end - from->begin) != texels * 16) return o_Keep(to, from, res);
    const auto release = reinterpret_cast<void(__fastcall*)(void*)>(At(kDelete));
    const bool half = to->begin && size_t(to->end - to->begin) == texels * 8;
    Byte* image = half ? to->begin : static_cast<Byte*>(reinterpret_cast<void*(__fastcall*)(size_t)>(At(kNew))(texels * 8));
    if (ToHalf(reinterpret_cast<const float*>(from->begin), texels, image))
    {
        if (!half && to->begin) release(to->begin);
        *to = { image, image + texels * 8, image + texels * 8 }; ++g_images; g_saved += half ? 0 : texels * 8;
        return;                            // the caller frees its copy
    }
    release(image); ++g_whole;
    if (half) *to = {};
    o_Keep(to, from, res);
}

float* __fastcall hk_Sample(float* out, const Image* images, int face, float u, float v, float mip)
{
    if (g_verify)                          // nothing is kept in 16 bits: both read the same image
    {
        float mine[3]; o_Sample(out, images, face, u, v, mip);
        br::bakegather::Sample(reinterpret_cast<const Byte*>(images), uint32_t(face), u, v, mip, mine);
        ++g_compared; if (memcmp(mine, out, sizeof mine)) ++g_different;
        return out;
    }
    br::bakegather::Sample(reinterpret_cast<const Byte*>(images), uint32_t(face), u, v, mip, out);
    return out;
}

void __fastcall hk_Table(void* probe, const Image* faces)
{
    const size_t texels = 256 * 256; Image whole[6]; std::vector<float> all;
    memcpy(whole, faces, sizeof whole);
    for (int f = 0; f < 6; ++f) if (size_t(faces[f].end - faces[f].begin) == texels * 8)
    {
        if (all.empty()) all.resize(6 * texels * 4);
        float* to = all.data() + f * texels * 4;
        for (size_t i = 0; i < texels; ++i) _mm_storeu_ps(to + 4 * i, _mm_cvtph_ps(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(faces[f].begin + 8 * i))));
        whole[f] = { reinterpret_cast<Byte*>(to), reinterpret_cast<Byte*>(to + texels * 4), reinterpret_cast<Byte*>(to + texels * 4) };
    }
    o_Table(probe, whole);
}
}

void Unshare(void* probe) { if (g_known) Apart(reinterpret_cast<Image*>(static_cast<Byte*>(probe) + kDepthAt)); }

// Radiant goes on without the hooks: every probe gets its own depth pictures and 32-bit light images back.
void Shutdown()
{
    if (!g_known) return;
    const bool half = g_on && !g_verify;
    g_share = false; g_on = false;
    const auto make = reinterpret_cast<void*(__fastcall*)(size_t)>(At(kNew)); const auto release = reinterpret_cast<void(__fastcall*)(void*)>(At(kDelete));
    std::lock_guard<std::mutex> l(g_probeLock); size_t depths = 0, lights = 0;
    for (Byte* p : g_probes)
    {
        Image* depth = reinterpret_cast<Image*>(p + kDepthAt);
        for (int f = 0; f < 6; ++f)
        {
            const Image& a = depth[f]; Image& b = depth[f + kFar];
            if (!a.begin || a.begin != b.begin) continue;
            const size_t size = a.end - a.begin; Byte* c = static_cast<Byte*>(make(size));
            if (c) { memcpy(c, a.begin, size); b = { c, c + size, c + size }; ++depths; } else b = {};
        }
        if (half) for (int size = 0; size < 9; ++size) for (int f = 0; f < 6; ++f)
        {
            Image& i = reinterpret_cast<Image*>(p + kLightAt)[6 * size + f]; const size_t texels = size_t(256 >> size) * (256 >> size);
            if (!i.begin || size_t(i.end - i.begin) != texels * 8) continue;
            Byte* c = static_cast<Byte*>(make(texels * 16));
            if (c) for (size_t t = 0; t < texels; ++t) _mm_storeu_ps(reinterpret_cast<float*>(c) + 4 * t, _mm_cvtph_ps(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(i.begin + 8 * t))));
            release(i.begin); i = {}; if (c) { i = { c, c + texels * 16, c + texels * 16 }; ++lights; }
        }
    }
    if (g_env.log) g_env.log(("bake: " + std::to_string(g_probes.size()) + " probes given back, " + std::to_string(lights) + " light images and " + std::to_string(depths) + " depth pictures").c_str());
    g_probes.clear(); g_known = false;
}

std::string Status()
{
    if (g_verify) return "light images: " + std::to_string(g_compared.load()) + " lookups compared with Radiant's, " + std::to_string(g_different.load()) + " different";
    return std::string("light images ") + (g_on ? "in 16 bits (" + std::to_string(g_images.load()) + " kept, " + std::to_string(g_whole.load()) + " left in 32 bits, " + std::to_string(g_saved.load() >> 20) + " MB saved)" : "in 32 bits") + ", " + std::to_string(g_shared.load() >> 20) + " MB of depth pictures held once";
}

void Setup(const br::bakeguide::Env& env)
{
    g_env = env;
    auto hook = [&](uintptr_t at, auto detour, auto original) { return env.detour(At(at), reinterpret_cast<void*>(detour), reinterpret_cast<void**>(original)); };
    const std::string key = env.get ? env.get("half_images", "1") : "1";
    const bool share = !env.get || env.get("share_depth", "1") != "0";
    if (share || key != "0")
    {
        bool same = env.detour != nullptr;
        for (auto& c : kDepthCode) same = same && !memcmp(At(c.at), c.code, sizeof c.code);
        // The two that free them first.
        g_known = same && hook(kProbeEnd, &hk_ProbeEnd, &o_ProbeEnd) && hook(kDepthClear, &hk_DepthClear, &o_DepthClear) && hook(kDepth, &hk_Depth, &o_Depth);
        g_share = g_known && share;
        if (!g_known && env.log) env.log("bake: share_depth unavailable (code or detours)");
    }
    if (key == "0" || !g_known) return;
    g_verify = key == "verify";
    int id[4]; __cpuid(id, 1);
    bool known = (id[2] >> 29 & 1) && (id[2] >> 27 & 1) && (_xgetbv(0) & 6) == 6;   // F16C, and AVX state kept by Windows
    for (auto& c : kCode) known = known && !memcmp(At(c.at), c.code, sizeof c.code);
    // The readers first: nothing is kept in 16 bits before they know the format.
    if (known && hook(kSample, &hk_Sample, &o_Sample) && hook(kTable, &hk_Table, &o_Table)) { g_on = true; g_on = hook(kKeep, &hk_Keep, &o_Keep); }
    if (env.log) env.log(g_on ? "bake: light images kept in 16 bits" : "bake: half_images unavailable (code, processor or detours)");
}
}
