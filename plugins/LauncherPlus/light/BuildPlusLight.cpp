// Wrapper for the launcher's Light step (kill-on-close job), started by BuildPlusBridge.dll. With [light] patches=1 and
// the known Radiant build it loads BuildPlusLightRT.dll first, on failure a fresh stock Radiant bakes instead.
// Usage: BuildPlusLight.exe [--low-rays 64] --real <Radiant_modtools.exe> -- -ledSilent +low|+medium|+high ... <map>
// --ahead <launcher pid> <compile pid>: load the map beside the compile and wait to be claimed (ahead.h), started by the bridge.
#include <windows.h>
#include <tlhelp32.h>
#include <string>
#include <vector>
#include <cstdio>
#include <mutex>
#include <thread>
#include "../worker/inject.h"
#include "ahead.h"

namespace
{
    // Radiant_modtools.exe, the current Steam build the bake module's addresses are for
    constexpr unsigned char kRadiantSha256[32] = {
        0xb4,0x4c,0x6d,0x21,0x42,0x6b,0x9e,0x33,0xb4,0x46,0x33,0x45,0x02,0x06,0x71,0x61,
        0x3e,0xfd,0xc7,0x67,0x8b,0xd3,0x9e,0x3b,0x36,0xd5,0x46,0x34,0xeb,0x85,0x10,0x91};

    std::wstring Parent(const std::wstring& p) { return p.substr(0, p.find_last_of(L"\\/")); }

    DWORD g_parent = 0;   // our parent process, set by FromLauncher
    // true when the Mod Tools Launcher started us (through the bridge), not a script
    bool FromLauncher()
    {
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap == INVALID_HANDLE_VALUE) return false;
        PROCESSENTRY32W e = { sizeof(e) };
        DWORD parent = 0;
        for (BOOL ok = Process32FirstW(snap, &e); ok; ok = Process32NextW(snap, &e))
            if (e.th32ProcessID == GetCurrentProcessId()) { parent = e.th32ParentProcessID; break; }
        g_parent = parent;
        bool launcher = false;
        e.dwSize = sizeof(e);
        for (BOOL ok = parent ? Process32FirstW(snap, &e) : FALSE; ok; ok = Process32NextW(snap, &e))
            if (e.th32ProcessID == parent) { launcher = !_wcsicmp(e.szExeFile, L"modlauncher.exe"); break; }
        CloseHandle(snap);
        return launcher;
    }

    std::wstring Quote(const std::wstring& s)
    {
        if (!s.empty() && s.find_first_of(L" \t\n\v\"") == std::wstring::npos) return s;
        std::wstring out = L"\"";
        size_t slashes = 0;
        for (wchar_t c : s)
        {
            if (c == L'\\') { ++slashes; continue; }
            out.append(c == L'"' ? slashes * 2 + 1 : slashes, L'\\');
            slashes = 0;
            out += c;
        }
        out.append(slashes * 2, L'\\');
        return out + L"\"";
    }

    HANDLE g_out = nullptr;   // where Radiant and our own lines go: stdout, or the held run's pipe

    // the launcher shows stdout, so user messages go there
    void Say(const char* text)
    {
        const std::string line = std::string("[BetterBuild] ") + text + "\n";
        DWORD wrote = 0;
        WriteFile(g_out, line.data(), DWORD(line.size()), &wrote, nullptr);
    }

    int Fail(const char* what, DWORD error)
    {
        char line[300];
        snprintf(line, sizeof line, "%s (Win32 %lu).", what, error);
        Say(line);
        return error ? (int)error : 1;
    }

    // gated: the held run, never falls back to stock code (stock Radiant would bake without waiting)
    int Run(const std::wstring& real, const std::vector<std::wstring>& args, bool patches, const std::wstring& pluginDir, bool gated = false)
    {
        std::wstring line = Quote(real);
        for (const std::wstring& arg : args) line += L" " + Quote(arg);
        std::vector<wchar_t> command(line.begin(), line.end());
        command.push_back(0);

        HANDLE job = CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!job || !SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof limits))
        {
            const DWORD error = GetLastError();
            if (job) CloseHandle(job);
            return Fail("Cannot create the cancellation job", error);
        }

        STARTUPINFOW startup = {};
        startup.cb = sizeof startup;
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
        startup.hStdOutput = g_out;
        startup.hStdError = gated ? g_out : GetStdHandle(STD_ERROR_HANDLE);
        PROCESS_INFORMATION child = {};
        auto start = [&]() -> DWORD {
            if (!CreateProcessW(real.c_str(), command.data(), nullptr, nullptr, TRUE, CREATE_SUSPENDED, nullptr, nullptr, &startup, &child))
                return GetLastError();
            if (!AssignProcessToJobObject(job, child.hProcess))
            {
                const DWORD error = GetLastError();
                TerminateProcess(child.hProcess, 1);
                CloseHandle(child.hThread); CloseHandle(child.hProcess);
                return error ? error : 1;
            }
            return 0;
        };
        if (const DWORD error = start())
        {
            CloseHandle(job);
            return Fail("Could not start Radiant for the light bake", error);
        }

        if (gated && (!inject::Sha256Equals(real, kRadiantSha256) || inject::Install(child, pluginDir + L"\\BuildPlusLightRT.dll", "BuildPlusLightStart", 1) != 1))
        {
            TerminateProcess(child.hProcess, 1);
            CloseHandle(child.hThread); CloseHandle(child.hProcess); CloseHandle(job);
            return int(ahead::kStaleExit);
        }
        if (gated) {}
        else if (patches)
        {
            if (!inject::Sha256Equals(real, kRadiantSha256))
                Say("Unknown Radiant_modtools.exe build, lighting with stock code.");
            else if (inject::Install(child, pluginDir + L"\\BuildPlusLightRT.dll", "BuildPlusLightStart", 1) != 1)
            {
                Say("Light improvements could not be installed (antivirus or a changed DLL?), lighting with stock code.");
                TerminateProcess(child.hProcess, ERROR_DLL_INIT_FAILED);
                WaitForSingleObject(child.hProcess, INFINITE);
                CloseHandle(child.hThread); CloseHandle(child.hProcess);
                child = {};
                if (const DWORD error = start())
                {
                    CloseHandle(job);
                    return Fail("Could not start Radiant for the light bake", error);
                }
            }
        }
        else Say("Lighting through BetterBuild with stock code ([light] patches=0).");
        if (ResumeThread(child.hThread) == DWORD(-1))
        {
            const DWORD error = GetLastError();
            TerminateProcess(child.hProcess, 1);
            CloseHandle(child.hThread); CloseHandle(child.hProcess); CloseHandle(job);
            return Fail("Could not resume Radiant", error);
        }
        CloseHandle(child.hThread);
        WaitForSingleObject(child.hProcess, INFINITE);
        DWORD exitCode = 1;
        GetExitCodeProcess(child.hProcess, &exitCode);
        if ((exitCode & 0xF0000000) == 0xC0000000 || (exitCode & 0xF0000000) == 0xE0000000)
        {
            char line[200];
            // 0xE06D7363 is an unhandled C++ exception; in a bake that is bad_alloc from a worker
            snprintf(line, sizeof line, "Radiant died during the bake (code 0x%08lX).%s", exitCode,
                     exitCode == 0xE06D7363 ? " That is usually the machine running out of memory: close other tools and bake again." : "");
            Say(line);
        }
        CloseHandle(child.hProcess);
        CloseHandle(job);
        return (int)exitCode;
    }

    // ---- the held run ----
    bool WriteAll(HANDLE pipe, const void* data, DWORD size)
    {
        DWORD wrote = 0;
        return WriteFile(pipe, data, size, &wrote, nullptr) && wrote == size;
    }
    bool ReadAll(HANDLE pipe, void* data, DWORD size)
    {
        for (DWORD got = 0; size; size -= got, data = static_cast<char*>(data) + got)
            if (!ReadFile(pipe, data, size, &got, nullptr) || !got) return false;
        return true;
    }

    bool MemoryFor(uint64_t physicalGb, uint64_t commitGb)
    {
        MEMORYSTATUSEX m = { sizeof m };
        return GlobalMemoryStatusEx(&m) && m.ullAvailPhys >= physicalGb << 30 && m.ullAvailPageFile >= commitGb << 30;
    }

    // The held run needs the open recorder and the deferred cache touch.
    bool AheadAllowed(const std::wstring& ini, const std::vector<std::wstring>& args)
    {
        wchar_t load[16] = {};
        GetPrivateProfileStringW(L"light", L"load_fast", L"1", load, 16, ini.c_str());
        return !args.empty() && GetPrivateProfileIntW(L"light", L"ahead", 1, ini.c_str()) && GetPrivateProfileIntW(L"light", L"prefetch_files", 1, ini.c_str()) && !wcscmp(load, L"1");
    }

    // Every way out ends this process, and with it the kill-on-close job and its Radiant.
    int Hold(const std::wstring& real, const std::vector<std::wstring>& args, const std::wstring& lowRays, const std::wstring& pluginDir, DWORD launcherPid, DWORD compilePid)
    {
        if (args.empty() || !MemoryFor(10, 16)) return 0;   // a big map's compile and load need about 5 GB each
        HANDLE launcher = OpenProcess(SYNCHRONIZE, FALSE, launcherPid), compile = OpenProcess(SYNCHRONIZE, FALSE, compilePid);
        if (!launcher || !compile) return 0;
        HANDLE pipe = CreateNamedPipeW(ahead::PipeName(launcherPid, args.back()).c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE | FILE_FLAG_OVERLAPPED,
                                       PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 1 << 16, 1 << 16, 0, nullptr);
        if (pipe == INVALID_HANDLE_VALUE) return 0;
        const std::wstring gateName = L"Local\\" + ahead::Name(launcherPid, args.back()) + L"_gate";
        HANDLE gate = CreateEventW(nullptr, TRUE, FALSE, gateName.c_str());
        HANDLE read = nullptr, write = nullptr;
        if (!gate || !CreatePipe(&read, &write, nullptr, 1 << 16) || !SetHandleInformation(write, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT)) return 0;
        SetEnvironmentVariableW(ahead::kGateVariable, gateName.c_str());
        g_out = write;

        std::mutex lock;
        std::string text;            // Radiant's output not sent yet
        int exitCode = 0;
        HANDLE ended = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        std::thread([&] {
            char buf[8192];
            for (DWORD got = 0; ReadFile(read, buf, sizeof buf, &got, nullptr) && got;)
            {
                std::lock_guard<std::mutex> hold(lock);
                text.append(buf, got);
            }
        }).detach();
        std::thread([&] { exitCode = Run(real, args, true, pluginDir, true); SetEvent(ended); }).detach();

        // wait for the claim
        OVERLAPPED io = {};
        io.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        const ULONGLONG started = GetTickCount64();
        if (!ConnectNamedPipe(pipe, &io) && GetLastError() == ERROR_PIPE_CONNECTED) SetEvent(io.hEvent);
        ULONGLONG compiled = 0;
        while (WaitForSingleObject(io.hEvent, 100) != WAIT_OBJECT_0)
        {
            if (WaitForSingleObject(launcher, 0) == WAIT_OBJECT_0 || WaitForSingleObject(ended, 0) == WAIT_OBJECT_0 || !MemoryFor(1, 3)) ExitProcess(0);
            if (!compiled && WaitForSingleObject(compile, 0) == WAIT_OBJECT_0) compiled = GetTickCount64();
            if (compiled && GetTickCount64() - compiled > ahead::kClaimWindowMs) ExitProcess(0);
        }

        // from here on the pipe is used synchronously from this thread only
        auto transfer = [&](bool send, void* data, DWORD size) {
            char* at = static_cast<char*>(data);
            while (size)
            {
                OVERLAPPED o = {};
                o.hEvent = io.hEvent;
                ResetEvent(io.hEvent);
                DWORD done = 0;
                const BOOL ok = send ? WriteFile(pipe, at, size, nullptr, &o) : ReadFile(pipe, at, size, nullptr, &o);
                if ((!ok && GetLastError() != ERROR_IO_PENDING) || !GetOverlappedResult(pipe, &o, &done, TRUE) || !done) ExitProcess(0);   // the Light step was cancelled
                at += done;
                size -= done;
            }
        };
        uint32_t length = 0;
        transfer(false, &length, sizeof length);
        std::wstring request(length < 65536 ? length : 0, L'\0');
        if (length && length < 65536) transfer(false, &request[0], length * sizeof(wchar_t));
        char answer = request == ahead::Request(args, lowRays) && WaitForSingleObject(ended, 0) != WAIT_OBJECT_0 ? 'Y' : 'N';
        transfer(true, &answer, 1);
        if (answer != 'Y') { FlushFileBuffers(pipe); ExitProcess(0); }
        char line[160];
        snprintf(line, sizeof line, "Radiant started loading this map %.0f s ago, beside the compile.", double(GetTickCount64() - started) / 1000.0);
        Say(line);
        SetEvent(gate);

        for (bool last = false; !last;)
        {
            last = WaitForSingleObject(ended, 50) == WAIT_OBJECT_0;
            if (last) Sleep(50);   // the reader empties the pipe Radiant left
            std::string chunk;
            { std::lock_guard<std::mutex> hold(lock); chunk.swap(text); }
            DWORD ignored = 0;
            if (chunk.empty() && !PeekNamedPipe(pipe, nullptr, 0, nullptr, &ignored, nullptr)) ExitProcess(0);
            for (size_t at = 0; at < chunk.size();)
            {
                uint32_t n = uint32_t(chunk.size() - at < 32768 ? chunk.size() - at : 32768);
                transfer(true, &n, sizeof n);
                transfer(true, &chunk[at], n);
                at += n;
            }
        }
        uint32_t end[2] = { ahead::kFrameEnd, uint32_t(exitCode) };
        transfer(true, end, sizeof end);
        FlushFileBuffers(pipe);
        ExitProcess(0);
    }

    // After a skipped compile the held run may not listen yet: wait for its pipe while that process lives.
    HANDLE OpenHeld(const std::wstring& name)
    {
        DWORD pid = 0;
        if (HANDLE mapping = OpenFileMappingW(FILE_MAP_READ, FALSE, ahead::StateName(g_parent).c_str()))
        {
            if (void* view = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, sizeof(ahead::LauncherState)))
            {
                pid = DWORD(static_cast<const ahead::LauncherState*>(view)->aheadPid);
                UnmapViewOfFile(view);
            }
            CloseHandle(mapping);
        }
        HANDLE held = pid ? OpenProcess(SYNCHRONIZE, FALSE, pid) : nullptr;
        HANDLE pipe = INVALID_HANDLE_VALUE;
        for (int i = 0; i < 100; ++i)
        {
            pipe = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
            if (pipe != INVALID_HANDLE_VALUE || !held || WaitForSingleObject(held, 30) != WAIT_TIMEOUT) break;
        }
        if (held) CloseHandle(held);
        return pipe;
    }

    // The Light step: take over the held run. False = none, or it cannot be used: bake as usual.
    bool Claim(const std::vector<std::wstring>& args, const std::wstring& lowRays, int& exitCode)
    {
        if (!g_parent || args.empty()) return false;
        HANDLE pipe = OpenHeld(ahead::PipeName(g_parent, args.back()));
        if (pipe == INVALID_HANDLE_VALUE) return false;
        const std::wstring request = ahead::Request(args, lowRays);
        const uint32_t length = uint32_t(request.size());
        char answer = 0;
        bool ok = WriteAll(pipe, &length, sizeof length) && WriteAll(pipe, request.data(), length * sizeof(wchar_t)) && ReadAll(pipe, &answer, 1);
        if (ok && answer != 'Y') { ReadAll(pipe, &answer, 1); ok = false; }   // returns when the holder is gone
        bool finished = false;
        std::vector<char> buf(32768);
        while (ok)
        {
            uint32_t n = 0;
            if (!ReadAll(pipe, &n, sizeof n)) break;
            if (n == ahead::kFrameEnd)
            {
                uint32_t code = 0;
                finished = ReadAll(pipe, &code, sizeof code) && code != ahead::kStaleExit;
                exitCode = int(code);
                break;
            }
            if (n > buf.size() || !ReadAll(pipe, buf.data(), n)) break;
            WriteAll(g_out, buf.data(), n);
        }
        CloseHandle(pipe);
        if (ok && !finished) Say("The map loaded beside the compile cannot be used (a file changed or it stopped), loading it again.");
        return finished;
    }
}

int wmain(int argc, wchar_t** argv)
{
    std::wstring real, lowRays;
    int separator = -1;
    DWORD aheadLauncher = 0, aheadCompile = 0;
    g_out = GetStdHandle(STD_OUTPUT_HANDLE);
    for (int i = 1; i < argc; ++i)
    {
        if (!_wcsicmp(argv[i], L"--real") && i + 1 < argc) { real = argv[++i]; continue; }
        if (!_wcsicmp(argv[i], L"--low-rays") && i + 1 < argc) { lowRays = argv[++i]; continue; }   // 64 = draft tier for a +low bake
        if (!_wcsicmp(argv[i], L"--ahead") && i + 2 < argc) { aheadLauncher = wcstoul(argv[++i], nullptr, 10); aheadCompile = wcstoul(argv[++i], nullptr, 10); continue; }
        if (!wcscmp(argv[i], L"--")) { separator = i; break; }
    }
    if (real.empty() || separator < 0)
    {
        fwprintf(stderr, L"usage: BuildPlusLight [--low-rays 64] --real <Radiant_modtools.exe> -- <Radiant arguments>\n");
        return 2;
    }
    std::vector<std::wstring> args(argv + separator + 1, argv + argc);

    std::vector<wchar_t> module(32768);
    GetModuleFileNameW(nullptr, module.data(), (DWORD)module.size());
    const std::wstring pluginDir = Parent(module.data());
    const std::wstring ini = pluginDir + L"\\LauncherPlus.ini";
    const bool patches = GetPrivateProfileIntW(L"light", L"patches", 1, ini.c_str()) != 0;
    // Launcher+ puts Draft in front of Low in the quality box, so the launcher's flag is one step off: use the recorded pick
    // Other callers keep their own flag and bake Low at 256 rays unless they pass --low-rays 64 (BuildPlusLightRT reads BUILDPLUS_LOW_RAYS)
    wchar_t quality[16] = {};
    if (FromLauncher() && !aheadLauncher) GetPrivateProfileStringW(L"light", L"quality", L"", quality, 16, ini.c_str());
    SetEnvironmentVariableW(L"BUILDPLUS_LOW_RAYS", !_wcsicmp(quality, L"draft") || lowRays == L"64" ? L"64" : L"256");
    const wchar_t* flag = !_wcsicmp(quality, L"draft") || !_wcsicmp(quality, L"low") ? L"+low" : !_wcsicmp(quality, L"medium") ? L"+medium" : !_wcsicmp(quality, L"high") ? L"+high" : nullptr;
    if (flag)
        for (std::wstring& arg : args)
            if (!_wcsicmp(arg.c_str(), L"+low") || !_wcsicmp(arg.c_str(), L"+medium") || !_wcsicmp(arg.c_str(), L"+high")) { arg = flag; break; }
    const std::wstring rays = !_wcsicmp(quality, L"draft") || lowRays == L"64" ? L"64" : L"256";
    if (aheadLauncher) return patches && AheadAllowed(ini, args) ? Hold(real, args, rays, pluginDir, aheadLauncher, aheadCompile) : 0;
    int exitCode = 0;
    if (patches && Claim(args, rays, exitCode)) return exitCode;
    return Run(real, args, patches, pluginDir);
}
