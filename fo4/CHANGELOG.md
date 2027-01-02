# Changelog

4SMP (called FO4SMP until V1.1), Faster HDT-SMP for Fallout 4. Releases are numbered V1, V2, V3...; a fix after a release adds .1, .2... (V1.1). Dates are when a change was tested in game (`TEST_RESULTS.md`).

## V2 (27 December 2026)

### Not tested in game yet (2 January 2027)

- Faces the game rebuilds in place get their bones back at once instead of after a second (or never, for NPCs 4SMP
  only places); NPCs with a physics face are looked after out to 8,000 units whatever they wear.
- Simulated bones are carried by the animated bone they hang from (head, chest) between the step and the write, not by
  the skeleton as a whole; a teleport no longer counts as an explosion or leaves a stale reference.
- On vehicles, linear damping is measured against the actor's own motion (none of it below 300 units/s, all of it from
  600): air drag pressed breasts into the chest.

Fallout 4 1.11.240 (AE) tested in game, 21-27 December 2026. OG and NG use the same addresses as V1.1 and weren't
re-tested.

### Stability

- **Build with MSVC 14.44 (the Visual Studio 2022 toolset).** Bullet built by MSVC 14.51 or 14.52 (Visual Studio
  2026) solves wrongly: bones flew off at a million times the right speed (shown by replaying captured physics in
  the game and outside it). Most of V1.1's explosions, penis "helicoptering" and dead-NPC blowups were this.
  `build.bat` picks the newest installed 14.4x and builds the dependencies with it; CMake warns on 14.5x.
- A bone the solver breaks (non-finite, or faster than 10,000 units/s) goes back to where it was at the start of the
  substep and stops; joints the solver broke switch back on. Healthy bones are untouched (`solver.brokenBoneNet`).
- Soft contacts: simulated bones push against animated ones, and against each other, like a stiff spring instead of
  a hard wall, so a bone pressed between two bodies doesn't get shot out.
- Physics on dead NPCs is back on by default (`smp.skipDeadActors` false): their explosions were the compiler.
- A bone whose node the game left far from its body (seen on GT Softbody bodies built just after a cell load, 2,000
  units away) is read from its parent instead, and the node put right.
- No spring on a locked joint axis; the floor square doesn't push up bones already under it; a joint is never
  stretched more than 6 units past its length when first seen (the leash).
- Face shapes fall back to the NIF's vertex positions when the game's buffer holds garbage.

### Performance

- **The physics step runs on its own thread** (`solver.backgroundStep`, on) while the game makes the next frame. On
  the main thread 4SMP now costs 0.3-1.1 ms a frame with 5-30 NPCs (it was 10-15 ms with 20). Results are written
  the next frame, moved by how far each skeleton walked or turned meanwhile, so nothing trails behind.
- NPCs farther than 1,000 units from the camera keep their physics but skip collisions (`solver.collisionDistance`).
- The step uses at most half the CPU's threads, leaving the game the rest (`solver.physicsThreads`).
- At most one NPC is built a frame; two or three builds landing in one frame were 20-40 ms stutters.
- An NPC keeps physics at least 45 s once chosen, and one pushed out of the nearest set waits a minute before it can
  come back (unless it comes within 1,000 units): in towns the same NPCs swapped in and out every few seconds.
- Optional: below a frame rate, cap the substeps a frame (`solver.lowFpsMaxSubSteps`, off by default).

### Bodies, faces, vehicles

- **Vehicles:** a skeleton moving faster than 700 units/s (a Vertibird, a modded car or motorcycle) carries its bones
  along, so breasts and genitals don't stretch behind or clip through the seat. Getting off resets the physics.
- **Helper nodes:** nodes a body's NIF has but no skin uses (GT Softbody's anchors) are made by 4SMP under their NIF
  parent, as Skyrim's FSMP does, so XMLs that name them work. GT Softbody's breasts, butt and vulva no longer fall
  to the floor.
- Unusual bodies: an added bone whose NIF parent is nowhere is placed from the skin's bind data instead of at the
  feet; a simulated chain with no joint to anything animated is pinned at its top bone instead of falling for ever
  (`solver.anchorLooseChains`). Both are logged.
- Face bones follow their own face mesh's bind data; a face bone's stored pose is never worked out from an unplaced
  parent; NPCs' face and added bones are placed 0.1 s after their 3D appears.
- A crash on a freed anchor node (outfit change) is fixed.

### Settings and logs

- New `configs.json` keys under `solver`: `backgroundStep`, `collisionDistance`, `physicsThreads`,
  `lowFpsMaxSubSteps`, `lowFpsThreshold`, `anchorLooseChains`, `brokenBoneNet`, and the test switches
  `singleThreaded` and `simdSolver`. A build no longer overwrites an existing `configs.json`.
- The timing line splits each frame's physics into read, collision, solver, integrate and write; build lines split
  each build into reading, the XML and the shapes.
- Physics capture: when the solver breaks a bone, its group is written to `4SMP-capture-N.txt` (up to three a
  session) and solved again in the game, for reports.

## V1.1 (20 November 2026)

- **Renamed to 4SMP** (25 November 2026): `4SMP.dll`, `4SMP.log`, `F4SE\Plugins\4SMP\`, MCM page "4SMP Physics".
  MCM settings saved by FO4SMP are read until a setting is changed; the log warns if an old `FO4SMP.dll` is still
  loaded. The source repository keeps its name.

Fallout 4 OG and NG. One `FO4SMP.dll` for 1.10.163 (OG), 1.10.984 (NG) and 1.11.240 (AE); it works out which one is
running.

- **OG (1.10.163) and NG (1.10.984) support.** Every address FO4SMP uses has an ID for each runtime, checked against
  each executable and Address Library file (`ADDRESSES.md`, "OG and NG"). OG's F4SE (0.6.x) can load the plugin.
- The address check at load reads the running game's Address Library file and checks OG functions against OG's own
  first bytes.
- The frame and armor hooks find their places in the game's code at load instead of using fixed offsets. On AE they
  find the same three places as V1. OG has one of the two armor calls in a separate function, which is hooked too.
- Fix: the pause check read the wrong field of the game timer. In some games that field isn't 0, and V1 then
  treated the game as paused for good after the first load: no physics for anyone (seen in a 4Stim tester's game).
  It reads the timer's disable count now.
- Fix (OG): the console report would have used the wrong print function on OG.
- Fix (OG): bodies weren't simulated on most NPCs: OG creates a skeleton's bone nodes only when something asks for
  them, so FO4SMP didn't find them. It now asks the game for a bone it can't find (tested: 31 NPCs built in Diamond
  City).
- Verbose log: every explosion and rejected bone pose is logged, not just the first 40 / 60. Contact reports say the
  impulse shown is the velocity impulse only (the solver's overlap push isn't recorded).
- Tested in game on OG (1.10.163, GOG, F4SE 0.6.23) and AE (1.11.240, Steam, F4SE 0.7.9): loading, the address
  check, both hooks, NPC bodies, outfit change, save/reload, LooksMenu. **NG (1.10.984) is untested**: its addresses
  were checked against its Address Library and executable layout, and FO4SMP re-checks them at load.

## V1 (9 November 2026)

First release. Fallout 4 1.11.240 (Steam) only.

### Physics

- FSMP's physics core and XML format on Fallout 4: bodies, outfits, heads and hair from the physics XML their mesh
  names (`HDT Skinned Mesh Physics Object`), or from `defaultBBPs.xml`.
- The player and NPCs. NPCs: the nearest up to `maximumActiveSkeletons` - 1 within 2,000 units are simulated, with
  hysteresis so they don't drop in and out; others within 8,000 units keep their bodies' rest shape.
- Head parts: SMP Head and SMP hairstyles, on bones made for each actor (the game shares face bones between actors).
- Off-screen NPCs pause after a second out of view and resume when seen.
- Paused with the game's pausing menus.
- Rebuilt on outfit, body or hairstyle change, and from scratch when a save loads.
- Protection against explosions: a bone flung far from its parent is put back; an NPC that keeps exploding is
  rebuilt without collisions, then left without physics for a while. Ground planes collide only with their own
  skeleton. Armor racks and other skeletons without the body's bones keep their rest shape.

### Files

- Physics XMLs and meshes read loose or from BA2 archives.
- User overrides: `F4SE\Plugins\FO4SMP\overrides\<path>` replaces `Data\<path>`.
- `userConfigs.json` beside `configs.json` for your own settings.
- Each physics XML checked against FSMP-Validator's schema (shipped); problems logged once.

### Scripts and settings

- DynamicHDT: `ReloadPhysicsFile`, `SwapPhysicsFile`, `QueryCurrentPhysicsFile`, `TogglePhysics`, `ResetPhysics`,
  `HasPhysicsSystem`, `IsSoftSuspended`. Swaps made with "persist" are kept in the save.
- MCM page: NPC physics, NPC count and distance, pausing off-screen NPCs, face and hair physics, the A-Body
  penis/legs workaround (on by default), verbose log.

### Known limitations

See the readme: A-Body's penis-vs-legs collision (worked around by a setting, on by default), frame time with dozens of NPCs, FSMP
features not ported (console commands, in-game menu, NIF checks, wind, first person).

## Development history

0.1-0.3 (7-8 November 2026): milestones 1-5, 45 test runs; every run, what it showed and what changed after it is in
`TEST_RESULTS.md`.
