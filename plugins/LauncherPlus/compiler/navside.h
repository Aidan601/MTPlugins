#pragma once
// Nav mesh in a second compiler process beside the first. The helper loads the map, builds collision and nav mesh and exits.
// The compile takes its files when both read the same map and hand the generator the same input, else it runs the stock code.
#include <windows.h>
#include <bcrypt.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include "../../../src/radiant_addrs.h"
#include "../../../src/third_party/minhook/include/MinHook.h"
#include "../navshare.h"
#include "fastheap.h"
#pragma comment(lib, "bcrypt.lib")

namespace navside
{
    inline uintptr_t g_base = 0;
    inline navshare::Share* g_share = nullptr;
    inline HANDLE g_loadedEvent = nullptr;
    inline bool g_helper = false;
    inline bool g_matched = false;  // verify mode: the inputs were equal
    inline std::string g_stem, g_sideStem;  // output paths without extension, set by Nav

    template <class T> T& Global(uintptr_t rva) { return *reinterpret_cast<T*>(g_base + rva); }

    // cod2map's own stdout buffer lives in MSVCR110
    inline void FlushCompiler()
    {
        using FlushFn = int(__cdecl*)(FILE*);
        static const auto flush = reinterpret_cast<FlushFn>(GetProcAddress(GetModuleHandleW(L"MSVCR110.dll"), "fflush"));
        if (flush) flush(nullptr);
    }
    inline void Say(const char* text)
    {
        FlushCompiler();
        fprintf(stdout, "[BetterBuild] %s\n", text);
        fflush(stdout);
    }

    inline bool HelperGone()
    {
        const LONG pid = g_share->helperPid;
        if (pid <= 0) return pid < 0;
        HANDLE p = OpenProcess(SYNCHRONIZE, FALSE, DWORD(pid));
        const bool gone = !p || WaitForSingleObject(p, 0) == WAIT_OBJECT_0;
        if (p) CloseHandle(p);
        return gone;
    }

    class Sha
    {
    public:
        Sha() { ok_ = BCryptOpenAlgorithmProvider(&alg_, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0 && BCryptCreateHash(alg_, &hash_, nullptr, 0, nullptr, 0, 0) >= 0; }
        ~Sha() { if (hash_) BCryptDestroyHash(hash_); if (alg_) BCryptCloseAlgorithmProvider(alg_, 0); }
        void Raw(const void* p, size_t n)
        {
            const auto* b = static_cast<const uint8_t*>(p);
            for (size_t at = 0; at < n && ok_;) { const ULONG k = ULONG(n - at < (1u << 30) ? n - at : (1u << 30)); ok_ = BCryptHashData(hash_, const_cast<uint8_t*>(b + at), k, 0) >= 0; at += k; }
        }
        void Block(const void* p, size_t n) { const uint64_t size = n; Raw(&size, sizeof size); if (n) Raw(p, n); }
        void Text(const char* s) { Block(s ? s : "", s ? strlen(s) : 0); }
        bool Finish(unsigned char (&out)[32]) { return ok_ && BCryptFinishHash(hash_, out, sizeof out, 0) >= 0; }
    private:
        BCRYPT_ALG_HANDLE alg_ = nullptr;
        BCRYPT_HASH_HANDLE hash_ = nullptr;
        bool ok_ = false;
    };

    // every key and value of every entity, and the brush planes
    inline bool HashMap(unsigned char (&out)[32])
    {
        using namespace cod2mapaddr;
        struct Pair { Pair* next; const char* key; const char* value; };
        Sha h;
        const int entities = Global<int>(EntityCountRva), planes = Global<int>(PlaneCountRva);
        h.Raw(&entities, sizeof entities);
        for (int i = 0; i < entities; ++i)
        {
            for (const Pair* p = *reinterpret_cast<Pair**>(g_base + EntitiesRva + EntityStride * i + EntityPairsOffset); p; p = p->next) { h.Text(p->key); h.Text(p->value); }
            h.Block(nullptr, 0);
        }
        h.Block(reinterpret_cast<void*>(g_base + PlanesRva), size_t(planes) * PlaneStride);
        return h.Finish(out);
    }

    inline void HashFile(Sha& h, const std::string& path)
    {
        FILE* f = nullptr;
        if (fopen_s(&f, path.c_str(), "rb") || !f) { h.Block("missing", 7); return; }
        char buffer[65536];
        for (size_t n; (n = fread(buffer, 1, sizeof buffer, f)) > 0;) h.Block(buffer, n);
        fclose(f);
        h.Block(nullptr, 0);
    }

    inline void (*g_load)(char*) = nullptr;
    inline void LoadMap(char* path)
    {
        g_load(path);
        unsigned char hash[32];
        const bool ok = HashMap(hash);
        if (g_helper)
        {
            if (!ok || memcmp(hash, g_share->loadHash, sizeof hash)) { FlushCompiler(); ExitProcess(3); }   // the map changed since
            return;
        }
        if (!ok) return;
        memcpy(g_share->loadHash, hash, sizeof hash);
        InterlockedExchange(&g_share->loaded, 1);
        SetEvent(g_loadedEvent);
    }

    // Helper: the compile goes first through the model conversions, so the convert cache has one writer.
    inline void (*g_poses)() = nullptr;
    inline void Poses()
    {
        WaitForSingleObject(g_loadedEvent, INFINITE);
        g_poses();
    }

    // The collision split (one qhull run per triangle tried) reads each triangle's partition and corners and the vertices,
    // reorders the 120-byte records and numbers the new partitions.
    inline void (*g_each)(void*) = nullptr;
    inline int g_splitCalls = 0;
    inline uint8_t* Triangles() { return Global<uint8_t*>(cod2mapaddr::CollisionTrisRva); }

    inline bool HashSplit(int first, int count, unsigned char (&out)[32])
    {
        using namespace cod2mapaddr;
        Sha h;
        const int head[3] = { first, count, Global<int>(CollisionCounterRva) };
        h.Raw(head, sizeof head);
        std::vector<int> t(size_t(count) * 4);
        for (int i = 0; i < count; ++i)
        {
            const uint8_t* tri = Triangles() + 120ull * (first + i);
            memcpy(&t[4ull * i], tri, 4);
            memcpy(&t[4ull * i + 1], tri + 104, 12);
        }
        h.Block(t.data(), t.size() * sizeof(int));
        h.Block(Global<void*>(CollisionVertsRva), size_t(Global<int>(CollisionVertCountRva)) * 16);
        return h.Finish(out);
    }

    // The split follows heap address order, so every process runs it on blocks of its own (fastheap.h).
    inline void RunSplit(void* fn)
    {
        fastheap::EnterSide();
        g_each(fn);
        fastheap::LeaveSide();
    }

    // Helper: the pass with the old index in the qword at +8, which the pass only carries along.
    inline void PublishSplit(void* fn, int first, int count, navshare::Split& s)
    {
        static size_t used = navshare::kDataOffset;
        const size_t bytes = size_t(count) * 8;
        auto* base = reinterpret_cast<uint8_t*>(g_share);
        if (used + bytes > navshare::kMapSize || !HashSplit(first, count, s.hash) || !VirtualAlloc(base + used, bytes, MEM_COMMIT, PAGE_READWRITE)) { RunSplit(fn); return; }
        auto field = [&](int i) { return reinterpret_cast<uint64_t*>(Triangles() + 120ull * (first + i) + 8); };
        std::vector<uint64_t> kept(count);
        for (int i = 0; i < count; ++i) { kept[i] = *field(i); *field(i) = uint64_t(i); }
        RunSplit(fn);
        int* from = reinterpret_cast<int*>(base + used);
        int* partition = from + count;
        for (int i = 0; i < count; ++i)
        {
            from[i] = int(*field(i));
            partition[i] = *reinterpret_cast<int*>(Triangles() + 120ull * (first + i));
            *field(i) = kept[from[i]];
        }
        s.at = used;
        s.count = count;
        s.counter = Global<int>(cod2mapaddr::CollisionCounterRva);
        used += (bytes + 63) & ~size_t(63);
        InterlockedExchange(&s.ready, 1);
    }

    inline bool TakeSplit(void* fn, int first, int count, const navshare::Split& s)
    {
        unsigned char hash[32];
        if (!s.ready || s.count != count || !HashSplit(first, count, hash) || memcmp(hash, s.hash, sizeof hash)) return false;
        const int* from = reinterpret_cast<const int*>(reinterpret_cast<const uint8_t*>(g_share) + s.at);
        const int* partition = from + count;
        uint8_t* tris = Triangles() + 120ull * first;
        std::vector<uint8_t> made(120ull * count);
        for (int i = 0; i < count; ++i)
        {
            if (from[i] < 0 || from[i] >= count) return false;
            memcpy(&made[120ull * i], tris + 120ull * from[i], 120);
            memcpy(&made[120ull * i], &partition[i], 4);
        }
        if (g_share->verify)
        {
            RunSplit(fn);
            const bool same = !memcmp(made.data(), tris, made.size()) && Global<int>(cod2mapaddr::CollisionCounterRva) == s.counter;
            Say(same ? "Collision split verify: identical." : "Collision split verify: DIFFERENT.");
            return true;
        }
        memcpy(tris, made.data(), made.size());
        Global<int>(cod2mapaddr::CollisionCounterRva) = s.counter;
        return true;
    }

    inline void EachPartition(void* fn)
    {
        if (reinterpret_cast<uintptr_t>(fn) != g_base + cod2mapaddr::CollisionSplitRva) { g_each(fn); return; }
        const int first = Global<int>(cod2mapaddr::CollisionFirstRva), count = Global<int>(cod2mapaddr::CollisionEndRva) - first;
        const int call = g_splitCalls++;
        if (!g_share || call >= navshare::kSplits || count <= 0) { RunSplit(fn); return; }
        navshare::Split& s = g_share->splits[call];
        while (g_share->verify && !g_helper && g_share->helperPid >= 0 && !s.ready && !HelperGone()) Sleep(5);
        if (g_helper) PublishSplit(fn, first, count, s);
        else if (!TakeSplit(fn, first, count, s)) RunSplit(fn);
    }

    // Helper: EmitTriangles of one model only sets the surface range the collision step reads.
    inline int64_t EmitTriangles(uint8_t* entity, void*)
    {
        using namespace cod2mapaddr;
        Global<int>(SurfaceEndRva) = Global<int>(SurfaceCountRva);
        *reinterpret_cast<int*>(entity + EntitySurfaceEndOffset) = 0;
        return 0;
    }
    inline DWORD WINAPI Writer(void*) { return 0; }

    inline void SetOutputName(const std::string& stem) { strcpy_s(&Global<char>(cod2mapaddr::OutputNameRva), cod2mapaddr::OutputNameSize, stem.c_str()); }

    // false when the output name is not what the worker planned
    inline bool ReadOutputName()
    {
        std::string suffix;
        for (const wchar_t* c = navshare::kSuffix; *c; ++c) suffix += char(*c);
        g_stem = &Global<char>(cod2mapaddr::OutputNameRva);
        if (!g_helper) g_sideStem = g_stem + suffix;
        else
        {
            g_sideStem = g_stem;
            if (g_stem.size() <= suffix.size() || g_stem.compare(g_stem.size() - suffix.size(), suffix.size(), suffix)) return false;
            g_stem.resize(g_stem.size() - suffix.size());
        }
        return g_sideStem.size() < cod2mapaddr::OutputNameSize;
    }

    inline bool HashInput(const uint64_t* verts, const uint64_t* index, unsigned char (&out)[32])
    {
        Sha h;
        h.Block(reinterpret_cast<const void*>(verts[0]), size_t(verts[1] - verts[0]));
        h.Block(reinterpret_cast<const void*>(index[0]), size_t(index[1] - index[0]));
        HashFile(h, "default_navmesh_settings.json");
        HashFile(h, g_stem + "_navmesh_settings.json");
        HashFile(h, "..\\radiant\\configs\\navmesh.json");
        return h.Finish(out);
    }

    // the helper's messages after its input was ready: what the skipped generator would have printed
    inline void PrintHelperLog()
    {
        HANDLE f = CreateFileW(g_share->log, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (f == INVALID_HANDLE_VALUE) return;
        LARGE_INTEGER at;
        at.QuadPart = g_share->logOffset;
        std::string text;
        char buffer[4096];
        DWORD n = 0;
        if (SetFilePointerEx(f, at, nullptr, FILE_BEGIN))
            while (text.size() < (1u << 20) && ReadFile(f, buffer, sizeof buffer, &n, nullptr) && n) text.append(buffer, n);
        CloseHandle(f);
        const size_t end = text.find("[NavMesh_Generate_Internal");
        if (end != std::string::npos) text.resize(end);
        for (size_t p = 0; (p = text.find(g_sideStem, p)) != std::string::npos; p += g_stem.size()) text.replace(p, g_sideStem.size(), g_stem);
        FlushCompiler();
        fwrite(text.data(), 1, text.size(), stdout);
        fflush(stdout);
    }

    // everything the generator writes after the hand-over
    inline const char* const kFiles[] = { "_metadata.json", "_navmesh.hkt", "_navvolume.hkt" };

    inline bool HelperFinished(HANDLE process)
    {
        DWORD code = 1;
        if (WaitForSingleObject(process, 15 * 60 * 1000) != WAIT_OBJECT_0 || !GetExitCodeProcess(process, &code) || code != 0) return false;
        for (const char* f : kFiles) if (GetFileAttributesA((g_sideStem + f).c_str()) == INVALID_FILE_ATTRIBUTES) return false;
        return true;
    }

    struct Taken {};   // unwinds the generator's frames once the helper's files are in place

    // The generator has gathered its geometry and is about to build the nav mesh from it.
    inline void* (*g_soup)(int64_t, int64_t, int64_t, uint64_t*, uint64_t*) = nullptr;
    inline void* Soup(int64_t a, int64_t b, int64_t c, uint64_t* verts, uint64_t* index)
    {
        unsigned char hash[32];
        if (g_helper)
        {
            if (!HashInput(verts, index, hash)) { FlushCompiler(); ExitProcess(4); }
            SetOutputName(g_sideStem);
            FlushCompiler();
            LARGE_INTEGER zero = {}, at = {};
            SetFilePointerEx(GetStdHandle(STD_OUTPUT_HANDLE), zero, &at, FILE_CURRENT);
            memcpy(g_share->inputHash, hash, sizeof hash);
            g_share->logOffset = at.QuadPart;
            InterlockedExchange(&g_share->hashed, 1);
            return g_soup(a, b, c, verts, index);
        }
        // verify compares on every map, so it waits for the helper to get here
        for (int i = 0; g_share->verify && !g_share->helperPid && i < 1000; ++i) Sleep(10);
        const LONG pid = g_sideStem.empty() ? 0 : g_share->helperPid;
        if (pid == navshare::kLowMemory) Say("Nav mesh built in this process: not enough free memory for a second compiler (nav_beside_min_free_mb).");
        if (pid == navshare::kStartFailed) Say("Nav mesh built in this process: the second compiler could not be started.");
        HANDLE process = pid > 0 ? OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE, FALSE, DWORD(pid)) : nullptr;
        if (!process) return g_soup(a, b, c, verts, index);
        const char* why = nullptr;
        while (g_share->verify && !g_share->hashed && WaitForSingleObject(process, 10) == WAIT_TIMEOUT) {}
        if (!g_share->hashed) why = WaitForSingleObject(process, 0) == WAIT_OBJECT_0 ? "the second compiler stopped" : "the second compiler was not far enough";
        else if (!HashInput(verts, index, hash) || memcmp(hash, g_share->inputHash, sizeof hash)) why = "its collision came out different";
        else if (g_share->verify) g_matched = true;
        else if (!HelperFinished(process)) why = "the second compiler failed";
        else
        {
            for (const char* f : kFiles)
                if (!MoveFileExA((g_sideStem + f).c_str(), (g_stem + f).c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED))
                    why = "its files could not be moved";
            if (!why)
            {
                CloseHandle(process);
                PrintHelperLog();
                InterlockedExchange(&g_share->taken, 1);
                throw Taken{};
            }
        }
        if (why)
        {
            TerminateProcess(process, 5);
            Say((std::string("Nav mesh built in this process: ") + why + ".").c_str());
        }
        CloseHandle(process);
        return g_soup(a, b, c, verts, index);
    }

    inline std::vector<char> ReadAll(const std::string& path)
    {
        std::vector<char> data;
        FILE* f = nullptr;
        if (fopen_s(&f, path.c_str(), "rb") || !f) return data;
        char buffer[65536];
        for (size_t n; (n = fread(buffer, 1, sizeof buffer, f)) > 0;) data.insert(data.end(), buffer, buffer + n);
        fclose(f);
        return data;
    }

    inline DWORD(WINAPI* g_nav)(void*) = nullptr;
    inline DWORD WINAPI Nav(void* p)
    {
        const bool named = ReadOutputName();
        if (g_helper)
        {
            if (!named) ExitProcess(6);
            SetOutputName(g_stem);   // settings are looked up by output name
            const DWORD code = g_nav(p);
            FlushCompiler();
            ExitProcess(code);
        }
        if (!named) return g_nav(p);
        try { g_nav(p); }
        catch (const Taken&) { Say("Nav mesh taken from the second compiler."); return 0; }
        if (!g_matched) return 0;
        HANDLE process = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, DWORD(g_share->helperPid));
        if (process && !HelperFinished(process)) Say("Nav mesh verify: the second compiler failed.");
        else
        {
            bool same = true;
            for (const char* f : kFiles) same = same && ReadAll(g_sideStem + f) == ReadAll(g_stem + f);
            Say(same ? "Nav mesh verify: identical." : "Nav mesh verify: DIFFERENT files from the same input.");
        }
        if (process) CloseHandle(process);
        return 0;
    }

    inline bool Verify(uintptr_t base)
    {
        using namespace cod2mapaddr;
        auto same = [&](uintptr_t rva, const auto& sig) { return !memcmp(reinterpret_cast<void*>(base + rva), sig, sizeof sig); };
        return same(LoadMapFileRva, LoadMapFileSig) && same(MiscModelPosesRva, MiscModelPosesSig) && same(CollisionEachRva, CollisionEachSig) && same(CollisionSplitRva, CollisionSplitSig) &&
               same(EmitTrianglesRva, EmitTrianglesSig) && same(EndWriterThreadRva, EndWriterThreadSig) && same(NavThreadRva, NavThreadSig) && same(NavSoupRva, NavSoupSig);
    }

    // The worker only names a share for a full compile with the fast heap on.
    inline bool Install(uintptr_t base)
    {
        using namespace cod2mapaddr;
        g_base = base;
        auto hook = [&](uintptr_t rva, void* detour, void** original) { return MH_CreateHook(reinterpret_cast<void*>(base + rva), detour, original) == MH_OK; };
        if (!hook(CollisionEachRva, reinterpret_cast<void*>(&EachPartition), reinterpret_cast<void**>(&g_each))) return false;
        wchar_t name[96] = {};
        if (!GetEnvironmentVariableW(navshare::kNameVar, name, 96)) return true;
        g_helper = GetEnvironmentVariableW(navshare::kHelperVar, nullptr, 0) != 0;
        HANDLE map = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, name);
        g_share = map ? static_cast<navshare::Share*>(MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, 0)) : nullptr;
        g_loadedEvent = navshare::LoadedEvent(name);
        if (!g_share || g_share->version != navshare::kVersion || !g_loadedEvent) return !g_helper;
        if (!hook(LoadMapFileRva, reinterpret_cast<void*>(&LoadMap), reinterpret_cast<void**>(&g_load)) ||
            !hook(NavThreadRva, reinterpret_cast<void*>(&Nav), reinterpret_cast<void**>(&g_nav)) ||
            !hook(NavSoupRva, reinterpret_cast<void*>(&Soup), reinterpret_cast<void**>(&g_soup))) return false;
        if (!g_helper) { g_share->planeCount = base + PlaneCountRva; return true; }
        SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
        using ErrorModeFn = int(__cdecl*)(int);
        if (auto mode = reinterpret_cast<ErrorModeFn>(GetProcAddress(GetModuleHandleW(L"MSVCR110.dll"), "_set_error_mode"))) mode(1);   // asserts to stderr
        void* unused = nullptr;
        return hook(MiscModelPosesRva, reinterpret_cast<void*>(&Poses), reinterpret_cast<void**>(&g_poses)) && hook(EmitTrianglesRva, reinterpret_cast<void*>(&EmitTriangles), &unused) && hook(EndWriterThreadRva, reinterpret_cast<void*>(&Writer), &unused);
    }
}
