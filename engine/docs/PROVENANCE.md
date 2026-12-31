# Provenance

runtime64/ and tools/ (except tools/unpack) came from the author's lasrecomp project; snapshot below. From here on they are nxnative code. (2026-10-17: lasrecomp's runtime/ (Link's Awakening) and runtime32/ (32-bit titles) were removed: no 32-bit titles left; the parts runtime64 used - cpu.h, simd.h, simd_fp.h, compat/, nvn/nvn_sigs.* and tools/nvn_sigs.py - moved into runtime64/ and tools/.)

```
185a295d83aab9ff87dd30d7e128f3218a1af5da
 M docs/a32-design.md
 M runtime64/dispatch64.c
 M runtime64/hle/input64.c
 M runtime64/hle/pl64.c
 M runtime64/kernel64.c
 M runtime64/loader64.c
 M runtime64/main64.c
 M runtime64/nvn/cmdbuf.c
 M runtime64/nvn/las_compat.h
 D runtime64/nvn/maxwell/（删除：着色器改成离线翻译，tools/ryuxlate）
 M runtime64/nvn/objects.c
 M runtime64/nvn/tegra.c
 M runtime64/nvn/vulkan/device.c
 M runtime64/nvn/vulkan/exec.c
 M runtime64/nvn/vulkan/textures.c
 M runtime64/os_win.c
 M runtime64/rt64.h
 M runtime64/services/audio64.c
 M runtime64/services/fs64.c
 M tools/build64.py
 M tools/gen.py
 M tools/nso.py
?? docs/movie-decoder.md
?? runtime64/hle/applets64.c
?? runtime64/hle/fiber64.c
?? runtime64/hle/hidmore64.c
?? runtime64/hle/movie64.c
?? runtime64/hle/net64.c
?? runtime64/hle/sdk_check.c
?? runtime64/hle/sdk_hle.c
?? runtime64/hle/sdk_hle.h
?? runtime64/hle/sdk_libc.c
?? runtime64/hle/setjmp64.c
?? runtime64/hle/swkbd64.c
?? runtime64/hle/unwind64.c
?? runtime64/nro_dll.h
?? runtime64/prof64.c
?? runtime64/services/capsrv64.c
?? runtime64/services/friends64.c
?? runtime64/services/hwopus64.c
?? runtime64/services/mii64.c
?? runtime64/services/ro64.c
?? tools/arc_nro_scan.py
?? tools/cpu_bench.ps1
?? tools/hle/
?? tools/make_ext_font.py
?? tools/nrr_filter.py
?? tools/nso2elf.py
?? tools/texpipe/
?? tools/xci_extract.py
```

## Changes since the snapshot

Upstream snapshot: UPSTREAM.txt (commit plus the uncommitted files it had at copy time). Changes made here:

1. **Window title** — the SDL3 window is titled by the game's generated `modules.c` (`g_game_title`, "nxnative — <game name>") instead of "LAS Recomp".
   - `runtime64/rt64.h`: declares `g_game_title`.
   - `runtime64/nvn/vulkan/device.c`: declares it and passes it to `SDL_CreateWindow`.

## Ported from d2r-mobile (MIT)

d2r-mobile (`~/Code/d2r-mobile`, MIT, (c) 2026 jhaizhou) runs D2R's Switch modules natively on iOS. Its generic NCE parts were ported (2026-10-17, d2r-mobile commit `cfeeba0`); its game-specific tables (cuts, observation gates, parameter slots) were not.

| nxnative | from | changed |
|---|---|---|
| `tools/nce/patch_nso.py` | `dm/tools/patch_nso.py` | wrapped in a class; key page holds 4 keys (K18, KTLS, KTLR, KGATE); HLE entry gates (`--hle`); `cntfrq` / `ctr_el0` / `dczid_el0` as inline constants; outputs `layout.json` |
| `tools/nce/equiv.py` | `dm/verify/equiv.py` | reads `layout.json`; constant sites count as host sites |
| `runtime64/cpu_nce/nce.S` | ideas of `dm/host/entry.S` (`_dm_gate`, `unimpl_stubs`) | rewritten for runtime64's `Cpu`: state crosses in the thread's Cpu, host code runs on the host stack |
| `pipeline/nce.py` `write_embed_s` | `dm/ios/tools/gen_embed.py` | same three-section layout, generated with the rest of the build |

## Ported from seedds/nxnative (MIT)

`tools/a32/a32.c` comes from its `dm/tools/arm32_xlate.c`. Changed: it writes an uncompressed ARM64 NSO that the usual tools read, instead of the image its own loader expects.
