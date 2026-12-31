#pragma once
// Playback speed of the anims in APE's preview.
#include <string>

namespace ba::playspeed
{
// Reads the addresses. OnLoad.
void Install();
// 1 = the anim's own speed. Not saved. APE main thread.
double Speed();
void Set(double speed);
// Milliseconds that pass at the playback speed, for timers that belong to the anims. APE main thread.
unsigned long long Ticks();
// Bracket the other modules' work before APE's frame function: First sets APE's clock back or forward, Last adds what is left. APE main thread.
void First();
void Last();
// Handles "playspeed [<factor>]", false when the command is not ours.
bool Command(const std::string& command, std::string& reply);
}
