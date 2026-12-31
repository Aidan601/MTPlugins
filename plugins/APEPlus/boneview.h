#pragma once
// The preview's bone overlay redrawn: a skeleton with joints and root, names that do not overlap, axes sized to the model.
#include <string>

namespace ba::boneview
{
// Reads [boneview] from APEPlus.ini and detours APE's bone overlay. OnLoad.
void Install();
// Bracket one preview frame. APE main thread, from previewinfo.
void BeforeFrame();
void AfterFrame();
// Finds the joint under the mouse, redraws when it is another one. APE main thread, from previewinfo.
void Tick(void* previewWidget);
// APE's Skeleton menu (tool bar and right-click) was just filled: adds Show Cosmetic Bones. APE main thread.
void OnBonesMenu(void* previewWidget);
// Deletes the menu entry. From previewinfo.
void Shutdown();
// Handles "boneview [status|on|off|color <theme|limbs|rrggbb>|cosmetic <on|off|click>|axis|parents|names <0|1>|show <101>|mouse <x> <y>]", false when the command is not ours.
bool Command(const std::string& command, std::string& reply);
}
