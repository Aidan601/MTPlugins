#pragma once
// Memory of the probes given back as soon as nothing reads it any more, same light.
//  hits_memory:  the packed hits of the probes' rays, kept for every bounce. Radiant loses one full copy of them: it is freed.
//  probe_pack:   (needs hits_memory) three of a probe's arrays are made again by each bounce: they go when it ends. The others are packed between the
//                probe's jobs, as most voxels are like the one before.
#include "bake_guiding.h"

namespace br::bakeprobes
{
// [config] hits_memory, probe_pack: 1 (default) or 0.
void Setup(const br::bakeguide::Env& env);
std::string Status();
}
