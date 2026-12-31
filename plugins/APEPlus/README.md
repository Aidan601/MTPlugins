# APE+

Fixes and improvements for APE, the Black Ops III Asset Property Editor. Nothing in APE's own files is changed, and turning APE+ off in the Plugins window (Ctrl+Shift+P) puts APE back the way it was.

## Speed

- Searching the asset tree is much faster, even with a large GDT library (milliseconds instead of seconds per key).
- APE no longer rescans every folder after each value you change, unless something on disk changed.
- Assets open faster (a weapon camo in about a second instead of thirteen), and changing a value does not lag.
- The first material after APE starts opens without the long freeze (about 23 seconds down to 6).
- XModel Info and the Preview window build the auto LODs of big models several times faster.
- A weapon, model or material you have not previewed before shows at once instead of freezing APE for seconds: its textures convert in the background and appear as they finish.
- Previewed auto LODs match the ones Launcher+ builds, so what you see is what the game gets.
- Adding many new GDT files at once (an export or a port) no longer freezes APE for minutes: thousands of new assets load in seconds.

## Editing

- More values and cleaner property layouts for bullet, projectile and dual wield weapons and for weapon camos.
- JPEG images can be used as image sources.
- The Log actions box in the Output pane's title bar lists what you changed: each property with its old and new value.
- The Select Color dialog takes hex and 0-1 colors, sets light colors by Kelvin and copies the color as hex or 0-1.
- The Preview window plays an animation's sound notetracks (GDT Sound notes and exported `sndnt#` notes) from your alias csv files and `sound_assets`. Looped sounds play their start, sustain and release files. Edits to the alias files and sound files are picked up on the next play.
- The Preview window also plays an animation's fx notetracks (Play Fx, Stop Fx, Kill Fx) on the bone they name, following the animation and its root motion, with the effects' own sounds. Sprites, trails, lights that light up the model, and beams whose source and target are in the same effect: decals and lens flares are left out.
- Preview sounds follow the alias contexts as in game: pick Outdoor, Indoor or Underwater in the weapon preview bar, and first or third person picks the player or npc sounds.
- Two buttons in the Preview bar, before the play controls, turn all preview sounds and all preview fx off and on. The choice is remembered.
- A speed box beside them plays any animation from 0.1x to 2x, effects included. Sounds keep their length and pitch.
- Show Model Info in the Preview bar's LOD menu lists model and animation data over the preview: bones and cosmetic bones, materials, triangles and vertices of every LOD, frames, length and notes. It works for models, animations, script bundles and weapons. The frame number is shown in the same corner instead of on the model.
- The Preview's Skeleton menu is easier to read: Draw Parenting shows bones and joints sized to the model, with the root, in the theme's accent, one color per limb or a color you pick (Skeleton color in the settings), Draw Names keeps the names from covering each other (point at a joint to see its name and chain), and Draw Axis fits the model. Cosmetic bones are drawn thinner and darker, Show Cosmetic Bones hides them.
- APE's internal check boxes no longer close APE: choose Yes to keep working and save your changes (`[crashguard]` in APEPlus.ini). Bad rotations in the Preview window are caught before they fail a check.
- Viewmodel animations (Use Bones off) no longer look stretched in the Preview window, and the AssetViewer Preview Options attach works: the Child Tag is used, swapped tags are fixed with a note in the Output pane, and an attached gun follows the animation like in game.

## Weapon preview

Select a weapon and the Preview window shows it in use, with its fx and sounds.

- First person (arms and view gun) or third person (a character holding the world gun). The arms can be changed.
- In first person a frame shows the edges of the player's 16:9 screen, with a slider for the game's Field of View (65 to 120) and a button that takes the FOV from your own game. Aiming zooms in like in game. The frame and the FOV go when you move the camera, Reset camera brings them back.
- The first person camera moves with the animation, as in game. The Center dot box (off by default) marks the middle of the screen, with a cross where the player aims, so the camera's motion is easy to see.
- Recoil: firing kicks the view and the gun like in game, aimed or from the hip, from the weapon's own kick, sway and idle fields and the attachments picked. Edits count at once. A box turns it off.
- Buttons play the weapon's actions, such as Fire, Reload, Melee or throwing a grenade, and the More animations list plays the raise, first raise, drop and any single animation. Idle goes back to the idle. Fire works the bolt of bolt action guns, and plays the fire delay and the intro shots of weapons that have them. Reloads that load round by round play as many loops as the clip needs. An Empty clip box shows the empty idle, raise, drop, sprint and last shot. Weapons with Low Ready animations get a button for them. Called Inspect it plays the inspect once, called Low Ready it loops until you press it again.
- Animations play at the speed the game gives them from the weapon's State Timers, unsaved changes included.
- Attachment models (optics, sights, magazine) sit where the weapon's offsets and angles put them, the magazine follows the reload, the ADS optic takes over when aiming, and Hide Tags are hidden.
- Camos: pick one in the Camo box, on the gun and its attachments. Selecting a weapon camo or camo table asset shows just the gun, without arms or anims, to turn and zoom, as the view or the world model on any weapon that uses it. Edits show as you make them.
- Attachments: put any of the weapon's attachments on, with the models, animations, sounds, muzzle flash and reload times they bring. The preview of a camo asset has the same box.
- Hold the Fire button to keep firing, as the weapon's Fire Type does in game. A burst weapon fires its burst, a grenade is thrown when you let go.
- In third person the left hand holds the gun where the weapon's Left-Hand Grip Adjustment puts it, like the game. Attachments with Override IK count too, and edits in the open weapon show within a second. It needs player anims with Use Left Hand Grip IK, as in the game.
- Melee on a gun without Use As Melee swings the knife and then pulls the gun back out, like the game. In third person the knife swings in the left hand while the gun stays in the right. The default BO3 knife comes with APE+. The settings can name a different melee weapon.
- Sprint loops until you press the button again, then plays its out animation. Slide plays the whole slide on one press: in, loop, out. Both work in third person too, where animations blend into each other like in game.
- Burst and full auto guns play their burst and looped fire sounds.
- Dual wield weapons show both guns, whichever of the two you select. A drop-down picks which hand fires and reloads: both, right or left. A left hand weapon shared by several main weapons gets a second drop-down to pick the right hand gun.
- Works with bullet, projectile, dual wield, grenade, melee, gas and cybercom weapons. A dual wield asset shows the hand it belongs to. Turrets are not supported.
- Third person animations are picked by the `gamedata\playeranim` scripts, like in game. The stock ones come with APE+.
- `[weaponpreview] enabled=0` in APEPlus.ini turns it off.

## Look

- Themes under View > Preferences > Theme, with a theme editor (Customize...) and icon packs. Themes are shared with Radiant and the launcher (`bin\themes`).
- Custom Sky in the Preview window's Rendering menu: preview a model under any skybox with its own lighting. The first time a sky is picked its light is baked in the background, about 15 seconds.
- The Vulkan renderer (DXVK) under View > Preferences, shared with Radiant.

## Discord

- Show APE on your Discord profile under View > Preferences > Discord presence: Off, Show the tool, or Show the tool and what is open (the asset name and type). Show the tool is the default.

## Settings

Most of the above is set in View > Preferences. The rest is in the Plugins window (Ctrl+Shift+P, select APE+, Settings) and in `APEPlus.ini` next to `APEPlus.dll`, with one comment line per key:

- `[filter]` the asset tree search
- `[commit]` the rescan after a changed value
- `[theme]` the theme
- `[preview]` the Preview window (frame rate, Custom Sky, faster model conversion)
- `[images]` extra image formats
- `[open]` faster asset opening
- `[startup]` the first material without the freeze
- `[reload]` the reload after new GDT files appear
- `[deffiles]` APE+'s own property layouts in `plugins\APEPlus\deffiles` instead of the installed ones
- `[notesounds]` sounds in the Preview window (`enabled` is the speaker button)
- `[notefx]` fx in the Preview window (`enabled` is the spark button)
- `[weaponpreview]` the weapon preview
- `[xanimpreview]` the viewmodel and attach fixes in the Preview window
- `[actionlog]` the action log and how much of it goes into problem reports
- `[colorpicker]` the Select Color extras
- `[discord]` Discord presence

## Problems

Plugins > Report a problem... collects the logs and crash dumps into a zip on your Desktop. Attach it to a new issue at https://github.com/Aidan601/MTPlugins/issues.
