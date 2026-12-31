#include <windows.h>
#include <algorithm>
#include <set>
#include <vector>
#include "newplugins.h"
#include "app.h"
#include "browse.h"
#include "config.h"
#include "log.h"
#include "update.h"


namespace
{
    constexpr DWORD kMaxText = 65535;
    std::set<std::string> g_new;           // lower case names
    unsigned g_seenVersion = 0;            // browse::Version the set was made from
    bool g_stale = true, g_browsing = false;

    std::string Lower(std::string s) { for (char& c : s) if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a'); return s; }

    // [browse] known=name|name|... Plugin names are plain ASCII. false = no key: the list was never loaded here.
    bool ReadKnown(std::set<std::string>& out)
    {
        std::vector<wchar_t> buf(kMaxText);
        const DWORD n = GetPrivateProfileStringW(L"browse", L"known", L"?", buf.data(), kMaxText, Cfg().iniPath.c_str());
        if (n == 1 && buf[0] == L'?') return false;
        std::string name;
        for (DWORD i = 0; i <= n; ++i)
        {
            if (i < n && buf[i] != L'|') { name += char(buf[i]); continue; }
            if (!name.empty()) out.insert(Lower(name));
            name.clear();
        }
        return true;
    }
    void WriteKnown(const std::set<std::string>& names)
    {
        std::wstring text;
        for (const std::string& n : names) { if (!text.empty()) text += L'|'; text.append(n.begin(), n.end()); }
        if (text.size() < kMaxText) WritePrivateProfileStringW(L"browse", L"known", text.c_str(), Cfg().iniPath.c_str());
    }

    // The set is read again each time: another program may have shown the list meanwhile.
    void Evaluate()
    {
        std::set<std::string> known, now;
        const bool first = !ReadKnown(known), all = first || !newplugins::Enabled();
        const size_t before = known.size();
        for (const browse::Entry& e : browse::Entries())
        {
            if (e.bundled || e.official) continue;
            const std::string name = Lower(e.name);
            if (known.count(name)) continue;
            // an installed plugin is no news, and neither is it once it is uninstalled
            const browse::Status status = browse::StatusOf(e);
            if (all || (status != browse::Status::NotInstalled && status != browse::Status::Incompatible)) known.insert(name);
            else if (status == browse::Status::NotInstalled && (e.apps & uint32_t(app::ApiId()))) now.insert(name);
        }
        if (first || known.size() != before) WriteKnown(known);
        g_new.swap(now);
    }
}

namespace newplugins
{
    bool Enabled() { return GetPrivateProfileIntW(L"update", L"new_plugins", update::PluginsEnabled() ? 1 : 0, Cfg().iniPath.c_str()) != 0; }
    void SetEnabled(bool on)
    {
        WritePrivateProfileStringW(L"update", L"new_plugins", on ? L"1" : L"0", Cfg().iniPath.c_str());
        LOG("newplugins: notice %s", on ? "on" : "off");
        g_stale = true;
    }

    bool Tick(bool browsing)
    {
        const std::set<std::string> before = g_new;
        const bool left = g_browsing && !browsing;
        if (left)      // seen: known from now on, in every program
        {
            std::set<std::string> known;
            ReadKnown(known);
            known.insert(g_new.begin(), g_new.end());
            WriteKnown(known);
            g_stale = true;
        }
        if (browsing && !g_browsing) g_stale = true;
        g_browsing = browsing;
        if (browse::Loaded() && !browse::Loading() && (g_stale || browse::Version() != g_seenVersion))
        {
            g_stale = false;
            g_seenVersion = browse::Version();
            Evaluate();
            if (g_new != before) LOG("newplugins: %s", Status().c_str());
        }
        return g_new != before;
    }

    int  Count() { return int(g_new.size()); }
    bool IsNew(const std::string& name) { return g_new.count(Lower(name)) != 0; }
    std::string Status()
    {
        std::string out = std::string(Enabled() ? "on" : "off") + ", " + std::to_string(g_new.size()) + " new";
        for (const std::string& n : g_new) out += " " + n;
        return out;
    }
}
