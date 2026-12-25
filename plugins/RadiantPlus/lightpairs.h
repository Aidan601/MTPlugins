#pragma once
// Fast light and object pairing ([performance] light_pairs).
#include <string>

namespace br::lightpairs
{
// Reads the ini key and installs the hooks. Radiant main thread, OnLoad.
void Setup();
// Handles "lightpairs ...", false when the command is not ours.
bool Command(const std::string& command, std::string& reply);
}
