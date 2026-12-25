#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <string>
#include <vector>
#include "dof.h"
#include "log.h"
#include "radiant_addrs.h"

// (the game's lens equations, the depth source, the pass order).

namespace
{
    constexpr float kMmPerUnit = 25.4f;             // one map unit is one inch
    constexpr float kSensorHeight = 14.0f / 25.4f;  // the game's film height, in units
    constexpr float kGameMaxRadius = 23.875f;       // the game's blur radius cap, in pixels of a 1080 line picture
    constexpr float kMaxRadiusPx = 64.0f;           // what the tile pass can spread

    struct Request
    {
        const void* owner;
        float focalMm, focus, fstop;
        bool noNear, fullFrame;
    };
    std::vector<Request> g_requests;                // the first one is drawn, the others wait
    int   g_state = MODTOOLS_CAMERA_DOF_OFF;        // of the first request
    BYTE* g_userCam = nullptr;                      // CCamWnd of the user frame being drawn

    struct Constants
    {
        float rect[4];      // scene rectangle in target pixels: x0 y0 x1 y1
        float size[4];      // target w h, half target w h
        float coc[4];       // radius scale, 1 / focus distance, radius cap (pixels), near blur on
        float depth[4];     // depth = a + b / distance: a, 1 / b, 1080 line pixels per pixel, 0
    };

    const char* kShader = R"(
cbuffer C : register(b0) { float4 rect; float4 size; float4 coc; float4 dep; };
Texture2D t0 : register(t0);
Texture2D t1 : register(t1);
Texture2D t2 : register(t2);
Texture2D t3 : register(t3);
SamplerState s0 : register(s0);

float4 VS(uint id : SV_VertexID) : SV_Position
{
    return float4(id == 1 ? 3.0 : -1.0, id == 2 ? -3.0 : 1.0, 0.0, 1.0);
}

// Signed blur radius in target pixels: in front of the focus plane positive, behind it negative.
float Coc(float d)
{
    float c = clamp(coc.x * (max((d - dep.x) * dep.y, 0.0) - coc.y), -coc.z, coc.z);
    return c > 0.0 && coc.w == 0.0 ? 0.0 : c;
}
float3 ToLinear(float3 c) { return pow(max(c, 0.0), 2.2); }
float3 ToDisplay(float3 c) { return pow(max(c, 0.0), 1.0 / 2.2); }
float Sharpness(float radius) { return saturate(radius * dep.z - 1.0); }     // the game fades its blur in from 1 to 2 pixels

// t0 scene, t1 depth. Half size: linear color, radius.
float4 PrefilterPS(float4 pos : SV_Position) : SV_Target
{
    int2 base = int2(pos.xy) * 2;
    float4 sum = 0.0;
    float lo = 0.0, hi = 0.0;
    for (int i = 0; i < 4; ++i)
    {
        int2 p = clamp(base + int2(i & 1, i >> 1), int2(rect.xy), int2(rect.zw) - 1);
        float c = Coc(t1.Load(int3(p, 0)).r);
        lo = min(lo, c); hi = max(hi, c);
        float w = abs(c) + 0.01;
        sum += float4(ToLinear(t0.Load(int3(p, 0)).rgb) * w, w);
    }
    return float4(sum.rgb / sum.w, hi >= -lo ? hi : lo);
}

// t0 prefiltered. Largest near radius of each 8 x 8 tile.
float TilePS(float4 pos : SV_Position) : SV_Target
{
    int2 base = int2(pos.xy) * 8;
    float m = 0.0;
    for (int y = 0; y < 8; ++y)
        for (int x = 0; x < 8; ++x)
            m = max(m, t0.Load(int3(min(base + int2(x, y), int2(size.zw) - 1), 0)).a);
    return m;
}

// t0 tiles. Near radius of every tile whose blur can reach this one (a tile is 16 target pixels).
float DilatePS(float4 pos : SV_Position) : SV_Target
{
    uint tw, th; t0.GetDimensions(tw, th);
    float m = 0.0;
    for (int y = -5; y <= 5; ++y)
        for (int x = -5; x <= 5; ++x)
        {
            int2 p = int2(pos.xy) + int2(x, y);
            if (any(p < 0) || p.x >= int(tw) || p.y >= int(th)) continue;
            float v = t0.Load(int3(p, 0)).r;
            float reach = max(max(abs(x), abs(y)) - 1, 0) * 16.0;
            if (v > reach) m = max(m, v);
        }
    return m;
}

struct Layers { float4 farLayer : SV_Target0; float4 nearLayer : SV_Target1; };

static const int kTaps = 40;
float2 Spiral(int i, float radius, float turn)
{
    float a = i * 2.39996323 + turn;
    float r = sqrt((i + 0.5) / kTaps) * radius;
    return float2(cos(a), sin(a)) * r;
}
float4 Tap(float2 pos, float2 off)
{
    float2 p = clamp(pos * 2.0 + off, rect.xy + 1.0, rect.zw - 1.0);
    return t0.SampleLevel(s0, p * 0.5 / size.zw, 0);
}

// t0 prefiltered, t1 near tiles. Both layers premultiplied.
Layers GatherPS(float4 pos : SV_Position)
{
    Layers o; o.farLayer = 0.0; o.nearLayer = 0.0;
    float4 centre = t0.Load(int3(pos.xy, 0));
    float turn = 6.2831853 * frac(52.9829189 * frac(dot(pos.xy, float2(0.06711056, 0.00583715))));
    float farR = -centre.a;
    [branch] if (farR > 0.5)
    {
        float4 sum = float4(centre.rgb, 1.0);
        for (int i = 0; i < kTaps; ++i)
        {
            float2 off = Spiral(i, farR, turn);
            float4 s = Tap(pos.xy, off);
            float w = saturate(min(-s.a, farR) - length(off) + 1.0) * step(0.0, -s.a);
            sum += float4(s.rgb, 1.0) * w;
        }
        o.farLayer = float4(sum.rgb / sum.a, 1.0);
    }
    float nearR = t1.Load(int3(int2(pos.xy) / 8, 0)).r;
    [branch] if (nearR > 0.5)
    {
        float4 sum = 0.0;
        for (int i = 0; i < kTaps; ++i)
        {
            float2 off = Spiral(i, nearR, turn);
            float4 s = Tap(pos.xy, off);
            float c = max(s.a, 1.0);
            float w = saturate(s.a - length(off) + 1.0) * Sharpness(s.a) * (nearR * nearR) / (kTaps * c * c);
            sum += float4(s.rgb, 1.0) * w;
        }
        if (sum.a > 0.0) { float a = saturate(sum.a); o.nearLayer = float4(sum.rgb / sum.a * a, a); }
    }
    return o;
}

// t0 far, t1 near. Tent filter over the tap pattern.
Layers SmoothPS(float4 pos : SV_Position)
{
    Layers o; o.farLayer = 0.0; o.nearLayer = 0.0;
    for (int y = -1; y <= 1; ++y)
        for (int x = -1; x <= 1; ++x)
        {
            int2 p = clamp(int2(pos.xy) + int2(x, y), 0, int2(size.zw) - 1);
            float w = (2 - abs(x)) * (2 - abs(y)) / 16.0;
            o.farLayer += t0.Load(int3(p, 0)) * w;
            o.nearLayer += t1.Load(int3(p, 0)) * w;
        }
    return o;
}

// t0 far, t1 near, t2 scene, t3 depth. Pixels in focus are left alone.
float4 CompositePS(float4 pos : SV_Position) : SV_Target
{
    if (any(pos.xy < rect.xy) || any(pos.xy > rect.zw)) discard;
    int3 p = int3(pos.xy, 0);
    float2 uv = pos.xy * 0.5 / size.zw;
    float4 f = t0.SampleLevel(s0, uv, 0);
    float4 n = t1.SampleLevel(s0, uv, 0);
    float mixFar = f.a > 0.001 ? Sharpness(-Coc(t3.Load(p).r)) : 0.0;
    if (mixFar <= 0.0 && n.a < 0.004) discard;
    float4 scene = t2.Load(p);
    float3 c = ToLinear(scene.rgb);
    if (mixFar > 0.0) c = lerp(c, f.rgb / f.a, mixFar);
    if (n.a >= 0.004) c = lerp(c, n.rgb / n.a, n.a);
    return float4(ToDisplay(c), scene.a);
}
)";

    template <typename T> void Drop(T*& p) { if (p) { p->Release(); p = nullptr; } }

    struct Target
    {
        ID3D11Texture2D* tex = nullptr;
        ID3D11RenderTargetView* rtv = nullptr;
        ID3D11ShaderResourceView* srv = nullptr;
        void Release() { Drop(srv); Drop(rtv); Drop(tex); }
    };

    enum { kPrefilter, kTile, kDilate, kGather, kSmooth, kComposite, kPasses };
    const char* const kEntry[kPasses] = { "PrefilterPS", "TilePS", "DilatePS", "GatherPS", "SmoothPS", "CompositePS" };

    struct Resources
    {
        ID3D11Device* device = nullptr;
        ID3D11VertexShader* vs = nullptr;
        ID3D11PixelShader* ps[kPasses] = {};
        ID3D11Buffer* constants = nullptr;
        ID3D11SamplerState* sampler = nullptr;
        ID3D11RasterizerState* raster = nullptr;
        ID3D11BlendState* blend = nullptr;
        ID3D11DepthStencilState* noDepth = nullptr;
        // sized with the camera view
        UINT w = 0, h = 0;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        Target scene, half, tile, tileWide, farA, nearA, farB, nearB;
        // the camera's depth image. The view keeps the texture alive, so its pointer cannot be reused behind our back.
        ID3D11Texture2D* depthTex = nullptr;
        ID3D11ShaderResourceView* depthSrv = nullptr;
    } g_res;

    // Set when something failed: nothing is tried again before the size, the device or the request changes.
    struct { bool set = false; UINT w = 0, h = 0; ID3D11Device* device = nullptr; } g_gaveUp;

    // ---- GPU timing (only after "dof gpu 1") ----
    struct TimerSlot { ID3D11Query *disjoint = nullptr, *begin = nullptr, *end = nullptr; bool pending = false; };
    TimerSlot g_timer[6];
    bool g_timing = false;
    int g_timerNext = 0;
    double g_gpuMs = 0; unsigned g_gpuSamples = 0;
    double g_cpuMs = 0; unsigned g_cpuSamples = 0;
    unsigned long long g_frames = 0;

    void ReleaseTimers() { for (TimerSlot& t : g_timer) { Drop(t.disjoint); Drop(t.begin); Drop(t.end); t.pending = false; } }

    void ReleaseSized()
    {
        for (Target* t : { &g_res.scene, &g_res.half, &g_res.tile, &g_res.tileWide, &g_res.farA, &g_res.nearA, &g_res.farB, &g_res.nearB }) t->Release();
        Drop(g_res.depthSrv); g_res.depthTex = nullptr;
        g_res.w = g_res.h = 0; g_res.format = DXGI_FORMAT_UNKNOWN;
    }

    void ReleaseAll()
    {
        ReleaseSized();
        ReleaseTimers();
        Drop(g_res.vs); for (ID3D11PixelShader*& p : g_res.ps) Drop(p);
        Drop(g_res.constants); Drop(g_res.sampler); Drop(g_res.raster); Drop(g_res.blend); Drop(g_res.noDepth);
        Drop(g_res.device);
    }

    void GiveUp(int state, const char* why, UINT w, UINT h, ID3D11Device* device)
    {
        LOG("dof: %s (%ux%u), the camera view stays as it is", why, w, h);
        g_gaveUp.set = true; g_gaveUp.w = w; g_gaveUp.h = h; g_gaveUp.device = device;
        g_state = state;
        ReleaseAll();
    }

    bool CreateFixed(ID3D11Device* dev)
    {
        using CompileFn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);
        HMODULE lib = LoadLibraryW(L"d3dcompiler_47.dll");
        CompileFn compile = lib ? reinterpret_cast<CompileFn>(GetProcAddress(lib, "D3DCompile")) : nullptr;
        if (!compile) return false;
        auto build = [&](const char* entry, const char* profile) -> ID3DBlob*
        {
            ID3DBlob *code = nullptr, *err = nullptr;
            if (FAILED(compile(kShader, strlen(kShader), "dof", nullptr, nullptr, entry, profile, 0, 0, &code, &err)))
                LOG("dof: %s: %s", entry, err ? static_cast<const char*>(err->GetBufferPointer()) : "compile failed");
            Drop(err);
            return code;
        };
        const ULONGLONG t0 = GetTickCount64();
        ID3DBlob* code = build("VS", "vs_5_0");
        if (!code) return false;
        dev->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &g_res.vs);
        code->Release();
        for (int i = 0; i < kPasses; ++i)
        {
            code = build(kEntry[i], "ps_5_0");
            if (!code) return false;
            dev->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &g_res.ps[i]);
            code->Release();
            if (!g_res.ps[i]) return false;
        }
        D3D11_BUFFER_DESC bd{}; bd.ByteWidth = sizeof(Constants); bd.Usage = D3D11_USAGE_DEFAULT; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        dev->CreateBuffer(&bd, nullptr, &g_res.constants);
        D3D11_SAMPLER_DESC sd{}; sd.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT; sd.MaxLOD = D3D11_FLOAT32_MAX; sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        dev->CreateSamplerState(&sd, &g_res.sampler);
        D3D11_RASTERIZER_DESC rd{}; rd.FillMode = D3D11_FILL_SOLID; rd.CullMode = D3D11_CULL_NONE;
        dev->CreateRasterizerState(&rd, &g_res.raster);
        D3D11_BLEND_DESC blend{}; for (auto& rt : blend.RenderTarget) rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        dev->CreateBlendState(&blend, &g_res.blend);
        D3D11_DEPTH_STENCIL_DESC dd{};
        dev->CreateDepthStencilState(&dd, &g_res.noDepth);
        if (!g_res.vs || !g_res.constants || !g_res.sampler || !g_res.raster || !g_res.blend || !g_res.noDepth) return false;
        LOG("dof: shaders ready in %llu ms", GetTickCount64() - t0);
        return true;
    }

    bool MakeTarget(Target& t, UINT w, UINT h, DXGI_FORMAT format, bool renderable)
    {
        D3D11_TEXTURE2D_DESC td{}; td.Width = w; td.Height = h; td.MipLevels = td.ArraySize = 1; td.Format = format; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE | (renderable ? D3D11_BIND_RENDER_TARGET : 0);
        if (FAILED(g_res.device->CreateTexture2D(&td, nullptr, &t.tex))) return false;
        if (FAILED(g_res.device->CreateShaderResourceView(t.tex, nullptr, &t.srv))) return false;
        return !renderable || SUCCEEDED(g_res.device->CreateRenderTargetView(t.tex, nullptr, &t.rtv));
    }

    bool CreateSized(UINT w, UINT h, DXGI_FORMAT format)
    {
        ReleaseSized();
        const UINT hw = (w + 1) / 2, hh = (h + 1) / 2, tw = (hw + 7) / 8, th = (hh + 7) / 8;
        const DXGI_FORMAT color = DXGI_FORMAT_R16G16B16A16_FLOAT, one = DXGI_FORMAT_R16_FLOAT;
        if (!MakeTarget(g_res.scene, w, h, format, false) || !MakeTarget(g_res.half, hw, hh, color, true) ||
            !MakeTarget(g_res.tile, tw, th, one, true) || !MakeTarget(g_res.tileWide, tw, th, one, true) ||
            !MakeTarget(g_res.farA, hw, hh, color, true) || !MakeTarget(g_res.nearA, hw, hh, color, true) ||
            !MakeTarget(g_res.farB, hw, hh, color, true) || !MakeTarget(g_res.nearB, hw, hh, color, true)) return false;
        g_res.w = w; g_res.h = h; g_res.format = format;
        return true;
    }

    // ---- what Radiant has bound for this frame ----
    struct CameraFrame
    {
        ID3D11RenderTargetView* color = nullptr;
        ID3D11DepthStencilView* depth = nullptr;
        ID3D11DeviceContext* context = nullptr;
        int paneW = 0, paneH = 0, rectX = 0, rectY = 0, rectW = 0, rectH = 0;
        float viewProj[16] = {};
        bool letterboxed = false;
    };

    bool ReadCamera(BYTE* cam, CameraFrame& f)
    {
        __try
        {
            BYTE* rt0 = reinterpret_cast<BYTE*>(rt::Rva(rt::g_camColorTarget));
            BYTE* ds0 = reinterpret_cast<BYTE*>(rt::Rva(rt::g_camDepthTarget));
            void** views = *reinterpret_cast<void***>(rt0 + rt::off_ColorTarget_Views);
            f.color = views ? static_cast<ID3D11RenderTargetView*>(views[0]) : nullptr;
            f.depth = *reinterpret_cast<ID3D11DepthStencilView**>(ds0 + rt::off_DepthTarget_View);
            f.context = *reinterpret_cast<ID3D11DeviceContext**>(rt::Rva(rt::g_d3dContext));
            f.paneW = *reinterpret_cast<int*>(cam + rt::off_CamWnd_HudW);
            f.paneH = *reinterpret_cast<int*>(cam + rt::off_CamWnd_HudH);
            const int* fit = reinterpret_cast<const int*>(cam + rt::off_CamWnd_FitRect);      // offset x y, end x y, size w h
            f.rectX = fit[0]; f.rectY = fit[1]; f.rectW = fit[4]; f.rectH = fit[5];
            memcpy(f.viewProj, cam + rt::off_CamWnd_ViewProj, sizeof f.viewProj);
            f.letterboxed = *reinterpret_cast<char*>(rt::Rva(rt::g_gameView)) != 0 || *reinterpret_cast<char*>(rt::Rva(rt::g_probeView)) != 0;
            return f.color && f.depth && f.context;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    bool BuildConstants(const CameraFrame& f, const Request& q, UINT w, UINT h, Constants& c)
    {
        const float* m = f.viewProj;                        // row vectors: clip = position * m
        auto column = [&](int i, float v[3]) { v[0] = m[i]; v[1] = m[4 + i]; v[2] = m[8 + i]; };
        auto dot = [](const float a[3], const float b[3]) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
        float cy[3], cz[3], cw[3]; column(1, cy); column(2, cz); column(3, cw);
        const float ww = dot(cw, cw);
        if (!(ww > 0.98f && ww < 1.02f)) return false;      // w is the distance along the view axis only in a perspective view
        const float a = dot(cz, cw) / ww, b = m[14] - a * m[15];
        if (!std::isfinite(a) || !std::isfinite(b) || fabsf(b) < 1e-4f) return false;

        float x = 0, y = 0, rw = float(w), rh = float(h);
        if (f.letterboxed && f.rectW > 0 && f.rectH > 0) { x = float(f.rectX); y = float(f.rectY); rw = float(f.rectW); rh = float(f.rectH); }
        c.rect[0] = std::max(x, 0.0f); c.rect[1] = std::max(y, 0.0f);
        c.rect[2] = std::min(x + rw, float(w)); c.rect[3] = std::min(y + rh, float(h));
        if (c.rect[2] - c.rect[0] < 16 || c.rect[3] - c.rect[1] < 16) return false;

        const float focal = q.focalMm / kMmPerUnit;
        const float focus = std::max(q.focus, focal * 1.05f);
        const float pixelsPerTan = sqrtf(dot(cy, cy)) * float(h) * 0.5f;
        const float lensTan = (kSensorHeight * 0.5f) * (focus - focal) / (focal * focus);     // half height, focus breathing included
        // height of the lens's own picture in this view
        const float lensLines = q.fullFrame ? c.rect[3] - c.rect[1] : 2.0f * pixelsPerTan * lensTan;
        c.coc[0] = lensLines / kSensorHeight * 0.5f * focal * focal / q.fstop;
        c.coc[1] = 1.0f / focus;
        c.coc[2] = std::min(kGameMaxRadius / 1080.0f * lensLines, kMaxRadiusPx);
        c.coc[3] = q.noNear ? 0.0f : 1.0f;
        c.depth[0] = a; c.depth[1] = 1.0f / b; c.depth[2] = 1080.0f / lensLines; c.depth[3] = 0;
        c.size[0] = float(w); c.size[1] = float(h); c.size[2] = float((w + 1) / 2); c.size[3] = float((h + 1) / 2);
        for (float v : c.coc) if (!std::isfinite(v)) return false;
        return std::isfinite(c.depth[2]);
    }

    // ---- Radiant caches what it bound, so everything touched goes back exactly ----
    struct SavedState
    {
        ID3D11DeviceContext* ctx;
        ID3D11RenderTargetView* rtv[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
        ID3D11DepthStencilView* dsv = nullptr;
        D3D11_VIEWPORT vp[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]; UINT vps = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        ID3D11RasterizerState* rs = nullptr;
        ID3D11BlendState* bs = nullptr; float factor[4]; UINT mask = 0;
        ID3D11DepthStencilState* dss = nullptr; UINT ref = 0;
        ID3D11InputLayout* il = nullptr; D3D11_PRIMITIVE_TOPOLOGY topo;
        ID3D11VertexShader* vs = nullptr; ID3D11PixelShader* ps = nullptr; ID3D11GeometryShader* gs = nullptr;
        ID3D11HullShader* hs = nullptr; ID3D11DomainShader* ds = nullptr;
        ID3D11ClassInstance *vsi[256], *psi[256], *gsi[256], *hsi[256], *dsi[256]; UINT nvs = 256, nps = 256, ngs = 256, nhs = 256, nds = 256;
        ID3D11ShaderResourceView* srv[4] = {}; ID3D11SamplerState* samp = nullptr; ID3D11Buffer* cb = nullptr;

        explicit SavedState(ID3D11DeviceContext* c) : ctx(c)
        {
            ctx->OMGetRenderTargets(UINT(std::size(rtv)), rtv, &dsv);
            ctx->RSGetViewports(&vps, vp); ctx->RSGetState(&rs);
            ctx->OMGetBlendState(&bs, factor, &mask); ctx->OMGetDepthStencilState(&dss, &ref);
            ctx->IAGetInputLayout(&il); ctx->IAGetPrimitiveTopology(&topo);
            ctx->VSGetShader(&vs, vsi, &nvs); ctx->PSGetShader(&ps, psi, &nps); ctx->GSGetShader(&gs, gsi, &ngs);
            ctx->HSGetShader(&hs, hsi, &nhs); ctx->DSGetShader(&ds, dsi, &nds);
            ctx->PSGetShaderResources(0, 4, srv); ctx->PSGetSamplers(0, 1, &samp); ctx->PSGetConstantBuffers(0, 1, &cb);
        }
        ~SavedState()
        {
            ID3D11ShaderResourceView* none[4] = {};
            ctx->PSSetShaderResources(0, 4, none);          // before the depth image is a target again
            ctx->OMSetRenderTargets(UINT(std::size(rtv)), rtv, dsv);
            for (auto*& v : rtv) Drop(v); Drop(dsv);
            ctx->RSSetViewports(vps, vp); ctx->RSSetState(rs); Drop(rs);
            ctx->OMSetBlendState(bs, factor, mask); Drop(bs); ctx->OMSetDepthStencilState(dss, ref); Drop(dss);
            ctx->IASetInputLayout(il); Drop(il); ctx->IASetPrimitiveTopology(topo);
            ctx->VSSetShader(vs, vsi, nvs); ctx->PSSetShader(ps, psi, nps); ctx->GSSetShader(gs, gsi, ngs);
            ctx->HSSetShader(hs, hsi, nhs); ctx->DSSetShader(ds, dsi, nds);
            Drop(vs); Drop(ps); Drop(gs); Drop(hs); Drop(ds);
            for (UINT i = 0; i < nvs; ++i) Drop(vsi[i]); for (UINT i = 0; i < nps; ++i) Drop(psi[i]); for (UINT i = 0; i < ngs; ++i) Drop(gsi[i]);
            for (UINT i = 0; i < nhs; ++i) Drop(hsi[i]); for (UINT i = 0; i < nds; ++i) Drop(dsi[i]);
            ctx->PSSetShaderResources(0, 4, srv); for (auto*& v : srv) Drop(v);
            ctx->PSSetSamplers(0, 1, &samp); Drop(samp); ctx->PSSetConstantBuffers(0, 1, &cb); Drop(cb);
        }
    };

    void Pass(ID3D11DeviceContext* ctx, int pass, std::initializer_list<ID3D11RenderTargetView*> out, UINT w, UINT h, std::initializer_list<ID3D11ShaderResourceView*> in)
    {
        ID3D11ShaderResourceView* srv[4] = {};
        ctx->PSSetShaderResources(0, 4, srv);               // last pass's inputs may be this pass's targets
        ID3D11RenderTargetView* rtv[2] = {};
        std::copy(out.begin(), out.end(), rtv);
        ctx->OMSetRenderTargets(UINT(out.size()), rtv, nullptr);
        std::copy(in.begin(), in.end(), srv);
        ctx->PSSetShaderResources(0, 4, srv);
        D3D11_VIEWPORT vp{ 0, 0, float(w), float(h), 0, 1 };
        ctx->RSSetViewports(1, &vp);
        ctx->PSSetShader(g_res.ps[pass], nullptr, 0);
        ctx->Draw(3, 0);
    }

    TimerSlot* BeginTimer(ID3D11DeviceContext* ctx)
    {
        if (!g_timing) return nullptr;
        for (TimerSlot& t : g_timer)
        {
            if (!t.pending) continue;
            D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{}; UINT64 a = 0, b = 0;
            if (ctx->GetData(t.disjoint, &dj, sizeof dj, D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK || ctx->GetData(t.begin, &a, sizeof a, D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
                ctx->GetData(t.end, &b, sizeof b, D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) continue;
            t.pending = false;
            if (!dj.Disjoint && dj.Frequency) { g_gpuMs += double(b - a) * 1000.0 / double(dj.Frequency); ++g_gpuSamples; }
        }
        TimerSlot& t = g_timer[g_timerNext];
        if (t.pending) return nullptr;
        if (!t.disjoint)
        {
            D3D11_QUERY_DESC q{ D3D11_QUERY_TIMESTAMP_DISJOINT, 0 }; g_res.device->CreateQuery(&q, &t.disjoint);
            q.Query = D3D11_QUERY_TIMESTAMP; g_res.device->CreateQuery(&q, &t.begin); g_res.device->CreateQuery(&q, &t.end);
            if (!t.disjoint || !t.begin || !t.end) return nullptr;
        }
        g_timerNext = (g_timerNext + 1) % int(std::size(g_timer));
        ctx->Begin(t.disjoint); ctx->End(t.begin);
        return &t;
    }

    void Draw(const CameraFrame& f, const Request& q)
    {
        ID3D11Resource *colorRes = nullptr, *depthRes = nullptr;
        ID3D11Texture2D *colorTex = nullptr, *depthTex = nullptr;
        ID3D11Device* dev = nullptr;
        f.color->GetResource(&colorRes); f.depth->GetResource(&depthRes); f.color->GetDevice(&dev);
        if (colorRes) colorRes->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&colorTex));
        if (depthRes) depthRes->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&depthTex));
        struct Refs { ID3D11Resource *&a, *&b; ID3D11Texture2D *&c, *&d; ID3D11Device*& e; ~Refs() { Drop(a); Drop(b); Drop(c); Drop(d); Drop(e); } } refs{ colorRes, depthRes, colorTex, depthTex, dev };
        if (!colorTex || !depthTex || !dev) { g_state = MODTOOLS_CAMERA_DOF_WAITING; return; }

        D3D11_TEXTURE2D_DESC cd{}, dd{}; colorTex->GetDesc(&cd); depthTex->GetDesc(&dd);
        D3D11_RENDER_TARGET_VIEW_DESC vd{}; f.color->GetDesc(&vd);
        if (g_gaveUp.set)
        {
            if (g_gaveUp.w == cd.Width && g_gaveUp.h == cd.Height && g_gaveUp.device == dev) return;
            g_gaveUp.set = false;
        }
        if (cd.Width != dd.Width || cd.Height != dd.Height) { g_state = MODTOOLS_CAMERA_DOF_WAITING; return; }      // mid resize
        const bool format8 = vd.Format == DXGI_FORMAT_R8G8B8A8_UNORM || vd.Format == DXGI_FORMAT_B8G8R8A8_UNORM;
        if (cd.SampleDesc.Count != 1 || dd.SampleDesc.Count != 1 || dd.Format != DXGI_FORMAT_R32G8X24_TYPELESS || !(dd.BindFlags & D3D11_BIND_SHADER_RESOURCE) || !format8)
        {
            char why[128]; _snprintf_s(why, _TRUNCATE, "unexpected camera targets (color format %d, depth %d, samples %u, bind 0x%x)", int(vd.Format), int(dd.Format), dd.SampleDesc.Count, dd.BindFlags);
            GiveUp(MODTOOLS_CAMERA_DOF_UNSUPPORTED, why, cd.Width, cd.Height, dev);
            return;
        }
        Constants c{};
        if (!BuildConstants(f, q, cd.Width, cd.Height, c)) { g_state = MODTOOLS_CAMERA_DOF_WAITING; return; }

        if (g_res.device != dev) { ReleaseAll(); g_res.device = dev; dev->AddRef(); }
        if (!g_res.vs && !CreateFixed(dev)) { GiveUp(MODTOOLS_CAMERA_DOF_FAILED, "shaders could not be created", cd.Width, cd.Height, dev); return; }
        if ((g_res.w != cd.Width || g_res.h != cd.Height || g_res.format != vd.Format) && !CreateSized(cd.Width, cd.Height, vd.Format))
        { GiveUp(MODTOOLS_CAMERA_DOF_FAILED, "textures could not be created", cd.Width, cd.Height, dev); return; }
        if (g_res.depthTex != depthTex)
        {
            Drop(g_res.depthSrv);
            D3D11_SHADER_RESOURCE_VIEW_DESC sd{}; sd.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS; sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; sd.Texture2D.MipLevels = 1;
            if (FAILED(dev->CreateShaderResourceView(depthTex, &sd, &g_res.depthSrv))) { GiveUp(MODTOOLS_CAMERA_DOF_FAILED, "the depth image is not readable", cd.Width, cd.Height, dev); return; }
            g_res.depthTex = depthTex;
        }

        ID3D11DeviceContext* ctx = f.context;
        const UINT w = g_res.w, h = g_res.h, hw = (w + 1) / 2, hh = (h + 1) / 2, tw = (hw + 7) / 8, th = (hh + 7) / 8;
        {
            SavedState saved(ctx);
            TimerSlot* timer = BeginTimer(ctx);
            ctx->OMSetRenderTargets(0, nullptr, nullptr);
            ctx->CopyResource(g_res.scene.tex, colorTex);
            ctx->UpdateSubresource(g_res.constants, 0, nullptr, &c, 0, 0);
            ctx->IASetInputLayout(nullptr); ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            ctx->VSSetShader(g_res.vs, nullptr, 0); ctx->GSSetShader(nullptr, nullptr, 0); ctx->HSSetShader(nullptr, nullptr, 0); ctx->DSSetShader(nullptr, nullptr, 0);
            ctx->RSSetState(g_res.raster); ctx->OMSetDepthStencilState(g_res.noDepth, 0);
            const float one[4] = { 1, 1, 1, 1 }; ctx->OMSetBlendState(g_res.blend, one, 0xFFFFFFFF);
            ctx->PSSetConstantBuffers(0, 1, &g_res.constants); ctx->PSSetSamplers(0, 1, &g_res.sampler);

            Pass(ctx, kPrefilter, { g_res.half.rtv }, hw, hh, { g_res.scene.srv, g_res.depthSrv });
            Pass(ctx, kTile, { g_res.tile.rtv }, tw, th, { g_res.half.srv });
            Pass(ctx, kDilate, { g_res.tileWide.rtv }, tw, th, { g_res.tile.srv });
            Pass(ctx, kGather, { g_res.farA.rtv, g_res.nearA.rtv }, hw, hh, { g_res.half.srv, g_res.tileWide.srv });
            Pass(ctx, kSmooth, { g_res.farB.rtv, g_res.nearB.rtv }, hw, hh, { g_res.farA.srv, g_res.nearA.srv });
            Pass(ctx, kComposite, { f.color }, w, h, { g_res.farB.srv, g_res.nearB.srv, g_res.scene.srv, g_res.depthSrv });
            if (timer) { ctx->End(timer->end); ctx->End(timer->disjoint); timer->pending = true; }
        }
        if (g_state != MODTOOLS_CAMERA_DOF_ACTIVE)
            LOG("dof: active, %ux%u, depth = %.4f + %.4f / distance, radius %.2f px at infinity, cap %.1f px", w, h, c.depth[0], 1.0f / c.depth[1], c.coc[0] * c.coc[1], c.coc[2]);
        g_state = MODTOOLS_CAMERA_DOF_ACTIVE;
        ++g_frames;
    }

    void RequestsChanged(const void* oldFirst)
    {
        const void* first = g_requests.empty() ? nullptr : g_requests.front().owner;
        if (g_requests.empty()) { ReleaseSized(); ReleaseTimers(); g_state = MODTOOLS_CAMERA_DOF_OFF; g_gaveUp.set = false; return; }
        if (first != oldFirst || g_state == MODTOOLS_CAMERA_DOF_OFF) { g_state = MODTOOLS_CAMERA_DOF_WAITING; g_gaveUp.set = false; }
    }

    bool g_hooked = false;
    const int kHostOwner = 0;       // the command channel's request
}

namespace dof
{
    int SetRequest(const void* owner, const ModToolsCameraDofPreview* r)
    {
        if (!r || r->size < sizeof(ModToolsCameraDofPreview) || !r->enabled) { Forget(owner); return !r || !r->enabled ? 1 : 0; }
        if (!std::isfinite(r->focalLength) || !std::isfinite(r->focusDistance) || !std::isfinite(r->fStop) ||
            r->focalLength <= 0 || r->focusDistance <= 0 || r->fStop <= 0) return 0;
        Request q{ owner, std::clamp(r->focalLength, 1.0f, 1000.0f), std::clamp(r->focusDistance, 0.1f, 1.0e6f), std::clamp(r->fStop, 0.1f, 4096.0f),
            (r->flags & MODTOOLS_CAMERA_DOF_NO_NEAR_BLUR) != 0, (r->flags & MODTOOLS_CAMERA_DOF_FULL_FRAME) != 0 };
        for (Request& have : g_requests) if (have.owner == owner) { have = q; return 1; }
        const void* first = g_requests.empty() ? nullptr : g_requests.front().owner;
        g_requests.push_back(q);
        RequestsChanged(first);
        return 1;
    }

    int Status(const void* owner)
    {
        for (size_t i = 0; i < g_requests.size(); ++i)
            if (g_requests[i].owner == owner) return !g_hooked ? MODTOOLS_CAMERA_DOF_UNSUPPORTED : i == 0 ? g_state : MODTOOLS_CAMERA_DOF_BUSY;
        return MODTOOLS_CAMERA_DOF_OFF;
    }

    void Forget(const void* owner)
    {
        auto it = std::find_if(g_requests.begin(), g_requests.end(), [&](const Request& q) { return q.owner == owner; });
        if (it == g_requests.end()) return;
        const void* first = g_requests.front().owner;
        g_requests.erase(it);
        RequestsChanged(first);
    }

    void SetAvailable(bool hooked) { g_hooked = hooked; }

    void BeginUserFrame(void* camWnd) { g_userCam = static_cast<BYTE*>(camWnd); }
    void EndUserFrame()               { g_userCam = nullptr; }
    bool Wanted()                     { return g_userCam && !g_requests.empty(); }

    void RenderScenePoint()
    {
        if (!Wanted()) return;
        LARGE_INTEGER a{}, b{}, hz{};
        if (g_timing) QueryPerformanceCounter(&a);
        CameraFrame f;
        if (!ReadCamera(g_userCam, f)) { g_state = MODTOOLS_CAMERA_DOF_WAITING; return; }
        Draw(f, g_requests.front());
        if (g_timing)
        {
            QueryPerformanceCounter(&b); QueryPerformanceFrequency(&hz);
            g_cpuMs += double(b.QuadPart - a.QuadPart) * 1000.0 / double(hz.QuadPart); ++g_cpuSamples;
        }
    }

    std::string Command(const std::string& args)
    {
        char word[32] = {}; float mm = 0, focus = 0, fstop = 0;
        if (args == "off") { SetRequest(&kHostOwner, nullptr); return "off"; }
        int on = 0;
        if (sscanf_s(args.c_str(), "gpu %d", &on) == 1)
        {
            g_timing = on != 0; g_gpuMs = g_cpuMs = 0; g_gpuSamples = g_cpuSamples = 0;
            if (!g_timing) ReleaseTimers();
            return g_timing ? "timing on" : "timing off";
        }
        const int n = sscanf_s(args.c_str(), "%f %f %f %31s", &mm, &focus, &fstop, word, unsigned(sizeof word));
        if (n >= 3)
        {
            ModToolsCameraDofPreview r{}; r.size = sizeof r; r.enabled = 1; r.focalLength = mm; r.focusDistance = focus; r.fStop = fstop;
            if (!strcmp(word, "nonear")) r.flags = MODTOOLS_CAMERA_DOF_NO_NEAR_BLUR;
            if (!strcmp(word, "full")) r.flags = MODTOOLS_CAMERA_DOF_FULL_FRAME;
            if (!SetRequest(&kHostOwner, &r)) return "refused";
        }
        static const char* const names[] = { "OFF", "WAITING", "ACTIVE", "UNSUPPORTED", "FAILED", "BUSY" };
        char out[256];
        _snprintf_s(out, _TRUNCATE, "%s, %zu request(s), %llu frames, %ux%u, gpu %.3f ms (%u), cpu %.3f ms (%u)", names[g_requests.empty() ? 0 : g_state], g_requests.size(), g_frames,
            g_res.w, g_res.h, g_gpuSamples ? g_gpuMs / g_gpuSamples : 0.0, g_gpuSamples, g_cpuSamples ? g_cpuMs / g_cpuSamples : 0.0, g_cpuSamples);
        return out;
    }
}
