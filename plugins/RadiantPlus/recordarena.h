#pragma once
// Bigger render record arena ([performance] record_arena).
#include <string>

namespace br::recordarena
{
// Reads the ini key and moves the empty arena. Radiant main thread, OnLoad, before any map is loaded.
void Setup();
// Commits a cushion of free slots, since the grow hook goes with the plugin.
void Shutdown();
// Handles "recordarena ...", false when the command is not ours.
bool Command(const std::string& command, std::string& reply);
}
