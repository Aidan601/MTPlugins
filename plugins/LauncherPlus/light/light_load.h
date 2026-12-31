#pragma once
// [light] load_fast: Radiant+'s map load speedups in the Light step (same map data, less work).
#include <string>

namespace lightload
{
// batch(true) collects hooks, batch(false) enables them.
// mode: "1", "verify" (run Radiant's own next to each part and count differences) or "0". MinHook initialised, before the map load.
void Start(const std::string& mode, void* (*address)(unsigned long long), bool (*detour)(void*, void*, void**),
           void (*batch)(bool), void (*log)(const char*), std::string (*get)(const char*, const char*));
// Radiant's command-line handler is about to load the maps: hooks Map_LoadFile, which the host DLL's own thread hooks during startup.
void BeforeMaps();
// The first bake step: writes the load's time and counters to the log and sets the skipped cache timestamps on a worker.
void BakeBegins();
// Test key load_only=1: ends the process here, no bake and no .led.
void StopAfterLoad();
// Before the process ends: sets what is still queued.
void Finish();
}
