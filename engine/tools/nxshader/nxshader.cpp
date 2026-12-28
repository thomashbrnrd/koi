// nxnative's front end over eden's shader_recompiler (third_party/eden, GPL-3.0; nxnative's changes there are marked
// "nxnative:"): one Maxwell stage in, one shaders.pak entry out (runtime64/nvn/xlate.h). The runtime's fallback and
// the offline tool (nxxlate.cpp) both call nxs_translate, so the pak made ahead of time and a stage translated while
// the game runs are the same bytes.
//
// What the translation depends on is the job alone: the code, its compiler constants (c1), the component kinds of the
// attributes / colour targets (part of the pak key, runtime64/nvn/shaders.c nx_stage_key), the types of the textures
// it was seen with, and for compute the work group and shared memory sizes. Everything else is fixed: a desktop
// Vulkan 1.3 host (runtime64/nvn/vulkan/device.c enables what Profile below assumes), and the draw state the stage
// used to bake in moved to run time (the backend's nxnative: changes: specialization constants, the support buffer,
// the alpha test's push constant; docs/SHADERS.md).
//
// The entry (pipeline/shaders.py and runtime64/nvn/shaders.c read it; NXS_PAK_VERSION):
//   u32 kind (0 graphics, 1 compute), u32 nstages (1), u32 local[3], u32 0
//   stage {u8 stage (0 vertex, 1 fragment, 2 geometry, 5 compute), u8 ncbuf, nsbuf, ntex, nimg, u8 flags (1 reads
//          FragCoord, 2 reads the instance id), u16 0, u32 attr_mask (vertex: input locations; geometry: the generic
//          varyings read), u32 out_mask (fragment: components written, 4 bits per target), u32 cbuf_mask,
//          u32 res_offset, u32 spv_offset, u32 spv_words, u32 io_mask (vertex, geometry: generic varyings written;
//          fragment: read)}                                                                           (36 bytes)
//   resources at res_offset: cbufs {u16 binding, u8 slot, u8 size read (256 bytes, 0 unknown)}; sbufs {u16 binding, u8 slot, u8 cb_slot,
//          u16 cb_offset (words: the address, then the size, in that cbuf), u8 flags (1 written), u8 0}; textures then
//          images {u16 binding, u16 type (Ryujinx SamplerType: dimension | 0x100 array | 0x200 ms | 0x400 shadow),
//          u8 cbuf, u8 samp_cbuf, u8 handle_type (0 one handle word, 1 and a second word OR'ed in, 4 no handle word:
//          an array over the texture pool, element k = texture and sampler k), u8 flags (8 the
//          stage writes the image, 0x20 an image read / written as float: its format converts), u16 offset, u16 samp_offset (words), u16 array, u8 format (Ryujinx
//          TextureFormat), u8 size_shift (an array element's handle is 1 << size_shift bytes after the previous),
//          u8 shift, u8 samp_shift (handle = word << shift | word2 << samp_shift), u16 0}           (4 / 8 / 20 bytes)
//   SPIR-V at spv_offset (offsets from the entry's start). Set 0: the support buffer (binding 0) and a vertex or
//   compute stage's resources, set 1: a fragment stage's, set 2: a geometry stage's; bindings from 1, in eden's order.
// A geometry stage's kinds[0] is its input primitive (eden InputTopology: 0 points, 1 lines, 2 lines adjacency,
// 3 triangles, 4 triangles adjacency): the draw's, part of its key.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "common/logging.h"
#include "shader_recompiler/backend/bindings.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/environment.h"
#include "shader_recompiler/exception.h"
#include "shader_recompiler/frontend/ampere/lower_to_maxwell.h"
#include "shader_recompiler/frontend/ampere/program_address_map.h"
#include "shader_recompiler/frontend/ampere/program_capture.h"
#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/frontend/maxwell/control_flow.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/host_translate_info.h"
#include "shader_recompiler/object_pool.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/runtime_info.h"

#include "meshpatch.h"
#include "xlate.h"

using namespace Shader;

// ---- the translator's messages (common/logging.h, common/assert.h): notes of the translation on this thread
static thread_local std::string* tl_notes;

void Common::Log::NxNote(Level level, std::string message) {
    if (tl_notes && tl_notes->size() < 4096) {
        tl_notes->append(level >= Level::Error ? "error: " : "").append(message).append("\n");
    }
}

void AssertFailSoftImpl() {  // (eden goes on after a failed assert; LOG_CRITICAL noted it)
}

[[noreturn]] void AssertFatalImpl() {
    throw LogicError("unreachable code reached");
}

namespace {

constexpr u32 STAGE_VS = 0, STAGE_FS = 1, STAGE_GS = 2, STAGE_TS = 3, STAGE_MS = 4, STAGE_CS = 5;

// What a mesh program outputs (job.local: threads, vertices, primitives; job.kinds[location * 4 + component]: read flat by the fragment
// stage, so a primitive's): the program header's output map has the rest, bit 12 of word 13 on a[0x70], generic 0 from bit 16
MeshParams MeshOf(const NxsJob& job) {
    MeshParams p{};
    p.mesh = job.stage == STAGE_MS;
    p.threads = std::max(job.local[0], 1u);
    p.vertices = job.local[1];
    p.primitives = job.local[2];
    if (p.mesh && job.code_size >= 0x50) {
        u32 w[20];
        std::memcpy(w, job.code, sizeof w);
        for (u32 c = 0; c < 4; ++c) {
            p.vertex.emplace_back(-1, static_cast<int>(c));
        }
        for (u32 g = 0; g < 16; ++g) {
            for (u32 c = 0; c < 4; ++c) {
                const u32 bit{13 * 32 + 16 + g * 4 + c};
                if ((w[bit / 32] >> (bit % 32)) & 1) {
                    p.vertex.emplace_back(static_cast<int>(g), static_cast<int>(c));
                }
            }
        }
        for (u32 i = 0; i < 32; ++i) {
            if (job.kinds[i]) {
                p.primitive.emplace_back(static_cast<int>(i / 4), static_cast<int>(i % 4));
            }
        }
    }
    return p;
}
// Addresses as the code sits in NVN's code blob: after its 0x30-byte header, so the instructions (after the 0x50-byte
// program header) start 32-byte aligned - eden finds the scheduling words by the address (frontend/maxwell/location.h)
constexpr u32 GFX_BASE = 0x30;

// ---- what the stage reads of the world
class NxEnvironment final : public Environment {
public:
    explicit NxEnvironment(const NxsJob& job_) : job{job_} {
        stage = job.stage == STAGE_VS   ? Stage::VertexB
                : job.stage == STAGE_FS ? Stage::Fragment
                : job.stage == STAGE_GS ? Stage::Geometry
                                        : Stage::Compute;
        if (stage != Stage::Compute) {
            if (job.code_size < sizeof(ProgramHeader)) {
                throw InvalidArgument("code of {} bytes: no program header", job.code_size);
            }
            std::memcpy(&sph, job.code, sizeof(ProgramHeader));
            base = GFX_BASE;
        }
        start_address = base;
        is_proprietary_driver = true;  // (NVN: c1 holds the compiler's constants, folded into the code)
        if (job.native) {
            Lower();
        }
    }

    // Switch 2 (NVN2): SM86 code, lowered to Maxwell instructions the frontend reads as eden-nx2 lays them out - the
    // 0x50-byte program header at 0, the instructions from 0x50 with a scheduling word before each group of three,
    // and after them the map from SM86 addresses to the lowered ones (indirect branches: TranslateProgramAddress)
    void Lower() {
        using Ampere::Instruction;
        const u32 header{job.stage == STAGE_CS ? 0u : 0x80u};  // (task and mesh: translated as compute, with a program header)
        std::vector<Instruction> code;
        Ampere::ProgramCaptureState capture;
        for (u32 at = header, i = 0; at + sizeof(Instruction) <= job.code_size; at += sizeof(Instruction), ++i) {
            std::memcpy(&code.emplace_back(), job.code + at, sizeof(Instruction));
            if (capture.Observe(code.back(), i) != Ampere::ProgramCaptureState::Result::Continue) {
                break;  // (complete; or a branch out of the program: the lowering judges what was captured)
            }
        }
        // (debug) NXS_PROBE=<code size hex>:<SM86 address hex>:<r>,<g>,<b>,<a>: in the program of that size, the
        // instructions from that address replaced by MOV R0-R3 = those registers and EXIT - a fragment program's colour
        // 0 then shows what the registers hold there (nx.py frame with NX_SHADER_PAK=none NX_SHADER_XLATE=1)
        if (const char* probe{std::getenv("NXS_PROBE")}) {
            unsigned size{}, pc{}, r[4]{};
            if (std::sscanf(probe, "%x:%x:%u,%u,%u,%u", &size, &pc, &r[0], &r[1], &r[2], &r[3]) == 6 &&
                size == job.code_size && pc >= header && (pc - header) / sizeof(Instruction) + 5 <= code.size()) {
                const size_t at{(pc - header) / sizeof(Instruction)};
                for (u32 k = 0; k < 4; ++k) {  // (MOV R<k>, R<r[k]>; R<k> holding another probed register: kept)
                    code[at + k].words = {0x7202U | k << 16, r[k], 0xf00U, 0x000fe200U};
                }
                code[at + 4].words = {0x794dU, 0, 0x03800000U, 0x000fea00U};
                std::fprintf(stderr, "[nxs] probe at %#x: R%u R%u R%u R%u\n", pc, r[0], r[1], r[2], r[3]);
            }
        }
        // Texture and surface instructions name their handle's constant bank; Maxwell's name one bank for the whole
        // program (TextureBoundBuffer), and NVN2 code mixes them (c2: bound textures, c4.. : handles in the game's
        // uniform buffers). Each (bank, offset) gets a slot k of bank 2 for the lowering; ReadCbufValue and the
        // resource table (TexSlot) turn k back into the real one.
        for (Instruction& in : code) {
            const u32 op{in.Bits(0, 12)};
            if (op != 0xb60 && op != 0xb63 && op != 0xb66 && op != 0xb69 && op != 0xb6c && op != 0xb6f &&
                op != 0xb97 && op != 0xb9b && op != 0x59f) {
                continue;
            }
            const u32 key{in.Bits(54, 5) << 16 | in.Bits(40, 14)};
            u32 k = 0;
            while (k < tex_slots.size() && tex_slots[k] != key) {
                ++k;
            }
            if (k == tex_slots.size()) {
                tex_slots.push_back(key);
            }
            in.words[1] = (in.words[1] & ~(0x7ffffU << 8)) | k << 8 | 2U << 22;  // (bits 40-53 offset, 54-58 bank)
        }
        Ampere::LoweredProgram lowered{Ampere::LowerToMaxwell(code)};
        if (!lowered) {
            const size_t k{lowered.error_offset / sizeof(Instruction)};
            const auto w{k < code.size() ? code[k].words : std::array<u32, 4>{}};
            throw NotImplementedException("SM86 +{:#x}: {} [{:08x} {:08x} {:08x} {:08x}]", lowered.error_offset,
                                          lowered.error, w[0], w[1], w[2], w[3]);
        }
        if (lowered.required_texture_buffer != ~0U) {
            texture_bound = lowered.required_texture_buffer;
        }
        native.resize(sizeof(ProgramHeader) / sizeof(u64));
        if (stage != Stage::Compute) {
            std::memcpy(native.data(), &sph, sizeof(ProgramHeader));
        }
        for (const u64 inst : lowered.instructions) {
            if ((native.size() * sizeof(u64)) % 32 == 0) {
                native.push_back(0);  // (the scheduling word: none in SM86 code)
            }
            native.push_back(inst);
        }
        native_end = static_cast<u32>(native.size() * sizeof(u64));
        if (std::getenv("NXS_DUMP_LOWERED")) {  // (debug) the lowered program: address, Maxwell word
            for (u32 a = sizeof(ProgramHeader); a < native_end; a += 8) {
                std::fprintf(stderr, "%04x %016llx\n", a, static_cast<unsigned long long>(native[a / 8]));
            }
        }
        native.push_back(0);
        Ampere::AppendNativeAddressMap(native, lowered.source_instruction_offsets);
        base = 0;
        start_address = sizeof(ProgramHeader);
    }

    u32 TranslateProgramAddress(u32 address) const override {
        if (!job.native) {
            return address;
        }
        if (const auto a{Ampere::NativeProgramAddress(native, address)}) {
            return *a;
        }
        throw InvalidArgument("SM86 indirect branch to {:#x}", address);
    }

    // Past the code (the job has the stage's own bytes, up to its constants): EXIT. Eden's control flow analysis
    // follows a path to wherever it leads - read as zeros, it went on forever (Breath of the Wild's 0a0eeef879e9a46b).
    u64 ReadInstruction(u32 address) override {
        u64 inst{0xE30000000007000FULL};  // (EXIT)
        if (job.native) {
            return address % 8 == 0 && address < native_end ? native[address / 8] : inst;
        }
        if (address >= base && u64{address - base} + 8 <= job.code_size) {
            std::memcpy(&inst, job.code + (address - base), 8);
        }
        return inst;
    }

    // c1: the compiler constants (BRX jump tables, constants eden folds into the code). Any other constant buffer is
    // the game's, unknown ahead of time: a word there reads as a token naming it (texture handles: eden's texture
    // pass looks the texture up by it, ir_opt/texture_pass.cpp nxnative:)
    // A slot of the lowering's texture bank (Lower): the real bank and byte offset
    bool TexSlot(u32& cbuf_index, u32& cbuf_offset) const {
        if (!job.native || cbuf_index != 2 || cbuf_offset % 4 || cbuf_offset / 4 >= tex_slots.size()) {
            return false;
        }
        const u32 key{tex_slots[cbuf_offset / 4]};
        cbuf_index = key >> 16;
        cbuf_offset = (key & 0xffff) * 4;
        return true;
    }

    u32 ReadCbufValue(u32 cbuf_index, u32 cbuf_offset) override {
        TexSlot(cbuf_index, cbuf_offset);
        if (cbuf_index == 1) {
            u32 value{};
            if (job.c1 && u64{cbuf_offset} + 4 <= job.c1_size) {
                std::memcpy(&value, job.c1 + cbuf_offset, 4);
            } else {
                LOG_WARNING(Shader, "c1 read past its end: +{:#x} (c1 is {} bytes)", cbuf_offset, job.c1_size);
            }
            return value;
        }
        return 0x80000000u | (cbuf_index & 0x7F) << 24 | (cbuf_offset & 0xFFFFFF);
    }

    TextureType ReadTextureType(u32 handle) override {
        const NxsTex* t{Find(handle)};
        if (!t) {
            return TextureType::Color2D;  // (not seen: the runtime binds a view of the type the shader declares)
        }
        switch (t->type) {
        case 0: return TextureType::Color1D;
        case 2: return TextureType::Color3D;
        case 3: return TextureType::ColorArray1D;
        case 4: case 6: return TextureType::ColorArray2D;
        case 8: return TextureType::ColorCube;
        case 9: return TextureType::ColorArrayCube;
        case 10: return TextureType::Buffer;
        default: return TextureType::Color2D;
        }
    }

    TexturePixelFormat ReadTexturePixelFormat(u32) override {
        return TexturePixelFormat::A8B8G8R8_UNORM;  // (only asked for SNORM texel buffers: the host renders SNORM)
    }

    bool IsTexturePixelFormatInteger(u32 handle) override {
        const NxsTex* t{Find(handle)};
        return t && t->kind != 0;
    }

    // (an image seen with a float / normalized format: its formatted stores and loads convert - texture_pass.cpp)
    bool NxImageIsFloat(u32 handle) override {
        const NxsTex* t{Find(handle)};
        return t && t->kind == 0 && t->type != 10;
    }

    u32 ReadViewportTransformState() override {
        return 1;  // (the viewport transform is on: the host does it)
    }

    u32 TextureBoundBuffer() const override {
        return texture_bound;  // (NVN's texture handle bank; SM86 TEX names its own)
    }

    u32 LocalMemorySize() const override {
        if (stage == Stage::Compute) {
            return 0x1000;  // (not in the code; Ryujinx's default for compute)
        }
        return static_cast<u32>(sph.LocalMemorySize()) + sph.common3.shader_local_memory_crs_size;
    }

    u32 SharedMemorySize() const override {
        if (job.stage == STAGE_TS || job.stage == STAGE_MS) {  // (the ISBE: meshpatch.h)
            const MeshParams p{MeshOf(job)};
            return ISBE_ATTR + (p.mesh ? static_cast<u32>(p.vertex.size()) * 0x80 * ((p.vertices + 31) / 32) +
                                             static_cast<u32>(p.primitive.size()) * 0x80 * ((p.primitives + 31) / 32)
                                       : ISBE_PAYLOAD);
        }
        return job.shared;
    }

    std::array<u32, 3> WorkgroupSize() const override {
        if (job.stage == STAGE_TS || job.stage == STAGE_MS) {
            return {std::max(job.local[0], 1u), 1u, 1u};
        }
        return {std::max(job.local[0], 1u), std::max(job.local[1], 1u), std::max(job.local[2], 1u)};
    }

    bool HasHLEMacroState() const override {
        return false;
    }

    std::optional<ReplaceConstant> GetReplaceConstBuffer(u32, u32) override {
        return std::nullopt;
    }

    void Dump(u64, u64) override {}

    u32 NxCodeEnd() const override {
        return job.native ? native_end : base + job.code_size;
    }

    u32 NxCbuf1Size() const override {
        return job.c1 ? job.c1_size : 0;
    }

private:
    const NxsTex* Find(u32 handle) const {
        if (!(handle & 0x80000000u)) {
            return nullptr;
        }
        const u32 cbuf{(handle >> 24) & 0x7F};
        const u32 offset{handle & 0xFFFFFF};
        for (int i = 0; i < job.ntex; ++i) {
            if (job.tex[i].cbuf == cbuf && job.tex[i].offset == offset) {
                return &job.tex[i];
            }
        }
        return nullptr;
    }

    const NxsJob& job;
    u32 base{};  // (the address of code[0])
    std::vector<u64> native;  // (job.native: the lowered program, Lower)
    std::vector<u32> tex_slots;  // (bank << 16 | word offset of each texture slot of the lowering)
    u32 native_end{};
    u32 texture_bound{2};
};

// ---- the host: desktop Vulkan 1.3 with what runtime64/nvn/vulkan/device.c enables. Fixed, so the pak made on
// one machine is the pak another would make.
Profile MakeProfile() {
    Profile p{};
    p.supported_spirv = 0x00010500;
    p.unified_descriptor_binding = true;
    p.support_descriptor_aliasing = true;
    p.support_int8 = true;
    p.support_uniform_and_storage_buffer_8bit = true;
    p.support_storage_buffer_8bit = true;
    p.support_int16 = true;
    p.support_uniform_and_storage_buffer_16bit = false;
    p.support_storage_buffer_16bit = true;
    p.support_int64 = true;
    p.support_vertex_instance_id = false;  // (InstanceIndex - BaseInstance: shaderDrawParameters)
    p.support_float_controls = false;      // (as Ryujinx: no float control execution modes)
    p.support_explicit_workgroup_layout = false;
    p.support_quad_shuffles = true;
    p.support_vote = true;
    p.support_shuffle_relative = true;
    p.supported_subgroup_stages = 0x7F;
    p.support_viewport_index_layer_non_geometry = true;  // (shaderOutputLayer / shaderOutputViewportIndex)
    p.support_viewport_mask = false;
    p.support_typeless_image_loads = true;  // (shaderStorageImageReadWithoutFormat)
    p.support_demote_to_helper_invocation = true;
    p.support_int64_atomics = false;
    p.support_shared_int64_atomics = false;
    p.support_derivative_control = true;
    p.support_geometry_shader_passthrough = false;
    p.support_native_ndc = true;  // (VK_EXT_depth_clip_control: NVN's -1..1 depth is pipeline state)
    p.support_scaled_attributes = true;
    p.support_multi_viewport = false;
    p.support_geometry_streams = false;
    p.support_sampled_image_array_nonuniform_indexing = true;
    p.support_storage_image_array_nonuniform_indexing = true;
    p.warp_size_potentially_larger_than_guest = false;  // (subgroups pinned to 32: requiredSubgroupSize)
    p.lower_left_origin_mode = false;
    p.need_declared_frag_colors = false;
    p.max_subgroup_size = 32;
    p.min_ssbo_alignment = 256;  // (exec.c sbuf_span binds storage buffers from the 256-aligned address)
    p.max_user_clip_distances = 8;
    return p;
}

HostTranslateInfo MakeHostInfo() {
    HostTranslateInfo h{};
    h.min_ssbo_alignment = 256;
    h.max_per_stage_descriptor_sampled_images = 64;  // (NxStage holds 64 textures; arrays of them get the rest)
    h.max_per_stage_resources = 128;
    h.support_float64 = true;
    h.support_float16 = false;  // (shaderFloat16 is not enabled: fp16 is lowered to fp32)
    h.support_int64 = true;
    h.needs_demote_reorder = false;
    h.support_snorm_render_buffer = true;
    h.support_viewport_index_layer = true;
    h.support_viewport_mask = false;
    h.support_geometry_shader_passthrough = false;
    h.support_conditional_barrier = true;
    h.single_lane_geometry_subgroups = false;
    h.ApplyDescriptorLimitPolicy();
    return h;
}

const Profile profile{MakeProfile()};
const HostTranslateInfo host_info{MakeHostInfo()};

AttributeType Kind(u8 k) {
    return k == 1 ? AttributeType::SignedInt : k == 2 ? AttributeType::UnsignedInt : AttributeType::Float;
}

// ---- Ryujinx's encodings the runtime reads (runtime64/nvn/shaders.h)
enum : u16 { RYU_1D = 1, RYU_BUFFER = 2, RYU_2D = 3, RYU_3D = 4, RYU_CUBE = 5, RYU_ARRAY = 0x100, RYU_MS = 0x200,
             RYU_SHADOW = 0x400 };

u16 RyuType(TextureType type, bool ms, bool depth) {
    u16 t{};
    switch (type) {
    case TextureType::Color1D: t = RYU_1D; break;
    case TextureType::ColorArray1D: t = RYU_1D | RYU_ARRAY; break;
    case TextureType::Color2D: case TextureType::Color2DRect: t = RYU_2D; break;
    case TextureType::ColorArray2D: t = RYU_2D | RYU_ARRAY; break;
    case TextureType::Color3D: t = RYU_3D; break;
    case TextureType::ColorCube: t = RYU_CUBE; break;
    case TextureType::ColorArrayCube: t = RYU_CUBE | RYU_ARRAY; break;
    case TextureType::Buffer: t = RYU_BUFFER; break;
    }
    if (ms) {
        t |= RYU_MS;
    }
    if (depth) {
        t |= RYU_SHADOW;
    }
    return t;
}

u8 RyuFormat(ImageFormat f) {  // (Ryujinx TextureFormat)
    switch (f) {
    case ImageFormat::R8_UINT: return 3;
    case ImageFormat::R8_SINT: return 4;
    case ImageFormat::R16_UINT: return 8;
    case ImageFormat::R16_SINT: return 9;
    case ImageFormat::R32_UINT: return 11;
    case ImageFormat::R32G32_UINT: return 23;
    case ImageFormat::R32G32B32A32_UINT: return 35;
    default: return 0;  // (typeless: the image's own format)
    }
}

struct TexRecord {
    u16 binding, type;
    u8 cbuf, samp_cbuf, handle_type, flags;
    u16 offset, samp_offset, array;
    u8 format, size_shift, shift, samp_shift;
    u16 pad;
};
static_assert(sizeof(TexRecord) == 20);

// ---- what the module declares: (set, binding) of each resource, locations of the inputs / outputs
struct Declared {
    std::set<std::pair<u32, u32>> bindings;
    u32 inputs{}, outputs{};
};

Declared Scan(const std::vector<u32>& spv) {
    std::map<u32, u32> loc, set, binding, storage;
    for (size_t i = 5; i < spv.size();) {
        const u32 n{spv[i] >> 16}, op{spv[i] & 0xFFFF};
        if (n == 0 || i + n > spv.size()) {
            throw LogicError("malformed SPIR-V");
        }
        if (op == 71 && n >= 4) {  // OpDecorate
            const u32 dec{spv[i + 2]};
            if (dec == 30) loc[spv[i + 1]] = spv[i + 3];
            if (dec == 33) binding[spv[i + 1]] = spv[i + 3];
            if (dec == 34) set[spv[i + 1]] = spv[i + 3];
        } else if (op == 59 && n >= 4) {  // OpVariable
            storage[spv[i + 2]] = spv[i + 3];
        }
        i += n;
    }
    Declared d;
    for (const auto& [id, b] : binding) {
        d.bindings.emplace(set.count(id) ? set[id] : 0, b);
    }
    for (const auto& [id, l] : loc) {
        const auto it{storage.find(id)};
        if (it != storage.end() && l < 32) {
            if (it->second == 1) d.inputs |= 1u << l;   // Input
            if (it->second == 3) d.outputs |= 1u << l;  // Output
        }
    }
    return d;
}

template <typename T>
void Put(std::vector<u8>& out, const T& value) {
    const auto* p{reinterpret_cast<const u8*>(&value)};
    out.insert(out.end(), p, p + sizeof(T));
}

std::vector<u8> Translate(const NxsJob& job) {
    if (job.stage != STAGE_VS && job.stage != STAGE_FS && job.stage != STAGE_GS && job.stage != STAGE_CS && job.stage != STAGE_TS &&
        job.stage != STAGE_MS) {
        throw InvalidArgument("stage {}", job.stage);
    }
    NxEnvironment env{job};
    ObjectPool<Maxwell::Flow::Block> flow_pool;
    ObjectPool<IR::Inst> inst_pool;
    ObjectPool<IR::Block> block_pool;
    const bool vertex{job.stage == STAGE_VS}, fragment{job.stage == STAGE_FS}, geometry{job.stage == STAGE_GS},
        compute{job.stage == STAGE_CS}, task{job.stage == STAGE_TS}, mesh{job.stage == STAGE_MS};
    // (Switch 2: the lowered instructions start after the program header, compute too - NxEnvironment::Lower)
    Maxwell::Flow::CFG cfg{env, flow_pool, job.native ? static_cast<u32>(sizeof(ProgramHeader))
                                           : compute ? 0u : GFX_BASE + static_cast<u32>(sizeof(ProgramHeader))};
    IR::Program program{Maxwell::TranslateProgram(inst_pool, block_pool, env, cfg, host_info)};
    if (std::getenv("NXS_DUMP_IR")) {  // (debug) the program's IR after eden's passes
        std::fputs(IR::DumpProgram(program).c_str(), stderr);
    }
    const Info& info{program.info};
    const ProgramHeader& sph{env.SPH()};

    RuntimeInfo rt{};
    rt.previous_stage_stores.mask.set();  // (a stage alone: every input it reads is declared; the vertex stage pads)
    rt.input_topology = InputTopology::Triangles;
    if (geometry) {
        if (job.kinds[0] > static_cast<u8>(InputTopology::TrianglesAdjacency)) {
            throw InvalidArgument("input topology {}", job.kinds[0]);
        }
        rt.input_topology = static_cast<InputTopology>(job.kinds[0]);
        rt.fixed_state_point_size = 1.0f;  // (as the vertex stage: NX_SPEC_POINT_SIZE)
    }
    if (vertex) {
        for (int i = 0; i < 32; ++i) {
            rt.generic_input_types[i] = Kind(job.kinds[i]);
        }
        rt.fixed_state_point_size = 1.0f;  // (the point size output, always: NX_SPEC_POINT_SIZE)
    }
    if (fragment) {
        for (int i = 0; i < 8; ++i) {
            rt.color_output_types[i] = Kind(job.kinds[i]);
        }
        const auto rt0{sph.ps.EnabledOutputComponents(0)};
        rt.nx.alpha0 = rt0[3];
        rt.nx.tint = rt0[0] && rt0[1] && rt0[2] && job.kinds[0] == 0;
    }
    // the render scale indices (NxStage tex[]: texture buffers, textures, image buffers, images)
    const u32 ntexbuf{static_cast<u32>(info.texture_buffer_descriptors.size())};
    const u32 ntex{ntexbuf + static_cast<u32>(info.texture_descriptors.size())};
    rt.nx.tex_base = ntexbuf;
    rt.nx.img_base = ntex + static_cast<u32>(info.image_buffer_descriptors.size());

    Backend::Bindings bindings;
    bindings.unified = 1;  // (binding 0 of set 0: the support buffer)
    bindings.nx_set = fragment ? 1 : geometry || task ? 2 : 0;  // (a mesh program: the mesh stage as the vertex's, the task as the geometry's)
    const u32 set{bindings.nx_set};
    std::vector<u32> spv{Backend::SPIRV::EmitSPIRV(profile, rt, program, bindings)};
    if (task || mesh) {
        MeshPatch(spv, MeshOf(job));
    } else if (fragment && job.kinds[7] == 8) {  // (drawn by a mesh program: runtime64/nvn/shaders.h NX_FS_MESH)
        MeshFragmentPatch(spv);
    }

    // ---- the resources, with the bindings eden gave them (spirv_emit_context.cpp: constant buffers, storage buffers,
    // texture buffers, image buffers, textures, images, from 1)
    u32 next{1};
    std::vector<u8> cbufs, sbufs, texs;
    std::set<std::pair<u32, u32>> expect{{0, 0}};
    u32 cbuf_mask{};
    {
        u32 b{next};
        for (const auto& d : info.constant_buffer_descriptors) {
            if (d.count != 1) {
                throw NotImplementedException("Constant buffer array of {}", d.count);
            }
            Put(cbufs, static_cast<u16>(b));
            Put(cbufs, static_cast<u8>(d.index));
            const u32 used{(info.constant_buffer_used_sizes[d.index] + 255) / 256};
            Put(cbufs, static_cast<u8>(used < 256 ? used : 0));
            cbuf_mask |= 1u << d.index;
            expect.emplace(set, b);
            b += d.count;
        }
        next += static_cast<u32>(info.constant_buffer_descriptors.size());
    }
    u32 slot{};
    for (const auto& d : info.storage_buffers_descriptors) {
        Put(sbufs, static_cast<u16>(next));
        Put(sbufs, static_cast<u8>(slot++));
        Put(sbufs, static_cast<u8>(d.cbuf_index));
        Put(sbufs, static_cast<u16>(d.cbuf_offset / 4));
        Put(sbufs, static_cast<u8>(d.is_written ? 1 : 0));
        Put(sbufs, u8{0});
        expect.emplace(set, next);
        next += d.count;
    }
    const auto tex_record{[&](u16 type, u32 cbuf_index, u32 cbuf_offset, bool secondary, u32 sec_index,
                              u32 sec_offset, u32 shift, u32 sec_shift, u32 count, u32 size_shift, u8 format,
                              bool written, bool is_float = false) {
        env.TexSlot(cbuf_index, cbuf_offset);  // (Switch 2: a slot of the lowering's texture bank)
        if (secondary) {
            env.TexSlot(sec_index, sec_offset);
        }
        TexRecord r{};
        r.binding = static_cast<u16>(next);
        r.type = type;
        const bool pool{cbuf_index == NX_BINDLESS_POOL_CBUF};  // (an untracked bindless handle: shader_info.h)
        const bool storage{(cbuf_index & 0xFF) == NX_STORAGE_HANDLE_CBUF};  // (a handle in a storage buffer: shader_info.h)
        r.cbuf = static_cast<u8>(pool ? 0 : storage ? (cbuf_index >> 8) & 0xFF : cbuf_index);
        r.offset = static_cast<u16>(storage ? (cbuf_index >> 16) / 4 : cbuf_offset / 4);
        r.handle_type = storage ? 5 : pool ? 4 : secondary ? 1 : 0;
        r.samp_cbuf = static_cast<u8>(secondary ? sec_index : 0);
        r.samp_offset = static_cast<u16>(storage ? cbuf_offset / 4 : secondary ? sec_offset / 4 : 0);
        r.shift = static_cast<u8>(shift);
        r.samp_shift = static_cast<u8>(secondary ? sec_shift : 0);
        r.array = static_cast<u16>(std::max(count, 1u));
        r.size_shift = static_cast<u8>(size_shift);
        r.format = format;
        r.flags = static_cast<u8>((written ? 8 : 0) | (is_float ? 0x20 : 0));  // (0x20: an image converting floats)
        Put(texs, r);
        expect.emplace(set, next);
        ++next;
    }};
    for (const auto& d : info.texture_buffer_descriptors) {
        tex_record(RYU_BUFFER, d.cbuf_index, d.cbuf_offset, d.has_secondary, d.secondary_cbuf_index,
                   d.secondary_cbuf_offset, d.shift_left, d.secondary_shift_left, d.count, d.size_shift, 0, false);
    }
    for (const auto& d : info.texture_descriptors) {
        tex_record(RyuType(d.type, d.is_multisample, d.is_depth), d.cbuf_index, d.cbuf_offset, d.has_secondary,
                   d.secondary_cbuf_index, d.secondary_cbuf_offset, d.shift_left, d.secondary_shift_left, d.count,
                   d.size_shift, 0, false);
    }
    for (const auto& d : info.image_buffer_descriptors) {
        tex_record(RYU_BUFFER, d.cbuf_index, d.cbuf_offset, false, 0, 0, 0, 0, d.count, d.size_shift,
                   RyuFormat(d.format), d.is_written);
    }
    for (const auto& d : info.image_descriptors) {
        tex_record(RyuType(d.type, false, false), d.cbuf_index, d.cbuf_offset, false, 0, 0, 0, 0, d.count,
                   d.size_shift, RyuFormat(d.format), d.is_written, !d.is_integer);
    }
    const u32 nimg{static_cast<u32>(info.image_buffer_descriptors.size() + info.image_descriptors.size())};
    if (ntex > 255 || nimg > 255 || info.storage_buffers_descriptors.size() > 255) {
        throw NotImplementedException("{} textures, {} images", ntex, nimg);
    }

    // ---- the module agrees (a binding the runtime wouldn't write is a device fault waiting to happen)
    const Declared declared{Scan(spv)};
    for (const auto& b : declared.bindings) {
        if (!expect.count(b)) {
            throw LogicError("the module declares set {} binding {}, the entry doesn't", b.first, b.second);
        }
    }

    u32 io{};
    if (vertex || geometry) {
        for (u32 i = 0; i < 32; ++i) {
            io |= info.stores.Generic(i) ? 1u << i : 0;
        }
    } else if (mesh) {
        io = declared.outputs;
    } else if (fragment) {
        io = declared.inputs;
    }
    u32 out_mask{};
    if (fragment) {
        for (u32 target = 0; target < 8; ++target) {
            const auto c{sph.ps.EnabledOutputComponents(target)};
            for (u32 k = 0; k < 4; ++k) {
                out_mask |= c[k] ? 1u << (target * 4 + k) : 0;
            }
        }
    }
    u8 flags{};
    if (fragment && info.loads.AnyComponent(IR::Attribute::PositionX)) {
        flags |= 1;
    }
    if (info.loads[IR::Attribute::InstanceId]) {
        flags |= 2;
    }

    std::vector<u8> e;
    Put(e, u32{compute ? 1u : 0u});
    Put(e, u32{1});
    for (u32 i = 0; i < 3; ++i) {
        Put(e, u32{compute ? std::max(job.local[i], 1u) : 0u});
    }
    Put(e, u32{0});
    const u32 res_offset{24 + 36};
    const u32 res_size{static_cast<u32>(cbufs.size() + sbufs.size() + texs.size())};
    const u32 spv_offset{(res_offset + res_size + 3) & ~3u};
    Put(e, static_cast<u8>(job.stage));
    Put(e, static_cast<u8>(info.constant_buffer_descriptors.size()));
    Put(e, static_cast<u8>(info.storage_buffers_descriptors.size()));
    Put(e, static_cast<u8>(ntex));
    Put(e, static_cast<u8>(nimg));
    Put(e, flags);
    Put(e, u16{0});
    Put(e, u32{vertex || geometry ? declared.inputs : 0u});
    Put(e, out_mask);
    Put(e, cbuf_mask);
    Put(e, res_offset);
    Put(e, spv_offset);
    Put(e, static_cast<u32>(spv.size()));
    Put(e, io);
    e.insert(e.end(), cbufs.begin(), cbufs.end());
    e.insert(e.end(), sbufs.begin(), sbufs.end());
    e.insert(e.end(), texs.begin(), texs.end());
    e.resize(spv_offset, 0);
    const auto* words{reinterpret_cast<const u8*>(spv.data())};
    e.insert(e.end(), words, words + spv.size() * 4);
    return e;
}

void Copy(char* out, size_t cap, const std::string& s) {
    if (!out || !cap) {
        return;
    }
    const size_t n{std::min(cap - 1, s.size())};
    std::memcpy(out, s.data(), n);
    out[n] = 0;
}

} // Anonymous namespace

extern "C" uint8_t* nxs_translate(const NxsJob* job, uint32_t* size, char* msg, size_t msg_cap, char* notes,
                                  size_t notes_cap) {
    std::string noted;
    tl_notes = &noted;
    std::string error;
    std::vector<u8> entry;
    try {
        entry = Translate(*job);
    } catch (const std::exception& e) {
        error = e.what();
    } catch (...) {
        error = "unknown exception";
    }
    tl_notes = nullptr;
    Copy(notes, notes_cap, noted);
    if (!error.empty()) {
        std::replace(error.begin(), error.end(), '\n', ' ');
        Copy(msg, msg_cap, error);
        return nullptr;
    }
    Copy(msg, msg_cap, "");
    auto* out{static_cast<uint8_t*>(std::malloc(entry.size()))};
    if (!out) {
        Copy(msg, msg_cap, "out of memory");
        return nullptr;
    }
    std::memcpy(out, entry.data(), entry.size());
    *size = static_cast<uint32_t>(entry.size());
    return out;
}
