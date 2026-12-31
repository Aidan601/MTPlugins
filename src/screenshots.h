#pragma once
#include <string>

// A plugin's screenshots in the Plugins window: thumbnails on its About page, a window with one of them large.
// The images come from the plugin list and are downloaded for the plugin shown, kept in memory only. Main thread only.
namespace screenshots
{
    void* BuildStrip(void* parent, void* dialog);    // null when Qt lacks something it needs
    void  Show(const std::string& plugin, const std::string& title);   // "" = none
    void  Hide();                                    // closes the large view
    void  Tick();
    std::string Command(const std::string& arg);     // plugins shots [<n>|next|prev|close]
}
