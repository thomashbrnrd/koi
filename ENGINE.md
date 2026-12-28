# Engine notes

Where Koï's own engine stands. Koï 0.2.0 still uses seedds/nxnative; nothing here is released yet.

*Last updated: 2026-12-28.*

## Direction

Koï moves to an engine of its own, built in, for the Mac first and Windows soon after. It is native code only: no emulator.

Two different projects are called nxnative:

| | [seedds/nxnative](https://github.com/seedds/nxnative) | stonejing/nxnative |
| --- | --- | --- |
| Runs on | Apple only (graphics written for Metal) | macOS, Windows, Linux (Metal and Vulkan) |
| Game code | run directly on ARM64 | run directly on ARM64 (`nce`), or translated through LLVM (`ir`) for PCs |
| 32-bit games | yes | no |
| Licence | MIT | MIT, with a GPL-3.0 shader part taken from Eden |
| Role | what Koï uses today | the base of Koï's engine |

Our copy is the `koi` branch of `koi-engine`, a local repository that is not published.

**Koï switches only when the new engine does at least as well on the same games.**

## Games tried

On the same Mac, with the new engine. Sound and a real controller have not been tested on any of them.

| Game | State | Still open |
| --- | --- | --- |
| Mario Kart 8 Deluxe | Playable: a whole race, its results and the start of the next one, 60 fps for most of it | Slower views on battery (44 fps at worst); one kart drawn black once |
| Zelda: Breath of the Wild 1.9.0 | Starts, in French; Link moves in the first room at about 57 fps on mains power (dips to 26 to 45) | Outdoors not reached; memory grows (2.8 to 3.4 GB in two minutes) |
| GRID Autosport | Intro movies and menus at about 60 fps, right colours; 18 two-minute sessions without a crash | Stuck on the name screen, so no race yet |
| New Super Mario Bros. U Deluxe | Does not start: 32-bit game | Needs 32-bit support |
| Fire Emblem Engage | Cannot be tried: our file holds only the update, not the game | The base game |

Mario Kart 8 Deluxe, measured before the latest graphics and thread changes:

| | Frame rate | CPU (one core = 100 %) | Memory |
| --- | --- | --- | --- |
| seedds/nxnative | 59.8 to 60 fps | 60 % | 2.8 GB |
| New engine, direct | 59.9 fps | 66 % | 2.6 GB |
| New engine, translated (the way PCs need) | 60.0 fps | 82 % | 2.7 GB |

All three games that start were run again on 2026-12-28 with the engine as it is now. The Mac was on battery in low power mode for these runs, which makes both the processor and the graphics about 1.7 times slower: compare frame rates only between runs made in the same conditions.

### Against the emulators

Mario Kart 8 Deluxe 3.0.4, the title's demo race, one run each (the circuit is random, so this gives an order of magnitude):

| | Frame rate | CPU (one core = 100 %) | Memory | Before the first race |
| --- | --- | --- | --- | --- |
| New engine | 60 fps | 52 % | 2.7 GB | one pause of 3 to 4 seconds |
| Ryujinx 1.4.0 | 60 fps | 132 % | 7.9 GB | 6 min 30 of shader preparation |
| Eden v0.2.1, almost empty cache | 1 to 60 fps | 200 to 300 % | 2.1 GB | freezes of 30 to 40 seconds, then a crash |

## Overlapping the frames

With `NX_ASYNC_SUBMIT=1` and `NX_ASYNC_FENCE=early`, the game prepares a frame while the graphics chip draws the one before. Zelda's `game.toml` asks for it; earlier measurements started the engine without that file, so without it.

| Zelda, first room, about 3,380 draws a frame | Runs | Median |
| --- | --- | --- |
| Without overlap | 47.6, 52.6, 54.0 fps | 52.6 fps |
| With overlap | 51.5, 57.0, 57.5, 58.5 fps | 57.3 fps |

- **The mode was not safe on the Mac.** The Vulkan side copies what a draw reads; the Metal side lets the chip read the game's memory in place, and the game was already writing the next frame there. In Zelda, 6 % of the constants and 27 % of the storage buffers changed before they were read. The more aggressive `ahead` mode lost the fog this way.
- **Now** data is copied until its pages have stayed unwritten for 4 frames; meshes are then read in place, and so is what the chip itself is writing. A trial check found nothing overwritten in 519,213 reads of Zelda and 126,989 of a Mario Kart race. One case remains possible: data still for a long time, then rewritten, can be wrong for one frame.
- **Constant buffers**: the shader translator now records how much of each buffer a shader reads, so only that is copied. 93 % of Zelda's are known. One Zelda buffer of 64 KB is indexed by a vertex value and is still copied whole, about 15 MB a frame.
- `ahead` gives the right picture now, but is no faster than `early`.
- Mario Kart and GRID already hold 60 fps without overlap, so it stays off for them. Both were checked with it on: 60 fps, right picture (only the title screen for GRID).

## Preparing a game without Xcode

Shown to work on Mario Kart, Zelda and GRID. Nothing is compiled for a game any more:

1. **One engine for every game.** `nx.py nce <title> engine` builds `koi_engine` once, with no game in it. `nx.py nce <title> pack` rewrites the game's code into a folder, in about 4 seconds for a module of 20 MB. The engine reads that folder at start (`NX_GAME_PACK`).
2. **Allowed by macOS.** The game's code goes into `MAP_JIT` memory at its fixed addresses. This works with the hardened runtime and the `allow-jit` entitlement.
3. **Graphics effects (shaders) are translated during the game**, then compiled by macOS itself. No earlier run is needed to collect them. The result was byte for byte that of the offline tool on the 1,418 shaders of Mario Kart.

The cost is one long wait the first time a big scene loads: about 20 to 25 seconds for a Mario Kart race or Zelda's first room. macOS keeps the result, and the next launches pause for 1 to 3 seconds. Drawings whose shader is not ready yet are skipped for a moment.

Still needed on the Mac today: Python, for unpacking a game and rewriting its code. The engine also has to carry its libraries (SDL, SPIRV-Cross, codecs), signed with the app.

## What we fixed

- **Zelda crashed at start**: the graphics API version depends on the SDK the game was built with. SDK 11 and later need 55.15, which `nx.py new` now writes by itself.
- **Zelda at 18 fps**: a texture was copied for every draw. The copy is now reused until the next barrier.
- **GPU faults**: a texture was freed while the GPU was still reading it. It is now released once the GPU is done. None seen since.
- **Freeze at start (GRID, 2 starts in 8)**: a thread waiting on the clock held the only core another one could use. It now moves to a free core; 14 starts in 14 were fine afterwards.
- **Wrong colours**: the BGR texture formats were numbered one too low, and copies into 3D textures ignored the depth plane.
- **Intro movies**: the picture layout was not filled in for one form of the call, and the end marker was decoded as a picture.
- **GRID crashed in its intro movies** (about one two-minute session in four): two mistakes in the game's own movie code, harmless with the console's timing. A sound buffer was too small for what was written into it, and a stream was read before its queue existed. Both are corrected in the game's code as it is prepared (`WORDS` in `games/grid/patches.py`; the translated build has only the first one).
- **Zelda slowed down minute after minute**: a texture the game closes twice was filed twice, in a list that grew without end and was searched at every draw. It could also lose its picture when used again. The frame rate now stays level. The bug is in stonejing/nxnative too.
- **Fences inside command lists were never signaled**: the wrong field of the record was read, on Metal and on Vulkan. Mario Kart stayed on its title screen when frames overlapped. The bug is in stonejing/nxnative too.
- **On-screen keyboard inside a game**: a simple version accepts the suggested name, or "Koi" when there is none.

## Open problems

1. **GRID, name screen**: the name is filled in, but no button works afterwards. Keeping the keyboard open longer, or closing it more slowly, changes nothing.
2. **32-bit games**: seedds/nxnative translates them ahead of time. Its approach is the one to study; older versions of stonejing/nxnative also had some support.
3. **Licence**: Koï is MIT. The shader translator, now needed inside the engine, is GPL-3.0. This has consequences for how Koï is distributed, so it needs a decision before any release.
4. **Not tested**: sound, a real controller, sessions longer than a few minutes.

## Next steps

1. Decide on the licence.
2. Finish one-click preparation: do without Python, compile shaders ahead during preparation, gather the libraries.
3. Test sound and a controller, then compare again with seedds/nxnative on mains power.
4. Replace seedds/nxnative in Koï, once the condition above is met.
5. Windows.
