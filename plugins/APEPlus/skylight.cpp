// Baked preview light for Custom Sky, see skylight.h.
#include "modtools_plugin.hpp"
#include "skylight.h"
#include "../common/diskcap.h"
#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace ba::skylight
{
namespace
{
    const wchar_t* const kTemp = L"apeplus_skylight_";     // + pid: the map a bake writes, reads and deletes
    const DWORD kTimeoutMs = 240000;
    const uint64_t kNeedCommit = 5ull << 30;               // a bake commits about 4 GB
    const uint32_t kMinLed = 1u << 20;

    struct Job { std::string ssi, key; };
    std::mutex g_mutex;
    std::vector<Job> g_queue;        // front = the running one while g_running
    bool g_running = false;
    std::string g_error;
    HANDLE g_thread = nullptr, g_wake = nullptr, g_stop = nullptr;
    int g_cacheMb = 100;
    std::wstring g_dir, g_root;      // <plugin>\skylight, the BO3 folder

    std::wstring Wide(const std::string& s) { std::wstring w; for (char c : s) w += wchar_t(static_cast<unsigned char>(c)); return w; }
    std::string Narrow(const std::wstring& w)
    {
        std::string s(size_t(WideCharToMultiByte(CP_ACP, 0, w.c_str(), int(w.size()), nullptr, 0, nullptr, nullptr)), '\0');
        if (!s.empty()) WideCharToMultiByte(CP_ACP, 0, w.c_str(), int(w.size()), &s[0], int(s.size()), nullptr, nullptr);
        return s;
    }
    bool Exists(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }
    std::wstring FileName(const std::string& ssi, const std::string& key)
    {
        std::string n = ssi;
        for (char& c : n) if (!isalnum(static_cast<unsigned char>(c)) && c != '_' && c != '-') c = '_';
        return Wide(n + "-" + key + ".led");
    }
    bool WriteText(const std::wstring& path, const std::string& text)
    {
        HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        DWORD wrote = 0;
        const bool ok = WriteFile(h, text.data(), DWORD(text.size()), &wrote, nullptr) && wrote == text.size();
        CloseHandle(h);
        return ok;
    }
    void Fail(const std::string& why)
    {
        rp::Log("skylight: %s", why.c_str());
        std::lock_guard<std::mutex> lock(g_mutex);
        g_error = why;
    }

    // ---- the map ----
    std::string Guid(int n) { char b[48]; snprintf(b, sizeof b, "{A9E5C1F0-5B1D-4C3A-9E77-%012X}", n); return b; }
    std::string Brush(int id, const int (&lo)[3], const int (&hi)[3], const char* material)
    {
        // three corners per face, a digit bit = hi on that axis (1 x, 2 y, 4 z)
        static const int kFaces[6][3] = { { 3, 2, 0 }, { 4, 6, 7 }, { 4, 5, 1 }, { 5, 7, 3 }, { 7, 6, 2 }, { 6, 4, 0 } };
        std::string s = "{\n guid \"" + Guid(id) + "\"\n";
        for (const auto& face : kFaces)
        {
            for (int corner : face)
            {
                char b[96];
                snprintf(b, sizeof b, " ( %d %d %d )", corner & 1 ? hi[0] : lo[0], corner & 2 ? hi[1] : lo[1], corner & 4 ? hi[2] : lo[2]);
                s += b;
            }
            s += std::string(" ") + material + " 128 128 0 0 0 0 lightmap_gray 16384 16384 0 0 0 0\n";
        }
        return s + "}\n";
    }
    // a sky box, a small floor and one volume_sun of the size in assetviewer.led
    std::string MapText(const std::string& ssi)
    {
        const int S = 8704, T = 8736;
        std::string s = "iwmap 4\n\"script_startingnumber\" 0\n\"000_Global\" flags expanded  active\n\"The Map\" flags expanded \n// entity 0\n{\nguid \"" + Guid(1) + "\"\n"
            "\"classname\" \"worldspawn\"\n\"lutmaterial\" \"luts_t7_default\"\n\"fsi\" \"default\"\n\"gravity\" \"800\"\n\"lodbias\" \"default\"\n\"ssi\" \"" + ssi + "\"\n\"wsi\" \"default_day\"\n"
            "\"state_alias_1\" \"State 1\"\n\"state_alias_2\" \"State 2\"\n\"state_alias_3\" \"State 3\"\n\"state_alias_4\" \"State 4\"\n";
        s += Brush(10, { -S, -S, -T }, { S, S, -S }, "sky") + Brush(11, { -S, -S, S }, { S, S, T }, "sky")
           + Brush(12, { -T, -S, -S }, { -S, S, S }, "sky") + Brush(13, { S, -S, -S }, { T, S, S }, "sky")
           + Brush(14, { -S, -T, -S }, { S, -S, S }, "sky") + Brush(15, { -S, S, -S }, { S, T, S }, "sky")
           + Brush(16, { -64, -64, -80 }, { 64, 64, -64 }, "script_floor_ceiling");
        s += "}\n// entity 1\n{\nguid \"" + Guid(2) + "\"\n\"classname\" \"volume_sun\"\n\"global_fill_color\" \"0 0 0\"\n\"global_fill_intensity\" \"1\"\n\"grid_density\" \"32\"\n"
            "\"respectLightLods\" \"1\"\n\"shadowBiasScale\" \"1\"\n\"shadowSplitCount\" \"1\"\n\"shadowSplitDistance\" \"3000\"\n\"shadowVistaDetail\" \"1\"\n"
            "\"ssi\" \"" + ssi + "\"\n\"ssi1\" \"" + ssi + "\"\n\"streamLighting\" \"1\"\n";
        return s + Brush(20, { -8024, -8160, -7648 }, { 7968, 8232, 7952 }, "sun_volume") + "}\n";
    }

    // ---- the files of one bake ----
    struct Files
    {
        std::wstring name, map, bak, led, user, zoneDir, zone;
        explicit Files(const std::wstring& n) : name(n), map(g_root + L"\\map_source\\zm\\" + n + L".map"), bak(g_root + L"\\map_source\\zm\\" + n + L".bak"),
            led(g_root + L"\\share\\raw\\maps\\zm\\" + n + L".led"), user(g_root + L"\\usermaps\\" + n), zoneDir(user + L"\\zone_source"), zone(zoneDir + L"\\" + n + L".zone") {}
        void Remove() const
        {
            for (const std::wstring& f : { map, bak, led, zone }) DeleteFileW(f.c_str());
            RemoveDirectoryW(zoneDir.c_str());
            RemoveDirectoryW(user.c_str());
        }
    };
    // what bakes of APEs that are gone left behind
    void RemoveLeftovers()
    {
        std::vector<std::wstring> names;
        WIN32_FIND_DATAW fd;
        for (const std::wstring& pattern : { g_root + L"\\usermaps\\" + kTemp + L"*", g_root + L"\\map_source\\zm\\" + kTemp + L"*.map" })
        {
            HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
            if (h == INVALID_HANDLE_VALUE) continue;
            do { std::wstring n = fd.cFileName; names.push_back(n.substr(0, n.find(L'.'))); } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
        for (const std::wstring& n : names)
        {
            const DWORD pid = wcstoul(n.c_str() + wcslen(kTemp), nullptr, 10);
            if (!pid) continue;
            HANDLE p = pid == GetCurrentProcessId() ? nullptr : OpenProcess(SYNCHRONIZE, FALSE, pid);
            const bool alive = p && WaitForSingleObject(p, 0) == WAIT_TIMEOUT;
            if (p) CloseHandle(p);
            if (!alive) Files(n).Remove();
        }
    }

    // Reads the new .led, blanks the text in it that names the user and the PC, writes it to the cache.
    bool Store(const std::wstring& led, const std::wstring& to)
    {
        std::vector<char> d;
        HANDLE h = CreateFileW(led.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        LARGE_INTEGER size{};
        DWORD got = 0;
        bool ok = GetFileSizeEx(h, &size) && size.QuadPart > kMinLed && size.QuadPart < (64 << 20);
        if (ok) { d.resize(size_t(size.QuadPart)); ok = ReadFile(h, d.data(), DWORD(d.size()), &got, nullptr) && got == d.size(); }
        CloseHandle(h);
        uint32_t text = 0;
        if (!ok || memcmp(d.data(), "LED", 4) != 0) return false;
        memcpy(&text, d.data() + 12, 4);
        if (text > 4096) return false;
        memset(d.data() + 16, ' ', text);
        const std::wstring tmp = to + L".tmp";
        ok = WriteText(tmp, std::string(d.data(), d.size())) && MoveFileExW(tmp.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING);
        if (!ok) DeleteFileW(tmp.c_str());
        return ok;
    }
    void Trim()
    {
        const std::vector<diskcap::File> files = diskcap::List(g_dir + L"\\cache", L"*.led");
        uint64_t used = 0, sum = 0;
        for (const auto& f : files) used += f.size;
        const uint64_t cap = diskcap::CacheCap(g_dir, uint64_t(g_cacheMb) << 20, used);
        for (size_t i = 0; i < files.size(); ++i) { sum += files[i].size; if (i && sum > cap) DeleteFileW(files[i].path.c_str()); }
    }

    // ---- the bake ----
    bool Run(const Files& f)
    {
        HANDLE job = CreateJobObjectW(nullptr, nullptr);     // closing it, or APE ending, ends Radiant
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limit{};
        limit.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!job || !SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limit, sizeof limit)) { if (job) CloseHandle(job); Fail("no job object"); return false; }
        std::wstring cmd = L"\"" + g_root + L"\\bin\\Radiant_modtools.exe\" -ledSilent +low +localprobes +forceclean +recompute \"" + f.map + L"\"";
        STARTUPINFOW si{ sizeof si };
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_SUSPENDED | BELOW_NORMAL_PRIORITY_CLASS, nullptr, (g_root + L"\\bin").c_str(), &si, &pi))
        {
            Fail("Radiant did not start (error " + std::to_string(GetLastError()) + ")");
            CloseHandle(job);
            return false;
        }
        if (!AssignProcessToJobObject(job, pi.hProcess)) rp::Log("skylight: Radiant runs outside the job (error %lu)", GetLastError());
        ResumeThread(pi.hThread);
        const HANDLE waits[2] = { pi.hProcess, g_stop };
        const DWORD r = WaitForMultipleObjects(2, waits, FALSE, kTimeoutMs);
        DWORD code = 1;
        if (r == WAIT_OBJECT_0) GetExitCodeProcess(pi.hProcess, &code);
        else { TerminateProcess(pi.hProcess, 1); WaitForSingleObject(pi.hProcess, 5000); }
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        CloseHandle(job);
        if (r == WAIT_TIMEOUT) Fail("Radiant did not finish in time");
        else if (r == WAIT_OBJECT_0 && code != 0) Fail("Radiant stopped with code " + std::to_string(code));
        return r == WAIT_OBJECT_0 && code == 0;
    }
    void BakeOne(const Job& job)
    {
        const ULONGLONG t0 = GetTickCount64();
        MEMORYSTATUSEX mem{ sizeof mem };
        if (GlobalMemoryStatusEx(&mem) && mem.ullAvailPageFile < kNeedCommit) { Fail("not enough free memory, a bake needs about 4 GB"); return; }
        const Files f(kTemp + std::to_wstring(GetCurrentProcessId()));
        f.Remove();
        const std::string name = Narrow(f.name);
        const std::string zone = ">class,zm_mod_level\n>group,modtools\n\nmaterial,luts_t7_default\n\n// BSP\ncol_map,maps/zm/" + name + ".d3dbsp\ngfx_map,maps/zm/" + name + ".d3dbsp\n";
        for (const std::wstring& dir : { g_root + L"\\usermaps", f.user, f.zoneDir, g_root + L"\\map_source\\zm", g_dir, g_dir + L"\\cache" }) CreateDirectoryW(dir.c_str(), nullptr);
        if (!WriteText(f.map, MapText(job.ssi)) || !WriteText(f.zone, zone)) Fail("the bake's map could not be written");
        else if (Run(f))
        {
            if (Store(f.led, g_dir + L"\\cache\\" + FileName(job.ssi, job.key))) rp::Log("skylight: %s baked in %.1f s", job.ssi.c_str(), double(GetTickCount64() - t0) / 1000.0);
            else Fail("Radiant wrote no usable light file");
            Trim();
        }
        f.Remove();
    }
    void Work()
    {
        const HANDLE waits[2] = { g_stop, g_wake };
        while (WaitForMultipleObjects(2, waits, FALSE, INFINITE) == WAIT_OBJECT_0 + 1)
        {
            for (;;)
            {
                Job job;
                {
                    std::lock_guard<std::mutex> lock(g_mutex);
                    if (g_queue.empty() || WaitForSingleObject(g_stop, 0) == WAIT_OBJECT_0) break;
                    job = g_queue.front(); g_running = true; g_error.clear();
                }
                try { BakeOne(job); } catch (...) { Fail("the bake failed"); }
                std::lock_guard<std::mutex> lock(g_mutex);
                g_running = false;
                g_queue.erase(g_queue.begin());
            }
        }
    }
    DWORD WINAPI Main(void*) { try { Work(); } catch (...) {} return 0; }
}

void Install()
{
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    g_root = exe;
    for (int i = 0; i < 2; ++i) g_root.resize(g_root.find_last_of(L'\\') == std::wstring::npos ? 0 : g_root.find_last_of(L'\\'));
    g_dir = rp::PluginDir() + L"\\skylight";
    g_cacheMb = rp::ConfigGetInt("preview", "sky_cache_mb", 100);
    if (g_cacheMb < 10) g_cacheMb = 10;
    RemoveLeftovers();
}
void Shutdown()
{
    if (!g_thread) return;
    SetEvent(g_stop);
    WaitForSingleObject(g_thread, INFINITE);
    CloseHandle(g_thread); CloseHandle(g_wake); CloseHandle(g_stop);
    g_thread = g_wake = g_stop = nullptr;
}
std::string Find(const std::string& ssi, const std::string& key)
{
    const std::wstring name = FileName(ssi, key), shipped = g_dir + L"\\" + name, cached = g_dir + L"\\cache\\" + name;
    if (Exists(shipped)) return Narrow(shipped);
    if (!Exists(cached)) return "";
    HANDLE h = CreateFileW(cached.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h != INVALID_HANDLE_VALUE)        // the least recently used go first
    {
        FILETIME now; GetSystemTimeAsFileTime(&now);
        SetFileTime(h, nullptr, nullptr, &now);
        CloseHandle(h);
    }
    return Narrow(cached);
}
void Drop(const std::string& path) { if (path.find("\\skylight\\cache\\") != std::string::npos) DeleteFileA(path.c_str()); }
bool Bake(const std::string& ssi, const std::string& key, bool alone)
{
    if (!Exists(g_root + L"\\bin\\Radiant_modtools.exe")) { Fail("no Radiant to bake with"); return false; }
    if (!g_thread)
    {
        g_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        g_stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        g_thread = g_wake && g_stop ? CreateThread(nullptr, 0, &Main, nullptr, 0, nullptr) : nullptr;
        if (!g_thread) { Fail("no worker thread"); return false; }
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    if (alone) g_queue.resize(g_running ? 1 : 0);
    for (const Job& j : g_queue) if (j.key == key && j.ssi == ssi) return true;
    g_queue.push_back({ ssi, key });
    SetEvent(g_wake);
    return true;
}
std::string StockLed() { return Narrow(g_root + L"\\share\\raw\\maps\\mp\\assetviewer.led"); }
bool Busy(const std::string& key)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    for (const Job& j : g_queue) if (j.key == key) return true;
    return false;
}
std::string LastError() { std::lock_guard<std::mutex> lock(g_mutex); return g_error; }
std::string Status()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    return "bakes " + std::string(g_running ? "running: " + g_queue.front().ssi : "idle") + ", queued " + std::to_string(g_queue.size() - (g_running ? 1 : 0))
         + ", cached " + std::to_string(diskcap::List(g_dir + L"\\cache", L"*.led").size()) + ", shipped " + std::to_string(diskcap::List(g_dir, L"*.led").size())
         + (g_error.empty() ? "" : ", last error: " + g_error);
}
}
