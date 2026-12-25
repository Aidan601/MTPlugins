#pragma once
// Brush parse without 512 face constructor and destructor calls per brush ([performance] parse_face_array).
#include <string>

namespace br::facearray
{
// Reads the ini key, builds the face image and installs the hooks. Radiant main thread, OnLoad.
void Setup();
// Handles "facearray ...", false when the command is not ours.
bool Command(const std::string& command, std::string& reply);
}
