// Block-linear -> linear on the GPU (exec.c vk_deswizzle_gpu): one invocation per 16-byte sector of a GOB, reading the
// game's memory in place (the imported heap / alias region) into upload memory, copied into the texture after. The
// geometry is tegra.c's gob_offset: within a GOB, sector t holds x bytes ((t >> 4) << 1 | (t >> 1) & 1) * 16 of row
// ((t >> 2) & 3) * 2 + (t & 1). Rows of whole sectors only (row bytes a multiple of 16); the CPU does the rest. After
// metal/textures.m's kernel (d2r-mobile's nvn_deswizzle_gpu.m, MIT).
#version 450
layout(local_size_x = 32) in;
layout(std430, set = 0, binding = 0) readonly buffer Src { uvec4 s[]; };
layout(std430, set = 0, binding = 1) writeonly buffer Dst { uvec4 d[]; };
layout(push_constant) uniform P {
    uint src16, dst16;   // where the level starts in each buffer, in 16-byte units
    uint row_bytes, rows, slices;
    uint th, td;         // block height / depth (log2, GOBs)
} p;

void main() {
    uint tid = gl_GlobalInvocationID.x & 31u, gob_x = gl_GlobalInvocationID.x >> 5, gob_y = gl_GlobalInvocationID.y;
    uint z = gl_GlobalInvocationID.z;
    uint xseg = ((tid >> 4) << 1) | ((tid >> 1) & 1u);
    uint y = (gob_y << 3) | (((tid >> 2) & 3u) << 1) | (tid & 1u);
    uint x = (gob_x << 6) | (xseg << 4);
    if (x >= p.row_bytes || y >= p.rows || z >= p.slices) return;
    uint bh = 1u << p.th, bd = 1u << p.td, gobs_x = (p.row_bytes + 63u) >> 6;
    uint blocks_y = (p.rows + (8u << p.th) - 1u) >> (3u + p.th);
    uint block16 = 32u * bh * bd;  // (a block's 16-byte units)
    uint gob_in_block = ((z & (bd - 1u)) << p.th) + (gob_y & (bh - 1u));
    uint so = p.src16 + ((z >> p.td) * gobs_x * blocks_y + (gob_y >> p.th) * gobs_x + gob_x) * block16 + gob_in_block * 32u + tid;
    uint dofs = p.dst16 + ((z * p.rows + y) * p.row_bytes + x) / 16u;
    d[dofs] = s[so];
}
