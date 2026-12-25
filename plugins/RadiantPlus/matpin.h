#pragma once
// Material entries stay alive for the length of a map load ([performance] load_material_pin), so a name asked for
// again is found, not rebuilt.
#include <string>

namespace br::matpin
{
// Reads the ini key and installs the hooks. Radiant main thread, OnLoad.
void Setup();
// Around a root map load on the main thread: entries returned inside are held until LoadEnd.
void LoadBegin();
void LoadEnd();
void Shutdown();
// Handles "matpin ...", false when the command is not ours.
bool Command(const std::string& command, std::string& reply);
}
