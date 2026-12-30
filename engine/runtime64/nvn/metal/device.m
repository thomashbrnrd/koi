// Metal device, window, presentation and screenshots (the counterpart of nvn/vulkan/device.c), and the runtime's own
// shaders (present, clears), compiled from source at start: they are few and small.
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "mtl.h"
#include "../../front.h"
#include "../../front/clock.h"
#include "../output_scale.h"
#include "../redline.h"
#include "../../../hub/nxhost.h"

extern const char g_game_title[];  // (the window title, from the generated modules.c)
MtlG g_mtl;
static atomic_bool ui_ready;

// ================================================================== built-in shaders
// present: the game image into the window (vertex: a full-window triangle over the image's place; uv crop and the
// lower-left origin's flip from p). clear_*: a full-pass triangle writing a colour (as float / int / uint) and a depth.
static const char *BUILTIN_MSL = R"MSL(
#include <metal_stdlib>
using namespace metal;
struct PresentP { float flip, pad0, pad1, pad2; float4 crop; };
struct VOut { float4 pos [[position]]; float2 uv; };
vertex VOut present_vs(uint vid [[vertex_id]], constant PresentP &p [[buffer(0)]]) {
    float2 t = float2((vid << 1) & 2, vid & 2);
    VOut o;
    o.pos = float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
    float2 uv = t;
    if (p.flip != 0) uv.y = 1 - uv.y;
    o.uv = p.crop.xy + uv * p.crop.zw;
    return o;
}
fragment float4 present_fs(VOut i [[stage_in]], texture2d<float> tex [[texture(0)]], sampler s [[sampler(0)]]) {
    return float4(tex.sample(s, i.uv).rgb, 1);
}
// blit: a scaled / converting texture copy as a draw (Metal's blits don't scale): src rect uv0..uv1 over the pass
struct BlitP { float4 uv; float lod, pad0, pad1, pad2; };
struct BOut { float4 pos [[position]]; float2 uv; };
vertex BOut blit_vs(uint vid [[vertex_id]], constant BlitP &p [[buffer(0)]]) {
    float2 t = float2((vid << 1) & 2, vid & 2);
    BOut o;
    o.pos = float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
    o.uv = mix(p.uv.xy, p.uv.zw, t);
    return o;
}
fragment float4 blit_color_fs(BOut i [[stage_in]], texture2d<float> tex [[texture(0)]], sampler s [[sampler(0)]],
                              constant BlitP &p [[buffer(0)]]) {
    return tex.sample(s, i.uv, level(p.lod));
}
struct DOut { float d [[depth(any)]]; };
fragment DOut blit_depth_fs(BOut i [[stage_in]], depth2d<float> tex [[texture(0)]], sampler s [[sampler(0)]],
                            constant BlitP &p [[buffer(0)]]) {
    DOut o;
    o.d = tex.sample(s, i.uv, level(p.lod));
    return o;
}
struct ClearP { float4 color; float depth; };
struct COut { float4 pos [[position]]; };
vertex COut clear_vs(uint vid [[vertex_id]], constant ClearP &p [[buffer(0)]]) {
    float2 t = float2((vid << 1) & 2, vid & 2);
    COut o;
    o.pos = float4(t * float2(2, -2) + float2(-1, 1), p.depth, 1);
    return o;
}
// what a cube's six faces hold (exec.m gather_begin)
struct GatherP { uint2 at; uint level, pad; uint face[8]; };
struct GOut { float4 c0 [[color(0)]], c1 [[color(1)]], c2 [[color(2)]], c3 [[color(3)]], c4 [[color(4)]], c5 [[color(5)]]; };
fragment GOut cube_load_fs(COut x [[stage_in]], constant GatherP &p [[buffer(0)]], texturecube<float> t [[texture(0)]]) {
    uint2 c = uint2(x.pos.xy) - p.at;
    return {t.read(c, p.face[0], p.level), t.read(c, p.face[1], p.level), t.read(c, p.face[2], p.level),
            t.read(c, p.face[3], p.level), t.read(c, p.face[4], p.level), t.read(c, p.face[5], p.level)};
}
)MSL"
;

static id<MTLLibrary> builtin_lib;
id<MTLLibrary> mtl_builtin_library(void) {
    if (builtin_lib) return builtin_lib;
    NSMutableString *src = [NSMutableString stringWithUTF8String:BUILTIN_MSL];
    // clears: a fragment function per target index (0-7) and kind (f float, i int, u uint)
    static const char *kinds[3][2] = {{"f", "float4"}, {"i", "int4"}, {"u", "uint4"}};
    for (int k = 0; k < 3; k++)
        for (int i = 0; i < 8; i++)
            [src appendFormat:@"struct CO_%s%d { %s c [[color(%d)]]; };\n"
                               "fragment CO_%s%d clear_%s%d(COut x [[stage_in]], constant ClearP &p [[buffer(0)]]) "
                               "{ CO_%s%d o; o.c = %s(p.color); return o; }\n",
                              kinds[k][0], i, kinds[k][1], i, kinds[k][0], i, kinds[k][0], i, kinds[k][0], i,
                              k == 0 ? "float4" : k == 1 ? "as_type<int4>" : "as_type<uint4>"];
    [src appendString:@"fragment void clear_none(COut x [[stage_in]]) {}\n"];
    NSError *err = nil;
    MTLCompileOptions *o = [[MTLCompileOptions alloc] init];
    builtin_lib = [g_mtl.dev newLibraryWithSource:src options:o error:&err];
    [o release];
    if (!builtin_lib) FATAL("built-in shaders: %s\n", err ? [[err localizedDescription] UTF8String] : "?");
    return builtin_lib;
}

static id<MTLRenderPipelineState> present_pipe(MTLPixelFormat fmt) {
    static struct { MTLPixelFormat f; id<MTLRenderPipelineState> p; } cache[4];
    for (int i = 0; i < 4; i++) if (cache[i].p && cache[i].f == fmt) return cache[i].p;
    MTLRenderPipelineDescriptor *d = [[MTLRenderPipelineDescriptor alloc] init];
    id<MTLFunction> vs = [mtl_builtin_library() newFunctionWithName:@"present_vs"];
    id<MTLFunction> fs = [mtl_builtin_library() newFunctionWithName:@"present_fs"];
    d.vertexFunction = vs;
    d.fragmentFunction = fs;
    d.colorAttachments[0].pixelFormat = fmt;
    NSError *err = nil;
    id<MTLRenderPipelineState> p = [g_mtl.dev newRenderPipelineStateWithDescriptor:d error:&err];
    if (!p) FATAL("present pipeline: %s\n", [[err localizedDescription] UTF8String]);
    [vs release];
    [fs release];
    [d release];
    for (int i = 0; i < 4; i++) if (!cache[i].p) { cache[i].f = fmt; cache[i].p = p; break; }
    return p;
}

// F10's border (feedback.c feedback_flash): a 12-pixel frame round the game image, blended over it
static void draw_flash(id<MTLRenderCommandEncoder> e, MTLPixelFormat fmt, float vx, float vy, float vw, float vh, int pw, int ph) {
    extern bool feedback_flash(float rgba[4]);
    float c[8] = {0};
    if (!feedback_flash(c)) return;
    static struct { MTLPixelFormat f; id<MTLRenderPipelineState> p; } cache;
    if (!cache.p || cache.f != fmt) {
        MTLRenderPipelineDescriptor *d = [[MTLRenderPipelineDescriptor alloc] init];
        id<MTLFunction> vs = [mtl_builtin_library() newFunctionWithName:@"clear_vs"];
        id<MTLFunction> fs = [mtl_builtin_library() newFunctionWithName:@"clear_f0"];
        d.vertexFunction = vs;
        d.fragmentFunction = fs;
        d.colorAttachments[0].pixelFormat = fmt;
        d.colorAttachments[0].blendingEnabled = YES;
        d.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
        d.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        NSError *err = nil;
        [cache.p release];
        cache.p = [g_mtl.dev newRenderPipelineStateWithDescriptor:d error:&err];
        cache.f = fmt;
        [vs release];
        [fs release];
        [d release];
        if (!cache.p) return;
    }
    [e setRenderPipelineState:cache.p];
    [e setViewport:(MTLViewport){0, 0, pw, ph, 0, 1}];
    [e setFragmentBytes:c length:32 atIndex:0];
    [e setVertexBytes:c length:32 atIndex:0];
    int x0 = (int)vx, y0 = (int)vy, x1 = (int)(vx + vw), y1 = (int)(vy + vh), k = 12;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > pw) x1 = pw;
    if (y1 > ph) y1 = ph;
    if (x1 - x0 <= 2 * k || y1 - y0 <= 2 * k) return;
    MTLScissorRect r[4] = {{x0, y0, x1 - x0, k}, {x0, y1 - k, x1 - x0, k}, {x0, y0 + k, k, y1 - y0 - 2 * k},
                           {x1 - k, y0 + k, k, y1 - y0 - 2 * k}};
    for (int i = 0; i < 4; i++) {
        [e setScissorRect:r[i]];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    }
}

// The bytes the game wrote (sRGB images read through a linear view: no decode), as metal.m and the Vulkan backend do
static id<MTLTexture> raw_view(TexBackend *b) {
    MTLPixelFormat f = b->format == MTLPixelFormatRGBA8Unorm_sRGB ? MTLPixelFormatRGBA8Unorm
                     : b->format == MTLPixelFormatBGRA8Unorm_sRGB ? MTLPixelFormatBGRA8Unorm : b->format;
    if (f == b->format && b->base_type == MTLTextureType2D) return b->tex;
    static struct { TexBackend *b; id<MTLTexture> t, v; } cache[8];
    static int rr;
    for (int i = 0; i < 8; i++) if (cache[i].b == b && cache[i].t == b->tex) return cache[i].v;
    id<MTLTexture> v = [b->tex newTextureViewWithPixelFormat:f textureType:MTLTextureType2D levels:NSMakeRange(0, 1) slices:NSMakeRange(0, 1)];
    int k = rr++ & 7;
    [cache[k].v release];
    cache[k].b = b; cache[k].t = b->tex; cache[k].v = v;
    return v;
}

static void draw_image(id<MTLRenderCommandEncoder> e, TexBackend *b, MTLPixelFormat target, float vx, float vy, float vw, float vh,
                       const float p[8]) {
    [e setRenderPipelineState:present_pipe(target)];
    [e setViewport:(MTLViewport){vx, vy, vw, vh, 0, 1}];
    [e setVertexBytes:p length:32 atIndex:0];
    [e setFragmentTexture:raw_view(b) atIndex:0];
    [e setFragmentSamplerState:mtl_default_sampler(true) atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
}

// ================================================================== screenshots
void mtl_save_bgra(const char *path, const uint8_t *rgba, uint32_t w, uint32_t h) {
    front_save_image(path, rgba, w, h);
}

static float g_shot_crop[4] = {0, 0, 1, 1};
bool renderer_origin_lower_left(void);
// The game image (what the window shows of it: the widescreen crop) as an RGBA8 BMP: drawn into a texture the
// size of the image, read back.
void mtl_save_texture(TexBackend *b, const char *path) {
    if (b && b->base_type == MTLTextureType3D) return;  // (no 2D view of one)
    if (!b || !b->tex || b->is_depth || b->samples > 1) return;
    uint32_t w = (uint32_t)(b->width * g_shot_crop[2]), h = (uint32_t)(b->height * g_shot_crop[3]);
    if (!w || !h) return;
    @autoreleasepool {
        mtl_clear_flush(b);
        mtl_end_encoders();
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:w height:h
                                                                                mipmapped:NO];
        d.usage = MTLTextureUsageRenderTarget;
        d.storageMode = MTLStorageModeShared;
        id<MTLTexture> img = [g_mtl.dev newTextureWithDescriptor:d];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = img;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e = [mtl_cmd() renderCommandEncoderWithDescriptor:rp];
        float p[8] = {renderer_origin_lower_left() && !strstr(path, "window") ? 1.0f : 0.0f, 0, 0, 0, g_shot_crop[0], g_shot_crop[1],
                      g_shot_crop[2], g_shot_crop[3]};
        draw_image(e, b, MTLPixelFormatRGBA8Unorm, 0, 0, w, h, p);
        [e endEncoding];
        mtl_submit();
        mtl_wait_seq(mtl_pending_seq() - 1);
        uint8_t *px = malloc((size_t)w * h * 4);
        [img getBytes:px bytesPerRow:w * 4 fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
        for (uint64_t i = 0; i < (uint64_t)w * h; i++) px[i * 4 + 3] = 255;
        mtl_save_bgra(path, px, w, h);
        free(px);
        [img release];
    }
}
void renderer_save_texture_tex(TexBackend *b, const char *path) { mtl_save_texture(b, path); }

// ================================================================== game presentation
static uint64_t frames, total_frames, g_frame_counter;
uint64_t renderer_present_count(void) { return total_frames; }
void mtl_set_frame_counts(uint64_t presents) { total_frames = g_frame_counter = presents; }
uint64_t mtl_frame_counter(void) { return g_frame_counter; }
static double last_fps_time;
static NvnTexture *g_last_presented;
bool g_debug_frame;
extern volatile int g_debug_frame_request;  // (las_compat.c; F9 in input64.c)

void backend_present(NvnTexture *t);
void backend_represent(void) {
    if (g_last_presented) backend_present(g_last_presented);
    else SDL_Delay(16);
}

// ---- the thumbnail ring (feedback.c): every 6th frame the game image drawn small into a half-float texture, read
// back a few frames later (no waiting); NaN / Inf and one-colour frames are anomalies
#define THUMB_W 192
#define THUMB_H 108
static struct { id<MTLTexture> tex; uint64_t frame, seq; bool pending; } thumbs[4];
static void thumbs_collect(void) {
    extern void feedback_thumb(uint64_t frame, const uint8_t *rgba, uint32_t w, uint32_t h);
    static _Float16 px[THUMB_W * THUMB_H * 4];
    static uint8_t out[THUMB_W * THUMB_H * 4];
    for (int k = 0; k < 4; k++) {
        if (!thumbs[k].pending || mtl_completed_seq() < thumbs[k].seq) continue;
        thumbs[k].pending = false;
        [thumbs[k].tex getBytes:px bytesPerRow:THUMB_W * 8 fromRegion:MTLRegionMake2D(0, 0, THUMB_W, THUMB_H) mipmapLevel:0];
        int bad = 0, lo[3] = {255, 255, 255}, hi[3] = {0, 0, 0};
        for (int i = 0; i < THUMB_W * THUMB_H; i++) {
            for (int c = 0; c < 3; c++) {
                float v = (float)px[i * 4 + c];
                if (v != v || v > 65000.0f || v < -65000.0f) { bad++; v = 0; }
                int q = (int)lroundf(fminf(fmaxf(v, 0.0f), 1.0f) * 255.0f);
                out[i * 4 + c] = (uint8_t)q;
                if (q < lo[c]) lo[c] = q;
                if (q > hi[c]) hi[c] = q;
            }
            out[i * 4 + 3] = 255;
        }
        if (bad) redline("NaN / Inf in the game image", "%d thumbnail values at frame %llu", bad, (unsigned long long)thumbs[k].frame);
        // (one-colour frames are not reported: loading screens are black)
        feedback_thumb(thumbs[k].frame, out, THUMB_W, THUMB_H);
    }
}
static void thumbs_encode(TexBackend *b, uint64_t frame) {
    static int off = -1;
    if (off < 0) off = getenv("NX_NO_THUMBS") != NULL;
    if (off) return;
    thumbs_collect();
    if (frame % 6 || !b || !b->tex || b->is_depth || b->samples > 1) return;
    int k = 0;
    while (k < 4 && thumbs[k].pending) k++;
    if (k == 4) return;
    if (!thumbs[k].tex) {
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:THUMB_W
                                                                                height:THUMB_H mipmapped:NO];
        d.usage = MTLTextureUsageRenderTarget;
        d.storageMode = MTLStorageModeShared;
        thumbs[k].tex = [g_mtl.dev newTextureWithDescriptor:d];
        if (!thumbs[k].tex) return;
    }
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = thumbs[k].tex;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e = [mtl_cmd() renderCommandEncoderWithDescriptor:rp];
    float p[8] = {renderer_origin_lower_left() ? 1.0f : 0.0f, 0, 0, 0, 0, 0, 1, 1};
    draw_image(e, b, MTLPixelFormatRGBA16Float, 0, 0, THUMB_W, THUMB_H, p);
    [e endEncoding];
    thumbs[k].frame = frame;
    thumbs[k].seq = mtl_pending_seq();
    thumbs[k].pending = true;
}

void backend_present(NvnTexture *t) {
    if (g_fc_on) fc_end(t);  // (F10's frame capture: this is its frame, finished)
    @autoreleasepool {
        g_last_presented = t;
        TexBackend *b = mtl_tex(t, true);
        b->presented = true;
        mtl_clear_flush(b);
        mtl_end_encoders();
        thumbs_encode(b, total_frames + 1);
        int pw = 0, ph = 0;
        front_drawable_size(&pw, &ph);
        if (pw > 0 && ph > 0 && (g_mtl.layer.drawableSize.width != pw || g_mtl.layer.drawableSize.height != ph))
            g_mtl.layer.drawableSize = CGSizeMake(pw, ph);
        id<CAMetalDrawable> drawable = pw > 0 && ph > 0 ? [g_mtl.layer nextDrawable] : nil;
        id<MTLTexture> image = g_mtl.layer ? drawable.texture : (id<MTLTexture>)front_shared_image(g_mtl.dev, pw, ph);
        if (image) {
            double dw = pw, dh = ph;
            // render scale + placement in the window (nvn/output_scale.c); no GPU timer here (-1): dynamic resolution
            // goes by the frame time
            OutScale os;
            output_scale(dw, dh, false, SDL_GetTicksNS() / 1e9, -1, &os);
            renderer_set_scale((float)os.sx, (float)os.sy);
            float crop[4] = {0, 0, 1, 1};
            memcpy(g_shot_crop, crop, sizeof crop);
            extern float g_present_rect[4], g_present_crop[4];  // (input64.c maps the mouse onto the touch screen with it)
            g_present_rect[0] = (float)os.vx; g_present_rect[1] = (float)os.vy;
            g_present_rect[2] = (float)os.vw; g_present_rect[3] = (float)os.vh;
            memcpy(g_present_crop, crop, sizeof crop);
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = image;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> e = [mtl_cmd() renderCommandEncoderWithDescriptor:rp];
            float p[8] = {renderer_origin_lower_left() ? 1.0f : 0.0f, 0, 0, 0, crop[0], crop[1], crop[2], crop[3]};
            draw_image(e, b, image.pixelFormat, (float)os.vx, (float)os.vy, (float)os.vw, (float)os.vh, p);
            draw_flash(e, image.pixelFormat, (float)os.vx, (float)os.vy, (float)os.vw, (float)os.vh, pw, ph);
            [e endEncoding];
            if (!drawable) [mtl_cmd() addCompletedHandler:^(id<MTLCommandBuffer> done) { front_shared_show(image); }];
            mtl_frame_present(drawable);
        } else {
            mtl_submit();
        }
    }
    extern void feedback_hold(uint64_t frame);
    feedback_hold(total_frames);  // (after an F10: paused on the captured frame while the player marks it)
    frames++;
    total_frames++;
    g_frame_counter++;
    {   // NX_FRAMES=<file>: the time of each present
        static FILE *ff; static int init;
        if (!init) { init = 1; const char *e = getenv("NX_FRAMES"); if (e) ff = fopen(e, "w"); }
        if (ff) { fprintf(ff, "%llu\t%.6f\n", (unsigned long long)total_frames, SDL_GetTicksNS() / 1e9); if (total_frames % 60 == 0) fflush(ff); }
    }
    extern void mtl_pace_frame(void);
    mtl_pace_frame();  // (exec.m: the game's 30 fps mode when frames don't fit 60)
    extern void input_frame(uint64_t frame);
    input_frame(total_frames);
    static long debug_at = -1;
    if (debug_at < 0) { const char *e = getenv("NX_DEBUG_FRAME"); debug_at = e ? atol(e) : 0; }
    if (g_debug_frame_request) { g_debug_frame_request = 0; debug_at = (long)total_frames + 1; }
    g_debug_frame = debug_at && total_frames == (uint64_t)debug_at;
    if (g_debug_frame) LOG("===== debug frame %llu =====\n", (unsigned long long)total_frames);
    TexBackend *b = t->backend;
    {   // F10: the player's problem snapshot (feedback.c, nx.py play)
        extern const char *feedback_shot_path(uint64_t frame);
        const char *fp = feedback_shot_path(total_frames);
        if (fp) mtl_save_texture(b, fp);
        if (fp && !getenv("NX_NO_FRAME_CAPTURE")) {  // the next frame, captured whole: snap_<n>/frame/
            extern const char *feedback_frame_dir(void);
            fc_begin(feedback_frame_dir());
        }
    }
    {   // NX_SHOT_AT=<frame>,<frame>,... (ascending): the game image at those frames -> build/frames/frame_N.png
        static const char *next;
        static int init;
        if (!init) { init = 1; next = getenv("NX_SHOT_AT"); if (next) { mkdir("build", 0755); mkdir("build/frames", 0755); } }
        while (next && *next) {
            long at = strtol(next, (char **)&next, 10);
            if ((long)total_frames < at) { while (next > getenv("NX_SHOT_AT") && next[-1] != ',') next--; break; }
            if ((long)total_frames == at) {
                char path[256];
                snprintf(path, sizeof path, "build/frames/frame_%05llu.png", (unsigned long long)total_frames);
                mtl_save_texture(b, path);
            }
            if (*next == ',') next++;
        }
    }
    {   // NX_CTL_DIR (nx.py run --live / ctl): the agent's shot request, status and quit (ctl64.c)
        extern const char *ctl_present(uint64_t frame);
        const char *cp = ctl_present(total_frames);
        if (cp) mtl_save_texture(b, cp);
    }
    double now = SDL_GetTicks() / 1000.0;
    static double fps_iv = -1, prev_present, max_gap;
    if (fps_iv < 0) fps_iv = getenv("NX_FPS_INTERVAL") ? atof(getenv("NX_FPS_INTERVAL")) : 2.0;
    if (prev_present > 0 && now - prev_present > max_gap) max_gap = now - prev_present;
    prev_present = now;
    if (now - last_fps_time >= fps_iv) {
        if (last_fps_time > 0)
            LOG("[mtl] t=%.1f frame %llu %.1f fps max %.0fms (%s)\n", now, (unsigned long long)total_frames,
                frames / (now - last_fps_time), max_gap * 1000.0, renderer_stats());
        max_gap = 0;
        frames = 0;
        last_fps_time = now;
    }
}

// ================================================================== UI thread
void mtl_exec_init(void);

static void quick_exit_handler(void) {  // exit() from any thread: let the GPU finish, then end without teardown
    if (g_mtl.queue) {
        id<MTLCommandBuffer> cb = [g_mtl.queue commandBuffer];
        [cb commit];
        [cb waitUntilCompleted];
    }
    fflush(stdout);
    fflush(stderr);
    plat_terminate();
}

void ui_window_init(void) {  // (the window and its layer: the front end's, front.h)
    if (g_mtl.dev) return;
    atexit(quick_exit_handler);
    front_init();
    g_mtl.dev = MTLCreateSystemDefaultDevice();
    if (!g_mtl.dev) FATAL("no Metal device\n");
    g_mtl.queue = [g_mtl.dev newCommandQueueWithMaxCommandBufferCount:64];
    g_mtl.layer = (CAMetalLayer *)front_metal_layer();
    g_mtl.layer.device = g_mtl.dev;
    g_mtl.layer.pixelFormat = MTLPixelFormatBGRA8Unorm;  // (scanout shows the bytes the game wrote, as on Vulkan)
    g_mtl.layer.framebufferOnly = YES;
    g_mtl.layer.maximumDrawableCount = 3;
#if TARGET_OS_OSX  // (App Nap: without the keyboard focus for 30 s, macOS makes every sleep up to 40 ms late: 35 fps)
    if (!getenv("NX_APP_NAP"))
        [[[NSProcessInfo processInfo] beginActivityWithOptions:NSActivityUserInitiated | NSActivityLatencyCritical reason:@"game"] retain];
#endif
    // (the game paces itself: vi64.c's emulated 60 Hz vsync; waiting for the display too would add its latency)
#if TARGET_OS_OSX  // (iOS: the layer always syncs to the display)
    g_mtl.layer.displaySyncEnabled = getenv("NX_MTL_VSYNC") ? YES : NO;
#endif
    LOG("[mtl] %s, unified memory %d, max buffer %llu MB\n", [[g_mtl.dev name] UTF8String], (int)g_mtl.dev.hasUnifiedMemory,
        (unsigned long long)(g_mtl.dev.maxBufferLength >> 20));
    mtl_builtin_library();
    mtl_exec_init();
    nx_shaders_init();
}

void backend_init(void) {
    while (!atomic_load(&ui_ready)) SDL_Delay(1);
}

void backend_reset(void) {  // (in-place reboot; main thread, guest threads stopped)
    if (!g_mtl.dev) return;
    mtl_submit();
    mtl_wait_seq(mtl_pending_seq() - 1);
    extern void mtl_textures_reset(void);
    extern void mtl_exec_reset(void);
    mtl_textures_reset();
    mtl_exec_reset();
    g_last_presented = NULL;
}
void backend_guest_memory_reset(void) {}
void backend_clear_window(void) {}

int ui_run(void) {  // (main thread: the front end's event loop, front.h front_run)
    ui_window_init();
    atomic_store(&ui_ready, true);
    return front_run();
}
