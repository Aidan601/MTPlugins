#pragma once
#include <string>
#include "../sdk/modtools_plugin.h"

// Plugin settings (RegisterSettings) and their panel in the Plugins window. Main thread unless noted.
namespace settings
{
    int   Register(ModToolsPlugin* p, const ModToolsSetting* list, size_t count);
    void  Loaded(ModToolsPlugin* p);      // a load finished: drops the saved list of a plugin that lists nothing any more
    bool  Has(ModToolsPlugin* p);         // running here, or known from the list it saved
    bool  Default(ModToolsPlugin* p, const char* section, const char* key, std::string& out);   // any thread
    void* BuildPanel(void* parent);       // once, by the Plugins window
    void  Select(ModToolsPlugin* p);      // the plugin the panel shows, null = none
    void  Tick();                         // while the Plugins window is shown
    void  Forget(ModToolsPlugin* p);      // unload
    std::string Command(const std::string& rest);
}
