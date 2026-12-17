# sloperinaGZ

A gz-style practice menu for **The Legend of Zelda: Ocarina of Time (Switch 2)**, built the way gz is:
freestanding C++23 code the game loads and runs itself (an exefs module, `subsdk9`, plus a build-specific IPS patch
to main). It works from Atmosphère's LayeredFS, an emulator's mod folder (Lichii / Eden: `load/`) or an offline
patcher.

Supported game versions are **1.0.0** (base) and **1.1.1** (update v131072), both under program
`0400486024DEC000`. Install both IPS files to switch versions automatically.

Source: [github.com/PracticeROM/sloperina](https://github.com/PracticeROM/sloperina). Website:
[practicerom.com/oothd](https://practicerom.com/oothd).

- [`docs/USAGE.md`](docs/USAGE.md): how to use it (quick start). [`docs/MANUAL.md`](docs/MANUAL.md): every menu and option.
- [`INSTALLATION.md`](INSTALLATION.md): installing it (with the installer or by hand), updating, removing, languages.
- [`docs/BUILDING.md`](docs/BUILDING.md): building and testing it, where things are, how it loads.
- [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md): the code's layers and rules, and how a feature plugs in.
  [`docs/TODO.md`](docs/TODO.md): open clean-up and refactor work.
- [`docs/FINDINGS.md`](docs/FINDINGS.md): how the game's data works and every problem solved so far (cause, fix,
  how it was found) and the approaches that don't work. **Start here if you want to work on it.**
- [`docs/COLLISION.md`](docs/COLLISION.md): the collision view (shelved): the plan, its cost, and the decoded
  collision file format.
- [`CONTRIBUTING.md`](CONTRIBUTING.md): the build and test routine. [`CONTRIBUTORS.md`](CONTRIBUTORS.md) and
  [`THANKS.md`](THANKS.md): who made it and special thanks.

Open the menu with **R + right stick down**. **L** selects, the D-pad moves and changes values, **R + D-left**
goes back. As in gz, every control can be rebound in **settings > rebind commands**.

## Features

- **link**: health, heart containers, rupees, age and reload map; position, speed and map; what Link wears (equips).
- **warps**: any map and spawn point, at once, with the game's own fade.
  For Banc Storage, choose **warps > banc storage**, then a category, map and start point.
  Selecting a start point only reserves it. Close the overlay and load a save from the game's **+** menu.
  To undo it before loading, choose **clear reservation**. For the Shadow Temple blue warp, select
  **overworld (adult) > graveyard > ShadowNocturne**.
- **scene**: the map's air walls drawn over the game (collision); where Link voids out; reload the map.
- **cheats**: infinite health, rupees, magic and ammo; 2x movement speed.
- **inventory**: items, equipment, collection (upgrades, strength, scale, magic), bottles, quest items, songs,
  dungeon items and small keys, all through the game's own code where it needs it.
- **watches**: gz's watch list: built-in watches (position, speed, angles, camera, input, timer, lag...) and
  memory watches, with display types, labels (gz's keyboard), show/hide, reordering and the wrench to see the value
  in memory; the box can go in any corner or anywhere.
- **save / memfile management**:
  - **save management**: a copy of the game's save folder on the SD card after each save, named and numbered
    archives on demand, and restoring one in place of the save.
  - **memfiles**: 5 in-memory snapshot slots (full GameData, unsaved session flags, map, time, Link and camera), with fast in-place same-map reloads.
- **debug**: heap, gz's memory viewer (edit, add watches, follow pointers), flag logging, the log and story (quest stages, tutorials).
- **settings**: language, menu size and background, the input display (gz's row or a Switch 2 Pro Controller),
  levitate (L3 toggle, held X/B up/down, release to hover), frame advance (L, L + L3 to run) with gz's pause icons, and gz's commands menu (**rebind commands**) to rebind every control
  (the menu's own buttons too).
- gz's log of what was done, bottom right.

## Layout

- `src/`: the module (C++23), in layers: `core/` (helpers), `platform/` (the console), `game/` (the game's
  systems and its addresses per build), `render/` (drawing), `app/` (the frame, the menu, settings, the remote
  control) and `features/` (what the menu offers). `src/game/generated/` is generated, by `tools/gendata.py`;
  `src/third_party/` holds zstd's decoder and stb_truetype.
- `src/host/`: PC programs: `mkips.cpp` makes the IPS patch, `nativepreview.cpp` draws sample panels to an image
  (`make nativepreview`). `lib/`: the linker script and the list of symbols the module may import.
- `tests/`: the host tests (`make test`, GCC 14 or newer), with the fakes they run on.
- `Makefile`, `docker-make`: the build (devkitA64, or the devkitpro/devkita64 Docker image). `VERSION`: the
  release number shown in the about menu; `CONTRIBUTORS.md`, `THANKS.md`: the credits.
- `data/`: the game's field names, hashes and types, story stages, warp and spawn points, air walls (derived from
  the game; inputs of `tools/gendata.py` and `tools/build_docs.py`; see `docs/FINDINGS.md` §1).
- `lang/`: the translation template (`tools/lang_template.py`).
- `docs/`: [`FINDINGS.md`](docs/FINDINGS.md), [`BUILDING.md`](docs/BUILDING.md),
  [`ARCHITECTURE.md`](docs/ARCHITECTURE.md), [`COLLISION.md`](docs/COLLISION.md),
  [`INSTALLATION.md`](INSTALLATION.md), and `reference/`, a browsable field / quest / tutorial reference
  (`reference/index.html`; rebuilt by `tools/build_docs.py`).
- `tools/`: development tools in Python (not needed to play; `tools/requirements.txt` lists what they need):
  - `gendata.py` regenerates `src/game/generated/` from `data/`; `lang_template.py` writes `lang/template.json`
    for translators; `build_docs.py` regenerates `docs/reference/`.
  - Reading the game's files from a dump (set `OOTMENU_NUP` to the `.nup`): `nupfs.py`, `byml.py`,
    `gamefiles.py`, `airwalls.py` (→ `data/airwalls.json`), `spawnstarters.py` (→ `data/spawn_starters.json`),
    `evdump.py` (event flows), `phive.py` (collision; see `docs/COLLISION.md`).
  - `re64.py`: static analysis of a dump of main (cross-references, disassembly with field names).
- `bin/`, `obj/`, `dist/`: build output (not in git).

The first version was a Python overlay for Lichii (ootmenu) that read and wrote the game's memory from outside;
FINDINGS.md still names its files where they're how something was found. It's in this repository's history
(commit `6d8cdba` and before) and archived next to it (`ootmenu-python-overlay-2026-11-09.tar.gz`).

No game files are included. The data files here are derived from the game and from community tools; you need
your own copy of the game.

## Licence

sloperinaGZ is free software under the GNU General Public License, version 3 ([LICENSE](LICENSE)), like gz.

## Credits

- Based on the work of OoT N64's Practice ROM, gz, by glankk. Font: Press Start 2P (codeman38, OFL).
- Link's health and the guest address mapping come from the oot26-tools Cheat Engine table
  (github.com/mrissaoussama/oot26-tools), which also provided the warp list.
- `.nup` layout from Hookshot's `nx2/nup.py`.
- Field titles from the onif save editor's demo save.
