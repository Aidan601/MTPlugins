#pragma once

// The MTPlugins release this host belongs to (installer version, the GitHub tag without "v"). Bump before a release (build_installer.bat enforces it).
#define MTPLUGINS_VERSION "1.2.1.2"

// Experimental builds only: tools/publish/release_experimental.py sets a fourth version part and this text (HTML) in the exported copy.
#define MTPLUGINS_BUILD_NOTES "<ul><li>Walk Mode shows the zombies HUD: points, ammo, perks, power-ups, round and scoreboard, or your map's own Lua HUD. It is read from your own Black Ops III files, nothing to set up. The first walk reads them once, which takes a few seconds.</li><li>Walk Mode: hints and prompts use the game's own texts.</li></ul>"
