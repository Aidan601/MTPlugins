#pragma once
// Keeps compute sprites (lit smoke) steady when a material loads ([fx] smoke_atlas).
#include <string>

namespace br::smokeatlas
{
// Reads the ini key and installs the hooks. Radiant main thread, OnLoad.
void Setup();
// Handles "smokeatlas ...", false when the command is not ours.
bool Command(const std::string& command, std::string& reply);
}
