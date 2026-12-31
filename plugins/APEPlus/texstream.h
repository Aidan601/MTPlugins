#pragma once
// Background texture conversion: a preview shows at once, its textures appear as worker threads finish them.
#include <string>

namespace ba::texstream
{
// Reads [preview] async_textures and detours the image converter, the cache writer and the material bind. OnLoad.
void Install();
// The material bind has one detour for the whole plugin: chains another one behind it, or detours it when this module is off.
bool HookBind(void* target, void* detour, void** original);
// Waits a moment for textures that only load from the cache, so a converted asset shows complete. APE main thread.
void Settle();
// Draws the count of textures still being converted. Inside a preview frame, APE main thread.
void AfterFrame();
// Puts finished textures in place. APE main thread, OnTick.
void Tick();
// Finishes every queued job and stops the workers. Plugin OnUnload.
void Shutdown();
// Handles "texstream [status|0|1|break <n>]", false when the command is not ours.
bool Command(const std::string& command, std::string& reply);
}
