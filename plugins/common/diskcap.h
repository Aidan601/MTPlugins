#pragma once
// Limits on the dumps, logs and caches the host and the plugins leave on disk.
#include <windows.h>
#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace diskcap
{
    struct File { std::wstring path; uint64_t size, time; };

    inline uint64_t Now() { FILETIME ft; GetSystemTimeAsFileTime(&ft); return (uint64_t(ft.dwHighDateTime) << 32) | ft.dwLowDateTime; }
    inline uint64_t Days(unsigned days) { return uint64_t(days) * 24 * 3600 * 10000000ull; }

    // The files of one folder that match, newest first
    inline std::vector<File> List(const std::wstring& dir, const wchar_t* pattern)
    {
        std::vector<File> out;
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((dir + L"\\" + pattern).c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) return out;
        do
        {
            if (fd.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) continue;
            out.push_back({ dir + L"\\" + fd.cFileName, (uint64_t(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow,
                            (uint64_t(fd.ftLastWriteTime.dwHighDateTime) << 32) | fd.ftLastWriteTime.dwLowDateTime });
        } while (FindNextFileW(h, &fd));
        FindClose(h);
        std::sort(out.begin(), out.end(), [](const File& a, const File& b) { return a.time != b.time ? a.time > b.time : a.path > b.path; });
        return out;
    }

    // Deletes all but the newest `keep` matching files, and every one older than `days` (0 = no age limit). Returns how many went.
    inline unsigned Prune(const std::wstring& dir, const wchar_t* pattern, size_t keep, unsigned days)
    {
        if (dir.empty()) return 0;
        const uint64_t now = Now();
        const std::vector<File> files = List(dir, pattern);
        unsigned removed = 0;
        for (size_t i = 0; i < files.size(); ++i)
        {
            const bool old = days && files[i].time < now && now - files[i].time > Days(days);
            if ((i >= keep || old) && DeleteFileW(files[i].path.c_str())) ++removed;
        }
        return removed;
    }

    // Cuts a log over `max` bytes down to its last `keep`, from a whole line on. Fails while another process has it open.
    inline bool TrimLog(const std::wstring& path, uint64_t max, uint32_t keep)
    {
        HANDLE in = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (in == INVALID_HANDLE_VALUE) return false;
        LARGE_INTEGER size{}, from{};
        if (!GetFileSizeEx(in, &size) || uint64_t(size.QuadPart) <= max || size.QuadPart <= LONGLONG(keep)) { CloseHandle(in); return false; }
        std::string tail(keep, '\0');
        DWORD got = 0;
        from.QuadPart = size.QuadPart - LONGLONG(keep);
        const bool read = SetFilePointerEx(in, from, nullptr, FILE_BEGIN) && ReadFile(in, &tail[0], keep, &got, nullptr) && got;
        CloseHandle(in);
        if (!read) return false;
        tail.resize(got);
        const size_t line = tail.find('\n');
        if (line != std::string::npos) tail.erase(0, line + 1);

        const std::wstring tmp = path + L".trim";
        HANDLE out = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (out == INVALID_HANDLE_VALUE) return false;
        DWORD put = 0;
        const bool wrote = WriteFile(out, tail.data(), DWORD(tail.size()), &put, nullptr) && put == tail.size();
        CloseHandle(out);
        if (wrote && MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) return true;
        DeleteFileW(tmp.c_str());
        return false;
    }

    // A cache's cap, lowered to a tenth of the room it could have (free space plus what it already holds)
    inline uint64_t CacheCap(const std::wstring& dir, uint64_t cap, uint64_t used)
    {
        ULARGE_INTEGER avail{};
        if (!GetDiskFreeSpaceExW(dir.c_str(), &avail, nullptr, nullptr)) return cap;
        const uint64_t room = (avail.QuadPart + used) / 10;
        return room < cap ? room : cap;
    }
}
