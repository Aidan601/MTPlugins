#pragma once
#include <cstddef>

struct ModToolsPlugin;

// Detours of plugins (and of host services, owner = null), several per target: each one's `original` is the next, the last
// installed runs first. MAIN THREAD, the detours themselves run on any.
namespace detours
{
    bool Add(ModToolsPlugin* owner, void* target, void* detour, void** original, bool queue);   // queue: live after Apply
    size_t Apply();                        // enable everything queued with one thread freeze, returns how many
    void Release(ModToolsPlugin* owner);   // all of an owner's detours, the others on the same targets stay
    size_t Count(const ModToolsPlugin* owner);
}
