#pragma once
// Sound and FX switches in the tool bar of APE's Preview pane.
#include <string>

namespace ba::previewbar
{
// Adds the two buttons once the pane exists and keeps their icons on the current state. APE main thread, OnTick.
void Tick();
// Clicks APE's own play / pause button, its icon and the preview follow. False when the bar is not there. APE main thread.
bool ClickPlay();
// Removes the buttons. Plugin OnUnload.
void Shutdown();
// Handles "previewbar [status|click sound|click fx|click play]", false when the command is not ours.
bool Command(const std::string& command, std::string& reply);
}
