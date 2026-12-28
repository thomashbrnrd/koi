# sirit (vendored)

eden-emulator/sirit `v1.0.5` (commit `b870b062998244231a4f08004d3b25151732c5c5`), <https://github.com/eden-emulator/sirit>:
`include/` and `src/` (the SPIR-V emitter eden's shader recompiler writes with, `third_party/eden`). SPIR-V headers
come from the system (vcpkg / Homebrew `spirv-headers`). The upstream README is `README.md`.

License: BSD-3-Clause, see `LICENSE.txt`.

nxnative change (marked `nxnative:`): specialization constants (`SpecConstant`, `SpecConstantTrue`,
`SpecConstantFalse` in `include/sirit/sirit.h`, `src/instructions/constant.cpp`), written with the global variables
and not deduplicated - each gets a SpecId of its own.
