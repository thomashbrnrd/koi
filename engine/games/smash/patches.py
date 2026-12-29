"""Smash's single-instruction patches (pipeline/nxgen.py --patches: guest address -> C code; their functions are emitted
in C). Each checks the word it replaces, so it only applies to the code it was written for (data/smash's main).

Movie pre-roll (games/smash/NOTES.md): before a movie plays, its MOVIE_PLAYBACK thread holds the player's lock - the
one the main thread then waits for - and sleeps 10 ms at a time until the video queue has more than 1 frame and the
audio has filled more than 16 of its PCM buffers (more than 8 in the other playback mode), for at most 125 passes. In
this mode the player has 16 PCM buffers and nothing drains them before playback starts, so "more than 16" never holds
and every movie start waited out the whole 1.25 s with the game frozen (the opening movie). More than 15 is the pool
full: the pre-roll still waits for its frames and a full audio pool, and stops as soon as it has them.
"""

import struct

PREROLL_AUDIO = 0x70036F2D50  # orr w26, wzr, #0x10: the audio buffers the pre-roll waits for (count > this)


def _preroll_audio(gen, a):
    w = struct.unpack_from("<I", gen.nso.image, a - gen.base)[0]
    assert w == 0x321C03FA, f"{a:#x}: {w:#010x} is not orr w26, wzr, #0x10"
    return "c->x[26] = 15;  /* orr w26, wzr, #0x10: the pre-roll waits for more than 15 audio buffers (all 16) */"


PATCHES = {PREROLL_AUDIO: _preroll_audio}
