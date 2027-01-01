# New Super Mario Bros. U Deluxe

What is known about this game. What serves every game is in [ENGINE.md](../../../ENGINE.md). **Update it in the same commit as the change; date the figures and name the version.**

*Last updated: 2027-01-02, Koï 0.15.0, game version 1.0.2.*

## State

A 32-bit game (SDK 4.4.0): the first one Koï runs. On a Mac (M4), installed as a player does: title screen, menus, world map, level 1-1, the start of 1-2 and of the Boost Rush mode, in French, 60 fps, a save file written. Played by hand for 7 minutes without a crash.

On a PC (RTX 4060, Windows), the same scenes by script, without a window: 60 fps, longest frame 90 ms, no draw skipped, no shader missing. The pictures are the same as the Mac's.

Still open:

- Nothing past the start of level 1-2 seen.
- Sound not confirmed by ear.
- On a PC: never played by hand.

## Figures

- Installing: 11 minutes on the Mac, with another game running part of the time; 5 minutes on the PC (Ryzen 5 5600, 2027-01-02). 7,002 shader stages, none failed; 2.7 GB on the disk.
- Longest frame of a first start: 0.57 s, between the opening and the title screen.
- In play, 17 to 23 ms at most a frame; 74 and 269 ms behind the black screens as 1-2 loads (2026-12-31).

## Good to know

- It reads the console's Mii models (`0100000000000802`) for its demo, and stops without them. A normal installation provides them (`tools/unpack/mii.py`).
- `NVNmappingRequest` is 0x28 bytes, as in 64-bit games, with a 4-byte pool pointer.
- The bone index (vertex attribute 4) is an unsigned integer. Without `shader_manifest.tsv` the installation prepared these stages for a float, and 28 were translated again in the middle of a level: models and scenery came late. 14 of the 28 are enough for the scan to find the other 14.
- `mtl_pipelines.bin`: 472 pipelines, from play by hand and scripted runs of levels 1-1 and 1-2 and of the Boost Rush mode.

## Fixed

| What was seen | Why |
|---|---|
| Mario and Goombas walk on air between the pillars of 1-1 | The sloping bridges were there, but see-through. The game draws its animated tiles over an atlas read from the disc (2048x512); used first as a target, it started empty and lost the still tiles |
| Nothing seen: found by comparing 365,000 instructions with Unicorn | `VRECPS` and `VRSQRTS` round twice, their ARM64 versions once |

## False trails

- The bridges are not a skipped draw, nor a matter of rounding or denormals: `NX_SYNC_SHADERS=1` and `NX_FPCR_INIT=1000000` change nothing.
