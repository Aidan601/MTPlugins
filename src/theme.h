#pragma once
#include "../sdk/modtools_plugin.h"

// The colors of the look in effect: the "palette:" line of the applied theme sheet, else Qt's palette of the main window.
namespace theme
{
    bool Colors(ModToolsThemeColors& out);      // main thread, leaves out.size alone
}
