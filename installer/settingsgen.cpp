// Writes the settings lists Setup installs, so another program can show a plugin's settings before that plugin ran once.
// Usage: settingsgen.exe <plugins folder>. The bytes equal what the host saves when the plugin loads.
#define MODTOOLS_PLUGIN_IMPL
#include "../src/settingsfile.h"
#include "modtools_plugin.hpp"
#include "../plugins/RadiantPlus/settingslist.cpp"
#include "../plugins/APEPlus/settingslist.cpp"
#include "../plugins/LauncherPlus/settingslist.cpp"

namespace
{
    std::string g_text; size_t g_count = 0;
    int TakeList(ModToolsPlugin*, const ModToolsSetting* list, size_t count) { g_text = settingsfile::Serialize(list, count); g_count = count; return int(count); }
    int NoWindow(ModToolsPlugin*) { return 0; }

    struct Source { const wchar_t* name; int app; void (*add)(); };
    const Source kSources[] = { { L"RadiantPlus", MODTOOLS_APP_RADIANT, br::settingslist::Register }, { L"APEPlus", MODTOOLS_APP_APE, ba::settingslist::Register },
                                { L"LauncherPlus", MODTOOLS_APP_LAUNCHER, settingslist::Register } };
}

int wmain(int argc, wchar_t** argv)
{
    if (argc != 2) { printf("usage: settingsgen.exe <plugins folder>\n"); return 2; }
    static ModToolsHostApi host{};
    host.size = sizeof host; host.RegisterSettings = TakeList; host.ShowSettings = NoWindow;
    rp::Bind(nullptr, &host);
    for (const Source& s : kSources)
    {
        g_text.clear(); g_count = 0;
        s.add();
        std::vector<settingsfile::Row> back;
        if (!g_count || !settingsfile::Parse(g_text, back) || back.size() != g_count) { printf("settingsgen: %ls: bad list\n", s.name); return 1; }
        std::wstring path = std::wstring(argv[1]) + L"\\" + s.name + L"\\" + s.name + L"." + settingsfile::AppKey(s.app) + L".settings";
        if (!settingsfile::Write(path, g_text)) { printf("settingsgen: could not write %ls (error %lu)\n", path.c_str(), GetLastError()); return 1; }
        printf("settingsgen: %ls, %zu settings\n", s.name, g_count);
    }
    return 0;
}
