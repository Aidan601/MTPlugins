#pragma once
#include <string>

// Which plugins in the public list are new to the user: not installed, for this program, and not listed when they last
// looked at Browse in any program. The host ini keeps the names already known. Main thread only.
namespace newplugins
{
    bool Enabled();                        // [update] new_plugins (default: the value of [update] plugins)
    void SetEnabled(bool on);
    bool Tick(bool browsing);              // browsing: the user is looking at the list. true = the new ones changed
    int  Count();
    bool IsNew(const std::string& name);
    std::string Status();
}
