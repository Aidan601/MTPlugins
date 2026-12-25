#pragma once
// Mesh parse without the throwaway grid ([performance] mesh_load_grid).
#include <string>

namespace br::meshload
{
// Reads the ini key and installs the hooks. Radiant main thread, OnLoad.
void Setup();
// Handles "meshload ...", false when the command is not ours.
bool Command(const std::string& command, std::string& reply);
}
