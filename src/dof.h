#pragma once
#include <string>
#include "../sdk/modtools_plugin.h"

// Camera depth of field preview (SetCameraDofPreview).
// MAIN THREAD, like the camera draw itself.
namespace dof
{
    int  SetRequest(const void* owner, const ModToolsCameraDofPreview* request);   // 1 = accepted, NULL or enabled 0 = cleared
    int  Status(const void* owner);
    void Forget(const void* owner);              // the owner is gone, whether it cleaned up or not

    void SetAvailable(bool hooked);
    void BeginUserFrame(void* camWnd);           // a camera frame the user will see starts
    void EndUserFrame();
    bool Wanted();                               // a request is live and this is a user frame
    void RenderScenePoint();                     // scene finished, editor helper lines not drawn yet

    std::string Command(const std::string& args);   // command channel: dof <mm> <units> <fstop> [nonear|full] | off | status | gpu 0|1
}
