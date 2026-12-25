// File > New Map templates. The New Map handler opens a picker: Radiant's empty map or a template .map from
// rex\templates (the launcher's templates, packs add their own there) and [newmap] extra_dirs.
// A template loads from a temp copy and the map is renamed unnamed.map, so Save asks for a name.
#include "modtools_plugin.hpp"
#include "newmap.h"
#include <windows.h>
#include <shlobj.h>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <string>
#include <vector>

namespace br::newmap
{
namespace
{
    // IDA addresses (no ASLR), resolved through host->RadiantAddress
    const uintptr_t kNewMapHandler = 0x14064F900;   // File > New Map slot: bookmarks, PrepareForMapLoad, Map_New
    const uintptr_t kPrepareForMapLoad = 0x140D35340;   // char (): save prompt, leaves prefabs, 0 = cancelled
    const uintptr_t kCurrentMapName = 0x14521ED20;   // char[]: path of the open map, "unnamed.map" when none
    const uintptr_t kMarkModified = 0x140D33610;   // void (): unsaved-changes flag on, title "<map name> *"

    using HandlerFn = void (*)(void*);
    using PrepareFn = char (*)();
    using MarkFn = void (*)();

    struct Template
    {
        std::string label;
        std::wstring path;
        std::wstring mapSource;   // the template's own map_source (prefabs copied from it), empty for extra_dirs
    };

    HandlerFn g_orig = nullptr;
    PrepareFn g_prepare = nullptr;
    MarkFn g_markModified = nullptr;
    char* g_mapName = nullptr;
    void* g_arg = nullptr;
    bool g_enabled = true;   // [newmap] templates
    std::vector<Template> g_templates;

    void* g_dlg = nullptr;
    void* g_list = nullptr;
    void* g_pathLabel = nullptr;
    void* g_create = nullptr;
    void* g_cancel = nullptr;

    std::string Utf8(const std::wstring& w)
    {
        if (w.empty()) return std::string();
        int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), int(w.size()), nullptr, 0, nullptr, nullptr);
        std::string s(n > 0 ? n : 0, '\0');
        if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), int(w.size()), &s[0], n, nullptr, nullptr);
        return s;
    }
    std::wstring Wide(const std::string& s)
    {
        if (s.empty()) return std::wstring();
        int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), int(s.size()), nullptr, 0);
        std::wstring w(n > 0 ? n : 0, L'\0');
        if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), int(s.size()), &w[0], n);
        return w;
    }

    // <root>: the folder above bin\Radiant_modtools.exe
    std::wstring RootDir()
    {
        wchar_t exe[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring p = exe;
        for (int i = 0; i < 2; ++i) { size_t s = p.find_last_of(L"\\/"); if (s == std::wstring::npos) return L"."; p.resize(s); }
        return p;
    }

    bool IsDir(const std::wstring& p) { DWORD a = GetFileAttributesW(p.c_str()); return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY); }
    bool IsMapFile(const wchar_t* name) { size_t n = wcslen(name); return n > 4 && _wcsicmp(name + n - 4, L".map") == 0; }

    // .map files under dir; folders starting with '_' (_prefabs, _props) hold prefabs, not templates
    void FindMaps(const std::wstring& dir, const std::wstring& rel, int depth, std::vector<std::wstring>& out)
    {
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) return;
        do
        {
            const wchar_t* n = fd.cFileName;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            {
                if (n[0] == L'.' || n[0] == L'_' || depth >= 4) continue;
                FindMaps(dir + L"\\" + n, rel.empty() ? n : rel + L"\\" + n, depth + 1, out);
            }
            else if (IsMapFile(n)) out.push_back(rel.empty() ? n : rel + L"\\" + n);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }

    std::wstring Stem(const std::wstring& rel)
    {
        size_t s = rel.find_last_of(L"\\/");
        std::wstring f = s == std::wstring::npos ? rel : rel.substr(s + 1);
        return f.size() > 4 ? f.substr(0, f.size() - 4) : f;
    }

    std::vector<Template> Scan()
    {
        std::vector<Template> out;
        const std::wstring root = RootDir();
        const std::wstring base = root + L"\\rex\\templates";
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((base + L"\\*").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE)
        {
            do
            {
                if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == L'.') continue;
                const std::wstring ms = base + L"\\" + fd.cFileName + L"\\map_source";
                std::vector<std::wstring> maps;
                FindMaps(ms, L"", 0, maps);
                std::sort(maps.begin(), maps.end());
                for (const std::wstring& m : maps)
                {
                    std::string label = Utf8(fd.cFileName);
                    if (maps.size() > 1) label += " (" + Utf8(m.substr(0, m.size() - 4)) + ")";
                    out.push_back({ label, ms + L"\\" + m, ms });
                }
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
        std::sort(out.begin(), out.end(), [](const Template& a, const Template& b) { return _stricmp(a.label.c_str(), b.label.c_str()) < 0; });

        // [newmap] extra_dirs: folders of template maps, semicolon separated, relative to <root> or absolute
        const std::string extra = rp::ConfigGet("newmap", "extra_dirs", "");
        size_t pos = 0;
        while (pos <= extra.size())
        {
            size_t end = extra.find(';', pos);
            if (end == std::string::npos) end = extra.size();
            std::string d = extra.substr(pos, end - pos);
            pos = end + 1;
            while (!d.empty() && (d.back() == ' ' || d.back() == '\\' || d.back() == '/')) d.pop_back();
            while (!d.empty() && d.front() == ' ') d.erase(d.begin());
            if (d.empty()) continue;
            std::wstring dir = Wide(d);
            if (!(dir.size() > 1 && (dir[1] == L':' || (dir[0] == L'\\' && dir[1] == L'\\')))) dir = root + L"\\" + dir;
            std::vector<std::wstring> maps;
            FindMaps(dir, L"", 0, maps);
            std::sort(maps.begin(), maps.end());
            for (const std::wstring& m : maps) out.push_back({ Utf8(Stem(m)), dir + L"\\" + m, L"" });
        }
        return out;
    }

    // Prefab folders a template ships (map_source\_prefabs and the like) go to <root>\map_source where missing, like the launcher's copy.
    int CopyMissing(const std::wstring& src, const std::wstring& dst, int depth)
    {
        int copied = 0;
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((src + L"\\*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) return 0;
        do
        {
            const wchar_t* n = fd.cFileName;
            if (n[0] == L'.') continue;
            const std::wstring s = src + L"\\" + n, d = dst + L"\\" + n;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            {
                if (depth == 0 && n[0] != L'_') continue;   // only the top-level _ folders
                if (depth < 12) copied += CopyMissing(s, d, depth + 1);
            }
            else if (depth > 0 && GetFileAttributesW(d.c_str()) == INVALID_FILE_ATTRIBUTES)
            {
                SHCreateDirectoryExW(nullptr, dst.c_str(), nullptr);
                if (CopyFileW(s.c_str(), d.c_str(), TRUE)) ++copied;
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
        return copied;
    }

    std::wstring TempDir()
    {
        wchar_t t[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, t);
        std::wstring d = std::wstring(t) + L"RadiantPlus_newmap";
        CreateDirectoryW(d.c_str(), nullptr);
        // the previous copy and the .bak Map_LoadFile writes beside it
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((d + L"\\*").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE)
        {
            do
            {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                const std::wstring f = d + L"\\" + fd.cFileName;
                SetFileAttributesW(f.c_str(), FILE_ATTRIBUTE_NORMAL);
                DeleteFileW(f.c_str());
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
        return d;
    }

    bool MouseHeld() { return ((GetAsyncKeyState(VK_LBUTTON) | GetAsyncKeyState(VK_RBUTTON) | GetAsyncKeyState(VK_MBUTTON)) & 0x8000) != 0; }

    // ---- create the map ----

    std::string LoadTemplate(const Template& t)
    {
        if (GetFileAttributesW(t.path.c_str()) == INVALID_FILE_ATTRIBUTES) return "template not found: " + Utf8(t.path);
        if (!g_prepare()) return "cancelled";
        int copied = 0;
        if (!t.mapSource.empty()) copied = CopyMissing(t.mapSource, RootDir() + L"\\map_source", 0);

        // a copy: Map_LoadFile writes a .bak beside the file and may offer an autosave of the same name in its place
        std::wstring safe;
        for (wchar_t c : Wide(t.label)) safe += iswalnum(c) ? c : L'_';
        const std::wstring temp = TempDir() + L"\\newmap_" + safe + L".map";
        if (!CopyFileW(t.path.c_str(), temp.c_str(), FALSE)) return "could not copy the template to " + Utf8(temp);
        SetFileAttributesW(temp.c_str(), FILE_ATTRIBUTE_NORMAL);

        if (!rp::host->ReloadMap(rp::self, temp.c_str(), 0)) return "Radiant refused the load (inside a prefab or another load running)";
        memcpy(g_mapName, "unnamed.map", 12);
        g_markModified();   // title "unnamed.map *", closing asks to save
        rp::Log("newmap: new map from template '%s' (%s)%s", t.label.c_str(), Utf8(t.path).c_str(),
                copied ? (", " + std::to_string(copied) + " prefab files copied to map_source").c_str() : "");
        return "ok";
    }

    // choice: 0 = empty map, n = template n-1
    void Run(int choice, int tries)
    {
        if (MouseHeld() && tries < 200)
        {
            // a load under a held button loses the release, wait for it
            rp::host->PostToMainThread(rp::self, [](void* u) { const intptr_t v = reinterpret_cast<intptr_t>(u); Run(int(v & 0xFFFF), int(v >> 16) + 1); },
                                       reinterpret_cast<void*>(intptr_t(choice) | (intptr_t(tries) << 16)));
            return;
        }
        if (choice <= 0 || choice > int(g_templates.size())) { g_orig(g_arg); return; }
        const std::string r = LoadTemplate(g_templates[choice - 1]);
        if (r != "ok" && r != "cancelled")
        {
            rp::Log("newmap: %s", r.c_str());
            MessageBoxA(static_cast<HWND>(rp::host->MainWindow(rp::self)), ("New Map: " + r).c_str(), "Radiant+", MB_OK | MB_ICONWARNING);
        }
    }

    void PostRun(int choice) { rp::host->PostToMainThread(rp::self, [](void* u) { Run(int(reinterpret_cast<intptr_t>(u)), 0); }, reinterpret_cast<void*>(intptr_t(choice))); }

    // ---- the picker ----

    std::string RowPath(int row)
    {
        if (row <= 0) return "Radiant's own new map: an empty worldspawn.";
        if (row > int(g_templates.size())) return "";
        return Utf8(g_templates[row - 1].path);
    }

    void OnRow(void*, int row) { if (g_pathLabel) rp::host->ui->SetLabelText(g_pathLabel, RowPath(row).c_str()); }

    void OnCreate(void*)
    {
        const auto* ui = rp::host->ui;
        int row = ui->ListCurrentRow(g_list);
        if (row < 0) row = 0;
        ui->SetVisible(g_dlg, 0);
        rp::ConfigSet("newmap", "last", row == 0 ? std::string("empty") : Utf8(g_templates[row - 1].path));
        PostRun(row);
    }

    void OnCancel(void*) { rp::host->ui->SetVisible(g_dlg, 0); }

    bool ShowPicker()
    {
        const auto* ui = rp::host->ui;
        if (!ui || !rp::Has(&rp::host->CreateDialogWindow) || !rp::Has(&rp::host->OnChanged)) return false;
        if (!g_dlg)
        {
            void* content = ui->Widget(nullptr);
            void* box = ui->VBox(nullptr);
            ui->LayoutMargins(box, 10, 10, 10, 10);
            ui->LayoutSpacing(box, 8);
            ui->BoxAddWidget(box, ui->Label("Start the new map from:", content), 0);
            g_list = ui->ListWidget(content);
            ui->SetMinimumSize(g_list, 360, 180);
            ui->BoxAddWidget(box, g_list, 1);
            g_pathLabel = ui->Label("", content);
            ui->SetWordWrap(g_pathLabel, 1);
            ui->BoxAddWidget(box, g_pathLabel, 0);
            void* row = ui->HBox();
            g_create = ui->PushButton("Create", content);
            g_cancel = ui->PushButton("Cancel", content);
            ui->BoxAddStretch(row, 1);
            ui->BoxAddWidget(row, g_create, 0);
            ui->BoxAddWidget(row, g_cancel, 0);
            ui->BoxAddLayout(box, row, 0);
            ui->SetLayout(content, box);
            g_dlg = rp::host->CreateDialogWindow(rp::self, "New Map", content, 480, 340);
            if (!g_dlg) return false;
            rp::host->OnChanged(rp::self, g_list, OnRow, nullptr);
            rp::host->OnClicked(rp::self, g_create, OnCreate, nullptr);
            rp::host->OnClicked(rp::self, g_cancel, OnCancel, nullptr);
        }
        ui->ListClear(g_list);
        ui->ListAdd(g_list, "Empty map");
        for (const Template& t : g_templates) ui->ListAdd(g_list, t.label.c_str());
        if (rp::HasUi(&ui->ListSetItemToolTip))
            for (size_t i = 0; i < g_templates.size(); ++i) ui->ListSetItemToolTip(g_list, int(i + 1), Utf8(g_templates[i].path).c_str());
        const std::string last = rp::ConfigGet("newmap", "last", "");
        int sel = 0;
        for (size_t i = 0; i < g_templates.size(); ++i) if (_stricmp(Utf8(g_templates[i].path).c_str(), last.c_str()) == 0) sel = int(i + 1);
        ui->ListSetCurrentRow(g_list, sel);
        OnRow(nullptr, sel);
        ui->SetVisible(g_dlg, 1);
        ui->SetFocus(g_list);
        return true;
    }

    void hk_NewMap(void* arg)
    {
        g_arg = arg;
        if (!g_enabled) { g_orig(arg); return; }
        g_templates = Scan();
        // no templates installed: Radiant's own New Map, no list
        if (g_templates.empty() || !ShowPicker()) g_orig(arg);
    }
}

void Setup()
{
    g_enabled = rp::ConfigGetBool("newmap", "templates", true);
    void* handler = rp::host->RadiantAddress(rp::self, kNewMapHandler);
    g_prepare = reinterpret_cast<PrepareFn>(rp::host->RadiantAddress(rp::self, kPrepareForMapLoad));
    g_mapName = static_cast<char*>(rp::host->RadiantAddress(rp::self, kCurrentMapName));
    g_markModified = reinterpret_cast<MarkFn>(rp::host->RadiantAddress(rp::self, kMarkModified));
    if (handler && g_prepare && g_mapName && g_markModified && rp::Has(&rp::host->ReloadMap)
        && !rp::host->Detour(rp::self, handler, reinterpret_cast<void*>(&hk_NewMap), reinterpret_cast<void**>(&g_orig)))
        g_orig = nullptr;
    rp::Log("newmap: New Map templates %s, detour %s", g_enabled ? "on" : "off ([newmap] templates=0)", g_orig ? "ok" : "FAILED");
}

bool Command(const std::string& command, std::string& reply)
{
    if (command.compare(0, 6, "newmap") != 0 || (command.size() > 6 && command[6] != ' ')) return false;
    const std::string arg = command.size() > 7 ? command.substr(7) : std::string();
    if (arg == "on" || arg == "off")
    {
        g_enabled = arg == "on";
        rp::ConfigSet("newmap", "templates", g_enabled ? "1" : "0");
    }
    else if (arg == "show")
    {
        g_templates = Scan();
        reply = ShowPicker() ? "newmap: picker shown\n" : "newmap: no picker (host UI missing)\n";
        return true;
    }
    else if (arg.compare(0, 4, "pick") == 0)
    {
        if (!g_orig) { reply = "newmap: detour not installed\n"; return true; }
        g_templates = Scan();
        const int n = atoi(arg.c_str() + 4);
        if (n < 0 || n > int(g_templates.size())) { reply = "newmap: no such row\n"; return true; }
        PostRun(n);
        reply = "newmap: creating from " + (n == 0 ? std::string("Empty map") : g_templates[n - 1].label) + "\n";
        return true;
    }
    else if (!arg.empty() && arg != "list")
    {
        reply = "newmap [on|off|list|show|pick <row>]: File > New Map templates (pick 0 = empty map)\n";
        return true;
    }
    const std::vector<Template> t = Scan();
    reply = std::string("newmap: templates ") + (g_enabled ? "on" : "off") + ", detour " + (g_orig ? "ok" : "FAILED") + ", " + std::to_string(t.size()) + " found\n";
    reply += "  0  Empty map\n";
    for (size_t i = 0; i < t.size(); ++i) reply += "  " + std::to_string(i + 1) + "  " + t[i].label + "  " + Utf8(t[i].path) + "\n";
    return true;
}
}
