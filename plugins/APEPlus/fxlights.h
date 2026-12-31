#pragma once
// The effects' lights as real lights of APE's preview scene.
#include <string>

namespace ba::fxlights
{
// Detours APE's scene start. With the fx player, main thread.
bool Install();
// Gives the lights back to APE. Plugin OnUnload, main thread.
void Shutdown();
std::string Status();
}
