#pragma once
#include <string>
#include "../sdk/modtools_plugin.h"

// Frozen culling view for map effects (SetFxCullingViewOverride).
// MAIN THREAD, except the culling tests themselves.
namespace fxcull
{
    bool GetView(float out[14]);                 // the 3D view's own culling view
    int  Set(const void* owner, const float view[14], unsigned tests, uint64_t instance = 0);   // NULL view = cleared, 1 = accepted. instance: that placement only
    int  Status(const void* owner, ModToolsFxCullingStatus* out);
    int  InstanceStatus(uint64_t instance, ModToolsFxInstance* out);     // reads only, 0 = ended or plays no effects
    uint64_t OutlineInstance();                  // the placement selected in the FX Outline, 0 = none
    void Forget(const void* owner);
    void ClearAll(const char* why);              // map load, scope change

    void BeginTick();                            // before any plugin's OnTick
    void EnterRoutine();                         // around Radiant's own tick
    void LeaveRoutine();

    std::string Command(const std::string& args);   // command channel: fxcull freeze [tests] | one [id] [tests] | view <14 floats> | off | status | list | check
}
