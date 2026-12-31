#pragma once
// The probes' light images (6 faces, 9 sizes) are kept as 16-bit floats instead of 32-bit: Radiant renders them in 16 bits, so no value changes,
// and half of their memory is saved (8 MB to 4 MB a probe). An image with a value that would change stays as it is.
#include "bake_guiding.h"

namespace br::halfimages
{
// [config] half_images: 1 (default), verify (left in 32 bits, our lookups compared with Radiant's) or 0. Its readers are Radiant's sampler, the sampling table of the high qualities and bake_gather.cpp.
void Setup(const br::bakeguide::Env& env);
// Two of a probe's depth pictures are the same one, held twice (1.5 MB a probe): once, [config] share_depth: 1 (default) or 0.
void Unshare(void* probe);                 // before anything else frees the probe's pictures
void Shutdown();                            // before the hooks go
std::string Status();
}
