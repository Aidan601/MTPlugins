#pragma once

// The MTPlugins release this host belongs to (installer version, the GitHub tag without "v"). Bump before a release (build_installer.bat enforces it).
#define MTPLUGINS_VERSION "1.2.1.1"

// Experimental builds only: tools/publish/release_experimental.py sets a fourth version part and this text (HTML) in the exported copy.
#define MTPLUGINS_BUILD_NOTES "<ul><li>New: Walk Mode in Play Test. Press Walk in the Play Test pane to walk through your map in Radiant's 3D view, with the game's movement and the map's own scripts, without building or starting BO3.</li><li>Walk Mode with Team Create: people who walk through the same map see each other.</li><li>APE+: lights in effects light the preview's models, and effect trails are drawn.</li><li>APE+: beams repeat their texture and hide behind models, and effects start, move and turn more like in the game.</li></ul>"
