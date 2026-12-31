#pragma once
// Memory of the probes given back as soon as nothing reads it any more, same light.
//  hits_memory:  the packed hits of the probes' rays, kept for every bounce. Radiant loses one full copy of them: it is freed.
//  probe_pack:   (needs hits_memory) three of a probe's arrays are made again by each bounce: they go when it ends. The others are packed between the
//                probe's jobs, as most voxels are like the one before.
//  probe_memory: (Light step only, with export_lean) the probes' working arrays and images are freed before the export, which does not read them (export_lean=verify proves it).
#include "bake_guiding.h"

namespace br::bakeprobes
{
// [config] hits_memory, probe_pack, probe_memory: 1 (default) or 0. lightStep: the process ends with the export, and the caller calls AfterUpdate.
void Setup(const br::bakeguide::Env& env, bool lightStep);
void AfterUpdate();                         // after each CCamWnd::UpdateGI: the probes are held until the export
void Shutdown();                            // before the hooks go
std::string Status();
}
