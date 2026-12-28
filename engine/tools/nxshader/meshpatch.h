// Task and mesh programs (Switch 2): see meshpatch.cpp
#pragma once
#include <cstdint>
#include <utility>
#include <vector>

// Shared memory of a task / mesh stage, in bytes: from 0 what the ISBE reads give (word 0 the group, the payload from 0x10), then the
// primitive count and index bytes, then attributes. (third_party/eden frontend/ampere/lower_to_maxwell.h has the same numbers.)
constexpr uint32_t ISBE_IN = 0, ISBE_PRIM = 0x1000, ISBE_ATTR = 0x1400;
// (bytes between the stages. Ocarina of Time's task programs write three arrays of up to 256 words, at 0x18, 0x418 and 0x818: at
// 0x580 the rest fell outside, and its mesh programs read whatever shared memory held: terrain with holes, different every frame)
constexpr uint32_t ISBE_PAYLOAD = 0x1000;
static_assert(ISBE_IN + ISBE_PAYLOAD <= ISBE_PRIM);

struct MeshParams {
    bool mesh;                      // false: the task stage
    uint32_t threads;               // the work group
    uint32_t vertices, primitives;  // (mesh) what it outputs at most
    // (mesh) attribute k of a vertex: a location (-1: the position) and a component, in the order of the program header
    std::vector<std::pair<int, int>> vertex;
    std::vector<std::pair<int, int>> primitive;  // the same for a primitive: what the fragment stage reads flat
};

// A compute module (the stage, ISBE as shared memory) made into a task or mesh entry
void MeshPatch(std::vector<uint32_t>& spv, const MeshParams& p);
// A fragment stage drawn by a mesh program: its flat inputs are the mesh's per-primitive outputs
void MeshFragmentPatch(std::vector<uint32_t>& spv);
