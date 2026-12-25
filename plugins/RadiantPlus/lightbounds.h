#pragma once
// Light shadow bounds on all cores ([performance] light_bounds).
#include <string>

namespace br::lightbounds
{
// Reads the ini key and installs the hooks. Radiant main thread, OnLoad.
void Setup();
// Handles "lightbounds ...", false when the command is not ours.
bool Command(const std::string& command, std::string& reply);
}
