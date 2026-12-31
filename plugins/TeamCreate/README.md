# Team Create

Several mappers in one map at the same time, in Radiant. One mapper hosts, the others join, and everyone's edits show up for the others as they happen. Team Create is experimental: some things may not work as expected.

Open the Team Create pane with Ctrl+Shift+T or the Team Create menu.

## Before you start

- Everyone needs the same MTPlugins version. Team Create tells you in the chat when someone has another one.
- Each joiner makes a map with the host's map name in the Mod Tools Launcher first.
- Pick a mapper name in the pane.
- The joiners need the host's address. Radmin VPN, Hamachi or a LAN work with nothing to set up. Without them, the host forwards port 27017 (TCP and UDP) on their router and gives out their public address, which also streams assets faster.
- Never post your address in public, and keep Hide ticked in the pane so it does not show on screen.
- Set a password in the pane when your address can be reached from the internet. Joiners need the same one. It keeps strangers out, but the session itself is not encrypted.
- Allow Radiant through the Windows firewall when it asks.

## What it does

- Live sync: brushes, patches and entities created, moved, edited or deleted by one mapper appear for everyone. A drag shows live while it happens, and entity key edits arrive about a second later.
- Cameras and selections: everyone's camera and selection show in your 2D and 3D views in their player color.
- Join takes you to the host's map, and makes a temporary copy if you do not have it.
- Prefabs: edits inside prefabs are shared, and prefabs the host uses are fetched for you.
- Custom assets: models, materials, images, skies, fog and light cookies the host uses are streamed to the joiners. At the end of a session a short box counts them by type and lets you keep them.
- Chat in the pane, with recent messages in the 3D view.
- Sync saves: your save makes the others save too (optional box).
- Sync light builds: a light build starts the same build on the other PCs (optional box).
- Soft locks show when another mapper has the same object selected. They warn and do not block: if both edit it, the last change wins.
- Host controls: tick "Ask me before someone joins" to decide who gets in. Next to each mapper, View only lets them watch without editing, and Remove ends their connection.
- Sync check: each PC compares its map with the host's every few seconds and fetches only the objects that differ.
- Prefab files are compared too. If one of yours was already different when you joined, Team Create asks before it uses the host's. Your file goes to the backup folder.
- Edits made by tools and other plugins are shared like edits by hand.
- Edits you made before joining are kept and shared, unless the host changed the same objects. Then the host's version is used and yours goes to the backup folder.
- Backups: before Team Create rewrites a map or prefab file it copies it to `<Black Ops III>\radiant\teamcreate_backup`.
- Diagnostics: your log and recent crash dumps can be shared with the others, so a problem on one PC can be looked at from another.
- Play together: with Play Test, the joiners can join the host's game with Join Host. If you have your own build of a map with the same name, it is set aside and put back after the session.

## Settings

The pane covers the everyday settings. `TeamCreate.ini` next to `TeamCreate.dll` has the rest, with one comment line per key:

- `[net]` role, address, port, name, password (stored encrypted for your Windows account), Hide, asking before someone joins and your player color
- `[sync]` what is shared and how (live drags, live key edits, sync saves, sync light builds)
- `[backup]` map, prefab and asset backups
- `[diag]` sharing logs and crash dumps
- `[assets]` streamed assets
- `[zonesync]`, `[direct]` how the host's build reaches the joiners for Join Host

## Problems

Plugins > Report a problem... collects the logs and crash dumps into a zip on your Desktop. Attach it to a new issue at https://github.com/Aidan601/MTPlugins/issues.
