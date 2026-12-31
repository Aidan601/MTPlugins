#include "saveddownloads.h"
#include "../common/diskcap.h"
#include <atomic>
#include <thread>

namespace
{
    std::atomic<int64_t> g_bytes{ -1 };
    std::atomic<bool> g_busy{ false }, g_stop{ false };
    // Radiant can exit without OnUnload: a joinable thread would end the process with an error
    struct Worker { std::thread thread; ~Worker() { if (thread.joinable()) thread.detach(); } } g_worker;

    // <hash>-<size>, also with a suffix while it is written. Nothing else in the folder is ours
    bool Ours(const std::wstring& path)
    {
        const std::wstring name = path.substr(path.find_last_of(L'\\') + 1);
        const size_t dash = name.find_first_not_of(L"0123456789abcdef");
        return dash != std::wstring::npos && dash >= 16 && name[dash] == L'-' && dash + 1 < name.size() && iswdigit(name[dash + 1]);
    }
    void Work(const std::wstring& dir, bool clear)
    {
        int64_t left = 0;
        for (const auto& f : diskcap::List(dir, L"*"))
        {
            if (g_stop) return;
            if (Ours(f.path) && !(clear && DeleteFileW(f.path.c_str()))) left += int64_t(f.size);
        }
        g_bytes = left;
    }
    void Run(bool clear)
    {
        if (g_busy) return;
        if (g_worker.thread.joinable()) g_worker.thread.join();
        const std::wstring dir = saveddownloads::Folder(); if (dir.empty()) { g_bytes = 0; return; }
        g_stop = false; g_busy = true;
        try { g_worker.thread = std::thread([dir, clear]() noexcept { try { Work(dir, clear); } catch (...) {} g_busy = false; }); }
        catch (...) { g_busy = false; }
    }
}

namespace saveddownloads
{
    std::wstring Folder()
    {
        wchar_t buf[32768] = {}; SetLastError(0);
        DWORD n = GetEnvironmentVariableW(L"RTC_ASSET_CACHE", buf, 32768);
        if (n >= 32768) return L"";
        if (n) return buf;
        if (GetLastError() != ERROR_ENVVAR_NOT_FOUND) return L"";      // set empty: no cache
        n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, 32768);
        return n && n < 32768 ? std::wstring(buf) + L"\\RadiantPlugins\\TeamCreate\\asset_cache" : L"";
    }
    int64_t Bytes() { return g_bytes; }
    void Count() { Run(false); }
    void Clear() { Run(true); }
    bool Busy() { return g_busy; }
    void Stop() { g_stop = true; if (g_worker.thread.joinable()) g_worker.thread.join(); }
}
