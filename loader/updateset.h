// updateset.h: a downloaded set of MTPlugins files, swapped in by the loader before the host is loaded.
// The host stages files in <bin>\plugins\.update\new and writes ready.txt last. LoaderStep swaps the whole set in or leaves everything as it was.
// Only Win32, shared by the loader (LoaderStep) and the host (src/bgupdate.cpp).
#pragma once
#include <windows.h>
#include <cwchar>
#include <string>
#include <vector>

namespace updateset
{
    // <bin>\plugins\.update:
    //   new\<path>      downloaded and checked, waiting        ready.txt     the set in new\ is whole
    //   old\<path>      what the last swap replaced            applying.txt  a swap in progress (its undo list)
    //   trash\          files out of the way, deleted later    applied.txt   the last swap, undone by a revert
    //   revert          the user asked for the build before    state.ini     [state] bad=<version>, [starts] <exe>=<failed> <pid> or ok
    // Each list: version, stamp of the host DLL it belongs to, version before, then one path per line
    // (in applying and applied with "=" for a replaced file or "+" for a new one in front).
    struct List { std::wstring version, stamp, before; std::vector<std::wstring> lines; };
    typedef void (*LogFn)(const wchar_t* fmt, ...);

    inline std::wstring Dir(const std::wstring& bin) { return bin + L"\\plugins\\.update"; }
    inline std::wstring Native(std::wstring p) { for (wchar_t& c : p) if (c == L'/') c = L'\\'; return p; }
    inline bool Exists(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }

    // size and write time of the installed host: a Setup run in between makes every list here stale
    inline std::wstring Stamp(const std::wstring& bin)
    {
        WIN32_FILE_ATTRIBUTE_DATA a{};
        if (!GetFileAttributesExW((bin + L"\\plugins\\RadiantPlugins.dll").c_str(), GetFileExInfoStandard, &a)) return L"none";
        wchar_t buf[64];
        _snwprintf_s(buf, _TRUNCATE, L"%08lx%08lx-%08lx%08lx", a.nFileSizeHigh, a.nFileSizeLow, a.ftLastWriteTime.dwHighDateTime, a.ftLastWriteTime.dwLowDateTime);
        return buf;
    }

    inline bool MakeDirs(const std::wstring& dir)
    {
        if (dir.empty() || Exists(dir)) return true;
        const size_t cut = dir.find_last_of(L'\\');
        if (cut != std::wstring::npos && cut > 2 && !MakeDirs(dir.substr(0, cut))) return false;
        return CreateDirectoryW(dir.c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS;
    }
    inline std::wstring Parent(const std::wstring& p) { return p.substr(0, p.find_last_of(L'\\')); }

    // best effort: a file still mapped by a running program stays for the next time
    inline void RemoveTree(const std::wstring& dir)
    {
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) return;
        do
        {
            const std::wstring n = fd.cFileName, p = dir + L"\\" + n;
            if (n == L"." || n == L"..") continue;
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) RemoveTree(p);
            else if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) RemoveDirectoryW(p.c_str());
            else { SetFileAttributesW(p.c_str(), FILE_ATTRIBUTE_NORMAL); DeleteFileW(p.c_str()); }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
        RemoveDirectoryW(dir.c_str());
    }

    // paths are ASCII (the host checks them), so one byte is one character
    inline bool Read(const std::wstring& file, List& out)
    {
        out = List();
        HANDLE h = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        const DWORD size = GetFileSize(h, nullptr);
        std::string body(size < (8u << 20) ? size : 0, '\0');
        DWORD got = 0;
        const bool ok = !body.empty() && ReadFile(h, &body[0], DWORD(body.size()), &got, nullptr) && got == body.size();
        CloseHandle(h);
        if (!ok || body.size() < 5 || body.compare(body.size() - 5, 5, "\nend\n") != 0) return false;      // cut short by a power loss
        body.resize(body.size() - 4);
        std::vector<std::wstring> all;
        for (size_t at = 0; at < body.size();)
        {
            const size_t end = body.find('\n', at);
            if (end == std::string::npos) break;
            std::wstring l;
            for (size_t i = at; i < end; ++i) if (body[i] != '\r') l += static_cast<wchar_t>(static_cast<unsigned char>(body[i]));
            all.push_back(l);
            at = end + 1;
        }
        if (all.size() < 3) return false;
        out.version = all[0]; out.stamp = all[1]; out.before = all[2];
        out.lines.assign(all.begin() + 3, all.end());
        return true;
    }
    inline bool Write(const std::wstring& file, const List& l)
    {
        std::string body;
        auto add = [&](const std::wstring& s) { for (wchar_t c : s) body += static_cast<char>(c); body += '\n'; };
        add(l.version); add(l.stamp); add(l.before);
        for (const std::wstring& s : l.lines) add(s);
        body += "end\n";
        const std::wstring tmp = file + L".tmp";
        HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        DWORD put = 0;
        const bool ok = WriteFile(h, body.data(), DWORD(body.size()), &put, nullptr) && put == body.size() && FlushFileBuffers(h);
        CloseHandle(h);
        return ok && MoveFileExW(tmp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    }

    inline std::wstring State(const std::wstring& bin, const wchar_t* section, const std::wstring& key)
    {
        wchar_t buf[128] = {};
        GetPrivateProfileStringW(section, key.c_str(), L"", buf, 128, (Dir(bin) + L"\\state.ini").c_str());
        return buf;
    }
    inline void SetState(const std::wstring& bin, const wchar_t* section, const wchar_t* key, const wchar_t* value)
    {
        WritePrivateProfileStringW(section, key, value, (Dir(bin) + L"\\state.ini").c_str());
    }

    // A program that runs one of the files, or the host, holds it against writing.
    inline bool InUse(const std::wstring& bin, const std::vector<std::wstring>& paths)
    {
        auto held = [&](const std::wstring& p)
        {
            HANDLE h = CreateFileW((bin + L"\\" + Native(p)).c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
            if (h != INVALID_HANDLE_VALUE) { CloseHandle(h); return false; }
            const DWORD e = GetLastError();
            return e != ERROR_FILE_NOT_FOUND && e != ERROR_PATH_NOT_FOUND;
        };
        if (held(L"plugins/RadiantPlugins.dll")) return true;
        for (const std::wstring& p : paths) if (held(p)) return true;
        return false;
    }

    // Moves a file out of the way: rename works even on a DLL that is loaded.
    inline bool Discard(const std::wstring& bin, const std::wstring& file)
    {
        if (!Exists(file)) return true;
        static unsigned n = 0;
        const std::wstring trash = Dir(bin) + L"\\trash";
        MakeDirs(trash);
        return MoveFileExW(file.c_str(), (trash + L"\\" + std::to_wstring(GetTickCount64()) + L"-" + std::to_wstring(++n)).c_str(), 0) != 0;
    }

    // Undoes a swap. Cut: it stopped half way, a line that was not reached has nothing in old\ and still has its file in new\.
    inline bool Undo(const std::wstring& bin, const List& l, bool cut)
    {
        bool ok = true;
        for (const std::wstring& line : l.lines)
        {
            if (line.size() < 2) continue;
            const std::wstring p = Native(line.substr(1)), at = bin + L"\\" + p, old = Dir(bin) + L"\\old\\" + p, fresh = Dir(bin) + L"\\new\\" + p;
            if (line[0] == L'=')
            {
                if (!Exists(old)) continue;
                if (!Discard(bin, at) || !MoveFileExW(old.c_str(), at.c_str(), 0)) ok = false;
            }
            else if (!(cut && Exists(fresh)) && !Discard(bin, at)) ok = false;
        }
        return ok;
    }

    inline bool Apply(const std::wstring& bin, const List& ready, LogFn log)
    {
        const std::wstring dir = Dir(bin);
        List j = ready;
        j.lines.clear();
        for (const std::wstring& p : ready.lines)
        {
            if (!Exists(dir + L"\\new\\" + Native(p))) { log(L"update %s: %s is missing, nothing changed", ready.version.c_str(), p.c_str()); return false; }
            j.lines.push_back((Exists(bin + L"\\" + Native(p)) ? L"=" : L"+") + p);
        }
        DeleteFileW((dir + L"\\applied.txt").c_str());
        RemoveTree(dir + L"\\old");
        if (Exists(dir + L"\\old") || !Write(dir + L"\\applying.txt", j)) { log(L"update %s: cannot prepare the swap (%lu)", ready.version.c_str(), GetLastError()); return false; }
        for (const std::wstring& line : j.lines)
        {
            const std::wstring p = Native(line.substr(1)), at = bin + L"\\" + p, old = dir + L"\\old\\" + p;
            bool ok = MakeDirs(Parent(at));
            if (ok && line[0] == L'=') ok = MakeDirs(Parent(old)) && MoveFileExW(at.c_str(), old.c_str(), 0);
            if (ok) ok = MoveFileExW((dir + L"\\new\\" + p).c_str(), at.c_str(), 0) != 0;
            if (ok) continue;
            log(L"update %s: %s could not be replaced (%lu), putting everything back", ready.version.c_str(), p.c_str(), GetLastError());
            if (Undo(bin, j, true)) DeleteFileW((dir + L"\\applying.txt").c_str());
            return false;
        }
        j.stamp = Stamp(bin);
        if (!Write(dir + L"\\applied.txt", j)) log(L"update %s: no record for going back (%lu)", ready.version.c_str(), GetLastError());
        DeleteFileW((dir + L"\\applying.txt").c_str());
        return true;
    }

    inline bool Alive(DWORD pid, const std::wstring& exe)
    {
        HANDLE h = pid && pid != GetCurrentProcessId() ? OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid) : nullptr;
        if (!h) return false;
        wchar_t buf[MAX_PATH * 2] = {}; DWORD n = MAX_PATH * 2;
        const bool named = QueryFullProcessImageNameW(h, 0, buf, &n) != 0;
        const std::wstring path = named ? buf : L"";
        const bool alive = WaitForSingleObject(h, 0) == WAIT_TIMEOUT && _wcsicmp(path.substr(path.find_last_of(L'\\') + 1).c_str(), exe.c_str()) == 0;
        CloseHandle(h);
        return alive;
    }

    const int kFailedStarts = 2;        // as many as the host's start guard, which would ask at the same start

    // Before the host is loaded. Returns the build that was taken back because it did not start properly, or empty.
    inline std::wstring LoaderStep(const std::wstring& bin, const std::wstring& exe, LogFn log)
    {
        const std::wstring dir = Dir(bin);
        if (!Exists(dir)) return L"";
        List l;
        if (Read(dir + L"\\applying.txt", l))       // the last swap was cut off
        {
            const bool ok = Undo(bin, l, true);
            log(L"update %s: the swap was cut off, %s", l.version.c_str(), ok ? L"everything is back" : L"some files could not be put back");
            if (ok) DeleteFileW((dir + L"\\applying.txt").c_str());
        }
        else DeleteFileW((dir + L"\\applying.txt").c_str());

        std::wstring reverted;
        if (Read(dir + L"\\applied.txt", l))
        {
            if (l.stamp != Stamp(bin))              // Setup installed over it
            {
                DeleteFileW((dir + L"\\applied.txt").c_str());
                DeleteFileW((dir + L"\\revert").c_str());
                RemoveTree(dir + L"\\old");
                SetState(bin, L"starts", nullptr, nullptr);
            }
            else
            {
                const std::wstring s = State(bin, L"starts", exe);
                int failed = 0; unsigned long pid = 0;
                const bool settled = s == L"ok";
                if (!settled) swscanf_s(s.c_str(), L"%d %lu", &failed, &pid);
                const bool running = !settled && Alive(pid, exe);
                if (!settled && pid && !running) ++failed;
                std::vector<std::wstring> paths;
                for (const std::wstring& x : l.lines) if (x.size() > 1) paths.push_back(x.substr(1));
                const bool broken = failed >= kFailedStarts, asked = Exists(dir + L"\\revert") && !InUse(bin, paths);
                if (broken || asked)
                {
                    const bool ok = Undo(bin, l, false);
                    log(L"update %s: %s, %s %s", l.version.c_str(), broken ? L"it did not start properly" : L"taken back as asked", l.before.c_str(), ok ? L"is back" : L"is only partly back");
                    SetState(bin, L"state", L"bad", l.version.c_str());
                    SetState(bin, L"starts", nullptr, nullptr);
                    DeleteFileW((dir + L"\\applied.txt").c_str());
                    DeleteFileW((dir + L"\\revert").c_str());
                    if (broken) reverted = l.version;
                }
                else if (!settled && !running) SetState(bin, L"starts", exe.c_str(), (std::to_wstring(failed) + L" " + std::to_wstring(GetCurrentProcessId())).c_str());
            }
        }
        else DeleteFileW((dir + L"\\revert").c_str());

        if (Read(dir + L"\\ready.txt", l))
        {
            if (l.stamp != Stamp(bin) || l.version == State(bin, L"state", L"bad"))
            {
                log(L"update %s: no longer fits this install, dropped", l.version.c_str());
                DeleteFileW((dir + L"\\ready.txt").c_str());
                RemoveTree(dir + L"\\new");
            }
            else if (InUse(bin, l.lines)) log(L"update %s: waits, another program is using MTPlugins", l.version.c_str());
            else
            {
                const bool ok = Apply(bin, l, log);
                DeleteFileW((dir + L"\\ready.txt").c_str());
                RemoveTree(dir + L"\\new");
                if (ok)
                {
                    log(L"update %s: %zu file(s) in place, was %s", l.version.c_str(), l.lines.size(), l.before.c_str());
                    SetState(bin, L"starts", nullptr, nullptr);
                    SetState(bin, L"starts", exe.c_str(), (L"0 " + std::to_wstring(GetCurrentProcessId())).c_str());
                }
            }
        }
        RemoveTree(dir + L"\\trash");
        return reverted;
    }
}
