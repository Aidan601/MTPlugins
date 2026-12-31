#pragma once
// Reads BO3's player anim scripts (gamedata\playeranim\*.script) for the weapon preview's third person anims.
#include <string>
#include <vector>

namespace ba::playeranim
{
struct Query
{
    std::string type, weapon, weaponClass, weaponType;   // lower case, class with '_' for spaces
    std::string gametype = "zm";                         // the #gametype blocks read: zm, mp or cp
    bool ads = false;
};

// Folders to read, in order: the configured one, every usermap and mod override, stock share\raw, the copies APE+ ships (shipped)
std::vector<std::string> Dirs(const std::string& root, const std::string& configured, const std::string& shipped = {});

// The anim the first matching entry of an event ("fireweapon") or COMBAT state ("idle", "sprint", "slide_move") plays, stand stance.
// Blends resolve to their forward anim. Empty when nothing matches or the entry plays nothing.
std::string Resolve(const std::string& dir, const std::string& block, const Query& q);

// Loads one script set that is not in memory yet, true when all are. For idle ticks, so the first weapon does not wait for them.
bool Warm(const std::vector<std::string>& dirs);

// True when a script line that plays the anim carries weaponTimeScale: the game then stretches it to the weapon state's timer.
bool TimeScaled(const std::string& dir, const std::string& gametype, const std::string& anim);

// The blendtime a script line gives the anim, in ms, -1 when none does.
int BlendTime(const std::string& dir, const std::string& gametype, const std::string& anim);
}
