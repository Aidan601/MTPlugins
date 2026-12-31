// Dynamic buffer twins: Map on one of Radiant's big dynamic vertex or index buffers returns a write-watched copy,
// Unmap copies the written pages to a default-usage twin through a small scratch buffer, and the bind calls swap the twin in.
#include "modtools_plugin.hpp"
#include "dynbuffers.h"
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace br::dynbuffers
{
namespace
{
    const uintptr_t kDxContext = 0x145574210;   // ID3D11DeviceContext* (dx.context)
    enum { kSlots = 16, kWatchBatch = 4096 };
    const UINT   kMinBytes = 4u << 20;
    const size_t kPage = 4096;
    const size_t kMergeGap = 16 * kPage;        // two written runs this close go up as one
    const UINT   kScratchBytes = 1u << 20;
    const size_t kCursorSlack = 64 * 1024;
    const size_t kCursorWindow = 4u << 20;
    const uint64_t kFullLookMs = 2000;
    const uint64_t kCommitMargin = 4ull << 30;  // free commit that must stay after a copy is made
    const uint64_t kCommitDrop = 3ull << 30;    // twins are given back below this much free commit
    const uint64_t kWatchMs = 1000;
    const uint64_t kReturnMargin = 1ull << 30;  // free commit on top of the margin before twins come back
    const uint64_t kReturnMs = 20000;           // the room has to last this long, four times longer after each give back
    const uint64_t kReturnMaxMs = 1280000;
    const DWORD kIdleMs = 3000;                 // no mouse or keyboard input for this long, the way back holds the editor
    const UINT kSeedBytes = 64u << 20;          // read back in pieces of this size
    const UINT kTwinStart = 32u << 20;          // a twin covers the written part only, at least this much

    // {6B1F3D52-9C0E-4E4B-A1B7-52D4F0C3A9E1}
    const GUID kTagGuid = { 0x6b1f3d52, 0x9c0e, 0x4e4b, { 0xa1, 0xb7, 0x52, 0xd4, 0xf0, 0xc3, 0xa9, 0xe1 } };

    using CreateBufferFn = HRESULT (STDMETHODCALLTYPE *)(ID3D11Device*, const D3D11_BUFFER_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Buffer**);
    using MapFn    = HRESULT (STDMETHODCALLTYPE *)(ID3D11DeviceContext*, ID3D11Resource*, UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE*);
    using UnmapFn  = void (STDMETHODCALLTYPE *)(ID3D11DeviceContext*, ID3D11Resource*, UINT);
    using SetVBFn  = void (STDMETHODCALLTYPE *)(ID3D11DeviceContext*, UINT, UINT, ID3D11Buffer* const*, const UINT*, const UINT*);
    using SetIBFn  = void (STDMETHODCALLTYPE *)(ID3D11DeviceContext*, ID3D11Buffer*, DXGI_FORMAT, UINT);

    struct Slot
    {
        ID3D11Buffer* dyn;      // Radiant's buffer, nullptr = free slot
        ID3D11Buffer* twin;     // what draws read, nullptr until the first map
        uint8_t*      mem;      // what Radiant writes into
        UINT size, bind;
        UINT twinSize;          // the twin covers [0, twinSize), it grows with the written part
        bool outgrown;          // the twin could not grow, Radiant's own buffer takes over at Unmap
        UINT high;              // end of the written part
        bool fresh;             // holds nothing yet, so a new copy needs no content
        bool gaveUp;            // no twin could be made, the buffer stays Radiant's own
        bool wantsBack;         // gave up for lack of memory, a twin is made when there is room again
        bool ownMapped;         // Radiant's own buffer is mapped
        size_t cursor;          // end of the last written run
        size_t cold;            // the copy is out of the working set up to here
        uint64_t lastFull;      // tick of the last whole look
        bool mapped;
    };

    bool g_enabled = true;      // [performance] dynamic_buffers
    Slot g_slots[kSlots] = {};
    int  g_used = 0;            // slots [0, g_used) may be taken
    int  g_twins = 0;
    ID3D11DeviceContext** g_ctxGlobal = nullptr;
    ID3D11DeviceContext*  g_ctx = nullptr;
    ID3D11Device*         g_dev = nullptr;
    ID3D11Buffer*         g_scratch = nullptr;  // dynamic, carries one chunk to the GPU
    IDXGIAdapter3*        g_adapter = nullptr;  // video memory budget for the log, nullptr = unknown
    uint64_t g_twinBytes = 0;
    uint64_t g_lastWatch = 0, g_lastLook = 0, g_lastGiveBack = 0;
    uint64_t g_roomSince = 0;   // tick since when there is room for the twins to come back, 0 = none
    int g_giveBacks = 0, g_returns = 0, g_grown = 0;
    uint64_t g_testStart = 0;   // test harness: size a twin starts with, 0 = kTwinStart
    CreateBufferFn g_oCreateBuffer = nullptr;
    MapFn   g_oMap = nullptr;
    UnmapFn g_oUnmap = nullptr;
    SetVBFn g_oSetVB = nullptr;
    SetIBFn g_oSetIB = nullptr;
    bool g_tried = false, g_hooked = false;

    uint64_t g_maps = 0, g_uploads = 0, g_uploadBytes = 0, g_failed = 0, g_strays = 0;
    double g_workMs = 0;        // time spent finding and sending written pages
    double NowMs()
    {
        static LARGE_INTEGER freq = {};
        if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
        LARGE_INTEGER t; QueryPerformanceCounter(&t);
        return double(t.QuadPart) * 1000.0 / double(freq.QuadPart);
    }

    bool Memory(MEMORYSTATUSEX& ms)
    {
        ms = {}; ms.dwLength = sizeof ms;
        if (!GlobalMemoryStatusEx(&ms)) return false;
        return true;
    }

    Slot* Find(const void* res)
    {
        for (int i = 0; i < g_used; ++i)
            if (g_slots[i].dyn == res) return &g_slots[i];
        return nullptr;
    }

    void FreeSlot(Slot* s)
    {
        if (s->twin) { s->twin->Release(); --g_twins; g_twinBytes -= s->twinSize; }
        if (s->mem) VirtualFree(s->mem, 0, MEM_RELEASE);
        *s = Slot{};
        while (g_used > 0 && !g_slots[g_used - 1].dyn) --g_used;
    }

    // Rides on Radiant's buffer as private data: its last Release is the buffer's destruction
    struct Tag final : IUnknown
    {
        LONG refs = 1;
        ID3D11Buffer* dyn = nullptr;
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override
        {
            if (!out) return E_POINTER;
            if (iid == __uuidof(IUnknown)) { *out = this; AddRef(); return S_OK; }
            *out = nullptr;
            return E_NOINTERFACE;
        }
        ULONG STDMETHODCALLTYPE AddRef() override { return ULONG(InterlockedIncrement(&refs)); }
        ULONG STDMETHODCALLTYPE Release() override
        {
            const LONG n = InterlockedDecrement(&refs);
            if (n == 0)
            {
                if (Slot* s = Find(dyn)) FreeSlot(s);
                delete this;
            }
            return ULONG(n);
        }
    };

    Slot* Note(ID3D11Buffer* buf, const D3D11_BUFFER_DESC& bd, bool fresh)
    {
        Slot* s = nullptr;
        for (int i = 0; i < kSlots && !s; ++i)
            if (!g_slots[i].dyn) { s = &g_slots[i]; if (i >= g_used) g_used = i + 1; }
        if (!s) return nullptr;
        *s = Slot{};
        s->dyn = buf; s->size = bd.ByteWidth; s->bind = bd.BindFlags; s->fresh = fresh;
        Tag* tag = new Tag;
        tag->dyn = buf;
        buf->SetPrivateDataInterface(kTagGuid, tag);
        tag->Release();
        return s;
    }

    bool Wanted(const D3D11_BUFFER_DESC& bd)
    {
        return bd.Usage == D3D11_USAGE_DYNAMIC && bd.ByteWidth >= kMinBytes && (bd.BindFlags == D3D11_BIND_VERTEX_BUFFER || bd.BindFlags == D3D11_BIND_INDEX_BUFFER);
    }

    // Puts `to` wherever `from` is bound to the input assembler
    void Rebind(ID3D11Buffer* from, ID3D11Buffer* to)
    {
        ID3D11Buffer* vb[8] = {}; UINT strides[8] = {}, offsets[8] = {};
        g_ctx->IAGetVertexBuffers(0, 8, vb, strides, offsets);
        for (UINT i = 0; i < 8; ++i)
        {
            if (vb[i] == from) g_oSetVB(g_ctx, i, 1, &to, &strides[i], &offsets[i]);
            if (vb[i]) vb[i]->Release();
        }
        ID3D11Buffer* ib = nullptr; DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN; UINT off = 0;
        g_ctx->IAGetIndexBuffer(&ib, &fmt, &off);
        if (ib == from) g_oSetIB(g_ctx, to, fmt, off);
        if (ib) ib->Release();
    }

    // Gives the copy what Radiant's buffer holds, read back in pieces. Empty pages stay untouched, so they take no RAM.
    bool Seed(Slot* s)
    {
        D3D11_BUFFER_DESC sd = {};
        sd.ByteWidth = s->size < kSeedBytes ? s->size : kSeedBytes; sd.Usage = D3D11_USAGE_STAGING; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ID3D11Buffer* staging = nullptr;
        if (FAILED(g_oCreateBuffer(g_dev, &sd, nullptr, &staging)) || !staging) return false;
        static const uint8_t empty[kPage] = {};
        bool ok = true;
        s->high = 0;
        for (UINT at = 0; ok && at < s->size; at += sd.ByteWidth)
        {
            const UINT len = s->size - at < sd.ByteWidth ? s->size - at : sd.ByteWidth;
            const D3D11_BOX box = { at, 0, 0, at + len, 1, 1 };
            g_ctx->CopySubresourceRegion(staging, 0, 0, 0, 0, s->dyn, 0, &box);
            D3D11_MAPPED_SUBRESOURCE map = {};
            ok = SUCCEEDED(g_oMap(g_ctx, staging, 0, D3D11_MAP_READ, 0, &map)) && map.pData;
            if (!ok) break;
            const uint8_t* from = static_cast<const uint8_t*>(map.pData);
            for (UINT p = 0; p < len; p += UINT(kPage))
            {
                const UINT n = len - p < kPage ? len - p : UINT(kPage);
                if (!memcmp(from + p, empty, n)) continue;
                memcpy(s->mem + at + p, from + p, n);
                s->high = at + p + n;
            }
            g_oUnmap(g_ctx, staging, 0);
        }
        if (ok)
        {
            ResetWriteWatch(s->mem, s->size);
            s->cursor = s->high;
        }
        staging->Release();
        return ok;
    }

    bool Vram(DXGI_QUERY_VIDEO_MEMORY_INFO& vi)
    {
        return g_adapter && SUCCEEDED(g_adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &vi)) && vi.Budget;
    }

    // Room to spare over the written part, so a twin seldom grows
    UINT TwinSize(const Slot* s, uint64_t written)
    {
        const uint64_t least = g_testStart ? g_testStart : kTwinStart;
        uint64_t n = written < (128u << 20) ? written * 2 : written + written / 4;
        if (n < least) n = least;
        n = (n + 0xFFFF) & ~0xFFFFull;
        return n > s->size ? s->size : UINT(n);
    }

    // Empty when a copy of `size` bytes fits, else why not. RAM does not count: Windows pages the copy out.
    // Neither does video memory: a twin is never bigger than the buffer Radiant draws from without it.
    std::string NoRoom(uint64_t size)
    {
        char why[160] = {};
        MEMORYSTATUSEX ms;
        if (!Memory(ms)) snprintf(why, sizeof why, "memory status unknown");
        else if (ms.ullAvailPageFile < size + kCommitMargin) snprintf(why, sizeof why, "free commit %llu MB", ms.ullAvailPageFile >> 20);
        return why;
    }

    ID3D11Buffer* NewTwin(const Slot* s, UINT bytes)
    {
        D3D11_BUFFER_DESC bd = {};
        bd.ByteWidth = bytes; bd.Usage = D3D11_USAGE_DEFAULT; bd.BindFlags = s->bind;
        ID3D11Buffer* twin = nullptr;
        return SUCCEEDED(g_oCreateBuffer(g_dev, &bd, nullptr, &twin)) ? twin : nullptr;
    }

    // Makes the twin reach `end`, what it holds moves over on the GPU
    bool Grow(Slot* s, size_t end)
    {
        const UINT bytes = TwinSize(s, end);
        const std::string why = NoRoom(0);
        ID3D11Buffer* bigger = why.empty() ? NewTwin(s, bytes) : nullptr;
        if (!bigger)
        {
            rp::Log("dynbuf: the twin of the %u MB buffer cannot grow to %u MB (%s)", s->size >> 20, bytes >> 20, why.empty() ? "allocation failed" : why.c_str());
            return false;
        }
        const D3D11_BOX box = { 0, 0, 0, s->twinSize, 1, 1 };
        g_ctx->CopySubresourceRegion(bigger, 0, 0, 0, 0, s->twin, 0, &box);
        Rebind(s->twin, bigger);
        s->twin->Release(); s->twin = bigger;
        g_twinBytes += bytes - s->twinSize;
        s->twinSize = bytes;
        ++g_grown;
        return true;
    }

    bool StartTwin(Slot* s)
    {
        if (!g_scratch)
        {
            D3D11_BUFFER_DESC sd = {};
            sd.ByteWidth = kScratchBytes; sd.Usage = D3D11_USAGE_DYNAMIC; sd.BindFlags = D3D11_BIND_VERTEX_BUFFER; sd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            if (FAILED(g_oCreateBuffer(g_dev, &sd, nullptr, &g_scratch))) { g_scratch = nullptr; ++g_failed; return false; }
        }
        const std::string why = NoRoom(s->size);
        if (!why.empty())
        {
            s->wantsBack = true;
            ++g_failed;
            rp::Log("dynbuf: no twin for the %u MB buffer %p (%s), it stays Radiant's own", s->size >> 20, static_cast<void*>(s->dyn), why.c_str());
            return false;
        }
        s->mem = static_cast<uint8_t*>(VirtualAlloc(nullptr, s->size, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE));
        if (s->fresh) s->high = 0;
        const bool filled = s->mem && (s->fresh || Seed(s));
        s->twinSize = TwinSize(s, s->high);
        s->twin = filled ? NewTwin(s, s->twinSize) : nullptr;
        if (!s->twin)
        {
            if (s->mem) { VirtualFree(s->mem, 0, MEM_RELEASE); s->mem = nullptr; }
            s->twinSize = 0;
            ++g_failed;
            rp::Log("dynbuf: no twin for the %u MB buffer %p (allocation failed), it stays Radiant's own", s->size >> 20, static_cast<void*>(s->dyn));
            return false;
        }
        if (!s->fresh)
        {
            const D3D11_BOX box = { 0, 0, 0, s->twinSize, 1, 1 };
            g_ctx->CopySubresourceRegion(s->twin, 0, 0, 0, 0, s->dyn, 0, &box);
        }
        ++g_twins;
        g_twinBytes += s->twinSize;
        s->cold = 0;
        Rebind(s->dyn, s->twin);
        MEMORYSTATUSEX after = {}; after.dwLength = sizeof after;
        GlobalMemoryStatusEx(&after);
        rp::Log("dynbuf: %u MB %s buffer %p drawn from a twin of %u MB (%llu MB free commit left)", s->size >> 20,
                s->bind == D3D11_BIND_VERTEX_BUFFER ? "vertex" : "index", static_cast<void*>(s->dyn), s->twinSize >> 20,
                (unsigned long long)(after.ullAvailPageFile >> 20));
        return true;
    }

    // Copies [begin, end) of the copy into the twin on the GPU, in command order
    void Send(Slot* s, size_t begin, size_t end)
    {
        while (begin < end)
        {
            const UINT len = UINT(end - begin < kScratchBytes ? end - begin : kScratchBytes);
            D3D11_MAPPED_SUBRESOURCE map = {};
            if (FAILED(g_oMap(g_ctx, g_scratch, 0, D3D11_MAP_WRITE_DISCARD, 0, &map)) || !map.pData) return;
            memcpy(map.pData, s->mem + begin, len);
            g_oUnmap(g_ctx, g_scratch, 0);
            const D3D11_BOX box = { 0, 0, 0, len, 1, 1 };
            g_ctx->CopySubresourceRegion(s->twin, 0, UINT(begin), 0, 0, g_scratch, 0, &box);
            ++g_uploads; g_uploadBytes += len;
            begin += len;
        }
    }

    // Sends the written pages of [from, to) to the twin, returns how many there were
    size_t SendWritten(Slot* s, size_t from, size_t to)
    {
        void* pages[kWatchBatch];
        size_t total = 0;
        for (;;)
        {
            ULONG_PTR count = kWatchBatch; DWORD gran = 0;
            if (GetWriteWatch(WRITE_WATCH_FLAG_RESET, s->mem + from, to - from, pages, &count, &gran) != 0 || !count) return total;
            total += count;
            size_t begin = 0, end = 0;
            for (ULONG_PTR i = 0; i <= count; ++i)
            {
                const size_t at = i < count ? size_t(static_cast<uint8_t*>(pages[i]) - s->mem) : SIZE_MAX;
                if (end && at <= end + kMergeGap) { end = at + kPage; continue; }
                if (end)
                {
                    if (end > s->size) end = s->size;
                    if (end > s->twinSize && !s->outgrown && !Grow(s, end)) s->outgrown = true;
                    if (!s->outgrown) Send(s, begin, end);
                    if (end > s->high) s->high = UINT(end);
                    s->cursor = end;
                }
                begin = at; end = at + kPage;
            }
            if (count < kWatchBatch) return total;
        }
    }

    // Radiant appends, so the written pages sit at the cursor. The whole buffer is looked at when they do not, and now and then.
    void Upload(Slot* s)
    {
        const double t0 = NowMs();
        const uint64_t now = GetTickCount64();
        size_t found = 0;
        size_t from = s->cursor > kCursorSlack ? s->cursor - kCursorSlack : 0;
        for (;;)
        {
            const size_t to = from + kCursorWindow < s->size ? from + kCursorWindow : s->size;
            const size_t n = SendWritten(s, from, to);
            found += n;
            if (!n || to == s->size || s->cursor + kPage < to) break;
            from = to;
        }
        if (!found || now - s->lastFull > kFullLookMs)
        {
            if (SendWritten(s, 0, s->size) && found) ++g_strays;
            s->lastFull = now;
        }
        g_workMs += NowMs() - t0;
    }

    void Watch();
    void DropTwin(Slot* s);

    HRESULT STDMETHODCALLTYPE hk_CreateBuffer(ID3D11Device* dev, const D3D11_BUFFER_DESC* desc, const D3D11_SUBRESOURCE_DATA* init, ID3D11Buffer** out)
    {
        const HRESULT hr = g_oCreateBuffer(dev, desc, init, out);
        if (g_enabled && SUCCEEDED(hr) && desc && out && *out && !init && dev == g_dev && Wanted(*desc)) Note(*out, *desc, true);
        return hr;
    }

    HRESULT STDMETHODCALLTYPE hk_Map(ID3D11DeviceContext* ctx, ID3D11Resource* res, UINT sub, D3D11_MAP type, UINT flags, D3D11_MAPPED_SUBRESOURCE* out)
    {
        if (ctx != g_ctx || !out || (!g_used && !g_enabled)) return g_oMap(ctx, res, sub, type, flags, out);
        Slot* s = Find(res);
        if (!s && g_enabled && res && (type == D3D11_MAP_WRITE_DISCARD || type == D3D11_MAP_WRITE_NO_OVERWRITE))
        {
            // a buffer from before the hooks
            D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
            res->GetType(&dim);
            if (dim == D3D11_RESOURCE_DIMENSION_BUFFER)
            {
                D3D11_BUFFER_DESC bd = {};
                static_cast<ID3D11Buffer*>(res)->GetDesc(&bd);
                if (Wanted(bd)) s = Note(static_cast<ID3D11Buffer*>(res), bd, false);
            }
        }
        if (!s) return g_oMap(ctx, res, sub, type, flags, out);
        if (!s->twin)
        {
            if (type == D3D11_MAP_WRITE_DISCARD) s->fresh = true;
            if (!g_enabled || s->gaveUp || !StartTwin(s))
            {
                if (g_enabled) s->gaveUp = true;
                s->fresh = false;
                const HRESULT hr = g_oMap(ctx, res, sub, type, flags, out);
                s->ownMapped = SUCCEEDED(hr);
                return hr;
            }
        }
        s->mapped = true;
        if (type == D3D11_MAP_WRITE_DISCARD) s->cursor = 0;
        ++g_maps;
        out->pData = s->mem; out->RowPitch = s->size; out->DepthPitch = s->size;
        return S_OK;
    }

    void STDMETHODCALLTYPE hk_Unmap(ID3D11DeviceContext* ctx, ID3D11Resource* res, UINT sub)
    {
        if (g_used && ctx == g_ctx)
        {
            Slot* s = Find(res);
            if (s) s->ownMapped = false;
            // Watch() also runs here, not only on the tick: one draw can hold the main thread for seconds while
            // memory runs out, and no twin is mapped at this point.
            if (s && s->mapped) { s->mapped = false; Upload(s);
                if (s->outgrown) { DropTwin(s); s->gaveUp = s->wantsBack = true; }
                Watch(); return; }
        }
        g_oUnmap(ctx, res, sub);
    }

    void STDMETHODCALLTYPE hk_SetVB(ID3D11DeviceContext* ctx, UINT start, UINT n, ID3D11Buffer* const* bufs, const UINT* strides, const UINT* offsets)
    {
        if (g_twins && ctx == g_ctx && bufs && n <= D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT)
        {
            for (UINT i = 0; i < n; ++i)
            {
                const Slot* s = bufs[i] ? Find(bufs[i]) : nullptr;
                if (!s || !s->twin) continue;
                ID3D11Buffer* swapped[D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT];
                for (UINT k = 0; k < n; ++k)
                {
                    const Slot* t = bufs[k] ? Find(bufs[k]) : nullptr;
                    swapped[k] = t && t->twin ? t->twin : bufs[k];
                }
                g_oSetVB(ctx, start, n, swapped, strides, offsets);
                return;
            }
        }
        g_oSetVB(ctx, start, n, bufs, strides, offsets);
    }

    void STDMETHODCALLTYPE hk_SetIB(ID3D11DeviceContext* ctx, ID3D11Buffer* buf, DXGI_FORMAT fmt, UINT off)
    {
        if (g_twins && ctx == g_ctx && buf)
        {
            const Slot* s = Find(buf);
            if (s && s->twin) buf = s->twin;
        }
        g_oSetIB(ctx, buf, fmt, off);
    }

    // DXVK maps dynamic buffers straight into GPU memory
    bool NativeD3D11()
    {
        const HMODULE mod = GetModuleHandleW(L"d3d11.dll");
        wchar_t path[MAX_PATH] = {}, sys[MAX_PATH] = {};
        if (!mod || !GetModuleFileNameW(mod, path, MAX_PATH) || !GetSystemDirectoryW(sys, MAX_PATH)) return false;
        return _wcsnicmp(path, sys, wcslen(sys)) == 0;
    }

    // Radiant's own buffer gets the twin's content back
    void Restore(Slot* s)
    {
        if (!s->twin) return;
        D3D11_MAPPED_SUBRESOURCE map = {};
        if (SUCCEEDED(g_oMap(g_ctx, s->dyn, 0, D3D11_MAP_WRITE_DISCARD, 0, &map)) && map.pData)
        {
            memcpy(map.pData, s->mem, s->high);
            g_oUnmap(g_ctx, s->dyn, 0);
        }
        Rebind(s->twin, s->dyn);
    }

    // Radiant's own buffer takes over again
    void DropTwin(Slot* s)
    {
        Restore(s);
        s->twin->Release(); s->twin = nullptr; --g_twins; g_twinBytes -= s->twinSize; s->twinSize = 0; s->outgrown = false;
        VirtualFree(s->mem, 0, MEM_RELEASE); s->mem = nullptr;
        s->fresh = false; s->mapped = false;
    }

    // Written pages are only read again when a twin is given back: they leave the working set, but for the last ones
    void Cool(Slot* s)
    {
        if (s->size < kSeedBytes || s->mapped) return;
        const size_t end = s->cursor > kCursorWindow ? (s->cursor - kCursorWindow) & ~(kPage - 1) : 0;
        if (end < s->cold) s->cold = end;
        if (end > s->cold) { VirtualUnlock(s->mem + s->cold, end - s->cold); s->cold = end; }
    }

    // Gives every twin back when commit runs short. Not for video memory or RAM: Radiant's own buffers take more of the first, the copies are paged out.
    void Watch()
    {
        const uint64_t now = GetTickCount64();
        if (now - g_lastWatch < kWatchMs) return;
        g_lastWatch = now;
        for (int i = 0; i < g_used; ++i) if (g_slots[i].twin) Cool(&g_slots[i]);
        char why[160] = {};
        MEMORYSTATUSEX ms;
        const bool mem = Memory(ms);
        // A machine runs out of commit while free RAM still looks healthy (standby pages count as free, commit does not),
        // and an allocation Radiant does not check then kills the editor.
        if (mem && ms.ullAvailPageFile < kCommitDrop)
            snprintf(why, sizeof why, "free commit %llu MB", ms.ullAvailPageFile >> 20);
        if (!why[0]) return;
        const uint64_t bytes = g_twinBytes;
        for (int i = 0; i < g_used; ++i)
            if (g_slots[i].dyn && g_slots[i].twin && !g_slots[i].mapped) { DropTwin(&g_slots[i]); g_slots[i].gaveUp = g_slots[i].wantsBack = true; }
        if (now - g_lastGiveBack > kReturnMs) ++g_giveBacks;   // a mapped buffer follows a moment later, that is the same one
        g_lastGiveBack = now;
        g_roomSince = 0;
        rp::Log("dynbuf: %s, %llu MB of twins given back, Radiant draws its own buffers", why, (unsigned long long)((bytes - g_twinBytes) >> 20));
    }

    // Makes the twins again that were given up for lack of memory, once there has been room for a while and nobody works
    void Return()
    {
        const uint64_t now = GetTickCount64();
        if (now - g_lastLook < kWatchMs) return;
        g_lastLook = now;
        uint64_t bytes = 0;
        for (int i = 0; i < g_used; ++i)
            if (g_slots[i].dyn && !g_slots[i].twin && g_slots[i].wantsBack) bytes += g_slots[i].size;
        if (!bytes) return;
        MEMORYSTATUSEX ms;
        const bool room = Memory(ms) && ms.ullAvailPageFile >= bytes + kCommitMargin + kReturnMargin;
        if (!room) { g_roomSince = 0; return; }
        if (!g_roomSince) { g_roomSince = now; return; }
        uint64_t wait = kReturnMs;
        for (int i = 1; i < g_giveBacks && wait < kReturnMaxMs; ++i) wait *= 4;
        LASTINPUTINFO in = { sizeof in };
        if (now - g_roomSince < wait || !GetLastInputInfo(&in) || GetTickCount() - in.dwTime < kIdleMs) return;
        const double t0 = NowMs();
        const uint64_t before = g_twinBytes;
        for (int i = 0; i < g_used; ++i)
        {
            Slot* s = &g_slots[i];
            if (!s->dyn || s->twin || !s->wantsBack || s->ownMapped) continue;
            s->fresh = false;
            s->gaveUp = s->wantsBack = !StartTwin(s);
        }
        g_roomSince = 0;
        if (g_twinBytes == before) { ++g_giveBacks; return; }
        ++g_returns;
        rp::Log("dynbuf: room again, %llu MB of twins back in %.0f ms", (unsigned long long)((g_twinBytes - before) >> 20), NowMs() - t0);
    }

    std::string Status()
    {
        char buf[600];
        DXGI_QUERY_VIDEO_MEMORY_INFO vi = {};
        const bool vram = Vram(vi);
        int n = snprintf(buf, sizeof buf, "dynamic_buffers=%d hooked=%d twins=%d (%llu MB) vram=%llu/%llu MB maps=%llu uploads=%llu (%.1f MB) failed=%llu strays=%llu work=%.0f ms given_back=%d returned=%d grown=%d",
                         g_enabled ? 1 : 0, g_hooked ? 1 : 0, g_twins, (unsigned long long)(g_twinBytes >> 20),
                         (unsigned long long)(vram ? vi.CurrentUsage >> 20 : 0), (unsigned long long)(vram ? vi.Budget >> 20 : 0), (unsigned long long)g_maps, (unsigned long long)g_uploads, double(g_uploadBytes) / 1048576.0, (unsigned long long)g_failed, (unsigned long long)g_strays, g_workMs, g_giveBacks, g_returns, g_grown);
        for (int i = 0; i < g_used && n > 0 && n < int(sizeof buf) - 64; ++i)
            if (g_slots[i].dyn)
                n += snprintf(buf + n, sizeof buf - n, "; %u MB %s %s of %u MB, written to %u MB", g_slots[i].size >> 20, g_slots[i].bind == D3D11_BIND_VERTEX_BUFFER ? "vertex" : "index",
                              g_slots[i].twin ? "twin" : g_slots[i].wantsBack ? "own for now" : "own", (g_slots[i].twin ? g_slots[i].twinSize : g_slots[i].size) >> 20, g_slots[i].high >> 20);
        return buf;
    }
}

void Setup()
{
    // the headless light build draws nothing
    g_enabled = rp::ConfigGetBool("performance", "dynamic_buffers", true) && !wcsstr(GetCommandLineW(), L" -led");
    g_ctxGlobal = static_cast<ID3D11DeviceContext**>(rp::host->RadiantAddress(rp::self, kDxContext));
}

// Logs the adapter and memory so problem reports show the machine
void FindAdapter()
{
    IDXGIDevice* dd = nullptr;
    if (FAILED(g_dev->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dd))) || !dd) return;
    IDXGIAdapter* a = nullptr;
    if (SUCCEEDED(dd->GetAdapter(&a)) && a)
    {
        DXGI_ADAPTER_DESC ad = {};
        a->GetDesc(&ad);
        if (FAILED(a->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&g_adapter)))) g_adapter = nullptr;
        char name[128] = {};
        WideCharToMultiByte(CP_UTF8, 0, ad.Description, -1, name, sizeof name - 1, nullptr, nullptr);
        DXGI_QUERY_VIDEO_MEMORY_INFO vi = {};
        MEMORYSTATUSEX ms = {}; ms.dwLength = sizeof ms;
        GlobalMemoryStatusEx(&ms);
        Vram(vi);
        rp::Log("dynbuf: GPU '%s', dedicated %llu MB, budget %llu MB, %llu MB in use; RAM %llu MB, %llu MB free, commit %llu MB free",
                name, (unsigned long long)(ad.DedicatedVideoMemory >> 20), (unsigned long long)(vi.Budget >> 20), (unsigned long long)(vi.CurrentUsage >> 20),
                (unsigned long long)(ms.ullTotalPhys >> 20), (unsigned long long)(ms.ullAvailPhys >> 20), (unsigned long long)(ms.ullAvailPageFile >> 20));
        a->Release();
    }
    dd->Release();
}

void Tick()
{
    if (g_tried)
    {
        if (g_twins) Watch();
        if (g_enabled && g_hooked) Return();
        return;
    }
    if (!g_enabled || !g_ctxGlobal || !*g_ctxGlobal) return;
    g_tried = true;
    if (!NativeD3D11()) { rp::Log("dynbuf: not Direct3D 11's own runtime, nothing to do"); return; }
    g_ctx = *g_ctxGlobal;
    g_ctx->GetDevice(&g_dev);
    if (!g_dev) return;
    FindAdapter();
    void** cvt = *reinterpret_cast<void***>(g_ctx);
    void** dvt = *reinterpret_cast<void***>(g_dev);
    g_hooked = rp::host->Detour(rp::self, cvt[14], reinterpret_cast<void*>(&hk_Map), reinterpret_cast<void**>(&g_oMap))
            && rp::host->Detour(rp::self, cvt[15], reinterpret_cast<void*>(&hk_Unmap), reinterpret_cast<void**>(&g_oUnmap))
            && rp::host->Detour(rp::self, cvt[18], reinterpret_cast<void*>(&hk_SetVB), reinterpret_cast<void**>(&g_oSetVB))
            && rp::host->Detour(rp::self, cvt[19], reinterpret_cast<void*>(&hk_SetIB), reinterpret_cast<void**>(&g_oSetIB))
            && rp::host->Detour(rp::self, dvt[3], reinterpret_cast<void*>(&hk_CreateBuffer), reinterpret_cast<void**>(&g_oCreateBuffer));
    if (!g_hooked) { g_enabled = false; rp::Log("dynbuf: a detour is unavailable, off"); return; }
    rp::Log("dynbuf: on for dynamic vertex and index buffers of %u MB and up", kMinBytes >> 20);
}

void Shutdown()
{
    g_enabled = false;
    if (!g_hooked) return;
    for (int i = 0; i < kSlots; ++i)
    {
        Slot* s = &g_slots[i];
        if (!s->dyn) continue;
        Restore(s);
        ID3D11Buffer* dyn = s->dyn;
        FreeSlot(s);
        dyn->SetPrivateDataInterface(kTagGuid, nullptr);
    }
    g_used = 0;
    if (g_scratch) { g_scratch->Release(); g_scratch = nullptr; }
    if (g_adapter) { g_adapter->Release(); g_adapter = nullptr; }
    if (g_dev) { g_dev->Release(); g_dev = nullptr; }
}

bool Command(const std::string& c, std::string& reply)
{
    if (c.rfind("dynbuf", 0) != 0) return false;
    if (c == "dynbuf 0" || c == "dynbuf 1")
    {
        g_enabled = c.back() == '1';
        rp::ConfigSet("performance", "dynamic_buffers", g_enabled ? "1" : "0");
        if (g_enabled)
        {
            g_tried = g_hooked;
            for (int i = 0; i < kSlots; ++i) g_slots[i].gaveUp = g_slots[i].wantsBack = false;
        }
        else if (g_hooked)
            for (int i = 0; i < kSlots; ++i)
                if (g_slots[i].dyn && g_slots[i].twin) DropTwin(&g_slots[i]);
    }
    else if (c.rfind("dynbuf start ", 0) == 0) g_testStart = strtoull(c.c_str() + 13, nullptr, 10) << 20;
    else if (c != "dynbuf" && c != "dynbuf status") { reply = "dynbuf [0|1|status]"; return true; }
    reply = Status();
    return true;
}
}
