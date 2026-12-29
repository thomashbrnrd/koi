"""Pikmin 4's single-instruction patches (pipeline/nxgen.py --patches: guest address -> C code; their functions are
emitted in C). Each checks the word it replaces, so it only applies to the code it was written for (data/pikmin4 main).

Frame rate (games/pikmin4/NOTES.md, 2026-10-23): two things hold Unreal at 30 fps here.
- The engine runs with bUseFixedFrameRate, FixedFrameRate 30 (UEngine+0x7a4 bit 6, +0x7a8; the constructor's default
  30, the ini sets the flag): UEngine::UpdateTimeAndHandleMaxTickRate (f_7005b09e20) sleeps the game thread to
  1 / FixedFrameRate and then steps the clock by exactly that (FApp::CurrentTime = last + 1 / FixedFrameRate) - the
  world's delta time is always 1/30 s, whatever the real frame time. Raising the frame rate alone would run the game
  fast; a fixed 60 alone would run it slow whenever a frame misses 60 (the late-frame path steps by 1 / rate too).
- The Switch RHI paces presents itself (NVN present interval 0): its thread waits rhi.SyncInterval / 60 s after the
  last present (2), and a vsync timing thread steps by the same interval.
NX_MAX_FPS (runtime64/nvn/objects.c) replaces both at their reads: the rate the engine waits to (rt_fixed_frame_rate),
the step - the frame's real time, between NX_MAX_FPS and the game's 30 (rt_frame_step_rate: a frame that misses 60
doesn't slow the game down) - and the CVar's value (rt_sync_interval: 60 / n, 0 for a rate that doesn't divide 60).
Unset: the game's own.
"""

import struct


def _word(gen, a, want, what):
    w = struct.unpack_from("<I", gen.nso.image, a - gen.base)[0]
    assert w == want, f"{a:#x}: {w:#010x} is not {what}"


# UEngine::FixedFrameRate in UpdateTimeAndHandleMaxTickRate: the rate it waits to; the clock's reset after a time
# manipulation; the clock's step after the wait; and on a late frame (no wait) the step, taken only when the rate is
# the one it waited to (s8): there s8 gets the step's rate too
WAIT = {
    0x7005B09F20: 8,  # ldr s8, [x19, #0x7a8]
    0x7005B0A4B8: 0,
}  # ldr s0, [x19, #0x7a8]
STEP = (
    0x7005B0A0A0,  # ldr s0, [x19, #0x7a8]
    0x7005B0A394,
)  # ldr s0, [x19, #0x7a8]; fcmp s8, s0; b.ne


def _ffr(gen, a, reg, fn, also=""):
    _word(gen, a, 0xBD47AA60 | reg, f"ldr s{reg}, [x19, #0x7a8]")
    return (
        f"{{ extern float {fn}(float game); uint32_t u_ = LD32(c->x[19] + 0x7a8); float f_; memcpy(&f_, &u_, 4); "
        f"f_ = {fn}(f_); memcpy(&u_, &f_, 4); c->v[{reg}] = u_;{also} }}  /* FixedFrameRate */"
    )


def _wait(gen, a):
    return _ffr(gen, a, WAIT[a], "rt_fixed_frame_rate")


def _step(gen, a):
    return _ffr(
        gen, a, 0, "rt_frame_step_rate", " c->v[8] = u_;" if a == STEP[1] else ""
    )


# rhi.SyncInterval's value (an int per CVar set: [shadow + 4 * (render thread?)]) - in the RHI's present wait, the
# vsync timing thread, and the NVN window's present interval
SYNC = "extern uint32_t rt_sync_interval(uint32_t game); "


def _sync_present(gen, a):
    _word(gen, a, 0xB8687B5A, "ldr w26, [x26, x8, lsl #2]")
    return (
        "{ "
        + SYNC
        + "c->x[26] = rt_sync_interval(LD32(c->x[26] + (c->x[8] << 2))); }  /* rhi.SyncInterval */"
    )


def _sync_vsync(gen, a):
    _word(gen, a, 0xBC685AC0, "ldr s0, [x22, w8, uxtw #2]")
    return (
        "{ "
        + SYNC
        + "c->v[0] = rt_sync_interval(LD32(c->x[22] + ((uint64_t)(uint32_t)c->x[8] << 2))); }"
        "  /* rhi.SyncInterval */"
    )


def _sync_window(gen, a):
    _word(gen, a, 0xB8687AA8, "ldr w8, [x21, x8, lsl #2]")
    return (
        "{ "
        + SYNC
        + "c->x[8] = rt_sync_interval(LD32(c->x[21] + (c->x[8] << 2))); }  /* rhi.SyncInterval */"
    )


PATCHES = {**{a: _wait for a in WAIT}, **{a: _step for a in STEP}}
PATCHES.update(
    {0x7003E78044: _sync_present, 0x7003E87698: _sync_vsync, 0x7006051404: _sync_window}
)
