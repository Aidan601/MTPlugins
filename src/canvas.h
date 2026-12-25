#pragma once
#include <cstdint>
#include <string>
#include "../sdk/modtools_plugin.h"

// Interactive 2D canvas widgets for plugin panes (CreateCanvas). MAIN THREAD.
namespace canvas
{
    void* Create(ModToolsPlugin* p, void* parent, ModToolsCanvasEventFn fn, void* user);
    bool  Metrics(ModToolsPlugin* p, void* widget, ModToolsCanvasMetrics* out);
    bool  SetPixels(ModToolsPlugin* p, void* widget, const void* pixels, int width, int height, int strideBytes, int format);
    bool  Update(ModToolsPlugin* p, void* widget);
    bool  CancelDrag(ModToolsPlugin* p, void* widget);
    bool  SetCursor(ModToolsPlugin* p, void* widget, int shape);

    void  BeforeUnload(ModToolsPlugin* p);       // ends running drags while the plugin still listens
    void  Forget(ModToolsPlugin* p);             // the plugin is gone: no callbacks, pixels freed, widgets stay empty
    std::string Describe();                      // command channel: canvases
}
