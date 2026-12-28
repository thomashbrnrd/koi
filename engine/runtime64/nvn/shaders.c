// NVN stages from rundir/shaders.pak (translated ahead of time by tools/nxshader nxxlate, packed by pipeline/shaders.py),
// stage keys, the fallback that translates a stage the pak lacks (the same translator, xlate.h, on worker threads),
// and the miss log that feeds the next pak: the part of the shader handling every backend shares.
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>  // (the pak is mapped: pak_map)
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

#include "shaders.h"
#include "redline.h"
#include "../os.h"

uint64_t nx_hash(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = p;
    const uint64_t *w = p;
    size_t i = 0;
    for (; i + 8 <= n; i += 8) { h ^= w[i / 8]; h *= 0x100000001B3ull; h ^= h >> 29; }
    for (; i < n; i++) { h ^= b[i]; h *= 0x100000001B3ull; }
    return h;
}

// ================================================================== shaders.pak
// header 'NXSP', version, count, 0; index {u64 key, u64 offset, u32 size, u32 0} sorted by key (a big game's pak is
// past 4 GB: Smash's is); entries (the format: tools/nxshader/nxshader.cpp)
#define PAK_VERSION NXS_PAK_VERSION
static uint8_t *pak;
static uint32_t pak_count;
static const struct PakIndex { uint64_t key, off; uint32_t size, pad; } *pak_index;
static NxProgram **pak_parsed;  // (parsed on first lookup)
static pthread_mutex_t pak_lock = PTHREAD_MUTEX_INITIALIZER;

// The pak is mapped, not read: a big game's is several GB, and a run touches a few hundred programs (the index by
// binary search, an entry when it is first looked up), so the system pages in only those.
static const uint8_t *pak_map(const char *path, int64_t *size) {
#ifdef _WIN32
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) return NULL;
    LARGE_INTEGER sz;
    const uint8_t *p = NULL;
    if (GetFileSizeEx(f, &sz) && sz.QuadPart >= 16) {
        HANDLE m = CreateFileMappingA(f, NULL, PAGE_READONLY, 0, 0, NULL);
        if (m) {
            p = MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0);
            CloseHandle(m);  // (the view keeps the mapping alive)
            *size = sz.QuadPart;
        }
    }
    CloseHandle(f);
    return p;
#else
    int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;
    struct stat st;
    void *p = MAP_FAILED;
    if (!fstat(fd, &st) && st.st_size >= 16) {
        p = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
        *size = st.st_size;
    }
    close(fd);
    return p == MAP_FAILED ? NULL : (const uint8_t *)p;
#endif
}

static void pak_load(void) {
    int64_t n = 0;
    // (debug) NX_SHADER_PAK=<path>: another pak (a frame replayed with other translations of some stages)
    const char *path = getenv("NX_SHADER_PAK") && *getenv("NX_SHADER_PAK") ? getenv("NX_SHADER_PAK") : "shaders.pak";
    const uint8_t *d = pak_map(path, &n);
    if (!d) {
        FILE *f = fopen(path, "rb");
        if (f) fclose(f);
        LOG(f ? "[shader] shaders.pak could not be mapped: ignored\n"
              : "[shader] no shaders.pak: every program is a miss until `nx.py run` translates them\n");
        return;
    }
    uint32_t count = ((const uint32_t *)d)[2];
    if (memcmp(d, "NXSP", 4) || ((const uint32_t *)d)[1] != PAK_VERSION || 16 + (uint64_t)count * 24 > (uint64_t)n) {
        LOG("[shader] shaders.pak is not a version %d pak: ignored (pipeline/shaders.py packs it)\n", PAK_VERSION);
        return;
    }
    pak = (uint8_t *)d;
    extern void os_hot_region(int region, const void *base, uint64_t size);
    os_hot_region(1, d, (uint64_t)n);
    pak_count = count;
    pak_index = (const struct PakIndex *)(d + 16);
    pak_parsed = calloc(count ? count : 1, sizeof *pak_parsed);
    LOG("[shader] shaders.pak: %u programs (%lld MB, mapped)\n", count, (long long)(n >> 20));
}

static uint8_t textype_of(uint16_t t) {
    bool arr = t & RYU_TEX_ARRAY;
    switch (t & 0xFF) {
    case RYU_TEX_1D: return arr ? TEXTYPE_1D_ARRAY : TEXTYPE_1D;
    case RYU_TEX_BUFFER: return TEXTYPE_BUFFER;
    case RYU_TEX_3D: return TEXTYPE_3D;
    case RYU_TEX_CUBE: return arr ? TEXTYPE_CUBE_ARRAY : TEXTYPE_CUBE;
    default: return (t & RYU_TEX_MS) ? TEXTYPE_2D_MS : arr ? TEXTYPE_2D_ARRAY : TEXTYPE_2D;
    }
}

static NxProgram *pak_parse(uint64_t key, const uint8_t *e, uint32_t size) {
    const uint32_t *h = (const uint32_t *)e;
    NxProgram *p = calloc(1, sizeof *p);
    p->key = key;
    p->nstages = (int)(h[1] > 2 ? 2 : h[1]);
    for (int i = 0; i < 3; i++) p->local[i] = h[2 + i] ? h[2 + i] : 1;
    for (int s = 0; s < p->nstages; s++) {
        const uint8_t *sh = e + 24 + 36 * s;
        const uint32_t *sw = (const uint32_t *)(sh + 8);
        NxStage *st_ = &p->st[s];
        st_->stage = sh[0] == 0 ? STAGE_VERTEX : sh[0] == 1 ? STAGE_FRAGMENT : sh[0] == 2 ? STAGE_GEOMETRY : sh[0] == 3 ? STAGE_TASK : sh[0] == 4 ? STAGE_MESH : STAGE_COMPUTE;
        int ncb = sh[1], nsb = sh[2], ntx = sh[3], nim = sh[4];
        st_->uses_frag_coord = sh[5] & 1;
        st_->uses_instance_id = sh[5] & 2;
        st_->uses_support = sh[5] & 16;
        st_->attr_mask = sw[0];
        st_->out_mask = sw[1];
        st_->cbuf_mask = sw[2];
        st_->io_mask = sw[6];
        const uint8_t *r = e + sw[3];
        st_->spv = (const uint32_t *)(e + sw[4]);
        st_->nwords = sw[5];
        if (sw[4] + (uint64_t)sw[5] * 4 > size) FATAL("[shader] shaders.pak entry %016llx is cut short\n", (unsigned long long)key);
        st_->ncbuf = ncb > 18 ? 18 : ncb;
        for (int i = 0; i < ncb; i++, r += 4)
            if (i < 18) st_->cbuf[i] = (NxCbuf){*(const uint16_t *)r, r[2], r[3] ? r[3] * 256u : 0x10000u};
        st_->nsbuf = nsb > 16 ? 16 : nsb;
        for (int i = 0; i < nsb; i++, r += 8)
            if (i < 16) {
                st_->sbuf[i] = (NxSbuf){*(const uint16_t *)r, r[2], r[3], *(const uint16_t *)(r + 4), (r[6] & 1) != 0};
                if (r[6] & 1) st_->uses_gmem_store = true;
            }
        st_->ntex = 0;
        for (int i = 0; i < ntx + nim; i++, r += 20) {
            if (st_->ntex == 64) continue;
            NxTexture *t = &st_->tex[st_->ntex++];
            t->binding = *(const uint16_t *)r;
            t->type = *(const uint16_t *)(r + 2);
            t->cbuf = r[4];
            t->samp_cbuf = r[5];
            t->handle_type = r[6];
            t->separate = r[7] & 1;
            t->needs_scale = (r[7] >> 1) & 2;  // (TextureUsageFlags.NeedsScaleValue)
            t->image_store = (r[7] >> 1) & 4;  // (TextureUsageFlags.ImageStore: the stage writes the image)
            t->image_float = r[7] & 0x20;      // (an image read / written as float: its format converts, nxshader.cpp)
            t->offset = *(const uint16_t *)(r + 8);
            t->samp_offset = *(const uint16_t *)(r + 10);
            t->array = *(const uint16_t *)(r + 12);
            if (!t->array) t->array = 1;
            t->format = r[14];
            t->size_shift = r[15];
            t->shift = r[16];
            t->samp_shift = r[17];
            t->is_image = i >= ntx;
            t->textype = textype_of(t->type);
        }
    }
    return p;
}

static const NxProgram *fallback_find(uint64_t key);

const NxProgram *nx_program_find(uint64_t key) {
    uint32_t lo = 0, hi = pak_count;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (pak_index[mid].key < key) lo = mid + 1; else hi = mid;
    }
    if (lo >= pak_count || pak_index[lo].key != key) return fallback_find(key);
    pthread_mutex_lock(&pak_lock);
    if (!pak_parsed[lo]) pak_parsed[lo] = pak_parse(key, pak + pak_index[lo].off, pak_index[lo].size);
    NxProgram *p = pak_parsed[lo];
    pthread_mutex_unlock(&pak_lock);
    return p;
}

const NxProgram *nx_program_at(uint32_t i) { return i < pak_count ? nx_program_find(pak_index[i].key) : NULL; }

void nx_shaders_init(void) {
    static bool done;
    if (done) return;
    done = true;
    pak_load();
}

// ================================================================== code identity
// What the translator reads of a stage, content-hashed once per (code address, constants offset, control section):
// a program's key is made from these hashes, so a code blob moved or loaded again keeps its translation.
#define CODE_TAB 4096
static struct { uint64_t addr; const uint8_t *control; uint32_t const_offset; NxCode *code; } code_tab[CODE_TAB];
static pthread_mutex_t code_lock = PTHREAD_MUTEX_INITIALIZER;

const NxCode *nx_code(const NvnShaderStage *ss, int stage) {
    uint64_t h = ss->code_addr ^ (uint64_t)(uintptr_t)ss->control * 31 ^ ss->const_offset;
    uint32_t slot = (uint32_t)(h ^ (h >> 17) ^ (h >> 35)) & (CODE_TAB - 1);
    pthread_mutex_lock(&code_lock);
    for (uint32_t n = 0; n < CODE_TAB; n++, slot = (slot + 1) & (CODE_TAB - 1)) {
        if (!code_tab[slot].code) break;
        if (code_tab[slot].addr == ss->code_addr && code_tab[slot].control == ss->control &&
            code_tab[slot].const_offset == ss->const_offset) {
            NxCode *c = code_tab[slot].code;
            pthread_mutex_unlock(&code_lock);
            return c;
        }
    }
    NxCode *c = calloc(1, sizeof *c);
    uint32_t coff = ss->const_offset ? ss->const_offset : 0x10000;
    if (ss->native) {  // (Switch 2: the program header and SM86 instructions, as the translator takes them)
        c->addr = ss->code_addr;
        c->size = ss->code_size;
        c->native = 1;
    } else if (stage == STAGE_COMPUTE) {
        // compute code: an optional 0x12345679 header and padding before the instructions at +0x100 (SDK 10 code
        // has none: the instructions start at the address)
        uint64_t at = *(const uint32_t *)GP(ss->code_addr) == 0x12345679 ? 0x100 : 0;
        c->addr = ss->code_addr + at;
        c->size = coff > at ? coff - at : 0;
    } else {  // graphics: past the 0x30-byte NVN header, the 0x50-byte SPH and the instructions
        c->addr = ss->code_addr + 0x30;
        c->size = coff > 0x30 ? coff - 0x30 : 0;
    }
    c->c1_addr = ss->code_addr + coff;
    c->c1_size = ss->const_offset ? ss->const_size : 0;
    uint64_t hv = nx_hash(0xcbf29ce484222325ull ^ (uint64_t)stage ^ (uint64_t)c->native << 8, (const void *)GP(c->addr), c->size);
    if (c->c1_size) hv = nx_hash(hv ^ 0xC1, (const void *)GP(c->c1_addr), c->c1_size);
    if ((stage == STAGE_COMPUTE || stage == STAGE_TASK || stage == STAGE_MESH) && ss->native) hv = nx_hash(hv, ss->local, 16);  // (local[3], shared)
    else if (stage == STAGE_COMPUTE && ss->control) hv = nx_hash(hv, ss->control + 0x748, 16);  // (work group, shared memory)
    c->hash = hv;
    if (stage != STAGE_COMPUTE && c->size >= 0x50) {  // (SPH words 6-9: vertex input map, 4 bits per attribute;
        const uint32_t *sph = (const uint32_t *)GP(c->addr);  //  word 18: fragment output map, 4 bits per target)
        if (stage == STAGE_TASK || stage == STAGE_MESH) {
            c->sph_mask = stage == STAGE_MESH ? ~0u : 0;  // (mesh: kinds[] says what its fragment stage reads flat)
        } else if (stage == STAGE_VERTEX) {
            for (int i = 0; i < 32; i++) if ((sph[6 + i / 8] >> (i % 8 * 4)) & 0xF) c->sph_mask |= 1u << i;
        } else if (stage == STAGE_GEOMETRY) {
            c->sph_mask = 1;  // (kinds[0]: the input primitive, always part of the key)
        } else {
            for (int i = 0; i < 8; i++) if ((sph[18] >> (i * 4)) & 0xF) c->sph_mask |= 1u << i;
        }
    }
    if (code_tab[slot].code == NULL) {
        code_tab[slot].addr = ss->code_addr;
        code_tab[slot].control = ss->control;
        code_tab[slot].const_offset = ss->const_offset;
        code_tab[slot].code = c;
    }
    pthread_mutex_unlock(&code_lock);
    return c;
}

uint64_t nx_stage_key(const NxCode *c, int stage, const uint8_t *kinds) {
    uint8_t k[32] = {0};
    int n = stage == STAGE_VERTEX || stage == STAGE_MESH ? 32 : 8;
    for (int i = 0; i < n; i++) if (c->sph_mask & (1u << i) || (stage == STAGE_FRAGMENT && kinds[i] == 8)) k[i] = kinds[i];
    uint64_t h = nx_hash(c->hash * 0x9E3779B97F4A7C15ull ^ (uint64_t)(stage + 1), k, (size_t)n);
    return h ? h : 1;
}

// ================================================================== misses
// One line per program not in the pak, in tools/ryuxlate's job format, and each code blob once in shader_in/.
static pthread_mutex_t miss_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t miss_seen[4096];
static int nmiss;

static bool miss_first(uint64_t key) {  // (under miss_lock)
    for (int i = 0; i < nmiss; i++) if (miss_seen[i] == key) return false;
    if (nmiss < 4096) miss_seen[nmiss++] = key;
    return true;
}

static void blob_save(const char *name, uint64_t addr, uint64_t size) {
    char path[128];
    snprintf(path, sizeof path, "shader_in/%s", name);
    struct stat sb;
    if (stat(path, &sb) == 0 && (uint64_t)sb.st_size == size) return;
    mkdir("shader_in", 0755);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fwrite((const void *)GP(addr), 1, size, f);
    fclose(f);
}

static void miss_stage(FILE *f, const char *name, const NxMissStage *s) {
    char code[64], c1[64];
    snprintf(code, sizeof code, "%016llx.bin", (unsigned long long)s->code->hash);
    snprintf(c1, sizeof c1, "%016llx.c1", (unsigned long long)s->code->hash);
    blob_save(code, s->code->addr, s->code->size);
    if (s->code->c1_size) blob_save(c1, s->code->c1_addr, s->code->c1_size);
    fprintf(f, "\"%s\": {\"code\": \"shader_in/%s\"%s", name, code, s->code->native ? ", \"native\": 1" : "");
    if (s->code->c1_size) fprintf(f, ", \"c1\": \"shader_in/%s\"", c1);
    fprintf(f, ", \"tex\": {%s}, \"img\": {%s}, \"cbuf_use\": %u}", s->tex ? s->tex : "", s->img ? s->img : "", s->cbuf_use);
}

void nx_shader_miss_stage(uint64_t key, int stage, const NxMissStage *s, const uint8_t *kinds, bool one_shot) {
    const char *name = stage == STAGE_VERTEX ? "vs" : stage == STAGE_GEOMETRY ? "gs" : stage == STAGE_TASK ? "ts" : stage == STAGE_MESH ? "ms" : "fs";
    int n = stage == STAGE_VERTEX || stage == STAGE_MESH ? 32 : 8;
    pthread_mutex_lock(&miss_lock);
    if (!miss_first(key)) { pthread_mutex_unlock(&miss_lock); return; }
    FILE *f = fopen("shader_misses.jsonl", "a");
    if (f) {
        fprintf(f, "{\"key\": \"%016llx\", \"kind\": \"%s\", ", (unsigned long long)key, name);
        miss_stage(f, name, s);
        fprintf(f, ", \"state\": {\"%s\": [", stage == STAGE_VERTEX || stage == STAGE_MESH ? "attr" : stage == STAGE_GEOMETRY || stage == STAGE_TASK ? "topo" : "fout");
        for (int i = 0; i < n; i++) fprintf(f, "%s%u", i ? ", " : "", (s->code->sph_mask >> i) & 1 || kinds[i] == 8 ? kinds[i] : 0);
        fprintf(f, "]}");
        if (s->local) fprintf(f, ", \"local\": [%u, %u, %u]", s->local[0], s->local[1], s->local[2]);
        fprintf(f, "}\n");
        fclose(f);
    }
    redline("shader miss (draw skipped)", "%s %016llx", name, (unsigned long long)key);
    LOG("[shader] %s %s stage %016llx (code %016llx): not in shaders.pak, draw skipped and logged\n",
        one_shot ? "MISS on a one-shot target:" : "miss:", name, (unsigned long long)key, (unsigned long long)s->code->hash);
    pthread_mutex_unlock(&miss_lock);
}

void nx_shader_miss_cs(uint64_t key, const NxMissStage *cs, const uint32_t local[3], uint32_t shared) {
    pthread_mutex_lock(&miss_lock);
    if (!miss_first(key)) { pthread_mutex_unlock(&miss_lock); return; }
    FILE *f = fopen("shader_misses.jsonl", "a");
    if (f) {
        fprintf(f, "{\"key\": \"%016llx\", \"kind\": \"cs\", ", (unsigned long long)key);
        miss_stage(f, "cs", cs);
        fprintf(f, ", \"local\": [%u, %u, %u], \"shared\": %u}\n", local[0], local[1], local[2], shared);
        fclose(f);
    }
    redline("shader miss (dispatch skipped)", "cs %016llx", (unsigned long long)key);
    LOG("[shader] miss: compute program %016llx (code %016llx): not in shaders.pak, dispatch skipped and logged\n",
        (unsigned long long)key, (unsigned long long)cs->code->hash);
    pthread_mutex_unlock(&miss_lock);
}


// ================================================================== the fallback
// A stage the pak lacks, translated by tools/nxshader (xlate.h) on worker threads of its own (the pipeline compiles
// keep theirs): queued once per key, its entry parsed like a pak entry and kept for the run (an overlay of the pak,
// nx_program_find). The guest's code and constants are copied when queued. NX_SHADER_XLATE=0 turns it off (nx.py run
// does, unless --xlate: a run reproduces its misses); any other value or unset is on (nx.py play, nxhub).
#define XLATE_TAB 8192
#define XLATE_THREADS 2
typedef struct XJob {
    uint64_t key;
    int state;                      // 0 queued, 1 translating, 2 done, 3 failed
    NxsJob job;
    uint8_t *code, *c1;             // (copies)
    NxsTex tex[64];
    NxProgram *prog;
    struct XJob *next;
} XJob;
static XJob *xlate_tab[XLATE_TAB];
static XJob *xlate_head, *xlate_tail;
static int xlate_n, xlate_threads;
static pthread_mutex_t xlate_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t xlate_work = PTHREAD_COND_INITIALIZER, xlate_done = PTHREAD_COND_INITIALIZER;
static _Atomic uint32_t xlate_gen;

bool nx_shader_fallback_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("NX_SHADER_XLATE");
        on = !e || strcmp(e, "0") != 0;
#ifdef NX_NO_XLATE  // (iOS, or no spirv-cross: CMakeLists.txt)
        on = 0;
#endif
        LOG("[shader] fallback %s\n", on ? "on: a stage the pak lacks is translated while the game runs"
                                         : "off (NX_SHADER_XLATE=0): a stage the pak lacks is skipped and logged");
    }
    return on;
}

uint32_t nx_shader_gen(void) { return atomic_load(&xlate_gen); }

static XJob **xlate_slot(uint64_t key) {  // (under xlate_lock) the key's slot: its job, or the empty slot for it
    uint32_t s = (uint32_t)(key ^ (key >> 29)) & (XLATE_TAB - 1);
    for (uint32_t n = 0; n < XLATE_TAB; n++, s = (s + 1) & (XLATE_TAB - 1))
        if (!xlate_tab[s] || xlate_tab[s]->key == key) return &xlate_tab[s];
    return NULL;
}

static const NxProgram *fallback_find(uint64_t key) {
    if (!xlate_n) return NULL;
    pthread_mutex_lock(&xlate_lock);
    XJob **s = xlate_slot(key);
    const NxProgram *p = s && *s && (*s)->state == 2 ? (*s)->prog : NULL;
    pthread_mutex_unlock(&xlate_lock);
    return p;
}

uint8_t *nx_entry_to_msl(uint8_t *e, uint32_t *size, char *msg, size_t cap);  // (metal/xlate_msl.cpp)
static void xlate_run(XJob *j) {
    static const char *const names[] = {"vs", "fs", "gs", "ts", "ms", "cs"};
    uint64_t t0 = os_host_now_ns();
    char msg[256], notes[1024];
    uint32_t size = 0;
#ifdef NX_NO_XLATE
    uint8_t *e = NULL;
    snprintf(msg, sizeof msg, "no translator in this build");
#else
    uint8_t *e = nxs_translate(&j->job, &size, msg, sizeof msg, notes, sizeof notes);
#ifdef __APPLE__
    if (e) e = nx_entry_to_msl(e, &size, msg, sizeof msg);
#endif
#endif
    double ms = (double)(os_host_now_ns() - t0) / 1e6;
    if (e) {
        if (getenv("NX_SHADER_XLATE_DUMP")) {  // (debug) each entry as shader_xlate/<key>.entry: compare with nxxlate's
            char path[64];
            mkdir("shader_xlate", 0755);
            snprintf(path, sizeof path, "shader_xlate/%016llx.entry", (unsigned long long)j->key);
            FILE *f = fopen(path, "wb");
            if (f) { fwrite(e, 1, size, f); fclose(f); }
        }
        j->prog = pak_parse(j->key, e, size);  // (the entry stays: the program points into it)
        LOG("[shader] fallback: %s %016llx translated in %.1f ms\n", names[j->job.stage], (unsigned long long)j->key, ms);
    } else {
        LOG("[shader] fallback: %s %016llx can't be translated: %s\n", names[j->job.stage], (unsigned long long)j->key, msg);
        redline("shader can't be translated", "%s %016llx", names[j->job.stage], (unsigned long long)j->key);
    }
    free(j->code);
    free(j->c1);
    j->code = j->c1 = NULL;
}

static void *xlate_worker(void *arg) {
    (void)arg;
    pthread_mutex_lock(&xlate_lock);
    for (;;) {
        while (!xlate_head) pthread_cond_wait(&xlate_work, &xlate_lock);
        XJob *j = xlate_head;
        xlate_head = j->next;
        if (!xlate_head) xlate_tail = NULL;
        j->next = NULL;
        if (j->state != 0) continue;
        j->state = 1;
        pthread_mutex_unlock(&xlate_lock);
        xlate_run(j);
        pthread_mutex_lock(&xlate_lock);
        j->state = j->prog ? 2 : 3;
        atomic_fetch_add(&xlate_gen, 1);
        pthread_cond_broadcast(&xlate_done);
    }
    return NULL;
}

static uint8_t *copy_guest(uint64_t addr, uint64_t size) {
    if (!size) return NULL;
    uint8_t *p = malloc(size);
    if (p) memcpy(p, (const void *)GP(addr), size);
    return p;
}

static const NxProgram *fallback_impl(uint64_t key, const NxXlateReq *r, bool wait);
const NxProgram *nx_shader_fallback(uint64_t key, const NxXlateReq *r, bool wait) {
    if (!nx_shader_fallback_on()) return NULL;
    return fallback_impl(key, r, wait);
}
// A pak stage translated without a fact its draws show (an image the pak entry moves as raw bits, bound with a float
// format): translated again with what is bound now, waited for, whatever NX_SHADER_XLATE says - not a miss to
// reproduce but a correction (the same every run). The caller keeps the result for the key.
const NxProgram *nx_shader_retranslate(uint64_t key, const NxXlateReq *r) { return fallback_impl(key, r, true); }
static const NxProgram *fallback_impl(uint64_t key, const NxXlateReq *r, bool wait) {
    pthread_mutex_lock(&xlate_lock);
    XJob **s = xlate_slot(key);
    if (!s) { pthread_mutex_unlock(&xlate_lock); return NULL; }  // (8192 stages translated: enough for a run)
    XJob *j = *s;
    if (!j) {
        j = calloc(1, sizeof *j);
        j->key = key;
        j->code = copy_guest(r->code->addr, r->code->size);
        j->c1 = copy_guest(r->code->c1_addr, r->code->c1_size);
        j->job.stage = r->stage;
        j->job.code = j->code;
        j->job.code_size = (uint32_t)r->code->size;
        j->job.c1 = j->c1;
        j->job.c1_size = (uint32_t)r->code->c1_size;
        j->job.native = r->code->native;
        int nk = r->stage == STAGE_VERTEX || r->stage == STAGE_MESH ? 32 : r->stage == STAGE_FRAGMENT || r->stage == STAGE_GEOMETRY ? 8 : 0;
        for (int i = 0; i < nk; i++) j->job.kinds[i] = (r->code->sph_mask >> i) & 1 || r->kinds[i] == 8 ? r->kinds[i] : 0;
        for (int i = 0; i < 3; i++) j->job.local[i] = r->local[i];
        j->job.shared = r->shared;
        j->job.ntex = r->ntex < 64 ? r->ntex : 64;
        memcpy(j->tex, r->tex, sizeof *j->tex * (size_t)j->job.ntex);
        j->job.tex = j->tex;
        *s = j;
        xlate_n++;
        if (wait) {  // (a one-shot target: ahead of the queue)
            j->next = xlate_head;
            xlate_head = j;
            if (!xlate_tail) xlate_tail = j;
        } else {
            if (xlate_tail) xlate_tail->next = j; else xlate_head = j;
            xlate_tail = j;
        }
        for (; xlate_threads < XLATE_THREADS; xlate_threads++) {
            pthread_t t;
            pthread_attr_t a;
            pthread_attr_init(&a);
            pthread_attr_setstacksize(&a, 16u << 20);  // (the translator recurses over the program's structure)
            if (pthread_create(&t, &a, xlate_worker, NULL) == 0) pthread_detach(t);
            pthread_attr_destroy(&a);
        }
        pthread_cond_signal(&xlate_work);
    } else if (wait && j->state == 0 && xlate_head != j) {  // (queued behind others: moved ahead)
        for (XJob *q = xlate_head; q; q = q->next)
            if (q->next == j) {
                q->next = j->next;
                if (xlate_tail == j) xlate_tail = q;
                j->next = xlate_head;
                xlate_head = j;
                break;
            }
    }
    // wait: until it lands, 3 s at most - a translation that doesn't end must not stop the frame for good (the draw is
    // then skipped like any miss; the worker still finishes it, if it does)
    for (int ms = 0; wait && j->state < 2 && ms < 3000; ms++) {
        pthread_mutex_unlock(&xlate_lock);
#ifdef _WIN32
        Sleep(1);
#else
        usleep(1000);
#endif
        pthread_mutex_lock(&xlate_lock);
    }
    if (wait && j->state < 2) {
        static int told;
        if (!told++) LOG("[shader] fallback: %016llx still translating after 3 s: the one-shot draw is skipped\n",
                             (unsigned long long)key);
    }
    const NxProgram *p = j->state == 2 ? j->prog : NULL;
    pthread_mutex_unlock(&xlate_lock);
    return p;
}
