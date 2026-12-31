#pragma once
// Model and anim data over APE's preview: bones, cosmetic bones, LODs, surfaces, materials.
#include "modtools_plugin.h"
#include <string>

namespace ba::previewinfo
{
// Reads [previewinfo] from APEPlus.ini and detours the model view's frame function. OnLoad, after weaponpreview::Install.
void Install();
// The info switch, SetOn saves it. APE main thread.
bool On();
void SetOn(bool on);
// Queues a redraw of the preview. APE main thread.
void Refresh();
// A short line at the bottom left of the preview, "" = none. APE main thread.
void SetNote(const std::string& text);
// The lowest line of the text at the top left, last frame. APE main thread.
float TextBottom();
// Queues overlay text in APE's font, y = the baseline. Inside a preview frame, APE main thread.
void Text(const char* text, float x, float y, const float* color);
// Bracket APE's anim frame function: the lines are queued after APE's own labels. APE main thread.
void BeforeFrame(void* widget);
void AfterFrame();
// APE's LOD menu (tool bar and right-click) was just filled: adds Show Model Info. APE main thread.
void OnLodMenu(void* previewWidget);
// Puts a checkable entry into the menu APE just filled, inside its about-to-show slot. place = index, -1 = last. APE main thread.
void MenuEntry(void* previewWidget, void*& action, const char* text, ModToolsCallback click, int place, bool checked, bool enabled);
void DropEntry(void*& action);
// Test harness: a click on the entry.
void ClickEntry(void* action);
// How many of a mesh's bones are cosmetic, always the last ones. 0 when its export has another bone count. APE main thread.
size_t CosmeticBones(const void* mesh, size_t bones);
void Tick();
void Shutdown();
// Handles "previewinfo [status|on|off|click|dump]", false when the command is not ours.
bool Command(const std::string& command, std::string& reply);
}
