#pragma once
// Worldspawn search cache (0x140555A70): the bake's start asks for the worldspawn once per probe and nearby object, and each
// search reads the classname of every entity in the map. One answer is kept for that stage, when the entity list cannot change.
#include "bake_guiding.h"

namespace br::bakeworld
{
void Setup(const br::bakeguide::Env& env);   // [config] world_cache 1 (default), verify or 0
std::string Status();
}
