# The Legend of Zelda: Breath of the Wild

What is known about this game: its state, its figures, what made it faster, and what was tried for nothing. What serves every game is in [ENGINE.md](../../../ENGINE.md). **Update it in the same commit as the change; date the figures and name the version.**

*Last updated: 2026-12-29, after Koï 0.13.1, game version 1.9.0.*

## State

From the opening to the Great Plateau, outdoors, in French, at the right speed and 60 fps on a walk.

Still open:

- Only the opening and the first outdoor area were tried: no village, no large forest, no fight, no add-on (they hold real files).
- A slight crackle: about one small break per second, where two 5 ms blocks of sound meet. The game's own effect often comes back late, and old sound is played instead. Two short gaps as well in 98 seconds.
- No motion control: motion puzzles should not be playable (not reached).
- 15 shaders in 15,574 are not translated.
- On the PC, a first visit stops for up to 0.3 s now and then (0.8, not measured again).
- On the PC, a few images of 22 to 28 ms in the busiest views. No single cause found.

## How it works

- **60 fps is ours**: the console's game runs at 30. It scales its time step by the vsyncs the last frame took, but never counts under 2. `patches.py` gives it the real count, so its speed stays right at 60, and when a frame is late.
- **Its scenes are 1600x900**, as on the console. "4K" draws them at 3200x1800, shown at 3840x2160.
- **Frames overlap** (`NX_ASYNC_SUBMIT=1`, `NX_ASYNC_FENCE=early` in `game.toml`): the game prepares one while the card draws the one before.
- **On the PC the processor sets the pace**: the card is about 40 % busy in 4K. Threads to know in a trace: 80 is the main one (core 0), 87 and 88 its helpers on cores 1 and 2, 120 to 122 workers of one priority (48) that share core 2.
- **Every thread asks for tiny numbers to be rounded to zero** (FPCR.FZ).

## Figures

### PC: Ryzen 5 5600, RTX 4060, Windows 11

A walk on the Great Plateau, the camera turning.

| Version | Case | Mean | P50 | P95 | P99 | Longest | CPU | Video memory |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 0.12.2, 30 s | 1080p | 60.0 fps | 16.6 ms | 18.2 ms | 19.7 ms | 24.5 ms | 238 % | 724 MB |
| 0.12.2, 30 s | 4K, the worse of two | 60.0 fps | 16.7 ms | 18.2 ms | 19.7 ms | 28.2 ms | 241 % | 1,165 MB |
| 0.8, 49 s | 1080p | 59.2 fps | 16.6 ms | 20.6 ms | 27.4 ms | 49.8 ms | 388 % | 0.9 GB |
| 0.8, 49 s | 4K | 59.2 fps | 16.6 ms | 20.6 ms | 29.8 ms | 38.4 ms | 365 % | 1.2 GB |

CPU: 100 % is one core. Memory: 3 GB. With the card held at 600 MHz (0.8): 59 fps at 1080p, 46 in 4K. With two cores and four threads: 50 fps at 1080p.

With less memory (0.13.3, 2026-12-30, 30 s a run): part of the PC's 16 GB is locked, Chrome, Discord and Steam closed.

| Memory left | Case | Mean | P99 | Longest | Above 25 ms |
| --- | --- | --- | --- | --- | --- |
| 16 GB | 4K | 60.0 fps | 19.4 ms | 21.5 ms | 0 |
| 8 GB, the worse of two | 4K | 60.0 fps | 20.3 ms | 32.3 ms | 2 |
| 6 GB | 4K | 60.0 fps | 20.1 ms | 26.3 ms | 1 |
| 6 GB | 1080p | 60.0 fps | 20.1 ms | 31.8 ms | 1 |
| 4 GB | 1080p | 60.0 fps | 21.4 ms | 25.2 ms | 1 |

Against Ryujinx 1.4.0, the same day, 1080p, full screen, same save and inputs, caches ready, 20 s, two runs each:

| | Here | Ryujinx |
| --- | --- | --- |
| Frame rate | 60 | 30 (the game's own limit) |
| P99 | 20 ms | 35 ms |
| Longest frame | 23 to 33 ms | 160 ms |
| CPU | 236 % | 208 % |
| Memory | 3.0 GB | 6.6 GB |
| Video memory | 724 MB | 716 MB |

"Here" for P99 and the longest frame: after the fix of the hitch of every second, three runs of 30 s or more.

### Mac

M4, 16 GB, macOS 27.2, in a window of 1920x1080, on mains. The same walk as on the PC, 30 s. Up to 0.13.1 the tall grass was missing, which made the work lighter.

| Version | Case | Mean | P95 | P99 | Longest | Above 25 ms |
| --- | --- | --- | --- | --- | --- | --- |
| 0.13.0 | 1080p | 60.0 fps | 17.8 ms | 18.2 ms | 34.0 ms | – |
| 0.13.0 | 1440p | 58.3 fps | 19.7 ms | 24.0 ms | 104 ms | 14 |
| 0.13.0 | 4K | 51.1 fps | 33.7 ms | 38.3 ms | – | about 260 |
| 0.13.1 (own pixels read directly) | 4K | 60.0 fps | 17.5 ms | 18.2 ms | 22.6 ms | 0 |
| after 0.13.1, with the grass | 1080p | 60.0 fps | 17.7 ms | 18.2 ms | 19.3 ms | 0 |
| after 0.13.1, with the grass | 1440p | 59.7 fps | 18.0 ms | 19.8 ms | 61.0 ms | 7 |
| after 0.13.1, with the grass | 4K, the worse of two | 59.6 fps | 19.1 ms | 23.4 ms | 31.1 ms | 8 |

0.10.0 at 1080p gave the same as 0.13.0. The first walk after an update makes the new effects: a few images of 40 to 85 ms, once.

Before: 60 fps at 1080p on a walk, 18 to 23 ms at worst, two frames near 50. Overlapping the frames, in the first room (about 3,380 draws a frame):

| | Runs | Median |
| --- | --- | --- |
| Without | 47.6, 52.6, 54.0 fps | 52.6 fps |
| With | 51.5, 57.0, 57.5, 58.5 fps | 57.3 fps |

## What made it better

| What was wrong | Cause and fix | Gain |
| --- | --- | --- |
| A frame of 30 ms every second (PC) | The main thread waited for 6 µs of work by thread 122, queued on core 2 behind a 22 ms job of thread 120, of the same priority. A thread now waits 1 ms at most behind an equal (`EQUAL_WAIT_NS`, `kernel64.c`) | over 30 s, frames above 25 ms: 12 to 17, now 0 to 2; P99 22-23 to 20 ms |
| Late images (PC) | One thread gives up its turn up to 1,900 times a frame, and each time a less important one was woken, only to be stopped again. A turn is now given up only to threads as important (`kernel64.c`) | 6 to 10 late images in 1,690, now 2 or 3; P95 20.4 to 18.6 ms |
| Tiny numbers (PC) | Each calculation was a call into the engine. The processor's own mode does it (`simd_host_fz`, `simd.h`) | main thread 46.8 to 37.6 % of a core. The hitches of the time did not clearly change |
| Calls through an address (PC) | One table for the whole game instead of a small cache per thread (`rt_dispatch`) | 8.8 to 3.6 % of the main thread, now at 36.1 % of a core |
| One 64 KB buffer copied whole 222 times a frame (PC) | The game changes 256 bytes of it between draws, and fills 431. The copy stops after the last byte in use, and an update drops only the copies it touches (`nvn/vulkan/exec.c`) | was 14.6 of the 15.6 MB copied a frame |
| 350 passes a frame closed and opened again (PC) | A draw reads what the one before drew. A barrier inside the pass is enough with `VK_KHR_dynamic_rendering_local_read`; `NX_VK_NO_PASS_BARRIER=1` goes back | 500 to 180 passes, 15 % less work for the card |
| The drawing thread (PC) | The two above, and nothing to search when the pipeline is the last draw's | 13.6 to 11.1 ms a frame |
| Video memory (PC) | Empty reserves | 924 to 725 MB |
| 51 fps in 4K (Mac) | The card was full. The ground's details read the colour and the normal of the very pixel they change: 23 full-screen copies a frame (5 of its 17 ms), each closing the pass. Apple's cards hand that pixel to the shader; `find_own_pixels` (`nvn/metal/exec.m`) proves on the shaders' text that no other is read. `NX_MTL_NO_FETCH=1` goes back | 51 to 60 fps; 200 to 158 passes. One captured image replayed both ways: 17 pixels of 8.3 million differ by more than 2 of 255 |
| No tall grass, and the hero sunk to the knees (Mac) | The game draws its terrain and grass maps with the card and reads them with the processor. The Mac needed what the PC had: what is drawn goes back to memory (`linear_rt_writeback`), and a map made again starts from it (`linear_target_from_storage`), as only a strip of it is redrawn. Their pages must not be write-protected: the card's copies were lost, in silence, and the picture went black | the grass is there, some 500 more draws an image |
| Freezes of 40 to 125 ms every second or two (Mac) | The lock of its job queue was free all along: each core's `ldaxr` broke the others' `stxr`. `patches.py` takes it with `casa`. 457 loops of that kind are in the game's code: only this one was seen to stall | gone |
| Each draw (Mac) | Tables no shader read, ranges and dead textures gone through each time | 6.4 to 5.1 ms a frame standing still, 8.5 to 6.1 walking |
| Slower minute after minute | A texture closed twice was filed twice, in a list searched at every draw. The bug is in stonejing/nxnative too | level |
| 18 fps at first | A texture copied for every draw; the copy is reused until the next barrier | – |
| Crash at start | The version of the graphics API depends on the game's SDK: 1.9.0 needs 55.15 (`NX_NVN_API`) | fixed |
| An effect missing after loading (Mac) | A compute shader needed more than 14 buffer slots | fixed |

Before Koï, in stonejing's engine (their version 1.6.0, their PCs), useful to know:

- **13 to 30 fps**: a faster way for tiny numbers, and ground and grass that read the targets they are drawn to, copied 695 times a frame. They now read them directly (`NX_VK_FEEDBACK=direct`).
- **30 to 60 fps**: the drawing work taken off the game's own thread, then the Vulkan calls off that one, and Windows told not to slow a process whose window is hidden.
- **The hero sank to the knees in grass**: the game draws its terrain maps with the graphics card, then reads them with the processor. Such pictures are now copied back (`linear_rt_writeback`).
- **Dark picture, black hero**: a cube read as an array of cubes gave zeros, and the automatic exposure stopped. **Holes in the ground**: the smaller levels of the height map read as zero. **Black half of the inventory**: two textures over the same memory, one never drawn.

## Tried for nothing

For the frame of 30 ms every second (0.12.1):

- **The engine's own list of threads, made each second** (`slow64.c`): removed in a trial, the rhythm stayed.
- **Our `nvidia-smi`, called each second to read the card's load**: removed, the rhythm stayed.
- What found it: a trace of who runs on each of the three cores (`cores.patch` and `cores.py`, in `tools/measure`). Its first version was full before the walk began, and showed nothing: check the time a trace covers.

For the frame rate:

- `NX_ASYNC_FENCE=ahead`: the right picture, but no faster than `early`. It once lost the fog.
- (stonejing) Push descriptors: the card was lost after a while. Descriptor sets eight at a time: slower. More submissions in flight, a thread for the copies, dynamic state kept between passes, pipeline keys cached by state, waiting for the vsync at another moment: no gain, or slower.
- (stonejing) One texture for two objects that differ only by the order of their channels: mends the inventory, but blackens the blurred background of the menus.
- (stonejing) For the hero in the grass: the rounding of numbers, the speed of frames, `memcpy`, the code translator. None was the cause.

## Measuring again

`tools/measure/measure.sh walk <name>` ([how](../../../tools/measure/README.md)). Same save each time. From the title: A, 3 s, A, 5 s, A, 19 s of loading, then forward with the camera turning for 38 s (at the very end, the hero reaches a cliff and climbs it). 30 s in the middle, full screen, every image timed by Windows' own trace. List the long images **with their moment**: a regular rhythm says more than a P99. `NX_VK_PROF=1 NX_HITCH_MS=24` tells, for each, whether the drawing or the game was late ("other"). Nothing else may run on the PC.
