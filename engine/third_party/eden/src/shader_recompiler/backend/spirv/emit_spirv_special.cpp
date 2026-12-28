// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/backend/spirv/emit_spirv_instructions.h"
#include "shader_recompiler/backend/spirv/spirv_emit_context.h"

namespace Shader::Backend::SPIRV {
namespace {
void ConvertDepthMode(EmitContext& ctx) {
    const Id type{ctx.F32[1]};
    const Id position{ctx.OpLoad(ctx.F32[4], ctx.output_position)};
    const Id z{ctx.OpCompositeExtract(type, position, 2u)};
    const Id w{ctx.OpCompositeExtract(type, position, 3u)};
    const Id screen_depth{ctx.OpFMul(type, ctx.OpFAdd(type, z, w), ctx.Constant(type, 0.5f))};
    const Id vector{ctx.OpCompositeInsert(ctx.F32[4], screen_depth, position, 2u)};
    ctx.OpStore(ctx.output_position, vector);
}

void SetFixedPipelinePointSize(EmitContext& ctx) {
    if (ctx.runtime_info.fixed_state_point_size) {
        // nxnative: the point size is a specialization constant (EmitContext::NxPointSize)
        ctx.OpStore(ctx.output_point_size, ctx.NxPointSize());
    }
}

Id DefaultVarying(EmitContext& ctx, u32 num_components, u32 element, Id zero, Id one,
                  Id default_vector) {
    switch (num_components) {
    case 1:
        return element == 3 ? one : zero;
    case 2:
        return ctx.ConstantComposite(ctx.F32[2], zero, element + 1 == 3 ? one : zero);
    case 3:
        return ctx.ConstantComposite(ctx.F32[3], zero, zero, element + 2 == 3 ? one : zero);
    case 4:
        return default_vector;
    }
    throw InvalidArgument("Bad element");
}

Id ComparisonFunction(EmitContext& ctx, CompareFunction comparison, Id operand_1, Id operand_2) {
    switch (comparison) {
    case CompareFunction::Never:
        return ctx.false_value;
    case CompareFunction::Less:
        return ctx.OpFOrdLessThan(ctx.U1, operand_1, operand_2);
    case CompareFunction::Equal:
        return ctx.OpFOrdEqual(ctx.U1, operand_1, operand_2);
    case CompareFunction::LessThanEqual:
        return ctx.OpFOrdLessThanEqual(ctx.U1, operand_1, operand_2);
    case CompareFunction::Greater:
        return ctx.OpFOrdGreaterThan(ctx.U1, operand_1, operand_2);
    case CompareFunction::NotEqual:
        return ctx.OpFOrdNotEqual(ctx.U1, operand_1, operand_2);
    case CompareFunction::GreaterThanEqual:
        return ctx.OpFOrdGreaterThanEqual(ctx.U1, operand_1, operand_2);
    case CompareFunction::Always:
        return ctx.true_value;
    }
    throw InvalidArgument("Comparison function {}", comparison);
}

// nxnative: the alpha test at run time, as Ryujinx's (EmitterContext.PrepareForReturn): colour target 0's alpha
// against the reference, ordered compares, discarded on failure. The comparison is the specialization constant
// NX_SPEC_ALPHA_OP (Maxwell AlphaTestOp: 1 never .. 8 always, the default): a pipeline with the test off folds it
// away. The reference is the fragment push constant at offset 0, set per draw (it changes every frame). Without a
// written target 0 alpha only "never" discards.
void NxAlphaTest(EmitContext& ctx) {
    if (!Sirit::ValidId(ctx.nx_alpha_op)) {
        ctx.nx_alpha_op = ctx.SpecConstant(ctx.U32[1], 8U);
        ctx.Decorate(ctx.nx_alpha_op, spv::Decoration::SpecId, EmitContext::NX_SPEC_ALPHA_OP);
        ctx.Name(ctx.nx_alpha_op, "nx_alpha_op");
    }
    const Id op{ctx.nx_alpha_op};
    const auto is_op{[&](u32 n) { return ctx.OpIEqual(ctx.U1, op, ctx.Const(n)); }};
    Id ok{};
    if (ctx.runtime_info.nx.alpha0 && Sirit::ValidId(ctx.frag_color[0])) {
        if (!Sirit::ValidId(ctx.nx_alpha_pc)) {
            const Id block{ctx.TypeStruct(ctx.F32[1])};
            ctx.Decorate(block, spv::Decoration::Block);
            ctx.MemberDecorate(block, 0, spv::Decoration::Offset, 0U);
            ctx.Name(block, "nx_alpha_block");
            ctx.nx_alpha_pc = ctx.AddGlobalVariable(ctx.TypePointer(spv::StorageClass::PushConstant, block),
                                                    spv::StorageClass::PushConstant);
            ctx.Name(ctx.nx_alpha_pc, "nx_alpha");
            if (ctx.profile.supported_spirv >= 0x00010400) {
                ctx.interfaces.push_back(ctx.nx_alpha_pc);
            }
        }
        const Id pc{ctx.nx_alpha_pc};
        const Id ref_pointer{ctx.OpAccessChain(ctx.TypePointer(spv::StorageClass::PushConstant, ctx.F32[1]), pc,
                                               ctx.u32_zero_value)};
        const Id ref{ctx.OpLoad(ctx.F32[1], ref_pointer)};
        const AttributeType kind{ctx.runtime_info.color_output_types[0]};
        const Id component_type{kind == AttributeType::Float       ? ctx.F32[1]
                                : kind == AttributeType::SignedInt ? ctx.TypeInt(32, true)
                                                                   : ctx.U32[1]};
        const Id color{ctx.OpLoad(ctx.TypeVector(component_type, 4), ctx.frag_color[0])};
        Id alpha{ctx.OpCompositeExtract(component_type, color, 3u)};
        if (kind != AttributeType::Float) {
            alpha = ctx.OpBitcast(ctx.F32[1], alpha);
        }
        ok = ctx.true_value;
        ok = ctx.OpSelect(ctx.U1, is_op(7), ctx.OpFOrdGreaterThanEqual(ctx.U1, alpha, ref), ok);
        ok = ctx.OpSelect(ctx.U1, is_op(6), ctx.OpFOrdNotEqual(ctx.U1, alpha, ref), ok);
        ok = ctx.OpSelect(ctx.U1, is_op(5), ctx.OpFOrdGreaterThan(ctx.U1, alpha, ref), ok);
        ok = ctx.OpSelect(ctx.U1, is_op(4), ctx.OpFOrdLessThanEqual(ctx.U1, alpha, ref), ok);
        ok = ctx.OpSelect(ctx.U1, is_op(3), ctx.OpFOrdEqual(ctx.U1, alpha, ref), ok);
        ok = ctx.OpSelect(ctx.U1, is_op(2), ctx.OpFOrdLessThan(ctx.U1, alpha, ref), ok);
        ok = ctx.OpSelect(ctx.U1, is_op(1), ctx.false_value, ok);
    } else {
        ok = ctx.OpLogicalNot(ctx.U1, is_op(1));
    }
    const Id true_label{ctx.OpLabel()};
    const Id discard_label{ctx.OpLabel()};
    ctx.OpSelectionMerge(true_label, spv::SelectionControlMask::MaskNone);
    ctx.OpBranchConditional(ok, true_label, discard_label);
    ctx.AddLabel(discard_label);
    ctx.OpKill();
    ctx.AddLabel(true_label);
}

// nxnative: the per-draw tint of colour target 0 (float, rgb written), when nx_tint0.w > 0: rgb = mix(c,
// tint0.rgb * pow(l, tint1.w) + tint1.rgb * l, tint0.w) with l the luma of c (runtime64/nvn/vulkan/exec.c; the same
// operations as the Ryujinx epilogue it replaces)
void NxTint(EmitContext& ctx) {
    if (!ctx.runtime_info.nx.tint || !Sirit::ValidId(ctx.frag_color[0]) ||
        ctx.runtime_info.color_output_types[0] != AttributeType::Float) {
        return;
    }
    const Id f32{ctx.F32[1]};
    const Id amount{ctx.NxSupport(EmitContext::NX_SUPPORT_TINT0, 3)};
    const Id tinted{ctx.OpFOrdLessThan(ctx.U1, ctx.f32_zero_value, amount)};
    const Id tint_label{ctx.OpLabel()};
    const Id end_label{ctx.OpLabel()};
    ctx.OpSelectionMerge(end_label, spv::SelectionControlMask::MaskNone);
    ctx.OpBranchConditional(tinted, tint_label, end_label);
    ctx.AddLabel(tint_label);
    const Id color{ctx.OpLoad(ctx.F32[4], ctx.frag_color[0])};
    std::array<Id, 3> c;
    for (u32 i = 0; i < 3; ++i) {
        c[i] = ctx.OpCompositeExtract(f32, color, i);
    }
    const Id luma{ctx.OpFma(f32, c[2], ctx.Const(0.114f),
                            ctx.OpFma(f32, c[1], ctx.Const(0.587f), ctx.OpFMul(f32, c[0], ctx.Const(0.299f))))};
    const Id expo{ctx.NxSupport(EmitContext::NX_SUPPORT_TINT1, 3)};
    const Id pw{ctx.OpExp2(f32, ctx.OpFMul(f32, expo, ctx.OpLog2(f32, luma)))};
    Id result{color};
    for (u32 i = 0; i < 3; ++i) {
        const Id t0{ctx.NxSupport(EmitContext::NX_SUPPORT_TINT0, i)};
        const Id t1{ctx.NxSupport(EmitContext::NX_SUPPORT_TINT1, i)};
        const Id target{ctx.OpFma(f32, t1, luma, ctx.OpFMul(f32, t0, pw))};
        const Id mixed{ctx.OpFma(f32, ctx.OpFSub(f32, target, c[i]), amount, c[i])};
        result = ctx.OpCompositeInsert(ctx.F32[4], mixed, result, i);
    }
    ctx.OpStore(ctx.frag_color[0], result);
    ctx.OpBranch(end_label);
    ctx.AddLabel(end_label);
}

// nxnative: mirror mode's composite - clip x times nx_mirror.y (1, or -1 mirrored) - and the zeroed varyings the
// runtime turned on (EmitContext::DefineOutputs)
void NxPads(EmitContext& ctx);

void NxVertexEpilogue(EmitContext& ctx) {
    const Id f32{ctx.F32[1]};
    const Id x_pointer{ctx.OpAccessChain(ctx.output_f32, ctx.output_position, ctx.u32_zero_value)};
    const Id sign{ctx.NxSupport(EmitContext::NX_SUPPORT_MIRROR, 1)};
    ctx.OpStore(x_pointer, ctx.OpFMul(f32, ctx.OpLoad(f32, x_pointer), sign));
    NxPads(ctx);
}

// (the zeroed varyings: the vertex stage's at its end, a geometry stage's before each vertex it emits)
void NxPads(EmitContext& ctx) {
    const Id zero{ctx.ConstantNull(ctx.F32[4])};
    for (u32 index = 0; index < 32; ++index) {
        if (!Sirit::ValidId(ctx.nx_pad_var[index])) {
            continue;
        }
        const Id store_label{ctx.OpLabel()};
        const Id end_label{ctx.OpLabel()};
        ctx.OpSelectionMerge(end_label, spv::SelectionControlMask::MaskNone);
        ctx.OpBranchConditional(ctx.nx_pad_on[index], store_label, end_label);
        ctx.AddLabel(store_label);
        ctx.OpStore(ctx.nx_pad_var[index], zero);
        ctx.OpBranch(end_label);
        ctx.AddLabel(end_label);
    }
}

[[maybe_unused]] void AlphaTest(EmitContext& ctx) {
    if (!ctx.runtime_info.alpha_test_func) {
        return;
    }
    const auto comparison{*ctx.runtime_info.alpha_test_func};
    if (comparison == CompareFunction::Always) {
        return;
    }
    if (!Sirit::ValidId(ctx.frag_color[0])) {
        return;
    }

    const Id type{ctx.F32[1]};
    const Id rt0_color{ctx.OpLoad(ctx.F32[4], ctx.frag_color[0])};
    const Id alpha{ctx.OpCompositeExtract(type, rt0_color, 3u)};

    const Id true_label{ctx.OpLabel()};
    const Id discard_label{ctx.OpLabel()};
    const Id alpha_reference{ctx.Const(ctx.runtime_info.alpha_test_reference)};
    const Id condition{ComparisonFunction(ctx, comparison, alpha, alpha_reference)};

    ctx.OpSelectionMerge(true_label, spv::SelectionControlMask::MaskNone);
    ctx.OpBranchConditional(condition, true_label, discard_label);
    ctx.AddLabel(discard_label);
    ctx.OpKill();
    ctx.AddLabel(true_label);
}
} // Anonymous namespace

void EmitPrologue(EmitContext& ctx) {
    if (ctx.stage == Stage::Fragment && ctx.runtime_info.dual_source_blend) {
        // Initialize dual-source blending outputs - prevents MoltenVK crash.
        const Id zero{ctx.Const(0.0f)};
        const Id one{ctx.Const(1.0f)};
        const Id default_color{ctx.ConstantComposite(ctx.F32[4], zero, zero, zero, one)};
        for (u32 i = 0; i < 2; ++i) {
            if (Sirit::ValidId(ctx.frag_color[i])) {
                ctx.OpStore(ctx.frag_color[i], default_color);
            }
        }
    }
    if (ctx.stage == Stage::VertexB) {
        const Id zero{ctx.Const(0.0f)};
        const Id one{ctx.Const(1.0f)};
        const Id default_vector{ctx.ConstantComposite(ctx.F32[4], zero, zero, zero, one)};
        ctx.OpStore(ctx.output_position, default_vector);
        for (const auto& info : ctx.output_generics) {
            if (info[0].num_components == 0) {
                continue;
            }
            u32 element{0};
            while (element < 4) {
                const auto& element_info{info[element]};
                const u32 num{element_info.num_components};
                const Id value{DefaultVarying(ctx, num, element, zero, one, default_vector)};
                ctx.OpStore(element_info.id, value);
                element += num;
            }
        }

        if (Sirit::ValidId(ctx.clip_distances)) {
            for (u32 i = 0; i < ctx.profile.max_user_clip_distances; ++i) {
                if (!clip_distance_written.test(i)) {
                    const Id idx = ctx.Const(i);
                    const Id element = ctx.OpAccessChain(ctx.output_f32, ctx.clip_distances, idx);
                    ctx.OpStore(element, ctx.Const(0.0f));
                }
            }
        }
    }
    if (ctx.stage == Stage::VertexB || ctx.stage == Stage::Geometry) {
        SetFixedPipelinePointSize(ctx);
    }
}

void EmitEpilogue(EmitContext& ctx) {
    if (ctx.stage == Stage::VertexB && ctx.runtime_info.convert_depth_mode &&
        !ctx.profile.support_native_ndc) {
        ConvertDepthMode(ctx);
    }
    if (ctx.stage == Stage::Fragment) {
        // nxnative: the alpha test and the tint at run time (eden's AlphaTest bakes the state in)
        NxAlphaTest(ctx);
        NxTint(ctx);
    }
    if (ctx.stage == Stage::VertexB) {
        NxVertexEpilogue(ctx);  // nxnative
    }
}

void EmitEmitVertex(EmitContext& ctx, const IR::Value& stream) {
    if (ctx.runtime_info.convert_depth_mode && !ctx.profile.support_native_ndc) {
        ConvertDepthMode(ctx);
    }
    NxPads(ctx);  // nxnative
    if (!ctx.profile.support_geometry_streams) {
        // nxnative: stream 0 without GeometryStreams (the host has no transform feedback streams; NVN's geometry
        // shaders emit to stream 0 unless they feed transform feedback)
        if (!stream.IsImmediate() || stream.U32() != 0) {
            throw NotImplementedException("Geometry streams");
        }
        ctx.OpEmitVertex();
    } else if (stream.IsImmediate()) {
        ctx.OpEmitStreamVertex(ctx.Def(stream));
    } else {
        LOG_WARNING(Shader_SPIRV, "Stream is not immediate");
        ctx.OpEmitStreamVertex(ctx.u32_zero_value);
    }
    // Restore fixed pipeline point size after emitting the vertex
    SetFixedPipelinePointSize(ctx);
}

void EmitEndPrimitive(EmitContext& ctx, const IR::Value& stream) {
    if (!ctx.profile.support_geometry_streams) {
        if (!stream.IsImmediate() || stream.U32() != 0) {  // nxnative: stream 0, as EmitEmitVertex
            throw NotImplementedException("Geometry streams");
        }
        ctx.OpEndPrimitive();
    } else if (stream.IsImmediate()) {
        ctx.OpEndStreamPrimitive(ctx.Def(stream));
    } else {
        LOG_WARNING(Shader_SPIRV, "Stream is not immediate");
        ctx.OpEndStreamPrimitive(ctx.u32_zero_value);
    }
}

} // namespace Shader::Backend::SPIRV
