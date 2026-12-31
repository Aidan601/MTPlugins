#include <windows.h>
#include <shellapi.h>
#include <algorithm>
#include <cstring>
#include <initializer_list>
#include <string>
#include <vector>
#include "pluginmgr.h"
#include "pluginrows.h"
#include "screenshots.h"
#include "newplugins.h"
#include "plugins.h"
#include "dock.h"
#include "qt.h"
#include "mainthread.h"
#include "ui.h"
#include "radiant_addrs.h"
#include "config.h"
#include "bench.h"
#include "log.h"
#include "app.h"
#include "browse.h"
#include "update.h"
#include "bgupdate.h"
#include "support.h"
#include "settings.h"
#include "theme.h"

#pragma comment(lib, "shell32.lib")

// MAP: Escape/Linkify (html), Info + Look (all that is known about a plugin), ListRows (the rows of a tab), Rebuild,
//      UpdateDetail (right side), On* (buttons), Build (widgets), BuildPluginsMenu, Tick (polls every control)

namespace
{
    enum Tab { kInstalled, kBrowse };

    bool  g_tried = false;
    void* g_dialog = nullptr;        // QDialog (the Plugins window), hidden between uses
    void* g_root = nullptr;
    void* g_tabs = nullptr;          // QTabBar: Installed, Browse
    void* g_search = nullptr;        // QLineEdit above the list
    void* g_program = nullptr;       // QComboBox: this program or all of them
    void* g_btnUpdateAll = nullptr;  // above the installed list while there are updates
    void* g_updateStrip = nullptr;   // the check boxes under the installed list
    void* g_chkUpdates = nullptr;    // "Ask about MTPlugins updates" ([update] check)
    void* g_experimentalNote = nullptr;   // a downloaded build and what it waits for
    void* g_btnUndoBuild = nullptr;       // "Go back to <build>"
    void* g_chkExperimental = nullptr;    // "Get experimental builds" ([update] experimental)
    void* g_chkNew = nullptr;              // "Tell me about new plugins" ([update] new_plugins)
    void* g_menuEntry = nullptr;           // "Plugins" in the menu bar
    void* g_chkPluginUpdates = nullptr;   // "Ask about plugin updates" ([update] plugins)
    void* g_icon = nullptr; void* g_title = nullptr; void* g_lead = nullptr; void* g_about = nullptr; void* g_pages = nullptr;   // right side: heading, description, facts, About and Settings pages
    void* g_noSettings = nullptr;    // on the Settings page of a plugin without any
    void* g_btnMain = nullptr; void* g_btnReload = nullptr; void* g_btnOwnWindow = nullptr; void* g_btnUninstall = nullptr;
    void* g_status = nullptr; void* g_btnRefresh = nullptr; void* g_btnFolder = nullptr; void* g_btnClose = nullptr;
    void* g_filter = nullptr;

    int   g_tab = kInstalled;
    int   g_programShown = 0;
    std::string g_searchShown;
    int   g_rowCount = 0;
    std::string g_shownName;         // the plugin on the right side
    int   g_shownPage = 0;
    bool  g_detailDirty = true;
    unsigned g_shownVersion = 0, g_browseShown = 0;
    int   g_linkColor = -1;
    bool  g_updatesShown = true, g_pluginUpdatesShown = true, g_experimentalShown = false, g_newShown = true;
    std::string g_message, g_note, g_footer;   // browse.cpp's last texts, and the newer of them
    bool  g_updatingAll = false;
    uint64_t g_lastPoll = 0, g_lastSettings = 0;

    std::string Escape(const std::string& s)
    {
        std::string o;
        for (char c : s) { if (c == '<') o += "&lt;"; else if (c == '>') o += "&gt;"; else if (c == '&') o += "&amp;"; else if (c == '\n') o += "<br>"; else o += c; }
        return o;
    }
    std::string Color(int rgb) { char c[16]; snprintf(c, sizeof c, "#%06x", unsigned(rgb) & 0xFFFFFF); return c; }
    std::string Span(int rgb, const std::string& html) { return "<span style=\"color:" + Color(rgb) + "\">" + html + "</span>"; }
    std::string Anchor(const std::string& url, const std::string& text)
    {
        return "<a href=\"" + url + "\">" + (g_linkColor < 0 ? text : Span(g_linkColor, text)) + "</a>";
    }

    // http(s) URLs in already escaped text become links
    std::string Linkify(const std::string& html)
    {
        std::string o;
        size_t i = 0;
        while (i < html.size())
        {
            size_t a = (std::min)(html.find("https://", i), html.find("http://", i));
            if (a == std::string::npos) { o += html.substr(i); break; }
            size_t b = html.find_first_of(" \t\r\n<\"'", a);
            if (b == std::string::npos) b = html.size();
            while (b > a && strchr(".,;:!?)", html[b - 1])) --b;
            const std::string url = html.substr(a, b - a);
            o += html.substr(i, a - i) + Anchor(url, url);
            i = b;
        }
        return o;
    }
    std::string Link(const std::string& url) { return Linkify(Escape(url)); }

    bool NameLess(const std::string& a, const std::string& b) { return _stricmp(a.c_str(), b.c_str()) < 0; }

    std::string Narrow(const std::wstring& w)
    {
        int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
        std::string s(n ? n - 1 : 0, '\0');
        if (n) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, &s[0], n, nullptr, nullptr);
        return s;
    }

    std::string Lower(std::string s)
    {
        for (char& c : s) if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
        return s;
    }

    // every word of the search text appears somewhere in the fields, case ignored
    bool Matches(std::initializer_list<std::string> fields)
    {
        std::string hay;
        for (const std::string& f : fields) hay += Lower(f) + '\n';
        std::string q = Lower(g_searchShown);
        size_t i = 0;
        while (i < q.size())
        {
            size_t a = q.find_first_not_of(" \t", i);
            if (a == std::string::npos) break;
            size_t b = q.find_first_of(" \t", a);
            if (b == std::string::npos) b = q.size();
            if (hay.find(q.substr(a, b - a)) == std::string::npos) return false;
            i = b;
        }
        return true;
    }

    ModToolsThemeColors Colors()
    {
        ModToolsThemeColors c{};
        c.size = sizeof c;
        if (!theme::Colors(c)) { c.dark = 1; c.textDim = 0xa0a0a0; }
        return c;
    }

    // ---- what is known about one plugin ----
    struct Info
    {
        std::string name, title, author, version, description, url;
        uint32_t apps = 0;
        ModToolsPlugin* p = nullptr;                 // installed
        bool listed = false;                         // `entry` can be installed or updated here
        browse::Entry entry;
        browse::Status status = browse::Status::Installed;
        bool ours = false;
        bool Update() const { return listed && p && status == browse::Status::UpdateAvailable; }
        bool Broken() const { return p && (p->state == ModToolsPlugin::Failed || p->state == ModToolsPlugin::Incompatible); }
    };

    bool Ours(const std::string& url)
    {
        static const char kHome[] = "https://github.com/Aidan601/MTPlugins";
        const size_t n = sizeof kHome - 1;
        return _strnicmp(url.c_str(), kHome, n) == 0 && (url.size() == n || url[n] == '/');
    }

    // Setup's own plugins, for a copy that never ran here and has no catalogue beside it
    const char* ShippedTitle(const std::string& name)
    {
        static const char* const names[][2] = { { "RadiantPlus", "Radiant+" }, { "APEPlus", "APE+" }, { "LauncherPlus", "Launcher+" }, { "TeamCreate", "Team Create" }, { "PlayTest", "Play Test" }, { "WalkMode", "Walk Mode" } };
        for (auto& n : names) if (_stricmp(n[0], name.c_str()) == 0) return n[1];
        return nullptr;
    }

    Info Look(const std::string& name, const std::vector<browse::Entry>& entries)
    {
        Info i;
        i.name = name;
        i.p = plugins::Find(name);
        for (const browse::Entry& e : entries)
            if (!i.listed && _stricmp(e.name.c_str(), name.c_str()) == 0) { i.entry = e; i.listed = true; i.status = browse::StatusOf(e); }
        browse::Entry known = i.entry;
        if (!i.listed) browse::Known(name, known);        // a plugin that never ran here has no texts of its own
        auto pick = [](const std::string& a, const std::string& b) { return a.empty() ? b : a; };
        const ModToolsPlugin none{};
        const ModToolsPlugin& p = i.p ? *i.p : none;
        i.title = pick(p.displayName, pick(known.displayName, ShippedTitle(name) ? ShippedTitle(name) : name));
        i.author = pick(p.author, known.author);
        i.version = i.p ? pick(p.version, plugins::InstalledVersion(name)) : known.version;
        i.description = pick(p.description, known.description);
        i.url = pick(p.url, known.url);
        i.apps = i.p && p.apps ? p.apps : known.apps;
        i.ours = known.bundled || known.official || (i.p && (Ours(i.url) || ShippedTitle(name)));
        return i;
    }

    std::string OneLine(std::string s)
    {
        for (char& c : s) if (c == '\n' || c == '\r' || c == '\t') c = ' ';
        return s;
    }

    pluginrows::Row MakeRow(const Info& i, const std::string& group)
    {
        pluginrows::Row r;
        r.name = i.name; r.group = group; r.title = i.title; r.icon = browse::Icon(i.name);
        r.meta = i.version;
        if (!i.ours && !i.author.empty()) r.meta += (r.meta.empty() ? "by " : "  by ") + i.author;
        if (i.apps && !(i.apps & uint32_t(app::ApiId()))) r.meta += "  (" + plugins::AppNames(i.apps) + ")";
        r.line = OneLine(i.description);
        if (i.Broken()) { r.line = std::string(plugins::StateName(i.p->state)) + (i.p->error.empty() ? "" : ": " + OneLine(i.p->error)); r.tone = pluginrows::Tone::Bad; }
        else if (i.Update())
        {
            r.line = "Version " + i.entry.version + " is available" + (i.entry.changes.empty() ? "" : ": " + OneLine(i.entry.changes));
            r.tone = pluginrows::Tone::Warn;
        }
        else if (i.listed && !i.p && i.status == browse::Status::Incompatible) { r.line = browse::StatusName(i.status); r.tone = pluginrows::Tone::Bad; }
        if (i.Update()) r.action = "Update";
        else if (i.listed && !i.p && i.status == browse::Status::NotInstalled) r.action = "Install";
        if (g_tab == kInstalled && i.p) { r.checkable = true; r.checked = i.p->enabled; r.faded = !i.p->enabled; }
        return r;
    }

    const char* kProgramNames[] = { nullptr, "Radiant", "APE", "Launcher", "All programs" };     // [0] is this program

    bool ForProgram(const Info& i)
    {
        static const uint32_t masks[] = { 0, MODTOOLS_APP_RADIANT, MODTOOLS_APP_APE, MODTOOLS_APP_LAUNCHER };
        if (g_programShown == 4) return true;
        if (!i.apps) return true;                    // failed or never probed: keep it in sight
        return (i.apps & (g_programShown == 0 ? uint32_t(app::ApiId()) : masks[g_programShown])) != 0;
    }

    std::vector<pluginrows::Row> ListRows(size_t& updates)
    {
        const std::vector<browse::Entry> entries = browse::Entries();
        std::vector<Info> infos;
        updates = 0;
        for (const browse::Entry& e : entries)
        {
            Info i = Look(e.name, entries);
            updates += i.Update();
            if (g_tab == kBrowse && !e.official) infos.push_back(std::move(i));
        }
        if (g_tab == kInstalled) for (ModToolsPlugin* p : plugins::All()) infos.push_back(Look(p->name, entries));

        static const char* groups[2][4] = { { "Updates available", "MTPlugins", "Other authors", "" }, { "New", "MTPlugins", "Plugin list", "Already installed" } };
        auto rank = [](const Info& i) { return g_tab == kInstalled ? (i.Update() ? 0 : i.ours ? 1 : 2) : i.p ? 3 : newplugins::IsNew(i.name) ? 0 : i.ours ? 1 : 2; };
        std::stable_sort(infos.begin(), infos.end(), [&](const Info& a, const Info& b) { return rank(a) != rank(b) ? rank(a) < rank(b) : NameLess(a.title, b.title); });
        std::vector<pluginrows::Row> rows;
        for (const Info& i : infos)
        {
            if (!ForProgram(i) && !(g_tab == kInstalled && i.Update())) continue;      // an update shows whichever program it is for
            if (!Matches({ i.name, i.title, i.author, i.description, plugins::AppNames(i.apps), i.p ? plugins::StateName(i.p->state) : browse::StatusName(i.status) })) continue;
            rows.push_back(MakeRow(i, groups[g_tab][rank(i)]));
        }
        return rows;
    }

    void SetFooter()
    {
        const std::string message = browse::Message(), note = browse::UninstallNote();
        if (message != g_message) g_footer = g_message = message;
        if (browse::Loaded() && !browse::Loading() && message.find("in the list") != std::string::npos && g_footer == message) g_footer.clear();
        if (note != g_note) g_footer = g_note = note;
        int on = 0, all = 0;
        for (ModToolsPlugin* p : plugins::All()) { ++all; on += p->enabled; }
        std::string text = std::to_string(all) + " installed, " + std::to_string(on) + " enabled";
        if (!g_footer.empty()) text += ".  " + g_footer;
        qt::SetLabelText(g_status, Escape(text).c_str());
    }

    void Rebuild()
    {
        g_shownVersion = plugins::Version(); g_browseShown = browse::Version();
        size_t updates = 0;
        const std::vector<pluginrows::Row> rows = ListRows(updates);
        g_rowCount = int(rows.size());
        pluginrows::Set(rows);
        const bool busy = browse::Installing() || browse::QueueBusy();
        pluginrows::EnableActions(!busy);
        qt::TabBarSetText(g_tabs, kInstalled, updates ? ("Installed (" + std::to_string(updates) + ")").c_str() : "Installed");
        qt::SetVisible(g_btnUpdateAll, g_tab == kInstalled && updates);
        qt::SetEnabled(g_btnUpdateAll, !busy);
        qt::SetEnabled(g_btnRefresh, !browse::Loading());
        SetFooter();
        g_detailDirty = true;
    }

    // ---- right side ----
    std::string Fact(const char* key, const std::string& html, int dim)
    {
        return "<tr><td style=\"padding-right:12px; padding-bottom:3px\">" + Span(dim, key) + "</td><td style=\"padding-bottom:3px\">" + html + "</td></tr>";
    }

    void ShowEmpty()
    {
        std::string t;
        if (g_searchShown.find_first_not_of(" \t") != std::string::npos) t = "No plugin matches \"" + Escape(g_searchShown) + "\"." + (g_programShown == 4 ? "" : " Choose All programs beside the search box to look further.");
        else if (g_tab == kBrowse && browse::Loading()) t = "Loading the plugin list...";
        else t = g_tab == kBrowse ? "Nothing to list for this program." : "No plugins here yet. The Browse tab lists what you can install.";
        qt::SetLabelText(g_title, "");
        pluginrows::ShowIcon(g_icon, nullptr, 0);
        qt::SetVisible(g_lead, false);
        screenshots::Show("", "");
        qt::SetLabelText(g_about, t.c_str());
        for (void* b : { g_btnMain, g_btnReload, g_btnOwnWindow, g_btnUninstall }) qt::SetVisible(b, false);
        g_shownPage = qt::TabCurrent(g_pages);
        settings::Select(nullptr);
        qt::SetLabelText(g_noSettings, "");
        qt::SetToolTip(g_btnFolder, Narrow(plugins::Root()).c_str());
    }

    void UpdateDetail()
    {
        g_detailDirty = false;
        const std::string name = pluginrows::Current();
        g_shownName = name;
        if (name.empty()) { ShowEmpty(); return; }
        const Info i = Look(name, browse::Entries());
        const ModToolsThemeColors c = Colors();
        const int dim = int(c.textDim), good = c.dark ? 0x7fd67f : 0x26692b, warn = c.dark ? 0xe0c060 : 0x7a5600, bad = c.dark ? 0xff8a8a : 0xb3261e;

        pluginrows::ShowIcon(g_icon, browse::Icon(name), 48);
        qt::SetLabelText(g_title, ("<span style=\"font-size:x-large; font-weight:bold\">" + Escape(i.title) + "</span>" +
                                   (i.author.empty() ? "" : "<br>" + Span(dim, "by " + Escape(i.author)))).c_str());

        std::string state;
        if (i.Broken()) state = Span(bad, std::string(plugins::StateName(i.p->state)) + (i.p->error.empty() ? "" : ": " + Escape(i.p->error)));
        else if (i.p && i.p->state == ModToolsPlugin::Loaded) state = Span(good, "Enabled and running");
        else if (i.p && !i.p->enabled) state = "Disabled";
        else if (i.p) state = i.p->state == ModToolsPlugin::OtherApp ? "Enabled, runs in " + Escape(plugins::AppNames(i.apps)) : plugins::StateName(i.p->state);
        else state = i.status == browse::Status::Incompatible ? Span(bad, browse::StatusName(i.status)) : "Not installed";

        std::string t;
        if (!i.description.empty()) t += "<p>" + Link(i.description) + "</p>";
        if (i.Update() || (i.listed && !i.p && !i.entry.changes.empty()))
            t += "<p><b>New in " + Escape(i.entry.version) + "</b><br>" + (i.entry.changes.empty() ? "The list has no notes for this version." : Link(i.entry.changes)) + "</p>";
        qt::SetLabelText(g_lead, t.c_str());
        qt::SetVisible(g_lead, !t.empty());
        screenshots::Show(name, i.title);
        t = "<table style=\"margin-top:8px\" cellspacing=\"0\" cellpadding=\"0\">" + Fact("State", state, dim);
        if (!i.version.empty()) t += Fact("Version", Escape(i.version) + (i.Update() ? Span(warn, " (newest is " + Escape(i.entry.version) + ")") : ""), dim);
        t += Fact("Runs in", Escape(plugins::AppNames(i.apps)), dim);
        if (!i.url.empty()) t += Fact("Website", Link(i.url), dim);
        t += "</table>";
        if (i.listed && i.p && i.status == browse::Status::Modified)
            t += "<p>Your copy differs from the plugin list but is not older, so it is not offered as an update. Reinstall replaces it with the list's version.</p>";
        if (i.listed && !i.p)
            t += "<p>" + Span(dim, i.entry.bundled ? "Comes with MTPlugins: MTPlugins Setup adds it, nothing is downloaded."
                                                   : "Plugins run inside the editor with full access to your PC. Only install plugins from authors you trust.") + "</p>";
        if (g_tab == kBrowse)
            t += "<p>" + Span(dim, "Anyone can add a plugin to the list: ") + Anchor("https://github.com/Aidan601/MTPlugins-Index", "how to submit yours") + "</p>";
        qt::SetLabelText(g_about, t.c_str());

        const bool busy = browse::Installing() || browse::QueueBusy();
        const bool again = g_tab == kBrowse && i.listed && i.p && !i.Update() && i.status != browse::Status::Incompatible;
        const bool fresh = i.listed && !i.p && i.status != browse::Status::Incompatible;
        qt::SetVisible(g_btnMain, i.Update() || again || fresh);
        qt::SetButtonText(g_btnMain, i.Update() ? ("Update to " + i.entry.version).c_str() : again ? "Reinstall" : "Install");
        qt::SetEnabled(g_btnMain, !busy);
        qt::SetVisible(g_btnReload, i.p != nullptr);
        qt::SetEnabled(g_btnReload, i.p && i.p->enabled && plugins::ForThisEditor(i.p));
        qt::SetVisible(g_btnOwnWindow, i.p && i.p->state == ModToolsPlugin::Loaded && i.p->api.OnSettings);
        qt::SetVisible(g_btnUninstall, i.p != nullptr);
        qt::SetEnabled(g_btnUninstall, !busy);
        qt::SetToolTip(g_btnFolder, Narrow(i.p ? i.p->dir : plugins::Root()).c_str());

        const bool lists = settings::Has(i.p);
        g_shownPage = qt::TabCurrent(g_pages);
        settings::Select(lists && g_shownPage == 1 ? i.p : nullptr);
        qt::SetVisible(g_noSettings, !lists);
        qt::SetLabelText(g_noSettings, !i.p ? "Settings show here once the plugin is installed." : i.p->api.OnSettings && i.p->state == ModToolsPlugin::Loaded
                                           ? "This plugin lists no settings here. Open window shows its own." : "This plugin lists no settings here.");
    }

    ModToolsPlugin* Selected() { return plugins::Find(pluginrows::Current()); }

    void SaveGeometry()
    {
        if (!g_dialog) return;
        int x, y, w, h; qt::Geometry(g_dialog, x, y, w, h);
        if (w < 100 || h < 100) return;
        wchar_t buf[128]; _snwprintf_s(buf, _TRUNCATE, L"%d %d %d %d", x, y, w, h);
        WritePrivateProfileStringW(L"window", L"plugins_window", buf, Cfg().iniPath.c_str());
    }
    bool LoadGeometry(int& x, int& y, int& w, int& h)
    {
        wchar_t buf[128] = {};
        GetPrivateProfileStringW(L"window", L"plugins_window", L"", buf, 128, Cfg().iniPath.c_str());
        if (swscanf_s(buf, L"%d %d %d %d", &x, &y, &w, &h) != 4 || w < 100 || h < 100) return false;
        // keep it on a monitor that exists
        RECT r{ x, y, x + w, y + h };
        return MonitorFromRect(&r, MONITOR_DEFAULTTONULL) != nullptr;
    }
    void OnReload(void*) { if (ModToolsPlugin* p = Selected()) { plugins::Reload(p); Rebuild(); } }

    // Downloaded on every open and every switch to Browse, so updates and new plugins show.
    void RefreshList()
    {
        if (!browse::Loading() && !browse::Installing() && !browse::QueueBusy()) browse::Refresh();
    }

    void OnRefresh(void*)
    {
        if (g_tab == kInstalled) plugins::Rescan();
        RefreshList();                            // the installed list shows updates
        Rebuild();
    }

    int Ask(const std::string& text, const wchar_t* title, unsigned flags)
    {
        int n = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
        std::wstring w(n ? n - 1 : 0, L'\0');
        if (n) MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, &w[0], n);
        return MessageBoxW(reinterpret_cast<HWND>(qt::WinId(g_dialog)), w.c_str(), title, flags);
    }

    void Install(const std::string& name)
    {
        const Info i = Look(name, browse::Entries());
        const browse::Entry& e = i.entry;
        if (!i.listed || browse::Installing() || browse::QueueBusy()) return;
        const browse::File* dll = nullptr;
        for (const browse::File& f : e.files) if (_stricmp(f.path.c_str(), (e.name + ".dll").c_str()) == 0) dll = &f;
        std::string from = dll ? dll->url : "";
        size_t cut = from.find('/', from.find("://") == std::string::npos ? 0 : from.find("://") + 3);
        if (cut != std::string::npos) from = from.substr(0, cut);
        const std::string verb = i.Update() ? "Update " : i.p ? "Reinstall " : "Install ";
        std::string q = verb + i.title + (e.version.empty() ? "" : (i.Update() ? " to " : " ") + e.version) + (e.author.empty() ? "" : " by " + e.author) + "?\n\n"
                        "Downloaded from: " + from + " (" + std::to_string(e.files.size()) + " file(s), each checked against the plugin list's SHA-256)\n\n"
                        "Plugins run inside the editor with full access to your PC. Only install plugins from authors you trust.";
        if (e.official)
            q = "Update " + i.title + " to " + e.version + "?\n\nIt comes with MTPlugins. Downloaded from: " + from + " (" + std::to_string(e.files.size()) +
                " file(s), each checked against its SHA-256). Your settings are kept.";
        // one of ours that Setup left out: the kept Setup adds it (browse::StartSetup)
        if (e.bundled)
            q = "Install " + i.title + "?\n\nIt comes with MTPlugins. MTPlugins Setup adds it: Windows may ask for permission, and the editors can stay open." +
                (e.note.empty() ? "" : "\n\n" + e.note);
        const bool known = e.bundled || e.official;
        if (Ask(q, i.p ? L"Update plugin" : L"Install plugin", known ? MB_OKCANCEL | MB_ICONQUESTION : MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2) != IDOK) return;
        browse::Install(name);
        Rebuild();
    }

    bool g_askingExperimental = false;     // the poll goes on while the box is open
    bool AskExperimental()
    {
        g_askingExperimental = true;
        const int r = Ask("Experimental builds give you an early look at new features. They are still being tested, so expect some bugs.\n\n"
                          "Found one? Let us know with Plugins > Report a problem.\n\nTurn on experimental builds?", L"Experimental builds", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2);
        g_askingExperimental = false;
        return r == IDYES;
    }

    void UpdateExperimental()
    {
        if (!g_experimentalNote) return;
        static std::string shown = "-";
        const std::string note = update::ExperimentalNote(), before = bgupdate::GoingBack() ? "" : bgupdate::Previous();
        if (note + "|" + before == shown) return;
        shown = note + "|" + before;
        qt::SetLabelText(g_experimentalNote, note.c_str());
        qt::SetVisible(g_experimentalNote, !note.empty());
        qt::SetButtonText(g_btnUndoBuild, ("Go back to " + before).c_str());
        qt::SetVisible(g_btnUndoBuild, !before.empty());
    }
    void OnUndoBuild(void*) { update::GoBackOneBuild(); }
    void OnBack(void*) { update::GoBackToStable(); }
    void OnMain(void*) { Install(pluginrows::Current()); }

    void OnUpdateAll(void*)
    {
        std::vector<std::string> names;
        std::string list;
        for (const browse::Entry& e : browse::Updates())
        {
            names.push_back(e.name);
            const std::string have = plugins::InstalledVersion(e.name);
            list += "\n    " + (e.displayName.empty() ? e.name : e.displayName) + "  " + (have.empty() ? "" : have + " to ") + e.version + (e.author.empty() ? "" : "  by " + e.author);
        }
        if (names.empty() || browse::Installing() || browse::QueueBusy()) return;
        if (Ask("Update " + std::to_string(names.size()) + " plugin(s)?\n" + list + "\n\nEvery file is checked against the plugin list's SHA-256. Your settings are kept.\n\n"
                "Plugins run inside the editor with full access to your PC. Only update plugins from authors you trust.", L"Update plugins", MB_OKCANCEL | MB_ICONQUESTION) != IDOK) return;
        g_updatingAll = true;
        browse::InstallAll(names);
        Rebuild();
    }

    void OnUninstall(void*)
    {
        ModToolsPlugin* p = Selected();
        if (!p) return;
        bool loose = _wcsicmp(p->dir.c_str(), plugins::Root().c_str()) == 0;
        std::string q = "Uninstall " + (p->displayName.empty() ? p->name : p->displayName) + (p->version.empty() ? "" : " " + p->version) + "?\n\n" +
                        (loose ? "Its file " + Narrow(p->dllPath) + " and its settings are deleted."
                               : "Its folder " + Narrow(p->dir) + " is deleted, settings included.") +
                        "\n\nRadiant, APE or the launcher may still have it loaded: they keep it until they restart.";
        const std::string name = p->name;
        if (Ask(q, L"Uninstall plugin", MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2) != IDOK) return;
        browse::Uninstall(name);
        Rebuild();
    }
    void OnFolder(void*)
    {
        ModToolsPlugin* p = g_dialog && pluginmgr::Visible() ? Selected() : nullptr;
        std::wstring dir = p ? p->dir : plugins::Root();
        CreateDirectoryW(plugins::Root().c_str(), nullptr);
        ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
    void OnOwnWindow(void*)
    {
        ModToolsPlugin* p = Selected();
        if (p && p->state == ModToolsPlugin::Loaded && p->api.OnSettings) plugins::Call(p, "OnSettings", [](void* a) { reinterpret_cast<void (*)(void)>(a)(); }, reinterpret_cast<void*>(p->api.OnSettings));
    }
    void OnClose(void*) { pluginmgr::Toggle(); }
    void SlotThunk(void* user, void**) { reinterpret_cast<void (*)(void*)>(user)(nullptr); }

    bool OnEvent(void*, void* w, int type)
    {
        if (type == 18 /* Hide */ && w == g_dialog) screenshots::Hide();
        if (type == 18 /* Hide */ && w == g_dialog) SaveGeometry();     // closed with the title bar, Esc or Toggle
        return false;
    }

    void* Button(const char* text, void* parent, void (*fn)(void*), const char* tip)
    {
        void* b = qt::PushButton(text, parent);
        qt::NoAutoDefault(b);
        if (tip) qt::SetToolTip(b, tip);
        if (!qt::Connect(b, qt::Signal::ButtonClicked, SlotThunk, reinterpret_cast<void*>(fn))) LOG("pluginmgr: '%s' cannot be connected", text);
        return b;
    }

    void* BuildLeft()
    {
        void* left = qt::Widget(nullptr);
        void* box = qt::VBox(left);
        qt::LayoutMargins(box, 0, 0, 0, 0);
        qt::LayoutSpacing(box, 6);
        void* top = qt::HBox();
        g_search = qt::LineEdit("", left);
        qt::SetObjectName(g_search, "PluginsSearch");
        qt::SetPlaceholder(g_search, "Search plugins");
        qt::SetToolTip(g_search, "Show only plugins whose name, author, description, program or state contain every word typed here");
        g_program = qt::ComboBox(left);
        qt::SetObjectName(g_program, "PluginsProgram");
        qt::SetToolTip(g_program, "Which program's plugins are listed. This changes only the list, not what is enabled.");
        kProgramNames[0] = app::Name();
        for (int i = 0; i < 5; ++i) if (i == 0 || strcmp(kProgramNames[i], app::Name()) != 0) qt::ComboAdd(g_program, kProgramNames[i]);
        qt::SetMinimumSize(g_program, 125, 0);
        qt::BoxAddWidget(top, g_search, 1);
        qt::BoxAddWidget(top, g_program);
        qt::BoxAddLayout(box, top);
        void* all = qt::HBox();
        g_btnUpdateAll = Button("Update all", left, OnUpdateAll, "Install every update listed here, one after another");
        qt::BoxAddWidget(all, g_btnUpdateAll);
        qt::BoxAddStretch(all);
        qt::BoxAddLayout(box, all);
        qt::SetVisible(g_btnUpdateAll, false);
        void* list = pluginrows::Build(left);
        if (!list) return nullptr;
        qt::BoxAddWidget(box, list, 1);

        g_updateStrip = qt::Widget(left);
        void* strip = qt::VBox(g_updateStrip);
        qt::LayoutMargins(strip, 0, 0, 0, 0);
        g_chkPluginUpdates = qt::CheckBox("Ask about plugin updates", g_updateStrip);
        qt::SetObjectName(g_chkPluginUpdates, "PluginsAskPluginUpdates");
        qt::SetToolTip(g_chkPluginUpdates, "When the launcher or an editor starts, offer to update the plugins you installed from the plugin list "
                                           "when it has a newer version. Shared by the launcher and both editors.");
        g_chkUpdates = qt::CheckBox("Ask about MTPlugins updates", g_updateStrip);
        qt::SetObjectName(g_chkUpdates, "PluginsAskUpdates");
        qt::SetToolTip(g_chkUpdates, "When the Mod Tools Launcher starts, look for a newer MTPlugins release on GitHub and offer to install it. "
                                     "Shared by the launcher and both editors.");
        qt::BoxAddWidget(strip, g_chkPluginUpdates);
        g_chkNew = qt::CheckBox("Tell me about new plugins", g_updateStrip);
        qt::SetObjectName(g_chkNew, "PluginsTellNew");
        qt::SetToolTip(g_chkNew, "When the plugin list has plugins you have not seen, show how many in the menu bar and on the Browse tab. "
                                 "Nothing pops up. Shared by the launcher and both editors.");
        qt::BoxAddWidget(strip, g_chkNew);
        g_chkExperimental = qt::CheckBox("Get experimental builds", g_updateStrip);
        qt::SetObjectName(g_chkExperimental, "PluginsExperimental");
        qt::SetToolTip(g_chkExperimental, "Also offer test builds of MTPlugins with the newest changes, before they are in a release. They can have bugs: "
                                          "report them with Plugins > Report a problem. Shared by the launcher and both editors.");
        qt::BoxAddWidget(strip, g_chkUpdates);
        qt::BoxAddWidget(strip, g_chkExperimental);
        if (update::ExperimentalBuild())
        {
            g_experimentalNote = qt::Label("", g_updateStrip);
            qt::SetWordWrap(g_experimentalNote, true);
            qt::BoxAddWidget(strip, g_experimentalNote);
            void* back = qt::HBox();
            g_btnUndoBuild = Button("Go back one build", g_updateStrip, OnUndoBuild, "Put the experimental build before this one back");
            qt::BoxAddWidget(back, g_btnUndoBuild);
            qt::BoxAddWidget(back, Button("Go back to stable", g_updateStrip, OnBack, "Install the latest MTPlugins release over this experimental build and stop getting experimental builds"));
            qt::BoxAddStretch(back);
            qt::BoxAddLayout(strip, back);
        }
        qt::BoxAddWidget(box, g_updateStrip);
        return left;
    }

    void* BuildRight()
    {
        void* right = qt::Widget(nullptr);
        void* box = qt::VBox(right);
        qt::LayoutMargins(box, 6, 0, 0, 0);
        qt::LayoutSpacing(box, 8);
        void* head = qt::HBox();
        qt::LayoutSpacing(head, 10);
        g_icon = qt::Label("", right);
        g_title = qt::Label("", right);
        qt::SetWordWrap(g_title, true);
        qt::BoxAddWidget(head, g_icon);
        qt::BoxAddWidget(head, g_title, 1);
        qt::BoxAddLayout(box, head);
        void* row = qt::HBox();
        g_btnMain = Button("Install", right, OnMain, "Download the plugin, check every file against the plugin list, and load it");
        g_btnReload = Button("Reload", right, OnReload, "Unload and load the plugin again (after replacing its DLL)");
        g_btnOwnWindow = Button("Open window", right, OnOwnWindow, "Open the plugin's own window");
        g_btnUninstall = Button("Uninstall", right, OnUninstall, "Unload the plugin and delete its folder, settings included");
        for (void* b : { g_btnMain, g_btnReload, g_btnOwnWindow, g_btnUninstall }) { qt::BoxAddWidget(row, b); qt::SetVisible(b, false); }
        qt::BoxAddStretch(row);
        qt::BoxAddLayout(box, row);

        g_pages = qt::TabWidget(right);
        void* text = qt::Widget(nullptr);
        void* textBox = qt::VBox(text);
        qt::LayoutMargins(textBox, 10, 4, 10, 8);
        g_lead = qt::Label("", text);
        qt::SetWordWrap(g_lead, true);
        qt::SetMinimumSize(g_lead, 1, 0);
        qt::BoxAddWidget(textBox, g_lead);
        qt::LayoutSpacing(textBox, 10);
        if (void* strip = screenshots::BuildStrip(text, g_dialog)) qt::BoxAddWidget(textBox, strip);
        g_about = qt::Label("", text);
        qt::SetWordWrap(g_about, true);
        qt::SetMinimumSize(g_about, 1, 0);
        qt::BoxAddWidget(textBox, g_about);
        qt::BoxAddStretch(textBox);
        qt::TabAdd(g_pages, qt::ScrollArea(text, nullptr), "About");
        void* set = qt::Widget(nullptr);
        void* setBox = qt::VBox(set);
        qt::LayoutMargins(setBox, 8, 8, 8, 8);
        g_noSettings = qt::Label("", set);
        qt::SetWordWrap(g_noSettings, true);
        qt::BoxAddWidget(setBox, g_noSettings);
        if (void* panel = settings::BuildPanel(set)) qt::BoxAddWidget(setBox, panel, 1000);     // all of the height, the stretch below is for the label alone
        qt::BoxAddStretch(setBox);
        qt::TabAdd(g_pages, set, "Settings");
        qt::BoxAddWidget(box, g_pages, 1);
        return right;
    }

    bool Build()
    {
        if (!qt::PanelBound()) return false;
        g_dialog = qt::Dialog((std::string("Plugins - ") + app::Name()).c_str(), dock::MainWindowWidget());
        void* outer = qt::VBox(g_dialog);
        qt::LayoutMargins(outer, 0, 0, 0, 0);
        g_root = qt::Widget(g_dialog);
        qt::BoxAddWidget(outer, g_root, 1);
        void* main = qt::VBox(g_root);
        qt::LayoutMargins(main, 8, 8, 8, 8);
        qt::LayoutSpacing(main, 8);

        g_tabs = qt::TabBar(g_root);
        qt::SetObjectName(g_tabs, "PluginsTabs");
        for (const char* t : { "Installed", "Browse" }) qt::TabBarAdd(g_tabs, t);
        qt::BoxAddWidget(main, g_tabs);

        void* left = BuildLeft();
        if (!left) { g_dialog = nullptr; return false; }
        void* right = BuildRight();
        void* split = qt::Splitter(true, g_root);
        qt::SetMinimumSize(left, 300, 0);
        qt::SetMinimumSize(right, 340, 0);
        qt::SplitterAdd(split, left, 1);
        qt::SplitterAdd(split, right, 1);
        qt::BoxAddWidget(main, split, 1);

        void* foot = qt::HBox();
        g_status = qt::Label("", g_root);
        qt::SetWordWrap(g_status, true);
        qt::SetMinimumSize(g_status, 1, 0);
        g_btnRefresh = Button("Refresh", g_root, OnRefresh, "Look for new plugins and updates");
        g_btnFolder = Button("Open folder", g_root, OnFolder, nullptr);
        g_btnClose = Button("Close", g_root, OnClose, nullptr);
        qt::BoxAddWidget(foot, g_status, 1);
        for (void* b : { g_btnRefresh, g_btnFolder, g_btnClose }) qt::BoxAddWidget(foot, b);
        qt::BoxAddLayout(main, foot);

        qt::SetMinimumSize(g_dialog, 720, 420);
        g_filter = qt::MakeEventFilter(OnEvent, nullptr);
        qt::InstallFilter(g_dialog, g_filter);      // remembers the geometry on close

        int x, y, w, h;
        if (LoadGeometry(x, y, w, h)) { qt::Resize(g_dialog, w, h); qt::Move(g_dialog, x, y); }
        else
        {
            w = 900; h = 580;
            RECT r{}; HWND top = mt::MainWindow();
            if (top && GetWindowRect(top, &r)) qt::Move(g_dialog, (r.left + r.right - w) / 2, (r.top + r.bottom - h) / 2);
            qt::Resize(g_dialog, w, h);
        }
        qt::SplitterSetSizes(split, w * 53 / 100, w * 47 / 100);
        return true;
    }

    void SetTab(int tab)
    {
        g_tab = tab;
        qt::TabBarSetCurrent(g_tabs, tab);
        qt::SetVisible(g_updateStrip, tab == kInstalled);
        if (tab == kInstalled) plugins::Rescan(); else RefreshList();
        Rebuild();
    }

    void SetProgram(int index)       // the drop-down leaves out this program's second mention
    {
        const std::string text = qt::ComboItemText(g_program, index);
        g_programShown = 0;
        for (int i = 1; index > 0 && i < 5; ++i) if (text == kProgramNames[i]) g_programShown = i;
    }

    void HotkeyToggle(void*) { pluginmgr::Toggle(); }
    void MenuShow(void*) { pluginmgr::Show(); }
    void MenuFolder(void*) { OnFolder(nullptr); }
    void MenuWhatsNew(void*) { support::ShowWhatsNew(); }
    void MenuCheckUpdates(void*) { update::CheckNow(); }
    void MenuReport(void*) { support::Report(true); }
    void MenuBenchmark(void*) { bench::Run(true); }
    void MenuAbout(void*) { support::ShowAbout(); }
    void MenuThunk(void* user, void**) { reinterpret_cast<void (*)(void*)>(user)(nullptr); }

    void BuildPluginsMenu()
    {
        void* mw = dock::MainWindowWidget();
        // Launcher: the "Plugins" menu below only, no toolbar buttons
        void* bar = mw ? qt::MenuBar(mw) : nullptr;
        if (!bar) return;
        void* menu = qt::AddMenu(bar, "Plugins");
        if (!menu) return;
        g_menuEntry = qt::MenuAction(menu);
        void* a0 = qt::Action("Plugins... (Ctrl+Shift+P)", menu); qt::AddAction(menu, a0); qt::Connect(a0, qt::Signal::ActionTriggered, MenuThunk, reinterpret_cast<void*>(MenuShow));
        void* a1 = qt::Action("Open plugins folder", menu); qt::AddAction(menu, a1); qt::Connect(a1, qt::Signal::ActionTriggered, MenuThunk, reinterpret_cast<void*>(MenuFolder));
        qt::MenuAddSeparator(menu);
        void* a3 = qt::Action("What's new...", menu); qt::AddAction(menu, a3); qt::Connect(a3, qt::Signal::ActionTriggered, MenuThunk, reinterpret_cast<void*>(MenuWhatsNew));
        void* a6 = qt::Action("Check for updates...", menu); qt::AddAction(menu, a6); qt::Connect(a6, qt::Signal::ActionTriggered, MenuThunk, reinterpret_cast<void*>(MenuCheckUpdates));
        void* a4 = qt::Action("Report a problem...", menu); qt::AddAction(menu, a4); qt::Connect(a4, qt::Signal::ActionTriggered, MenuThunk, reinterpret_cast<void*>(MenuReport));
        void* a7 = qt::Action("Run benchmark...", menu); qt::AddAction(menu, a7); qt::Connect(a7, qt::Signal::ActionTriggered, MenuThunk, reinterpret_cast<void*>(MenuBenchmark));
        qt::MenuAddSeparator(menu);
        void* a5 = qt::Action("About MTPlugins...", menu); qt::AddAction(menu, a5); qt::Connect(a5, qt::Signal::ActionTriggered, MenuThunk, reinterpret_cast<void*>(MenuAbout));
    }
}

namespace pluginmgr
{
    void Tick()
    {
        if (!g_tried)
        {
            if (!dock::Ready() || !support::StartDecided()) return;
            g_tried = true;
            if (qt::Bind())
            {
                if (Build()) LOG("pluginmgr: Plugins dialog created (0x%p)", g_dialog);
                else LOG("pluginmgr: no Plugins window (Qt widgets missing), plugins still load");
                BuildPluginsMenu();
            }
            else LOG("pluginmgr: Qt unavailable; no Plugins window (plugins still load)");
            ui::RegisterHotkey(nullptr, 'P', MODTOOLS_MOD_CTRL | MODTOOLS_MOD_SHIFT, HotkeyToggle, nullptr);
            // plugins are loaded once the main window exists, so their panes join the layout in a stable order
            plugins::Init();
            update::StartupCheck();      // plugin updates in every app, the release in the launcher or an editor when no app checked in the last day
            return;
        }
        update::Tick();              // update question and installer start, window or not
        if (!g_dialog) return;
        browse::Tick();              // moves a verified download into place, window or not
        if (g_updatingAll && !browse::QueueBusy())
        {
            g_updatingAll = false;
            std::string report;
            for (const std::string& line : browse::TakeQueueReport()) report += (report.empty() ? "" : "  ") + line;
            g_message = browse::Message();         // the report replaces the last item's own message
            if (!report.empty()) g_footer = report;
            g_shownVersion = 0;
        }
        if (newplugins::Tick(Visible() && g_tab == kBrowse))
        {
            const int n = newplugins::Count();
            const std::string count = n ? " (" + std::to_string(n) + " new)" : "";
            qt::TabBarSetText(g_tabs, kBrowse, ("Browse" + count).c_str());
            if (g_menuEntry) qt::SetActionText(g_menuEntry, ("Plugins" + count).c_str());
            g_shownVersion = 0;      // the rows change groups
        }
        if (!Visible()) return;      // nothing to keep current while hidden
        const uint64_t now = GetTickCount64();
        if (now - g_lastPoll < 50) return;
        g_lastPoll = now;

        std::string name;
        if (pluginrows::TakeAction(name)) { pluginrows::Select(name); Install(name); return; }
        bool on = false;
        if (pluginrows::TakeToggle(name, on)) { if (ModToolsPlugin* p = plugins::Find(name)) plugins::SetEnabled(p, on); Rebuild(); return; }
        const int tab = qt::TabBarCurrent(g_tabs);
        if (tab >= 0 && tab != g_tab) { SetTab(tab); return; }

        const bool askUpdates = qt::IsChecked(g_chkUpdates), askPlugins = qt::IsChecked(g_chkPluginUpdates);
        if (askUpdates != g_updatesShown) { g_updatesShown = askUpdates; update::SetEnabled(askUpdates); }
        const bool experimental = qt::IsChecked(g_chkExperimental);
        if (experimental != g_experimentalShown)
        {
            g_experimentalShown = experimental;
            if (!experimental || AskExperimental()) update::SetExperimental(experimental);
            else { g_experimentalShown = false; qt::SetChecked(g_chkExperimental, false); }
        }
        qt::SetEnabled(g_chkExperimental, askUpdates);
        const bool tellNew = qt::IsChecked(g_chkNew);
        if (tellNew != g_newShown) { g_newShown = tellNew; newplugins::SetEnabled(tellNew); }
        if (askPlugins != g_pluginUpdatesShown) { g_pluginUpdatesShown = askPlugins; update::SetPluginsEnabled(askPlugins); }

        const int programBefore = g_programShown;
        SetProgram(qt::ComboCurrentIndex(g_program));
        const std::string search = qt::EditText(g_search);
        if (programBefore != g_programShown || search != g_searchShown || browse::Version() != g_browseShown || plugins::Version() != g_shownVersion)
        {
            g_searchShown = search;
            Rebuild();
        }
        if (now - g_lastSettings >= 200)
        {
            g_lastSettings = now;
            pluginrows::RefreshColors();
            if (!g_askingExperimental && update::Experimental() != g_experimentalShown) { g_experimentalShown = !g_experimentalShown; qt::SetChecked(g_chkExperimental, g_experimentalShown); }   // going back switches it off
            static uint64_t lastNote = 0;
            if (now - lastNote >= 1000) { lastNote = now; UpdateExperimental(); }
            const int link = support::LinkColor() >= 0 ? support::LinkColor() : Colors().dark ? 0x6cb4ff : -1;
            if (link != g_linkColor) { g_linkColor = link; g_detailDirty = true; }
            settings::Tick();
        }
        if (g_detailDirty || pluginrows::Current() != g_shownName || qt::TabCurrent(g_pages) != g_shownPage) UpdateDetail();
        screenshots::Tick();
    }

    bool Visible() { return g_dialog && qt::IsShown(g_dialog); }

    void Show()
    {
        if (!g_dialog) return;
        g_updatesShown = update::Enabled();       // another editor may have changed it
        qt::SetChecked(g_chkUpdates, g_updatesShown);
        g_experimentalShown = update::Experimental();
        qt::SetChecked(g_chkExperimental, g_experimentalShown);
        qt::SetEnabled(g_chkExperimental, g_updatesShown);
        g_pluginUpdatesShown = update::PluginsEnabled();
        qt::SetChecked(g_chkPluginUpdates, g_pluginUpdatesShown);
        g_newShown = newplugins::Enabled();
        qt::SetChecked(g_chkNew, g_newShown);
        pluginrows::RefreshColors();
        plugins::Rescan();                        // new plugin folders show (and load) on open
        RefreshList();                            // and the updates among them
        Rebuild();
        UpdateDetail();
        UpdateExperimental();
        qt::SetVisible(g_dialog, true);
        qt::Raise(g_dialog);
        qt::ActivateWindow(g_dialog);
    }

    void ShowTab(const std::string& tab)
    {
        if (!g_dialog) return;
        const int want = tab == "browse" ? kBrowse : kInstalled;
        if (want != g_tab) SetTab(want);
        if (!Visible()) Show();
    }

    int Search(const std::string& text)
    {
        if (!g_dialog) return -1;
        qt::SetEditText(g_search, text.c_str());
        g_searchShown = text;
        if (!Visible()) Show(); else Rebuild();
        return g_rowCount;
    }

    void ShowPlugin(const std::string& name)
    {
        if (!g_dialog) return;
        qt::SetEditText(g_search, "");
        g_searchShown.clear();
        ModToolsPlugin* target = plugins::Find(name);
        if (target && !plugins::ForThisEditor(target)) { const int all = qt::ComboCount(g_program) - 1; qt::ComboSetCurrentIndex(g_program, all); SetProgram(all); }
        if (g_tab != kInstalled) SetTab(kInstalled);
        if (!Visible()) Show(); else Rebuild();
        pluginrows::Select(name);
        if (settings::Has(target)) { qt::TabSetCurrent(g_pages, 1); }
        UpdateDetail();
    }

    void Toggle()
    {
        if (!g_dialog) return;
        if (Visible()) { SaveGeometry(); qt::SetVisible(g_dialog, false); return; }
        Show();
    }

    void Shutdown()
    {
        if (g_filter && g_dialog) qt::RemoveFilter(g_dialog, g_filter);
        if (g_dialog) qt::SetVisible(g_dialog, false);
        g_root = nullptr; g_dialog = nullptr;
    }
}
