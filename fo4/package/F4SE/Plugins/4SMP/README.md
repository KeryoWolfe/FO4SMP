# 4SMP V2

Faster HDT-SMP (FSMP), the Skyrim skinned-mesh physics plugin, ported to Fallout 4. It simulates the physics that
bodies, outfits, heads and hair describe in an HDT-SMP physics XML: soft bodies, genitals, breasts, hair, cloth.

Source and issues: https://github.com/KeryoWolfe/FO4SMP (branch `fo4-port`). Licence: GPL-3.0 with a modding
exception (LICENSE.txt, EXCEPTIONS.txt).

## Requirements

| | |
|---|---|
| Fallout 4 | **1.10.163** (OG, "old-gen"), **1.10.984** (NG, "next-gen") or **1.11.240** (AE, Anniversary). One DLL for all three; it refuses to load on any other version. |
| F4SE | The build for your game version: 0.6.23 for 1.10.163, 0.7.2 for 1.10.984, 0.7.9 (tested) for 1.11.240. |
| Address Library for F4SE Plugins | The file for your game version: `version-1-10-163-0.bin`, `version-1-10-984-0.bin` or `version-1-11-240-0.bin`. Without it F4SE disables 4SMP (or 4SMP's log says it couldn't read it). |
| Mod Configuration Menu | Optional, for the settings page. |
| Something with SMP physics | A body, outfit, head or hair whose mesh names a physics XML: A-Body (male), True Wasteland Body SMP, SMP Head, Modular SMP Hairstyles... 4SMP brings no meshes or XMLs of its own. |

Run **one** SMP plugin: disable FO4 Faster HDT-SMP (and any other) while 4SMP is active. 4SMP writes a warning to
its log if it finds another loaded.

## Install

Install the archive with your mod manager like any other mod. There is no plugin file (.esp) and no load order to set.
Everything goes under `Data`:

- `F4SE\Plugins\4SMP.dll`, and `F4SE\Plugins\4SMP\` (settings, the XML schema, this readme, licences)
- `MCM\Config\4SMP\` (the settings page)
- `Scripts\DynamicHDT.pex` and its source (the DynamicHDT script functions other mods can call)

**Upgrading from FO4SMP (V1):** this is the same mod, renamed. Remove the old FO4SMP first (with a mod manager,
remove or replace that mod; by hand, delete `F4SE\Plugins\FO4SMP.dll`, `F4SE\Plugins\FO4SMP\` and
`MCM\Config\FO4SMP\`). With both installed, both run: 4SMP's log warns if it finds `FO4SMP.dll` loaded. Your
MCM settings carry over (4SMP reads `MCM\Settings\FO4SMP.ini` until you change a setting); files you put in
`F4SE\Plugins\FO4SMP\overrides` or `patterns` need moving to the `4SMP` folder.

## Uninstall

Remove the mod. Saves made with it load without it; the only thing 4SMP keeps in a save is the physics files
other mods swapped through DynamicHDT with "persist" on, and F4SE ignores that data when 4SMP is gone.

## What it does

- Physics on the player and on NPCs: their body, outfit, head (SMP Head) and hair (SMP hairstyles), from the
  physics XML each mesh names.
- NPCs: the nearest ones within reach are simulated (`maximumActiveSkeletons` in `configs.json`, or the settings
  page). Those beyond keep their bodies' rest shape without physics. NPCs out of the camera's view for a second
  pause and resume when seen again.
- The physics runs on its own thread while the game draws, so 4SMP costs the game's main thread about a millisecond a
  frame even with 20-30 NPCs. NPCs far from the camera keep their physics but skip collisions.
- Riding a vehicle carries the physics along, so nothing stretches behind; getting off resets it.
- Bodies built unlike the usual ones (GT Softbody's anchor nodes, bones the skeleton lacks) are handled; problems are
  named in the log instead of bodies falling to the floor.
- Physics pauses with the game (pause menu, Pip-Boy, other pausing menus).
- Everything is rebuilt when a save loads, when an outfit changes and when a hairstyle changes.
- XMLs and meshes are read loose or from BA2 archives.
- The DynamicHDT script functions of FSMP (`ReloadPhysicsFile`, `SwapPhysicsFile`, `QueryCurrentPhysicsFile`,
  `TogglePhysics`, `ResetPhysics`) and FO4 Faster HDT-SMP's `HasPhysicsSystem` and `IsSoftSuspended`, so mods
  such as 4Stim can swap physics files during scenes.
- Each physics XML is checked against FSMP's schema the first time it's used; problems are listed in the log.

## Settings

- **MCM page "4SMP Physics"**: NPC physics on/off, how many NPCs, how far, pause off-screen NPCs, face and hair
  physics, the A-Body penis/legs workaround, verbose log. A value counts once you change it there; until then `configs.json` decides.
- **`F4SE\Plugins\4SMP\configs.json`**: FSMP's settings (solver, wind, `maximumActiveSkeletons`...). Put your own
  changes in `userConfigs.json` beside it (same layout, only the values you change), so updates don't overwrite them.
  Example: `{ "smp": { "maximumActiveSkeletons": 20 } }`.
- **Performance settings** (`solver` in `configs.json`; defaults suit most setups):

  | Key | Default | |
  |---|---|---|
  | `backgroundStep` | `true` | The physics step runs on its own thread. `false`: on the main thread, as in V1.1. |
  | `collisionDistance` | `1000` | NPCs farther than this from the camera skip collisions. `0`: all collide. |
  | `physicsThreads` | `0` | Threads the physics may use. `0`: half your CPU's threads. |
  | `lowFpsMaxSubSteps` | `0` | Below `lowFpsThreshold` fps, at most this many physics steps a frame. `0`: no cap. |
  | `anchorLooseChains` | `true` | A simulated chain with no joint to anything animated is pinned at its top bone. |
  | `brokenBoneNet` | `true` | A bone the solver breaks is put back and stopped. |

- **Overrides**: a file at `F4SE\Plugins\4SMP\overrides\<path>` is used instead of `Data\<path>`. For example
  `overrides\Meshes\A-Body\body\MaleBody.xml` replaces A-Body's XML without touching A-Body.
- **`defaultBBPs.xml`**: maps shape names to an XML, for meshes that don't name one.

## Known limitations

- **A-Body's penis against the legs** can make the penis chain jitter or fly out. 4SMP works around it by
  default: the settings page's "A-Body: Penis Doesn't Collide With Legs" (on) makes those two collision bodies ignore
  each other; everything else collides as A-Body intends. The cause is still being looked for.
- **Many NPCs:** the physics step runs beside the game, so the frame rate barely changes with the number of simulated
  NPCs (one test: 29 fps with 5-9, 26 fps with 30 or more). Building an NPC's physics still takes 8-12 ms on the
  main thread, once, when it comes into range; 4SMP builds at most one a frame.
- Physics results show one frame late (as in Skyrim's FSMP), moved along with the body so it isn't visible.
- An NPC gets face or hair physics only if 4SMP has seen it attach an outfit or body (nearly all do).
- Not ported from FSMP: its console commands (`smp ...`), its in-game menu, its NIF checks, wind (off by default),
  first-person physics.
- Tested on one setup: Fallout 4 1.11.240 (Steam), F4SE, Mod Organizer 2, with LooksMenu, A-Body, TWB SMP, SMP
  Head, Modular SMP Hairstyles and 4Stim. Anything else is untested, not unsupported.
- V2 was tested on AE (1.11.240). OG and NG use V1.1's checked addresses but weren't tested again.
- OG (1.10.163) and NG (1.10.984): new in V1.1. OG was tested in game (GOG 1.10.163, F4SE 0.6.23); NG has not been.
  Every address was checked against those versions' Address Library files, and 4SMP checks them again when the
  game starts (its log lists each one).
- OG on GOG: GOG's installer dates the vanilla archives (`Fallout4 - *.ba2`, `DLC*.ba2`) at install time, so loose
  mod files older than your install lose to vanilla (with `bInvalidateOlderFiles=1`). If a skeleton or body mod
  seems ignored, set those archives' dates back (Steam ships them dated 2008).

## Reporting a problem

Turn on **Verbose Log** in the settings page, reproduce the problem, and send
`Documents\My Games\Fallout4\F4SE\4SMP.log` (and the crash log if the game crashed).

## Credits

See CREDITS.md.
