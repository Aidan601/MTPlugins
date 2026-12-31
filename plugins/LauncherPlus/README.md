# Launcher+

Faster builds and a few improvements for the Black Ops III Mod Tools Launcher. The shipped tools (`cod2map64.exe`, `linker_modtools.exe`, Radiant) are never changed on disk: the launcher's build steps run through small wrappers that speed the tools up while they run. The build side is called BetterBuild.

## Builds

- Compile with BetterBuild: the compile step runs much faster (a large zombies map went from about 158 to about 24 seconds), with output equivalent to the stock compiler's.
- Nav mesh beside the compile: on larger maps a second compiler process builds the nav mesh and part of the collision while the first one does the rest. It needs about 6 GB of free memory, otherwise the compile runs as before. `nav_beside=0` under `[compile]` turns it off.
- Smart compile: when only entities changed since the last compile, only the entities are compiled again (seconds instead of minutes).
- Link with BetterBuild: faster links, and the localized and sound steps are skipped when their inputs did not change.
- Map entity cache: the linker rebuilds the map's entity list from the map source (the map and every prefab) on every link; the result is kept and reused while none of those files changed. `cache_map_entities=0` under `[linker]` always rebuilds it.
- Xpak clean: the linker only ever appends to `zone\<map>.xpak`, so it grows on every link. Once a link has started without one (the first link of a map, or after you delete the xpak by hand) its fresh size is known, and a later link deletes an xpak that has grown to three times that and writes a fresh one. `compact_xpak=0` under `[linker]` keeps it growing.
- Fastfile content line: after every link the launcher console says whether the fastfile holds the same assets at the same sizes as the last link, or what is new, gone or resized.
- Localized child: the second linker the main link starts for the language fastfile runs with the same optimizations (its own sound skip and entity cache included) instead of stock code.
- Skip unchanged builds: a compile or link whose inputs did not change since the last one is skipped (the outputs are already current), and the last link's errors are shown again. `skip_unchanged=0` under `[compile]` or `[linker]` in LauncherPlus.ini always runs them.
- Light with BetterBuild: faster light bakes, and Low and Medium come out closer to High.
- Light bake results are cached, so a rebake with unchanged geometry is faster. The cache stays under `trace_cache_mb` (`[light]`, 4 GB by default).
- Draft in the Light quality box, in front of Low: a fast bake for quick checks.
- Models over the stock 220,000-face limit get auto LODs too, as long as they fit in memory.
- An auto LOD with broken (zero or NaN) normals is repaired instead of failing the link with "Produced invalid normal".
- Each of the three can be switched off in the Launcher+ menu; the stock tool then runs as before. A build already running keeps the setting it started with.
- Launcher+ > Skip Windows Defender scans while building: lets the build tools run without real-time scanning, which slows builds down a lot. Windows asks for permission once.
- Quiet start from Steam: starting the mod tools from Steam no longer leaves a cmd window open behind the launcher, and the TA_ variables are only written when they changed.

## Look and publishing

- Themes under Edit > Options > Theme, shared with Radiant and APE (`bin\themes`).
- Publish Mod checks the thumbnail against Steam's rules before you upload.
- Publish Mod keeps the in-game Map Description apart from the Workshop description, with Steam formatting and a preview.

## Discord

- Show the launcher on your Discord profile under Edit > Options > Discord presence: Off, Show the tool, or Show the tool and what is open (the build step and the map). Show the tool is the default.

## Settings

The switches are in the Launcher+ menu and Edit > Options. Everything else is in the Plugins window (Ctrl+Shift+P, select Launcher+, Settings) and in `LauncherPlus.ini` next to `LauncherPlus.dll`, with one comment line per key. Apart from the switches below, the keys are for diagnostics: leave them at their defaults.

- `[launcherplus] enabled` turns every redirect off at once
- `[compile]`, `[linker]`, `[light]` each build step, on or off, and its optimizations (the auto LOD fixes are under `[linker]`)
- `[defender]` the Defender exclusions
- `[theme]` the launcher's theme
- `[discord]` Discord presence

## Problems

Plugins > Report a problem... collects the logs and crash dumps into a zip on your Desktop. Attach it to a new issue at https://github.com/Aidan601/MTPlugins/issues.
