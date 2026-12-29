# Engine notes

Where Koï's own engine stands. It is in [`engine/`](engine/README.md), and inside the app since the version after 0.2.0, which used seedds/nxnative.

*Last updated: 2026-12-29.*

## Direction

Decided on 2026-12-28: the player never needs Xcode. Mario Kart comes first, with up to four players.

Koï moves to an engine of its own, built in, for the Mac first, then Windows. It is native code only: no emulator.

Two different projects are called nxnative:

| | [seedds/nxnative](https://github.com/seedds/nxnative) | stonejing/nxnative |
| --- | --- | --- |
| Runs on | Apple only (graphics written for Metal) | macOS, Windows, Linux (Metal and Vulkan) |
| Game code | run directly on ARM64 | run directly on ARM64 (`nce`), or translated through LLVM (`ir`) for PCs |
| 32-bit games | yes | no |
| Licence | MIT | MIT, with a GPL-3.0 shader part taken from Eden |
| Role | what Koï 0.2.0 used | the base of Koï's engine |

`engine/` holds only what Koï uses. The whole of nxnative, with its investigation tools and our history, stays in a local repository, `koi-engine` (branch `koi`): a fix made there has to be brought here.

## Games tried

On the same Mac, with the new engine. Sound and controller: see [below](#sound-and-controller).

| Game | State | Still open |
| --- | --- | --- |
| Mario Kart 8 Deluxe | Playable: a whole race, its results and the start of the next one, 60 fps for most of it | Slower views on battery (44 fps at worst); one kart drawn black once |
| Zelda: Breath of the Wild 1.9.0 | In French, from the opening to the Great Plateau, outdoors: 60 fps at 1080p on a walk (18 to 23 ms at worst, two frames near 50), at the right speed | a slight crackle; no motion control |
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
| New engine | 60 fps | 52 % | 2.7 GB | one pause of 3 to 4 seconds, since cut to 0.3 to 0.5 (see below) |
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

## Removing the pauses

The first frame of a level needs hundreds of graphics effects at once. Longest frame, with macOS's own shader cache blocked, as on a new Mac:

| | Before | First launch | Next launches |
| --- | --- | --- | --- |
| Mario Kart, demo race (random circuit) | 4.0 to 8.2 s | 0.33 to 0.45 s, 6 runs | same: the circuit changes |
| Zelda, first room | 4.1 s | 1.0 s | 0.17 s |
| GRID, title | 0.46 s | 0.40 s | under 0.1 s |

One run per figure for Zelda and GRID. Mario Kart's 6 runs already had the list of point 2, but not always for the circuit drawn. Four things changed:

1. **Look-ahead**: the engine waited for each effect in turn. The first draw that has to wait now reads the rest of the frame's commands and starts everything it lacks, in parallel.
2. **A list of the effects used**, kept per game and made again in the background at the next start. It holds hashes and drawing state, no game content, so a list can ship with a game's preparation. `NX_PREPARE=1` builds it without running the game: 1,078 effects in 4 seconds.
3. **Every shader translated during preparation**, not only those already seen. What was left of Mario Kart's pause came from shaders translated in the middle of the race. Its files hold 16,397.
4. **A bug fixed**: one misread shader made the tool treat all of Mario Kart as a Switch 2 game, and 15,245 translations failed.

The price is preparation time, below. The shader file of Mario Kart grows from 24 to 266 MB. The Vulkan side already had a list of its own, but has no look-ahead.

## Preparing a game without Xcode

Shown to work on Mario Kart, Zelda and GRID. Nothing is compiled for a game any more:

1. **One engine for every game.** `nx.py nce <title> engine` builds `koi_engine` once, with no game in it. `nx.py nce <title> pack` rewrites the game's code into a folder, in about 4 seconds for a module of 20 MB. The engine reads that folder at start (`NX_GAME_PACK`).
2. **Allowed by macOS.** The game's code goes into `MAP_JIT` memory at its fixed addresses. This works with the hardened runtime and the `allow-jit` entitlement.
3. **Graphics effects (shaders) are all translated beforehand**, as text that macOS compiles itself. One missed by the search is still translated during the game. The result was byte for byte that of the offline tool on the 1,418 shaders tried.

`nx.py nce <title> prepare` does it all: about 4 minutes for GRID from nothing. Mario Kart took 3 minutes and Zelda 3, with part of the work already done. Two things made it that short:

- **Searching the game's files**: 27 to 44 seconds per game instead of 1 to 14 minutes, with the same result. A small C helper unpacks the files.
- **Compiling the text**: macOS does it one piece at a time in a process, whatever the threads. Eight processes side by side are 6 times faster (1,167 pieces: 69 s, then 11 s). Koï runs four, at low priority: a Mac froze and restarted while eight were compiling Zelda's 15,568. It gives up after 2 minutes without progress.

Longest frame in Mario Kart this way: 9.0 s before, 0.53 s in a real race right after the preparation, 0.15 s the next times.

**One cache per game.** What macOS compiles goes into a cache shared by every program of the same kind, and older effects get pushed out: after three games were prepared, Mario Kart had to make its effects again (61 seconds in the background, a frame of 2.3 s). The engine now asks macOS for a folder of its own for each game (`DIRHELPER_USER_DIR_SUFFIX`, not a documented setting). Mario Kart from nothing: 4 min 30 once its files are searched and translated, 469 MB, then read back in 0.1 to 0.8 s over 8 launches. A file of our own (`MTLBinaryArchive`) would not replace it: it does not hold compiled text. An update of macOS will probably empty these folders, so Koï should then prepare again.

### From Koï

`app/prepare.py` runs `nx.py install <title ID> <packages>` with `NX_HOME` set to a work folder, then moves the result to `games/<title ID>`: `files` (the game's own), `sysdata`, `pack` and `run`. The player's saves are apart, in `saves/<title ID>`. Mario Kart from its two packages: 6 min 30 (unpacking 2, translating 1, compiling 3 and a half), with Xcode and the network blocked by a sandbox. It takes 11.5 GB, and 3 more while it works.

- **No firmware needed.** Mario Kart aborts at start without the console's Mii models. `tools/unpack/miiheads.py` computes heads of our own (nine haircuts, seven eyes and mouths, four faces and noses, used in turn), in the layout found by seedds/nxnative and in Eglantine; nothing in them comes from the console. When Ryujinx or Eden holds the player's console system on the same computer, `tools/unpack/mii.py` takes the real ones from it instead. A game installed before gets them when Koï opens. There is no Mii editor: "Create a Mii" does nothing, so only the six default Miis (each with a look of its own here) and random ones are seen. Not drawn yet, as neither has any: beards, glasses, moles, makeup and hats.
- **Add-ons** are unpacked in `files/dlc/<title ID>`, with nothing to compile: they hold no code. The engine reads this folder when the game asks for its add-ons (`aoc:u`). One that arrives after its game was installed is added when Koï opens (`prepare.py --add`). Mario Kart's Booster Course Pass is a 4 KB marker, as its 48 tracks come with the update; its 12 cups are open and a race there runs at 60 fps on the PC. Not tried: Zelda's, which holds real files. Some key files leave out a `key_area_key_application`: Koï computes it from the others.
- **Updating a game** installs it again next to the old one, which it replaces at the end; the saves are elsewhere. Koï offers it when the player's files hold a newer version than the `version` line of `pack/game.txt`, and requires it when the `recipe` line there is below `pipeline/recipe`. **Add one to that file when the engine can no longer play the games installed before.**
- **In Koï's window.** With `NX_LAUNCHER=1` the engine opens no window. It draws in four images shared between processes (IOSurface) and prints `frame <number>` for each; Koï shows them under its page, which turns transparent. 60 fps, no copy. Koï sends `size <w> <h>`, `focus 0` or `1`, and `key <scancode> <0 or 1>`. The shorter way, a layer of ours hosted in Koï's window (`CAContext`), stays empty on macOS 27.
- **1080 lines, as on the docked console**, unless the player asks for more in Koï's settings: Koï sends `res 1` (1080), `res 13` (1440) or `res 2` (4K, whatever the screen), also during a game. At 3840x2160, a real race on an M4 still falls to 35-50 fps, held back by the GPU, even with the next point. At 2560x1440, races stay at 60 fps but for a few stretches of seconds at 49-57.
- **A lock no core could take.** Zelda froze for 40 to 125 ms every second or two outdoors, its three cores full. Its job queue's lock was free all along: each core's `ldaxr` broke the others' `stxr`, until something interrupted one of them. `games/botw/patches.py` takes it with `casa` instead. 457 loops of that kind are in the game's code, 4 in Mario Kart's: only this one was seen to stall.
- **Less work for each draw.** The graphics thread cleared 7 KB of tables no shader read, went through every range the GPU had written for each buffer, and through up to 4,096 dead textures for each shared target. Without that, it spends 5.1 ms a frame instead of 6.4 on Zelda's plateau standing still, 6.1 instead of 8.5 walking (two runs each, 1080p; worst frame 65 to 68 ms instead of 77 to 146).
- **Compute shaders** may use Metal's 31 buffer slots: those the runtime keeps for drawing are free there. One of Zelda's effects was skipped at 14.
- **Compressed render targets.** The GPU may not compress a texture made with `MTLTextureUsagePixelFormatView`, and every one was. Its screen-sized targets now do without; the RGB10A2 normals it reads as RGBA8 are copied through a buffer. With the GPU saturated (3240 lines), the same menus and loading scenes go from 35-46 fps to 50-60. Textures read with their channels moved keep the flag: without it, the text mask of the title screen came out as a white box, and Apple's validation said nothing. The rule now holds for every game that follows the resolution setting: a target read as another format, or with its channels moved, is made again without compression before it is next drawn to, and its shape is remembered. Zelda, 2400x1350: 1,920 to 1,400 ms of GPU per 2 s. Only these two games were checked.
- **Paused behind Koï's menu**, or when Koï loses the focus: the game is told, then its clock is stopped: 7 % of a core instead of 33 %.
- **Home** makes the engine print `home`, and Koï opens its menu. There, X closes the game.
- **Who plays.** When a game opens the console's controller screen, the engine prints `seats <min> <max>` and the names seated so far, and Koï shows its own screen. Each player holds L and R to take the next place; A confirms, B cancels. The engine reads the controllers itself, even behind Koï: Koï could not tell which of the engine's controllers is which. It then prints `seated`, and the game comes back. Koï answers `ok` or `cancel` for the mouse and the keyboard.
- **One process.** When its addresses were taken, the engine started itself again as a child: Koï then held the wrong process. It now restarts in place.

**Inside the app.** `engine/build.sh` puts in `Koi.app/Contents/Resources/engine` all a player's Mac needs, 135 MB: `koi_engine`, the shader translator, Python with its modules, SPIRV-Cross and the libraries, from the versions of `engine/environment.yml`. Paths are relative, Python is compiled beforehand and nothing is written there, so the signature stays valid. Built for macOS 15; played on macOS 27 only.

## Sound and controller

Tested on 2026-12-28 in real play: a Mario Kart race from the title screen, alone and with four players (60 fps on the split screen), Zelda's first room, GRID's menus. The controller was simulated inside the engine (buttons, sticks, unplugging), as none was connected. The sound was recorded and analysed, not listened to.

What works: every menu and the race itself with the controller; unplugging and plugging back in; four controllers for four players, each keeping their place when one is unplugged; Mario Kart's sound has no gap and no break in 4 minutes.

Defects found:

1. **Vibration felt by nobody yet**: it now reaches the controllers (simulated ones, four at once), but its strength was not judged in the hand. The console's two frequencies become the low and the high motor.
2. **No motion control**: games see a controller lying still. Zelda's motion puzzles should not be playable (not reached).
3. **Zelda crackles**: about one small break per second, always where two 5 ms blocks of sound meet. The game's own effect often comes back late, and old sound is played instead. Two short gaps as well in 98 seconds.
4. **One audio effect missing** in Mario Kart (type 3, the delay).
5. **Unplugging during a race does not pause it**, and nothing tells the player.

## What we fixed

- **Zelda crashed at start**: the graphics API version depends on the SDK the game was built with. SDK 11 and later need 55.15, which `nx.py new` now writes by itself.
- **Zelda at 18 fps**: a texture was copied for every draw. The copy is now reused until the next barrier.
- **GPU faults**: a texture was freed while the GPU was still reading it. It is now released once the GPU is done. None seen since.
- **Freeze at start (GRID, 2 starts in 8)**: a thread waiting on the clock held the only core another one could use. It now moves to a free core; 14 starts in 14 were fine afterwards.
- **Wrong colours**: the BGR texture formats were numbered one too low, and copies into 3D textures ignored the depth plane. RGB565 pictures had red and blue swapped: Mario Kart's cup icons and countdown were blue instead of yellow. RGBA4 and RGB5A1 may have the same mistake: Mario Kart does not use them, the other games were not checked.
- **Walls bright blue on some tracks (PC)**: Mario Kart draws 2 of the 5 levels of its light cubes, and shades with a little of the third. In memory only the graphics card sees, that level held what an older picture had left. Such pictures now start cleared, as on the console.
- **Intro movies**: the picture layout was not filled in for one form of the call, and the end marker was decoded as a picture.
- **GRID crashed in its intro movies** (about one two-minute session in four): two mistakes in the game's own movie code, harmless with the console's timing. A sound buffer was too small for what was written into it, and a stream was read before its queue existed. Both are corrected in the game's code as it is prepared (`WORDS` in `games/grid/patches.py`; the translated build has only the first one).
- **Zelda slowed down minute after minute**: a texture the game closes twice was filed twice, in a list that grew without end and was searched at every draw. It could also lose its picture when used again. The frame rate now stays level. The bug is in stonejing/nxnative too.
- **Fences inside command lists were never signaled**: the wrong field of the record was read, on Metal and on Vulkan. Mario Kart stayed on its title screen when frames overlapped. The bug is in stonejing/nxnative too.
- **Mario Kart's multiplayer menus were stuck**: the game waits for the system's controller screen to take the focus and give it back. Our answer came without either. GRID's name screen may be waiting for the same thing.
- **On-screen keyboard inside a game**: a simple version accepts the suggested name, or "Koi" when there is none.

## Open problems

1. **GRID, name screen**: the name is filled in, but no button works afterwards. Keeping the keyboard open longer, or closing it more slowly, changes nothing.
2. **32-bit games**: seedds/nxnative translates them ahead of time. Its approach is the one to study; older versions of stonejing/nxnative also had some support.
3. **Not tested**: a physical controller, sound by ear, sessions longer than a few minutes.
4. **Zelda**: 15 shaders in 15,574 are not translated.
5. **A crash seen once** on Windows, as Mario Kart started in Koï with a trial engine and four simulated controllers: in the window's own loop (`ui_run`), its cause unknown. 41 more starts did not bring it back. Koï now keeps the log of the game started before: `run/log.previous.txt`.

## Windows

Tried on 2026-12-29 on one PC: Ryzen 5 5600, 16 GB, GeForce RTX 4060, Windows 11.

| | 1080p | 4K | First visit |
| --- | --- | --- | --- |
| Mario Kart 8 Deluxe, a race | 60 fps, 6 ms of work a frame | 60 fps | one stop of 0.3 to 0.9 s when a race loads |
| Zelda 1.9.0, a walk on the Great Plateau | 56 to 60 fps, 13 to 16 ms | 58 to 60 fps, 13 to 14.5 ms | stops of up to 0.3 s now and then |

With 0.8, time between two images over 49 s of play, once each, with every image timed ([the site](docs/performance.md) has the rest):

| | Mean | P50 | P95 | P99 | Longest | Game's video memory |
| --- | --- | --- | --- | --- | --- | --- |
| Mario Kart, alone, 1080p | 60.0 fps | 16.7 ms | 17.2 ms | 17.4 ms | 23.1 ms | 1.1 GB |
| Mario Kart, alone, 4K | 60.0 fps | 16.7 ms | 17.2 ms | 17.4 ms | 20.5 ms | 1.5 GB |
| Mario Kart, four players, 1440p | 60.0 fps | 16.7 ms | 18.2 ms | 18.8 ms | 24.8 ms | 1.1 GB |
| Zelda, outdoors, 1080p | 59.2 fps | 16.6 ms | 20.6 ms | 27.4 ms | 49.8 ms | 0.9 GB |
| Zelda, outdoors, 4K | 59.2 fps | 16.6 ms | 20.6 ms | 29.8 ms | 38.4 ms | 1.2 GB |

With 0.12.2, 30 s, full screen (timed by Windows' own trace; Zelda in 4K twice, the run with the longest frame):

| | Mean | P50 | P95 | P99 | Longest | CPU | Game's video memory |
| --- | --- | --- | --- | --- | --- | --- | --- |
| Mario Kart, alone, 1080p | 60.0 fps | 16.7 ms | 17.3 ms | 17.6 ms | 20.5 ms | 64 % | 628 MB |
| Mario Kart, alone, 4K | 60.0 fps | 16.7 ms | 17.2 ms | 17.5 ms | 18.4 ms | 69 % | 1,069 MB |
| Zelda, outdoors, 1080p | 60.0 fps | 16.6 ms | 18.2 ms | 19.7 ms | 24.5 ms | 238 % | 724 MB |
| Zelda, outdoors, 4K | 60.0 fps | 16.7 ms | 18.2 ms | 19.7 ms | 28.2 ms | 241 % | 1,165 MB |

In 4K, Zelda keeps the card about 40 % busy: the processor sets the pace.

Between the two, Zelda's drawing thread, the one that sets the pace on a PC, went from 13.6 to 11.1 ms of work a frame (same walk, one 30 s run each). Three causes, all in `nvn/vulkan/exec.c`:

- **One 64 KB buffer copied whole 222 times a frame**, 14.6 of the 15.6 MB copied. The game changes 256 bytes of it between draws, and fills 431. The copy now stops after the last byte in use. A small update also threw away every copy draws were sharing; it now drops only those it touches, as the Mac side already did.
- **350 passes a frame closed and opened again** because a draw reads what the one before it drew. A barrier inside the pass is enough where the driver has `VK_KHR_dynamic_rendering_local_read`: 180 passes instead of 500, and 15 % less work for the card. `NX_VK_NO_PASS_BARRIER=1` goes back.
- **The pipeline of each draw** is found faster: nothing to search when it is the last draw's.

The hitches came from elsewhere: one of the game's threads gives up its turn up to 1,900 times a frame, and each time a less important thread was woken, only to be stopped again. As on the console, a turn is now given up only to threads as important (`kernel64.c`). On the same walk (30 s runs: four before, two after), 2 or 3 images in 1,690 come late instead of 6 to 10, P95 goes from 20.4 to 18.6 ms, and P99 from about 26.5 to 22-25 ms. What is left is that thread's own work, 14 to 26 ms in one go now and then.

**Tiny numbers are now rounded to zero by the processor itself.** Zelda asks for it on every thread, and each of its floating-point calculations was a call into the engine to do it by hand. The first one now turns on the processor's own mode (`simd_host_fz` in `simd.h`), and the game's fast code does the rest, with nothing to install again. The game's main thread works 20 % less (46.8 to 37.6 % of a core, one profile of 18 s each). The hitches that remain have not clearly changed.

**Calls made through an address** (`rt_dispatch`) read one table for the whole game, a word per instruction, instead of a small cache per thread that often missed. They went from 8.8 to 3.6 % of that thread, now at 36.1 % of a core.

**Video memory** was partly empty reserves: five 64 MB upload buffers kept from the first loading on, and a 256 MB block opened for a few images. The upload buffers are now 16 MB and given back when idle, the blocks 64 MB. Mario Kart went from 1,149 to 631 MB, Zelda from 924 to 725 MB, at the same pace.

**The start of a race** stood still for 0.46 s: every texture of the track was sent at its first draw, plus three times the same 32 MB of zeros (a shadow target read before it is drawn). Zeros are now a clear on the card, and a level's compressed textures go a few at a time while it loads (`upload_ahead`). It is down to 0.12 s, then 0.13 to 0.17 s where the card draws the whole track for the first time.

### Against Ryujinx, on the PC

Ryujinx 1.4.0 and this engine on 2026-12-29: Ryzen 5 5600, RTX 4060, 1080p, full screen, same saves and inputs, caches ready, 20 s, two runs each. One scene a game, so an order of magnitude.

| | Mario Kart, here | Ryujinx | Zelda, here | Ryujinx |
| --- | --- | --- | --- | --- |
| Frame rate | 60 | 60 | 60 | 30 (the game's own limit) |
| P99 | 17.8 ms | 17.5 ms | 20 ms | 35 ms |
| Longest frame | 19 ms | 35 ms | 23 to 33 ms | 160 ms |
| CPU (one core = 100 %) | 65 % | 150 % | 236 % | 208 % |
| Memory in use | 2.4 GB | 6.1 GB | 3.0 GB | 6.6 GB |
| Video memory | 631 MB | 716 MB | 724 MB | 716 MB |

From launch to the title screen, Mario Kart: 4.5 s here (the engine alone, the game already installed), 22 s in Ryujinx. First launch without caches, longest pause: 182 ms here, 172 ms in Ryujinx.

Zelda had one frame of 30 ms every second: its main thread waited for 6 µs of work, queued on a core behind a 22 ms job of the same priority. A thread now waits 1 ms at most behind an equal, then takes its turn (`EQUAL_WAIT_NS`, `kernel64.c`, for every system). Over 30 s of walking, frames above 25 ms went from 12 to 17 down to 0 to 2. Measured on the PC only.

Zelda draws its scenes at 1600x900, so its 4K is a scene of 3200x1800 shown at 3840x2160. Every image sent reached the screen.

How it works:

- **The game's code** cannot run on a PC as it is: `pipeline/ir.py` translates it to LLVM's language and compiles it, with the clang that comes with Koï, into one library per game, `game.dll`. `koi_engine.exe` is the same for every game. About 10 minutes on this PC, and up to 7 GB while it lasts; a try that stopped resumes where it was.
- **Code only reached through a pointer** can escape the translator. The game then stops, and its address is in `run/missing_entries.txt`: `tools/gen.py` has to learn how to find it.
- **The picture**: the engine draws in textures shared with Koï (`hub/nxhost.h`), which shows them under its page (`app/shell_win.cpp`).
- **The effects** are built by the graphics driver, which takes time. The list of those a game needs, noted by playing on the Mac (`mtl_pipelines.bin`), is built as the game starts: 2,353 in 6 s for Mario Kart, during its title screen. Before, its first race started with 5 seconds at 3 fps.

Its linker: vcpkg's libvpx only goes through Microsoft's, not LLVM's.

Checked in the installed app, from the .nsp files and `prod.keys` in a folder with accents: Mario Kart installs in 6 minutes, Zelda in 13 with the PC busy elsewhere; first start, race, pause, resume, close, save kept. Four players on the split screen, with controllers simulated below SDL: 60 fps at 1440p. The sound, recorded as the PC plays it: no gap and no click in 3 minutes, silence between two scenes aside.

Not tried: a real controller, sound by ear, an AMD or Intel graphics card, any other PC.

## Next steps

1. Fix the sound and controller defects, then compare again with seedds/nxnative on mains power.
2. More games: GRID's name screen, 32-bit games.
3. Linux: the same translated code, and Koï's window there.
