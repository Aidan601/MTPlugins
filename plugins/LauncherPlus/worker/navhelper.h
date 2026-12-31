#pragma once
// Worker side of "Nav mesh beside the compile": names the share, and once the compile has read
// enough of the map starts a second cod2map64 that builds only the nav mesh. Compiler side: compiler/navside.h.
#include <windows.h>
#include <tlhelp32.h>
#include <cstdio>
#include <cwchar>
#include <string>
#include <vector>
#include "../navshare.h"

namespace navhelper
{

    // A Light step may be loading its map beside this compile (light/ahead.h).
    inline bool LightRunning()
    {
        PROCESSENTRY32W e = { sizeof e };
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        bool found = false;
        if (snap == INVALID_HANDLE_VALUE) return false;
        for (BOOL more = Process32FirstW(snap, &e); more && !found; more = Process32NextW(snap, &e)) found = !_wcsicmp(e.szExeFile, L"BuildPlusLight.exe");
        CloseHandle(snap);
        return found;
    }

    class Job
    {
    public:
        ~Job() { Close(); }

        // the output argument without its extension, empty when this command line builds no nav mesh
        static std::wstring Output(const std::vector<std::wstring>& args, size_t& index)
        {
            bool nav = false;
            for (const std::wstring& a : args)
            {
                if (!_wcsicmp(a.c_str(), L"-navmesh")) nav = true;
                if (!_wcsicmp(a.c_str(), L"-onlyents")) return {};
            }
            if (!nav || args.empty()) return {};
            index = args.size() - 1;
            const std::wstring& out = args[index];
            const size_t dot = out.find_last_of(L'.');
            if (dot == std::wstring::npos || _wcsicmp(out.c_str() + dot, L".d3dbsp")) return {};
            return out.substr(0, dot);
        }

        // Before the compile starts. mode 1 = use the files, 2 = verify.
        bool Prepare(const std::vector<std::wstring>& args, int mode, unsigned minFreeMb, int minPlanes)
        {
            SYSTEM_INFO si;
            GetSystemInfo(&si);
            real_ = Output(args, outputArg_);
            if (!mode || real_.empty() || si.dwNumberOfProcessors < 4) return false;
            side_ = real_ + navshare::kSuffix;
            if (side_.size() >= 1000) return false;
            args_ = args;
            minFreeMb_ = minFreeMb;
            minPlanes_ = minPlanes;
            wchar_t name[96];
            swprintf_s(name, L"Local\\BBNav-%lu-%llu", GetCurrentProcessId(), GetTickCount64());
            map_ = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_RESERVE, 0, DWORD(navshare::kMapSize), name);
            share_ = map_ ? static_cast<navshare::Share*>(MapViewOfFile(map_, FILE_MAP_ALL_ACCESS, 0, 0, 0)) : nullptr;
            if (share_ && !VirtualAlloc(share_, sizeof(navshare::Share), MEM_COMMIT, PAGE_READWRITE)) { UnmapViewOfFile(share_); share_ = nullptr; }
            loaded_ = navshare::LoadedEvent(name);
            wchar_t temp[MAX_PATH] = {}, file[MAX_PATH] = {};
            if (!share_ || !loaded_ || !GetTempPathW(MAX_PATH, temp) || !GetTempFileNameW(temp, L"bbn", 0, file)) { Close(); return false; }
            logPath_ = file;
            SECURITY_ATTRIBUTES inherit = { sizeof inherit, nullptr, TRUE };
            log_ = CreateFileW(file, GENERIC_WRITE | DELETE, FILE_SHARE_READ | FILE_SHARE_DELETE, &inherit, CREATE_ALWAYS,
                               FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
            if (log_ == INVALID_HANDLE_VALUE) { Close(); return false; }
            share_->version = navshare::kVersion;
            share_->verify = mode == 2;
            wcscpy_s(share_->log, logPath_.c_str());
            SetEnvironmentVariableW(navshare::kNameVar, name);
            return true;
        }

        // Starts the helper once the map shows enough brush planes. start(args, log) returns its process or null.
        template <class StartFn> void Wait(HANDLE compile, StartFn start)
        {
            if (!share_) return;
            for (int planes = 0; planes < minPlanes_;)
            {
                if (WaitForSingleObject(compile, 20) != WAIT_TIMEOUT) return;
                const bool loaded = share_->loaded != 0;   // before the read: the count is final then
                if (share_->planeCount) ReadProcessMemory(compile, reinterpret_cast<const void*>(share_->planeCount), &planes, sizeof planes, nullptr);
                if (loaded && planes < minPlanes_) { share_->helperPid = navshare::kSmallMap; return; }
            }
            MEMORYSTATUSEX mem = { sizeof mem };
            GlobalMemoryStatusEx(&mem);
            const unsigned long long need = minFreeMb_ + (LightRunning() ? 5120ull : 0);   // a big map's Radiant takes about 5 GB
            if ((mem.ullAvailPhys >> 20) < need || (mem.ullAvailPageFile >> 20) < need + 4096) { share_->helperPid = navshare::kLowMemory; return; }
            std::vector<std::wstring> args = args_;
            args[outputArg_] = side_ + args[outputArg_].substr(real_.size());
            SetEnvironmentVariableW(navshare::kHelperVar, L"1");
            helper_ = start(args, log_);
            SetEnvironmentVariableW(navshare::kHelperVar, nullptr);
            InterlockedExchange(&share_->helperPid, helper_ ? LONG(GetProcessId(helper_)) : navshare::kStartFailed);
        }

        void Close()
        {
            if (helper_)
            {
                if (WaitForSingleObject(helper_, 0) != WAIT_OBJECT_0) { TerminateProcess(helper_, 5); WaitForSingleObject(helper_, 5000); }
                CloseHandle(helper_);
                for (const wchar_t* e : { L"_navmesh.hkt", L"_navvolume.hkt", L".grid_auto", L".d3dprt", L"_metadata.json" }) DeleteFileW((side_ + e).c_str());
                helper_ = nullptr;
            }
            if (log_ && log_ != INVALID_HANDLE_VALUE) CloseHandle(log_);
            if (share_) UnmapViewOfFile(share_);
            if (map_) CloseHandle(map_);
            if (loaded_) CloseHandle(loaded_);
            if (share_) SetEnvironmentVariableW(navshare::kNameVar, nullptr);
            log_ = map_ = loaded_ = nullptr;
            share_ = nullptr;
        }

    private:
        std::wstring real_, side_, logPath_;
        std::vector<std::wstring> args_;
        size_t outputArg_ = 0;
        unsigned minFreeMb_ = 0;
        int minPlanes_ = 0;
        navshare::Share* share_ = nullptr;
        HANDLE map_ = nullptr, loaded_ = nullptr, log_ = nullptr, helper_ = nullptr;
    };
}
