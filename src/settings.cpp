#include <windows.h>
#include <shellapi.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include "settings.h"
#include "settingsfile.h"
#include "plugins.h"
#include "pluginmgr.h"
#include "qt.h"
#include "app.h"
#include "mainthread.h"
#include "log.h"

// MAP (grep the names):
//   registry ........ Item, Page, g_pages (g_lock for Default on any thread), FindPage, Register, Default, Forget
//   not running ..... Page::offline, ListPath, EnsureOffline (the list saved by the program the plugin runs in), Current, WhenText
//   ini ............. Widen, Narrow, ReadIni, WriteIni, SameValue, Normalize
//   changes ......... Notify (OnSettingChanged under plugins::Call), Apply (write, notify, restart list), StatusText
//   panel ........... BuildPanel, BuildPage, ShowRow values (SetControl, ControlValue), ApplyFilter, Select, Tick
//   command ......... Command ("settings ...")

namespace
{
    struct Item
    {
        int type = MODTOOLS_SETTING_BOOL;
        uint32_t flags = 0;
        std::string section, key, def, label, tooltip, group;
        std::vector<std::pair<std::string, std::string>> choices;   // value, label
        double minimum = 0, maximum = 0;
        std::string start;          // value in effect when it was registered
        bool restart = false;       // changed and waiting for a restart
    };
    struct Row
    {
        size_t item = 0;
        void* widget = nullptr;     // the row, hidden by the filter
        void* control = nullptr;
        std::string shown;          // value the control shows
        bool editDone = false;      // editingFinished arrived
        bool signal = false;        // editingFinished is connected
        std::string typed; uint64_t typedAt = 0;   // edits without the signal: commit once the text rests
    };
    struct Page
    {
        ModToolsPlugin* p = nullptr;
        bool offline = false;       // read from file, the plugin is not running here
        std::wstring file; FILETIME stamp{};
        std::vector<Item> items;
        void* widget = nullptr;
        std::vector<std::unique_ptr<Row>> rows;
        std::vector<std::pair<void*, std::vector<size_t>>> headings;   // heading label, its rows
        std::vector<void*> slots;
    };

    SRWLOCK g_lock = SRWLOCK_INIT;
    std::vector<std::unique_ptr<Page>> g_pages;
    unsigned g_version = 0;         // bumps when a page goes away (Tick stops iterating)

    void* g_panel = nullptr;  void* g_container = nullptr; void* g_containerBox = nullptr;
    void* g_search = nullptr; void* g_advanced = nullptr; void* g_status = nullptr; void* g_empty = nullptr;
    void* g_btnReset = nullptr; void* g_btnFile = nullptr;
    void* g_pendingClick = nullptr;
    ModToolsPlugin* g_selected = nullptr;
    std::string g_searchShown; bool g_advancedShown = false;
    std::string g_note;             // last change, under the restart list
    int g_ticks = 0;

    std::wstring Widen(const std::string& s)
    {
        if (s.empty()) return L"";
        int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
        std::wstring w(size_t(n), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), &w[0], n);
        return w;
    }
    std::string Narrow(const std::wstring& w)
    {
        if (w.empty()) return "";
        int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr);
        std::string s(size_t(n), '\0');
        WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), &s[0], n, nullptr, nullptr);
        return s;
    }
    std::string Lower(std::string s) { for (char& c : s) c = char(tolower(static_cast<unsigned char>(c))); return s; }
    std::string Trim(const std::string& s)
    {
        size_t a = s.find_first_not_of(" \t"), b = s.find_last_not_of(" \t");
        return a == std::string::npos ? "" : s.substr(a, b - a + 1);
    }
    std::string Escape(const std::string& s)
    {
        std::string o;
        for (char c : s) { if (c == '<') o += "&lt;"; else if (c == '>') o += "&gt;"; else if (c == '&') o += "&amp;"; else o += c; }
        return o;
    }
    bool IEq(const std::string& a, const std::string& b) { return _stricmp(a.c_str(), b.c_str()) == 0; }

    Page* FindPage(ModToolsPlugin* p) { for (auto& pg : g_pages) if (pg->p == p) return pg.get(); return nullptr; }
    // The page that goes with the plugin's state: a running plugin never shows a list read from disk.
    Page* Current(ModToolsPlugin* p)
    {
        Page* pg = p ? FindPage(p) : nullptr;
        return pg && pg->offline && p->state == ModToolsPlugin::Loaded ? nullptr : pg;
    }
    std::string Shown(ModToolsPlugin* p) { return p->displayName.empty() ? p->name : p->displayName; }

    // ---- ini ----
    std::string ReadIni(Page& pg, const Item& it)
    {
        wchar_t buf[2048];
        GetPrivateProfileStringW(Widen(it.section).c_str(), Widen(it.key).c_str(), Widen(it.def).c_str(), buf, 2048, pg.p->iniPath.c_str());
        return Narrow(buf);
    }
    void WriteIni(Page& pg, const Item& it, const std::string* value)
    {
        WritePrivateProfileStringW(Widen(it.section).c_str(), Widen(it.key).c_str(), value ? Widen(*value).c_str() : nullptr, pg.p->iniPath.c_str());
    }
    bool ParseNumber(const std::string& s, bool whole, double& out)
    {
        if (s.empty()) return false;
        char* end = nullptr;
        if (whole) { long long v = strtoll(s.c_str(), &end, 10); out = double(v); }
        else out = strtod(s.c_str(), &end);
        return end && *end == 0 && std::isfinite(out);
    }
    bool Numeric(const Item& it) { return it.type == MODTOOLS_SETTING_INT || it.type == MODTOOLS_SETTING_NUMBER; }
    bool SameValue(const Item& it, const std::string& a, const std::string& b)
    {
        double x, y;
        if (Numeric(it) && ParseNumber(a, false, x) && ParseNumber(b, false, y)) return x == y;
        if (it.type == MODTOOLS_SETTING_BOOL) return (atoi(a.c_str()) != 0) == (atoi(b.c_str()) != 0);
        return a == b;
    }
    // The value as it is stored, or "" with the reason in why.
    bool Normalize(const Item& it, const std::string& in, std::string& out, std::string& why)
    {
        std::string v = Trim(in);
        if (it.type == MODTOOLS_SETTING_BOOL)
        {
            std::string l = Lower(v);
            if (l == "1" || l == "on" || l == "true" || l == "yes") { out = "1"; return true; }
            if (l == "0" || l == "off" || l == "false" || l == "no") { out = "0"; return true; }
            why = "expects on or off"; return false;
        }
        if (it.type == MODTOOLS_SETTING_CHOICE)
        {
            for (auto& c : it.choices) if (IEq(c.first, v) || IEq(c.second, v)) { out = c.first; return true; }
            why = "expects one of"; for (auto& c : it.choices) why += " " + c.first; return false;
        }
        if (Numeric(it))
        {
            double d;
            bool whole = it.type == MODTOOLS_SETTING_INT;
            if (!ParseNumber(v, whole, d)) { why = whole ? "expects a whole number" : "expects a number"; return false; }
            if (it.minimum != 0 || it.maximum != 0) d = std::min(std::max(d, it.minimum), it.maximum);
            char buf[64];
            if (whole) _snprintf_s(buf, _TRUNCATE, "%lld", static_cast<long long>(d));
            else _snprintf_s(buf, _TRUNCATE, "%g", d);
            out = buf; return true;
        }
        out = v; return true;
    }
    std::string RangeText(const Item& it)
    {
        if (!Numeric(it) || (it.minimum == 0 && it.maximum == 0)) return "";
        char buf[96]; _snprintf_s(buf, _TRUNCATE, "%g to %g", it.minimum, it.maximum);
        return buf;
    }
    std::string ValueText(const Item& it, const std::string& v)
    {
        if (it.type == MODTOOLS_SETTING_BOOL) return atoi(v.c_str()) ? "on" : "off";
        if (it.type == MODTOOLS_SETTING_CHOICE) for (auto& c : it.choices) if (c.first == v) return c.second;
        return v;
    }

    // ---- changes ----
    struct NotifyArgs { int (*fn)(const char*, const char*, const char*); const char* section; const char* key; const char* value; int result; };
    void RunNotify(void* a) { auto* n = static_cast<NotifyArgs*>(a); n->result = n->fn(n->section, n->key, n->value); }
    bool Notify(Page& pg, const Item& it, const std::string& value)
    {
        ModToolsPlugin* p = pg.p;
        if (p->state != ModToolsPlugin::Loaded || !p->api.OnSettingChanged) return false;
        NotifyArgs n{ p->api.OnSettingChanged, it.section.c_str(), it.key.c_str(), value.c_str(), 0 };
        if (!plugins::Call(p, "OnSettingChanged", RunNotify, &n)) return false;
        return n.result != 0;
    }

    // Writes the value (none when it equals the default) and tells the plugin. False = refused, why says it.
    bool Apply(Page& pg, size_t index, const std::string& raw, std::string& stored, std::string& why)
    {
        Item& it = pg.items[index];
        if (!Normalize(it, raw, stored, why)) return false;
        std::string before = ReadIni(pg, it);
        if (SameValue(it, stored, it.def)) WriteIni(pg, it, nullptr); else WriteIni(pg, it, &stored);
        if (before == stored) return true;
        // copies: the plugin may unload inside Notify, which frees the page
        std::string sec = it.section, key = it.key, label = it.label, text = ValueText(it, stored), name = pg.p->name;
        std::wstring ini = pg.p->iniPath;
        const bool running = pg.p->state == ModToolsPlugin::Loaded;
        bool restartFlag = (it.flags & MODTOOLS_SETTING_RESTART) != 0;
        bool same = SameValue(it, stored, it.start), isDefault = SameValue(it, stored, it.def);
        unsigned v = g_version;
        bool live = Notify(pg, it, stored) && !restartFlag;
        // the plugin may have written the key while applying it: the stored form stays the host's
        WritePrivateProfileStringW(Widen(sec).c_str(), Widen(key).c_str(), isDefault ? nullptr : Widen(stored).c_str(), ini.c_str());
        LOG("settings: %s [%s] %s = %s (%s)", name.c_str(), sec.c_str(), key.c_str(), stored.c_str(), live ? "applied" : running ? "restart" : "saved, not running here");
        if (v != g_version) return true;
        it.restart = running && !live && !same;
        g_note = label + ": " + text + (live ? "" : it.restart ? " (after a restart)" : "");
        return true;
    }

    // When a change to a plugin that is not running here takes effect.
    std::string WhenText(const ModToolsPlugin* p)
    {
        if (!p->enabled) return "This plugin is disabled. Changes apply once it is enabled.";
        if (p->state == ModToolsPlugin::Failed) return "This plugin is not running. Changes apply when it is reloaded.";
        if (p->state != ModToolsPlugin::OtherApp) return "This plugin is not loaded. Changes apply when it loads.";
        std::string apps = plugins::AppNames(p->apps);
        if (apps.rfind("Launcher", 0) == 0) apps = "the launcher" + apps.substr(8);
        for (size_t at; (at = apps.find(", ")) != std::string::npos;) apps.replace(at, 2, " or ");
        return "Changes apply the next time " + apps + " starts.";
    }

    std::string StatusText(Page& pg)
    {
        std::string waiting;
        for (const Item& it : pg.items) if (it.restart) waiting += (waiting.empty() ? "" : ", ") + Escape(it.label);
        std::string t;
        if (pg.p->state != ModToolsPlugin::Loaded) t = "<span style=\"color:#e0c060\">" + Escape(WhenText(pg.p)) + "</span>";
        else if (!waiting.empty()) t = "<span style=\"color:#e0c060\">Restart " + std::string(app::Name()) + " to apply: " + waiting + "</span>";
        if (!g_note.empty()) t += (t.empty() ? "" : "<br>") + Escape(g_note);
        return t;
    }

    // ---- panel ----
    void SetControl(Row& r, const Item& it, const std::string& v)
    {
        r.shown = v;
        if (it.type == MODTOOLS_SETTING_BOOL) qt::SetChecked(r.control, atoi(v.c_str()) != 0);
        else if (it.type == MODTOOLS_SETTING_CHOICE)
        {
            int idx = -1;
            for (size_t i = 0; i < it.choices.size(); ++i) if (it.choices[i].first == v) idx = int(i);
            if (idx < 0) { idx = int(it.choices.size()); qt::ComboAdd(r.control, v.c_str()); const_cast<Item&>(it).choices.push_back({ v, v }); }   // a value the list lacks stays selectable
            qt::ComboSetCurrentIndex(r.control, idx);
        }
        else { qt::SetEditText(r.control, v.c_str()); r.typed = v; }
    }
    std::string ControlValue(Row& r, const Item& it)
    {
        if (it.type == MODTOOLS_SETTING_BOOL) return qt::IsChecked(r.control) ? "1" : "0";
        if (it.type == MODTOOLS_SETTING_CHOICE)
        {
            int idx = qt::ComboCurrentIndex(r.control);
            return idx >= 0 && size_t(idx) < it.choices.size() ? it.choices[size_t(idx)].first : r.shown;
        }
        return qt::EditText(r.control);
    }
    void EditFinished(void* user, void**) { static_cast<Row*>(user)->editDone = true; }
    void ClickThunk(void* user, void**) { g_pendingClick = user; }

    void BuildPage(Page& pg)
    {
        pg.widget = qt::Widget(g_container);
        void* box = qt::VBox(pg.widget);
        qt::LayoutMargins(box, 0, 0, 4, 0);
        qt::LayoutSpacing(box, 4);
        std::vector<std::string> groups;
        for (const Item& it : pg.items) if (std::find(groups.begin(), groups.end(), it.group) == groups.end()) groups.push_back(it.group);
        pg.rows.reserve(pg.items.size());
        for (const std::string& g : groups)
        {
            void* head = qt::Label(("<b>" + Escape(g) + "</b>").c_str(), pg.widget);
            qt::BoxAddWidget(box, head);
            pg.headings.push_back({ head, {} });
            for (size_t i = 0; i < pg.items.size(); ++i)
            {
                const Item& it = pg.items[i];
                if (it.group != g) continue;
                auto r = std::make_unique<Row>();
                r->item = i;
                r->widget = qt::Widget(pg.widget);
                void* row = qt::HBox();
                qt::LayoutMargins(row, 12, 0, 0, 0);
                std::string tip = it.tooltip;
                std::string range = RangeText(it);
                if (!range.empty()) tip += (tip.empty() ? "" : "\n") + range;
                tip += std::string(tip.empty() ? "" : "\n") + "Default: " + ValueText(it, it.def) + ((it.flags & MODTOOLS_SETTING_RESTART) ? ", needs a restart" : "");
                if (it.type == MODTOOLS_SETTING_BOOL)
                {
                    r->control = qt::CheckBox(it.label.c_str(), r->widget);
                    qt::BoxAddWidget(row, r->control, 1);
                }
                else
                {
                    void* label = qt::Label(Escape(it.label).c_str(), r->widget);
                    qt::SetWordWrap(label, true);
                    qt::SetToolTip(label, tip.c_str());
                    qt::BoxAddWidget(row, label, 1);
                    if (it.type == MODTOOLS_SETTING_CHOICE)
                    {
                        r->control = qt::ComboBox(r->widget);
                        for (auto& c : it.choices) qt::ComboAdd(r->control, c.second.c_str());
                        qt::PassWheelWhenUnfocused(r->control);     // scrolling the list must not change it
                    }
                    else
                    {
                        r->control = qt::LineEdit("", r->widget);
                        if (!range.empty()) qt::SetPlaceholder(r->control, range.c_str());
                        if (void* s = qt::Connect(r->control, qt::Signal::LineEditingFinished, EditFinished, r.get())) { pg.slots.push_back(s); r->signal = true; }
                    }
                    qt::SetMinimumSize(r->control, it.type == MODTOOLS_SETTING_TEXT ? 200 : 120, 0);
                    qt::BoxAddWidget(row, r->control);
                }
                qt::SetToolTip(r->control, tip.c_str());
                qt::SetLayout(r->widget, row);
                qt::BoxAddWidget(box, r->widget);
                SetControl(*r, it, ReadIni(pg, it));
                pg.headings.back().second.push_back(pg.rows.size());
                pg.rows.push_back(std::move(r));
            }
        }
        qt::BoxAddStretch(box);
        qt::BoxAddWidget(g_containerBox, pg.widget);
    }

    bool HasAdvanced(const Page& pg) { for (const Item& it : pg.items) if (it.flags & MODTOOLS_SETTING_ADVANCED) return true; return false; }

    void ApplyFilter(Page& pg)
    {
        std::vector<std::string> words;
        std::string s = Lower(g_searchShown);
        for (size_t a = 0; a < s.size();) { size_t b = s.find(' ', a); if (b == std::string::npos) b = s.size(); if (b > a) words.push_back(s.substr(a, b - a)); a = b + 1; }
        int shown = 0;
        for (auto& h : pg.headings)
        {
            bool any = false;
            for (size_t ri : h.second)
            {
                Row& r = *pg.rows[ri];
                const Item& it = pg.items[r.item];
                bool on = g_advancedShown || !(it.flags & MODTOOLS_SETTING_ADVANCED);
                std::string hay = Lower(it.label + " " + it.tooltip + " " + it.group + " " + it.section + " " + it.key);
                for (const std::string& w : words) if (hay.find(w) == std::string::npos) { on = false; break; }
                qt::SetVisible(r.widget, on);
                any |= on; shown += on ? 1 : 0;
            }
            qt::SetVisible(h.first, any);
        }
        qt::SetVisible(g_empty, shown == 0);
    }

    void ShowSelected()
    {
        Page* cur = Current(g_selected);
        for (auto& pg : g_pages) if (pg->widget && pg.get() != cur) qt::SetVisible(pg->widget, false);
        qt::SetVisible(g_panel, cur != nullptr);
        if (!cur) return;
        if (!cur->widget) BuildPage(*cur);
        qt::SetVisible(cur->widget, true);
        qt::SetVisible(g_advanced, HasAdvanced(*cur));
        ApplyFilter(*cur);
        qt::SetLabelText(g_status, StatusText(*cur).c_str());
    }

    void RestoreDefaults(Page& pg)
    {
        size_t changed = 0;
        for (const Item& it : pg.items) if (!SameValue(it, ReadIni(pg, it), it.def)) ++changed;
        if (!changed) { g_note = "Every setting is at its default."; return; }
        std::wstring q = Widen("Set " + std::to_string(changed) + " " + Shown(pg.p) + " setting(s) back to the default?");
        if (MessageBoxW(mt::MainWindow(), q.c_str(), L"MTPlugins", MB_YESNO | MB_ICONQUESTION) != IDYES) return;
        unsigned v = g_version;
        for (size_t i = 0; i < pg.items.size(); ++i)
        {
            std::string stored, why;
            Apply(pg, i, pg.items[i].def, stored, why);
            if (v != g_version) return;
            for (auto& r : pg.rows) if (r->item == i) SetControl(*r, pg.items[i], stored);
        }
        g_note = std::to_string(changed) + " setting(s) set back to the default.";
    }

    bool ParseChoices(const char* text, std::vector<std::pair<std::string, std::string>>& out)
    {
        std::string s = text ? text : "";
        for (size_t a = 0; a <= s.size();)
        {
            size_t b = s.find('|', a); if (b == std::string::npos) b = s.size();
            std::string part = s.substr(a, b - a);
            size_t eq = part.find('=');
            if (!part.empty()) out.push_back(eq == std::string::npos ? std::make_pair(part, part) : std::make_pair(part.substr(0, eq), part.substr(eq + 1)));
            a = b + 1;
        }
        return !out.empty();
    }

    void DropPage(size_t i)
    {
        Page& pg = *g_pages[i];
        for (void* s : pg.slots) qt::DisarmSlot(s);
        if (pg.widget && qt::Bound()) { qt::SetVisible(pg.widget, false); qt::DeleteLater(pg.widget); }
        AcquireSRWLockExclusive(&g_lock);
        g_pages.erase(g_pages.begin() + ptrdiff_t(i));
        ReleaseSRWLockExclusive(&g_lock);
        ++g_version;
    }

    void AddPage(std::unique_ptr<Page> pg)
    {
        AcquireSRWLockExclusive(&g_lock);
        g_pages.push_back(std::move(pg));
        ReleaseSRWLockExclusive(&g_lock);
    }

    // False = the list has a layout this host does not know.
    bool AddItems(Page& pg, const ModToolsSetting* list, size_t count)
    {
        const char* name = pg.p->name.c_str();
        const char* at = reinterpret_cast<const char*>(list);
        for (size_t i = 0; i < count; ++i)
        {
            const ModToolsSetting* s = reinterpret_cast<const ModToolsSetting*>(at);
            if (s->size < sizeof(ModToolsSetting)) { LOG("settings: %s entry %zu refused (size %u)", name, i, s->size); return false; }
            at += s->size;
            if (!s->section || !*s->section || !s->key || !*s->key || s->type < MODTOOLS_SETTING_BOOL || s->type > MODTOOLS_SETTING_TEXT)
            { LOG("settings: %s entry %zu skipped (section, key or type)", name, i); continue; }
            Item it;
            it.type = s->type; it.flags = s->flags; it.section = s->section; it.key = s->key;
            it.def = s->def ? s->def : ""; it.label = s->label && *s->label ? s->label : s->key;
            it.tooltip = s->tooltip ? s->tooltip : ""; it.group = s->group && *s->group ? s->group : "General";
            it.minimum = std::isfinite(s->minimum) ? s->minimum : 0; it.maximum = std::isfinite(s->maximum) ? s->maximum : 0;
            if (it.maximum < it.minimum) std::swap(it.minimum, it.maximum);
            if (it.type == MODTOOLS_SETTING_CHOICE && !ParseChoices(s->choices, it.choices)) { LOG("settings: %s [%s] %s has no choices", name, it.section.c_str(), it.key.c_str()); continue; }
            bool dup = false;
            for (const Item& o : pg.items) if (IEq(o.section, it.section) && IEq(o.key, it.key)) dup = true;
            if (dup) continue;
            pg.items.push_back(std::move(it));
        }
        for (Item& it : pg.items) it.start = ReadIni(pg, it);
        return true;
    }

    // ---- plugins not running here ----
    std::wstring ListPath(const ModToolsPlugin* p, int appId)
    {
        const wchar_t* key = settingsfile::AppKey(appId);
        return key && !p->dir.empty() ? p->dir + L"\\" + Widen(p->name) + L"." + key + L".settings" : L"";
    }

    // Reads the saved list of a plugin that is not running here, this program's own first. Kept while the file stays the same.
    void EnsureOffline(ModToolsPlugin* p)
    {
        size_t have = g_pages.size();
        for (size_t i = 0; i < g_pages.size(); ++i) if (g_pages[i]->p == p) have = i;
        if (p->state == ModToolsPlugin::Loaded || (have < g_pages.size() && !g_pages[have]->offline)) return;
        std::wstring path;
        WIN32_FILE_ATTRIBUTE_DATA fa{};
        for (int appId : { app::ApiId(), int(MODTOOLS_APP_RADIANT), int(MODTOOLS_APP_APE), int(MODTOOLS_APP_LAUNCHER) })
        {
            std::wstring at = ListPath(p, appId);
            if (!at.empty() && GetFileAttributesExW(at.c_str(), GetFileExInfoStandard, &fa)) { path = at; break; }
        }
        if (have < g_pages.size())
        {
            if (g_pages[have]->file == path && CompareFileTime(&g_pages[have]->stamp, &fa.ftLastWriteTime) == 0) return;
            DropPage(have);
        }
        std::string text;
        std::vector<settingsfile::Row> rows;
        if (path.empty() || !settingsfile::Read(path, text)) return;
        if (!settingsfile::Parse(text, rows)) { LOG("settings: the saved list of %s is not readable", p->name.c_str()); return; }
        std::vector<ModToolsSetting> list;
        for (const settingsfile::Row& r : rows)
        {
            ModToolsSetting s{};
            s.size = sizeof s; s.type = r.type; s.flags = r.flags; s.section = r.section.c_str(); s.key = r.key.c_str(); s.def = r.def.c_str();
            s.label = r.label.c_str(); s.tooltip = r.tooltip.c_str(); s.group = r.group.c_str(); s.choices = r.choices.c_str();
            s.minimum = r.minimum; s.maximum = r.maximum;
            list.push_back(s);
        }
        auto pg = std::make_unique<Page>();
        pg->p = p; pg->offline = true; pg->file = path; pg->stamp = fa.ftLastWriteTime;
        if (AddItems(*pg, list.data(), list.size()) && !pg->items.empty()) AddPage(std::move(pg));
    }
}

namespace settings
{
    int Register(ModToolsPlugin* p, const ModToolsSetting* list, size_t count)
    {
        if (!p || (count && !list) || count > settingsfile::kMaxRows) return 0;
        auto pg = std::make_unique<Page>();
        pg->p = p;
        if (!AddItems(*pg, list, count)) return 0;
        for (size_t i = 0; i < g_pages.size(); ++i) if (g_pages[i]->p == p) { DropPage(i); break; }
        int n = int(pg->items.size());
        if (n) AddPage(std::move(pg));
        LOG("settings: %s registered %d setting(s)", p->name.c_str(), n);
        // the other programs, and this one while the plugin is disabled, list its settings from this file
        std::wstring path = ListPath(p, app::ApiId());
        if (n && !path.empty() && !settingsfile::Write(path, settingsfile::Serialize(list, count)))
            LOG("settings: could not save the list of %s (error %lu)", p->name.c_str(), GetLastError());
        if (g_panel && g_selected == p) ShowSelected();
        return n;
    }

    void Loaded(ModToolsPlugin* p)
    {
        std::wstring path = ListPath(p, app::ApiId());
        if (!Current(p) && !path.empty()) DeleteFileW(path.c_str());
    }

    bool Has(ModToolsPlugin* p)
    {
        if (!p) return false;
        EnsureOffline(p);
        return Current(p) != nullptr;
    }

    bool Default(ModToolsPlugin* p, const char* section, const char* key, std::string& out)
    {
        if (!section || !key) return false;
        bool found = false;
        AcquireSRWLockShared(&g_lock);
        for (auto& pg : g_pages)
        {
            if (pg->p != p || pg->offline) continue;
            for (const Item& it : pg->items)
                if (_stricmp(it.section.c_str(), section) == 0 && _stricmp(it.key.c_str(), key) == 0) { out = it.def; found = true; break; }
            break;
        }
        ReleaseSRWLockShared(&g_lock);
        return found;
    }

    void Forget(ModToolsPlugin* p)
    {
        for (size_t i = 0; i < g_pages.size(); ++i) if (g_pages[i]->p == p) { DropPage(i); break; }
        if (g_panel && g_selected == p) ShowSelected();
    }

    void* BuildPanel(void* parent)
    {
        if (!qt::PanelBound()) return nullptr;
        g_panel = qt::Widget(parent);
        void* box = qt::VBox(g_panel);
        qt::LayoutMargins(box, 0, 0, 0, 0);
        qt::LayoutSpacing(box, 4);
        void* top = qt::HBox();
        g_search = qt::LineEdit("", g_panel);
        qt::SetObjectName(g_search, "PluginsSettingsSearch");
        qt::SetPlaceholder(g_search, "Search settings");
        g_advanced = qt::CheckBox("Show advanced", g_panel);
        qt::SetObjectName(g_advanced, "PluginsSettingsAdvanced");
        qt::SetToolTip(g_advanced, "Also list settings meant for testing and troubleshooting");
        qt::BoxAddWidget(top, g_search, 1);
        qt::BoxAddWidget(top, g_advanced);
        qt::BoxAddLayout(box, top);
        g_container = qt::Widget(nullptr);
        g_containerBox = qt::VBox(g_container);
        qt::LayoutMargins(g_containerBox, 0, 0, 0, 0);
        g_empty = qt::Label("No setting matches.", g_container);
        qt::BoxAddWidget(g_containerBox, g_empty);
        void* scroll = qt::ScrollArea(g_container, g_panel);
        qt::SetObjectName(scroll, "PluginsSettings");
        qt::BoxAddWidget(box, scroll, 1);
        g_status = qt::Label("", g_panel);
        qt::SetWordWrap(g_status, true);
        qt::BoxAddWidget(box, g_status);
        void* buttons = qt::HBox();
        g_btnReset = qt::PushButton("Restore defaults", g_panel);
        qt::NoAutoDefault(g_btnReset);
        qt::SetToolTip(g_btnReset, "Set every setting of the selected plugin back to its default");
        g_btnFile = qt::PushButton("Edit settings file", g_panel);
        qt::NoAutoDefault(g_btnFile);
        qt::SetToolTip(g_btnFile, "Open the plugin's .ini file, which also holds settings not listed here");
        qt::Connect(g_btnReset, qt::Signal::ButtonClicked, ClickThunk, g_btnReset);
        qt::Connect(g_btnFile, qt::Signal::ButtonClicked, ClickThunk, g_btnFile);
        qt::BoxAddWidget(buttons, g_btnReset);
        qt::BoxAddWidget(buttons, g_btnFile);
        qt::BoxAddStretch(buttons);
        qt::BoxAddLayout(box, buttons);
        qt::SetVisible(g_panel, false);
        return g_panel;
    }

    void Select(ModToolsPlugin* p)
    {
        if (!g_panel) return;
        if (p != g_selected) g_note.clear();
        g_selected = p;
        ShowSelected();
    }

    void Tick()
    {
        static bool busy = false;     // the Restore defaults question pumps messages
        if (!g_panel || !g_selected || busy) return;
        struct Busy { Busy() { busy = true; } ~Busy() { busy = false; } } guard;
        Page* pg = Current(g_selected);
        if (!pg || !pg->widget) { if (qt::IsVisible(g_panel)) ShowSelected(); return; }
        unsigned v = g_version;
        if (void* w = g_pendingClick)
        {
            g_pendingClick = nullptr;
            if (w == g_btnReset) RestoreDefaults(*pg);
            else if (w == g_btnFile) ShellExecuteW(nullptr, L"open", pg->p->iniPath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            if (v != g_version) return;
            qt::SetLabelText(g_status, StatusText(*pg).c_str());
        }
        std::string search = qt::EditText(g_search);
        bool adv = qt::IsChecked(g_advanced);
        if (search != g_searchShown || adv != g_advancedShown) { g_searchShown = search; g_advancedShown = adv; ApplyFilter(*pg); }
        bool resync = ++g_ticks % 5 == 0;     // values changed elsewhere (Preferences, commands, the file)
        uint64_t now = GetTickCount64();
        bool changed = false;
        for (auto& rp : pg->rows)
        {
            Row& r = *rp;
            Item& it = pg->items[r.item];
            std::string val = ControlValue(r, it);
            bool edit = it.type != MODTOOLS_SETTING_BOOL && it.type != MODTOOLS_SETTING_CHOICE;
            if (edit && val != r.shown)
            {
                if (val != r.typed) { r.typed = val; r.typedAt = now; }
                bool done = r.editDone || (!r.signal && now - r.typedAt > 1500);
                if (!done) continue;
            }
            r.editDone = false;
            if (val != r.shown)
            {
                std::string stored, why;
                if (!Apply(*pg, r.item, val, stored, why)) { g_note = it.label + ": " + why; SetControl(r, it, r.shown); changed = true; continue; }
                if (v != g_version) return;
                SetControl(r, it, stored);
                changed = true;
            }
            else if (resync)
            {
                std::string disk = ReadIni(*pg, it);
                if (disk != r.shown) SetControl(r, it, disk);
            }
        }
        if (changed) qt::SetLabelText(g_status, StatusText(*pg).c_str());
    }

    // settings | settings <Name> [list|show|get <section>.<key>|set <section>.<key> <value>|reset <section>.<key>|all]
    std::string Command(const std::string& rest)
    {
        if (rest.empty())
        {
            std::string out;
            for (ModToolsPlugin* p : plugins::All())
                if (Has(p)) out += p->name + ": " + std::to_string(Current(p)->items.size()) + " setting(s)" + (p->state == ModToolsPlugin::Loaded ? "" : ", not running here") + "\n";
            return out.empty() ? "no plugin registered settings" : out;
        }
        size_t sp = rest.find(' ');
        std::string name = rest.substr(0, sp), args = sp == std::string::npos ? "" : Trim(rest.substr(sp + 1));
        ModToolsPlugin* p = plugins::Find(name);
        Page* pg = Has(p) ? Current(p) : nullptr;
        if (!pg) return "no settings for '" + name + "'";
        sp = args.find(' ');
        std::string verb = args.substr(0, sp), tail = sp == std::string::npos ? "" : Trim(args.substr(sp + 1));
        if (verb.empty() || verb == "show") { pluginmgr::ShowPlugin(p->name); return "shown"; }
        if (verb == "list")
        {
            static const char* types[] = { "bool", "int", "number", "choice", "text" };
            std::string out;
            for (const Item& it : pg->items)
                out += "[" + it.section + "] " + it.key + " = " + ReadIni(*pg, it) + "  (default " + it.def + ", " + types[it.type] +
                       ((it.flags & MODTOOLS_SETTING_RESTART) ? ", restart" : "") + ((it.flags & MODTOOLS_SETTING_ADVANCED) ? ", advanced" : "") +
                       (it.restart ? ", waiting for restart" : "") + ") " + it.group + " / " + it.label + "\n";
            return out;
        }
        sp = tail.find(' ');
        std::string id = tail.substr(0, sp), value = sp == std::string::npos ? "" : Trim(tail.substr(sp + 1));
        if (verb == "reset" && id == "all")
        {
            unsigned v = g_version; int n = 0;
            for (size_t i = 0; i < pg->items.size(); ++i)
            {
                std::string stored, why;
                if (SameValue(pg->items[i], ReadIni(*pg, pg->items[i]), pg->items[i].def)) continue;
                Apply(*pg, i, pg->items[i].def, stored, why); ++n;
                if (v != g_version) return "plugin unloaded";
            }
            for (auto& r : pg->rows) SetControl(*r, pg->items[r->item], ReadIni(*pg, pg->items[r->item]));
            return std::to_string(n) + " reset";
        }
        size_t dot = id.find('.');
        if (dot == std::string::npos) return "expected <section>.<key>";
        size_t index = pg->items.size();
        for (size_t i = 0; i < pg->items.size(); ++i) if (IEq(pg->items[i].section, id.substr(0, dot)) && IEq(pg->items[i].key, id.substr(dot + 1))) index = i;
        if (index == pg->items.size()) return "no setting " + id;
        if (verb == "get") return ReadIni(*pg, pg->items[index]);
        if (verb != "set" && verb != "reset") return "unknown settings command '" + verb + "'";
        std::string stored, why;
        unsigned v = g_version;
        if (!Apply(*pg, index, verb == "reset" ? pg->items[index].def : value, stored, why)) return id + " " + why;
        if (v != g_version) return id + " = " + stored + " (plugin unloaded)";
        Item& it = pg->items[index];
        for (auto& r : pg->rows) if (r->item == index) SetControl(*r, it, stored);
        if (g_panel && g_selected == p && pg->widget) qt::SetLabelText(g_status, StatusText(*pg).c_str());
        return id + " = " + stored + (it.restart ? " (restart to apply)" : p->state != ModToolsPlugin::Loaded ? " (saved: " + WhenText(p) + ")" : "");
    }
}
