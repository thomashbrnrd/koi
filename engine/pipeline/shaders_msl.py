"""SPIR-V (tools/nxshader: eden's shader_recompiler, the Vulkan translation) -> Metal: the shader half of the Metal
backend (runtime64/nvn/metal).

One pak entry in (xlate/<key>.entry, nxxlate's: the stage's resource records and its SPIR-V; the format is at the top
of tools/nxshader/nxshader.cpp), the same entry for Metal out: the records' bindings replaced by Metal slots, flag 16
when the stage reads the support buffer, and the stage's metallib in place of the SPIR-V (padded to 4 bytes).

  1. slots (rebind), from the entry's records in their order: buffers 0.. (the support buffer - set 0 binding 0 - at
     0 when the module declares it, then the constant buffers, then the storage buffers), textures 0.. (the sampled
     ones first: a sampled texture's sampler takes the same slot, so they stay under Metal's 16 samplers; then texel
     buffers and images). An array of N takes N slots. The SPIR-V's Binding decorations are rewritten to those slots
     (every variable of a binding: eden declares one per element type of a buffer, aliases spirv-cross keeps on one
     slot) and its DescriptorSet to 0; spirv-cross keeps them (--msl-decoration-binding). Buffer slots from MAX_BUF
     belong to the runtime: ZERO_SLOT (the constant (0, 0, 0, 1) of unbound vertex attributes), NX_ALPHA_SLOT, then
     vertex stream s at VB_TOP - s.
  2. spirv-cross --msl, entry points renamed vs_main / fs_main / cs_main. The draw state eden's translation takes at
     run time comes through as Metal function constants with the same numbers (the specialization constants of the
     nxnative: changes in third_party/eden): 2 the point size (float), 3 the alpha test's comparison (uint, Maxwell
     AlphaTestOp, 8 always), 16 + l the zeroed varying l (bool).
  3. what Metal needs on top (fix_msl):
     - fragment: the alpha test's reference, a push constant in the SPIR-V (float at offset 0), is buffer
       NX_ALPHA_SLOT (spirv-cross would put it on slot 0, the support buffer's).
     - vertex: two clip-space fixes under function constants: NVN's -1..1 depth range becomes Metal's 0..1
       (nx_depth_m1, NX_FC_DEPTH_M1), and NVN's lower-left window origin mirrors y (nx_flip_y, NX_FC_FLIP_Y); Vulkan
       has both as pipeline state. Otherwise the translated clip space is Metal's own convention (y up, origin
       top-left: the Vulkan backend gets it with a negative-height viewport). And each zeroed varying is an output
       only while its function constant is on (a stage keeps up to 30 of them, written or zeroed: fewer outputs for
       Metal to carry).
  4. xcrun metal / metallib -> the metallib.
Needs spirv-cross and Xcode's Metal compiler (xcrun -f metal). Steps 1-3 run anywhere (to_msl: checking them on
another machine).
"""

import os
import re
import struct
import subprocess
import sys
from pathlib import Path

VB_TOP = 30  # vertex stream s binds at buffer slot VB_TOP - s (s < 16)
ZERO_SLOT = 14
MAX_BUF = 14  # a stage's own buffers: slots 0 .. MAX_BUF - 1
MAX_BUF_COMPUTE = 31  # (the runtime keeps no slot there: all of Metal's)
NX_FC_DEPTH_M1, NX_FC_FLIP_Y, NX_FC_POINT_SIZE, NX_FC_ALPHA_OP, NX_FC_PAD = (
    0,
    1,
    2,
    3,
    16,
)
NX_ALPHA_SLOT = 15  # (a fragment stage's buffers end below ZERO_SLOT)
ENTRY = {0: "vs_main", 1: "fs_main", 5: "cs_main"}
EXEC_MODEL = {0: "vert", 1: "frag", 5: "comp"}
RYU_BUFFER = 2  # (a texture record's type: Ryujinx SamplerType)
SPIRV_CROSS = os.environ.get("NX_SPIRV_CROSS", "spirv-cross")

# SPIR-V opcodes / enums used here
OP_VARIABLE, OP_DECORATE = 59, 71
DEC_BINDING, DEC_SET = 33, 34
STAGE_HEAD = "<6BH7I"  # (an entry's stage header, 36 bytes at 24)


def parse_entry(e):
    """(stage header fields, [records]) of a one-stage pak entry. A record: [kind, binding, count, offset of its
    binding in the entry]; kind cbuf / sbuf / tex (sampled) / texbuf / img."""
    h = list(struct.unpack_from(STAGE_HEAD, e, 24))
    _stage, ncb, nsb, ntx, nim = h[:5]
    at = h[10]
    recs = []
    for _ in range(ncb):
        recs.append(["cbuf", struct.unpack_from("<H", e, at)[0], 1, at])
        at += 4
    for _ in range(nsb):
        recs.append(["sbuf", struct.unpack_from("<H", e, at)[0], 1, at])
        at += 8
    for i in range(ntx + nim):
        b, t = struct.unpack_from("<HH", e, at)
        n = struct.unpack_from("<H", e, at + 12)[0] or 1
        recs.append(
            [
                "img" if i >= ntx else "texbuf" if (t & 0xFF) == RYU_BUFFER else "tex",
                b,
                n,
                at,
            ]
        )
        at += 20
    return h, recs


def rebind(spv, recs, max_buf=MAX_BUF):
    """SPIR-V with every resource on a Metal slot -> (new SPIR-V bytes, {binding: slot}, reads the support buffer)."""
    words = list(struct.unpack(f"<{len(spv) // 4}I", spv))
    binding_at, sets = (
        {},
        {},
    )  # (variable: where its Binding operand is; its DescriptorSet decoration's)
    i = 5
    while i < len(words):
        n, op = words[i] >> 16, words[i] & 0xFFFF
        if not n:
            raise ValueError("bad SPIR-V")
        if op == OP_DECORATE and n >= 4:
            if words[i + 2] == DEC_BINDING:
                binding_at[words[i + 1]] = i + 3
            elif words[i + 2] == DEC_SET:
                sets[words[i + 1]] = i + 3
        i += n
    support = any(
        words[a] == 0 and words[sets[v]] == 0
        for v, a in binding_at.items()
        if v in sets
    )
    slots, nbuf, ntex = {}, 1 if support else 0, 0
    for k, b, n, _ in recs:
        if k in ("cbuf", "sbuf"):
            slots[b], nbuf = nbuf, nbuf + n
    for k, b, n, _ in recs:  # (sampled textures first: their samplers share the slot)
        if k == "tex":
            slots[b], ntex = ntex, ntex + n
    nsmp = ntex
    for k, b, n, _ in recs:
        if k in ("texbuf", "img"):
            slots[b], ntex = ntex, ntex + n
    if nbuf > max_buf:
        raise ValueError(
            f"{nbuf} buffers: past the slots the runtime keeps for its own"
        )
    if nsmp > 16:
        raise ValueError(f"{nsmp} samplers: Metal has 16 per stage")
    for v, a in binding_at.items():
        b = words[a]
        if b == 0 and v in sets and words[sets[v]] == 0:
            s = 0  # (the support buffer)
        elif b in slots:
            s = slots[b]
        else:
            raise ValueError(
                f"the module declares binding {b}, the entry has no record of it"
            )
        words[a] = s
        if v in sets:
            words[sets[v]] = 0
    return struct.pack(f"<{len(words)}I", *words), slots, support


def _before_returns(src, entry, code):
    body = src[src.index(f" {entry}(") :]
    if body.count("return out;") == 0:
        raise ValueError(f'{entry} without "return out;"')
    return src[: len(src) - len(body)] + body.replace(
        "return out;", "{ " + code + "return out; }"
    )


def fix_msl(src, stage):
    """What Metal needs beyond spirv-cross' translation (module docstring, step 3)."""
    if stage == 1:
        src, n = re.subn(
            r"(\bnx_alpha\s*\[\[buffer\()\d+(\)\]\])", rf"\g<1>{NX_ALPHA_SLOT}\2", src
        )
        if not n and "nx_alpha_block" in src:
            raise ValueError(
                "the alpha test's reference is not an entry point argument"
            )
        return src
    if stage != 0:
        return src
    head = (
        f"constant bool nx_depth_m1 [[function_constant({NX_FC_DEPTH_M1})]];\n"
        f"constant bool nx_flip_y [[function_constant({NX_FC_FLIP_Y})]];\n"
    )
    src, n = re.subn(
        r"(using namespace metal;\n)", lambda m: m.group(1) + "\n" + head, src, count=1
    )
    if not n:
        raise ValueError('MSL without "using namespace metal;"')
    # the zeroed varyings: outputs only while their function constants are on (spirv-cross declares each constant
    # as <name>_tmp [[function_constant(id)]], then <name> with its default)
    fc = {
        int(i): name
        for name, i in re.findall(
            r"constant bool (\w+) \[\[function_constant\((\d+)\)\]\];", src
        )
    }

    def pad(m):
        name = fc.get(NX_FC_PAD + int(m.group(2)))
        return (
            m.group(1) + (f", function_constant({name})" if name else "") + m.group(3)
        )

    src = re.sub(r"(\n\s*float4 nx_pad(\d+) \[\[user\(locn\d+\))(\]\];)", pad, src)
    fix = (
        "if (nx_flip_y) out.gl_Position.y = -out.gl_Position.y;\n"
        "if (nx_depth_m1) out.gl_Position.z = (out.gl_Position.z + out.gl_Position.w) * 0.5;\n"
    )
    return _before_returns(src, ENTRY[stage], fix)


def to_msl(e, tmp, msl_version="30100"):
    """A pak entry -> (MSL, stage header fields, records, {binding: slot}, reads the support buffer). tmp: a path
    prefix for the rebound SPIR-V."""
    h, recs = parse_entry(e)
    stage, spv_off, nwords = h[0], h[11], h[12]
    if stage not in ENTRY:
        raise ValueError(f"stage {stage}")
    spv, slots, support = rebind(
        e[spv_off : spv_off + 4 * nwords],
        recs,
        MAX_BUF_COMPUTE if h[0] == 5 else MAX_BUF,
    )
    sp = tmp + ".spv"
    with open(sp, "wb") as f:
        f.write(spv)
    r = subprocess.run(
        [
            SPIRV_CROSS,
            sp,
            "--msl",
            "--msl-version",
            msl_version,
            "--msl-decoration-binding",
            "--msl-texture-buffer-native",
            "--msl-pad-fragment-output",
            "--rename-entry-point",
            "main",
            ENTRY[stage],
            EXEC_MODEL[stage],
        ],
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        check=False,
    )
    os.remove(sp)
    if r.returncode:
        raise ValueError(f"spirv-cross: {r.stderr.strip()[-500:]}")
    return fix_msl(r.stdout, stage), h, recs, slots, support


def translate(e, tmp, sdk="macosx", msl_version="30100"):
    """A pak entry (bytes) -> the Metal one. Raises on failure. tmp: a path prefix for the intermediate files. sdk:
    the Metal target, macosx or iphoneos (docs/IOS.md: the same MSL, compiled for each platform's GPU), or 'source': the
    MSL itself, which the runtime has macOS compile (no Xcode)."""
    msl, h, recs, slots, support = to_msl(e, tmp, msl_version)
    if sdk == "source":
        return metal_entry(e, h, recs, slots, support, msl.encode())
    mp, air, lib = tmp + ".metal", tmp + ".air", tmp + ".metallib"
    try:
        with open(mp, "w", newline="\n") as f:
            f.write(msl)
        r = subprocess.run(
            [
                "xcrun",
                "-sdk",
                sdk,
                "metal",
                "-c",
                "-O3",
                "-std=metal3.1",
                "-fno-fast-math",
                "-w",
                mp,
                "-o",
                air,
            ],
            capture_output=True,
            text=True,
            errors="replace",
            check=False,
        )
        if r.returncode:
            raise ValueError(f"metal: {r.stderr.strip()[-800:]}")
        r = subprocess.run(
            ["xcrun", "-sdk", sdk, "metallib", air, "-o", lib],
            capture_output=True,
            text=True,
            errors="replace",
            check=False,
        )
        if r.returncode:
            raise ValueError(f"metallib: {r.stderr.strip()[-500:]}")
        code = Path(lib).read_bytes()
    finally:
        for p in (mp, air, lib):
            if os.path.exists(p):
                os.remove(p)
    return metal_entry(e, h, recs, slots, support, code)


def metal_entry(e, h, recs, slots, support, code):
    code += b"\0" * (-len(code) % 4)
    out = bytearray(
        e[: h[11]]
    )  # (the header and the records; the code goes where the SPIR-V was)
    for k, b, n, at in recs:
        struct.pack_into("<H", out, at, slots[b])
    h[5] |= 16 if support else 0
    h[12] = len(code) // 4
    struct.pack_into(STAGE_HEAD, out, 24, *h)
    return bytes(out) + code


if (
    __name__ == "__main__"
):  # shaders_msl.py <entry>...: each one's MSL as <entry>.metal (debugging; no Xcode needed)
    for p in sys.argv[1:]:
        msl, h, recs, slots, support = to_msl(Path(p).read_bytes(), p + ".tmp")
        with open(p + ".metal", "w", newline="\n") as f:
            f.write(msl)
        print(p, "slots", slots, "support" if support else "")
