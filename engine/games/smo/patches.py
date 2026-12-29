"""SMO's patches (pipeline/nxgen.py --patches: guest address -> C code; their functions are emitted in C).

Yaz0 decompression, hot plain guest code while loading (runtime64/hle/yaz0.cpp): the first instruction of each
function calls the native version and returns. main is stripped, so these go by address, not by an HLE mark; each
checks the word it replaces, so it only applies to the code it was written for (v1.4.1 main).
"""

import struct

WHOLE = (
    0x700097DAE4  # ldr w5, [x1, #4]: the decompressed size of a whole .szs in memory
)
STREAM = 0x700097CFD0  # ldrb w10, [x0, #0x1a]: one chunk of a stream (the header bytes still to read)


def _native(want, fn):
    def patch(gen, a):
        w = struct.unpack_from("<I", gen.nso.image, a - gen.base)[0]
        assert w == want, (
            f"{a:#x}: {w:#010x} is not the entry of the Yaz0 function {fn} was written for"
        )
        return f"{{ extern void {fn}(Cpu *); {fn}(c); return; }}  /* {a:#x}: runtime64/hle/yaz0.cpp */"

    return patch


PATCHES = {
    WHOLE: _native(0xB9400425, "hle_yaz0_decompress"),
    STREAM: _native(0x3940680A, "hle_yaz0_decompress_chunk"),
}

# The shader program archive's setup (runtime64/hle/offset_list.cpp): four walks down the file's list of records, one
# per stage a variation has, each from the head: quadratic. Each `cbz wN, done` before a walk becomes the cursor's
# answer and a jump to `done`; x22 is the head on the way in and the record on the way out. What the loops leave in
# x8-x13 is dead at `done` (the call's arguments are set there, w8 is loaded after it).
ARCHIVE_SETUP = 0x70009AD940  # sub sp, sp, #0x90
WALKS = {
    0x70009ADB40: (0x3400048A, 10, 0x70009ADBD0),
    0x70009ADC4C: (0x340004CA, 10, 0x70009ADCE4),
    0x70009ADD58: (0x340004A9, 9, 0x70009ADDEC),
    0x70009ADE58: (0x34000489, 9, 0x70009ADEE8),
}


def _word(gen, a, want):
    w = struct.unpack_from("<I", gen.nso.image, a - gen.base)[0]
    assert w == want, (
        f"{a:#x}: {w:#010x}, not the instruction this patch was written for ({want:#010x})"
    )


def _archive_setup(gen, a):
    _word(gen, a, 0xD10243FF)
    return "{ extern void hle_offset_list_reset(void); hle_offset_list_reset(); c->sp -= 0x90; }  /* sub sp, sp, #0x90 */"


def _walk(gen, a):
    want, count, done = WALKS[a]
    _word(gen, a, want)
    return (
        f"{{ extern uint64_t hle_offset_list_at(uint64_t, uint32_t); "
        f"c->x[22] = hle_offset_list_at(c->x[22], (uint32_t)c->x[{count}]); goto L_{done:x}; }}  /* {a:#x} */"
    )


PATCHES[ARCHIVE_SETUP] = _archive_setup
PATCHES.update({a: _walk for a in WALKS})
