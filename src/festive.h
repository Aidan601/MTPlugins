#pragma once
#include <string>

// The December look: program and shortcut icons, the logo in What's new and About, falling snow. One switch for all three programs
// ([holiday] enabled in RadiantPlugins.ini). Pictures: tools/festive.py.
namespace festive
{
    bool December();                               // by the PC's date: the only time the switch is shown
    bool Enabled();                                // the user's switch, kept from one December to the next
    bool Season();                                 // December and enabled
    void SetEnabled(bool on);
    bool Tick();                                   // main thread: icons and the switch as other programs left it, true = the look changed
    void Snow(void* content, void* window);        // main thread: snow behind content's children while its window is open. Both are never deleted
    void Shortcuts(bool on);                       // any thread: Start menu and taskbar shortcuts, set or put back in the background
    int DressedShortcuts();
    const char* Preference(const char* cmd);       // plugins' preference boxes: "holiday [0|1]" -> "1", "0" or "" = not December
    std::string Command(const std::string& args);  // command channel: festive [on|off|auto|enable|disable]
}
