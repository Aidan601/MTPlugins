#pragma once
// The weapon preview's camera in first person: the game's lens and field of view, and the frame of the game's screen
// over the pane.
#include <cstdint>
#include <string>

namespace ba::gameframe
{
const int kMinFov = 65, kMaxFov = 120, kDefaultFov = 80;   // the range of the game's own option

// Reads [weaponpreview] fov_1p, frame and center_dot. OnLoad.
void Install();
bool On();
void SetOn(bool on);
// The game's FOV option: horizontal degrees at 16:9. Saved a moment after the last change (Tick).
int Fov();
void SetFov(int fov);
// The dot in the middle of the screen, with a cross where the player aims without the anim's camera motion.
bool DotOn();
void SetDot(bool on);
// The FOV of the user's own game (players\config.ini), 0 when there is none.
int GameFov(const std::string& toolsRoot);
// The aimed weapon's focal length in mm and how far the view is zoomed in (0 to 1).
void SetZoom(float focalLength, float frac);
// The tangents of the pane's half height and width that fit the game's 16:9 screen into the pane.
void View(float width, float height, float& tanUp, float& tanLeft);
// Queues the frame, the shade around it and the dot. view = the drawn camera: origin, forward, left, up.
// Inside a preview frame, before other overlay text. APE main thread.
void Draw(float width, float height, const float* view);
void Tick();
void Shutdown();
// Handles the "weaponpreview" arguments "fov [n]", "frame [on|off]" and "dot [on|off]", false when it is another one.
bool Command(const std::string& arg, std::string& reply);
}
