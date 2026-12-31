// Camo renderer, see camopreview.h. After APE's gbuffer pass the camo's textures are blended into the gbuffer, after its
// forward pass emissive and transparent camo materials are drawn with their own technique and cut out by the camo mask.
#include "modtools_plugin.hpp"
#include "camopreview.h"
#include "texstream.h"
#include <windows.h>
#include <d3d11.h>
#include <intrin.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

namespace ba::camopreview
{
namespace
{
    // IDA addresses (base 0x140000000), rebased through ApeAddress
    const uintptr_t kStage = 0x140561D40;       // (int stage, uint tech): draws one of the camera's surface lists
    const uintptr_t kDrawSurfs = 0x14058E780;   // (GfxDrawSurf** list, uint count, uint tech)
    const uintptr_t kBind = 0x140605EA0;        // (Material*, int vertex type, int tech): shaders, states and arguments
    const uintptr_t kLists = 0x141324BA0;       // 10 x 32 bytes: int count, +8 GfxDrawSurf** list
    const uintptr_t kTechnique = 0x1418ABDF8;   // the technique the last bind left current, null for none
    const uintptr_t kContext = 0x141313200;     // ID3D11DeviceContext*
    const uintptr_t kMaterial = 0x140451290;    // (shared_ptr<Material>* out, std::string* name, uint kind, uint flag)
    const uintptr_t kImage = 0x1403E84D0;       // (shared_ptr<Image>* out, std::string* name, int deferred): 1 makes an empty image

    const int kStages = 10, kTechGbuffer = 1, kTechLit = 2;
    const size_t kMatTechset = 336, kTechsetTech = 48, kTechVs = 48, kShaderD3d = 232, kImageSrv = 88;

    using StageFn = int64_t (*)(int stage, unsigned tech);
    using DrawFn = int64_t (*)(void** surfs, unsigned count, unsigned tech);
    using BindFn = void (*)(void* material, int vertexType, int tech);
    using MaterialFn = void* (*)(void* out, void* name, unsigned kind, unsigned flag);
    using ImageFn = void* (*)(void* out, void* name, int flag);
    using CompileFn = HRESULT (WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const void*, void*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);

    StageFn g_origStage = nullptr;
    BindFn g_origBind = nullptr;
    DrawFn g_draw = nullptr;
    MaterialFn g_loadMaterial = nullptr;
    ImageFn g_loadImage = nullptr;
    uint8_t* g_lists = nullptr;
    void** g_technique = nullptr;
    ID3D11DeviceContext** g_context = nullptr;
    CompileFn g_compile = nullptr;
    bool g_hookTried = false, g_hooked = false, g_broken = false;

    void* Ape(uintptr_t ida) { return rp::Ape() ? rp::Ape()->ApeAddress(rp::self, ida) : nullptr; }
    template <class T> void Rel(T*& p) { if (p) { p->Release(); p = nullptr; } }
    std::string Lower(std::string s) { for (char& c : s) c = char(tolower(static_cast<unsigned char>(c))); return s; }

    std::vector<std::string> g_told;
    void Say(const std::string& text)
    {
        if (std::find(g_told.begin(), g_told.end(), text) != g_told.end()) return;
        g_told.push_back(text);
        rp::Log("camopreview: %s", text.c_str());
        if (rp::Ape()) rp::Ape()->Print(rp::self, ("Camo preview: " + text).c_str());
    }

    // ---- APE's objects: MSVC std::string arguments and shared_ptr results ----
    struct MsvcStr { union { char buf[16]; const char* ptr; }; size_t size, cap; };
    MsvcStr Str(const std::string& s)
    {
        MsvcStr m; memset(&m, 0, sizeof m);
        m.size = s.size();
        if (m.size < 16) { memcpy(m.buf, s.c_str(), m.size); m.cap = 15; } else { m.ptr = s.c_str(); m.cap = m.size; }
        return m;
    }
    struct Shared { uint8_t* obj = nullptr; long* ref = nullptr; };   // MSVC shared_ptr: object, count block (+8 uses, +12 weaks)
    void Release(Shared& s)
    {
        long* r = s.ref;
        s = Shared{};
        __try
        {
            if (!r || _InterlockedDecrement(r + 2)) return;
            void (***vt)(void*) = reinterpret_cast<void (***)(void*)>(r);
            (*vt)[0](r);
            if (!_InterlockedDecrement(r + 3)) (*vt)[1](r);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    bool ImageSafe(Shared* out, MsvcStr* name)
    {
        __try { g_loadImage(out, name, 0); return out->obj != nullptr; }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }
    bool MaterialSafe(Shared* out, MsvcStr* name)
    {
        __try { g_loadMaterial(out, name, 2, 0); return out->obj != nullptr; }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }
    const char* MaterialNameSafe(const uint8_t* m)
    {
        __try
        {
            const size_t size = *reinterpret_cast<const size_t*>(m + 16), cap = *reinterpret_cast<const size_t*>(m + 24);
            if (!size || size > 512) return nullptr;
            const char* c = cap >= 16 ? *reinterpret_cast<const char* const*>(m) : reinterpret_cast<const char*>(m);
            return c[size] ? nullptr : c;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
    }
    uint8_t* Technique(uint8_t* material, int tech)
    {
        __try
        {
            uint8_t* set = *reinterpret_cast<uint8_t**>(material + kMatTechset);
            return set ? *reinterpret_cast<uint8_t**>(set + kTechsetTech + 16 * size_t(tech)) : nullptr;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
    }

    // ---- the parts ----
    enum Slot { kMask, kColor, kSpec, kGloss, kNormal, kAo, kDetail, kBodyNormal, kBodyGloss, kGb0, kGb1, kGb2, kScene, kSlots };
    const UINT kFirstSlot = 64, kSampler = 12, kCb = 12;   // above everything APE binds
    struct LiveBase { Shared mask, normal, gloss; };
    struct Live
    {
        Part part;
        Shared maps[6];                                   // colour, spec, gloss, normal, ao, detail
        Shared material;                                  // forward parts: APE's material
        std::unordered_map<std::string, LiveBase> bases;  // lower-case material name
        unsigned drawn = 0;
    };
    std::vector<Live> g_parts;
    bool g_any = false;

    Shared Image(const std::string& name)
    {
        Shared s;
        if (name.empty()) return s;
        MsvcStr m = Str(name);
        if (!ImageSafe(&s, &m)) Say("image '" + name + "' did not load");
        return s;
    }
    ID3D11ShaderResourceView* Srv(const Shared& s) { return s.obj ? *reinterpret_cast<ID3D11ShaderResourceView**>(s.obj + kImageSrv) : nullptr; }

    void Drop(std::vector<Live>& parts)
    {
        for (Live& l : parts)
        {
            for (Shared& s : l.maps) Release(s);
            Release(l.material);
            for (auto& [k, b] : l.bases) { Release(b.mask); Release(b.normal); Release(b.gloss); }
        }
        parts.clear();
    }

    // ---- shaders, one set per vertex shader output layout ----
    struct Elem { std::string name; UINT index, sys, type, reg, mask; };
    struct Shaders { ID3D11PixelShader* gbuffer = nullptr; ID3D11PixelShader* restore = nullptr; ID3D11GeometryShader* uv = nullptr; };
    std::unordered_map<std::string, Shaders> g_byLayout;            // signature text -> shaders
    std::unordered_map<void*, const Shaders*> g_byVs;               // D3D vertex shader -> shaders
    std::string g_shaderNote;

    std::vector<Elem> Signature(const uint8_t* dxbc, size_t size, const char* chunk)
    {
        std::vector<Elem> out;
        auto u32 = [&](size_t at) { uint32_t v = 0; if (at + 4 <= size) memcpy(&v, dxbc + at, 4); return v; };
        const uint32_t chunks = u32(28);
        for (uint32_t c = 0; c < chunks && c < 32; ++c)
        {
            const size_t at = u32(32 + 4 * size_t(c));
            if (at + 16 > size || memcmp(dxbc + at, chunk, 4)) continue;
            const size_t data = at + 8;
            const uint32_t n = u32(data);
            for (uint32_t i = 0; i < n && i < 32; ++i)
            {
                const size_t e = data + 8 + 24 * size_t(i);
                const size_t name = data + u32(e);
                if (name >= size) return {};
                out.push_back({reinterpret_cast<const char*>(dxbc + name), u32(e + 4), u32(e + 8), u32(e + 12), u32(e + 16), u32(e + 20) & 0xFF});
            }
            break;
        }
        auto first = [](UINT m) { for (UINT i = 0; i < 4; ++i) if (m >> i & 1) return i; return 4u; };
        std::sort(out.begin(), out.end(), [&](const Elem& a, const Elem& b) { return a.reg != b.reg ? a.reg < b.reg : first(a.mask) < first(b.mask); });
        return out;
    }

    const uint8_t* DxbcAt(const uint8_t* p, size_t& size)
    {
        __try
        {
            if (reinterpret_cast<uintptr_t>(p) < 0x10000 || (reinterpret_cast<uintptr_t>(p) & 3) || memcmp(p, "DXBC", 4)) return nullptr;
            size = *reinterpret_cast<const uint32_t*>(p + 24);
            return size > 64 && size < (1u << 20) ? p : nullptr;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
    }
    // the compiled code APE keeps with a shader
    const uint8_t* Microcode(const uint8_t* shader, size_t& size)
    {
        for (size_t at = 0; at < 320; at += 8)
        {
            const uint8_t* p = nullptr;
            __try { p = *reinterpret_cast<const uint8_t* const*>(shader + at); }
            __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
            if (const uint8_t* code = DxbcAt(p, size)) return code;
        }
        return nullptr;
    }

    const char kCommon[] = R"(
cbuffer Camo : register(b12)
{
    float4 row0, row1;      // camo uv = rows * (u, v, 1)
    float4 detail;          // height, scale u, scale v, on
    float4 blend;           // body normal amount, camo gloss amount, body normal on, body gloss on
    float4 range;           // gloss min, gloss max, normal height, mask on
};
Texture2D tMask : register(t64); Texture2D tColor : register(t65); Texture2D tSpec : register(t66); Texture2D tGloss : register(t67);
Texture2D tNormal : register(t68); Texture2D tAo : register(t69); Texture2D tDetail : register(t70);
Texture2D tBodyNormal : register(t71); Texture2D tBodyGloss : register(t72);
Texture2D g0 : register(t73); Texture2D g1 : register(t74); Texture2D g2 : register(t75); Texture2D tScene : register(t76);
SamplerState smp : register(s12);
float2 CamoUv(float2 uv) { return float2(dot(row0.xyz, float3(uv, 1)), dot(row1.xyz, float3(uv, 1))); }
float Mask(float2 uv) { return range.w > 0 ? saturate(tMask.Sample(smp, uv).r) : 1; }
)";

    // Normal maps hold xy in 0..1 (255 = 1.992 - 1) and a roughness term in z.
    // The gbuffer keeps a normal as an axis index (o1.w * 3) and an octahedral style xy in that axis's frame.
    const char kGbuffer[] = R"(
void main(PI i, bool front : SV_IsFrontFace, out float4 o0 : SV_Target0, out float4 o1 : SV_Target1, out float4 o2 : SV_Target2)
{
    float2 uv = i.UV;
    float m = Mask(uv);
    if (m <= 0) discard;
    float2 cuv = CamoUv(uv);
    int3 at = int3(i.POS.xy, 0);
    float4 b0 = g0.Load(at), b1 = g1.Load(at), b2 = g2.Load(at);
    float4 color = tColor.Sample(smp, cuv);
    float3 spec = tSpec.Sample(smp, cuv).rgb;
    float gloss = tGloss.Sample(smp, cuv).r, ao = tAo.Sample(smp, cuv).r;
    if (blend.w > 0) gloss = lerp(tBodyGloss.Sample(smp, uv).r, gloss, blend.y);
    gloss = saturate(lerp(range.x, range.y, gloss) / 17);
    float3 t = tNormal.Sample(smp, cuv).xyz;
    t = (t - float3(0.5, 0.5, 0)) * range.z + float3(0.5, 0.5, 0);
    float3 n; n.xy = t.xy * 1.9921875 - 1; n.z = sqrt(max(1 - dot(n.xy, n.xy), 0));
    float rough = min(t.z * t.z / 3, 1);
    if (detail.w > 0)
    {
        float3 d = tDetail.Sample(smp, cuv * detail.yz).xyz;
        n = normalize(float3(n.xy + (d.xy * 1.9921875 - 1) * detail.x, n.z));
        rough += min(d.z * d.z / 3, 1) * detail.x;
    }
    if (blend.z > 0)
    {
        float3 b = tBodyNormal.Sample(smp, uv).xyz;
        float2 bn = b.xy * 1.9921875 - 1;
        n = normalize(float3(n.xy * blend.x + bn, sqrt(max(1 - dot(bn, bn), 0))));
        rough = rough * blend.x + min(b.z * b.z / 3, 1);
    }
    gloss = saturate(-log2(exp2(-17 * gloss) + rough) / 17);
    float side = front ? 1 : -1;
    float3 w = normalize((normalize(i.TAN) * n.x + normalize(i.BIN) * n.y + normalize(i.NRM) * n.z) * side);
    uint axis = uint(b1.w * 3 + 0.5);
    if (axis == 1) w *= float3(1, -1, -1); else if (axis == 2) w *= float3(-1, 1, -1); else if (axis == 3) w *= float3(-1, -1, 1);
    float3 f = float3(w.x + w.z - 2 * w.y, w.z - w.x, w.x + w.y + w.z) * float3(0.408248, 0.707107, 0.577350);
    float2 enc = f.xy / sqrt(abs(f.z) + 1) * 0.588235 + 0.5;
    float glossOut = gloss * 0.497556 + (b1.z >= 0.5 ? 0.5 : 0.001466);
    float mid = spec.z + (spec.x - spec.z) * 0.5, y = mid + (spec.y - mid) * 0.5;
    uint2 px = uint2(i.POS.xy) & 1;
    float2 s = float2(y, (px.x == px.y ? spec.x - spec.z : spec.y - mid) * 0.5 + 0.5);
    float a = m * color.a;
    o0 = float4(lerp(b0.rgb, color.rgb, a), b0.a);
    o1 = float4(lerp(b1.rgb, float3(enc, glossOut), a), b1.w);
    o2 = float4(lerp(b2.rgb, float3(s, ao), a), b2.w);
}
)";

    // Puts back the scene where the mask leaves the camo out.
    const char kRestore[] = R"(
float4 main(PI i) : SV_Target0
{
    float m = Mask(i.UV);
    if (m >= 1) discard;
    return float4(tScene.Load(int3(i.POS.xy, 0)).rgb, 1 - m);
}
)";

    // Moves the texture coordinate into camo space between APE's vertex and pixel shader.
    const char kUv[] = R"(
[maxvertexcount(3)] void main(triangle PI v[3], inout TriangleStream<PI> s)
{
    for (int k = 0; k < 3; ++k) { PI o = v[k]; o.UV = CamoUv(v[k].UV); s.Append(o); }
}
)";

    // The shader input that takes the vertex shader's output register for register. Integers are never interpolated, and
    // the compiler packs only values of one interpolation into a register.
    std::string InputStruct(const std::vector<Elem>& sig, bool& surface)
    {
        std::string s = "struct PI {\n";
        std::string names;
        bool uv = false, pos = false, nrm = false, tan = false, bin = false;
        for (size_t i = 0; i < sig.size(); ++i)
        {
            const Elem& e = sig[i];
            const bool flat = std::any_of(sig.begin(), sig.end(), [&](const Elem& o) { return o.reg == e.reg && o.type != 3; });
            int n = 0;
            for (UINT b = 0; b < 4; ++b) n += e.mask >> b & 1;
            const std::string sem = Lower(e.name), var = "v" + std::to_string(i);
            const char* type = e.type == 1 ? "uint" : e.type == 2 ? "int" : "float";
            s += std::string(flat ? "nointerpolation " : "") + type + (n > 1 ? std::to_string(n) : "") + " " + var + " : " + e.name + (e.sys ? "" : std::to_string(e.index)) + ";\n";
            const char* is = nullptr;
            if (e.sys == 1) { is = "POS"; pos = true; }
            else if (sem == "texcoord" && e.index == 0 && n >= 2) { is = "UV"; uv = true; }
            else if (sem == "texcoord" && e.index == 1 && n == 3) { is = "NRM"; nrm = true; }
            else if (sem == "texcoord" && e.index == 2 && n == 3) { is = "TAN"; tan = true; }
            else if (sem == "texcoord" && e.index == 3 && n == 3) { is = "BIN"; bin = true; }
            if (is) names += std::string("#define ") + is + " " + var + (sem == "texcoord" && e.index == 0 && n > 2 ? ".xy" : "") + "\n";
        }
        surface = pos && uv && nrm && tan && bin;
        return pos && uv ? s + "};\n" + names : std::string();
    }

    ID3DBlob* Compile(const std::string& src, const char* target, const char* what)
    {
        ID3DBlob *code = nullptr, *err = nullptr;
        if (FAILED(g_compile(src.data(), src.size(), what, nullptr, nullptr, "main", target, 0, 0, &code, &err)))
        {
            rp::Log("camopreview: %s: %s", what, err ? static_cast<const char*>(err->GetBufferPointer()) : "?");
            Rel(code);
        }
        Rel(err);
        return code;
    }

    // each input of our shader sits in the register the vertex shader writes
    bool SameRegisters(ID3DBlob* blob, const std::vector<Elem>& vs, const char* what)
    {
        for (const Elem& in : Signature(static_cast<const uint8_t*>(blob->GetBufferPointer()), blob->GetBufferSize(), "ISGN"))
        {
            if (in.sys > 1) continue;
            bool ok = false;
            for (const Elem& out : vs) ok = ok || (!_stricmp(in.name.c_str(), out.name.c_str()) && in.index == out.index && in.reg == out.reg && in.mask == out.mask);
            if (!ok) { rp::Log("camopreview: %s: %s%u does not line up with the vertex shader", what, in.name.c_str(), in.index); return false; }
        }
        return true;
    }

    const Shaders* ShadersFor(ID3D11Device* dev, uint8_t* technique)
    {
        uint8_t* shader = nullptr;
        void* vs = nullptr;
        __try
        {
            shader = *reinterpret_cast<uint8_t**>(technique + kTechVs);
            vs = shader ? *reinterpret_cast<void**>(shader + kShaderD3d) : nullptr;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
        if (!vs) return nullptr;
        struct Make
        {
            static const Shaders* Do(ID3D11Device* dev, uint8_t* shader, void* vs)
            {
                const auto it = g_byVs.find(vs);
                if (it != g_byVs.end()) return it->second;
                size_t size = 0;
                const uint8_t* code = Microcode(shader, size);
                if (!code) { g_shaderNote = "no compiled code with the vertex shader"; g_byVs[vs] = nullptr; return nullptr; }
                const std::vector<Elem> sig = Signature(code, size, "OSGN");
                bool surface = false;
                const std::string in = InputStruct(sig, surface);
                if (in.empty()) { g_shaderNote = "vertex shader without position or texcoord 0"; g_byVs[vs] = nullptr; return nullptr; }
                std::string key;
                for (const Elem& e : sig) key += e.name + std::to_string(e.index) + ":" + std::to_string(e.reg) + "." + std::to_string(e.mask) + " ";
                const auto known = g_byLayout.find(key);
                if (known != g_byLayout.end()) return g_byVs[vs] = &known->second;
                Shaders sh;
                const std::string head = in + kCommon;
                if (surface)
                    if (ID3DBlob* b = Compile(head + kGbuffer, "ps_5_0", "gbuffer camo"))
                    {
                        if (SameRegisters(b, sig, "gbuffer camo")) dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &sh.gbuffer);
                        b->Release();
                    }
                if (ID3DBlob* b = Compile(head + kRestore, "ps_5_0", "camo mask"))
                {
                    if (SameRegisters(b, sig, "camo mask")) dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &sh.restore);
                    b->Release();
                }
                if (ID3DBlob* b = Compile(head + kUv, "gs_5_0", "camo uv"))
                {
                    if (SameRegisters(b, sig, "camo uv")) dev->CreateGeometryShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &sh.uv);
                    b->Release();
                }
                return g_byVs[vs] = &g_byLayout.emplace(key, sh).first->second;
            }
        };
        return Make::Do(dev, shader, vs);
    }

    // ---- GPU objects ----
    struct Constants { float row0[4], row1[4], detail[4], blend[4], range[4]; };
    struct Copy { ID3D11Texture2D* tex = nullptr; ID3D11ShaderResourceView* srv = nullptr; UINT w = 0, h = 0; DXGI_FORMAT texFmt{}, fmt{}; };
    struct Gpu
    {
        ID3D11Device* dev = nullptr;
        ID3D11Buffer* cb = nullptr;
        ID3D11SamplerState* sampler = nullptr;
        ID3D11BlendState *opaque = nullptr, *lerp = nullptr;
        ID3D11DepthStencilState *equal = nullptr, *front = nullptr;
        Copy copies[4];                                             // three gbuffer targets, the scene colour
        std::unordered_map<ID3D11RasterizerState*, ID3D11RasterizerState*> biased;
        bool ok = false;
    } g_gpu;

    void ReleaseGpu()
    {
        for (auto& [k, s] : g_byLayout) { Rel(s.gbuffer); Rel(s.restore); Rel(s.uv); }
        g_byLayout.clear(); g_byVs.clear();
        for (Copy& c : g_gpu.copies) { Rel(c.srv); Rel(c.tex); }
        for (auto& [k, r] : g_gpu.biased) { Rel(r); if (k) k->Release(); }
        Rel(g_gpu.cb); Rel(g_gpu.sampler); Rel(g_gpu.opaque); Rel(g_gpu.lerp); Rel(g_gpu.equal); Rel(g_gpu.front);
        g_gpu = Gpu{};
    }

    bool SetupGpu(ID3D11DeviceContext* ctx)
    {
        ID3D11Device* dev = nullptr;
        ctx->GetDevice(&dev);
        if (!dev) return false;
        dev->Release();
        if (g_gpu.dev == dev) return g_gpu.ok;
        ReleaseGpu();
        g_gpu.dev = dev;
        D3D11_BUFFER_DESC b{}; b.ByteWidth = sizeof(Constants); b.Usage = D3D11_USAGE_DEFAULT; b.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        dev->CreateBuffer(&b, nullptr, &g_gpu.cb);
        D3D11_SAMPLER_DESC s{}; s.Filter = D3D11_FILTER_ANISOTROPIC; s.MaxAnisotropy = 4; s.AddressU = s.AddressV = s.AddressW = D3D11_TEXTURE_ADDRESS_WRAP; s.MaxLOD = D3D11_FLOAT32_MAX;
        dev->CreateSamplerState(&s, &g_gpu.sampler);
        D3D11_BLEND_DESC bd{};
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        dev->CreateBlendState(&bd, &g_gpu.opaque);
        D3D11_RENDER_TARGET_BLEND_DESC& t = bd.RenderTarget[0];
        t.BlendEnable = TRUE; t.SrcBlend = D3D11_BLEND_SRC_ALPHA; t.DestBlend = D3D11_BLEND_INV_SRC_ALPHA; t.BlendOp = D3D11_BLEND_OP_ADD;
        t.SrcBlendAlpha = D3D11_BLEND_ZERO; t.DestBlendAlpha = D3D11_BLEND_ONE; t.BlendOpAlpha = D3D11_BLEND_OP_ADD;
        t.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
        dev->CreateBlendState(&bd, &g_gpu.lerp);
        // APE's depth is reversed, nearer is greater
        D3D11_DEPTH_STENCIL_DESC d{}; d.DepthEnable = TRUE; d.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO; d.DepthFunc = D3D11_COMPARISON_EQUAL;
        dev->CreateDepthStencilState(&d, &g_gpu.equal);
        d.DepthFunc = D3D11_COMPARISON_GREATER_EQUAL;
        dev->CreateDepthStencilState(&d, &g_gpu.front);
        g_gpu.ok = g_gpu.cb && g_gpu.sampler && g_gpu.opaque && g_gpu.lerp && g_gpu.equal && g_gpu.front;
        if (!g_gpu.ok) rp::Log("camopreview: GPU objects failed");
        return g_gpu.ok;
    }

    // the technique's rasterizer state, moved a little to the viewer: the lit and gbuffer vertex shaders round differently
    ID3D11RasterizerState* Biased(ID3D11RasterizerState* native)
    {
        const auto it = g_gpu.biased.find(native);
        if (it != g_gpu.biased.end()) return it->second;
        D3D11_RASTERIZER_DESC d{};
        if (native) { native->GetDesc(&d); native->AddRef(); }
        else { d.FillMode = D3D11_FILL_SOLID; d.CullMode = D3D11_CULL_BACK; d.DepthClipEnable = TRUE; }
        d.DepthBias = 32; d.DepthBiasClamp = 0; d.SlopeScaledDepthBias = 0.25f;
        ID3D11RasterizerState* r = nullptr;
        g_gpu.dev->CreateRasterizerState(&d, &r);
        return g_gpu.biased[native] = r;
    }

    bool CopyTarget(ID3D11DeviceContext* ctx, ID3D11RenderTargetView* rtv, Copy& c)
    {
        ID3D11Resource* res = nullptr; rtv->GetResource(&res);
        ID3D11Texture2D* tex = nullptr;
        if (res) { res->QueryInterface(IID_PPV_ARGS(&tex)); res->Release(); }
        if (!tex) return false;
        D3D11_TEXTURE2D_DESC td{}; tex->GetDesc(&td);
        D3D11_RENDER_TARGET_VIEW_DESC rd{}; rtv->GetDesc(&rd);
        bool ok = td.SampleDesc.Count == 1 && td.ArraySize == 1;
        if (ok && (!c.tex || c.w != td.Width || c.h != td.Height || c.texFmt != td.Format || c.fmt != rd.Format))
        {
            Rel(c.srv); Rel(c.tex);
            D3D11_TEXTURE2D_DESC sd = td;
            sd.MipLevels = 1; sd.Usage = D3D11_USAGE_DEFAULT; sd.BindFlags = D3D11_BIND_SHADER_RESOURCE; sd.CPUAccessFlags = 0; sd.MiscFlags = 0;
            D3D11_SHADER_RESOURCE_VIEW_DESC vd{}; vd.Format = rd.Format; vd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; vd.Texture2D.MipLevels = 1;
            if (SUCCEEDED(g_gpu.dev->CreateTexture2D(&sd, nullptr, &c.tex))) g_gpu.dev->CreateShaderResourceView(c.tex, &vd, &c.srv);
            c.w = td.Width; c.h = td.Height; c.texFmt = td.Format; c.fmt = rd.Format;
        }
        ok = ok && c.srv;
        if (ok) ctx->CopySubresourceRegion(c.tex, 0, 0, 0, 0, tex, rd.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2D ? rd.Texture2D.MipSlice : 0, nullptr);
        tex->Release();
        return ok;
    }

    // ---- drawing: APE's own surface draw with parts of the bound state replaced ----
    enum class Mode { off, gbuffer, forward, restore } g_mode = Mode::off;
    Live* g_cur = nullptr;
    unsigned g_unbound = 0;

    // the native state under ours, put back before APE binds again (it skips what its cache says is bound)
    struct Saved
    {
        bool on = false;
        ID3D11PixelShader* ps = nullptr; ID3D11GeometryShader* gs = nullptr; ID3D11BlendState* blend = nullptr; float factor[4] = {}; UINT sampleMask = 0;
        ID3D11DepthStencilState* depth = nullptr; UINT stencil = 0; ID3D11RasterizerState* raster = nullptr;
    } g_saved;
    void Restore()
    {
        if (!g_saved.on) return;
        ID3D11DeviceContext* ctx = *g_context;
        ctx->PSSetShader(g_saved.ps, nullptr, 0);
        ctx->GSSetShader(g_saved.gs, nullptr, 0);
        ctx->OMSetBlendState(g_saved.blend, g_saved.factor, g_saved.sampleMask);
        ctx->OMSetDepthStencilState(g_saved.depth, g_saved.stencil);
        ctx->RSSetState(g_saved.raster);
        Rel(g_saved.ps); Rel(g_saved.gs); Rel(g_saved.blend); Rel(g_saved.depth); Rel(g_saved.raster);
        g_saved.on = false;
    }
    void Save()
    {
        ID3D11DeviceContext* ctx = *g_context;
        ctx->PSGetShader(&g_saved.ps, nullptr, nullptr);
        ctx->GSGetShader(&g_saved.gs, nullptr, nullptr);
        ctx->OMGetBlendState(&g_saved.blend, g_saved.factor, &g_saved.sampleMask);
        ctx->OMGetDepthStencilState(&g_saved.depth, &g_saved.stencil);
        ctx->RSGetState(&g_saved.raster);
        g_saved.on = true;
    }

    Constants ConstantsOf(const Part& p, const LiveBase* base, bool detail)
    {
        // uv + trans + half, scaled, turned, minus half
        const float a = p.rotation * 6.2831853f, s = sinf(a), c = cosf(a), tx = p.transX + 0.5f, ty = p.transY + 0.5f;
        Constants k{};
        k.row0[0] = c * p.scaleX; k.row0[1] = -s * p.scaleY; k.row0[2] = k.row0[0] * tx + k.row0[1] * ty - 0.5f;
        k.row1[0] = s * p.scaleX; k.row1[1] = c * p.scaleY; k.row1[2] = k.row1[0] * tx + k.row1[1] * ty - 0.5f;
        k.detail[0] = p.detailHeight; k.detail[1] = p.detailScaleX; k.detail[2] = p.detailScaleY; k.detail[3] = detail ? 1.0f : 0.0f;
        k.blend[0] = p.normalAmount; k.blend[1] = p.glossBlend;
        k.blend[2] = p.useNormal && base && Srv(base->normal) ? 1.0f : 0.0f;
        k.blend[3] = p.useGloss && base && Srv(base->gloss) ? 1.0f : 0.0f;
        k.range[0] = p.glossMin; k.range[1] = p.glossMax; k.range[2] = p.normalHeight; k.range[3] = base && Srv(base->mask) ? 1.0f : 0.0f;
        return k;
    }

    // after APE bound a material for one of our draws, an incomplete override draws nothing
    void Override(void* material)
    {
        ID3D11DeviceContext* ctx = *g_context;
        uint8_t* technique = static_cast<uint8_t*>(*g_technique);
        if (!technique || !g_cur) return;
        const Shaders* sh = ShadersFor(g_gpu.dev, technique);
        const LiveBase* base = nullptr;
        if (g_mode != Mode::forward)
        {
            const char* name = MaterialNameSafe(static_cast<const uint8_t*>(material));
            const auto it = name ? g_cur->bases.find(Lower(name)) : g_cur->bases.end();
            if (it != g_cur->bases.end()) base = &it->second;
        }
        Save();
        const float zero[4] = {};
        const bool ok = sh && (g_mode == Mode::gbuffer ? sh->gbuffer && base : g_mode == Mode::restore ? sh->restore && base : sh->uv != nullptr);
        if (!ok)
        {
            ++g_unbound;
            *g_technique = nullptr;      // APE's draw loop skips a batch without a technique
            return;
        }
        const Constants k = ConstantsOf(g_cur->part, base, Srv(g_cur->maps[5]) != nullptr);
        ctx->UpdateSubresource(g_gpu.cb, 0, nullptr, &k, 0, 0);
        if (g_mode == Mode::forward)
        {
            ctx->GSSetShader(sh->uv, nullptr, 0);
            ctx->GSSetConstantBuffers(kCb, 1, &g_gpu.cb);
            ctx->OMSetDepthStencilState(g_gpu.front, 0);
            ctx->RSSetState(Biased(g_saved.raster));
            return;
        }
        ID3D11ShaderResourceView* srv[kSlots] = {};
        srv[kMask] = Srv(base->mask);
        ctx->PSSetConstantBuffers(kCb, 1, &g_gpu.cb);
        ctx->PSSetSamplers(kSampler, 1, &g_gpu.sampler);
        if (g_mode == Mode::gbuffer)
        {
            for (int i = 0; i < 6; ++i) srv[kColor + i] = Srv(g_cur->maps[i]);
            srv[kBodyNormal] = Srv(base->normal); srv[kBodyGloss] = Srv(base->gloss);
            for (int i = 0; i < 3; ++i) srv[kGb0 + i] = g_gpu.copies[i].srv;
            ctx->PSSetShader(sh->gbuffer, nullptr, 0);
            ctx->OMSetBlendState(g_gpu.opaque, zero, 0xFFFFFFFF);
            ctx->OMSetDepthStencilState(g_gpu.equal, 0);
        }
        else
        {
            srv[kScene] = g_gpu.copies[3].srv;
            ctx->PSSetShader(sh->restore, nullptr, 0);
            ctx->OMSetBlendState(g_gpu.lerp, zero, 0xFFFFFFFF);
            ctx->OMSetDepthStencilState(g_gpu.front, 0);
            ctx->RSSetState(Biased(g_saved.raster));
        }
        ctx->PSSetShaderResources(kFirstSlot, kSlots, srv);
    }

    void hk_Bind(void* material, int vertexType, int tech)
    {
        if (g_mode == Mode::off) { g_origBind(material, vertexType, tech); return; }
        Restore();
        g_origBind(material, vertexType, tech);
        Override(material);
    }

    // ---- the passes ----
    std::vector<void**> g_swapped;                       // surfaces that carry a camo material right now
    std::vector<void*> g_swappedFrom;
    void Unswap()
    {
        for (size_t i = 0; i < g_swapped.size(); ++i) *g_swapped[i] = g_swappedFrom[i];
        g_swapped.clear(); g_swappedFrom.clear();
    }

    void Collect(const Live& l, int stage, std::vector<void*>& out)
    {
        const uint8_t* list = g_lists + 32 * size_t(stage);
        const int n = *reinterpret_cast<const int*>(list);
        void** surfs = *reinterpret_cast<void** const*>(list + 8);
        for (int i = 0; surfs && i < n && i < 65536; ++i)
        {
            const char* name = MaterialNameSafe(static_cast<const uint8_t*>(*static_cast<void**>(surfs[i])));
            if (name && l.bases.count(Lower(name))) out.push_back(surfs[i]);
        }
    }

    void DrawWith(Live& l, Mode mode, std::vector<void*>& surfs, int tech)
    {
        if (surfs.empty()) return;
        g_cur = &l;
        g_mode = mode;
        g_draw(surfs.data(), unsigned(surfs.size()), unsigned(tech));
        Restore();
        g_mode = Mode::off;
        g_cur = nullptr;
    }

    struct Bound
    {
        ID3D11RenderTargetView* rtv[4] = {};
        ID3D11DepthStencilView* dsv = nullptr;
        Bound() { (*g_context)->OMGetRenderTargets(4, rtv, &dsv); }
        ~Bound() { for (auto*& r : rtv) Rel(r); Rel(dsv); }
    };
    void Unbind()
    {
        ID3D11ShaderResourceView* none[kSlots] = {};
        (*g_context)->PSSetShaderResources(kFirstSlot, kSlots, none);
    }

    void GbufferPass()
    {
        if (!SetupGpu(*g_context)) return;
        Bound bound;
        for (Live& l : g_parts)
        {
            if (l.part.forward) continue;
            std::vector<void*> surfs;
            Collect(l, 1, surfs);
            Collect(l, 2, surfs);
            l.drawn = unsigned(surfs.size());
            if (surfs.empty()) continue;
            bool ok = true;
            for (int i = 0; i < 3; ++i) ok = ok && bound.rtv[i] && CopyTarget(*g_context, bound.rtv[i], g_gpu.copies[i]);
            if (!ok) { g_shaderNote = "the gbuffer targets could not be copied"; return; }
            DrawWith(l, Mode::gbuffer, surfs, kTechGbuffer);
        }
        Unbind();
    }

    void ForwardPass()
    {
        if (!SetupGpu(*g_context)) return;
        Bound bound;
        for (Live& l : g_parts)
        {
            if (!l.part.forward || !l.material.obj) continue;
            std::vector<void*> deferred, lit;
            for (int s : {1, 2}) Collect(l, s, deferred);
            for (int s : {0, 3, 4}) Collect(l, s, lit);
            l.drawn = unsigned(deferred.size() + lit.size());
            if (!l.drawn) continue;
            if (!bound.rtv[0] || !CopyTarget(*g_context, bound.rtv[0], g_gpu.copies[3])) { g_shaderNote = "the scene colour could not be copied"; return; }
            std::vector<void*> all = deferred;
            all.insert(all.end(), lit.begin(), lit.end());
            for (void* s : all) { g_swapped.push_back(static_cast<void**>(s)); g_swappedFrom.push_back(*static_cast<void**>(s)); *static_cast<void**>(s) = l.material.obj; }
            DrawWith(l, Mode::forward, all, kTechLit);
            Unswap();
            DrawWith(l, Mode::restore, deferred, kTechGbuffer);
            DrawWith(l, Mode::restore, lit, kTechLit);
        }
        Unbind();
    }

    bool PassSafe(void (*pass)())
    {
        __try { pass(); return true; }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }
    int64_t hk_Stage(int stage, unsigned tech)
    {
        const int64_t r = g_origStage(stage, tech);
        if (!g_any || g_broken || g_mode != Mode::off || !*g_context) return r;
        void (*pass)() = stage == 2 && tech == kTechGbuffer ? &GbufferPass : stage == 7 && tech == kTechLit ? &ForwardPass : nullptr;
        if (pass && !PassSafe(pass))
        {
            Restore();
            Unswap();
            g_mode = Mode::off;
            g_broken = true;
            Say("the camo renderer failed, off until the plugin reloads");
        }
        return r;
    }

    bool Install()
    {
        if (g_hookTried) return g_hooked;
        g_hookTried = true;
        void *stage = Ape(kStage), *bind = Ape(kBind);
        g_draw = reinterpret_cast<DrawFn>(Ape(kDrawSurfs));
        g_loadMaterial = reinterpret_cast<MaterialFn>(Ape(kMaterial));
        g_loadImage = reinterpret_cast<ImageFn>(Ape(kImage));
        g_lists = static_cast<uint8_t*>(Ape(kLists));
        g_technique = static_cast<void**>(Ape(kTechnique));
        g_context = static_cast<ID3D11DeviceContext**>(Ape(kContext));
        HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll");
        if (!dc) dc = LoadLibraryW(L"d3dcompiler_46.dll");
        g_compile = dc ? reinterpret_cast<CompileFn>(GetProcAddress(dc, "D3DCompile")) : nullptr;
        auto starts = [](void* f) { DWORD64 b = 0; PRUNTIME_FUNCTION fn = f ? RtlLookupFunctionEntry(DWORD64(f), &b, nullptr) : nullptr; return fn && b + fn->BeginAddress == DWORD64(f); };
        const bool found = starts(stage) && starts(bind) && starts(reinterpret_cast<void*>(g_draw)) && starts(reinterpret_cast<void*>(g_loadMaterial))
                        && starts(reinterpret_cast<void*>(g_loadImage)) && g_lists && g_technique && g_context && g_compile;
        g_hooked = found && ba::texstream::HookBind(bind, reinterpret_cast<void*>(&hk_Bind), reinterpret_cast<void**>(&g_origBind))
                && rp::host->Detour(rp::self, stage, reinterpret_cast<void*>(&hk_Stage), reinterpret_cast<void**>(&g_origStage));
        rp::Log("camopreview: %s", !found ? "APE binary not recognised, off" : g_hooked ? "detours ok" : "detour FAILED");
        return g_hooked;
    }
}

bool SetParts(std::vector<Part> parts)
{
    if (parts.empty() && g_parts.empty()) return true;
    if (!parts.empty() && !Install()) return false;
    std::vector<Live> old, now;
    for (Part& p : parts)
    {
        Live l;
        const std::string* names[6] = {&p.colorMap, &p.specMap, &p.glossMap, &p.normalMap, &p.aoMap, &p.detailMap};
        if (p.forward)
        {
            MsvcStr m = Str(p.material);
            if (!MaterialSafe(&l.material, &m)) Say("material '" + p.material + "' did not load");
            else if (!Technique(l.material.obj, kTechLit)) Say("material '" + p.material + "' has no lit technique in APE");
        }
        else for (int i = 0; i < 6; ++i) l.maps[i] = Image(*names[i]);
        for (const Base& b : p.bases)
        {
            LiveBase lb;
            lb.mask = Image(b.mask);
            if (!p.forward && p.useNormal) lb.normal = Image(b.normalMap);
            if (!p.forward && p.useGloss) lb.gloss = Image(b.glossMap);
            if (!l.bases.emplace(Lower(b.material), lb).second) { Release(lb.mask); Release(lb.normal); Release(lb.gloss); }
        }
        l.part = std::move(p);
        now.push_back(std::move(l));
    }
    old.swap(g_parts);
    g_parts.swap(now);
    g_any = !g_parts.empty();
    Drop(old);
    return true;
}

void Shutdown()
{
    g_any = false;
    Drop(g_parts);
    ReleaseGpu();
}

std::string Report()
{
    std::string s = std::string(g_hooked ? "hooked" : g_hookTried ? "not available" : "idle") + (g_broken ? ", BROKEN" : "") + ", " + std::to_string(g_byLayout.size()) + " shader layouts, "
                  + std::to_string(g_unbound) + " batches skipped" + (g_shaderNote.empty() ? "" : ", " + g_shaderNote);
    for (const auto& [k, sh] : g_byLayout) s += std::string("\n layout: gbuffer ") + (sh.gbuffer ? "ok" : "-") + ", mask " + (sh.restore ? "ok" : "-") + ", uv " + (sh.uv ? "ok" : "-");
    for (const Live& l : g_parts)
    {
        s += "\n " + l.part.material + (l.part.forward ? " (forward" : " (gbuffer") + (l.part.forward && !l.material.obj ? ", NOT LOADED" : "") + "): " + std::to_string(l.drawn) + " surfaces, bases";
        for (const auto& [k, b] : l.bases) s += " " + k + (Srv(b.mask) ? "+mask" : "") + (Srv(b.normal) ? "+normal" : "") + (Srv(b.gloss) ? "+gloss" : "");
        static const char* const maps[] = {"colour", "spec", "gloss", "normal", "ao", "detail"};
        if (!l.part.forward) for (int i = 0; i < 6; ++i) if (!Srv(l.maps[i])) s += std::string(", no ") + maps[i];
    }
    return s;
}
}
