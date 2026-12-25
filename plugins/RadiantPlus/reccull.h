#pragma once
// Record pre-cull for the 3D view's record passes ([performance] record_cull): a record whose surfaces all fail the
// frustum test is skipped before its memory is touched.
#include <string>

namespace br::reccull
{
// Reads the ini key and installs the hook. Radiant main thread, OnLoad.
void Setup();
// Stops the cull and frees the side table. Main thread, where no record pass is running.
void Shutdown();
// Handles "reccull ...", false when the command is not ours.
bool Command(const std::string& command, std::string& reply);
}
