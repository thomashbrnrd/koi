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

VFR_INTERVAL_ARG = 0x70016183e8  # mov w1, w0 (the framework's vsync count) before bl VFR::updateInterval


def _vfr_interval(gen, a):
    w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
    assert w == 0x2A0003E1, f'{a:#x}: {w:#010x} is not mov w1, w0'
    return ('{ extern uint32_t rt_frame_vblanks(uint32_t game); '
            'c->x[1] = rt_frame_vblanks((uint32_t)c->x[0]); }  /* mov w1, w0: the vsyncs the last frame took */')


# Past 60 (NX_UNLOCK_FPS=1: no vsync pacing): updateInterval's ratio - the per-frame step over the 30 fps base - from the
# time the last frame really took (rt_frame_ratio: 1/60 s 0.5, 1/90 s 0.33), so the game keeps real time at any frame
# rate. Both places the ratio is made: from a new interval (interval / base), and the last one kept.
VFR_RATIO_NEW = 0x7001c011f4   # fmul s1, s2, s1   (1 / base * interval)
VFR_RATIO_KEPT = 0x7001c01204  # ldr s1, [x0, #0x30]


def _word(gen, a, want, what):
    w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
    assert w == want, f'{a:#x}: {w:#010x} is not {what}'


def _vfr_ratio_new(gen, a):
    _word(gen, a, 0x1E210841, 'fmul s1, s2, s1')
    return ('{ extern float rt_frame_ratio(float game); float a_, b_; uint32_t u_; memcpy(&a_, &c->v[2], 4); '
            'memcpy(&b_, &c->v[1], 4); a_ = rt_frame_ratio(a_ * b_); memcpy(&u_, &a_, 4); c->v[1] = u_; }'
            '  /* fmul s1, s2, s1: the step ratio */')


def _vfr_ratio_kept(gen, a):
    _word(gen, a, 0xBD403001, 'ldr s1, [x0, #0x30]')
    return ('{ extern float rt_frame_ratio(float game); uint32_t u_ = LD32(c->x[0] + 0x30); float a_; memcpy(&a_, &u_, 4); '
            'a_ = rt_frame_ratio(a_); memcpy(&u_, &a_, 4); c->v[1] = u_; }  /* ldr s1, [x0, #0x30]: the step ratio */')


# v1.9.0, the nce build: the same mov w1, w0, as a call to the runtime (cpu_nce/nce.h NCE_SVC_VBLANKS)
WORDS = {a: (0x2A0003E1, 0xD4000001 | 0xB07 << 5) for a in (0x7000CF9ACC, 0x700128103C)}
PATCHES = {VFR_INTERVAL_ARG: _vfr_interval, VFR_RATIO_NEW: _vfr_ratio_new, VFR_RATIO_KEPT: _vfr_ratio_kept}
