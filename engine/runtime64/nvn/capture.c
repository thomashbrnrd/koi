// A frame captured whole for an offline replay, the part every backend shares (capture.h has the files and the
// flow): the records as they run, the guest pages they read, the host objects they point at, the files, and the
// replay process that runs them again. The GPU API's side - texture state, render target contents, a device
// without a window - is the backend's (fcb_*: nvn/metal/capture.m, nvn/vulkan/capture.c).
#include <stdlib.h>
#include <string.h>

#include "capture.h"
#include "las_compat.h"
#include "renderer.h"
#include "../os.h"

#ifdef _WIN32  // (mem.bin passes 2 GB)
#define fseek64 _fseeki64
#define ftell64 _ftelli64
#else
#define fseek64 fseeko
#define ftell64 ftello
#endif

int g_fc_on, g_fc_replay;
static char fc_dir[1100];
static bool fc_dir_set;
const char *fc_out_dir(void) { return fc_dir_set ? fc_dir : NULL; }

typedef struct { uint8_t *p; size_t n, cap; } Buf;
static void buf_put(Buf *b, const void *d, size_t n) {
    if (b->n + n > b->cap) {
        b->cap = b->cap ? b->cap * 2 : 1 << 20;
        while (b->cap < b->n + n) b->cap *= 2;
        b->p = realloc(b->p, b->cap);
    }
    memcpy(b->p + b->n, d, n);
    b->n += n;
}
static void buf_free(Buf *b) { free(b->p); memset(b, 0, sizeof *b); }

// The record layouts with texture pointers (as the executors read them)
typedef struct { uint64_t tex; NvnTextureView view; uint8_t has_view; int32_t region[6]; } TexRefRec;
typedef struct { uint64_t tex[8]; NvnTextureView views[8]; uint8_t has_view[8]; uint64_t depth; NvnTextureView dview; uint8_t has_dview; } RtRec;

// ================================================================== id -> pointer maps (open addressing)
typedef struct { uint64_t k; uint64_t v; } Ent;
typedef struct { Ent *e; uint32_t cap, n; } Map;
static uint64_t *map_slot(Map *m, uint64_t k, bool add) {
    if (add && (m->n + 1) * 2 > m->cap) {
        Map o = *m;
        m->cap = o.cap ? o.cap * 2 : 4096;
        m->e = calloc(m->cap, sizeof *m->e);
        m->n = 0;
        for (uint32_t i = 0; i < o.cap; i++) if (o.e[i].k) *map_slot(m, o.e[i].k, true) = o.e[i].v;
        free(o.e);
    }
    if (!m->cap) return NULL;
    uint32_t i = (uint32_t)((k * 0x9E3779B97F4A7C15ull) >> 32) & (m->cap - 1);
    for (;; i = (i + 1) & (m->cap - 1)) {
        if (m->e[i].k == k) return &m->e[i].v;
        if (!m->e[i].k) {
            if (!add) return NULL;
            m->e[i].k = k;
            m->n++;
            return &m->e[i].v;
        }
    }
}
static void map_free(Map *m) { free(m->e); memset(m, 0, sizeof *m); }

// ================================================================== guest pages
#define PG_SHIFT 12
#define PG (1ull << PG_SHIFT)
#define CHUNK_PAGES 16384
static Map pages;              // page -> index + 1 into the copies (capture) / 1 (replay: captured)
static uint8_t **pchunk;
static uint32_t npages, npchunks;
static uint64_t fc_uncaptured, fc_uncaptured_first;

// (replay) Guest memory backed as it is first needed, in 4 MB pieces (the backends import the heap for the GPU in
// pieces that size, aligned the same: exec.c GCHUNK, Metal's heap buffers): what the capture did not see reads zero.
// Windows charges committed memory to the page file - the whole window (5 GB) could be refused - elsewhere it is all
// backed at the start.
#define COMMIT_SHIFT 22
static Map committed;  // (replay) 4 MB piece + 1 -> backed
static void replay_commit(uint64_t addr, uint64_t size) {
#ifdef _WIN32
    for (uint64_t c = addr >> COMMIT_SHIFT; c <= (addr + size - 1) >> COMMIT_SHIFT; c++) {
        uint64_t *v = map_slot(&committed, c + 1, true);
        if (*v) continue;
        *v = 1;
        uint64_t a = c << COMMIT_SHIFT, e = a + (1ull << COMMIT_SHIFT);
        if (a < GUEST_LO) a = GUEST_LO;
        if (e > GUEST_HI) e = GUEST_HI;
        os_commit(a, e - a);
    }
#else
    (void)addr, (void)size;
#endif
}

static int fc_cmp_double(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

static bool fc_benching;  // (NX_FRAME_BENCH: the pages are all there; no checks - not a cost of the translation)
volatile int g_prof_go;   // (the benchmark has begun: prof64.c's NX_PROF_START=bench starts sampling)
void fc_mem(uint64_t addr, uint64_t size) {
    if (fc_benching) return;
    if (!size || addr < GUEST_LO || addr + size > GUEST_HI || addr + size < addr) return;
    if (g_fc_replay) replay_commit(addr, size);
    for (uint64_t pg = addr >> PG_SHIFT; pg <= (addr + size - 1) >> PG_SHIFT; pg++) {
        if (g_fc_replay) {
            if (!map_slot(&pages, pg + 1, false) && !fc_uncaptured++) fc_uncaptured_first = pg << PG_SHIFT;
            continue;
        }
        uint64_t *v = map_slot(&pages, pg + 1, true);
        if (*v) continue;
        if (!os_readable(pg << PG_SHIFT, PG)) { *v = ~0ull; continue; }  // (not mapped: nothing to keep)
        if (npages / CHUNK_PAGES >= npchunks) {
            pchunk = realloc(pchunk, (npchunks + 1) * sizeof *pchunk);
            pchunk[npchunks++] = malloc(CHUNK_PAGES * PG);
        }
        memcpy(pchunk[npages / CHUNK_PAGES] + (npages % CHUNK_PAGES) * PG, (const void *)GP(pg << PG_SHIFT), PG);
        *v = ++npages;
    }
}

// ================================================================== objects
enum { OBJ_TEX = 1, OBJ_TPOOL, OBJ_SPOOL, OBJ_PROG, OBJ_USED };
typedef struct { uint32_t kind, size; uint64_t id; } ObjHdr;
static Buf objs, stream, state;
static Map seen;  // (capture) objects written
static uint32_t nrecords, nsubmits;

static bool first_sight(const void *p) {
    if (!p) return false;
    uint64_t *v = map_slot(&seen, (uint64_t)(uintptr_t)p, true);
    if (*v) return false;
    *v = 1;
    return true;
}
static void obj_put(uint32_t kind, const void *p, const void *a, size_t na, const void *b, size_t nb) {
    ObjHdr h = {kind, (uint32_t)(na + nb), (uint64_t)(uintptr_t)p};
    buf_put(&objs, &h, sizeof h);
    if (na) buf_put(&objs, a, na);
    if (nb) buf_put(&objs, b, nb);
}
void fc_tex_ref(NvnTexture *t) {
    if (!g_fc_on || !first_sight(t)) return;
    uint8_t c[256];
    size_t nc = fcb_tex_state_get(t, c, sizeof c);
    obj_put(OBJ_TEX, t, t, sizeof *t, c, nc);
}
// A pool's entries as the records see them: the game registers the frame's textures while it records, after the
// frame began - so a pool the frame starts with is written at the first submission's start, not before
static struct { NvnDescPool *p; bool textures; } pool_wait[8];
static int npool_wait;
static bool in_exec;
static void pool_write(NvnDescPool *p, bool textures) {
    struct { uint64_t addr; int32_t count, pad; } h = {p->addr, p->count, 0};
    size_t es = textures ? sizeof(NvnTexEntry) : sizeof(NvnSamplerDesc);
    obj_put(textures ? OBJ_TPOOL : OBJ_SPOOL, p, &h, sizeof h, p->entries, p->entries && p->count > 0 ? es * (size_t)p->count : 0);
    if (textures && p->entries)
        for (int i = 0; i < p->count; i++) fc_tex_ref(((NvnTexEntry *)p->entries)[i].tex);
}
void fc_pool_ref(NvnDescPool *p, bool textures) {
    if (!g_fc_on || !first_sight(p)) return;
    if (in_exec || npool_wait == 8) pool_write(p, textures);
    else pool_wait[npool_wait].p = p, pool_wait[npool_wait++].textures = textures;
}
void fc_submit_begin(void) {
    in_exec = true;
    for (int i = 0; i < npool_wait; i++) pool_write(pool_wait[i].p, pool_wait[i].textures);
    npool_wait = 0;
}
void fc_prog_code(const NvnProgram *np) {
    if (!np) return;
    for (int i = 0; i < 6; i++) {
        const NvnShaderStage *s = &np->stages[i];
        if (!(np->stage_mask & (1u << i)) || !s->code_addr) continue;
        fc_mem(s->code_addr, s->const_offset ? (uint64_t)s->const_offset + s->const_size : 0x10000);  // (what nx_code reads)
    }
}
static void prog_ref(const NvnProgram *np) {
    if (!np || !first_sight(np)) return;
    static uint8_t ctl[8][NVN_CONTROL_SIZE];  // (after the program: the stages' control sections, our copies)
    for (int i = 0; i < 8; i++)
        if (np->stages[i].control) memcpy(ctl[i], np->stages[i].control, NVN_CONTROL_SIZE);
        else memset(ctl[i], 0, NVN_CONTROL_SIZE);
    obj_put(OBJ_PROG, np, np, sizeof *np, ctl, sizeof ctl);
    fc_prog_code(np);
}

void fc_record(const CmdRec *r) {
    const uint8_t *x = r->extra;
    switch (r->op) {
    case CMD_FENCE_SYNC: case CMD_WAIT_SYNC: case CMD_SIGNAL_EVENT: case CMD_WAIT_EVENT: case CMD_REPORT_COUNTER: {
        CmdRec n = *r;  // (they talk to the CPU, which isn't there in the replay)
        n.op = CMD_BARRIER;
        n.size = sizeof n;
        buf_put(&stream, &n, sizeof n);
        nrecords++;
        return;
    }
    case CMD_BIND_PROGRAM: prog_ref((const NvnProgram *)(uintptr_t)r->x[0]); break;
    case CMD_SET_TEXTURE_POOL: fc_pool_ref((NvnDescPool *)(uintptr_t)r->x[0], true); break;
    case CMD_SET_SAMPLER_POOL: fc_pool_ref((NvnDescPool *)(uintptr_t)r->x[0], false); break;
    case CMD_SET_RENDER_TARGETS: {
        const RtRec *rt = (const RtRec *)x;
        for (int i = 0; i < 8 && i < (int)r->x[0]; i++) fc_tex_ref((NvnTexture *)(uintptr_t)rt->tex[i]);
        fc_tex_ref((NvnTexture *)(uintptr_t)rt->depth);
        break;
    }
    case CMD_CLEAR_TEXTURE: case CMD_COPY_BUFFER_TO_TEXTURE: case CMD_COPY_TEXTURE_TO_BUFFER:
        fc_tex_ref((NvnTexture *)(uintptr_t)((const TexRefRec *)x)->tex);
        break;
    case CMD_COPY_TEXTURE_TO_TEXTURE: case CMD_DOWNSAMPLE:
        fc_tex_ref((NvnTexture *)(uintptr_t)((const TexRefRec *)x)[0].tex);
        fc_tex_ref((NvnTexture *)(uintptr_t)((const TexRefRec *)x)[1].tex);
        if (r->op == CMD_COPY_TEXTURE_TO_TEXTURE && (r->x[6] & 0x20))  // (DLSS's motion vectors)
            fc_tex_ref((NvnTexture *)(uintptr_t)((const TexRefRec *)x)[2].tex);
        if (r->op == CMD_COPY_TEXTURE_TO_TEXTURE && (r->x[6] & 0x40))  // (and depth)
            fc_tex_ref((NvnTexture *)(uintptr_t)((const TexRefRec *)x)[3].tex);
        break;
    default: break;
    }
    buf_put(&stream, r, r->size);
    nrecords++;
}
void fc_submit_end(void) {
    CmdRec e;
    memset(&e, 0, sizeof e);
    e.op = CMD_END;
    e.size = sizeof e;
    buf_put(&stream, &e, sizeof e);
    nsubmits++;
    in_exec = false;
}

// ================================================================== render targets before the frame
// A texture the GPU owns, at its first use in the frame: copied whole by the backend (ahead of this frame's own work,
// which hasn't written it yet). Kept if what it held is read.
typedef struct { NvnTexture *t; void *copy; bool keep; } Pre;
static Pre *pres;
static int npres, cap_pres;
static Map pre_of;  // texture -> index + 1
static Map used;    // textures the frame used

static Pre *pre_find(NvnTexture *t) {
    uint64_t *v = map_slot(&pre_of, (uint64_t)(uintptr_t)t, false);
    return v ? &pres[*v - 1] : NULL;
}
void fc_tex_loaded(NvnTexture *t) {
    if (!g_fc_on || !t) return;
    Pre *p = pre_find(t);
    if (p) p->keep = true;
}
void fc_tex_use(NvnTexture *t, bool for_render, bool gpu_owned) {
    if (!t) return;
    if (g_fc_replay) {  // (the CPU's texels it uploads: memory backed, and counted when the capture didn't see them)
        fc_tex_seen(t, for_render, gpu_owned);
        if (!for_render && !gpu_owned && t->addr && t->layout.fmt && t->target != 10 && tegra_total_size(&t->layout) < (1ull << 30))
            fc_mem(t->addr, tegra_total_size(&t->layout));
        return;
    }
    if (!g_fc_on) return;
    fc_tex_ref(t);
    uint64_t *u = map_slot(&used, (uint64_t)(uintptr_t)t, true);
    bool first = !*u;
    *u = 1;
    if (first && getenv("NX_LOG_FC_PRE"))  // (debug) each texture's first use in the captured frame
        LOG("[frame] first use %ux%u fmt %#x target %u: %s, %s\n", t->width, t->height, t->format, t->target,
            for_render ? "written" : "read", gpu_owned ? "GPU's (copied)" : "CPU's");
    if (first && gpu_owned) {
        void *c = fcb_pre_copy(t);
        if (c) {
            if (npres == cap_pres) { cap_pres = cap_pres ? cap_pres * 2 : 64; pres = realloc(pres, cap_pres * sizeof *pres); }
            pres[npres] = (Pre){t, c, false};
            *map_slot(&pre_of, (uint64_t)(uintptr_t)t, true) = (uint64_t)++npres;
        }
    }
    if (!for_render) {
        Pre *p = pre_find(t);
        if (p) p->keep = true;
        if (!gpu_owned && t->addr && t->layout.fmt && t->target != 10) {  // (the CPU's texels: uploaded from here)
            uint64_t total = tegra_total_size(&t->layout);
            if (total < (1ull << 30)) fc_mem(t->addr, total);
        }
    }
}

// ================================================================== the capture
uint64_t renderer_present_count(void);
static uint64_t cap_presents;

static FILE *open_out(const char *name, const char *mode) {
    char path[1300];
    snprintf(path, sizeof path, "%s/%s", fc_dir, name);
    return fopen(path, mode);
}
static void write_out(const char *name, const void *p, size_t n) {
    FILE *f = open_out(name, "wb");
    if (!f) { LOG("[frame] cannot write %s/%s\n", fc_dir, name); return; }
    if (n) fwrite(p, 1, n, f);
    fclose(f);
}
static int page_cmp(const void *a, const void *b) {
    uint64_t x = ((const Ent *)a)->k, y = ((const Ent *)b)->k;
    return x < y ? -1 : x > y;
}

// The live capture leaves the pass images out unless asked (NX_FRAME_PASS_IMAGES=1): a frame has a hundred passes or
// more, and `nx.py frame` makes the same images from the capture when they are wanted
bool fc_pass_images(void) {
    static int live = -1;
    if (live < 0) live = getenv("NX_FRAME_PASS_IMAGES") && *getenv("NX_FRAME_PASS_IMAGES") != '0';
    return g_fc_replay || live;
}

FILE *fc_table_open(const char *name) {
    const char *d = fc_out_dir();
    if (!d) return NULL;
    char path[1300];
    if (fc_pass_images()) {
        snprintf(path, sizeof path, "%s/passes", d);
        os_dir_make(path);
    }
    snprintf(path, sizeof path, "%s/%s", d, name);
    FILE *f = fopen(path, "w");
    if (!f) return NULL;
    if (!strcmp(name, "draws.tsv"))
        fprintf(f, "draw\tpass\tstatus\treason\tvs\tfs\tmode\tcount\tinst\ttargets\tdepth\tblend(i:src/dst/op,srcA/dstA/opA)\twmask\t"
                   "depth(test/write/func/stencil)\tstencil(ref/func/wmask)\traster(cull/front/fill/offset)\tblend_on\tviewport\tscissor\t"
                   "vs_tex\tfs_tex\n");
    else if (!strcmp(name, "passes.tsv"))
        fprintf(f, "pass\tsize\tsamples\tdraws\tran\tended_by\tattachments(name:format:load/store)\n");
    return f;
}

void fc_begin(const char *dir) {
    if (g_fc_on || g_fc_replay) return;
    snprintf(fc_dir, sizeof fc_dir, "%s", dir);
    os_dir_make(fc_dir);
    fc_dir_set = true;
    g_fc_on = 1;
    cap_presents = renderer_present_count();
    nrecords = nsubmits = 0;
    fcb_frame_begin();
    static uint8_t stbuf[1 << 20];
    size_t n = fcb_state_save(stbuf, sizeof stbuf);
    buf_put(&state, stbuf, n);
    LOG("[frame] capturing frame %llu into %s\n", (unsigned long long)cap_presents + 1, dir);
}

void fc_end(NvnTexture *presented) {
    if (!g_fc_on) return;
    uint64_t t0 = os_host_now_ns();
    fc_tex_ref(presented);
    char path[1300];
    snprintf(path, sizeof path, "%s/final.bmp", fc_dir);
    fcb_save_texture(presented, path);
    fcb_frame_end();
    renderer_flush();
    {   // (debug) NX_FRAME_CAPTURE_LATE=1: the memory the frame read as it is once the GPU has done it (not as the frame
        // was translated) - a replay of that shows what the GPU read in place; the pages that changed in between logged
        static int late = -1;
        if (late < 0) late = getenv("NX_FRAME_CAPTURE_LATE") != NULL;
        if (late) {
            extern void renderer_sync(void);
            renderer_sync();
            uint64_t run_lo = 0, run_hi = 0, nchanged = 0;
            int nlog = 0;
            Ent *e = malloc((size_t)pages.n * sizeof *e + 1);
            uint32_t ne = 0;
            for (uint32_t i = 0; i < pages.cap; i++) if (pages.e[i].k && pages.e[i].v != ~0ull) e[ne++] = pages.e[i];
            qsort(e, ne, sizeof *e, page_cmp);
            for (uint32_t i = 0; i <= ne; i++) {
                bool ch = false;
                uint64_t a = 0;
                if (i < ne) {
                    a = (e[i].k - 1) << PG_SHIFT;
                    uint8_t *cp = pchunk[(e[i].v - 1) / CHUNK_PAGES] + ((e[i].v - 1) % CHUNK_PAGES) * PG;
                    ch = memcmp(cp, (const void *)GP(a), PG) != 0;
                    if (ch) { memcpy(cp, (const void *)GP(a), PG); nchanged++; }
                }
                if (ch && run_hi == a) { run_hi = a + PG; continue; }
                if (run_hi && nlog++ < 64)
                    LOG("[frame] changed after its translation: %llx..%llx\n", (unsigned long long)run_lo, (unsigned long long)run_hi);
                run_lo = a, run_hi = ch ? a + PG : 0;
            }
            free(e);
            LOG("[frame] late capture: %llu of %u pages changed after the frame was translated\n", (unsigned long long)nchanged, ne);
        }
    }
    for (int i = 0; i < npool_wait; i++) pool_write(pool_wait[i].p, pool_wait[i].textures);
    npool_wait = 0;
    g_fc_on = 0;
    // which textures the frame used (the replay makes those again, with their state)
    for (uint32_t i = 0; i < used.cap; i++) if (used.e[i].k) obj_put(OBJ_USED, (void *)(uintptr_t)used.e[i].k, NULL, 0, NULL, 0);
    write_out("objects.bin", objs.p, objs.n);
    write_out("stream.bin", stream.p, stream.n);
    write_out("state.bin", state.p, state.n);
    FILE *f = open_out("mem.bin", "wb");
    uint64_t mem_bytes = 0;
    if (f) {  // (runs of pages: address, length, bytes)
        Ent *e = malloc((size_t)pages.n * sizeof *e + 1);
        uint32_t ne = 0;
        for (uint32_t i = 0; i < pages.cap; i++) if (pages.e[i].k && pages.e[i].v != ~0ull) e[ne++] = pages.e[i];
        qsort(e, ne, sizeof *e, page_cmp);
        for (uint32_t i = 0; i < ne;) {
            uint32_t j = i + 1;
            while (j < ne && e[j].k == e[j - 1].k + 1) j++;
            uint64_t hdr[2] = {(e[i].k - 1) << PG_SHIFT, (uint64_t)(j - i) << PG_SHIFT};
            fwrite(hdr, sizeof hdr, 1, f);
            for (uint32_t k = i; k < j; k++) {
                uint64_t idx = e[k].v - 1;
                fwrite(pchunk[idx / CHUNK_PAGES] + (idx % CHUNK_PAGES) * PG, 1, PG, f);
            }
            mem_bytes += hdr[1];
            i = j;
        }
        free(e);
        fclose(f);
    }
    int kept = 0;
    f = open_out("texdata.bin", "wb");
    for (int i = 0; i < npres; i++) {
        if (pres[i].keep && f) { fcb_pre_write(pres[i].copy, pres[i].t, f); kept++; }
        fcb_pre_free(pres[i].copy);
    }
    if (f) fclose(f);
    f = open_out("meta.txt", "w");
    if (f) {
        float sx, sy;
        renderer_get_scale(&sx, &sy);
        uint64_t alo = 0, ahi = 0;
        if (!kernel_alias_extent(&alo, &ahi)) alo = ahi = 0;
        extern uint32_t nvn_window_origin(void), nvn_depth_mode(void);
        fprintf(f, "backend %s\nframe %llu\npresents %llu\norigin %u\ndepth_mode %u\nscale %.9g %.9g\nrender_scale %.9g\nno_scale %d\n"
                   "heap %llx\nalias %llx %llx\npresent %llx\nrecords %u\nsubmits %u\n",
                fcb_name(), (unsigned long long)cap_presents + 1, (unsigned long long)cap_presents, nvn_window_origin(), nvn_depth_mode(),
                sx, sy, nx_render_scale(), getenv("NX_NO_SCALE") != NULL, (unsigned long long)kernel_heap_size(), (unsigned long long)alo,
                (unsigned long long)ahi, (unsigned long long)(uintptr_t)presented, nrecords, nsubmits);
        fclose(f);
    }
    LOG("[frame] captured frame %llu: %u records in %u submissions, %.1f MB guest memory, %d of %d targets' contents, %.0f ms\n",
        (unsigned long long)cap_presents + 1, nrecords, nsubmits, mem_bytes / 1048576.0, kept, npres, (os_host_now_ns() - t0) / 1e6);
    for (uint32_t i = 0; i < npchunks; i++) free(pchunk[i]);
    free(pchunk);
    pchunk = NULL;
    npchunks = npages = 0;
    free(pres);
    pres = NULL;
    npres = cap_pres = 0;
    map_free(&pages); map_free(&seen); map_free(&pre_of); map_free(&used);
    buf_free(&objs); buf_free(&stream); buf_free(&state);
    fc_dir_set = false;
}

// A texture's name in the tables: from its address in the captured run (the replay keeps that)
static Map orig_of;  // (replay) object -> its address in the capture
uint32_t fc_tex_name(NvnTexture *t) {
    uint64_t a = (uint64_t)(uintptr_t)t;
    if (g_fc_replay) { uint64_t *v = map_slot(&orig_of, a, false); if (v) a = *v; }
    return (uint32_t)((a >> 4) ^ (a >> 36));
}

// ================================================================== the replay
// NX_FRAME_TEXTURES (nx.py textures): every texture the frame reads, in the order it first reads them
static bool tex_list_on;  // (while the records run: the backend's own lookups for the tables and --dump stay out)
static struct { NvnTexture *t; bool gpu; } *tex_seen;
static int ntex_seen, cap_tex_seen;
static Map tex_seen_of;
void fc_tex_seen(NvnTexture *t, bool for_render, bool gpu_owned) {
    if (!tex_list_on || for_render || !t) return;
    uint64_t *v = map_slot(&tex_seen_of, (uint64_t)(uintptr_t)t, true);
    if (*v) return;
    *v = 1;
    if (ntex_seen == cap_tex_seen) { cap_tex_seen = cap_tex_seen ? cap_tex_seen * 2 : 128; tex_seen = realloc(tex_seen, cap_tex_seen * sizeof *tex_seen); }
    tex_seen[ntex_seen].t = t;
    tex_seen[ntex_seen++].gpu = gpu_owned;
}
// textures.tsv (a row each: name as in draws.tsv, size, format, levels, target, where its texels come from: cpu = the
// game's memory, gpu = a target or copy destination, as the frame left it) and textures/<name>.bmp (colour ones)
static void tex_list_write(void) {
    char path[1300];
    snprintf(path, sizeof path, "%s/textures", fc_dir);
    os_dir_make(path);
    FILE *f = fc_table_open("textures.tsv");
    if (f) fprintf(f, "texture\tsize\tformat\tlevels\ttarget\tsource\n");
    for (int i = 0; i < ntex_seen; i++) {
        NvnTexture *t = tex_seen[i].t;
        if (f) fprintf(f, "%08x\t%ux%u\t%#x\t%u\t%u\t%s\n", fc_tex_name(t), t->width, t->height, t->format, t->levels, t->target,
                       tex_seen[i].gpu ? "gpu" : "cpu");
        snprintf(path, sizeof path, "%s/textures/%08x.bmp", fc_dir, fc_tex_name(t));
        fcb_save_texture(t, path);  // (a depth or multisampled one: none)
    }
    if (f) fclose(f);
    LOG("[frame] %d textures read by the frame -> textures.tsv, textures/\n", ntex_seen);
}

static struct { uint32_t lo, hi; } disabled[64];
static int ndisabled, dump_pass = -1;
static long dump_draw = -1;
bool fc_draw_disabled(uint32_t d) {
    for (int i = 0; i < ndisabled; i++) if (d >= disabled[i].lo && d <= disabled[i].hi) return true;
    return false;
}
int fc_dump_pass(void) { return dump_pass; }
long fc_dump_draw(void) { return dump_draw; }

static Map objmap;  // capture address -> object here
static void *reloc(uint64_t orig) {
    if (!orig) return NULL;
    uint64_t *v = map_slot(&objmap, orig, false);
    if (!v) {
        static int nlog;
        if (nlog++ < 8) LOG("[frame] object %llx is not in the capture\n", (unsigned long long)orig);
        return NULL;
    }
    return (void *)(uintptr_t)*v;
}
static void *load_file(const char *dir, const char *name, size_t *n) {
    char path[1300];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "rb");
    *n = 0;
    if (!f) return NULL;
    fseek64(f, 0, SEEK_END);
    long long sz = ftell64(f);
    fseek64(f, 0, SEEK_SET);
    void *p = malloc((size_t)sz + 16);
    if (fread(p, 1, (size_t)sz, f) != (size_t)sz) { free(p); fclose(f); return NULL; }
    fclose(f);
    *n = (size_t)sz;
    return p;
}

static void reloc_record(CmdRec *r) {
    uint8_t *x = r->extra;
    switch (r->op) {
    case CMD_BIND_PROGRAM: case CMD_SET_TEXTURE_POOL: case CMD_SET_SAMPLER_POOL:
        r->x[0] = (uint64_t)(uintptr_t)reloc(r->x[0]);
        break;
    case CMD_SET_RENDER_TARGETS: {
        RtRec *rt = (RtRec *)x;
        for (int i = 0; i < 8; i++) rt->tex[i] = (uint64_t)(uintptr_t)reloc(rt->tex[i]);
        rt->depth = (uint64_t)(uintptr_t)reloc(rt->depth);
        break;
    }
    case CMD_CLEAR_TEXTURE: case CMD_COPY_BUFFER_TO_TEXTURE: case CMD_COPY_TEXTURE_TO_BUFFER:
        ((TexRefRec *)x)->tex = (uint64_t)(uintptr_t)reloc(((TexRefRec *)x)->tex);
        break;
    case CMD_COPY_TEXTURE_TO_TEXTURE: case CMD_DOWNSAMPLE:
        for (int i = 0; i < (r->op != CMD_COPY_TEXTURE_TO_TEXTURE ? 2 : (r->x[6] & 0x40) ? 4 : (r->x[6] & 0x20) ? 3 : 2); i++)
            if (((TexRefRec *)x)[i].tex) ((TexRefRec *)x)[i].tex = (uint64_t)(uintptr_t)reloc(((TexRefRec *)x)[i].tex);
        break;
    default: break;
    }
}

static void restore_texdata(const uint8_t *p, size_t n) {
    int done = 0, skipped = 0;
    for (size_t o = 0; o + sizeof(FcTexData) <= n;) {
        FcTexData h;
        memcpy(&h, p + o, sizeof h);
        o += sizeof h;
        const uint8_t *data = p + o;
        o += h.bytes;
        NvnTexture *t = reloc(h.tex);
        if (t && o <= n && fcb_texdata_restore(t, &h, data)) done++;
        else skipped++;
    }
    LOG("[frame] %d target images restored%s\n", done, skipped ? " (some did not match their texture here: left empty)" : "");
    if (skipped) LOG("[frame] %d target images skipped\n", skipped);
}

void kernel_replay_layout(uint64_t heap, uint64_t lo, uint64_t hi);
int fc_replay(const char *dir) {
    g_fc_replay = 1;
    {   // (a replay reads no main.npdm, which sets the GOB layout: nx.py frame hands it over. Without it a Switch 2 title's
        // textures all came out with their 16-byte sectors crossed - hatched UI, wrong colours in every number read from it)
        extern bool g_tegra_gob2;
        if (getenv("NX_TEGRA_GOB2")) g_tegra_gob2 = atoi(getenv("NX_TEGRA_GOB2")) != 0;
    }
    const char *out = getenv("NX_FRAME_OUT");
    if (out && *out) snprintf(fc_dir, sizeof fc_dir, "%s", out);
    else snprintf(fc_dir, sizeof fc_dir, "%s/replay", dir);
    os_dir_make(fc_dir);
    fc_dir_set = true;
    const char *e = getenv("NX_FRAME_DISABLE");  // a-b,c,...
    while (e && *e && ndisabled < 64) {
        char *end;
        uint32_t lo = (uint32_t)strtoul(e, &end, 10), hi = lo;
        if (end == e) break;
        if (*end == '-') hi = (uint32_t)strtoul(end + 1, &end, 10);
        disabled[ndisabled].lo = lo; disabled[ndisabled++].hi = hi;
        e = *end == ',' ? end + 1 : end;
    }
    if (getenv("NX_FRAME_PASS")) dump_pass = atoi(getenv("NX_FRAME_PASS"));
    if (getenv("NX_FRAME_DUMP")) dump_draw = atol(getenv("NX_FRAME_DUMP"));
    setenv("NX_SYNC_SHADERS", "1", 0);  // (every shader and pipeline built before the draw that needs it: no skips)

    // the meta data
    size_t n;
    char *meta = load_file(dir, "meta.txt", &n);
    if (!meta) { fprintf(stderr, "FATAL: %s/meta.txt: not a frame capture\n", dir); return 1; }
    meta[n] = 0;
    unsigned long long frame = 0, presents = 0, present = 0, heap = 0, alo = 0, ahi = 0;
    unsigned origin = 0, depth = 0;
    int no_scale = 0;
    float sx = 1, sy = 1;
    double rscale = 0;
    char backend[32] = "metal";  // (captures from before the field: Metal's)
    bool have_rscale = false;
    for (char *l = strtok(meta, "\n"); l; l = strtok(NULL, "\n")) {
        sscanf(l, "backend %31s", backend);
        sscanf(l, "frame %llu", &frame);
        sscanf(l, "presents %llu", &presents);
        sscanf(l, "origin %u", &origin);
        sscanf(l, "depth_mode %u", &depth);
        sscanf(l, "scale %f %f", &sx, &sy);
        if (sscanf(l, "render_scale %lf", &rscale) == 1) have_rscale = true;
        sscanf(l, "no_scale %d", &no_scale);
        sscanf(l, "heap %llx", &heap);
        sscanf(l, "alias %llx %llx", &alo, &ahi);
        sscanf(l, "present %llx", &present);
    }
    free(meta);
    if (strcmp(backend, fcb_name())) {
        fprintf(stderr, "FATAL: %s: captured on %s, this build renders with %s\n", dir, backend, fcb_name());
        return 1;
    }
    if (have_rscale) {  // (the texture scaling rules as they were: textures.* scaling_on, nx_render_scale)
        char v[64];
        snprintf(v, sizeof v, "%.9g", rscale);
        setenv("NX_RENDER_SCALE", v, 1);
        if (no_scale) setenv("NX_NO_SCALE", "1", 1);
    }

    // guest memory: read / write and zero (what the capture did not see reads zero: replay_commit)
#ifndef _WIN32
    os_commit(GUEST_LO, GUEST_HI - GUEST_LO);
#endif
    kernel_replay_layout(heap, ahi > alo ? alo : ~0ull, ahi > alo ? ahi : 0);
    uint8_t *mem = load_file(dir, "mem.bin", &n);
    if (!mem) { fprintf(stderr, "FATAL: %s/mem.bin missing (nx.py frame unpacks mem.bin.zst)\n", dir); return 1; }
    uint64_t mem_bytes = 0;
    for (size_t o = 0; o + 16 <= n;) {
        uint64_t h[2];
        memcpy(h, mem + o, 16);
        o += 16;
        if (h[0] >= GUEST_LO && h[0] + h[1] <= GUEST_HI && o + h[1] <= n) {
            replay_commit(h[0], h[1]);
            memcpy((void *)GP(h[0]), mem + o, h[1]);
            for (uint64_t pg = h[0] >> PG_SHIFT; pg < (h[0] + h[1]) >> PG_SHIFT; pg++) *map_slot(&pages, pg + 1, true) = 1;
            mem_bytes += h[1];
        }
        o += h[1];
    }
    free(mem);

    // the device, headless
    if (!fcb_replay_init()) return 1;
    extern void nvn_set_modes(uint32_t origin, uint32_t depth);
    nvn_set_modes(origin, depth);
    renderer_set_scale(sx, sy);
    fcb_set_frame_counts(presents);

    // the objects
    uint8_t *ob = load_file(dir, "objects.bin", &n);
    if (!ob) { fprintf(stderr, "FATAL: %s/objects.bin missing\n", dir); return 1; }
    int ntex = 0, npool = 0, nprog = 0, nused = 0;
    Map used_ids = {0};
    for (int pass = 0; pass < 3; pass++)  // (textures and programs, then pools (they point at textures), then used)
        for (size_t o = 0; o + sizeof(ObjHdr) <= n;) {
            ObjHdr h;
            memcpy(&h, ob + o, sizeof h);
            uint8_t *pl = ob + o + sizeof h;
            o += sizeof h + h.size;
            if (pass == 0 && h.kind == OBJ_TEX && h.size >= sizeof(NvnTexture)) {
                NvnTexture *t = calloc(1, sizeof *t);
                memcpy(t, pl, sizeof *t);
                if (t->layout.fmt) t->layout.fmt = nvn_format_info(t->format);
                t->backend = NULL;
                t->pool = NULL;  // (pool_id stays: which objects share a memory)
                *map_slot(&objmap, h.id, true) = (uint64_t)(uintptr_t)t;
                extern void nvn_texture_register_replayed(NvnTexture *t);
                nvn_texture_register_replayed(t);
                *map_slot(&orig_of, (uint64_t)(uintptr_t)t, true) = h.id;
                ntex++;
            } else if (pass == 0 && h.kind == OBJ_PROG && h.size >= sizeof(NvnProgram)) {
                NvnProgram *p = calloc(1, sizeof *p);
                memcpy(p, pl, sizeof *p);
                p->backend = NULL;
                for (int i = 0; i < 8; i++) {
                    p->stages[i].backend = NULL;
                    // (the control sections follow; captures from before they did point into mem.bin)
                    if (p->stages[i].control && h.size >= sizeof *p + 8 * NVN_CONTROL_SIZE)
                        p->stages[i].control = nvn_control_intern(pl + sizeof *p + (size_t)i * NVN_CONTROL_SIZE);
                }
                *map_slot(&objmap, h.id, true) = (uint64_t)(uintptr_t)p;
                nprog++;
            } else if (pass == 1 && (h.kind == OBJ_TPOOL || h.kind == OBJ_SPOOL)) {
                struct { uint64_t addr; int32_t count, pad; } ph;
                memcpy(&ph, pl, sizeof ph);
                NvnDescPool *p = calloc(1, sizeof *p);
                p->addr = ph.addr;
                p->count = ph.count;
                size_t es = h.kind == OBJ_TPOOL ? sizeof(NvnTexEntry) : sizeof(NvnSamplerDesc), have = h.size - sizeof ph;
                p->entries = calloc(ph.count > 0 ? (size_t)ph.count : 1, es);
                if (have) memcpy(p->entries, pl + sizeof ph, have);
                for (int i = 0; i < ph.count; i++) {
                    if (h.kind == OBJ_TPOOL) {
                        NvnTexEntry *te = &((NvnTexEntry *)p->entries)[i];
                        te->tex = te->tex ? (NvnTexture *)reloc((uint64_t)(uintptr_t)te->tex) : NULL;
                    } else {
                        ((NvnSamplerDesc *)p->entries)[i].backend = NULL;
                    }
                }
                *map_slot(&objmap, h.id, true) = (uint64_t)(uintptr_t)p;
                npool++;
                // (debug) NX_FRAME_FIND_TEX=<w>x<h>:<fmt hex>[,...] or slot:<n>: the captured texture pool's slots holding
                // such textures (or that slot) - which descriptors a frame's textures had when it was captured
                const char *ft = h.kind == OBJ_TPOOL ? getenv("NX_FRAME_FIND_TEX") : NULL;
                for (const char *q = ft; q && *q; q = strchr(q, ',') ? strchr(q, ',') + 1 : NULL) {
                    unsigned w = 0, hh = 0, f = 0, slot = 0;
                    bool by_slot = sscanf(q, "slot:%u", &slot) == 1, by_size = !by_slot && sscanf(q, "%ux%u:%x", &w, &hh, &f) == 3;
                    for (int i = 0; i < ph.count && (by_slot || by_size); i++) {
                        NvnTexture *t = ((NvnTexEntry *)p->entries)[i].tex;
                        if (by_slot ? (unsigned)i != slot : !(t && t->width == w && t->height == hh && t->format == f)) continue;
                        LOG("[findtex] pool %llx slot %d: %ux%u fmt %#x%s\n", (unsigned long long)ph.addr, i, t ? t->width : 0,
                            t ? t->height : 0, t ? t->format : 0, ((NvnTexEntry *)p->entries)[i].has_view ? " +view" : "");
                    }
                }
            } else if (pass == 2 && h.kind == OBJ_USED) {
                *map_slot(&used_ids, h.id, true) = 1;
                nused++;
            }
        }
    for (size_t o = 0; o + sizeof(ObjHdr) <= n;) {  // the used textures' backend state: made now, as the frame began
        ObjHdr h;
        memcpy(&h, ob + o, sizeof h);
        uint8_t *pl = ob + o + sizeof h;
        o += sizeof h + h.size;
        if (h.kind == OBJ_TEX && h.size > sizeof(NvnTexture) && map_slot(&used_ids, h.id, false))
            fcb_tex_state_set(reloc(h.id), pl + sizeof(NvnTexture), h.size - sizeof(NvnTexture));
    }
    map_free(&used_ids);
    free(ob);
    uint8_t *td = load_file(dir, "texdata.bin", &n);
    if (td) { restore_texdata(td, n); free(td); }
    size_t nstb = 0;
    uint8_t *stb = load_file(dir, "state.bin", &nstb);
    if (stb) fcb_state_load(stb, nstb, reloc);

    // the records
    uint8_t *rec = load_file(dir, "stream.bin", &n);
    if (!rec) { fprintf(stderr, "FATAL: %s/stream.bin missing\n", dir); return 1; }
    uint32_t nrec = 0, nsub = 0;
    for (size_t o = 0; o + sizeof(CmdRec) <= n;) {
        CmdRec *r = (CmdRec *)(rec + o);
        if (r->size < sizeof(CmdRec) || o + r->size > n) { LOG("[frame] stream.bin: a bad record at %zu\n", o); n = o; break; }
        reloc_record(r);
        nrec++;
        o += r->size;
    }
    LOG("[frame] replaying frame %llu (%s): %u records, %.1f MB guest memory, %d textures (%d used), %d pools, %d programs\n", frame,
        backend, nrec, mem_bytes / 1048576.0, ntex, nused, npool, nprog);
    uint64_t t0 = os_host_now_ns();
    fcb_frame_begin();
    bool list_textures = getenv("NX_FRAME_TEXTURES") && *getenv("NX_FRAME_TEXTURES") != '0';
    tex_list_on = list_textures;
    for (size_t o = 0; o < n;) {  // (a submission each: up to its CMD_END)
        backend_execute((uint64_t)(uintptr_t)(rec + o));
        nsub++;
        while (o < n && ((CmdRec *)(rec + o))->op != CMD_END) o += ((CmdRec *)(rec + o))->size;
        o += sizeof(CmdRec);
    }
    tex_list_on = false;
    NvnTexture *pt = reloc(present);
    char path[1300];
    snprintf(path, sizeof path, "%s/final.bmp", fc_dir);
    if (pt) fcb_save_texture(pt, path);
    if (list_textures) tex_list_write();
    fcb_frame_end();
    renderer_flush();
    LOG("[frame] replayed %u submissions in %.0f ms; reads outside the capture: %llu pages%s\n", nsub, (os_host_now_ns() - t0) / 1e6,
        (unsigned long long)fc_uncaptured, fc_uncaptured ? " (they read zero)" : "");
    if (fc_uncaptured) LOG("[frame] first read outside the capture: %llx\n", (unsigned long long)fc_uncaptured_first);
    {   // NX_FRAME_DUMP_MEM=<addr hex>:<bytes>: guest memory after the frame (what the GPU wrote there: storage buffers
        // live in guest memory) as <out>/mem_<addr>.bin
        const char *e = getenv("NX_FRAME_DUMP_MEM");
        uint64_t a = e ? strtoull(e, NULL, 16) : 0, sz = e && strchr(e, ':') ? strtoull(strchr(e, ':') + 1, NULL, 10) : 0;
        if (a && sz) {
            snprintf(path, sizeof path, "%s/mem_%llx.bin", fc_dir, (unsigned long long)a);
            FILE *f = fopen(path, "wb");
            if (f) { fwrite(G2H(a), 1, sz, f); fclose(f); }
        }
    }
    // NX_FRAME_BENCH=<n>: the frame translated n more times (its shaders and pipelines ready by now) - what the
    // translation costs on the CPU, whatever else the machine runs: each time's CPU time of this thread and wall time,
    // the GPU waited for in between. (The executor's state as the frame began, each time.)
    int bench = getenv("NX_FRAME_BENCH") ? atoi(getenv("NX_FRAME_BENCH")) : 0;
    if (bench > 0) {
        if (bench > 200) bench = 200;
        double cpu[200], wall[200];
        fc_benching = true;
        (void)renderer_stats();  // (its counts start over)
        os_thread_set_name("frame replay");
        g_prof_go = 1;
        for (int i = 0; i < bench; i++) {
            if (stb) fcb_state_load(stb, nstb, reloc);
            uint64_t c0 = os_thread_cpu_ns(), w0 = os_host_now_ns();
            for (size_t o = 0; o < n;) {
                backend_execute((uint64_t)(uintptr_t)(rec + o));
                while (o < n && ((CmdRec *)(rec + o))->op != CMD_END) o += ((CmdRec *)(rec + o))->size;
                o += sizeof(CmdRec);
            }
            cpu[i] = (double)(os_thread_cpu_ns() - c0) / 1e6;
            wall[i] = (double)(os_host_now_ns() - w0) / 1e6;
            renderer_flush();
        }
        fc_benching = false;
        qsort(cpu, (size_t)bench, sizeof *cpu, fc_cmp_double);
        qsort(wall, (size_t)bench, sizeof *wall, fc_cmp_double);
        LOG("[frame] bench: %d translations: cpu min %.2f median %.2f ms, wall min %.2f median %.2f ms\n", bench, cpu[0],
            cpu[bench / 2], wall[0], wall[bench / 2]);
        LOG("[frame] bench: the renderer's counts over them: %s\n", renderer_stats());  // (NX_VK_PROF=1: where the time went)
    }
    // NX_FRAME_GPUPROF=1: one more translation (shaders, pipelines and uploads done by now) timed per pass on the GPU
    if (getenv("NX_FRAME_GPUPROF") && *getenv("NX_FRAME_GPUPROF") != '0') {
        if (stb) fcb_state_load(stb, nstb, reloc);
        fcb_gpuprof(true);
        for (size_t o = 0; o < n;) {
            backend_execute((uint64_t)(uintptr_t)(rec + o));
            while (o < n && ((CmdRec *)(rec + o))->op != CMD_END) o += ((CmdRec *)(rec + o))->size;
            o += sizeof(CmdRec);
        }
        fcb_gpuprof(false);
    }
    free(stb);
    free(rec);
    return 0;
}
