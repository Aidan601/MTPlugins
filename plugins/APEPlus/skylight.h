#pragma once
// Baked preview light for Custom Sky: finds a sky's .led, or bakes it with a windowless Radiant.
#include <string>

namespace ba::skylight
{
// Reads [preview] sky_cache_mb and removes what a crashed APE's bake left behind. OnLoad.
void Install();
// Stops a running bake and waits for the worker. OnUnload.
void Shutdown();
// The .led of an ssi record, key = a hash of the record's values. Empty = not baked yet.
std::string Find(const std::string& ssi, const std::string& key);
// Deletes a cached .led APE could not read. A shipped one stays.
void Drop(const std::string& path);
// Queues a bake. alone = bakes that have not started are dropped first.
bool Bake(const std::string& ssi, const std::string& key, bool alone);
// Treyarch's baked light of the preview, share\raw\maps\mp\assetviewer.led.
std::string StockLed();
// Baking or queued.
bool Busy(const std::string& key);
std::string LastError();
std::string Status();
}
