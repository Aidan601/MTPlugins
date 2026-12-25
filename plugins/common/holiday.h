#pragma once
#include "../../sdk/modtools_plugin.hpp"

// The host's December look as a preference: one check box, there only in December.
namespace holiday
{
    constexpr const char* kLabel = "Holiday icons and snow";
    constexpr const char* kTip = "Program and shortcut icons, the MTPlugins logo and snow in What's new and About, in Radiant, APE and the Mod Tools Launcher. Goes away by itself in January.";

    inline int g_shown = -1;   // what the box showed when its dialog opened

    // for a new dialog: 1 or 0, -1 = no box (not December, or an older host)
    inline int Get()
    {
        const char* r = rp::host->Command ? rp::host->Command(rp::self, "MTPlugins", "holiday") : nullptr;
        return g_shown = r && *r ? *r == '1' : -1;
    }
    // OK or Apply: a box left alone keeps what another window set meanwhile
    inline void Set(bool on)
    {
        if (int(on) == g_shown) return;
        g_shown = on;
        rp::host->Command(rp::self, "MTPlugins", on ? "holiday 1" : "holiday 0");
    }
}
