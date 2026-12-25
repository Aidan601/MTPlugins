#pragma once
// Sound and FX switches in the tool bar of APE's Preview pane.
#include <string>

namespace ba::previewbar
{
// Adds the two buttons once the pane exists and keeps their icons on the current state. APE main thread, OnTick.
void Tick();
// Removes the buttons. Plugin OnUnload.
void Shutdown();
// Handles "previewbar [status|click sound|click fx]", false when the command is not ours.
bool Command(const std::string& command, std::string& reply);
}
