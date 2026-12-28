// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <optional>

#include "common/common_types.h"
#include "shader_recompiler/exception.h"
#include "shader_recompiler/frontend/maxwell/decode.h"
#include "shader_recompiler/frontend/maxwell/indirect_branch_table_track.h"
#include "shader_recompiler/frontend/maxwell/opcodes.h"
#include "shader_recompiler/frontend/maxwell/translate/impl/load_constant.h"

namespace Shader::Maxwell {
namespace {
union Encoding {
    u64 raw;
    BitField<0, 8, IR::Reg> dest_reg;
    BitField<8, 8, IR::Reg> src_reg;
    BitField<20, 19, u64> immediate;
    BitField<56, 1, u64> is_negative;
    BitField<20, 24, s64> brx_offset;
};

template <typename Callable>
std::optional<u64> Track(Environment& env, Location block_begin, Location& pos, Callable&& func) {
    while (pos >= block_begin) {
        const u64 insn{env.ReadInstruction(pos.Offset())};
        --pos;
        if (func(insn, Decode(insn))) {
            return insn;
        }
    }
    return std::nullopt;
}

std::optional<u64> TrackLDC(Environment& env, Location block_begin, Location& pos,
                            IR::Reg brx_reg) {
    return Track(env, block_begin, pos, [brx_reg](u64 insn, Opcode opcode) {
        const LDC::Encoding ldc{insn};
        return opcode == Opcode::LDC && ldc.dest_reg == brx_reg && ldc.size == LDC::Size::B32 &&
               ldc.mode == LDC::Mode::Default;
    });
}

std::optional<u64> TrackSHL(Environment& env, Location block_begin, Location& pos,
                            IR::Reg ldc_reg) {
    return Track(env, block_begin, pos, [ldc_reg](u64 insn, Opcode opcode) {
        const Encoding shl{insn};
        return opcode == Opcode::SHL_imm && shl.dest_reg == ldc_reg;
    });
}

std::optional<u64> TrackIMNMX(Environment& env, Location block_begin, Location& pos,
                              IR::Reg shl_reg) {
    return Track(env, block_begin, pos, [shl_reg](u64 insn, Opcode opcode) {
        const Encoding imnmx{insn};
        // nxnative: also a clamp against a constant buffer value or a register (the bound is data: the table is
        // then sized from c1, control_flow.cpp AnalyzeBRX)
        return (opcode == Opcode::IMNMX_imm || opcode == Opcode::IMNMX_cbuf || opcode == Opcode::IMNMX_reg) &&
               imnmx.dest_reg == shl_reg;
    });
}
// nxnative: the entries of a c1 jump table whose index is clamped by data (a constant buffer value, a register):
// up to the next jump table - the lowest c1 offset above it that another LDC feeding a BRX / JMX reads - and only
// while an entry is a branch target inside the code (8-aligned; a scheduling word's address is its group's first
// instruction, as Location takes it). Link's Awakening's
// lighting shaders switch on a count from a constant buffer that way (4955ce976b3d767f and four more). 0: not
// known (the environment doesn't say where the code ends or how big c1 is).
u32 NxTableEntries(Environment& env, u32 cbuf_offset, Location brx_pos, bool is_absolute, s32 branch_offset,
                   Location block_begin) {
    const u32 code_end{env.NxCodeEnd()};
    const u32 c1_size{env.NxCbuf1Size()};
    if (code_end == 0 || c1_size == 0) {
        return 0;
    }
    const u32 start{block_begin.Offset() & ~31u};
    u32 limit{c1_size};
    for (u32 a = start; a + 8 <= code_end; a += 8) {
        if (a % 32 == 0) {
            continue;  // (a scheduling word)
        }
        const u64 insn{env.ReadInstruction(a)};
        if (insn == 0) {
            continue;  // (padding: not an instruction)
        }
        Opcode op;
        try {
            op = Decode(insn);
        } catch (...) {
            continue;
        }
        if (op != Opcode::LDC) {
            continue;
        }
        const LDC::Encoding ldc{insn};
        const u32 off{static_cast<u32>(static_cast<s32>(ldc.offset.Value()))};
        if (ldc.index != 1 || off <= cbuf_offset || off >= limit) {
            continue;
        }
        for (u32 b = a + 8, n = 0; n < 16 && b + 8 <= code_end; b += 8) {  // (a BRX / JMX of its result, close by)
            if (b % 32 == 0) {
                continue;
            }
            ++n;
            const u64 next{env.ReadInstruction(b)};
            if (next == 0) {
                continue;
            }
            Opcode next_op;
            try {
                next_op = Decode(next);
            } catch (...) {
                continue;
            }
            if ((next_op == Opcode::BRX || next_op == Opcode::JMX) && Encoding{next}.src_reg == ldc.dest_reg) {
                limit = off;
                break;
            }
        }
    }
    u32 count{0};
    for (u32 o = cbuf_offset; o + 4 <= limit && count < 256; o += 4, ++count) {
        u32 target{env.ReadCbufValue(1, o)};
        if (!is_absolute) {
            target += brx_pos.Offset();
        }
        target += static_cast<u32>(branch_offset) + 8;
        if (target % 8 != 0 || target < start || target >= code_end) {
            break;
        }
    }
    return count;
}
} // Anonymous namespace

std::optional<IndirectBranchTableInfo> TrackIndirectBranchTable(Environment& env, Location brx_pos,
                                                                Location block_begin) {
    const u64 brx_insn{env.ReadInstruction(brx_pos.Offset())};
    const Opcode brx_opcode{Decode(brx_insn)};
    if (brx_opcode != Opcode::BRX && brx_opcode != Opcode::JMX) {
        throw LogicError("Tracked instruction is not BRX or JMX");
    }
    const IR::Reg brx_reg{Encoding{brx_insn}.src_reg};
    const s32 brx_offset{static_cast<s32>(Encoding{brx_insn}.brx_offset)};

    Location pos{brx_pos};
    const std::optional<u64> ldc_insn{TrackLDC(env, block_begin, pos, brx_reg)};
    if (!ldc_insn) {
        return std::nullopt;
    }
    const LDC::Encoding ldc{*ldc_insn};
    const u32 cbuf_index{static_cast<u32>(ldc.index)};
    const u32 cbuf_offset{static_cast<u32>(static_cast<s32>(ldc.offset.Value()))};
    const IR::Reg ldc_reg{ldc.src_reg};

    const std::optional<u64> shl_insn{TrackSHL(env, block_begin, pos, ldc_reg)};
    if (!shl_insn) {
        return std::nullopt;
    }
    const Encoding shl{*shl_insn};
    const IR::Reg shl_reg{shl.src_reg};

    const std::optional<u64> imnmx_insn{TrackIMNMX(env, block_begin, pos, shl_reg)};
    if (!imnmx_insn) {
        return std::nullopt;
    }
    const Encoding imnmx{*imnmx_insn};
    u32 num_entries{0};  // nxnative: 0 - the bound isn't an immediate: AnalyzeBRX sizes the table from c1
    if (Decode(*imnmx_insn) == Opcode::IMNMX_imm) {
        if (imnmx.is_negative != 0) {
            return std::nullopt;
        }
        num_entries = static_cast<u32>(imnmx.immediate.Value()) + 1;
    } else {
        if (cbuf_index != 1) {
            return std::nullopt;  // (only the compiler's constants are known ahead of time)
        }
        num_entries = NxTableEntries(env, cbuf_offset, brx_pos, brx_opcode == Opcode::JMX, brx_offset, block_begin);
        if (num_entries == 0) {
            return std::nullopt;
        }
    }
    return IndirectBranchTableInfo{
        .cbuf_index = cbuf_index,
        .cbuf_offset = cbuf_offset,
        .num_entries = num_entries,
        .branch_offset = brx_offset,
        .branch_reg = brx_reg,
    };
}

} // namespace Shader::Maxwell
