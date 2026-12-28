// Task and mesh programs are SM86 code that reads and writes the ISBE, the hardware's memory between the stages. The lowering puts all
// of that in shared memory, so eden translates either stage as a compute stage. This file turns such a module into a TaskEXT or MeshEXT
// entry, word by word: the translated main stays as a function that may return per thread (EXIT), and a new entry around it fills
// shared memory before it (the group; the payload) and turns shared memory into the stage's real outputs after it.
//
// What the code writes, as read from Mario Kart World's programs:
//   task  [0x4] the number of mesh groups, from 0x10 the payload
//   mesh  word at 3: primitives; bytes from 4: three indices each;
//         attribute a of vertex v at (v / 32) * n * 0x80 + a * 0x80 + (v % 32) * 4, n attributes (position first, the rest in order of
//         the program header), then the primitives' the same way after all the vertices
#include <algorithm>
#include <cstring>
#include <map>
#include <stdexcept>
#include <string>

#include "meshpatch.h"

namespace {

using u32 = uint32_t;
using Words = std::vector<u32>;

enum : u32 {
    OpExtension = 10, OpEntryPoint = 15, OpExecutionMode = 16, OpCapability = 17,
    OpTypeVoid = 19, OpTypeBool = 20, OpTypeInt = 21, OpTypeFloat = 22, OpTypeVector = 23, OpTypeArray = 28, OpTypePointer = 32,
    OpTypeFunction = 33, OpConstant = 43, OpFunction = 54, OpFunctionEnd = 56, OpFunctionCall = 57, OpVariable = 59, OpLoad = 61,
    OpStore = 62, OpAccessChain = 65, OpDecorate = 71, OpCompositeConstruct = 80, OpCompositeExtract = 81, OpBitcast = 124,
    OpIAdd = 128, OpIMul = 132, OpSelect = 169, OpIEqual = 170, OpULessThan = 176, OpShiftRightLogical = 194, OpShiftLeftLogical = 196,
    OpBitwiseAnd = 199, OpControlBarrier = 224, OpLoopMerge = 246, OpSelectionMerge = 247, OpLabel = 248, OpBranch = 249,
    OpBranchConditional = 250, OpReturn = 253, OpEmitMeshTasksEXT = 5294, OpSetMeshOutputsEXT = 5295,
};
enum : u32 { SC_Input = 1, SC_Output = 3, SC_Workgroup = 4, SC_Function = 7, SC_TaskPayload = 5402 };
enum : u32 { Dec_BuiltIn = 11, Dec_Flat = 14, Dec_Location = 30, Dec_PerPrimitive = 5271 };
enum : u32 { BI_Position = 0, BI_WorkgroupId = 26, BI_LocalInvocationIndex = 29, BI_PrimitiveTriangleIndices = 5296 };
enum : u32 { EM_LocalSize = 17, EM_OutputVertices = 26, EM_OutputPrimitives = 5270, EM_OutputTriangles = 5298 };
enum : u32 { Cap_MeshShading = 5283, Model_Task = 5364, Model_Mesh = 5365 };

struct Insn {
    u32 op;
    Words w;  // (the operands, after the first word)
};

struct Module {
    Words head;
    std::vector<Insn> in;
    u32 bound;
    explicit Module(const Words& spv) {
        head.assign(spv.begin(), spv.begin() + 5);
        bound = spv[3];
        for (size_t i = 5; i < spv.size();) {
            const u32 n{spv[i] >> 16};
            if (!n || i + n > spv.size()) {
                throw std::runtime_error("malformed SPIR-V");
            }
            in.push_back({spv[i] & 0xffff, Words(spv.begin() + i + 1, spv.begin() + i + n)});
            i += n;
        }
    }
    Words Out() {
        Words o{head};
        o[3] = bound;
        for (const Insn& x : in) {
            o.push_back(static_cast<u32>(x.w.size() + 1) << 16 | x.op);
            o.insert(o.end(), x.w.begin(), x.w.end());
        }
        return o;
    }
    void AddCapability() {
        for (const Insn& x : in) {
            if (x.op == OpCapability && x.w[0] == Cap_MeshShading) {
                return;
            }
        }
        size_t at{0};
        while (at < in.size() && in[at].op == OpCapability) {
            ++at;
        }
        in.insert(in.begin() + at, Insn{OpCapability, {Cap_MeshShading}});
        ++at;
        const char* const ext{"SPV_EXT_mesh_shader"};
        Words name((std::strlen(ext) + 4) / 4, 0);
        std::memcpy(name.data(), ext, std::strlen(ext));
        in.insert(in.begin() + at, Insn{OpExtension, name});
    }
};

// Words for the module's annotations, its type and global section and the new function
struct Builder {
    Module& m;
    std::vector<Insn> deco, globals, fn;
    std::map<u32, u32> consts;
    size_t type_end{};  // (the module's own types and globals end here)
    explicit Builder(Module& m_) : m{m_} {
        for (size_t i = 0; i < m.in.size(); ++i) {
            if (m.in[i].op == OpFunction) {
                type_end = i;
                break;
            }
        }
    }
    u32 New() {
        return m.bound++;
    }
    static bool Same(const Insn& x, u32 op, const Words& operands) {
        return x.op == op && x.w.size() == operands.size() + 1 && std::equal(operands.begin(), operands.end(), x.w.begin() + 1);
    }
    // A type the module has, or a new one
    u32 Type(u32 op, const Words& operands) {
        for (size_t i = 0; i < type_end; ++i) {
            if (Same(m.in[i], op, operands)) {
                return m.in[i].w[0];
            }
        }
        for (const Insn& x : globals) {
            if (Same(x, op, operands)) {
                return x.w[0];
            }
        }
        const u32 id{New()};
        Words w{id};
        w.insert(w.end(), operands.begin(), operands.end());
        globals.push_back({op, w});
        return id;
    }
    u32 U32() {
        return Type(OpTypeInt, {32, 0});
    }
    u32 F32() {
        return Type(OpTypeFloat, {32});
    }
    u32 Bool() {
        return Type(OpTypeBool, {});
    }
    u32 Void() {
        return Type(OpTypeVoid, {});
    }
    u32 Vec(u32 t, u32 n) {
        return Type(OpTypeVector, {t, n});
    }
    u32 Ptr(u32 sc, u32 t) {
        return Type(OpTypePointer, {sc, t});
    }
    u32 Const(u32 v) {
        const auto it{consts.find(v)};
        if (it != consts.end()) {
            return it->second;
        }
        const u32 t{U32()}, id{New()};
        globals.push_back({OpConstant, {t, id, v}});
        consts[v] = id;
        return id;
    }
    u32 Array(u32 t, u32 n) {
        const u32 c{Const(n)};
        return Type(OpTypeArray, {t, c});
    }
    u32 Var(u32 sc, u32 t) {
        const u32 ptr{Ptr(sc, t)}, id{New()};
        globals.push_back({OpVariable, {ptr, id, sc}});
        return id;
    }
    void Decorate(u32 id, u32 dec, u32 v) {
        deco.push_back({OpDecorate, {id, dec, v}});
    }
    void Decorate(u32 id, u32 dec) {
        deco.push_back({OpDecorate, {id, dec}});
    }
    // ---- the function
    u32 Op(u32 op, u32 type, const Words& args) {
        const u32 id{New()};
        Words w{type, id};
        w.insert(w.end(), args.begin(), args.end());
        fn.push_back({op, w});
        return id;
    }
    void Do(u32 op, Words args) {
        fn.push_back({op, std::move(args)});
    }
    u32 Load(u32 t, u32 p) {
        return Op(OpLoad, t, {p});
    }
    u32 Chain(u32 ptr_t, u32 base, u32 index) {
        return Op(OpAccessChain, ptr_t, {base, index});
    }
    u32 Add(u32 a, u32 b) {
        return Op(OpIAdd, U32(), {a, b});
    }
    u32 Mul(u32 a, u32 b) {
        return Op(OpIMul, U32(), {a, b});
    }
    void Label(u32 id) {
        Do(OpLabel, {id});
    }
    void Barrier() {
        const u32 scope{Const(2)}, semantics{Const(0x108)};
        Do(OpControlBarrier, {scope, scope, semantics});
    }
    template <typename F>
    void If(u32 cond, F body) {
        const u32 then{New()}, end{New()};
        Do(OpSelectionMerge, {end, 0});
        Do(OpBranchConditional, {cond, then, end});
        Label(then);
        body();
        Do(OpBranch, {end});
        Label(end);
    }
    // for (i = start; i < limit; i += step) body(i), i kept in `var` (a Function variable)
    template <typename F>
    void For(u32 var, u32 start, u32 limit, u32 step, F body) {
        const u32 head{New()}, cond{New()}, loop{New()}, cont{New()}, merge{New()};
        Do(OpStore, {var, start});
        Do(OpBranch, {head});
        Label(head);
        Do(OpLoopMerge, {merge, cont, 0});
        Do(OpBranch, {cond});
        Label(cond);
        const u32 i{Load(U32(), var)};
        const u32 less{Op(OpULessThan, Bool(), {i, limit})};
        Do(OpBranchConditional, {less, loop, merge});
        Label(loop);
        body(i);
        Do(OpBranch, {cont});
        Label(cont);
        const u32 v{Load(U32(), var)};
        const u32 next{Add(v, step)};
        Do(OpStore, {var, next});
        Do(OpBranch, {head});
        Label(merge);
    }
};

// The module's shared memory: a variable of an array of 32-bit words, and the pointer type to one word if it has one
u32 SharedVar(const Module& m, u32& word_ptr_type) {
    std::map<u32, u32> ptr_to;
    for (const Insn& x : m.in) {
        if (x.op == OpTypePointer && x.w[1] == SC_Workgroup) {
            ptr_to[x.w[0]] = x.w[2];
        }
    }
    for (const Insn& x : m.in) {
        if (x.op != OpVariable || x.w[2] != SC_Workgroup) {
            continue;
        }
        const u32 pointee{ptr_to[x.w[0]]};
        for (const Insn& t : m.in) {
            if (t.op == OpTypeArray && t.w[0] == pointee) {
                for (const auto& [p, e] : ptr_to) {
                    if (e == t.w[1]) {
                        word_ptr_type = p;
                    }
                }
                return x.w[1];
            }
        }
    }
    throw std::runtime_error("no shared memory in the module");
}

} // Anonymous namespace

void MeshPatch(Words& spv, const MeshParams& p) {
    Module m{spv};
    m.AddCapability();
    size_t entry_at{m.in.size()};
    u32 main_id{};
    for (size_t i = 0; i < m.in.size(); ++i) {
        if (m.in[i].op == OpEntryPoint) {
            entry_at = i;
            main_id = m.in[i].w[1];
        }
    }
    if (entry_at == m.in.size()) {
        throw std::runtime_error("no entry point");
    }
    u32 word_ptr_found{};
    const u32 shared{SharedVar(m, word_ptr_found)};
    Builder b{m};
    const u32 u32t{b.U32()}, f32t{b.F32()};
    const u32 vec4{b.Vec(f32t, 4)}, uvec3{b.Vec(u32t, 3)}, voidt{b.Void()};
    const u32 word_ptr{word_ptr_found ? word_ptr_found : b.Ptr(SC_Workgroup, u32t)};
    const u32 fn_t{b.Type(OpTypeFunction, {voidt})};
    const u32 boolt{b.Bool()};
    const u32 u_ptr_f{b.Ptr(SC_Function, u32t)};
    Words iface;
    const auto input{[&](u32 builtin, u32 t) {
        const u32 v{b.Var(SC_Input, t)};
        b.Decorate(v, Dec_BuiltIn, builtin);
        iface.push_back(v);
        return v;
    }};
    const u32 v_index{input(BI_LocalInvocationIndex, u32t)};
    const u32 v_group{input(BI_WorkgroupId, uvec3)};
    constexpr u32 PW{ISBE_PAYLOAD / 4};
    const u32 v_payload{b.Var(SC_TaskPayload, b.Array(u32t, PW))};
    iface.push_back(v_payload);
    const u32 payload_ptr{b.Ptr(SC_TaskPayload, u32t)};
    const u32 out_vec4_ptr{b.Ptr(SC_Output, vec4)}, out_uvec3_ptr{b.Ptr(SC_Output, uvec3)};
    const auto C{[&](u32 v) { return b.Const(v); }};
    const u32 V{std::max(p.vertices, 1U)}, P{std::max(p.primitives, 1U)};
    u32 v_pos{}, v_idx{};
    std::map<int, u32> v_gen, p_gen;
    if (p.mesh) {
        const auto output{[&](u32 n) {
            const u32 v{b.Var(SC_Output, b.Array(vec4, n))};
            iface.push_back(v);
            return v;
        }};
        v_pos = output(V);
        b.Decorate(v_pos, Dec_BuiltIn, BI_Position);
        v_idx = b.Var(SC_Output, b.Array(uvec3, P));
        iface.push_back(v_idx);
        b.Decorate(v_idx, Dec_BuiltIn, BI_PrimitiveTriangleIndices);
        for (const auto& [loc, comp] : p.vertex) {
            if (loc >= 0 && !v_gen.count(loc)) {
                v_gen[loc] = output(V);
                b.Decorate(v_gen[loc], Dec_Location, static_cast<u32>(loc));
            }
        }
        for (const auto& [loc, comp] : p.primitive) {
            if (!p_gen.count(loc)) {
                p_gen[loc] = output(P);
                b.Decorate(p_gen[loc], Dec_Location, static_cast<u32>(loc));
                b.Decorate(p_gen[loc], Dec_PerPrimitive);
            }
        }
    }
    // (every constant and type the function needs is made as it goes: they land in the globals, which go before the functions)
    const u32 entry{b.New()}, fn_var{b.New()};
    const auto sh{[&](u32 word) { return b.Chain(word_ptr, shared, word); }};
    const auto sh_load{[&](u32 word) { return b.Load(u32t, sh(word)); }};

    b.Do(OpFunction, {voidt, entry, 0, fn_t});
    b.Label(b.New());
    b.Do(OpVariable, {u_ptr_f, fn_var, SC_Function});
    const u32 index{b.Load(u32t, v_index)};
    const u32 group_v{b.Load(uvec3, v_group)};
    const u32 group{b.Op(OpCompositeExtract, u32t, {group_v, 0})};
    const u32 step{C(p.threads)};
    // before: the group, and for a mesh group the payload
    const u32 first{b.Op(OpIEqual, boolt, {index, C(0)})};
    // (the counts start at zero: a group whose threads all EXIT before writing one - every candidate culled - outputs nothing, and
    // shared memory isn't the ISBE: left as it was, the task launched whatever it held and the GPU reset)
    b.If(first, [&] {
        const u32 at{sh(C(ISBE_IN / 4))};
        b.Do(OpStore, {at, group});
        const u32 count_at{sh(C(p.mesh ? ISBE_PRIM / 4 : ISBE_ATTR / 4 + 1))};
        b.Do(OpStore, {count_at, C(0)});
    });
    if (p.mesh) {
        const u32 from{b.Add(index, C(4))};
        b.For(fn_var, from, C(PW), step, [&](u32 i) {
            const u32 src{b.Chain(payload_ptr, v_payload, i)};
            const u32 v{b.Load(u32t, src)};
            const u32 at{b.Add(i, C(ISBE_IN / 4))};
            const u32 dst{sh(at)};
            b.Do(OpStore, {dst, v});
        });
    }
    b.Barrier();
    b.Op(OpFunctionCall, voidt, {main_id});
    b.Barrier();
    if (!p.mesh) {
        b.For(fn_var, index, C(PW), step, [&](u32 i) {
            const u32 at{b.Add(i, C(ISBE_ATTR / 4))};
            const u32 v{sh_load(at)};
            const u32 dst{b.Chain(payload_ptr, v_payload, i)};
            b.Do(OpStore, {dst, v});
        });
        b.Barrier();
        const u32 raw{sh_load(C(ISBE_ATTR / 4 + 1))};
        const u32 fits{b.Op(OpULessThan, boolt, {raw, C(p.threads + 1)})};
        const u32 count{b.Op(OpSelect, u32t, {fits, raw, C(p.threads)})};  // (one mesh group a task thread at most)
        b.Do(OpEmitMeshTasksEXT, {count, C(1), C(1), v_payload});
    } else {
        const u32 nv{static_cast<u32>(p.vertex.size())}, np{static_cast<u32>(p.primitive.size())};
        const u32 raw{sh_load(C(ISBE_PRIM / 4))};
        const u32 fits{b.Op(OpULessThan, boolt, {raw, C(P + 1)})};
        const u32 count{b.Op(OpSelect, u32t, {fits, raw, C(P)})};
        b.Do(OpSetMeshOutputsEXT, {C(V), count});
        const auto attr{[&](u32 base_word, u32 stride_words, u32 i, u32 a) {
            // (i / 32) * n * 32 + a * 32 + i % 32 words after base
            const u32 blk{b.Op(OpShiftRightLogical, u32t, {i, C(5)})};
            const u32 lane{b.Op(OpBitwiseAnd, u32t, {i, C(31)})};
            const u32 row{b.Mul(blk, C(stride_words))};
            const u32 sum{b.Add(row, lane)};
            const u32 w{b.Add(sum, C(base_word + a * 32))};
            const u32 raw{sh_load(w)};
            return b.Op(OpBitcast, f32t, {raw});
        }};
        const auto store_vec{[&](u32 var, u32 i, const std::vector<std::pair<int, int>>& list, int loc, u32 base, u32 stride) {
            u32 c[4];
            const u32 zero{b.Op(OpBitcast, f32t, {C(0)})};
            for (u32& x : c) {
                x = zero;
            }
            for (u32 a = 0; a < list.size(); ++a) {
                if (list[a].first == loc) {
                    c[list[a].second] = attr(base, stride, i, a);
                }
            }
            const u32 value{b.Op(OpCompositeConstruct, vec4, {c[0], c[1], c[2], c[3]})};
            const u32 dst{b.Chain(out_vec4_ptr, var, i)};
            b.Do(OpStore, {dst, value});
        }};
        const u32 vbase{ISBE_ATTR / 4}, vstride{nv * 32};
        const u32 pbase{vbase + (V + 31) / 32 * vstride}, pstride{np * 32};
        b.For(fn_var, index, C(V), step, [&](u32 i) {
            store_vec(v_pos, i, p.vertex, -1, vbase, vstride);
            for (const auto& [loc, var] : v_gen) {
                store_vec(var, i, p.vertex, loc, vbase, vstride);
            }
        });
        b.For(fn_var, index, count, step, [&](u32 i) {
            u32 v[3];  // (three bytes from 4 + i * 3)
            for (u32 k = 0; k < 3; ++k) {
                const u32 i3{b.Mul(i, C(3))};
                const u32 at{b.Add(i3, C(4 + k))};
                const u32 wi{b.Op(OpShiftRightLogical, u32t, {at, C(2)})};
                const u32 wa{b.Add(wi, C(ISBE_PRIM / 4))};
                const u32 word{sh_load(wa)};
                const u32 low{b.Op(OpBitwiseAnd, u32t, {at, C(3)})};
                const u32 shift{b.Op(OpShiftLeftLogical, u32t, {low, C(3)})};
                const u32 moved{b.Op(OpShiftRightLogical, u32t, {word, shift})};
                const u32 index{b.Op(OpBitwiseAnd, u32t, {moved, C(255)})};
                const u32 inside{b.Op(OpULessThan, boolt, {index, C(V)})};
                v[k] = b.Op(OpSelect, u32t, {inside, index, C(0)});
            }
            const u32 value{b.Op(OpCompositeConstruct, uvec3, {v[0], v[1], v[2]})};
            const u32 dst{b.Chain(out_uvec3_ptr, v_idx, i)};
            b.Do(OpStore, {dst, value});
            for (const auto& [loc, var] : p_gen) {
                store_vec(var, i, p.primitive, loc, pbase, pstride);
            }
        });
        b.Do(OpReturn, {});
    }
    b.Do(OpFunctionEnd, {});

    // ---- into the module
    Insn& ep{m.in[entry_at]};
    Words rest(ep.w.begin() + 2, ep.w.end());  // (the name, then the interface)
    Words w{p.mesh ? u32{Model_Mesh} : u32{Model_Task}, entry};
    w.insert(w.end(), rest.begin(), rest.end());
    w.insert(w.end(), iface.begin(), iface.end());
    ep.w = w;
    for (auto it = m.in.begin(); it != m.in.end();) {
        if (it->op != OpExecutionMode) {
            ++it;
        } else if (it->w[1] == EM_LocalSize) {
            it->w = {entry, EM_LocalSize, p.threads, 1, 1};
            ++it;
        } else {
            it = m.in.erase(it);
        }
    }
    if (p.mesh) {
        size_t at{0};
        for (size_t i = 0; i < m.in.size(); ++i) {
            if (m.in[i].op == OpExecutionMode) {
                at = i + 1;
            }
        }
        const std::vector<Insn> modes{{OpExecutionMode, {entry, EM_OutputVertices, V}},
                                      {OpExecutionMode, {entry, EM_OutputPrimitives, P}},
                                      {OpExecutionMode, {entry, EM_OutputTriangles}}};
        m.in.insert(m.in.begin() + at, modes.begin(), modes.end());
    }
    size_t at{0};
    for (size_t i = 0; i < m.in.size(); ++i) {
        const u32 op{m.in[i].op};
        if ((op >= 19 && op <= 39) || (op >= 41 && op <= 52) || op == OpVariable || op == OpFunction) {
            at = i;
            break;
        }
    }
    m.in.insert(m.in.begin() + at, b.deco.begin(), b.deco.end());
    for (size_t i = 0; i < m.in.size(); ++i) {
        if (m.in[i].op == OpFunction) {
            at = i;
            break;
        }
    }
    m.in.insert(m.in.begin() + at, b.globals.begin(), b.globals.end());
    m.in.insert(m.in.end(), b.fn.begin(), b.fn.end());
    spv = m.Out();
}

void MeshFragmentPatch(Words& spv) {
    Module m{spv};
    std::vector<Insn> add;
    std::map<u32, bool> input;
    for (const Insn& x : m.in) {
        if (x.op == OpVariable && x.w[2] == SC_Input) {
            input[x.w[1]] = true;
        }
    }
    for (const Insn& x : m.in) {
        if (x.op == OpDecorate && x.w[1] == Dec_Flat && input.count(x.w[0])) {
            add.push_back({OpDecorate, {x.w[0], Dec_PerPrimitive}});
        }
    }
    if (add.empty()) {
        return;
    }
    m.AddCapability();
    for (size_t i = 0; i < m.in.size(); ++i) {
        if (m.in[i].op == OpDecorate) {
            m.in.insert(m.in.begin() + i, add.begin(), add.end());
            break;
        }
    }
    spv = m.Out();
}
