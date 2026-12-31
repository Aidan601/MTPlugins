#pragma once
// Animation previews (previewmdl1, previewanim1) at their entity's own origin ([preview] anim_at_origin).
#include <string>

namespace br::animpreview
{
// Reads the ini key and installs the hook. Radiant main thread, OnLoad.
void Setup();
// Handles "animpreview ...", false when the command is not ours.
bool Command(const std::string& command, std::string& reply);
}
