#pragma once
#include <string>

// Radiant+ settings for the host's Settings panel. Main thread.
namespace br::settingslist
{
struct Hooks
{
    std::string (*command)(const std::string& cmd);   // Radiant+'s own command channel
    void (*loadConfig)();                             // re-read the [fps], [bake] and [performance] globals
    void (*setGameFov)(float degrees);
};
void Register();
// OnSettingChanged: 1 = applied now, 0 = after a restart
int Changed(const char* section, const char* key, const char* value, const Hooks& hooks);
}
