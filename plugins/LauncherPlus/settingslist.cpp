// Launcher+ settings on the host's Settings panel.
#include "settingslist.h"
#include "settingstable.h"

namespace settingslist
{
namespace
{
    using settingstable::Entry; using settingstable::kOnVerifyOff; using settingstable::kRead;
    constexpr int B = MODTOOLS_SETTING_BOOL, I = MODTOOLS_SETTING_INT, C = MODTOOLS_SETTING_CHOICE;
    constexpr uint32_t A = MODTOOLS_SETTING_ADVANCED;

    const Entry kList[] = {
        { B, "launcherplus", "enabled", "1", "Use BetterBuild for builds", "Off = every step runs the stock tools, whatever is set below", "Builds", 0, 0, 0, nullptr, kRead },
        { B, "compile", "enabled", "1", "Compile with BetterBuild", "Same as the switch in the Launcher+ menu", "Builds", 0, 0, 0, nullptr, kRead },
        { B, "linker", "enabled", "1", "Link with BetterBuild", "Same as the switch in the Launcher+ menu", "Builds", 0, 0, 0, nullptr, kRead },
        { B, "light", "enabled", "1", "Light with BetterBuild", "Same as the switch in the Launcher+ menu", "Builds", 0, 0, 0, nullptr, kRead },
        { B, "compile", "smart_onlyents", "1", "Only entities when only entities changed", "A map whose brushes did not change since the last compile gets the fast entity-only compile", "Compile", 0, 0, 0, nullptr, kRead },
        { C, "compile", "skip_unchanged", "1", "Skip a compile when nothing changed", nullptr, "Compile", 0, 0, 0, kOnVerifyOff, kRead },
        { C, "compile", "nav_beside", "1", "Build the nav mesh beside the compile", "A second compiler process does it on larger maps while enough memory is free", "Compile", 0, 0, 0, kOnVerifyOff, kRead },
        { B, "compile", "timing", "0", "Show the time of each compile stage", "Adds -timing, the times show in the launcher console", "Compile", 0, 0, 0, nullptr, kRead },
        { B, "compile", "prefer_performance", "1", "Higher priority while compiling", nullptr, "Compile", A, 0, 0, nullptr, kRead },
        { B, "compile", "patches", "1", "In-process speedups", "Off = the stock compile code", "Compile", A, 0, 0, nullptr, kRead },
        { C, "linker", "skip_unchanged", "1", "Skip a link when nothing changed", nullptr, "Link", 0, 0, 0, kOnVerifyOff, kRead },
        { B, "linker", "skip_localized", "1", "Keep the language fastfile when unchanged", "zone\\en_<map>.ff is kept when its inputs did not change", "Link", 0, 0, 0, nullptr, kRead },
        { B, "linker", "skip_sound_convert", "1", "Skip the sound converter when unchanged", nullptr, "Link", 0, 0, 0, nullptr, kRead },
        { B, "linker", "compact_xpak", "1", "Rebuild an oversized xpak", "The linker only ever adds to zone\\<map>.xpak. At 3 times its fresh size it is deleted and written new", "Link", 0, 0, 0, nullptr, kRead },
        { B, "linker", "autolod_fixes", "1", "Auto LOD fixes", "Models over the 220,000-face limit and models with zero or NaN normals get their LODs too", "Link", 0, 0, 0, nullptr, kRead },
        { I, "linker", "autolod_budget_mb", "0", "Memory for over-limit auto LODs (MB)", "0 = 40 % of the installed RAM", "Link", A, 0, 1048576, nullptr, kRead },
        { B, "linker", "prefer_performance", "1", "Higher priority while linking", nullptr, "Link", A, 0, 0, nullptr, kRead },
        { B, "linker", "patches", "1", "In-process speedups", "Off = the stock linker code", "Link", A, 0, 0, nullptr, kRead },
        { C, "light", "adaptive", "", "Adaptive sampling", "Probe sampling level for the Light step", "Light", 0, 0, 0, "=Same as Radiant+|map=Each probe's own key|low=At least Low|medium=At least Medium|high=At least High", kRead },
        { C, "light", "cone", "", "Cone correction", "Removes the brightness bias of the lower qualities", "Light", 0, 0, 0, "=Same as Radiant+|1=On|0=Off", kRead },
        { B, "light", "ahead", "1", "Load the map while compiling", "With Compile and Light both ticked, the Light step's Radiant loads the map beside the compile", "Light", 0, 0, 0, nullptr, kRead },
        { C, "light", "trace_cache", "1", "Traced-hit cache", "A rebake with unchanged geometry skips the probe traces", "Light", 0, 0, 0, kOnVerifyOff, kRead },
        { I, "light", "trace_cache_mb", "4096", "Traced-hit cache size cap (MB)", nullptr, "Light", A, 0, 1048576, nullptr, kRead },
        { B, "light", "patches", "1", "In-process speedups", "Off = the stock bake code", "Light", A, 0, 0, nullptr, kRead },
        { C, "discord", "mode", "tool", "Discord presence", nullptr, "Discord", 0, 0, 0, "off=Off|tool=Which tool is open|detail=Also the map, asset or build step", "discord %v" },
    };
}

void Register() { settingstable::Register(kList); }

int Changed(const char* section, const char* key, const char* value, const char* (*command)(const char*))
{
    return settingstable::Changed(kList, section, key, value, command);
}
}
