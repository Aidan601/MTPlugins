// bgupdate.cpp: downloads the changed files of an experimental build for the loader to swap in (see bgupdate.h, loader/updateset.h).
#include <windows.h>
#include <atomic>
#include <map>
#include <mutex>
#include <vector>
#include "bgupdate.h"
#include "../loader/updateset.h"
#include "../plugins/common/json.h"
#include "app.h"
#include "browse.h"
#include "config.h"
#include "log.h"
#include "version.h"

namespace
{
    const size_t kMaxList = 8u << 20, kMaxFile = 64u << 20;
    const uint64_t kMaxTotal = 512ull << 20;

    std::wstring g_bin;                  // <game>\bin, empty when this install cannot be updated this way
    std::string g_reverted;
    bool g_settled = false;
    std::mutex g_staging;

    std::wstring Wide(const std::string& s) { return std::wstring(s.begin(), s.end()); }       // versions and checked paths are ASCII
    std::string Thin(const std::wstring& s) { std::string o; for (wchar_t c : s) o += static_cast<char>(c); return o; }
    std::wstring File(const wchar_t* name) { return updateset::Dir(g_bin) + L"\\" + name; }
    std::wstring Exe()
    {
        wchar_t p[MAX_PATH * 2] = {};
        GetModuleFileNameW(nullptr, p, MAX_PATH * 2);
        std::wstring s = p;
        return s.substr(s.find_last_of(L'\\') + 1);
    }

    // held while the state changes, the loader of another program holds it for its swap
    struct Lock
    {
        HANDLE m = CreateMutexW(nullptr, FALSE, L"Local\\MTPlugins.UpdateSet");
        bool ok = false;
        Lock() { const DWORD w = m ? WaitForSingleObject(m, 5000) : WAIT_FAILED; ok = w == WAIT_OBJECT_0 || w == WAIT_ABANDONED; }
        ~Lock() { if (ok) ReleaseMutex(m); if (m) CloseHandle(m); }
    };

    // under plugins/ or themes/, no settings file, nothing of the updater's own
    bool ValidPath(const std::string& p)
    {
        if (p.size() > 200 || (p.compare(0, 8, "plugins/") != 0 && p.compare(0, 7, "themes/") != 0)) return false;
        if (p.size() > 4 && _stricmp(p.c_str() + p.size() - 4, ".ini") == 0 && _stricmp(p.c_str(), "plugins/uninstall/bundled.ini") != 0) return false;
        for (size_t at = 0;;)
        {
            const size_t end = p.find('/', at);
            const std::string seg = p.substr(at, end == std::string::npos ? std::string::npos : end - at);
            if (seg.empty() || seg[0] == '.' || seg.back() == '.' || seg.back() == ' ') return false;
            for (char c : seg) if (!isalnum(static_cast<unsigned char>(c)) && !strchr("_-. ()+", c)) return false;
            if (end == std::string::npos) return true;
            at = end + 1;
        }
    }

    bool ReadWhole(const std::wstring& path, std::string& out)
    {
        HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        LARGE_INTEGER size{};
        GetFileSizeEx(h, &size);
        out.resize(size.QuadPart > LONGLONG(kMaxFile) ? 0 : size_t(size.QuadPart));
        DWORD got = 0;
        const bool ok = size.QuadPart == LONGLONG(out.size()) && (out.empty() || (ReadFile(h, &out[0], DWORD(out.size()), &got, nullptr) && got == out.size()));
        CloseHandle(h);
        return ok;
    }
    bool Same(const std::wstring& path, uint64_t size, const std::string& sha)
    {
        WIN32_FILE_ATTRIBUTE_DATA a{};
        if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a) || ((uint64_t(a.nFileSizeHigh) << 32) | a.nFileSizeLow) != size) return false;
        std::string body;
        return ReadWhole(path, body) && browse::Sha256(body) == sha;
    }
    bool WriteWhole(const std::wstring& path, const std::string& body)
    {
        if (!updateset::MakeDirs(updateset::Parent(path))) return false;
        HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        DWORD put = 0;
        const bool ok = WriteFile(h, body.data(), DWORD(body.size()), &put, nullptr) && put == body.size() && FlushFileBuffers(h);
        CloseHandle(h);
        return ok;
    }

    bool HasPlugin(const std::string& name) { return updateset::Exists(g_bin + L"\\plugins\\" + Wide(name) + L"\\" + Wide(name) + L".dll"); }
    // "any": one of these plugins is installed, "not": none of these is. The same rule as the row's Components in Setup.
    bool Wanted(const Json& f)
    {
        if (const Json* n = f.get("not")) for (const Json& x : n->a) if (HasPlugin(x.s)) return false;
        const Json* any = f.get("any");
        if (!any || any->a.empty()) return true;
        for (const Json& x : any->a) if (HasPlugin(x.s)) return true;
        return false;
    }
}

namespace bgupdate
{
    void Begin()
    {
        wchar_t v[64] = {};
        const bool loader = GetEnvironmentVariableW(L"MTPLUGINS_LOADER", v, 64) && _wtoi(v) >= 2;
        if (GetEnvironmentVariableW(L"MTPLUGINS_REVERTED", v, 64) && v[0]) g_reverted = Thin(v);
        SetEnvironmentVariableW(L"MTPLUGINS_REVERTED", nullptr);         // not for the programs started from here
        std::wstring dir = Cfg().dllDir;
        while (!dir.empty() && (dir.back() == L'\\' || dir.back() == L'/')) dir.pop_back();
        const size_t cut = dir.find_last_of(L"\\/");
        if (loader && cut != std::wstring::npos && _wcsicmp(dir.c_str() + cut + 1, L"plugins") == 0) g_bin = dir.substr(0, cut);
        if (!g_reverted.empty()) LOG("bgupdate: %s did not start properly, the build before it is back (" MTPLUGINS_VERSION ")", g_reverted.c_str());
    }

    void Settled()
    {
        if (g_settled) return;
        g_settled = true;
        if (g_bin.empty() || !updateset::Exists(File(L"applied.txt"))) return;
        Lock l;
        updateset::SetState(g_bin, L"starts", Exe().c_str(), L"ok");
    }

    void Leaving()
    {
        if (g_settled || g_bin.empty() || !updateset::Exists(File(L"applied.txt"))) return;
        updateset::SetState(g_bin, L"starts", Exe().c_str(), L"0 0");
    }

    bool Possible()
    {
        if (g_bin.empty()) return false;
        const std::wstring dir = updateset::Dir(g_bin), probe = dir + L"\\probe" + std::to_wstring(GetCurrentProcessId());
        if (!updateset::MakeDirs(dir)) return false;
        SetFileAttributesW(dir.c_str(), FILE_ATTRIBUTE_HIDDEN);
        HANDLE h = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        CloseHandle(h);
        return true;
    }

    Result Stage(const std::string& version, const std::string& listUrl, const std::string& listSha, bool local, std::string& err)
    {
        std::lock_guard<std::mutex> one(g_staging);
        if (Pending() == version) return Result::Ready;
        if (GoingBack()) { err = "the build before is coming back first"; return Result::Failed; }
        HANDLE busy = CreateMutexW(nullptr, FALSE, L"Local\\MTPlugins.UpdateDownload");      // one program downloads for all
        struct Free { HANDLE h; bool mine; ~Free() { if (mine) ReleaseMutex(h); if (h) CloseHandle(h); } } busyFree{ busy, false };
        const DWORD w = busy ? WaitForSingleObject(busy, 0) : WAIT_FAILED;
        if (w != WAIT_OBJECT_0 && w != WAIT_ABANDONED) { err = "another program is downloading it"; return Result::Failed; }
        busyFree.mine = true;

        const std::wstring stamp = updateset::Stamp(g_bin);
        std::string body;
        Json root;
        if (!browse::Fetch(listUrl, local, kMaxList, body, err)) return Result::Failed;
        if (browse::Sha256(body) != listSha) { err = "the file list does not match its SHA-256"; return Result::Failed; }
        if (!Json::parse(body, root, err)) return Result::Failed;
        const Json* files = root.get("files");
        if (!files || root.str("version") != version) { err = "the file list belongs to another build"; return Result::Failed; }

        const std::wstring dir = updateset::Dir(g_bin);
        { Lock l; DeleteFileW(File(L"ready.txt").c_str()); }      // new\ changes from here on, an older set waiting in it is no longer whole
        updateset::List ready;
        ready.version = Wide(version); ready.stamp = stamp; ready.before = Wide(MTPLUGINS_VERSION);
        std::map<std::string, std::wstring> have;        // SHA-256 -> a staged copy (themes come three times)
        uint64_t total = 0, fetched = 0;
        for (const Json& f : files->a)
        {
            const std::string path = f.str("path"), url = f.str("url"), sha = f.str("sha256");
            const uint64_t size = uint64_t(f.num("size", 0));
            if (!ValidPath(path) || sha.size() != 64 || size > kMaxFile || (!local && _strnicmp(url.c_str(), "https://", 8) != 0)) { err = "bad entry in the file list: " + path; return Result::Failed; }
            if (!Wanted(f) || Same(g_bin + L"\\" + updateset::Native(Wide(path)), size, sha)) continue;
            if ((total += size) > kMaxTotal) { err = "the build is larger than allowed"; return Result::Failed; }
            const std::wstring to = dir + L"\\new\\" + updateset::Native(Wide(path));
            auto copy = have.find(sha);
            if (Same(to, size, sha)) {}                  // from a download that was cut off
            else if (copy != have.end())
            {
                if (!updateset::MakeDirs(updateset::Parent(to)) || !CopyFileW(copy->second.c_str(), to.c_str(), FALSE)) { err = "cannot write " + path; return Result::Failed; }
            }
            else
            {
                if (!browse::Fetch(url, local, kMaxFile, body, err)) { err = path + ": " + err; return Result::Failed; }
                if (body.size() != size || browse::Sha256(body) != sha) { err = path + " does not match its SHA-256"; return Result::Failed; }
                if (!WriteWhole(to, body)) { err = "cannot write " + path; return Result::Failed; }
                fetched += size;
            }
            have[sha] = to;
            ready.lines.push_back(Wide(path));
        }
        if (ready.lines.empty()) { err = "no file differs"; return Result::Failed; }
        Lock l;
        if (!l.ok || updateset::Stamp(g_bin) != stamp) { err = "MTPlugins changed during the download"; return Result::Failed; }
        if (GoingBack()) { err = "the build before is coming back first"; return Result::Failed; }
        if (!updateset::Write(File(L"ready.txt"), ready)) { err = "cannot write the list of files"; return Result::Failed; }
        LOG("bgupdate: %s is ready, %zu file(s), %.1f MB downloaded", version.c_str(), ready.lines.size(), fetched / 1e6);
        return Result::Ready;
    }

    void DropPending()
    {
        if (Pending().empty()) return;
        Lock l;
        DeleteFileW(File(L"ready.txt").c_str());
        updateset::RemoveTree(updateset::Dir(g_bin) + L"\\new");
        LOG("bgupdate: the downloaded build was dropped");
    }

    std::string Pending()
    {
        updateset::List l;
        return !g_bin.empty() && updateset::Read(File(L"ready.txt"), l) && l.stamp == updateset::Stamp(g_bin) ? Thin(l.version) : "";
    }
    std::string Bad() { return g_bin.empty() ? "" : Thin(updateset::State(g_bin, L"state", L"bad")); }
    std::string Reverted() { return g_reverted; }

    std::string Previous()
    {
        updateset::List l;
        return !g_bin.empty() && updateset::Read(File(L"applied.txt"), l) && l.stamp == updateset::Stamp(g_bin) ? Thin(l.before) : "";
    }

    void GoBack()
    {
        if (Previous().empty()) return;
        DropPending();
        Lock l;
        updateset::SetState(g_bin, L"state", L"bad", Wide(MTPLUGINS_VERSION).c_str());        // not downloaded again
        HANDLE h = CreateFileW(File(L"revert").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        LOG("bgupdate: going back to %s at the next start", Previous().c_str());
    }
    bool GoingBack() { return !g_bin.empty() && updateset::Exists(File(L"revert")) && !Previous().empty(); }
}
