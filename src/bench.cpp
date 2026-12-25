// MAP (bench.h has the contract)
//   hardware ........... CpuLines, GpuLines, DiskLines, DisplayLines, BuildHardware, Hardware
//   machine tests ...... CpuChunk, CpuScore, MemoryCopy, DiskSpeed
//   view pass .......... Tick, NoteCamDraw, FinishView
//   result ............. Stats, Worker, Run, Status
#include <windows.h>
#include <winioctl.h>
#include <shlobj.h>
#include <shellapi.h>
#include <dxgi.h>
#include <intrin.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>
#include "bench.h"
#include "plugins.h"
#include "config.h"
#include "app.h"
#include "mainthread.h"
#include "hooks.h"
#include "render.h"
#include "radiant_addrs.h"
#include "log.h"
#include "version.h"

namespace
{
    using Lines = std::vector<std::pair<std::string, std::string>>;

    std::string Narrow(const std::wstring& w)
    {
        int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
        std::string s(n ? n - 1 : 0, '\0');
        if (n) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, &s[0], n, nullptr, nullptr);
        return s;
    }
    std::string Fmt(const char* f, ...)
    {
        char b[256]; va_list ap; va_start(ap, f); _vsnprintf_s(b, _TRUNCATE, f, ap); va_end(ap); return b;
    }
    std::string Trim(std::string s)
    {
        while (!s.empty() && (s.back() == ' ' || s.back() == '\0')) s.pop_back();
        size_t a = s.find_first_not_of(' ');
        return a == std::string::npos ? "" : s.substr(a);
    }
    double QpcSeconds(long long ticks)
    {
        static double inv = 0;
        if (!inv) { LARGE_INTEGER f; QueryPerformanceFrequency(&f); inv = 1.0 / double(f.QuadPart); }
        return double(ticks) * inv;
    }
    double Now() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return QpcSeconds(t.QuadPart); }

    // ---- hardware ----
    void CpuLines(Lines& out)
    {
        int r[4] = {};
        char brand[49] = {};
        __cpuid(r, 0x80000000);
        if (unsigned(r[0]) >= 0x80000004)
            for (int i = 0; i < 3; ++i) { __cpuid(r, 0x80000002 + i); memcpy(brand + i * 16, r, 16); }
        out.push_back({ "cpu", Trim(brand) });

        int cores = 0, classes = 0;
        DWORD len = 0;
        GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &len);
        std::vector<BYTE> buf(len);
        if (len && GetLogicalProcessorInformationEx(RelationProcessorCore, reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buf.data()), &len))
        {
            bool seen[256] = {};
            for (DWORD off = 0; off < len;)
            {
                auto* e = reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buf.data() + off);
                if (!e->Size) break;
                if (e->Relationship == RelationProcessorCore) { ++cores; if (!seen[e->Processor.EfficiencyClass]) { seen[e->Processor.EfficiencyClass] = true; ++classes; } }
                off += e->Size;
            }
        }
        out.push_back({ "cpu_cores", std::to_string(cores) });
        out.push_back({ "cpu_threads", std::to_string(GetActiveProcessorCount(ALL_PROCESSOR_GROUPS)) });
        out.push_back({ "cpu_hybrid", classes > 1 ? "yes" : "no" });

        // AVX needs the OS to save the ymm state, AVX-512 the zmm and mask state
        __cpuid(r, 1);
        bool sse42 = (r[2] >> 20) & 1, fma = (r[2] >> 12) & 1, osxsave = (r[2] >> 27) & 1, avx = (r[2] >> 28) & 1;
        unsigned long long xcr = osxsave ? _xgetbv(0) : 0;
        bool ymm = (xcr & 6) == 6, zmm = (xcr & 0xE6) == 0xE6;
        __cpuid(r, 0);
        int b7 = 0;
        if (r[0] >= 7) { __cpuidex(r, 7, 0); b7 = r[1]; }
        std::string f;
        if (sse42) f += "sse4.2 ";
        if (avx && ymm) f += "avx ";
        if (fma && ymm) f += "fma ";
        if (((b7 >> 5) & 1) && ymm) f += "avx2 ";
        if ((b7 >> 8) & 1) f += "bmi2 ";
        if (((b7 >> 16) & 1) && zmm) f += "avx512f ";
        out.push_back({ "cpu_features", Trim(f) });
    }

    void MemoryLines(Lines& out)
    {
        MEMORYSTATUSEX m{ sizeof m };
        if (!GlobalMemoryStatusEx(&m)) return;
        out.push_back({ "ram_gb", Fmt("%.1f", double(m.ullTotalPhys) / (1ull << 30)) });
        out.push_back({ "ram_free_gb", Fmt("%.1f", double(m.ullAvailPhys) / (1ull << 30)) });
        out.push_back({ "commit_limit_gb", Fmt("%.1f", double(m.ullTotalPageFile) / (1ull << 30)) });
    }

    bool InExeDir(const wchar_t* module)
    {
        HMODULE h = GetModuleHandleW(module);
        if (!h) return false;
        wchar_t a[MAX_PATH * 2] = {}, b[MAX_PATH * 2] = {};
        GetModuleFileNameW(h, a, MAX_PATH * 2); GetModuleFileNameW(nullptr, b, MAX_PATH * 2);
        wchar_t* sa = wcsrchr(a, L'\\'); wchar_t* sb = wcsrchr(b, L'\\');
        if (!sa || !sb) return false;
        *sa = 0; *sb = 0;
        return _wcsicmp(a, b) == 0;
    }

    void GpuLines(Lines& out)
    {
        // a d3d11.dll beside the editor is the DXVK one
        out.push_back({ "renderer", InExeDir(L"d3d11.dll") ? "DXVK (Vulkan)" : "Direct3D 11" });
        HMODULE dxgi = LoadLibraryW(L"dxgi.dll");
        using Create_t = HRESULT(WINAPI*)(REFIID, void**);
        auto create = dxgi ? reinterpret_cast<Create_t>(GetProcAddress(dxgi, "CreateDXGIFactory1")) : nullptr;
        IDXGIFactory1* fac = nullptr;
        if (!create || FAILED(create(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&fac))) || !fac) { out.push_back({ "gpu", "unknown" }); return; }
        int n = 0;
        IDXGIAdapter1* ad = nullptr;
        for (UINT i = 0; fac->EnumAdapters1(i, &ad) != DXGI_ERROR_NOT_FOUND; ++i)
        {
            DXGI_ADAPTER_DESC1 d{};
            if (SUCCEEDED(ad->GetDesc1(&d)) && !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
            {
                std::string key = n ? "gpu" + std::to_string(n + 1) : "gpu";
                out.push_back({ key, Narrow(d.Description) });
                out.push_back({ key + "_vendor", Fmt("%04X", d.VendorId) });
                out.push_back({ key + "_vram_gb", Fmt("%.1f", double(d.DedicatedVideoMemory) / (1ull << 30)) });
                LARGE_INTEGER v{};
                if (SUCCEEDED(ad->CheckInterfaceSupport(__uuidof(IDXGIDevice), &v)))
                    out.push_back({ key + "_driver", Fmt("%u.%u.%u.%u", HIWORD(v.HighPart), LOWORD(v.HighPart), HIWORD(v.LowPart), LOWORD(v.LowPart)) });
                ++n;
            }
            ad->Release(); ad = nullptr;
        }
        fac->Release();
        if (!n) out.push_back({ "gpu", "none found" });
    }

    void DisplayLines(Lines& out)
    {
        DEVMODEW dm{}; dm.dmSize = sizeof dm;
        if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm))
            out.push_back({ "display", Fmt("%lux%lu @ %lu Hz", dm.dmPelsWidth, dm.dmPelsHeight, dm.dmDisplayFrequency) });
        out.push_back({ "monitors", std::to_string(GetSystemMetrics(SM_CMONITORS)) });
        HDC dc = GetDC(nullptr);
        if (dc) { out.push_back({ "dpi", std::to_string(GetDeviceCaps(dc, LOGPIXELSX)) }); ReleaseDC(nullptr, dc); }
    }

    // The folder the disk test writes in: the installed plugins folder (the game's drive), else the host's folder
    std::wstring DiskDir()
    {
        wchar_t exe[MAX_PATH * 2] = {}; GetModuleFileNameW(nullptr, exe, MAX_PATH * 2);
        std::wstring dir = exe;
        size_t s = dir.find_last_of(L'\\');
        dir = (s == std::wstring::npos ? dir : dir.substr(0, s)) + L"\\plugins";
        DWORD a = GetFileAttributesW(dir.c_str());
        return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) ? dir : Cfg().dllDir;
    }

    const char* BusName(int bus)
    {
        switch (bus)
        {
        case 3: return "ATA"; case 7: return "USB"; case 8: return "RAID"; case 10: return "SAS"; case 11: return "SATA";
        case 12: return "SD"; case 13: return "MMC"; case 14: return "virtual"; case 15: return "file-backed virtual";
        case 16: return "Storage Spaces"; case 17: return "NVMe";
        }
        return "other";
    }

    void DiskLines(Lines& out)
    {
        std::wstring dir = DiskDir();
        if (dir.size() < 2 || dir[1] != L':') { out.push_back({ "disk", "network or unknown path" }); return; }
        std::wstring vol = std::wstring(L"\\\\.\\") + dir[0] + L":";
        std::string kind = "unknown", bus = "unknown";
        HANDLE h = CreateFileW(vol.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h != INVALID_HANDLE_VALUE)
        {
            STORAGE_PROPERTY_QUERY q{}; DWORD got = 0;
            q.PropertyId = StorageDeviceSeekPenaltyProperty; q.QueryType = PropertyStandardQuery;
            DEVICE_SEEK_PENALTY_DESCRIPTOR sp{};
            if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof q, &sp, sizeof sp, &got, nullptr) && got >= sizeof sp)
                kind = sp.IncursSeekPenalty ? "HDD" : "SSD";
            q.PropertyId = StorageDeviceProperty;
            BYTE raw[1024] = {};
            if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof q, raw, sizeof raw, &got, nullptr) && got >= sizeof(STORAGE_DEVICE_DESCRIPTOR))
                bus = BusName(reinterpret_cast<STORAGE_DEVICE_DESCRIPTOR*>(raw)->BusType);
            CloseHandle(h);
        }
        out.push_back({ "disk", kind + ", " + bus });
        ULARGE_INTEGER freeB{}, totalB{};
        if (GetDiskFreeSpaceExW(dir.c_str(), &freeB, &totalB, nullptr))
            out.push_back({ "disk_free_gb", Fmt("%.0f of %.0f", double(freeB.QuadPart) / (1ull << 30), double(totalB.QuadPart) / (1ull << 30)) });
    }

    void WindowsLines(Lines& out)
    {
        using RtlGetVersion_t = LONG(WINAPI*)(OSVERSIONINFOW*);
        auto fn = reinterpret_cast<RtlGetVersion_t>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion"));
        OSVERSIONINFOW v{ sizeof v };
        if (!fn || fn(&v) != 0) return;
        const wchar_t* key = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
        DWORD ubr = 0, sz = sizeof ubr;
        RegGetValueW(HKEY_LOCAL_MACHINE, key, L"UBR", RRF_RT_REG_DWORD, nullptr, &ubr, &sz);
        wchar_t disp[64] = {}; sz = sizeof disp;
        RegGetValueW(HKEY_LOCAL_MACHINE, key, L"DisplayVersion", RRF_RT_REG_SZ, nullptr, disp, &sz);
        out.push_back({ "windows", Fmt("%lu.%lu.%lu.%lu", v.dwMajorVersion, v.dwMinorVersion, v.dwBuildNumber, ubr) + (disp[0] ? " (" + Narrow(disp) + ")" : "") });
        SYSTEM_POWER_STATUS ps{};
        if (GetSystemPowerStatus(&ps))
            out.push_back({ "power", ps.ACLineStatus == 0 ? "battery" : (ps.BatteryFlag & 128) ? "mains, no battery" : "mains, has battery" });
    }

    Lines BuildHardware()
    {
        Lines l;
        CpuLines(l); MemoryLines(l); GpuLines(l); DisplayLines(l); DiskLines(l); WindowsLines(l);
        return l;
    }

    std::string Join(const Lines& l)
    {
        std::string s;
        for (const auto& kv : l) s += kv.first + " = " + kv.second + "\n";
        return s;
    }

    // ---- machine tests ----
    // One fixed unit of scalar integer and floating point work
    unsigned long long CpuChunk(unsigned long long x)
    {
        double f = 1.0;
        x |= 1;
        for (int i = 0; i < 1000000; ++i)
        {
            x ^= x << 13; x ^= x >> 7; x ^= x << 17;
            f = f * 0.999999 + double(x & 0xFFFF) * 1e-6;
        }
        return x + static_cast<unsigned long long>(f);
    }

    struct CpuJob { std::atomic<bool>* go; std::atomic<bool>* stop; std::atomic<long long>* chunks; };
    DWORD WINAPI CpuThread(void* arg)
    {
        CpuJob* j = static_cast<CpuJob*>(arg);
        while (!j->go->load()) Sleep(0);
        unsigned long long x = GetCurrentThreadId();
        while (!j->stop->load()) { x = CpuChunk(x); j->chunks->fetch_add(1); }
        return DWORD(x & 1);
    }

    // Million loop steps per second over `threads` threads running for `ms`
    double CpuScore(int threads, int ms)
    {
        threads = std::max(1, std::min(threads, 64));
        std::atomic<bool> go{ false }, stop{ false };
        std::atomic<long long> chunks{ 0 };
        CpuJob job{ &go, &stop, &chunks };
        std::vector<HANDLE> hs;
        for (int i = 0; i < threads; ++i) { HANDLE h = CreateThread(nullptr, 0, CpuThread, &job, 0, nullptr); if (h) hs.push_back(h); }
        if (hs.empty()) return 0;
        double t0 = Now();
        go = true;
        Sleep(ms);
        long long done = chunks.load();
        double dt = Now() - t0;
        stop = true;
        WaitForMultipleObjects(DWORD(hs.size()), hs.data(), TRUE, INFINITE);
        for (HANDLE h : hs) CloseHandle(h);
        return dt > 0 ? double(done) / dt : 0;
    }

    // GB per second of a 128 MB memcpy, best of four. 0 when the memory is not there
    double MemoryCopy()
    {
        const size_t n = 128u << 20;
        void* a = VirtualAlloc(nullptr, n, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        void* b = VirtualAlloc(nullptr, n, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        double best = 0;
        if (a && b)
        {
            memset(a, 1, n); memset(b, 2, n);
            for (int i = 0; i < 4; ++i)
            {
                double t0 = Now();
                memcpy(b, a, n);
                double dt = Now() - t0;
                if (dt > 0) best = std::max(best, double(n) / dt / (1ull << 30));
            }
        }
        if (a) VirtualFree(a, 0, MEM_RELEASE);
        if (b) VirtualFree(b, 0, MEM_RELEASE);
        return best;
    }

    // 64 MB written and read back past the file cache, MB per second. The file deletes itself on close
    bool DiskSpeed(double& writeMbps, double& readMbps)
    {
        const DWORD chunk = 1u << 20; const int count = 64;
        std::wstring path = DiskDir() + L"\\mtplugins-bench-" + std::to_wstring(GetCurrentProcessId()) + L".tmp";
        HANDLE h = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                               FILE_FLAG_NO_BUFFERING | FILE_FLAG_WRITE_THROUGH | FILE_FLAG_DELETE_ON_CLOSE | FILE_ATTRIBUTE_TEMPORARY, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        BYTE* buf = static_cast<BYTE*>(VirtualAlloc(nullptr, chunk, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        bool ok = buf != nullptr;
        if (ok)
        {
            unsigned x = 12345;
            for (DWORD i = 0; i < chunk; ++i) { x = x * 1664525u + 1013904223u; buf[i] = BYTE(x >> 24); }
            double t0 = Now();
            for (int i = 0; ok && i < count; ++i) { DWORD w = 0; ok = WriteFile(h, buf, chunk, &w, nullptr) && w == chunk; }
            double dt = Now() - t0;
            if (ok && dt > 0) writeMbps = count / dt;
            ok = ok && SetFilePointer(h, 0, nullptr, FILE_BEGIN) == 0;
            t0 = Now();
            for (int i = 0; ok && i < count; ++i) { DWORD r = 0; ok = ReadFile(h, buf, chunk, &r, nullptr) && r == chunk; }
            dt = Now() - t0;
            if (ok && dt > 0) readMbps = count / dt;
            VirtualFree(buf, 0, MEM_RELEASE);
        }
        CloseHandle(h);
        return ok;
    }

    // ---- state ----
    std::mutex  g_mu;
    std::string g_status = "no benchmark made yet";
    std::string g_hardware;
    std::atomic<bool> g_busy{ false };

    void SetStatus(const std::string& s) { { std::lock_guard<std::mutex> lk(g_mu); g_status = s; } LOG("bench: %s", s.c_str()); }

    // main thread only
    const int   kWarmup = 10, kFrames = 200;
    const float kYawStep = 360.0f / kFrames;
    std::atomic<bool> g_viewActive{ false };
    bool        g_interactive = false;
    int         g_draws = 0, g_viewW = 0, g_viewH = 0;
    double      g_viewBegan = 0, g_lastDrawBegin = 0;
    float       g_origin[3], g_angles[3];
    std::vector<float> g_drawMs, g_intervalMs;
    struct DrawRing { float ms[64]; unsigned n = 0; float scale = 0; };
    DrawRing    g_ring[4];
    const char* const kViewName[4] = { "xy_side", "xy_front", "xy_top", "cam" };
    std::atomic<bool> g_adapterSeen{ false };
    std::string g_activeGpu;    // under g_mu
    double      g_startupMs = -1, g_mapLoadBegan = 0, g_mapLoadMs = -1, g_mapFileKb = -1;

    struct Job
    {
        bool interactive = false;
        std::string head, editor;
        std::vector<float> drawMs, intervalMs;
        int viewW = 0, viewH = 0;
    };

    void Stats(std::string& out, const char* name, std::vector<float> v)
    {
        if (v.empty()) return;
        std::sort(v.begin(), v.end());
        double sum = 0; for (float f : v) sum += f;
        out += Fmt("%s_avg = %.2f\n", name, sum / v.size());
        out += Fmt("%s_median = %.2f\n", name, v[v.size() / 2]);
        out += Fmt("%s_p99 = %.2f\n", name, v[std::min(v.size() - 1, v.size() * 99 / 100)]);
        out += Fmt("%s_max = %.2f\n", name, v.back());
    }

    DWORD WINAPI Worker(void* arg)
    {
        Job* job = static_cast<Job*>(arg);
        std::wstring path;
        bool saved = false;
        try
        {
            std::string text = bench::Compose(job->head, job->editor);
            if (!job->drawMs.empty())
            {
                text += Fmt("view_frames = %zu\nview_size = %dx%d\n", job->drawMs.size(), job->viewW, job->viewH);
                Stats(text, "view_draw_ms", job->drawMs);
                Stats(text, "view_interval_ms", job->intervalMs);
            }

            wchar_t desk[MAX_PATH] = {};
            SYSTEMTIME st; GetLocalTime(&st);
            wchar_t name[96];
            _snwprintf_s(name, _TRUNCATE, L"\\MTPlugins-benchmark-%04d%02d%02d-%02d%02d%02d.txt", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
            if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_DESKTOPDIRECTORY, nullptr, 0, desk))) path = std::wstring(desk) + name;
            else path = Cfg().dllDir + name;
            HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
            if (h != INVALID_HANDLE_VALUE)
            {
                DWORD put = 0;
                saved = WriteFile(h, text.data(), DWORD(text.size()), &put, nullptr) && put == text.size();
                CloseHandle(h);
            }
            SetStatus(saved ? "saved: " + Narrow(path) : "failed: could not write " + Narrow(path));
        }
        catch (...) { SetStatus("failed: out of memory"); }
        bool interactive = job->interactive;
        delete job;
        g_busy = false;
        if (interactive)
            mt::Post([saved, path]()
            {
                if (!saved) { MessageBoxW(mt::MainWindow(), L"The benchmark file could not be written.", L"MTPlugins", MB_OK | MB_ICONWARNING); return; }
                std::wstring file = path.substr(path.find_last_of(L'\\') + 1);
                std::wstring msg = L"Benchmark saved on your Desktop:\n" + file + L"\n\nTo share it, attach it to an issue at github.com/Aidan601/MTPlugins/issues "
                                   L"or send it to whoever asked you for it.";
                MessageBoxW(mt::MainWindow(), msg.c_str(), L"MTPlugins", MB_OK | MB_ICONINFORMATION);
                std::wstring arg = L"/select,\"" + path + L"\"";
                ShellExecuteW(nullptr, L"open", L"explorer.exe", arg.c_str(), nullptr, SW_SHOWNORMAL);
            });
        return 0;
    }

    // main thread: the view pass is over (or there was none), the machine tests follow on a worker
    void StartWorker()
    {
        Job* job = new Job;
        job->interactive = g_interactive;
        job->head = bench::Head("benchmark");
        job->editor = bench::EditorLines();
        job->drawMs.swap(g_drawMs); job->intervalMs.swap(g_intervalMs);
        job->viewW = g_viewW; job->viewH = g_viewH;
        SetStatus("running: machine tests");
        HANDLE t = CreateThread(nullptr, 0, Worker, job, 0, nullptr);
        if (t) CloseHandle(t);
        else { delete job; g_busy = false; SetStatus("failed: no worker thread"); }
    }

    void FinishView()
    {
        g_viewActive = false;
        hooks::SetCamera(g_origin, g_angles);
        hooks::RequestRedraw(rt::kRedraw3D);
        render::CamParams cam = render::LastCam();
        g_viewW = cam.width; g_viewH = cam.height;
        LOG("bench: view pass %d draw(s) in %.1f s", g_draws, Now() - g_viewBegan);
        StartWorker();
    }
}

namespace bench
{
    std::string Hardware()
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_hardware.empty())
        {
            try { g_hardware = Join(BuildHardware()); }
            catch (...) { g_hardware = "hardware = unknown\n"; }
        }
        return g_hardware;
    }

    std::string Head(const char* source)
    {
        SYSTEMTIME st; GetLocalTime(&st);
        std::string h = "MTPlugins benchmark 1\n";
        h += "mtplugins = " MTPLUGINS_VERSION "\n";
        h += std::string("app = ") + app::Name() + "\n";
        h += std::string("source = ") + source + "\n";
        h += Fmt("created = %04d-%02d-%02d %02d:%02d\n", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute);
        return h;
    }

    std::string EditorLines()
    {
        std::string list;
        for (ModToolsPlugin* p : plugins::All())
            if (p->state == ModToolsPlugin::Loaded) list += (list.empty() ? "" : ", ") + p->name + " " + (p->version.empty() ? "?" : p->version);
        std::string e = "plugins = " + list + "\n";
        if (g_startupMs >= 0) e += Fmt("startup_ms = %.0f\n", g_startupMs);
        if (g_mapLoadMs >= 0) e += Fmt("map_load_ms = %.0f\n", g_mapLoadMs);
        if (g_mapFileKb >= 0) e += Fmt("map_file_kb = %.0f\n", g_mapFileKb);
        { std::lock_guard<std::mutex> lk(g_mu); if (!g_activeGpu.empty()) e += "gpu_active = " + g_activeGpu + "\n"; }
        if (app::IsRadiant() && rt::VerifyBinary())
        {
            e += Fmt("max_fps = %.0f\n", *reinterpret_cast<float*>(rt::g_prefMaxFps));
            if (!hooks::CurrentMapPath().empty() && !hooks::InMapLoad() && !hooks::IsReloading())
            {
                int ents = 0, brushes = 0, prefabs = 0;
                hooks::ForEachEntity([&](hooks::RadPtr ent)
                {
                    ++ents;
                    std::string cls;
                    if (hooks::EntityKeyValue(ent, "classname", cls) && cls == "misc_prefab") ++prefabs;
                    hooks::ForEachEntityBrush(ent, [&](hooks::RadPtr) { ++brushes; });
                });
                e += Fmt("map_entities = %d\nmap_brushes = %d\nmap_prefabs = %d\n", ents, brushes, prefabs);
            }
        }
        // the last 64 draws of each view, taken while the user worked
        for (int v = 0; v < 4; ++v)
        {
            const DrawRing& r = g_ring[v];
            unsigned n = std::min(r.n, 64u);
            if (!n) continue;
            double sum = 0; float mx = 0;
            for (unsigned i = 0; i < n; ++i) { sum += r.ms[i]; mx = std::max(mx, r.ms[i]); }
            e += Fmt("%s_draws = %u\n%s_draw_ms_last = %.2f\n%s_draw_ms_avg = %.2f\n%s_draw_ms_max = %.2f\n", kViewName[v], r.n, kViewName[v], r.ms[(r.n - 1) & 63], kViewName[v], sum / n, kViewName[v], mx);
            if (v < 3) e += Fmt("%s_scale = %.4f\n", kViewName[v], r.scale);
        }
        return e;
    }

    std::string Compose(const std::string& head, const std::string& editor)
    {
        std::string text = head + "\n[hardware]\n" + Hardware();
        int threads = int(GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
        double single = 0;
        for (int i = 0; i < 3; ++i) single = std::max(single, CpuScore(1, 300));
        double all = CpuScore(threads, 600);
        text += "\n[machine]\n";
        text += Fmt("cpu_single = %.1f\n", single);
        text += Fmt("cpu_all = %.1f\n", all);
        text += Fmt("cpu_scaling = %.2f\n", single > 0 ? all / single : 0.0);
        text += Fmt("memory_copy_gbps = %.2f\n", MemoryCopy());
        double w = 0, r = 0;
        if (DiskSpeed(w, r)) text += Fmt("disk_write_mbps = %.0f\ndisk_read_mbps = %.0f\n", w, r);
        else text += "disk_test = failed\n";
        return text + "\n[editor]\n" + editor;
    }

    std::string Status() { std::lock_guard<std::mutex> lk(g_mu); return std::string(g_busy ? "busy: " : "") + g_status; }

    void Run(bool ask)
    {
        if (g_busy) { if (ask) MessageBoxW(mt::MainWindow(), L"A benchmark is already running.", L"MTPlugins", MB_OK | MB_ICONINFORMATION); return; }
        bool view = app::IsRadiant() && !hooks::CurrentMapPath().empty() && !hooks::InMapLoad() && !hooks::IsReloading();
        if (ask)
        {
            std::wstring q = L"Run the MTPlugins benchmark?\n\nIt takes about 15 seconds";
            q += view ? L" and the 3D view turns once around. Leave the editor alone until it is done.\n\n" : L".\n\n";
            q += L"It saves one text file on your Desktop with your PC's hardware (processor, memory, graphics card, drive type, Windows version) "
                 L"and the measured times. No user name, computer name or folder names. Nothing is uploaded.";
            if (MessageBoxW(mt::MainWindow(), q.c_str(), L"MTPlugins", MB_YESNO | MB_ICONQUESTION) != IDYES) return;
        }
        g_busy = true;
        g_interactive = ask;
        g_drawMs.clear(); g_intervalMs.clear();
        g_draws = 0; g_viewW = g_viewH = 0; g_lastDrawBegin = 0;
        if (view && hooks::GetCamera(g_origin, g_angles))
        {
            g_viewBegan = Now();
            g_viewActive = true;
            SetStatus("running: 3D view pass");
        }
        else StartWorker();
    }

    void Tick()
    {
        if (g_startupMs < 0)
        {
            FILETIME c, e, k, u, now;
            g_startupMs = 0;
            if (GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u))
            {
                GetSystemTimeAsFileTime(&now);
                ULARGE_INTEGER a, b; a.LowPart = c.dwLowDateTime; a.HighPart = c.dwHighDateTime; b.LowPart = now.dwLowDateTime; b.HighPart = now.dwHighDateTime;
                g_startupMs = double(b.QuadPart - a.QuadPart) / 10000.0;
            }
        }
        if (!g_viewActive) return;
        if (g_draws >= kWarmup + kFrames || Now() - g_viewBegan > 20.0 || hooks::InMapLoad()) { FinishView(); return; }
        float a[3] = { g_angles[0], g_angles[1] + kYawStep * float(g_draws), g_angles[2] };
        hooks::SetCamera(g_origin, a);
        hooks::RequestRedraw(rt::kRedraw3D);
    }

    void NoteMapLoading() { g_mapLoadBegan = Now(); }

    void NoteMapLoaded(const std::wstring& path)
    {
        if (!g_mapLoadBegan) return;
        g_mapLoadMs = (Now() - g_mapLoadBegan) * 1000.0;
        g_mapLoadBegan = 0;
        WIN32_FILE_ATTRIBUTE_DATA fa;
        g_mapFileKb = GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa)
            ? double((static_cast<unsigned long long>(fa.nFileSizeHigh) << 32) | fa.nFileSizeLow) / 1024.0 : -1;
    }

    void NoteDraw(int view, long long qpcBegin, long long qpcEnd, float scale)
    {
        if (view < 0 || view > 3) return;
        double begin = QpcSeconds(qpcBegin);
        float ms = float((QpcSeconds(qpcEnd) - begin) * 1000.0);
        DrawRing& r = g_ring[view];
        r.ms[r.n++ & 63] = ms; r.scale = scale;
        if (view != 3 || !g_viewActive) return;
        if (++g_draws > kWarmup)
        {
            g_drawMs.push_back(ms);
            if (g_lastDrawBegin) g_intervalMs.push_back(float((begin - g_lastDrawBegin) * 1000.0));
        }
        g_lastDrawBegin = begin;
    }

    void NoteSwapChain(void* dxgiSwapChain)
    {
        if (g_adapterSeen.exchange(true)) return;
        IDXGISwapChain* sc = static_cast<IDXGISwapChain*>(dxgiSwapChain);
        IDXGIDevice* dev = nullptr; IDXGIAdapter* ad = nullptr;
        DXGI_ADAPTER_DESC d{};
        if (SUCCEEDED(sc->GetDevice(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dev))) && dev && SUCCEEDED(dev->GetAdapter(&ad)) && ad && SUCCEEDED(ad->GetDesc(&d)))
        {
            std::lock_guard<std::mutex> lk(g_mu);
            g_activeGpu = Narrow(d.Description);
        }
        if (ad) ad->Release();
        if (dev) dev->Release();
    }
}
