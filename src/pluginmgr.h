#pragma once
#include <string>

// The "Plugins" window, menu and Ctrl+Shift+P. Also starts the plugin registry once the main window
// exists. Main thread only. Size and position: host ini [window] plugins_window.
namespace pluginmgr
{
    void Tick();       // from the idle tick: create the pane when the dock is ready, then keep it current
    void Show();
    void Toggle();
    void ShowTab(const std::string& tab);       // "installed" or "browse" (command channel, tests)
    int  Search(const std::string& text);       // sets the search box and shows the window, returns the rows shown (-1 = no window)
    void ShowPlugin(const std::string& name);   // Installed tab, search cleared, that plugin selected (its settings shown)
    bool Visible();
    void Shutdown();
}
