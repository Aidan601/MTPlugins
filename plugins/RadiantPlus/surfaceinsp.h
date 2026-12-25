#pragma once
// Surface Inspector: the Step and Repeats in boxes grow with the pane.
#include <string>

namespace br::surfaceinsp
{
// Reads [surface] wide_fields. Radiant main thread, OnLoad.
void Setup();
// Applies the widths once the pane exists. Plugin OnTick.
void Tick();
// Puts Radiant's own widths back. Plugin OnUnload.
void Shutdown();
// Handles "surfaceinsp ...", false when the command is not ours.
bool Command(const std::string& command, std::string& reply);
}
