# New Super Mario Bros. U Deluxe

What is known about this game. What serves every game is in [ENGINE.md](../../../ENGINE.md). **Update it in the same commit as the change; date the figures and name the version.**

*Last updated: 2026-12-31, branch `feat/32-bit-games`, game version 1.0.2.*

## State

A 32-bit game (SDK 4.4.0): the first one Koï runs. On a Mac (M4), installed as a player does: title screen, main menu and the choice of players, in French, 60 fps, a save file written. 57 seconds at most without a crash.

Still open:

- No level played yet. With scripted buttons, the choice of one player is as far as it went.
- Sound never listened to: every run had `NX_NO_AUDIO=1`.
- PCs: not tried. `tools/gen.py` has to read the converted modules first.

## Figures

- Installing: 11 minutes, with another game running part of the time. 7,002 shader stages, none failed; 2.7 GB on the disk.
- Two vertex stages are still missing from the pack at frame 328, and translated while the game runs.
- Longest frame of a first start: 0.57 s, between the opening and the title screen.

## Good to know

- It reads the console's Mii models (`0100000000000802`) for its demo, and stops without them. A normal installation provides them (`tools/unpack/mii.py`).
- `NVNmappingRequest` is 0x28 bytes, as in 64-bit games, with a 4-byte pool pointer.
