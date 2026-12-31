// Background texture conversion, see texstream.h. APE converts every image of a new model on the main thread, one by one.
// Here the main thread gets a stand-in image of the right size and workers run APE's converter. The bind swaps the views.
#include "modtools_plugin.hpp"
#include "texstream.h"
#include "previewinfo.h"
#include <windows.h>
#include <d3d11_4.h>
#include <objbase.h>
#include <intrin.h>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace ba::texstream
{
namespace
{
    // IDA addresses (base 0x140000000), rebased through ApeAddress
    const uintptr_t kLoadImage = 0x1403E84D0;     // (shared_ptr<Image>* out, std::string* name, int deferred)
    const uintptr_t kMaterialCall = 0x140453A3B;  // the material loader's call of kLoadImage (E8)
    const uintptr_t kConvert = 0x1403ED1F0;       // the image converter, plain arguments only
    const uintptr_t kCacheFlush = 0x14032A430;    // (AssetWriter*): compresses its buffer and writes it to its file
    const uintptr_t kBind = 0x140605EA0;          // (Material*, int vertex type, int tech)
    const uintptr_t kArgsCache = 0x1418ABE00;     // the material arguments bound last
    const uintptr_t kDevice = 0x1413130B0;        // ID3D11Device*
    const uintptr_t kCount = 0x1403DDC60;         // (Device*, resource, name): adds a texture to the device's totals by name, a map without a lock
    const uintptr_t kUncount = 0x1403DDDB0;       // the same three: takes it off and releases it
    const uintptr_t kSharedCache = 0x140AD7C08;   // length of the shared cache folder, each written file is copied there
    const uintptr_t kGuardSep = 0x14131F0A0, kGuardUncomp = 0x14131F0D0, kGuardPremul = 0x14131F340;   // bit 0: that string constant is built
    // getters of the converter's other string constants, built on the first call without a lock
    const uintptr_t kStrings[] = {0x1403EEE20, 0x1403EEEC0, 0x1403EEF60, 0x1403EF000, 0x1403EF0A0, 0x1403EF140, 0x1403EF1E0, 0x1403EF280,
                                  0x1403EF320, 0x1403EF3C0, 0x1403EF460, 0x1403EF500, 0x1403EF640, 0x1403EF6E0, 0x1403EF780, 0x1403EF820};

    // Image: +0 name, +32 type, +36 semantic, +40 to +103 alpha, flags, size, mips, texture and views, +104 stale
    const size_t kImgFlags = 40, kImgWidth = 48, kImgHeight = 52, kImgDepth = 56, kImgMips = 60, kImgSrv = 88, kImgStale = 104;
    // Material: +136 + 16 * tech its arguments. Arguments: five stages of 104 bytes from +200, +80 in a stage the view vector
    const size_t kMatArgs = 136, kArgStage = 200, kStageSize = 104, kStageViews = 80;

    const int kUncompressed = 5;                  // value of the converter's compression argument

    struct MsvcStr { union { char buf[16]; const char* ptr; }; size_t size, cap; };
    struct Shared { uint8_t* obj = nullptr; long* ref = nullptr; };   // MSVC shared_ptr: object, count block (+8 uses, +12 weaks)
    struct Writer { void* vtable; HANDLE file; uint8_t *begin, *end, *cap; uint64_t rest; };

    using LoadImageFn = void* (*)(void* out, void* name, int deferred);
    using ConvertFn = Shared* (*)(Shared* out, const MsvcStr* name, const MsvcStr* path, int type, int semantic, int alpha, int mipBase, int mipMethod,
                                  int compression, uint8_t clampU, uint8_t clampV, int variance, uint8_t keepMips, uint8_t premul, int deferred);
    using FlushFn = void (*)(Writer*);
    using CountFn = void* (*)(void* device, void* resource, const char* name);
    using BindFn = void (*)(void* material, int vertexType, int tech);

    LoadImageFn g_origLoad = nullptr;
    ConvertFn g_origConvert = nullptr;
    FlushFn g_origFlush = nullptr;
    BindFn g_origBind = nullptr, g_nextBind = nullptr;
    CountFn g_origCount = nullptr, g_origUncount = nullptr;
    SRWLOCK g_countLock = SRWLOCK_INIT;
    ID3D11Multithread* g_guard = nullptr;   // the immediate context's own lock, on while workers create textures
    BOOL g_guardWas = FALSE;
    const uint64_t* g_sharedCache = nullptr;
    void* g_bind = nullptr;
    void* g_materialRet = nullptr;
    void** g_argsCache = nullptr;
    ID3D11Device** g_device = nullptr;
    const uint32_t *g_guardSep = nullptr, *g_guardUncomp = nullptr, *g_guardPremul = nullptr;
    bool g_ready = false, g_on = true, g_primed = false;
    DWORD g_main = 0;
    bool g_forMaterial = false;   // the main thread is inside the material loader's image load
    std::string g_root;

    struct Job
    {
        bool write = false;
        std::string name, path;
        int type, semantic, alpha, mipBase, mipMethod, compression, variance;
        uint8_t clampU, clampV, keepMips, premul;
        Shared stub, result;
        ID3D11ShaderResourceView* view = nullptr;
        Writer writer;
        bool failed = false, breakIt = false;
    };
    struct Entry { Shared stub; bool ready = false, failed = false; };

    // on the heap for good: APE's exit skips OnUnload and the workers may still run then
    struct State
    {
        SRWLOCK lock = SRWLOCK_INIT;
        CONDITION_VARIABLE work = CONDITION_VARIABLE_INIT, done = CONDITION_VARIABLE_INIT;
        std::deque<Job*> queue;
        std::vector<Job*> finished;
        int running = 0;
        bool stop = false;
    };
    State& S = *new State;
    std::vector<HANDLE> g_workers;
    std::unordered_map<ID3D11ShaderResourceView*, Entry>& g_views = *new std::unordered_map<ID3D11ShaderResourceView*, Entry>;   // stand-in view -> its image
    std::unordered_set<std::string> g_bad;   // sources that failed: APE converts them itself from then on and reports as usual
    ID3D11Texture2D* g_flat[3] = {};
    int g_breakNext = 0;              // test harness: this many images get a missing source
    int g_pending = 0, g_batch = 0;   // images on their way, and of how many since the last idle moment
    unsigned g_streamed = 0, g_dropped = 0, g_failed = 0, g_direct = 0, g_writes = 0, g_patched = 0;
    unsigned g_left[3] = {};   // images left to APE: cube maps, first of their kind, other sources
    ULONGLONG g_batchStart = 0, g_purgeAt = 0;

    struct Locked { Locked() { AcquireSRWLockExclusive(&S.lock); } ~Locked() { ReleaseSRWLockExclusive(&S.lock); } };

    void* Ape(uintptr_t ida) { return rp::Ape() ? rp::Ape()->ApeAddress(rp::self, ida) : nullptr; }
    bool OnMain() { return GetCurrentThreadId() == g_main; }
    MsvcStr Str(const std::string& s)
    {
        MsvcStr m; memset(&m, 0, sizeof m);
        m.size = s.size();
        if (m.size < 16) { memcpy(m.buf, s.c_str(), m.size); m.cap = 15; } else { m.ptr = s.c_str(); m.cap = m.size; }
        return m;
    }
    std::string Text(const MsvcStr* s) { return std::string(s->cap >= 16 ? s->ptr : s->buf, s->size); }
    long Uses(const Shared& s) { return s.ref ? s.ref[2] : 0; }
    Shared Copy(const Shared& s) { if (s.ref) _InterlockedIncrement(s.ref + 2); return s; }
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

    // the totals of Device.cpp are shared by every thread that creates or frees a texture
    void* hk_Count(void* device, void* resource, const char* name)
    {
        AcquireSRWLockExclusive(&g_countLock);
        __try { return g_origCount(device, resource, name); }
        __finally { ReleaseSRWLockExclusive(&g_countLock); }
    }
    void* hk_Uncount(void* device, void* resource, const char* name)
    {
        AcquireSRWLockExclusive(&g_countLock);
        __try { return g_origUncount(device, resource, name); }
        __finally { ReleaseSRWLockExclusive(&g_countLock); }
    }

    // ---- workers ----
    bool ConvertSafe(Job* j, const MsvcStr* name, const MsvcStr* path)
    {
        __try
        {
            g_origConvert(&j->result, name, path, j->type, j->semantic, j->alpha, j->mipBase, j->mipMethod, j->compression, j->clampU, j->clampV,
                          j->variance, j->keepMips, j->premul, 0);
            return j->result.obj != nullptr;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }
    void FlushSafe(Writer* w)
    {
        __try { g_origFlush(w); }
        __except (EXCEPTION_EXECUTE_HANDLER) {}
    }

    DWORD WINAPI Worker(void*)
    {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        for (;;)
        {
            Job* j = nullptr;
            {
                Locked l;
                while (S.queue.empty() && !S.stop) SleepConditionVariableSRW(&S.work, &S.lock, INFINITE, 0);
                if (S.queue.empty()) break;
                j = S.queue.front(); S.queue.pop_front();
                ++S.running;
            }
            if (j->write) { FlushSafe(&j->writer); CloseHandle(j->writer.file); }
            else
            {
                const std::string source = j->breakIt ? j->path + ".missing.png" : j->path;
                const MsvcStr name = Str(j->name), path = Str(source);
                j->failed = !ConvertSafe(j, &name, &path);
            }
            const bool write = j->write;
            if (write) delete j;
            {
                Locked l;
                if (!write) S.finished.push_back(j);
                --S.running;
            }
            WakeAllConditionVariable(&S.done);
        }
        if (SUCCEEDED(com)) CoUninitialize();
        return 0;
    }

    void Queue(Job* j)
    {
        if (g_workers.empty())
        {
            SYSTEM_INFO si; GetSystemInfo(&si);
            const int n = std::min(6, std::max(2, int(si.dwNumberOfProcessors) / 2));
            for (int i = 0; i < n; ++i) if (HANDLE t = CreateThread(nullptr, 0, &Worker, nullptr, 0, nullptr)) g_workers.push_back(t);
        }
        {
            Locked l;
            if (j->write) S.queue.push_front(j); else S.queue.push_back(j);
        }
        WakeConditionVariable(&S.work);
    }

    // ---- the stand-in image ----
    // its size stays 1x1 until the texture is in: APE evaluates a material's constants from GDT text, not from its images
    // 0 grey, 1 flat normal, 2 mid value
    ID3D11ShaderResourceView* StandIn(int semantic)
    {
        ID3D11Device* dev = g_device ? *g_device : nullptr;
        if (!dev) return nullptr;
        const int k = semantic == 2 ? 1 : semantic == 0 ? 0 : 2;
        if (!g_flat[k])
        {
            static const uint32_t colors[3] = {0xFF808080, 0xFFFF8080, 0xFF808080};
            D3D11_TEXTURE2D_DESC d = {};
            d.Width = d.Height = d.MipLevels = d.ArraySize = d.SampleDesc.Count = 1;
            d.Format = k == 0 ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
            d.Usage = D3D11_USAGE_IMMUTABLE; d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            const D3D11_SUBRESOURCE_DATA s = {&colors[k], 4, 0};
            if (FAILED(dev->CreateTexture2D(&d, &s, &g_flat[k]))) return nullptr;
        }
        ID3D11ShaderResourceView* v = nullptr;
        return SUCCEEDED(dev->CreateShaderResourceView(g_flat[k], nullptr, &v)) ? v : nullptr;
    }

    bool EndsWith(const std::string& s, const char* e) { const size_t n = strlen(e); return s.size() > n && !s.compare(s.size() - n, n, e); }

    // the main thread builds APE's string constants once, two workers must not. False: the device allows one thread only
    bool Prime()
    {
        if (g_primed) return true;
        ID3D11Device* dev = *g_device;
        if (!dev || (dev->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED)) return false;
        ID3D11DeviceContext* ctx = nullptr;
        dev->GetImmediateContext(&ctx);
        if (ctx) { ctx->QueryInterface(__uuidof(ID3D11Multithread), reinterpret_cast<void**>(&g_guard)); ctx->Release(); }
        if (!g_guard) return false;
        for (uintptr_t a : kStrings) reinterpret_cast<void* (*)()>(Ape(a))();
        return g_primed = true;
    }

    void Pending(int by)
    {
        const bool was = g_pending > 0;
        g_pending += by;
        if (!was && g_pending > 0) { g_batch = 0; g_batchStart = GetTickCount64(); g_guardWas = g_guard->SetMultithreadProtected(TRUE); }
        if (was && !g_pending) g_guard->SetMultithreadProtected(g_guardWas);
    }

    Shared* hk_Convert(Shared* out, const MsvcStr* name, const MsvcStr* path, int type, int semantic, int alpha, int mipBase, int mipMethod,
                       int compression, uint8_t clampU, uint8_t clampV, int variance, uint8_t keepMips, uint8_t premul, int deferred)
    {
        auto direct = [&] { return g_origConvert(out, name, path, type, semantic, alpha, mipBase, mipMethod, compression, clampU, clampV, variance, keepMips, premul, deferred); };
        if (!OnMain() || !g_forMaterial || !g_on || deferred) return direct();
        ++g_direct;
        if (type != 0) { ++g_left[0]; return direct(); }   // cube maps are made of several files
        // the string constants this path needs are built by APE's own first run
        if (!(*g_guardSep & 1) || (compression == kUncompressed && !(*g_guardUncomp & 1)) || (premul && !(*g_guardPremul & 1))) { ++g_left[1]; return direct(); }
        const std::string p = Text(path);
        static const char* const kinds[] = {".png", ".tif", ".tiff", ".jpg", ".jpeg"};
        if (p.empty() || p[0] == '$' || p.find(',') != std::string::npos || g_bad.count(p)
            || std::none_of(std::begin(kinds), std::end(kinds), [&](const char* k) { return EndsWith(p, k); })
            || GetFileAttributesA((g_root + p).c_str()) == INVALID_FILE_ATTRIBUTES) { ++g_left[2]; return direct(); }
        ID3D11ShaderResourceView* view = Prime() ? StandIn(semantic) : nullptr;
        if (!view) return direct();
        g_origConvert(out, name, path, type, semantic, alpha, mipBase, mipMethod, compression, clampU, clampV, variance, keepMips, premul, 1);
        if (!out->obj) { view->Release(); return direct(); }
        uint8_t* img = out->obj;
        for (size_t at : {kImgWidth, kImgHeight, kImgDepth, kImgMips}) *reinterpret_cast<uint32_t*>(img + at) = 1;
        *reinterpret_cast<ID3D11ShaderResourceView**>(img + kImgSrv) = view;   // the image owns this reference
        img[kImgStale] = 0;
        view->AddRef();                                                        // ours, so the address stays unique while it is a key

        Job* j = new Job;
        j->name = Text(name); j->path = p;
        j->type = type; j->semantic = semantic; j->alpha = alpha; j->mipBase = mipBase; j->mipMethod = mipMethod; j->compression = compression;
        j->variance = variance; j->clampU = clampU; j->clampV = clampV; j->keepMips = keepMips; j->premul = premul;
        j->stub = Copy(*out); j->view = view;
        if (g_breakNext > 0) { --g_breakNext; j->breakIt = true; }
        g_views[view].stub = Copy(*out);
        --g_direct; ++g_streamed;
        Pending(1);
        ++g_batch;
        Queue(j);
        return out;
    }

    bool Collect();
    // a caller that reads the image's view itself gets the finished texture
    void WaitFor(const Shared* image)
    {
        ID3D11ShaderResourceView* view = image && image->obj ? *reinterpret_cast<ID3D11ShaderResourceView**>(image->obj + kImgSrv) : nullptr;
        const auto it = g_views.find(view);
        if (it == g_views.end() || it->second.ready || it->second.failed) return;
        {
            Locked l;
            const auto at = std::find_if(S.queue.begin(), S.queue.end(), [&](const Job* j) { return !j->write && j->view == view; });
            if (at != S.queue.end()) { Job* j = *at; S.queue.erase(at); S.queue.push_front(j); }
        }
        while (!it->second.ready && !it->second.failed)
        {
            if (Collect()) continue;
            Locked l;
            if (S.finished.empty()) SleepConditionVariableSRW(&S.done, &S.lock, 1000, 0);
        }
    }

    void* hk_LoadImage(void* out, void* name, int deferred)
    {
        if (!OnMain()) return g_origLoad(out, name, deferred);
        if (_ReturnAddress() != g_materialRet)
        {
            void* r = g_origLoad(out, name, deferred);
            if (g_pending > 0) WaitFor(static_cast<const Shared*>(out));
            return r;
        }
        g_forMaterial = true;
        void* r = g_origLoad(out, name, deferred);
        g_forMaterial = false;
        return r;
    }

    // the main thread's cache files (meshes first of all) are compressed and written by a worker
    void hk_Flush(Writer* w)
    {
        HANDLE dup = nullptr;
        if (!g_on || !OnMain() || *g_sharedCache || w->end - w->begin < 16384 || !DuplicateHandle(GetCurrentProcess(), w->file, GetCurrentProcess(), &dup, 0, FALSE, DUPLICATE_SAME_ACCESS))
        {
            g_origFlush(w);
            return;
        }
        Job* j = new Job;
        j->write = true;
        j->writer = *w;
        j->writer.file = dup;
        w->begin = w->end = w->cap = nullptr;
        ++g_writes;
        Queue(j);
    }

    // ---- finished textures ----
    void Patch(uint8_t* material, int tech)
    {
        __try
        {
            uint8_t* args = material ? *reinterpret_cast<uint8_t**>(material + kMatArgs + 16 * size_t(tech)) : nullptr;
            if (!args) return;
            for (int s = 0; s < 5; ++s)
            {
                uint8_t* stage = args + kArgStage + kStageSize * size_t(s);
                auto* at = *reinterpret_cast<ID3D11ShaderResourceView***>(stage + kStageViews);
                auto* end = *reinterpret_cast<ID3D11ShaderResourceView***>(stage + kStageViews + 8);
                for (; at < end; ++at)
                {
                    const auto it = g_views.find(*at);
                    if (it == g_views.end() || !it->second.ready) continue;
                    *at = *reinterpret_cast<ID3D11ShaderResourceView**>(it->second.stub.obj + kImgSrv);
                    *g_argsCache = nullptr;
                    ++g_patched;
                }
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {}
    }

    void hk_Bind(void* material, int vertexType, int tech)
    {
        if (!g_views.empty()) Patch(static_cast<uint8_t*>(material), tech);
        (g_nextBind ? g_nextBind : g_origBind)(material, vertexType, tech);
    }

    void Finish(Job* j)
    {
        Pending(-1);
        const auto it = g_views.find(j->view);
        if (j->failed)
        {
            ++g_failed;
            g_bad.insert(j->path);
            if (it != g_views.end()) it->second.failed = true;
            rp::Log("texstream: '%s' did not convert", j->path.c_str());
        }
        else
        {
            uint8_t t[kImgStale - kImgFlags];
            memcpy(t, j->stub.obj + kImgFlags, sizeof t);
            memcpy(j->stub.obj + kImgFlags, j->result.obj + kImgFlags, sizeof t);
            memcpy(j->result.obj + kImgFlags, t, sizeof t);   // its release frees the stand-in's reference
            if (it != g_views.end()) it->second.ready = true;
        }
        Release(j->result);
        Release(j->stub);
        delete j;
        if (!g_pending) rp::Log("texstream: %d textures in %llu ms", g_batch, GetTickCount64() - g_batchStart);
    }

    bool Collect()
    {
        std::vector<Job*> got;
        { Locked l; got.swap(S.finished); }
        for (Job* j : got) Finish(j);
        return !got.empty();
    }

    // jobs and stand-ins nothing but us holds: APE moved on to another asset
    void Purge()
    {
        std::vector<Job*> drop;
        {
            Locked l;
            for (auto it = S.queue.begin(); it != S.queue.end();)
                if (!(*it)->write && Uses((*it)->stub) <= 2) { drop.push_back(*it); it = S.queue.erase(it); } else ++it;
        }
        for (Job* j : drop) { Pending(-1); ++g_dropped; Release(j->stub); delete j; }
        for (auto it = g_views.begin(); it != g_views.end();)
            if (Uses(it->second.stub) <= 1) { Release(it->second.stub); it->first->Release(); it = g_views.erase(it); } else ++it;
    }

    bool StartsFunction(void* f)
    {
        DWORD64 base = 0;
        PRUNTIME_FUNCTION fn = f ? RtlLookupFunctionEntry(DWORD64(f), &base, nullptr) : nullptr;
        return fn && base + fn->BeginAddress == DWORD64(f);
    }
}

void Install()
{
    g_on = rp::ConfigGetBool("preview", "async_textures", true);
    g_main = GetCurrentThreadId();
    char root[MAX_PATH] = {};
    GetEnvironmentVariableA("TA_GAME_PATH", root, MAX_PATH);
    g_root = root;
    if (!g_root.empty() && g_root.back() != '\\' && g_root.back() != '/') g_root += '\\';
    void *load = Ape(kLoadImage), *convert = Ape(kConvert), *flush = Ape(kCacheFlush);
    void *count = Ape(kCount), *uncount = Ape(kUncount);
    g_bind = Ape(kBind);
    g_sharedCache = static_cast<const uint64_t*>(Ape(kSharedCache));
    const uint8_t* call = static_cast<const uint8_t*>(Ape(kMaterialCall));
    g_materialRet = const_cast<uint8_t*>(call) + 5;
    g_argsCache = static_cast<void**>(Ape(kArgsCache));
    g_device = static_cast<ID3D11Device**>(Ape(kDevice));
    g_guardSep = static_cast<uint32_t*>(Ape(kGuardSep)); g_guardUncomp = static_cast<uint32_t*>(Ape(kGuardUncomp)); g_guardPremul = static_cast<uint32_t*>(Ape(kGuardPremul));
    bool found = !g_root.empty() && StartsFunction(load) && StartsFunction(convert) && StartsFunction(flush) && StartsFunction(g_bind) && StartsFunction(count) && StartsFunction(uncount) && g_sharedCache && call && *call == 0xE8 && g_argsCache && g_device;
    for (uintptr_t a : kStrings) found = found && StartsFunction(Ape(a));
    // the converter last: without the others it must stay APE's
    g_ready = found && rp::host->Detour(rp::self, count, reinterpret_cast<void*>(&hk_Count), reinterpret_cast<void**>(&g_origCount))
           && rp::host->Detour(rp::self, uncount, reinterpret_cast<void*>(&hk_Uncount), reinterpret_cast<void**>(&g_origUncount))
           && rp::host->Detour(rp::self, g_bind, reinterpret_cast<void*>(&hk_Bind), reinterpret_cast<void**>(&g_origBind))
           && rp::host->Detour(rp::self, flush, reinterpret_cast<void*>(&hk_Flush), reinterpret_cast<void**>(&g_origFlush))
           && rp::host->Detour(rp::self, load, reinterpret_cast<void*>(&hk_LoadImage), reinterpret_cast<void**>(&g_origLoad))
           && rp::host->Detour(rp::self, convert, reinterpret_cast<void*>(&hk_Convert), reinterpret_cast<void**>(&g_origConvert));
    rp::Log("texstream: %s", !found ? "APE binary not recognised, off" : g_ready ? (g_on ? "detours ok" : "detours ok, async_textures=0") : "detour FAILED");
}

bool HookBind(void* target, void* detour, void** original)
{
    if (!g_origBind) return rp::host->Detour(rp::self, target, detour, original) != 0;
    *original = reinterpret_cast<void*>(g_origBind);
    g_nextBind = reinterpret_cast<BindFn>(detour);
    return true;
}

void Settle()
{
    const ULONGLONG until = GetTickCount64() + 120;
    while (g_pending > 0)
    {
        if (Collect()) continue;
        const ULONGLONG now = GetTickCount64();
        if (now >= until) break;
        Locked l;
        if (S.finished.empty()) SleepConditionVariableSRW(&S.done, &S.lock, DWORD(until - now), 0);
    }
}

void AfterFrame()
{
    if (g_pending <= 0) return;
    char t[64];
    snprintf(t, sizeof t, "Converting textures: %d of %d", g_batch - g_pending, g_batch);
    const float white[4] = {1, 1, 1, 1};
    ba::previewinfo::Text(t, 10, ba::previewinfo::TextBottom() + 14, white);
}

void Tick()
{
    if (!g_ready) return;
    if (g_pending > 0 && Collect()) ba::previewinfo::Refresh();
    const ULONGLONG now = GetTickCount64();
    if (now < g_purgeAt || g_views.empty()) return;
    g_purgeAt = now + 250;
    Purge();
}

void Shutdown()
{
    if (g_workers.empty()) return;
    { Locked l; S.stop = true; }
    WakeAllConditionVariable(&S.work);
    WaitForMultipleObjects(DWORD(g_workers.size()), g_workers.data(), TRUE, INFINITE);
    for (HANDLE t : g_workers) CloseHandle(t);
    g_workers.clear();
    Collect();
    Purge();
    for (auto& [view, entry] : g_views) Release(entry.stub);   // the view keeps our reference: a material may still hold the bare pointer
    g_views.clear();
    if (g_guard) g_guard->Release();
    g_guard = nullptr;
    g_primed = false;
}

bool Command(const std::string& c, std::string& reply)
{
    if (c.rfind("texstream", 0) != 0) return false;
    const std::string arg = c.size() > 10 ? c.substr(10) : "";
    if (arg == "0" || arg == "1") g_on = arg == "1";
    if (arg.compare(0, 6, "break ") == 0) g_breakNext = atoi(arg.c_str() + 6);
    size_t queued = 0;
    { Locked l; queued = S.queue.size(); }
    char b[320];
    snprintf(b, sizeof b, "texstream %s, %d workers, %d pending (%zu queued), %u streamed, %u by APE (%u cube, %u first, %u source), %u dropped, %u failed, %u views swapped, %zu stand-ins, %u cache files written in the background",
             !g_ready ? "FAILED" : g_on ? "on" : "off", int(g_workers.size()), g_pending, queued, g_streamed, g_direct, g_left[0], g_left[1], g_left[2], g_dropped, g_failed, g_patched, g_views.size(), g_writes);
    reply = b;
    return true;
}
}
