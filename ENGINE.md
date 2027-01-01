# Engine notes

Where Koï's own engine stands: what serves every game. Each game worked on has its own notes, with its figures, what made it faster and what was tried for nothing: [Mario Kart](engine/games/mk8d/NOTES.md), [Zelda](engine/games/botw/NOTES.md). The engine is in [`engine/`](engine/README.md), and inside the app since the version after 0.2.0, which used seedds/nxnative.

*Last updated: 2026-12-29.*

## Direction

Decided on 2026-12-28: the player never needs Xcode. Mario Kart comes first, with up to four players.

Koï moves to an engine of its own, built in, for the Mac first, then Windows. It is native code only: no emulator.

Two different projects are called nxnative:

| | [seedds/nxnative](https://github.com/seedds/nxnative) | stonejing/nxnative |
| --- | --- | --- |
| Runs on | Apple only (graphics written for Metal) | macOS, Windows, Linux (Metal and Vulkan) |
| Game code | run directly on ARM64 | run directly on ARM64 (`nce`), or translated through LLVM (`ir`) for PCs |
| 32-bit games | yes | no (Koï's engine: yes, [since](#32-bit-games)) |
| Licence | MIT | MIT, with a GPL-3.0 shader part taken from Eden |
| Role | what Koï 0.2.0 used | the base of Koï's engine |

`engine/` holds only what Koï uses. The whole of nxnative, with its investigation tools and our history, stays in a local repository, `koi-engine` (branch `koi`): a fix made there has to be brought here.

## Games tried

On the same Mac, with the new engine. Sound and controller: see [below](#sound-and-controller).

| Game | State | Still open |
| --- | --- | --- |
| [Mario Kart 8 Deluxe](engine/games/mk8d/NOTES.md) | Playable: a whole race, its results and the start of the next one, 60 fps for most of it | Slower views on battery (44 fps at worst); one kart drawn black once |
| [Zelda: Breath of the Wild 1.9.0](engine/games/botw/NOTES.md) | In French, from the opening to the Great Plateau, outdoors: 60 fps at 1080p on a walk (18 to 23 ms at worst, two frames near 50), at the right speed | a slight crackle; no motion control |
| GRID Autosport | Intro movies and menus at about 60 fps, right colours; 18 two-minute sessions without a crash | Stuck on the name screen, so no race yet |
| Pokémon Sword 1.3.2 | In French, from the opening to the first talk at home: nearly 4 minutes without a crash, right colours, mostly 30 fps (the game's own rate); the first scenes stop for 1 and 3 s as they load | Saving not seen yet: the game had not tried to; walking and battles not tried; effects met for the first time are missing for a moment |
| [New Super Mario Bros. U Deluxe 1.0.2](engine/games/nsmbu/NOTES.md) | On a Mac: the first level, in French, 60 fps | Only the first level played; not on PCs |
| Fire Emblem Engage | Cannot be tried: our file holds only the update, not the game | The base game |

All three games that start were run again on 2026-12-28 with the engine as it is now. The Mac was on battery in low power mode for these runs, which makes both the processor and the graphics about 1.7 times slower: compare frame rates only between runs made in the same conditions.

## Overlapping the frames

With `NX_ASYNC_SUBMIT=1` and `NX_ASYNC_FENCE=early`, the game prepares a frame while the graphics chip draws the one before. Zelda's `game.toml` asks for it; earlier measurements started the engine without that file, so without it.

In Zelda's first room: 57.3 fps instead of 52.6.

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
- **Compressed files** (`.xcz`, `.nsz`) are read as they are, without a decompressed copy: `Ncz` in `tools/unpack/nxunpack.py` gives back the original bytes. Pokémon Sword's 7.2 GB `.xcz` gives the same 13 GB, byte for byte, as its 13.3 GB `.nsp`, about a minute slower. Its update takes from everywhere in the game, and each jump unpacks 16 MB: reading 1 GB at a time in the file's own order cut that work from 3,752 blocks to 1,521. A `.nsz` made in one piece ("solid") cannot be read here and there: its large parts are decompressed next to the game while it installs, and Koï counts that room before it starts. The installed game is not compressed. In blocks of 128 KB it would take 11 to 28 % less, for 0.1 ms a block. A game found twice in the folder counts once.
- **Updating a game** installs it again next to the old one, which it replaces at the end; the saves are elsewhere. Koï offers it when the player's files hold a newer version than the `version` line of `pack/game.txt`, and requires it when the `recipe` line there is below `pipeline/recipe`. **Add one to that file when the engine can no longer play the games installed before.**
- **The player's name.** `NX_PLAYER_NAME`, in UTF-8, is the nickname of the console's only user, and the answer to a game's keyboard when the game suggests none. Koï keeps it to 10 letters, for the 32 bytes a nickname has.
- **In Koï's window.** With `NX_LAUNCHER=1` the engine opens no window. It draws in four images shared between processes (IOSurface) and prints `frame <number>` for each; Koï shows them under its page, which turns transparent. 60 fps, no copy. Koï sends `size <w> <h>`, `focus 0` or `1`, and `key <scancode> <0 or 1>`. The shorter way, a layer of ours hosted in Koï's window (`CAContext`), stays empty on macOS 27.
- **1080 lines, as on the docked console**, unless the player asks for more in Koï's settings: Koï sends `res 1` (1080), `res 13` (1440) or `res 2` (4K, whatever the screen), also during a game. On an M4, the heaviest race start measured holds 60 fps at 2560x1440 and at 3840x2160.
- **Less work for each draw.** The graphics thread cleared 7 KB of tables no shader read, went through every range the GPU had written for each buffer, and through up to 4,096 dead textures for each shared target. Without that, it spends 5.1 ms a frame instead of 6.4 on Zelda's plateau standing still, 6.1 instead of 8.5 walking (two runs each, 1080p; worst frame 65 to 68 ms instead of 77 to 146).
- **Reading the pixel being drawn.** Some effects read a target at the very pixel they change. It took a full copy each time; Apple's cards now hand that pixel to the shader, when its text proves it reads no other (`find_own_pixels`, `nvn/metal/exec.m`). Zelda on an M4, in 4K: 51 to 60 fps.
- **Small passes.** On an Apple GPU, starting a pass costs some 40 µs, however little it draws: 48 passes of 32x32 took 1.9 ms, and 0.07 once drawn side by side in one and copied to their places (a test apart, M4). The engine does so for passes of 32x32 or less over the six faces of a cube, which is how a racing game lights its karts (`gather_begin`, `nvn/metal/exec.m`). `NX_MTL_NO_GATHER=1` turns it off.
- **Pictures the game reads back.** Some targets are read by the processor (Zelda's terrain and grass). They are now copied back to the game's memory after each pass, and a target made again starts from that memory. Pages the card writes must not be write-protected on a Mac: its writes are lost, without an error.
- **Compute shaders** may use Metal's 31 buffer slots: those the runtime keeps for drawing are free there. One of Zelda's effects was skipped at 14.
- **Compressed render targets.** The GPU may not compress a texture made with `MTLTextureUsagePixelFormatView`, and every one was. Its screen-sized targets now do without; the RGB10A2 normals it reads as RGBA8 are copied through a buffer. With the GPU saturated (3240 lines), the same menus and loading scenes go from 35-46 fps to 50-60. Textures read with their channels moved keep the flag: without it, the text mask of the title screen came out as a white box, and Apple's validation said nothing. The rule now holds for every game that follows the resolution setting: a target read as another format, or with its channels moved, is made again without compression before it is next drawn to, and its shape is remembered. Zelda, 2400x1350: 1,920 to 1,400 ms of GPU per 2 s. Only these two games were checked.
- **Paused behind Koï's menu**, or when Koï loses the focus: the game is told, then its clock is stopped: 7 % of a core instead of 33 %.
- **Home** makes the engine print `home`, and Koï opens its menu. There, X closes the game.
- **Who plays.** When a game opens the console's controller screen, the engine prints `seats <min> <max>` and the names seated so far, and Koï shows its own screen. Each player holds L and R to take the next place; A confirms, B cancels. The engine reads the controllers itself, even behind Koï: Koï could not tell which of the engine's controllers is which. It then prints `seated`, and the game comes back. Koï answers `ok` or `cancel` for the mouse and the keyboard.
- **One process.** When its addresses were taken, the engine started itself again as a child: Koï then held the wrong process. It now restarts in place.

**Inside the app.** `engine/build.sh` puts in `Koi.app/Contents/Resources/engine` all a player's Mac needs, 135 MB: `koi_engine`, the shader translator, Python with its modules, SPIRV-Cross and the libraries, from the versions of `engine/environment.yml`. Paths are relative, Python is compiled beforehand and nothing is written there, so the signature stays valid. Built for macOS 15; played on macOS 27 only.

## 32-bit games

Some games hold 32-bit code, which neither a Mac nor a PC can run. `tools/a32/a32.c` (from seedds/nxnative) turns each of their modules into an ordinary ARM64 one at the end of the unpacking. Everything after that is the same as for other games: the same pack, or the same translation for a PC, shaders, graphics and sound.

**On a PC**, the translator must know where functions start and where computed jumps lead. `a32.c` follows the code from every address the module holds, and writes both next to its table; `tools/gen.py` reads them. Jumps it knows: the compiler's jump tables, the SDK's integer divisions (into an unrolled loop), and `mov lr, pc` before a jump, which is a call. The functions keep their registers in `Cpu`: the faster way of calling (`pipeline/abi.py`) relies on the 64-bit convention. One missed would stop the game with `no function at`: `a32.c` is where to add it.

What is left of the difference, in `runtime64/arm32.c`:

- **Addresses**: 4 bytes long, they are offsets in a 4 GB window at `0x7100000000`. `G2H` (`rt64.h`) adds it; the buffers of a service request get it once, in `ipc64.c`.
- **Jumps**: a table gives the ARM64 address of each 32-bit one, for calls through a pointer.
- **Calls into the engine**: registers are rearranged for system calls and for the graphics (`nvn_abi.c`). Only functions whose arguments mean the same in both are taken over; the game's own SDK runs for the rest.

Tried with one game, on a Mac and on a PC with Windows. The PC prepares it in 5 minutes once unpacked (Ryzen 5 5600).

## Sound and controller

Tested on 2026-12-28 in real play: a Mario Kart race from the title screen, alone and with four players (60 fps on the split screen), Zelda's first room, GRID's menus. The controller was simulated inside the engine (buttons, sticks, unplugging), as none was connected. The sound was recorded and analysed, not listened to.

What works: every menu and the race itself with the controller; unplugging and plugging back in; four controllers for four players, each keeping their place when one is unplugged; Mario Kart's sound has no gap and no break in 4 minutes.

Defects found:

1. **Vibration felt by nobody yet**: it now reaches the controllers (simulated ones, four at once), but its strength was not judged in the hand. The console's two frequencies become the low and the high motor.
2. **No motion control**: games see a controller lying still. Zelda's motion puzzles should not be playable (not reached).
3. **Zelda crackles**: about one small break per second, always where two 5 ms blocks of sound meet. The game's own effect often comes back late, and old sound is played instead. Two short gaps as well in 98 seconds.
4. **One audio effect missing** in Mario Kart (type 3, the delay).
5. **Unplugging during a race does not pause it**, and nothing tells the player.

## Automated tests

`tools/play.py` plays an installed game without a window or sound, with buttons pressed at chosen frames. It saves pictures and ends with the frame rate, the longest frame, and the draws and shaders missed. The player's saves are copied, never written. With `--pc` the same runs on a Windows PC over SSH.

Koï 0.14.1 on the PC (RTX 4060), 2027-01-01, one minute each: Mario Kart from the title to the first course's introduction, longest frame 124 ms; Zelda from the title to walking in its first room, 120 ms. Both at 60 fps (median).

## What we fixed

- **GPU faults**: a texture was freed while the GPU was still reading it. It is now released once the GPU is done. None seen since.
- **Freeze at start (GRID, 2 starts in 8)**: a thread waiting on the clock held the only core another one could use. It now moves to a free core; 14 starts in 14 were fine afterwards.
- **Wrong colours**: the BGR texture formats were numbered one too low, and copies into 3D textures ignored the depth plane. RGB565 pictures had red and blue swapped: Mario Kart's cup icons and countdown were blue instead of yellow. RGBA4 and RGB5A1 may have the same mistake: Mario Kart does not use them, the other games were not checked.
- **Intro movies**: the picture layout was not filled in for one form of the call, and the end marker was decoded as a picture.
- **GRID crashed in its intro movies** (about one two-minute session in four): two mistakes in the game's own movie code, harmless with the console's timing. A sound buffer was too small for what was written into it, and a stream was read before its queue existed. Both are corrected in the game's code as it is prepared (`WORDS` in `games/grid/patches.py`; the translated build has only the first one).
- **Parts of the scenery invisible**: some games draw over a picture their files already hold (animated tiles over the still ones). When its first use was as a target, Koï started it empty and lost the rest. It now starts from the game's memory if the processor filled it beforehand (`nvn_pool_prefilled`). On Metal and on Vulkan; seen fixed on a Mac only.
- **A rare crash at start, any game**: a game places its shared memory at random where `QueryMemory` says there is room, and Koï's own 224 MB (`HLE_HEAP`) were not declared as taken. Pokémon Sword stopped once in about 35 starts, its clock overwritten. With a wider area declared for the test, 0 address in 10 fell inside, against 12 in 16 before.
- **Fences inside command lists were never signaled**: the wrong field of the record was read, on Metal and on Vulkan. Mario Kart stayed on its title screen when frames overlapped. The bug is in stonejing/nxnative too.
- **On-screen keyboard**: a simple version accepts the suggested name, or "Koï" when there is none. Pokémon Sword asked again forever when given an empty name, and showed "?i" when given UTF-8: the answer is UTF-16 unless the game asks for UTF-8.

## Open problems

1. **GRID, name screen**: the name is filled in, but no button works afterwards. Keeping the keyboard open longer, or closing it more slowly, changes nothing. It may be waiting for the focus to leave and come back, as Mario Kart's multiplayer menus were.
2. **Not tested**: a physical controller, sound by ear, sessions longer than a few minutes.

## Windows

Tried on 2026-12-29 on one PC: Ryzen 5 5600, 16 GB, GeForce RTX 4060, Windows 11.

Both games hold 60 fps up to 4K, for far less memory than Ryujinx on the same PC. The figures and the comparison are in the notes of [Mario Kart](engine/games/mk8d/NOTES.md#figures) and of [Zelda](engine/games/botw/NOTES.md#figures).

What made it faster, for every game (causes and gains are in those notes):

- **Drawing** (`nvn/vulkan/exec.c`): buffers copied only up to the last byte in use, barriers inside a pass instead of a new pass (`VK_KHR_dynamic_rendering_local_read`), nothing to search for a pipeline used twice in a row.
- **Turns** (`kernel64.c`, for every system): a thread gives up its turn only to one as important, as on the console, and waits 1 ms at most behind an equal (`EQUAL_WAIT_NS`), unlike the console.
- **Tiny numbers** rounded to zero by the processor's own mode (`simd_host_fz` in `simd.h`), with nothing to install again.
- **Calls made through an address** (`rt_dispatch`): one table for the whole game, a word per instruction.
- **Video memory**: upload buffers of 16 MB, given back when idle, and blocks of 64 MB, instead of 64 and 256.
- **Loading**: zeros are a clear on the card, and a level's compressed textures go a few at a time (`upload_ahead`).

How it works:

- **The game's code** cannot run on a PC as it is: `pipeline/ir.py` translates it to LLVM's language and compiles it, with the clang that comes with Koï, into one library per game, `game.dll`. `koi_engine.exe` is the same for every game. About 10 minutes on this PC; a try that stopped resumes where it was.
- **Its memory**: 3.3 GB at most for Zelda and 3.1 for Mario Kart, 4.7 and 3.9 before, for the same program. The peak is not clang (eight, 2 to 2.6 GB) but the step before, in Python: it kept every instruction it had read (`CACHED`, `tools/gen.py`) and ran one helper of 200 MB for each thread of the processor (now two for three at most). With 8 of the 16 GB locked, to leave what a small PC has: Zelda installs in 582 s and Mario Kart in 421 (538 and 402 with 16 GB, before). With 6 GB left (0.13.4, other programs closed): 506 and 416 s, never less than 500 MB free. With 4 GB, the memory ran out in that Python step. How many programs run side by side now follows the free memory too (`workers`, `pipeline/config.py`), four clangs instead of eight there: Zelda installs in 749 s and Mario Kart in 553, never less than 397 MB free, for the same program. With 6 GB, nothing changes: generating and compiling take 381 s for Zelda, 373 before.
- **Code only reached through a pointer** can escape the translator. The game then stops, and its address is in `run/missing_entries.txt`: `tools/gen.py` has to learn how to find it.
- **The picture**: the engine draws in textures shared with Koï (`hub/nxhost.h`), which shows them under its page (`app/shell_win.cpp`).
- **The effects** are built by the graphics driver, which takes time. The list of those a game needs, noted by playing on the Mac (`mtl_pipelines.bin`), is built as the game starts: 4,605 in 6 s for Mario Kart, once, during its title screen. Before, its first race started with 5 seconds at 3 fps.

Its linker: vcpkg's libvpx only goes through Microsoft's, not LLVM's.

Checked in the installed app, from the .nsp files and `prod.keys` in a folder with accents: Mario Kart installs in 6 minutes, Zelda in 13 with the PC busy elsewhere; first start, race, pause, resume, close, save kept. Four players on the split screen, with controllers simulated below SDL: 60 fps at 1440p. The sound, recorded as the PC plays it: no gap and no click in 3 minutes, silence between two scenes aside.

Not tried: a real controller, sound by ear, an AMD or Intel graphics card, any other PC.

## Next steps

1. Fix the sound and controller defects, then compare again with seedds/nxnative on mains power.
2. More games: GRID's name screen, a second 32-bit game.
3. Linux: the same translated code, and Koï's window there.
