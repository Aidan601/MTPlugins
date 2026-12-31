#pragma once
#include <string>
#include "../sdk/modtools_plugin.h"

// What the user's 3D view draws: instances, per-frame camera, instances left out.
// MAIN THREAD, except the record hooks. Nothing is hooked until a plugin uses it.
namespace scene
{
    size_t   ForEach(ModToolsRenderInstanceFn fn, void* user);
    uint64_t Revision();
    int      SetHidden(const void* owner, const uint64_t* ids, size_t count, uint64_t revision, unsigned flags);
    int      HiddenStatus(const void* owner, ModToolsHiddenStatus* out);
    void     Forget(const void* owner);
    uint64_t IdOfInst(const void* brushInst);    // 0 = the 3D view has no record of it
    const void* InstOf(uint64_t id);             // BrushInst*, null once the instance ended

    void MapReplaced();                          // map load or scope change
    void BeginUserFrame(void* camWnd);           // a camera frame the user will see starts
    void EndUserFrame();

    std::string Command(const std::string& args);   // command channel: scene status | list [n] | hide <kind|model text> | show | frame
}
