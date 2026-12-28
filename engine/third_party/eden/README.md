# Eden shader recompiler (vendored subset)

From Eden (the yuzu fork), commit `e0d47f2790e3f758fa2188926a0bb2f56af6b310` (2026-10-16), <https://git.eden-emu.dev/eden-emu/eden>:

- `src/shader_recompiler/` — the Maxwell → IR → SPIR-V translator. The GLSL and GLASM backends are left out.
- `src/common/` — the few headers it includes (`common_types.h`, `bit_field.h`, `swap.h`, `assert.h`, `alignment.h`,
  `div_ceil.h`, `common_funcs.h`, `container_hash.h`, `container/`), unchanged. Eden's `logging.h` and `settings.h`
  are not vendored: nxnative's stand-ins are in `tools/nxshader/compat/common/`.

nxnative's front end over it is `tools/nxshader` (`nxshader.cpp`: the Environment, a fixed desktop Vulkan 1.3
profile, the pak entry; `nxxlate.cpp`: the offline tool). Design: `docs/SHADERS.md`.

License: GPL-3.0-or-later (Eden) / GPL-2.0-or-later (yuzu), see `LICENSE.txt`. nxnative is for personal use; see
`third_party/README.md` (the GPL list).

## nxnative changes (each marked `nxnative:`)

What the translator would bake in, moved to run time, and the binding model the runtime has (the one Ryujinx's
translation gave it, `runtime64/nvn/vulkan/exec.c`):

- `backend/bindings.h`, `backend/spirv/spirv_emit_context.*`: the stage's descriptor set (`Bindings::nx_set`: 0 vertex
  and compute, 1 fragment); the support buffer at set 0 binding 0 (`NxSupport`, exec.c `SupportBuf`); the point size
  as specialization constant 2 (`NxPointSize`); a zeroed output for each varying the vertex stage doesn't write,
  under bool specialization constant 16 + location; FragCoord declared for the render scale of texel fetches
  (`NxScalesFetch`); `clip_distance_written` thread_local (the runtime translates on worker threads).
- `backend/spirv/emit_spirv_special.cpp`: the alpha test at run time (specialization constant 3 = Maxwell
  AlphaTestOp, the reference a fragment push constant), the per-draw tint of colour target 0, mirror mode's clip x
  and the zeroed varyings in the epilogue; the point size from the specialization constant.
- `backend/spirv/emit_spirv_context_get_set.cpp`: FragCoord through the support buffer's scale, offset and mirror;
  point size stores store the specialization constant.
- `backend/spirv/emit_spirv_image.cpp`: Ryujinx's per-texture render scale for texel fetches, image loads and size
  queries of 2D textures (support buffer `render_scale`).
- `backend/spirv/emit_spirv_undefined.cpp`: undefined registers read zero (an undefined image coordinate faulted the
  GPU in Super Mario Party).
- `ir_opt/texture_pass.cpp`: a texture's handle is looked up by where it lives (the offline translation has no
  constant buffers: the environment answers with a token naming the word); images move their texels as uint (raw
  bits); 1D textures are sampled as 2D (Ryujinx's `Sample1DAs2D`).
- `runtime_info.h`: `NxStageInfo` (what the stage's program header says about target 0, the render scale bases).
- `frontend/ir/attribute.h`: `IsGeneric` up to `Generic31W` (it stopped at `Generic31X`).
- `frontend/maxwell/indirect_branch_table_track.cpp`, `environment.h` (`NxCodeEnd`, `NxCbuf1Size`): a BRX whose index
  is clamped by a constant buffer value or a register (`IMNMX (cbuf)` / `(reg)`) gets its c1 jump table sized from
  c1 - up to the next table another BRX loads, while the entries are branch targets inside the code (Link's
  Awakening's lighting shaders).
- `ir_opt/texture_pass.cpp`, `shader_info.h` (`NX_BINDLESS_POOL_CBUF`): a bindless handle that can't be tracked to a
  constant buffer (Super Mario Party reads one from a varying) becomes an array of 32 textures over the texture pool,
  indexed by the handle's texture id (Ryujinx's BindlessToArray; the runtime's handle type 4).
