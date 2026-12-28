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
| Mario Kart 8 Deluxe | Playable: 59.9 fps over most of a race | End of race and results not seen; one kart drawn black once |
| Zelda: Breath of the Wild 1.9.0 | Starts, in French; Link moves in the first room, 33 to 60 fps | Outdoors not reached; frame rate |
| GRID Autosport | Intro movies and menus at about 60 fps, right colours | Stuck on the name screen; crashes on some starts, see below |
| New Super Mario Bros. U Deluxe | Does not start: 32-bit game | Needs 32-bit support |
| Fire Emblem Engage | Not tried | |

Mario Kart 8 Deluxe, measured before the latest graphics and thread changes:

| | Frame rate | CPU (one core = 100 %) | Memory |
| --- | --- | --- | --- |
| seedds/nxnative | 59.8 to 60 fps | 60 % | 2.8 GB |
| New engine, direct | 59.9 fps | 66 % | 2.6 GB |
| New engine, translated (the way PCs need) | 60.0 fps | 82 % | 2.7 GB |

**To do before trusting these tables:** run Mario Kart and Zelda again with the current engine. The thread, texture copy and colour format changes made for GRID have only been run with GRID.

## What we fixed

- **Zelda crashed at start**: the graphics API version depends on the SDK the game was built with. SDK 11 and later need 55.15, which `nx.py new` now writes by itself.
- **Zelda at 18 fps**: a texture was copied for every draw. The copy is now reused until the next barrier.
- **GPU faults**: a texture was freed while the GPU was still reading it. It is now released once the GPU is done. None seen since.
- **Freeze at start (GRID, 2 starts in 8)**: a thread waiting on the clock held the only core another one could use. It now moves to a free core; 14 starts in 14 were fine afterwards.
- **Wrong colours**: the BGR texture formats were numbered one too low, and copies into 3D textures ignored the depth plane.
- **Intro movies**: the picture layout was not filled in for one form of the call, and the end marker was decoded as a picture.
- **On-screen keyboard inside a game**: a simple version accepts the suggested name, or "Koi" when there is none.

## Open problems

1. **GRID, memory fault near the end of the intro movies** (about frame 575). It has stopped several starts, and the end-of-movie fix did not cure it: six short starts were fine, then the next one crashed. Cause unknown.
2. **GRID, name screen**: the name is filled in, but no button works afterwards.
3. **32-bit games**: seedds/nxnative translates them ahead of time. Its approach is the one to study; older versions of stonejing/nxnative also had some support.
4. **Licence**: Koï is MIT. Shipping the GPL-3.0 shader part has consequences for how Koï is distributed, so this needs a decision before any release.

## Next steps

1. Fix GRID's memory fault, then run every game again.
2. Prepare a game in one click, without Xcode or any other tool to install.
3. Replace seedds/nxnative in Koï, once the condition above is met.
4. Windows.
