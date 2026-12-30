# Mario Kart 8 Deluxe

What is known about this game: its state, its figures, what made it faster, and what was tried for nothing. What serves every game is in [ENGINE.md](../../../ENGINE.md). **Update it in the same commit as the change; date the figures and name the version.**

*Last updated: 2026-12-30, after Koï 0.13.2.*

## State

Playable, alone and with four players on the split screen. A whole race, its results and the next one; the Booster Course Pass opens (its tracks come with the update).

Still open:

- On a Mac: slower views on battery (44 fps at worst); one kart drawn black once.
- One audio effect is missing (type 3, the delay).
- Unplugging a controller during a race does not pause it.
- A crash seen once on Windows, as the game started in Koï with a trial engine and four simulated controllers: in the window's own loop (`ui_run`), its cause unknown. 41 more starts did not bring it back. Koï keeps the logs of the 10 starts before: `run/log.1.txt` is the latest.
- Not tried: a real controller, sound by ear, an AMD or Intel graphics card.

## Figures

### PC: Ryzen 5 5600, RTX 4060, Windows 11

| Version | Case | Mean | P50 | P95 | P99 | Longest | CPU | Video memory |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 0.12.2, 30 s | alone, 1080p | 60.0 fps | 16.7 ms | 17.3 ms | 17.6 ms | 20.5 ms | 64 % | 628 MB |
| 0.12.2, 30 s | alone, 4K | 60.0 fps | 16.7 ms | 17.2 ms | 17.5 ms | 18.4 ms | 69 % | 1,069 MB |
| 0.8, 49 s | alone, 1080p | 60.0 fps | 16.7 ms | 17.2 ms | 17.4 ms | 23.1 ms | 74 % | 1.1 GB |
| 0.8, 49 s | alone, 4K | 60.0 fps | 16.7 ms | 17.2 ms | 17.4 ms | 20.5 ms | – | 1.5 GB |
| 0.8, 49 s | four players, 1440p | 60.0 fps | 16.7 ms | 18.2 ms | 18.8 ms | 24.8 ms | 102 % | 1.1 GB |

One run each, on the first track. CPU: 100 % is one core. Memory: 2.4 GB, 2.5 with four players. Key press to screen, in the pause menu with 0.8: 67 ms at the median, 85 at P95.

With less memory (0.13.3, 2026-12-30, 30 s a run): part of the PC's 16 GB is locked, Chrome, Discord and Steam closed.

| Memory left | Case | Mean | P99 | Longest | Above 25 ms |
| --- | --- | --- | --- | --- | --- |
| 16 GB | 1080p | 60.0 fps | 17.6 ms | 18.8 ms | 0 |
| 8 GB | 4K | 60.0 fps | 17.5 ms | 20.3 ms | 0 |
| 6 GB, the worse of two | 1080p | 60.0 fps | 17.7 ms | 22.0 ms | 0 |
| 4 GB, the worse of two | 1080p | 59.7 fps | 19.8 ms | 57.1 ms | 7 |

At 4 GB, Windows keeps most of the game on the disk (150 to 540 MB of it in memory): a hard disk would do worse.

Against Ryujinx 1.4.0, the same day, 1080p, full screen, same save and inputs, caches ready, 20 s, two runs each:

| | Here | Ryujinx |
| --- | --- | --- |
| Frame rate | 60 | 60 |
| P99 | 17.8 ms | 17.5 ms |
| Longest frame | 19 ms | 35 ms |
| CPU | 65 % | 150 % |
| Memory | 2.4 GB | 6.1 GB |
| Video memory | 631 MB | 716 MB |
| Launch to title | 4.5 s (the engine alone) | 22 s |
| Longest pause, first launch without caches | 182 ms | 172 ms |

### Mac

Before the latest graphics and thread changes, 2026-12-28:

| | Frame rate | CPU | Memory |
| --- | --- | --- | --- |
| seedds/nxnative | 59.8 to 60 fps | 60 % | 2.8 GB |
| This engine, direct | 59.9 fps | 66 % | 2.6 GB |
| This engine, translated (the way PCs need) | 60.0 fps | 82 % | 2.7 GB |

Version 3.0.4, the title's demo race, one run each (the circuit is random, so an order of magnitude):

| | Frame rate | CPU | Memory | Before the first race |
| --- | --- | --- | --- | --- |
| This engine | 60 fps | 52 % | 2.7 GB | one pause of 3 to 4 seconds, since cut to 0.3 to 0.5 |
| Ryujinx 1.4.0 | 60 fps | 132 % | 7.9 GB | 6 min 30 of shader preparation |
| Eden v0.2.1, almost empty cache | 1 to 60 fps | 200 to 300 % | 2.1 GB | freezes of 30 to 40 seconds, then a crash |

At 2560x1440 with 0.13.2, races stayed at 60 fps but for a few stretches of seconds at 45-57, when several karts drift, boost or burn. The game then lights each kart anew: two passes of 32x32 and 16x16 a kart, up to 66 a frame, and a pass costs the card some 40 µs however small. They are now drawn together ([ENGINE.md](../../../ENGINE.md), "Small passes"). The start on DK Summit, the same frame replayed, gives the same picture:

| | Passes | GPU |
| --- | --- | --- |
| 0.13.2 | 85 | 4.8 ms |
| Small passes together | 38 | 2.8 ms |

A long stretch of that track after the change (3 min, driven by the game, the engine in its own window): 59.8 fps, 6.4 ms of GPU on average, 7.9 at most. At 3840x2160, 28 s of it: 59.6 fps before, 59.4 after, with the card at a lower clock (step 5.6 of 15, then 3.7). macOS lowers the card's clock when it has time to spare, so compare the milliseconds of a race with care.

In Koï at 2560x1440, a player at the wheel on DK Summit (2026-12-30, one session each: part of the race, then all of it):

| | Busiest stretches | Passes a frame, at most (over 2 s) | Longest frame in the race |
| --- | --- | --- | --- |
| 0.13.2 | 45 to 50 fps | 169 | 36 ms |
| 0.13.3 | 60 fps, as the rest of the race | 45 | 25 ms |

Two short dips are left before the race, in the menus and as the track loads: half a second at 44 fps, and one frame of 0.16 s.

Four players on DK Summit with 0.13.3 (2026-12-30, one run each, 62 s of the first lap, simulated controllers with the game's driving aids, the engine in its own window):

| | Frame rate | GPU, mean | GPU, at most | Longest frame, saved pictures aside |
| --- | --- | --- | --- | --- |
| 2560x1440 | 59.8 fps | 6.7 ms | 7.3 ms | 26 ms |
| 3840x2160 | 59.9 fps | 7.7 ms | 8.9 ms | 21 ms |

Each player sees 30 images a second: the game draws the two upper views in one frame and the two lower ones in the next (four frames in a row compared). One pause is left as the race loads: 0.14 s at 1440p, 0.36 s in 4K.

The game picks its own size for a race (1440x810 to 1600x900), which Koï multiplies by 1.33 for 1440p.

## What made it better

| What was wrong | Cause and fix | Gain |
| --- | --- | --- |
| The race start stood still (PC) | Every texture of the track was sent at its first draw, plus three times the same 32 MB of zeros (a shadow target read before it is drawn). Zeros are now a clear on the card, and compressed textures go a few at a time while the level loads (`upload_ahead`, `nvn/vulkan/textures.c`) | 0.46 to 0.12 s, then 0.13 to 0.17 s where the card draws the whole track for the first time |
| Video memory (PC) | Empty reserves: upload buffers of 64 MB, now 16 and given back when idle | 1,149 to 631 MB |
| First race at 3 fps for 5 seconds (PC) | Its effects were built as they came. The list noted on the Mac (`mtl_pipelines.bin`) is built during the title screen: 2,353 in 6 s | gone |
| Pause as a race loads (Mac) | Look-ahead, list of effects, every shader translated beforehand: [ENGINE.md](../../../ENGINE.md#removing-the-pauses) | 4.0 to 8.2 s, now 0.33 to 0.45 s |
| Up to 1.6 s of pause as a track loads for the first time (Mac) | The list of effects held 2,358, noted on a few tracks: some 200 were missing on each new one. It now holds those of more tracks, noted in real play (2026-12-30). On the PC, twice as many take 5.6 s once, during the title screen, and 250 to 330 MB more memory; the first race stays at 60 fps | to measure on a new installation |
| Walls bright blue on some tracks (PC) | The game draws 2 of the 5 levels of its light cubes, and shades with a little of the third, which held what an older picture had left. Such pictures now start cleared, as on the console | fixed |
| Patches of the sky flicker pink on Sky-High Sundae (Mac) | Two skies are drawn at the very end of the depth range, the blue one over the pink one. Some pixels came out just short of it, and the blue one lost there. Such draws are now pushed to the end (`find_far_plane`, `nvn/metal/exec.m`) | fixed |
| "Start Race?" and the driver list of MKTV on a pink background instead of the blurred menu (Mac) | Over 8 pictures share that memory, and only 8 were looked at to find the newest (`storage_sync`) | fixed |
| Cup icons and countdown blue instead of yellow | RGB565 pictures had red and blue swapped | fixed |
| Multiplayer menus stuck | The game waits for the system's controller screen to take the focus and give it back; our answer came without either | fixed |
| Stuck on the title when frames overlap | Fences inside command lists were never signaled: the wrong field was read | fixed; overlap stays off, 60 fps without it |

Before Koï, in stonejing's engine (their version 4.0.1, their PCs), useful to know:

- **The logic counts frames, not time**: each one is 1/60 s, measured by slowing the game to 30 fps. Unlocking the frame rate only makes it fast forward. More than 60 fps would need every step of the game changed, or images made in between.
- **The road was black**: the game writes its normals in one format and reads the same memory in another as a shadow. Pictures that share memory are now copied to each other (`storage_sync`).
- **White signs and karts in 4K**: a reflection probe started from recycled video memory, where the game had cleared its own. A new target now starts from the game's memory (`linear_target_from_storage`).
- **Blocks in the glow, in 4K**: the small glow targets must keep the game's size (`scale_min_width`).
- **The last frame of a track's loading**, 2 s to 0.3 s on their PC: memory imports (Windows walked gigabytes for each), builds waited for one millisecond at a time, textures unscrambled by several threads.

## Tried for nothing

- **"texture type mismatch" in the log** (2026-12-30): some particles read a cube reflection, and the game leaves a flat picture in its place. Its strength, read during a race on the first track (PC), is 0 in both shaders: the empty picture changes nothing. Other tracks not checked.
- **Unscrambling textures on the graphics card** (stonejing): right picture, but slower as a track loads, 388 to 580 ms against 250 to 317. Off by default, `NX_GPU_DESWIZZLE=1`.
- **For the black road** (stonejing): conditional rendering, a tolerance on the depth test, draws lost without a word, the code translator. None was the cause.
- **For the white signs** (stonejing): the texture pack, the automatic clears, `storage_sync`, effects still being built. A captured frame does not show the defect: it starts from a saved state.

## Measuring again

`tools/measure/measure.sh race <name>` ([how](../../../tools/measure/README.md)). From the title: L+R, then A through single player to the first track, 14 s of introduction, then A held. 30 s in the race, full screen, with every image timed by Windows' own trace. Look at a picture of each run: one that stayed in a menu gives fine figures too. The first start after an installation is another measure: caches are empty.
