# Measuring a game

The tools behind the figures of the [game notes](../../ENGINE.md). They measure on a Windows PC, driven over SSH from another computer, with nobody at the controls. Developers only: none of it ships with Koï.

## Once

- On the PC: Koï with the game installed, an SSH server, and a session open on an administrator's account, unlocked.
- A save to start from, so that every run is the same: copy `%LOCALAPPDATA%\Koi\saves\<title ID>` to `C:\koi-measure\saves\<title ID>`. The player's own is never touched.

## A run, about a minute and a half

```sh
export KOI_PC=me@my-pc
tools/measure/measure.sh race before              # or walk; 1080p, full screen
tools/measure/measure.sh walk in-4k NX_RES=2      # any engine setting can follow
KOI_ENGINE='C:\path\to\engine' tools/measure/measure.sh walk trial   # another engine than the installed one
```

It gives the frame rate, P50 to P99, the long images with their moment, CPU and memory. Times, log and a last picture go to `build/measure/`, out of the repository. **Look at the picture**: a run that stayed in a menu gives fine figures too. Run one at a time, with nothing else busy on the PC.

`pc/pace.ps1 <process> <seconds>` works on its own for any program, an emulator included.

To add a game: its buttons, from the title to the scene, in `measure.sh`.

## Why is an image late?

1. `NX_VK_PROF=1 NX_HITCH_MS=24`: the log then says, for each long image, whether the drawing was slow ("backend") or the game ("other").
2. The game: who held its three cores? `git apply tools/measure/cores.patch`, build the engine, measure with `NX_CORETRACE=C:\koi-measure\cores.bin`, copy that file back, then `python3 tools/measure/cores.py cores.bin` (needs numpy). Undo with `git apply -R`.
   - The trace is written at image 4,200 (`NX_CORETRACE_AT`), late in the walk: that image is long because of it.
   - `NX_CTWHO=<thread>` adds that thread's stacks to the log (`[cts]`), when it runs more than 3 ms in a row, from 25 s after the start.
3. The time spent in each function: `NX_PROF=18 NX_PROF_START=38 NX_PROF_OUT=<file>`.
