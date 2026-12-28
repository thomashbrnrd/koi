// The frame capture's Metal side (../capture.h has the files and the flow; ../capture.c the shared part): a texture's
// backend state, the render targets' contents before the frame (copied on the GPU at their first use, read back at
// the end, restored in the replay) and the device without a window for the replay.
#include <stdlib.h>
#include <string.h>

#include "mtl.h"
#include "../../os.h"

const char *fcb_name(void) { return "metal"; }
void fcb_frame_begin(void) { @autoreleasepool { mtl_exec_frame_begin(); } }
void fcb_frame_end(void) { @autoreleasepool { mtl_exec_frame_end(); } }
void fcb_gpuprof(bool on) { (void)on; }  // (not on Metal yet)
size_t fcb_state_save(void *out, size_t cap) { return mtl_exec_state_save(out, cap); }
void fcb_state_load(const void *in, size_t n, void *(*reloc)(uint64_t orig)) { mtl_exec_state_load(in, n, reloc); }
void fcb_set_frame_counts(uint64_t presents) { mtl_set_frame_counts(presents); }

size_t fcb_tex_state_get(NvnTexture *t, void *out, size_t cap) {
    MtlTexCap c;
    mtl_tex_cap_get(t, &c);
    if (cap < sizeof c) return 0;
    memcpy(out, &c, sizeof c);
    return sizeof c;
}
void fcb_tex_state_set(NvnTexture *t, const void *in, size_t n) {
    if (!t || n < sizeof(MtlTexCap)) return;
    MtlTexCap c;
    memcpy(&c, in, sizeof c);
    @autoreleasepool { mtl_tex_cap_set(t, &c); }
}

void fcb_save_texture(NvnTexture *t, const char *path) {
    @autoreleasepool {
        if (t) mtl_save_texture(mtl_tex(t, true), path);
    }
}

// ================================================================== render targets before the frame
// A texture the GPU owns, at its first use in the frame: copied whole (a command buffer of its own, committed now:
// after everything before, ahead of this frame's own work, which hasn't written it yet)
void *fcb_pre_copy(NvnTexture *t) {
    TexBackend *b = t->backend;
    if (!b || !b->tex) return NULL;
    if (b->tex.sampleCount > 1) {
        static int nlog;
        if (nlog++ < 4) LOG("[frame] multisampled target %ux%u: its contents before the frame are not captured\n", t->width, t->height);
        return NULL;
    }
    @autoreleasepool {
        id<MTLTexture> src = b->tex;
        MTLTextureDescriptor *d = [[MTLTextureDescriptor alloc] init];
        d.textureType = src.textureType;
        d.pixelFormat = src.pixelFormat;
        d.width = src.width; d.height = src.height; d.depth = src.depth;
        d.mipmapLevelCount = src.mipmapLevelCount;
        d.arrayLength = src.arrayLength;
        d.storageMode = MTLStorageModePrivate;
        d.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> c = [g_mtl.dev newTextureWithDescriptor:d];
        [d release];
        if (!c) return NULL;
        id<MTLCommandBuffer> cb = [g_mtl.queue commandBuffer];
        id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
        [e copyFromTexture:src toTexture:c];
        [e endEncoding];
        [cb commit];
        return (void *)c;  // (retained: fcb_pre_free)
    }
}
void fcb_pre_free(void *copy) { [(id<MTLTexture>)copy release]; }

// bytes per pixel of a plane (0: the colour or depth, 1: the stencil of a packed format); 0: can't be read back
static uint32_t px_size(MTLPixelFormat f, int plane) {
    switch (f) {
    case MTLPixelFormatDepth32Float_Stencil8: return plane ? 1 : 4;
#if TARGET_OS_OSX
    case MTLPixelFormatDepth24Unorm_Stencil8: return plane ? 1 : 4;
#endif
    default: if (plane) return 0;
    }
    switch (f) {
    case MTLPixelFormatA8Unorm: case MTLPixelFormatR8Unorm: case MTLPixelFormatR8Snorm: case MTLPixelFormatR8Uint:
    case MTLPixelFormatR8Sint: case MTLPixelFormatStencil8: return 1;
    case MTLPixelFormatRG8Unorm: case MTLPixelFormatRG8Snorm: case MTLPixelFormatRG8Uint: case MTLPixelFormatRG8Sint:
    case MTLPixelFormatR16Unorm: case MTLPixelFormatR16Snorm: case MTLPixelFormatR16Uint: case MTLPixelFormatR16Sint:
    case MTLPixelFormatR16Float: case MTLPixelFormatB5G6R5Unorm: case MTLPixelFormatA1BGR5Unorm: case MTLPixelFormatABGR4Unorm:
    case MTLPixelFormatBGR5A1Unorm: case MTLPixelFormatDepth16Unorm: return 2;
    case MTLPixelFormatRGBA8Unorm: case MTLPixelFormatRGBA8Unorm_sRGB: case MTLPixelFormatRGBA8Snorm: case MTLPixelFormatRGBA8Uint:
    case MTLPixelFormatRGBA8Sint: case MTLPixelFormatBGRA8Unorm: case MTLPixelFormatBGRA8Unorm_sRGB: case MTLPixelFormatRGB10A2Unorm:
    case MTLPixelFormatRGB10A2Uint: case MTLPixelFormatBGR10A2Unorm: case MTLPixelFormatRG11B10Float: case MTLPixelFormatRGB9E5Float:
    case MTLPixelFormatRG16Unorm: case MTLPixelFormatRG16Snorm: case MTLPixelFormatRG16Uint: case MTLPixelFormatRG16Sint:
    case MTLPixelFormatRG16Float: case MTLPixelFormatR32Uint: case MTLPixelFormatR32Sint: case MTLPixelFormatR32Float:
    case MTLPixelFormatDepth32Float: return 4;
    case MTLPixelFormatRG32Uint: case MTLPixelFormatRG32Sint: case MTLPixelFormatRG32Float: case MTLPixelFormatRGBA16Unorm:
    case MTLPixelFormatRGBA16Snorm: case MTLPixelFormatRGBA16Uint: case MTLPixelFormatRGBA16Sint: case MTLPixelFormatRGBA16Float: return 8;
    case MTLPixelFormatRGBA32Uint: case MTLPixelFormatRGBA32Sint: case MTLPixelFormatRGBA32Float: return 16;
    default: return 0;
    }
}
static MTLBlitOption plane_opt(MTLPixelFormat f, int plane) {
    bool packed = px_size(f, 1) != 0;
    return !packed ? MTLBlitOptionNone : plane ? MTLBlitOptionStencilFromDepthStencil : MTLBlitOptionDepthFromDepthStencil;
}
static uint32_t slices_of(id<MTLTexture> t) {
    MTLTextureType ty = t.textureType;
    if (ty == MTLTextureType3D) return 1;
    return (uint32_t)t.arrayLength * (ty == MTLTextureTypeCube || ty == MTLTextureTypeCubeArray ? 6 : 1);
}

// A kept copy read back into texdata.bin
void fcb_pre_write(void *copy, NvnTexture *t, FILE *f) {
    @autoreleasepool {
        id<MTLTexture> c = (id<MTLTexture>)copy;
        uint64_t total = 0;
        for (int pl = 0; pl < 2; pl++)
            for (uint32_t lv = 0; lv < c.mipmapLevelCount; lv++) {
                uint32_t ps = px_size(c.pixelFormat, pl), w = (uint32_t)c.width >> lv, h = (uint32_t)c.height >> lv, d = (uint32_t)c.depth >> lv;
                if (!ps) continue;
                total += (uint64_t)(w ? w : 1) * (h ? h : 1) * (d ? d : 1) * ps * slices_of(c);
            }
        if (!total) {
            LOG("[frame] target %ux%u (Metal format %d): no readback for its format, starts empty in the replay\n", (unsigned)c.width,
                (unsigned)c.height, (int)c.pixelFormat);
            return;
        }
        id<MTLBuffer> buf = [g_mtl.dev newBufferWithLength:total options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [g_mtl.queue commandBuffer];
        id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
        FcTexData hs[512];
        int nh = 0;
        uint64_t off = 0;
        for (int pl = 0; pl < 2; pl++)
            for (uint32_t lv = 0; lv < c.mipmapLevelCount; lv++)
                for (uint32_t sl = 0; sl < slices_of(c) && nh < 512; sl++) {
                    uint32_t ps = px_size(c.pixelFormat, pl);
                    if (!ps) continue;
                    uint32_t w = (uint32_t)c.width >> lv, h = (uint32_t)c.height >> lv, d = (uint32_t)c.depth >> lv;
                    w = w ? w : 1; h = h ? h : 1; d = d ? d : 1;
                    FcTexData hd = {(uint64_t)(uintptr_t)t, lv, sl, (uint32_t)pl, w, h, d, w * ps, (uint64_t)w * h * d * ps};
                    [e copyFromTexture:c sourceSlice:sl sourceLevel:lv sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, d)
                              toBuffer:buf destinationOffset:off destinationBytesPerRow:hd.bpr destinationBytesPerImage:(uint64_t)hd.bpr * h
                               options:plane_opt(c.pixelFormat, pl)];
                    hs[nh++] = hd;
                    off += hd.bytes;
                }
        [e endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        off = 0;
        for (int k = 0; k < nh; k++) {
            fwrite(&hs[k], sizeof hs[k], 1, f);
            fwrite((uint8_t *)buf.contents + off, 1, hs[k].bytes, f);
            off += hs[k].bytes;
        }
        [buf release];
    }
}

bool fcb_texdata_restore(NvnTexture *t, const FcTexData *h, const void *data) {
    TexBackend *b = t->backend;
    if (!b || !b->tex || h->level >= b->tex.mipmapLevelCount || (b->tex.width >> h->level ? b->tex.width >> h->level : 1) != h->w ||
        (b->tex.height >> h->level ? b->tex.height >> h->level : 1) != h->h)
        return false;
    @autoreleasepool {
        id<MTLBuffer> buf = [g_mtl.dev newBufferWithBytes:data length:h->bytes options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [g_mtl.queue commandBuffer];
        id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
        [e copyFromBuffer:buf sourceOffset:0 sourceBytesPerRow:h->bpr sourceBytesPerImage:(uint64_t)h->bpr * h->h sourceSize:MTLSizeMake(h->w, h->h, h->d)
                toTexture:b->tex destinationSlice:h->slice destinationLevel:h->level destinationOrigin:MTLOriginMake(0, 0, 0)
                  options:plane_opt(b->tex.pixelFormat, (int)h->plane)];
        [e endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        [buf release];
    }
    return true;
}

// ================================================================== the replay's device, headless
void nx_shaders_init(void);
bool fcb_replay_init(void) {
    @autoreleasepool {
        g_mtl.dev = MTLCreateSystemDefaultDevice();
        if (!g_mtl.dev) { fprintf(stderr, "FATAL: no Metal device\n"); return false; }
        g_mtl.queue = [g_mtl.dev newCommandQueueWithMaxCommandBufferCount:64];
        mtl_builtin_library();
        extern void mtl_exec_init(void);
        mtl_exec_init();
        nx_shaders_init();
    }
    return true;
}
