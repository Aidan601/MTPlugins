#pragma once
// The sun stage's work (2 GB on a small map, for each light state) is held by Radiant until the next bake. It is let go when its result is written,
// and its three tables, nearly all empty, take memory only where they are used. Same light.
#include "bake_guiding.h"

namespace br::bakesun
{
// [config] sun_memory: 1 (default) or 0. hookUpdate: false when the caller already detours UpdateGI and calls AfterUpdate itself.
void Setup(const br::bakeguide::Env& env, bool hookUpdate);
void AfterUpdate();                         // after each CCamWnd::UpdateGI, on its thread: the sun's work is let go there
void Shutdown();                            // before the hooks go: Radiant's own code back
std::string Status();
}
