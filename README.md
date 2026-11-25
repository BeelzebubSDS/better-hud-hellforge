# Beelzebub's Better Hud 0.1.9

A HUD mod for HellForge.

**Floating HUD** – on a plane in front of the camera, following your diver (or around / beside the crosshair):
weapon arc (magazine, heat, charge, reload), rounds (heat in % for heat weapons), health arc with a stamina ring, backpack ring, rounds, spare magazines,
grenades and stims, and the weapon's setting, fire mode and zeroing icons. Parts show while something changes and then
hide, dim or stay.

**Stratagems** – the stratagem list floats beside you while you enter a code; scroll the mouse wheel to pick a
stratagem and click to have your diver key it in. Timers for stratagems that are not ready sit beside the arcs.
Squadmates' stratagem markers are outlined in their squad colour.

**Classic HUD** – rounds and setting icons on the game's weapon panel, the game's crosshair for the Anti-Materiel
Rifle in third person and for backpack-fed weapons, a kill pop on the hit marker, and a squad panel (down/ping/booster
icon, called stratagems, supply fills).

**Options** – ESC > OPTIONS > MODS > Better Hud: 3D HUD / Classic HUD / Markers (needs the Vanilla Plus Megapack), or
`beelzebubs-better-hud.ini` in HellForge's mods folder (written on first start; edits are picked up while playing).

**Markers** – while you hold a grenade or beacon (not seekers, which fly themselves), or have a stratagem loaded in an EXO's launcher (with the EXO Beacon Launcher mod): its flight path, where it lands (ring or corners) and its blast area,
and the throw range on screen. Strike zones of barrages and strikes (where your beacon will land, and beacons already
called). A death marker where you fell (until you get back there, or 15 s after you land). Where enemy reinforcements
will arrive, with a timer; enemies about to call for help are marked once the mod has seen that kind of call (it keeps
what it learned in `beelzebubs-better-hud-calls.txt`).

Made for HellForge game build 25480438; on any other build it checks the game's functions first and stays off.

## Source

- `source/game_facts.h` and `source/game_facts_data.c`: the game facts (offsets, values, signatures and types of the
  game functions used) for game build 25480438.
- `source/rt/`: the shared C runtime (values, strings, GC, the engine bridge to the game's Lua update, the
  game-thread tick).
- Everything else is the mod: `main.c` (start-up), `frame.c` (per-frame driver), `facts.c` (game checks and
  guarded reads), `game.c` (game state), `settings.c` (ini and menu), `hud3d.c` / `panel3d.c` / `gauge.c` (floating
  HUD), `stratagems.c`, `reticle.c` / `squad.c` (classic HUD), `markers.c` / `markers_world.c` / `callzones.c` /
  `world_pings.c` / `ground.c` (world markers), `pings.c`, `input.c`, `ui.c` (widgets).

Build with `./build.sh <HellForge app/sdk folder>` (Zig through `python -m ziglang`), or open the folder as a CMake
project (`cmake --preset default && cmake --build --preset default`). The release zip adds `hellforge-mod.json`,
`README.md` and the mod's art in `data/` (from the release assets) next to the DLL.
