"""BotW's single-instruction patches (pipeline/nxgen.py --patches: guest address -> C code; their functions are emitted
in C). Each checks the word it replaces, so it only applies to the code it was written for (v1.6.0 main).

60 fps (games/botw/NOTES.md): every frame the render thread's framework tick (f_7001618350) asks the framework for the
vsyncs the last frame took and hands that to ksys::VFR::updateInterval (f_7001c01180), which scales every per-frame
step of the game by it over its 30 fps base (2 vsyncs: 1.0; 3: 1.5). The framework's own measure never goes under 2
(its frame-rate logic, f_70016148c0, clamps there), so at 60 fps the game would run twice too fast. With the runtime
presenting every vsync (NX_PRESENT_INTERVAL=1, game.toml), it passes the vsyncs the frame really took instead
(rt_frame_vblanks, runtime64/nvn/objects.c): 1 -> 0.5 a frame at 60 fps, 2 -> 1.0 when a frame misses one.
"""

import struct

VFR_INTERVAL_ARG = 0x70016183E8  # mov w1, w0 (the framework's vsync count) before bl VFR::updateInterval


def _vfr_interval(gen, a):
    w = struct.unpack_from("<I", gen.nso.image, a - gen.base)[0]
    assert w == 0x2A0003E1, f"{a:#x}: {w:#010x} is not mov w1, w0"
    return (
        "{ extern uint32_t rt_frame_vblanks(uint32_t game); "
        "c->x[1] = rt_frame_vblanks((uint32_t)c->x[0]); }  /* mov w1, w0: the vsyncs the last frame took */"
    )


# Past 60 (NX_UNLOCK_FPS=1: no vsync pacing): updateInterval's ratio - the per-frame step over the 30 fps base - from the
# time the last frame really took (rt_frame_ratio: 1/60 s 0.5, 1/90 s 0.33), so the game keeps real time at any frame
# rate. Both places the ratio is made: from a new interval (interval / base), and the last one kept.
VFR_RATIO_NEW = 0x7001C011F4  # fmul s1, s2, s1   (1 / base * interval)
VFR_RATIO_KEPT = 0x7001C01204  # ldr s1, [x0, #0x30]


def _word(gen, a, want, what):
    w = struct.unpack_from("<I", gen.nso.image, a - gen.base)[0]
    assert w == want, f"{a:#x}: {w:#010x} is not {what}"


def _vfr_ratio_new(gen, a):
    _word(gen, a, 0x1E210841, "fmul s1, s2, s1")
    return (
        "{ extern float rt_frame_ratio(float game); float a_, b_; uint32_t u_; memcpy(&a_, &c->v[2], 4); "
        "memcpy(&b_, &c->v[1], 4); a_ = rt_frame_ratio(a_ * b_); memcpy(&u_, &a_, 4); c->v[1] = u_; }"
        "  /* fmul s1, s2, s1: the step ratio */"
    )


def _vfr_ratio_kept(gen, a):
    _word(gen, a, 0xBD403001, "ldr s1, [x0, #0x30]")
    return (
        "{ extern float rt_frame_ratio(float game); uint32_t u_ = LD32(c->x[0] + 0x30); float a_; memcpy(&a_, &u_, 4); "
        "a_ = rt_frame_ratio(a_); memcpy(&u_, &a_, 4); c->v[1] = u_; }  /* ldr s1, [x0, #0x30]: the step ratio */"
    )


VFR_INTERVAL_1_9 = 0x7000CF9ACC, 0x700128103C  # v1.9.0: the same mov w1, w0
# the nce build: it becomes a call to the runtime (cpu_nce/nce.h NCE_SVC_VBLANKS)
WORDS = {a: (0x2A0003E1, 0xD4000001 | 0xB07 << 5) for a in VFR_INTERVAL_1_9}
# v1.9.0: the lock of the job queue its three threads share (sead::JobQueue). Taken and released with ldaxr / stxr loops, it
# could stay free for 100 ms on a Mac while three cores kept breaking each other's stxr. Now casa, waiting on a plain read, and stlr.
NOP = 0xD503201F
for _at, _cbnz in (0x7000EF6368, 0x35FFFF6E), (0x7000EF63FC, 0x35FFFF6E):
    _old = (0x885FFD2E, 0x3400006E, 0xD5033F5F, 0x17FFFFFD, 0x880E7D2A, 0x35FFFF6E)
    _new = (0x2A1F03EE, 0x88EE7D2A, _cbnz, 0x14000003, NOP, NOP)
    WORDS |= {_at + 4 * i: pair for i, pair in enumerate(zip(_old, _new))}
WORDS |= {
    0x7000EF63D4: (0x885F7D2F, 0x889FFD3F),
    0x7000EF63D8: (0x710005FF, 0x14000004),
    0x7000EF63E0: (0x880FFD3F, NOP),
}
PATCHES = {
    **{a: _vfr_interval for a in (VFR_INTERVAL_ARG, *VFR_INTERVAL_1_9)},
    VFR_RATIO_NEW: _vfr_ratio_new,
    VFR_RATIO_KEPT: _vfr_ratio_kept,
}
