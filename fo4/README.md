# 4SMP (developer notes)

Players see the name **4SMP** (DLL, log, folders, MCM page, archive); the repository, CMake project and variables
(`FO4SMP_*`) and the C++ namespace keep FO4SMP (C++ names can't start with a digit).

Faster HDT-SMP (FSMP) ported to Fallout 4 with F4SE and Address Library: one DLL for 1.10.163 (OG), 1.10.984 (NG) and
1.11.240 (AE). This folder holds the
Fallout 4 build; FSMP's physics core (`../src/hdtSkinnedMesh`, XML reader, configs, patterns, the validator's XSD
check) is used from the upstream tree unchanged apart from one compile switch and the schema path.

- Player documentation (shipped in the archive): `package/F4SE/Plugins/4SMP/README.md`, `CREDITS.md`.
- Changes: `CHANGELOG.md`. Tests: `TEST_PLAN.md` (what to run) and `TEST_RESULTS.md` (every run, with log evidence).
- Addresses and how each was verified: `ADDRESSES.md` (plus `src/Offsets.h`, checked by `src/AddressCheck.cpp` at load).
- Plan and audit: the claude.ai project doc `FSMP_FO4_PORT.md` and `../FO4_PORT.md`.

## State: V2 ready (AE tested in game; OG and NG as V1.1)

| Milestone | |
|---|---|
| 1. Loads | Address check, configs, physics world. |
| 2. Frame step | Hook on the main loop's call to `Main::OnIdle`; physics stepped every frame, paused with the game (`UI::numPauseGame`). |
| 3. A-Body on the player | FSMP's system builder ported (`src/game/Fo4System.cpp`), skin data from `BSSkin::Instance` / `BoneData` and the vertex buffer, outfit-added bones placed from the NIF. |
| 4. Armor and actors | Call-site hooks on `BipedAnim::AttachSkinnedObject`; NPC selection by distance with hysteresis, placement tier, staged quarantine of exploding NPCs, culling by camera view, reset on save load. |
| 5. Heads, hair, scripts, settings | Per-actor face bone nodes and head part physics (SMP Head, SMP hair), BA2 reading, DynamicHDT natives with co-save persistence, MCM page, XSD validation. |
| 6. Release | V1 (AE): this document set, quiet logging (verbose switch), release archive target, the test plan's pass. |
| 8. V2 | MSVC 14.44 build (14.5x miscompiles Bullet), background step, crowd settings, vehicles, helper nodes and the unusual-body nets, stale-node guard, one build a frame (`CHANGELOG.md`). |
| 7. OG and NG (V1.1) | Every ID as `{ OG, NG, AE }` (`src/Offsets.h`, `ADDRESSES.md` "OG and NG"); the address check reads the running game's Address Library file and checks OG's own first bytes; hook call sites found at load from the unwind table (`src/CodeScan.*`); `F4SEPlugin_Query` for OG's F4SE. |

Open problems: penis-vs-legs collision (stopgap on by default, to retest now the compiler is fixed); why the game
leaves GT Softbody's bone nodes far from the body (the stale-node guard handles it); female SMP Head mouths sway more
than male ones (same XML; the female head mesh's weights are the suspect). Next: physics that adapts to the body
(claude.ai project doc `4SMP_BODY_ADAPTIVE_PHYSICS.md`).

## Layout

| Path | |
|---|---|
| `src/main.cpp` | Plugin entry (F4SEPlugin_Version for NG/AE F4SE, F4SEPlugin_Query for OG's), logging, F4SE messages. |
| `src/AddressCheck.*`, `src/CodeScan.*` | Every address checked at load for the running runtime; call sites found in the game's code. |
| `src/FrameHook.*` | Main loop hook, pause detection, step and timing report. |
| `src/AttachHook.*` | Armor attach call sites; per-actor, per-slot physics attach records. |
| `src/PlayerPhysics.*` | Actors: selection, building, placement, faces, culling, explosions, DynamicHDT back end, settings. |
| `src/PhysicsWorld.*` | FSMP's world driver, contact diagnostics. |
| `src/Papyrus.*`, `src/Settings.*`, `src/Validation.*` | DynamicHDT natives and co-save, MCM settings file, XSD check. |
| `src/game/` | Fallout 4 layer: system builder, bones, bodies, skin reading, NIF reader, node creation, resource streams. |
| `package/` | Everything copied into the mod folder: configs, schema, docs, licences, MCM page, `DynamicHDT.psc`. |

## Build

Requirements: Visual Studio 2022 or 2026 (C++ desktop workload, with CMake and Ninja), vcpkg with `VCPKG_ROOT` set,
and **the MSVC v143 toolset (14.4x, Visual Studio 2022's; 14.44 tested)**. With Visual Studio 2026, add "MSVC v143 -
VS 2022 C++ x64/x86 build tools (v14.44)" in the installer's Individual components. MSVC 14.51 and 14.52 build a
Bullet whose solver gives wrong answers (bones fly off); FSMP pins 14.44 for the same reason. `build.bat` picks the
newest installed 14.4x (`set FO4SMP_MSVC=14.44` to choose) and the triplet builds the dependencies with the same one.

```
git submodule update --init --recursive
cd fo4
cmake --preset release -DFO4SMP_DEPLOY_DIR="<mod folder>" -DFO4SMP_FALLOUT4_DIR="<Fallout 4 folder>"
cmake --build --preset release
```

- `extern/CommonLibF4` is KeryoWolfe/CommonLibF4, branch `fo4smp/combined`, with two submodules of its own
  (commonlib-shared, dearmoddingui-api). After pulling a change of submodule URL: `git submodule sync --recursive`.
- `FO4SMP_DEPLOY_DIR` (optional): each build copies the DLL, PDB and `package/` there.
- `FO4SMP_FALLOUT4_DIR` (optional): the game folder with the Creation Kit's `Papyrus Compiler` and
  `Data\Scripts\Source` (with `Base`); compiles `DynamicHDT.pex`, copied into the deploy folder's `Scripts`.
- Release archive: `cmake --build --preset release --target release_zip` writes `build/release/4SMP-V<n>.zip`
  (mod folder layout) and `4SMP-V<n>-pdb.zip`. Releases are V1, V2...; a fix after a release adds .1 (V1.1): set `FO4SMP_RELEASE_NAME` and the numeric `VERSION` (1.1.0) in `CMakeLists.txt`.

The first configure builds FSMP's patched Bullet, oneTBB and spdlog (with `wchar`) through vcpkg.

`build.bat` does the routine build after the first configure: `git pull` (and submodules), the newest Visual
Studio's x64 tools if it isn't run from a Native Tools prompt, then `cmake --build --preset release`.
`build.bat zip` also makes the release archives, `build.bat nopull` skips the pull, `build.bat clean` deletes
`build/release` first (then configure again with the deploy folders).

## Checks without the game

- `tests/run-config-tests.sh`: FSMP's GlobalConfig suite plus a parse of the shipped `configs.json`.
- `tools/core-check/`: the physics core needs no game headers and nothing from the PCH beyond `src/PCH.h`.
- Syntax check against CommonLibF4: clang `-target x86_64-w64-windows-gnu -fsyntax-only` with MinGW's headers over
  every `src` file (see `TEST_RESULTS.md`, library swap). MSVC-only SIMD code in Bullet and FSMP's helpers can't be
  checked this way.

## Logging

`Documents\My Games\Fallout4\F4SE\4SMP.log`. By default: startup, builds, drops, selections, problems (a warning
repeated word for word is logged once), a timing line a minute. The MCM switch "Verbose Log" (`bVerboseLog` in
`MCM\Settings\4SMP.ini`) adds debug lines (every bone and constraint built) and the diagnostics from milestones
3-5 (geometry dumps, motion tracking, the player's bounds watch, every attach).
