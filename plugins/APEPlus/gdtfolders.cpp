// Which folders hold GDTs, and APE's rescan walk limited to them.
#include "modtools_plugin.hpp"
#include "gdtfolders.h"
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <unordered_set>
#include <vector>

namespace ba::gdtfolders
{
namespace
{
    constexpr uintptr_t kWalk          = 0x1400F85F0;   // QVector<entry*>* (apeFileCache*, QVector<entry*>* out)
    constexpr uintptr_t kCache         = 0x14118D4D0;   // the one apeFileCache
    constexpr uintptr_t kSlotFindFirst = 0x1425DE170;   // the exe's import slots
    constexpr uintptr_t kSlotFindNext  = 0x1425DE178;
    constexpr size_t off_Cache_Entries = 0x18;          // QVector<entry*>
    constexpr size_t off_Entry_Time    = 0x104;         // FILETIME, then size high and low. The path is a char[] at +0.
    constexpr size_t kMaxPath          = 0x104;

    using WalkFn = void* (__fastcall*)(void* cache, void* out);
    using FindFirstFn = HANDLE (WINAPI*)(LPCSTR, FINDEX_INFO_LEVELS, LPVOID, FINDEX_SEARCH_OPS, LPVOID, DWORD);
    using FindNextFn = BOOL (WINAPI*)(HANDLE, LPWIN32_FIND_DATAA);
    using Folders = std::unordered_set<std::string>;    // relative to the game folder, lower case, parents included

    WalkFn g_oWalk = nullptr;
    FindFirstFn g_ff = nullptr;
    FindNextFn g_fn = nullptr;
    void** g_slotFF = nullptr; void** g_slotFN = nullptr;
    std::string g_prefix;                   // TA_GAME_PATH + "\", what APE puts before a folder
    std::vector<std::string> g_roots;
    bool g_fast = true, g_ready = false;    // [commit] fast_rescan

    std::mutex g_mutex;                     // the sets below
    Folders g_known;                        // folders of APE's own GDT list
    Folders g_fresh;                        // folders with a GDT event since the last walk
    Folders g_links;                        // junctions: changes behind them raise no event, so they are always walked whole
    bool g_haveKnown = false, g_needFull = true;

    enum { kOff, kRecord, kLimit };
    std::atomic<int> g_mode{ kOff };
    bool g_inRefresh = false, g_full = true, g_walked = false;
    Folders g_keep, g_keepLinks;            // read by APE's walk threads, written only between walks
    std::atomic<int> g_opened{ 0 }, g_skipped{ 0 };
    double g_walkMs = 0; int g_limited = 0, g_whole = 0;
    thread_local HANDLE t_handle = nullptr;
    thread_local std::string t_rel;

    double NowMs() { LARGE_INTEGER f, c; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c); return 1000.0 * double(c.QuadPart) / double(f.QuadPart); }
    void Lower(std::string& s) { for (char& c : s) { if (c >= 'A' && c <= 'Z') c = char(c + 32); else if (c == '/') c = '\\'; } }
    std::string Key(const wchar_t* w, size_t n)
    {
        std::string s;
        int len = n ? WideCharToMultiByte(CP_ACP, 0, w, int(n), nullptr, 0, nullptr, nullptr) : 0;
        if (len > 0) { s.resize(size_t(len)); WideCharToMultiByte(CP_ACP, 0, w, int(n), &s[0], len, nullptr, nullptr); }
        Lower(s);
        return s;
    }
    bool IsGdt(const char* name)
    {
        size_t n = strlen(name);
        return n >= 5 && _stricmp(name + n - 4, ".gdt") == 0;
    }
    std::string Parent(const std::string& s) { size_t sl = s.find_last_of('\\'); return sl == std::string::npos ? std::string() : s.substr(0, sl); }
    void AddWithParents(Folders& set, std::string dir)
    {
        while (!dir.empty() && set.insert(dir).second) dir = Parent(dir);
    }
    bool InOrUnder(const Folders& set, std::string dir)
    {
        if (set.empty()) return false;
        for (; !dir.empty(); dir = Parent(dir)) if (set.count(dir)) return true;
        return false;
    }

    // APE's entry list (Qt 5.3 QVector: size +4, data offset +16)
    int EntryCount(void* cache)
    {
        __try { char* d = *reinterpret_cast<char**>(static_cast<char*>(cache) + off_Cache_Entries); return d ? *reinterpret_cast<int*>(d + 4) : -1; }
        __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
    }
    bool ReadEntry(void* cache, int i, char* path, DWORD* stamps)
    {
        __try
        {
            char* d = *reinterpret_cast<char**>(static_cast<char*>(cache) + off_Cache_Entries);
            char* e = reinterpret_cast<char**>(d + *reinterpret_cast<ptrdiff_t*>(d + 16))[i];
            memcpy(path, e, kMaxPath); path[kMaxPath] = 0;
            memcpy(stamps, e + off_Entry_Time, 16);
            return path[0] != 0;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }
    void Learn(void* cache)
    {
        Folders dirs; char path[kMaxPath + 1]; DWORD st[4];
        int n = EntryCount(cache); bool ok = n > 0;
        for (int i = 0; ok && i < n; ++i)
        {
            if (!ReadEntry(cache, i, path, st)) { ok = false; break; }
            std::string s = path; Lower(s); AddWithParents(dirs, Parent(s));
        }
        std::lock_guard<std::mutex> lock(g_mutex);
        g_haveKnown = ok;
        if (ok) g_known.swap(dirs);
    }

    // the folder of a pattern APE's walk built ("<game>\<folder>\*.*")
    bool RelOf(LPCSTR pattern, std::string& rel)
    {
        size_t n = strlen(pattern), p = g_prefix.size();
        if (n < p + 5 || _strnicmp(pattern, g_prefix.c_str(), p) != 0 || strcmp(pattern + n - 4, "\\*.*") != 0) return false;
        rel.assign(pattern + p, n - p - 4);
        Lower(rel);
        return true;
    }
    void NoteLink(const std::string& rel, const WIN32_FIND_DATAA& d)
    {
        const DWORD want = FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT;
        if ((d.dwFileAttributes & want) != want || d.cFileName[0] == '.') return;
        std::string s = rel + "\\" + d.cFileName; Lower(s);
        std::lock_guard<std::mutex> lock(g_mutex); g_links.insert(s);
    }
    HANDLE WINAPI Walk_FindFirst(LPCSTR pattern, FINDEX_INFO_LEVELS level, LPVOID data, FINDEX_SEARCH_OPS op, LPVOID filter, DWORD flags)
    {
        const int mode = g_mode;
        std::string rel;
        if (mode == kOff || !pattern || !data || !RelOf(pattern, rel)) return g_ff(pattern, level, data, op, filter, flags);
        if (mode == kLimit && !g_keep.count(rel) && !InOrUnder(g_keepLinks, rel)) { ++g_skipped; SetLastError(ERROR_FILE_NOT_FOUND); return INVALID_HANDLE_VALUE; }
        ++g_opened;
        HANDLE h = g_ff(pattern, level, data, op, filter, flags);
        if (h != INVALID_HANDLE_VALUE) { t_handle = h; t_rel = rel; NoteLink(rel, *static_cast<WIN32_FIND_DATAA*>(data)); }
        return h;
    }
    BOOL WINAPI Walk_FindNext(HANDLE h, LPWIN32_FIND_DATAA d)
    {
        BOOL r = g_fn(h, d);
        if (r && d && g_mode != kOff && h == t_handle) NoteLink(t_rel, *d);
        return r;
    }
    bool WriteSlot(void** slot, void* value)
    {
        DWORD old = 0;
        if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) return false;
        InterlockedExchangePointer(slot, value);
        VirtualProtect(slot, sizeof(void*), old, &old);
        return true;
    }
    // APE's walk waits for its worker threads, so the filters are in place for exactly one walk
    void* __fastcall hk_Walk(void* cache, void* out)
    {
        if (!g_inRefresh) return g_oWalk(cache, out);
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            const bool limit = g_fast && !g_full && !g_needFull && g_haveKnown;
            g_keep.clear(); g_keepLinks.clear();
            if (limit)
            {
                g_keep = g_known; g_keepLinks = g_links;
                for (const std::string& s : g_fresh) g_keep.insert(s);
                for (const std::string& s : g_links) AddWithParents(g_keep, s);
                for (std::string r : g_roots) { Lower(r); g_keep.insert(r); }
            }
            else g_links.clear();       // a whole walk finds them again
            g_fresh.clear(); g_needFull = false;
            g_mode = limit ? kLimit : kRecord;
            ++(limit ? g_limited : g_whole);
        }
        g_opened = 0; g_skipped = 0;
        const double t0 = NowMs();
        WriteSlot(g_slotFN, reinterpret_cast<void*>(&Walk_FindNext));
        WriteSlot(g_slotFF, reinterpret_cast<void*>(&Walk_FindFirst));
        void* r = g_oWalk(cache, out);
        WriteSlot(g_slotFF, reinterpret_cast<void*>(g_ff));
        WriteSlot(g_slotFN, reinterpret_cast<void*>(g_fn));
        g_mode = kOff;
        g_walkMs = NowMs() - t0; g_walked = true;
        return r;
    }
    void ReadRoots()
    {
        FILE* f = nullptr;
        if (fopen_s(&f, (g_prefix + "bin\\converter_gdt_dirs_0.txt").c_str(), "rb") != 0 || !f) return;
        char line[1024];
        while (fgets(line, sizeof line, f))
        {
            std::string s = line;
            while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '\\')) s.pop_back();
            if (!s.empty()) g_roots.push_back(s);
        }
        fclose(f);
    }
}

void Setup()
{
    if (g_ready || !rp::Ape()) return;
    g_fast = rp::ConfigGetInt("commit", "fast_rescan", 1) != 0;
    Learn(rp::Ape()->ApeAddress(rp::self, kCache));
    char game[1024] = {};
    if (!GetEnvironmentVariableA("TA_GAME_PATH", game, sizeof game)) { rp::Log("commit: no TA_GAME_PATH, rescans walk every folder"); return; }
    g_prefix = std::string(game) + "\\";
    ReadRoots();
    g_slotFF = static_cast<void**>(rp::Ape()->ApeAddress(rp::self, kSlotFindFirst));
    g_slotFN = static_cast<void**>(rp::Ape()->ApeAddress(rp::self, kSlotFindNext));
    HMODULE kb = GetModuleHandleW(L"kernelbase.dll"), k32 = GetModuleHandleW(L"kernel32.dll");
    auto is = [&](void** slot, const char* name) { return slot && (*slot == reinterpret_cast<void*>(GetProcAddress(kb, name)) || *slot == reinterpret_cast<void*>(GetProcAddress(k32, name))); };
    void* walk = rp::Ape()->ApeAddress(rp::self, kWalk);
    DWORD64 base = 0; PRUNTIME_FUNCTION fn = walk ? RtlLookupFunctionEntry(DWORD64(walk), &base, nullptr) : nullptr;
    if (!is(g_slotFF, "FindFirstFileExA") || !is(g_slotFN, "FindNextFileA") || !fn || DWORD64(fn->BeginAddress) + base != DWORD64(walk) || g_roots.empty())
    {
        rp::Log("commit: APE's folder walk is not where expected, rescans walk every folder");
        return;
    }
    g_ff = reinterpret_cast<FindFirstFn>(*g_slotFF); g_fn = reinterpret_cast<FindNextFn>(*g_slotFN);
    g_ready = rp::host->Detour(rp::self, walk, reinterpret_cast<void*>(&hk_Walk), reinterpret_cast<void**>(&g_oWalk)) != 0;
    rp::Log("commit: rescans %s (%zu folders lead to GDTs)", !g_ready ? "walk every folder (detour failed)" : g_fast ? "walk only folders that lead to GDTs" : "walk every folder ([commit] fast_rescan=0)", g_known.size());
}

bool LedToGdt(const wchar_t* rel, size_t n)
{
    const std::string s = Key(rel, n);
    std::lock_guard<std::mutex> lock(g_mutex);
    return !g_haveKnown || g_known.count(s) || g_fresh.count(s) || g_links.count(s);
}

bool HoldsGdt(const std::wstring& rel)
{
    const std::string top = Key(rel.c_str(), rel.size());
    DWORD a = g_prefix.empty() ? INVALID_FILE_ATTRIBUTES : GetFileAttributesA((g_prefix + top).c_str());
    if (g_prefix.empty()) return true;
    if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY)) return false;
    if (a & FILE_ATTRIBUTE_REPARSE_POINT) { std::lock_guard<std::mutex> lock(g_mutex); g_links.insert(top); }
    std::vector<std::string> todo{ top }; std::vector<std::string> found; int budget = 5000;
    while (!todo.empty())
    {
        if (--budget < 0) { NeedFullWalk(); return true; }
        std::string dir = std::move(todo.back()); todo.pop_back();
        WIN32_FIND_DATAA d; bool gdt = false;
        HANDLE h = FindFirstFileExA((g_prefix + dir + "\\*.*").c_str(), FindExInfoBasic, &d, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (h == INVALID_HANDLE_VALUE) continue;
        do
        {
            if (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            {
                if (d.cFileName[0] == '.') continue;
                NoteLink(dir, d);
                std::string sub = dir + "\\" + d.cFileName; Lower(sub); todo.push_back(std::move(sub));
            }
            else if (IsGdt(d.cFileName)) gdt = true;
        } while (FindNextFileA(h, &d));
        FindClose(h);
        if (gdt) found.push_back(dir);
    }
    if (found.empty()) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    for (const std::string& f : found) AddWithParents(g_fresh, f);
    return true;
}

void NoteGdt(const wchar_t* rel, size_t n)
{
    const std::string dir = Parent(Key(rel, n));
    std::lock_guard<std::mutex> lock(g_mutex);
    AddWithParents(g_fresh, dir);
}

void NeedFullWalk() { std::lock_guard<std::mutex> lock(g_mutex); g_needFull = true; }

void BeginRefresh(bool full) { g_full = full; g_walked = false; g_inRefresh = g_ready; }

std::string EndRefresh(void* cache)
{
    g_inRefresh = false;
    Learn(cache);
    if (!g_walked) return std::string();
    char buf[160];
    snprintf(buf, sizeof buf, "walk %.0f ms, %d folders opened, %d skipped", g_walkMs, g_opened.load(), g_skipped.load());
    return buf;
}

std::string Status()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    char buf[256];
    snprintf(buf, sizeof buf, "fast_rescan=%d ready=%d gdt_folders=%zu links=%zu limited_walks=%d whole_walks=%d last_walk_ms=%.0f opened=%d skipped=%d",
             g_fast ? 1 : 0, g_ready ? 1 : 0, g_known.size(), g_links.size(), g_limited, g_whole, g_walkMs, g_opened.load(), g_skipped.load());
    return buf;
}

std::string Check()
{
    struct Stamp { DWORD v[4]; };
    std::map<std::string, Stamp> disk, ape;
    std::vector<std::string> todo;
    for (std::string r : g_roots) { Lower(r); todo.push_back(r); }
    size_t folders = 0;
    while (!todo.empty())
    {
        std::string dir = std::move(todo.back()); todo.pop_back(); ++folders;
        WIN32_FIND_DATAA d;
        HANDLE h = FindFirstFileExA((g_prefix + dir + "\\*.*").c_str(), FindExInfoBasic, &d, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (h == INVALID_HANDLE_VALUE) continue;
        do
        {
            std::string p = dir + "\\" + d.cFileName; Lower(p);
            if (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) { if (d.cFileName[0] != '.') todo.push_back(p); }
            else if (IsGdt(d.cFileName)) disk[p] = Stamp{ { d.ftLastWriteTime.dwLowDateTime, d.ftLastWriteTime.dwHighDateTime, d.nFileSizeHigh, d.nFileSizeLow } };
        } while (FindNextFileA(h, &d));
        FindClose(h);
    }
    void* cache = rp::Ape()->ApeAddress(rp::self, kCache);
    char path[kMaxPath + 1]; Stamp st;
    for (int i = 0, n = EntryCount(cache); i < n; ++i)
        if (ReadEntry(cache, i, path, st.v)) { std::string s = path; Lower(s); ape[s] = st; }
    int missing = 0, extra = 0, differ = 0; std::string names;
    auto name = [&](const char* what, const std::string& p) { if (names.size() < 1500) names += std::string("\n  ") + what + " " + p; };
    for (auto& f : disk) { auto it = ape.find(f.first); if (it == ape.end()) { ++missing; name("missing", f.first); } else if (memcmp(&it->second, &f.second, sizeof(Stamp)) != 0) { ++differ; name("differs", f.first); } }
    for (auto& f : ape) if (!disk.count(f.first)) { ++extra; name("extra", f.first); }
    char buf[256];
    snprintf(buf, sizeof buf, "%zu GDTs on disk in %zu folders, %zu in APE's list: %d missing, %d extra, %d with other stamps", disk.size(), folders, ape.size(), missing, extra, differ);
    return buf + names;
}
}
