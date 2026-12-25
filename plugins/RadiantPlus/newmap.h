#pragma once
// File > New Map templates: a picker with Radiant's empty map and every installed map template.
#include <string>

namespace br::newmap
{
// Reads [newmap] from RadiantPlus.ini and detours Radiant's New Map handler. Radiant main thread, OnLoad.
void Setup();
// Handles "newmap ...", false when the command is not ours.
bool Command(const std::string& command, std::string& reply);
}
