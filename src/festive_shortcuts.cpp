#include <windows.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <atomic>
#include <string>
#include <thread>
#include <vector>
#include "festive.h"
#include "config.h"
#include "log.h"

// The December icon on Start menu shortcuts and taskbar pins that open this install's programs.
// The icon each had is kept in RadiantPlugins.shortcuts.ini, which the uninstaller reads too.
namespace
{
    std::atomic<int> g_want{ -1 };
    std::atomic<int> g_dressed{ 0 };
    bool g_changed = false;                       // under the mutex
    struct Saved { std::wstring path, icon; int index; };

    std::wstring SelfPath()
    {
        HMODULE self = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&g_want), &self);
        wchar_t p[MAX_PATH] = {};
        GetModuleFileNameW(self, p, MAX_PATH);
        return p;
    }
    std::wstring RecordPath() { std::wstring p = SelfPath(); return p.substr(0, p.find_last_of(L'\\') + 1) + L"RadiantPlugins.shortcuts.ini"; }

    std::vector<Saved> ReadRecord(const std::wstring& file)
    {
        std::vector<Saved> out;
        const int n = GetPrivateProfileIntW(L"shortcuts", L"count", 0, file.c_str());
        for (int i = 1; i <= n && i <= 100; ++i)
        {
            wchar_t path[1024] = {}, icon[1024] = {};
            const std::wstring k = std::to_wstring(i);
            GetPrivateProfileStringW(L"shortcuts", (L"path" + k).c_str(), L"", path, 1024, file.c_str());
            GetPrivateProfileStringW(L"shortcuts", (L"icon" + k).c_str(), L"", icon, 1024, file.c_str());
            if (path[0]) out.push_back({ path, icon, int(GetPrivateProfileIntW(L"shortcuts", (L"index" + k).c_str(), 0, file.c_str())) });
        }
        return out;
    }
    bool WriteRecord(const std::wstring& file, const std::vector<Saved>& list)
    {
        if (list.empty()) return DeleteFileW(file.c_str()) || GetLastError() == ERROR_FILE_NOT_FOUND;
        std::wstring s = L"\xFEFF[shortcuts]\r\ncount=" + std::to_wstring(list.size()) + L"\r\n";   // UTF-16, so any path survives
        for (size_t i = 0; i < list.size(); ++i)
        {
            const std::wstring k = std::to_wstring(i + 1);
            s += L"path" + k + L"=" + list[i].path + L"\r\nicon" + k + L"=" + list[i].icon + L"\r\nindex" + k + L"=" + std::to_wstring(list[i].index) + L"\r\n";
        }
        HANDLE h = CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        DWORD done = 0;
        const DWORD bytes = DWORD(s.size() * sizeof(wchar_t));
        const bool ok = WriteFile(h, s.data(), bytes, &done, nullptr) && done == bytes;
        CloseHandle(h);
        return ok;
    }

    struct Link
    {
        IShellLinkW* link = nullptr;
        IPersistFile* file = nullptr;
        std::wstring path, target, icon;
        int index = 0;
        explicit Link(const std::wstring& p) : path(p)
        {
            if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link)))) return;
            if (FAILED(link->QueryInterface(IID_PPV_ARGS(&file)))) return;
            if (FAILED(file->Load(p.c_str(), STGM_READ))) { file->Release(); file = nullptr; return; }
            wchar_t b[1024] = {}, x[1024] = {};
            if (link->GetPath(b, 1024, nullptr, SLGP_RAWPATH) == S_OK && ExpandEnvironmentStringsW(b, x, 1024)) target = x;
            b[0] = 0;
            if (SUCCEEDED(link->GetIconLocation(b, 1024, &index))) icon = b;
        }
        ~Link() { if (file) file->Release(); if (link) link->Release(); }
        bool Ok() const { return file != nullptr; }
        // an icon out of a host DLL is one of ours, whichever copy of the host set it
        bool Ours() const
        {
            const size_t s = icon.find_last_of(L'\\');
            return _wcsicmp(icon.c_str() + (s == std::wstring::npos ? 0 : s + 1), L"RadiantPlugins.dll") == 0;
        }
        bool SetIcon(const std::wstring& i, int n)
        {
            if (FAILED(link->SetIconLocation(i.c_str(), n)) || FAILED(file->Save(path.c_str(), TRUE))) return false;
            SHChangeNotify(SHCNE_UPDATEITEM, SHCNF_PATHW | SHCNF_FLUSHNOWAIT, path.c_str(), nullptr);
            g_changed = true;
            return true;
        }
    };

    void Collect(const std::wstring& dir, int depth, std::vector<std::wstring>& out)
    {
        WIN32_FIND_DATAW f;
        HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &f);
        if (h == INVALID_HANDLE_VALUE) return;
        do
        {
            const std::wstring n = f.cFileName;
            if (n == L"." || n == L"..") continue;
            if (f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) { if (depth > 0 && !(f.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) Collect(dir + L"\\" + n, depth - 1, out); }
            else if (n.size() > 4 && _wcsicmp(n.c_str() + n.size() - 4, L".lnk") == 0) out.push_back(dir + L"\\" + n);
        } while (FindNextFileW(h, &f));
        FindClose(h);
    }

    void Dress(const std::wstring& record)
    {
        std::vector<std::wstring> links;
        const struct { const KNOWNFOLDERID& id; const wchar_t* sub; } places[] = {
            { FOLDERID_Programs, L"" }, { FOLDERID_CommonPrograms, L"" },
            { FOLDERID_RoamingAppData, L"\\Microsoft\\Internet Explorer\\Quick Launch\\User Pinned\\TaskBar" } };
        for (const auto& p : places)
        {
            PWSTR dir = nullptr;
            if (SUCCEEDED(SHGetKnownFolderPath(p.id, 0, nullptr, &dir))) Collect(std::wstring(dir) + p.sub, 4, links);
            CoTaskMemFree(dir);
        }
        wchar_t exe[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        const std::wstring bin = std::wstring(exe).substr(0, std::wstring(exe).find_last_of(L'\\') + 1), dll = SelfPath();
        const struct { const wchar_t* exe; int icon; } kinds[] = { { L"Radiant_modtools.exe", 301 }, { L"asseteditor_modtools.exe", 302 }, { L"modlauncher.exe", 303 } };

        std::vector<Saved> saved = ReadRecord(record);
        int on = 0, failed = 0;
        for (const std::wstring& path : links)
        {
            Link l(path);
            if (!l.Ok()) continue;
            for (const auto& k : kinds)
            {
                if (_wcsicmp(l.target.c_str(), (bin + k.exe).c_str()) != 0) continue;
                if (l.Ours() && _wcsicmp(l.icon.c_str(), dll.c_str()) == 0 && l.index == -k.icon) { ++on; break; }
                Saved* s = nullptr;
                for (Saved& e : saved) if (_wcsicmp(e.path.c_str(), path.c_str()) == 0) s = &e;
                if (!s) { saved.push_back({ path, L"", 0 }); s = &saved.back(); }
                if (!l.Ours()) { s->icon = l.icon; s->index = l.index; }
                // recorded before the change: a shortcut is never left without its way back
                if (!WriteRecord(record, saved) || !l.SetIcon(dll, -k.icon)) ++failed; else ++on;
                break;
            }
        }
        g_dressed = on;
        LOG("festive: %d shortcut(s) with the holiday icon, %d not writable", on, failed);
    }

    void Undress(const std::wstring& record)
    {
        std::vector<Saved> left;
        int back = 0;
        for (const Saved& s : ReadRecord(record))
        {
            if (GetFileAttributesW(s.path.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
            Link l(s.path);
            if (!l.Ok() || !l.Ours()) continue;                       // the user picked another icon meanwhile
            if (l.SetIcon(s.icon, s.index)) ++back; else left.push_back(s);
        }
        WriteRecord(record, left);
        g_dressed = int(left.size());
        LOG("festive: %d shortcut(s) have their own icon back, %zu not writable", back, left.size());
    }

    void Work()
    {
        const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        // the three programs share the shortcuts
        HANDLE m = CreateMutexW(nullptr, FALSE, L"Local\\MTPlugins.HolidayShortcuts");
        const DWORD w = m ? WaitForSingleObject(m, 20000) : WAIT_FAILED;
        if (w == WAIT_OBJECT_0 || w == WAIT_ABANDONED)
        {
            const std::wstring record = RecordPath();
            try
            {
                if (g_want == 1) Dress(record);
                else if (GetFileAttributesW(record.c_str()) != INVALID_FILE_ATTRIBUTES) Undress(record);
                else g_dressed = 0;
            }
            catch (...) { LOG("festive: shortcuts: exception"); }
            // the taskbar shows the shortcut's icon and keeps the old picture until the whole icon cache is refreshed
            if (g_changed) SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
            g_changed = false;
            ReleaseMutex(m);
        }
        if (m) CloseHandle(m);
        if (SUCCEEDED(com)) CoUninitialize();
    }
}

namespace festive
{
    void Shortcuts(bool on)
    {
        if (g_want.exchange(on) == int(on)) return;
        try { std::thread(Work).detach(); }
        catch (...) { LOG("festive: no thread for the shortcuts"); }
    }
    int DressedShortcuts() { return g_dressed; }
}
