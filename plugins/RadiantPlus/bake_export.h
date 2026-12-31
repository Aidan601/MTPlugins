#pragma once
// Lean light export (0x140F74680): Radiant builds each lump of the .led in a vector that doubles as it grows, copies the finished lump
// into the file's list, then copies every earlier lump again each time that list grows. The lumps are moved instead, the large ones
// grow in place, and each one is freed as soon as it is on disk. Same bytes in the file.
#include "bake_guiding.h"

namespace br::bakeexport
{
void Setup(const br::bakeguide::Env& env);   // [config] export_lean 1 (default), verify or 0
// Called once on the exporting thread before the file is put together (verify: between our file and Radiant's own, which proves the export reads
// nothing of what it frees). Set before any export.
void OnExport(void (*before)());
std::string Status();
}
