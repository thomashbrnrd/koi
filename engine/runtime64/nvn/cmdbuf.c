// NVN command buffers: commands are recorded into the guest-provided command memory as CmdRec
// records, so the game's own memory management and out-of-memory callbacks work as designed.
// A command handle is the guest address of a list's first record.
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "nvn.h"
#include "astc.h"
#include "redline.h"

#define JUMP_RESERVE (sizeof(CmdRec) + 8)

static NvnCmdBuf *cb_of(uint64_t guest) { return HOST(NvnCmdBuf, guest); }

NVN(nvnCommandBufferInitialize) {
    NvnCmdBuf *cb = calloc(1, sizeof *cb);
    cb->guest = A(0);
    SET_HOST(A(0), cb);
    RET(1);
}
// Overflow chunks (rec): host memory - only the runtime reads records, and guest addresses are host addresses - so
// they don't use up the HLE heap (BotW initializes and finalizes command buffers all the time: 3584 chunks ran it
// out). A chunk is never reused while its command buffer lives: games replay recorded lists for many frames
// (Toad's display lists; reusing chunks round robin overwrote them - red sky, black models). Nor when the buffer is
// finalized: as in NVN, a list stays valid as long as its command memory does, whatever became of the buffer, and
// Toad replays lists of finalized buffers on and on - also after long pauses (a timer, "unused for 600 presents",
// freed chunks while the pause menu was open: the level's lists crashed when it closed). A chunk is the command
// memory we added to the game's, so it goes when the game's would have:
//   - the jump that enters it was overwritten: it sat in the game's command memory (or in a chunk that is gone),
//     and the game has reused that memory - the list is gone;
//   - or the memory pool the buffer recorded into was finalized.
// A chunk some list starts in (its handle points into it: the game keeps that) has only the second way out.
// Chunks are 64 KB aligned, a multiple of 64 KB, with the header at the start: any address in one finds it.
typedef struct OvfChunk {
    struct OvfChunk *next;
    uint64_t size;
    uint64_t entry;   // the CMD_JUMP record that enters it (guest memory or another chunk; 0: none)
    void *pool;       // the NvnPool of the buffer's command memory when it was made (NULL: none / finalized)
    bool has_start;   // a list starts in it
    bool pool_gone;   // that pool was finalized
} OvfChunk;
#define OVF_ALIGN 0x10000ull
#define OVF_MAX 0x100000
static OvfChunk *ovf_grave;  // (the chunks of finalized buffers)
static uint32_t ovf_grave_n, ovf_grave_kept;  // its length; and what the last collection left in it
static OsMutex ovf_lock = OS_MUTEX_INIT;
// 64 KB window -> its chunk (open addressing; ovf_lock): never reading memory that may not be a chunk
#define OVF_TABLE 65536
static struct { uint64_t win; OvfChunk *k; } ovf_table[OVF_TABLE];
static void ovf_map(OvfChunk *k, bool add) {  // (ovf_lock held)
    uint64_t a = (uint64_t)(uintptr_t)k;
    for (uint64_t w = a >> 16; w < (a + k->size) >> 16; w++) {
        uint32_t h = (uint32_t)(w * 0x9E3779B97F4A7C15ull >> 48);
        for (;; h = (h + 1) & (OVF_TABLE - 1)) {
            if (add ? ovf_table[h].win <= 1 : ovf_table[h].win == w) {
                ovf_table[h].win = add ? w : 1;  // (1: deleted, keeps probe chains)
                ovf_table[h].k = add ? k : NULL;
                break;
            }
            if (!add && !ovf_table[h].win) break;
        }
    }
}
static OvfChunk *ovf_find(uint64_t p) {  // (ovf_lock held) the chunk holding p, or NULL
    uint64_t w = p >> 16;
    for (uint32_t h = (uint32_t)(w * 0x9E3779B97F4A7C15ull >> 48); ovf_table[h].win; h = (h + 1) & (OVF_TABLE - 1))
        if (ovf_table[h].win == w) return ovf_table[h].k;
    return NULL;
}
static bool ovf_reachable(OvfChunk *k) {  // (ovf_lock held)
    if (k->pool_gone) return false;
    if (k->has_start || !k->entry) return true;  // (the game holds a handle into it: until the pool goes)
    uint64_t e = k->entry, lo = (uint64_t)(uintptr_t)(k + 1), hi = (uint64_t)(uintptr_t)k + k->size;
    // A jump in guest memory: inside its live pool's storage the memory is there (the GPU may read it until the
    // pool is finalized), otherwise ask the OS - not for every chunk: VirtualQuery per chunk of a grave of 612
    // was 89% of Toad's CPU.
    const NvnPool *pool = k->pool;
    bool in_pool = pool && e >= pool->storage && e + sizeof(CmdRec) <= pool->storage + pool->size;
    if (e >= GUEST_LO && e < GUEST_HI ? !in_pool && !os_readable(e, sizeof(CmdRec)) : !ovf_find(e)) return false;
    const CmdRec *r = (const CmdRec *)GP(e);
    return r->op == CMD_JUMP && r->x[0] >= lo && r->x[0] < hi;
}
static void ovf_collect(void) {  // (ovf_lock held) frees the finalized buffers' chunks no list can reach
    static int log = -1;
    if (log < 0) log = getenv("NX_LOG_OVF") != NULL;
    for (bool again = true; again;) {  // (a chunk entered from one freed here goes in the next pass)
        again = false;
        for (OvfChunk **p = &ovf_grave; *p;) {
            OvfChunk *d = *p;
            if (ovf_reachable(d)) { p = &d->next; continue; }
            *p = d->next;
            ovf_grave_n--;
            ovf_map(d, false);
            if (log) LOG("[ovf] free chunk %p (%llu bytes, %s)\n", (void *)d, (unsigned long long)d->size,
                         d->pool_gone ? "its pool was finalized" : "the jump into it is gone");
            os_aligned_free(d);
            again = true;
        }
    }
    ovf_grave_kept = ovf_grave_n;
}
static void ovf_bury(OvfChunk *list) {  // (a finalized buffer's chunks)
    os_mutex_lock(&ovf_lock);
    while (list) {
        OvfChunk *n = list->next;
        list->next = ovf_grave;
        ovf_grave = list;
        ovf_grave_n++;
        list = n;
    }
    // Collected once the grave has doubled since the last collection (as a GC heap grows): a chunk is freed late,
    // never early, and the scan costs O(1) per finalized buffer - Toad finalizes buffers all the time and keeps 612
    // chunks (scanning them all on each one fell from 60 to under 1 fps).
    if (ovf_grave_n >= 2 * ovf_grave_kept + 64) ovf_collect();
    if (getenv("NX_LOG_OVF")) {  // (why the finalized buffers' chunks are kept)
        static int n;
        if (n++ % 50 == 0) {
            int total = 0, start = 0, noentry = 0, guest = 0, chained = 0;
            uint64_t bytes = 0;
            for (OvfChunk *k = ovf_grave; k; k = k->next) {
                total++, bytes += k->size;
                if (k->has_start) start++;
                else if (!k->entry) noentry++;
                else if (k->entry >= GUEST_LO && k->entry < GUEST_HI) guest++;
                else chained++;
            }
            LOG("[ovf] kept %d chunks (%llu KB): %d hold a list start, %d no entry, %d entered from guest memory, "
                "%d from a chunk\n", total, (unsigned long long)(bytes >> 10), start, noentry, guest, chained);
        }
    }
    os_mutex_unlock(&ovf_lock);
}
void cmd_ovf_pool_gone(void *pool) {  // (objects.c nvnMemoryPoolFinalize) the lists recorded into it are gone
    os_mutex_lock(&ovf_lock);
    for (uint32_t h = 0; h < OVF_TABLE; h++) {
        OvfChunk *k = ovf_table[h].win > 1 ? ovf_table[h].k : NULL;
        if (k && k->pool == pool) {
            k->pool = NULL;
            k->pool_gone = true;
        }
    }
    ovf_collect();
    os_mutex_unlock(&ovf_lock);
}
static CmdRec *raw_rec(uint64_t at, uint32_t op, uint32_t size) {
    CmdRec *r = (CmdRec *)GP(at);
    memset(r, 0, size < sizeof *r ? size : sizeof *r);  // (a short record clears only itself)
    r->op = op;
    r->size = size;
    return r;
}

// ---- a list's records: host memory (Body), behind a short jump in the game's command memory
// Games size command memory for real NVN's method words, a few per command; our records are a CmdRec each (80 bytes
// and more). Recorded into the game's memory they ran past what it gave each list: Super Mario Odyssey records small
// lists (begin, a state or two, CallCommands, end) into 0x90-byte slots of one pool - out of order, each in a command
// buffer initialized for it, the next frame's before the last frame's are all submitted - and ours, 0xc8-0xf8 bytes,
// ran into the next slot: recording that one overwrote a list still called every frame (exec_list read a list at 0,
// the CALL's handle). So the game's memory holds only a list's first record, a 16-byte jump (op, size, x[0]) - its
// handle, where NVN would have put at least that much - and the records follow in host memory. The game's memory
// management goes on as designed: Used / Free and the out-of-memory callback count what is in its memory, the jumps.
// A list's records live as long as its jump does: they are freed once the game recorded over it, or its memory went
// with its pool (body_sweep, a few lists each time a list ends).
#define REC_SHORT_JUMP 16
#define REC_SHORT_END 8  // (op, size: the executors read nothing else of a CMD_END)
#define BODY_FIRST 1024
#define BODY_MAX 0x100000
typedef struct Body {
    struct Body *more;  // the list's next chunk (NULL: none)
    uint64_t jump;      // (the first chunk) the list's jump in the game's memory
    uint64_t cap;       // bytes after the header
} Body;
static OsMutex body_lock = OS_MUTEX_INIT;
static Body **bodies;  // the ended lists' first chunks (body_lock)
static uint32_t nbodies, cap_bodies, body_cursor;
static void body_free(Body *b) {
    while (b) {
        Body *n = b->more;
        free(b);
        b = n;
    }
}
// A dead list's records may still be read by the backend thread (NX_ASYNC_SUBMIT): a submission queued before it died
// may not be translated yet, and its handle may lead to these records still (cmd_resolve). They go once every job
// queued by then has run.
uint64_t nvn_jobs_queued(void), nvn_jobs_done(void);
static struct { Body *b; uint64_t tag; } *body_dead;
static uint32_t ndead, cap_dead;
static void body_free_later(Body *b) {  // (body_lock)
    uint64_t done = nvn_jobs_done();
    uint32_t k = 0;
    for (uint32_t i = 0; i < ndead; i++)
        if (body_dead[i].tag <= done) body_free(body_dead[i].b);
        else body_dead[k++] = body_dead[i];
    ndead = k;
    if (ndead == cap_dead) {
        cap_dead = cap_dead ? cap_dead * 2 : 256;
        body_dead = realloc(body_dead, cap_dead * sizeof *body_dead);
    }
    body_dead[ndead].b = b;
    body_dead[ndead++].tag = nvn_jobs_queued();
}
static bool body_live(const Body *b) {  // (body_lock) its jump is still there, and still goes to it
    uint64_t j = b->jump;
    if (j >= GUEST_LO && j < GUEST_HI) {
        if (!os_readable(j, REC_SHORT_JUMP)) return false;  // (its pool was finalized)
    } else {  // (in an overflow chunk, when the game gave no memory: is it still there?)
        os_mutex_lock(&ovf_lock);
        bool there = ovf_find(j) != NULL;
        os_mutex_unlock(&ovf_lock);
        if (!there) return false;
    }
    const CmdRec *r = (const CmdRec *)GP(j);
    return r->op == CMD_JUMP && r->x[0] == (uint64_t)(uintptr_t)(b + 1);
}
static void body_ended(Body *b) {
    os_mutex_lock(&body_lock);
    // (a few of the others each time: a game ends as many lists as it records over, so the dead go as fast as they come)
    for (int k = 0; k < 4 && nbodies; k++) {
        if (body_cursor >= nbodies) body_cursor = 0;
        Body *d = bodies[body_cursor];
        if (body_live(d)) { body_cursor++; continue; }
        bodies[body_cursor] = bodies[--nbodies];
        body_free_later(d);
    }
    if (nbodies == cap_bodies) {
        cap_bodies = cap_bodies ? cap_bodies * 2 : 1024;
        bodies = realloc(bodies, cap_bodies * sizeof *bodies);
        if (!bodies) FATAL("out of memory for command lists\n");
    }
    bodies[nbodies++] = b;
    os_mutex_unlock(&body_lock);
}
static Body *body_chunk(uint64_t need, uint64_t prev) {
    uint64_t cap = prev ? (prev * 2 < BODY_MAX ? prev * 2 : BODY_MAX) : BODY_FIRST;
    while (cap < need) cap *= 2;
    Body *b = malloc(sizeof *b + cap);
    if (!b) FATAL("out of memory for a command list\n");
    b->more = NULL;
    b->jump = 0;
    b->cap = cap;
    return b;
}
static CmdRec *body_rec(NvnCmdBuf *cb, uint32_t op, uint32_t size) {
    Body *b = cb->body_at;
    if (cb->body_used + size + JUMP_RESERVE > b->cap) {  // (on in a new chunk)
        Body *n = body_chunk(size + JUMP_RESERVE, b->cap);
        raw_rec((uint64_t)(uintptr_t)(b + 1) + cb->body_used, CMD_JUMP, sizeof(CmdRec))->x[0] = (uint64_t)(uintptr_t)(n + 1);
        b->more = n;
        cb->body_at = b = n;
        cb->body_used = 0;
    }
    CmdRec *r = raw_rec((uint64_t)(uintptr_t)(b + 1) + cb->body_used, op, size);
    cb->body_used += size;
    return r;
}

// ---- (NX_ASYNC_FENCE=ahead) the list a handle was: the game records its next frame's lists in place (BotW: the primary
// list and most of the 1600 it calls, at the same addresses every frame) while the backend thread may still be
// translating the last frame. Recording over a handle that jumps to a list's records notes those records with the jobs
// queued so far; the backend thread, running job J, takes the records current when J was queued (cmd_resolve). Old
// records live on until the jobs before them have run (body_free_later). One version per handle: a frame records a list
// once, and the present throttle keeps the game within a frame of the backend thread.
bool g_cmd_versions;  // (objects.c: NX_ASYNC_FENCE=ahead)
uint64_t g_cmd_job;   // (objects.c, backend thread: the number of the job it runs)
#define RV_TAB 16384
typedef struct { uint64_t h, rec, t; } RvEnt;
static RvEnt rv[RV_TAB];  // (open addressing by handle; h 0: free; rv_lock)
static uint32_t rv_n;
static OsMutex rv_lock = OS_MUTEX_INIT;
static uint32_t rv_slot(uint64_t h) { return (uint32_t)((h >> 4) * 0x9E3779B97F4A7C15ull >> 50); }
static void rv_note(uint64_t at) {  // (a short jump is about to be recorded at `at`)
    const CmdRec *o = (const CmdRec *)GP(at);
    if (o->op != CMD_JUMP || o->size != REC_SHORT_JUMP || (o->x[0] >= GUEST_LO && o->x[0] < GUEST_HI)) return;
    const Body *b = (const Body *)(uintptr_t)o->x[0] - 1;  // (host memory: a body's header, or an overflow chunk's)
    if (b->jump != at) return;
    uint64_t now = nvn_jobs_queued(), done = nvn_jobs_done();
    os_mutex_lock(&rv_lock);
    if (2 * rv_n >= RV_TAB) {  // (the versions no job needs any more go: all jobs queued before them have run)
        static RvEnt keep[RV_TAB];
        uint32_t nk = 0;
        for (uint32_t i = 0; i < RV_TAB; i++) if (rv[i].h && rv[i].t > done) keep[nk++] = rv[i];
        memset(rv, 0, sizeof rv);
        rv_n = 0;
        for (uint32_t i = 0; i < nk; i++) {
            uint32_t s = rv_slot(keep[i].h);
            while (rv[s].h) s = (s + 1) & (RV_TAB - 1);
            rv[s] = keep[i];
            rv_n++;
        }
    }
    uint32_t s = rv_slot(at);
    while (rv[s].h && rv[s].h != at) s = (s + 1) & (RV_TAB - 1);
    if (!rv[s].h || rv[s].t <= done) {  // (else: an older version some job still needs - keep it)
        if (!rv[s].h) rv_n++;
        rv[s].h = at, rv[s].rec = o->x[0], rv[s].t = now;
    }
    os_mutex_unlock(&rv_lock);
}
uint64_t cmd_resolve(uint64_t h) {  // (backend thread) the list at handle h as job g_cmd_job was queued
    if (!g_cmd_versions || !__atomic_load_n(&rv_n, __ATOMIC_ACQUIRE)) return h;
    os_mutex_lock(&rv_lock);
    uint64_t r = h;
    for (uint32_t s = rv_slot(h); rv[s].h; s = (s + 1) & (RV_TAB - 1))
        if (rv[s].h == h) { if (g_cmd_job < rv[s].t) r = rv[s].rec; break; }
    os_mutex_unlock(&rv_lock);
    return r;
}

static void recording_dropped(NvnCmdBuf *cb) {  // (finalized while recording: the list never had a handle)
    body_free(cb->body);
    cb->body = cb->body_at = NULL;
}
NVN(nvnCommandBufferFinalize) {
    NvnCmdBuf *cb = cb_of(A(0));
    if (cb) ovf_bury(cb->ovf_chunks);
    if (cb) recording_dropped(cb);
    free(cb);
    SET_HOST(A(0), 0);
}
NVN(nvnCommandBufferSetDebugLabel) { (void)c; }


// Records outside a list (none: NVN records only between Begin and EndRecording) and lists' jumps go into the game's
// memory; when it runs out there - a jump from where it stands (or from where it stood when its memory was taken
// away: jump_at) to the new memory.
static uint64_t cmd_chain(NvnCmdBuf *cb, uint64_t mem) {  // -> where the jump is (0: none)
    uint64_t at = cb->recording && cb->mem ? cb->mem + cb->used : cb->recording ? cb->jump_at : 0;
    if (at && cb->body) at = 0;  // (a list being recorded goes on in its host records: nothing of it is in the old memory)
    if (at) raw_rec(at, CMD_JUMP, sizeof(CmdRec))->x[0] = mem;
    cb->jump_at = 0;
    return at;
}

NVN(nvnCommandBufferAddCommandMemory) {
    NvnCmdBuf *cb = cb_of(A(0));
    if (!A(1)) {
        // No pool: BotW records a batch of 0 bytes without creating its pool. The memory is replaced by none, as any
        // AddCommandMemory replaces it: the old chunk is the game's to free (it did, and reused it for a sead heap -
        // records written on into it corrupted that heap). Recording takes more through the memory callback / the
        // HLE heap; a list being recorded continues there (jump_at).
        static int n;
        if (!n++) LOG("[nvn] AddCommandMemory without a memory pool (size %llx): no memory\n", (unsigned long long)A(3));
        if (cb->recording && cb->mem) cb->jump_at = cb->mem + cb->used;
        cb->mem = cb->size = cb->used = 0;
        return;
    }
    NvnPool *pool = HOST(NvnPool, A(1));
    cb->pool = pool;  // (its overflow chunks live as long as this pool: OvfChunk)
    uint64_t mem = pool->storage + A(2), size = A(3);
    if (A(2) + size > pool->size) {
        // Never past the pool: BotW runs a ring through one pool, giving 0x20000 bytes at each offset and moving on by
        // what was used. What doesn't fit continues through the memory callback / an HLE heap chunk (rec).
        static int n;
        if (!n++)
            LOG("[nvn] AddCommandMemory past its pool (offset %llx + %llx > %llx): cut to the pool\n",
                (unsigned long long)A(2), (unsigned long long)size, (unsigned long long)pool->size);
        size = A(2) < pool->size ? pool->size - A(2) : 0;
    }
    static int log = -1;  // NX_LOG_CMDMEM=1: every chunk given to a command buffer (whose memory is it?)
    if (log < 0) log = getenv("NX_LOG_CMDMEM") != NULL;
    if (log)
        LOG("[cmdmem] cb %llx: pool %llx +%llx size %llx -> %llx-%llx (lr %llx)\n", (unsigned long long)A(0),
            (unsigned long long)A(1), (unsigned long long)A(2), (unsigned long long)size, (unsigned long long)mem,
            (unsigned long long)(mem + size), (unsigned long long)c->x[30]);
    cmd_chain(cb, mem);
    cb->mem = mem;
    cb->size = size;
    cb->used = 0;
}
NVN(nvnCommandBufferAddControlMemory) { (void)c; }
NVN(nvnCommandBufferGetCommandMemorySize) { RET(cb_of(A(0))->size); }
NVN(nvnCommandBufferGetCommandMemoryUsed) { RET(cb_of(A(0))->used); }
NVN(nvnCommandBufferGetCommandMemoryFree) {
    NvnCmdBuf *cb = cb_of(A(0));
    RET(cb->size > cb->used + JUMP_RESERVE ? cb->size - cb->used - JUMP_RESERVE : 0);
}
NVN(nvnCommandBufferGetControlMemorySize) { RET(0x10000); }
NVN(nvnCommandBufferGetControlMemoryUsed) { RET(0); }
NVN(nvnCommandBufferGetControlMemoryFree) { RET(0x10000); }
NVN(nvnCommandBufferSetMemoryCallback) { cb_of(A(0))->callback = A(1); }
NVN(nvnCommandBufferGetMemoryCallback) { RET(cb_of(A(0))->callback); }
NVN(nvnCommandBufferSetMemoryCallbackData) { cb_of(A(0))->callback_data = A(1); }
NVN(nvnCommandBufferGetMemoryCallbackData) { RET(cb_of(A(0))->callback_data); }
NVN(nvnCommandBufferSetCommandMemoryCallbackEnabled) { (void)c; }

// Reserve `size` bytes in the game's command memory (with room for a jump on after them). May call back into the
// guest for more memory, so callers snapshot their arguments first.
static CmdRec *guest_rec(Cpu *c, NvnCmdBuf *cb, uint32_t op, uint32_t size) {
    // A list's first record (its jump to the host-memory body) is all that goes into the game's memory while a body
    // records the rest, so it needs no room for a chain jump after it. That matters when the game hands a buffer
    // exactly what GetCommandMemoryUsed reported for a list recorded earlier, to record it again where it keeps it
    // (BotW: each shape's vertex bindings into the model's own command memory): asking for more would send the jump,
    // the list's handle, into memory the game's callback lends for a frame instead - the list dies with it.
    uint32_t reserve = op == CMD_JUMP && size == REC_SHORT_JUMP ? 0 : JUMP_RESERVE;
    for (int tries = 0; !cb->mem || cb->used + size + reserve > cb->size; tries++) {
        static int no_cb = -1;  // (experiment) NX_NVN_NO_CMD_CALLBACK=1: never ask the game for more memory
        if (no_cb < 0) no_cb = getenv("NX_NVN_NO_CMD_CALLBACK") != NULL;
        if (!cb->callback || tries == 2 || no_cb) {
            // The game gave no memory (or the callback gave none): continue in an overflow chunk of host memory.
            static int warned;
            // (a new chunk each time - see OvfChunk - 64 KB, doubling for a buffer that keeps overflowing)
            uint64_t chunk = cb->ovf_next ? cb->ovf_next : OVF_ALIGN;
            while (chunk < size + reserve + sizeof(OvfChunk)) chunk *= 2;
            if (chunk > OVF_MAX) FATAL("command record of %u bytes\n", size);
            cb->ovf_next = chunk * 2 < OVF_MAX ? chunk * 2 : OVF_MAX;
            if (!warned++) LOG("[nvn] command memory overflow: chaining chunks of host memory\n");
            OvfChunk *k = os_aligned_alloc(chunk, OVF_ALIGN);
            if (!k) FATAL("out of memory for command overflow\n");
            memset(k, 0, sizeof *k);
            k->next = cb->ovf_chunks;
            k->size = chunk;
            k->pool = cb->pool;
            k->entry = cmd_chain(cb, (uint64_t)(uintptr_t)(k + 1));
            os_mutex_lock(&ovf_lock);
            ovf_map(k, true);
            os_mutex_unlock(&ovf_lock);
            cb->ovf_chunks = k;
            chunk -= sizeof(OvfChunk);
            uint64_t mem = (uint64_t)(uintptr_t)(k + 1);
            cb->mem = mem;
            cb->size = chunk;
            cb->used = 0;
            break;
        }
        // callback(cmdbuf, NVN_COMMAND_BUFFER_MEMORY_EVENT_OUT_OF_COMMAND_MEMORY, minSize, data); our caller's
        // arguments are already decoded, and x0-x18 are the guest's to clobber across this call
        c->x[0] = cb->guest;
        c->x[1] = 0;
        c->x[2] = size + reserve;
        c->x[3] = cb->callback_data;
        guest_call(c, cb->callback);
    }
    if (g_cmd_versions && op == CMD_JUMP && size == REC_SHORT_JUMP) rv_note(cb->mem + cb->used);
    CmdRec *r = raw_rec(cb->mem + cb->used, op, size);
    cb->used += size;
    return r;
}
// A record of the list being recorded (its host records) - or, outside a list, in the game's memory.
static CmdRec *rec_sized(Cpu *c, NvnCmdBuf *cb, uint32_t op, uint32_t size) {
    return cb->body ? body_rec(cb, op, size) : guest_rec(c, cb, op, size);
}
static CmdRec *rec(Cpu *c, NvnCmdBuf *cb, uint32_t op, uint32_t extra) {  // (a whole CmdRec and `extra` bytes)
    return rec_sized(c, cb, op, (uint32_t)((sizeof(CmdRec) + extra + 7) & ~7u));
}

NVN(nvnCommandBufferBeginRecording) {
    NvnCmdBuf *cb = cb_of(A(0));
    cb->recording = true;
    recording_dropped(cb);  // (begun again without an end)
    CmdRec *j = guest_rec(c, cb, CMD_JUMP, REC_SHORT_JUMP);  // the list's handle, in the game's memory
    cb->start = (uint64_t)(uintptr_t)j;
    if (cb->start < GUEST_LO || cb->start >= GUEST_HI) {  // (in an overflow chunk: the game will hold a handle into it)
        os_mutex_lock(&ovf_lock);
        OvfChunk *k = ovf_find(cb->start);
        if (k) k->has_start = true;
        os_mutex_unlock(&ovf_lock);
    }
    Body *b = body_chunk(0, 0);
    b->jump = cb->start;
    cb->body = cb->body_at = b;
    cb->body_used = 0;
    __atomic_store_n(&j->x[0], (uint64_t)(uintptr_t)(b + 1), __ATOMIC_RELEASE);
}
NVN(nvnCommandBufferEndRecording) {
    NvnCmdBuf *cb = cb_of(A(0));
    if (cb->body) {
        body_rec(cb, CMD_END, REC_SHORT_END);
        body_ended(cb->body);
        cb->body = cb->body_at = NULL;
    }
    cb->recording = false;
    {   // (NX_LOG_PACE: when each command list is finished - how long before the game submits it)
        static int log = -1;
        if (log < 0) log = getenv("NX_LOG_PACE") != NULL;
        extern uint64_t nvn_pace_now_rel(void);
        KThread *kt = kernel_current_thread();
        if (log) LOG("[frame] EndRecording %llx by guest %llu at %+.2f ms\n", (unsigned long long)cb->start,
                     kt ? (unsigned long long)kt->id : 0ull, (int64_t)nvn_pace_now_rel() / 1e6);
    }
    RET(cb->start);
}
NVN(nvnCommandBufferIsRecording) { RET(cb_of(A(0))->recording); }

// ---- generic recorders
typedef struct { uint64_t x[8]; float f[4]; } Snap;
static Snap snap_args(const NvnArgs *a) {
    Snap s;
    memcpy(s.x, a->x, sizeof s.x);
    memcpy(s.f, a->f, sizeof s.f);
    return s;
}
#define snap(c) snap_args(na)  // (every caller has the decoded arguments `na` in scope)
static CmdRec *record(Cpu *c, uint32_t op, uint32_t extra, Snap *s) {
    CmdRec *r = rec(c, cb_of(s->x[0]), op, extra);
    memcpy(r->x, s->x + 1, sizeof r->x);
    memcpy(r->f, s->f, sizeof r->f);
    return r;
}
// record with a copy of `len` bytes from the guest pointer in argument `arg`
static CmdRec *record_copy_(Cpu *c, NvnArgs *na, uint32_t op, int arg, uint32_t len) {
    Snap s = snap(c);
    CmdRec *r = record(c, op, len, &s);
    if (s.x[arg] && len) memcpy(r->extra, GP(s.x[arg]), len);
    if (g_arm32 && (op == CMD_BIND_VERTEX_BUFFERS || op == CMD_BIND_UNIFORM_BUFFERS || op == CMD_BIND_STORAGE_BUFFERS))
        for (uint32_t i = 12; i < len; i += 16) memset((uint8_t *)r->extra + i, 0, 4);  // (the size has 4 bytes, then anything)
    return r;
}
#define record_copy(c, op, arg, len) record_copy_(c, na, op, arg, len)
#define PLAIN(name, op) NVN(name) { Snap s = snap(c); record(c, op, 0, &s); }

// ---- state binding
NVN(nvnCommandBufferBindProgram) {
    Snap s = snap(c);
    CmdRec *r = record(c, CMD_BIND_PROGRAM, 0, &s);
    if (ENV("NX_LOG_MESH") && s.x[1]) {
        NvnProgram *pg = HOST(NvnProgram, s.x[1]);
        static uint64_t seen[256];
        static int ns;
        int k = 0;
        uint64_t key = s.x[1] ^ s.x[2] << 56;
        while (k < ns && seen[k] != key) k++;
        if (k == ns && ns < 256 && (pg->stage_mask & 0xC0)) {
            seen[ns++] = key;
            LOG("[mesh] bind program %p bits %#llx stage mask %#x\n", (void *)pg, (unsigned long long)s.x[2], pg->stage_mask);
        }
    }
    r->x[0] = s.x[1] ? (uint64_t)(uintptr_t)HOST(NvnProgram, s.x[1]) : 0;  // host program (NULL: unbind stages)
}
NVN(nvnCommandBufferBindBlendState) { record_copy(c, CMD_BIND_BLEND, 1, 8); }
NVN(nvnCommandBufferBindChannelMaskState) { record_copy(c, CMD_BIND_CHANNEL_MASK, 1, 4); }
NVN(nvnCommandBufferBindColorState) { record_copy(c, CMD_BIND_COLOR, 1, 4); }
NVN(nvnCommandBufferBindDepthStencilState) { record_copy(c, CMD_BIND_DEPTH_STENCIL, 1, 8); }
NVN(nvnCommandBufferBindMultisampleState) { record_copy(c, CMD_BIND_MULTISAMPLE, 1, 0x18); }
NVN(nvnCommandBufferBindPolygonState) { record_copy(c, CMD_BIND_POLYGON, 1, 4); }
NVN(nvnCommandBufferBindVertexAttribState) { record_copy(c, CMD_BIND_VERTEX_ATTRIB, 2, (uint32_t)A(1) * 4); }
NVN(nvnCommandBufferBindVertexStreamState) { record_copy(c, CMD_BIND_VERTEX_STREAM, 2, (uint32_t)A(1) * 8); }

// (cmd, first, count, const NVNbufferRange*) and the single-binding forms
NVN(nvnCommandBufferBindVertexBuffers) { record_copy(c, CMD_BIND_VERTEX_BUFFERS, 3, (uint32_t)A(2) * 16); }
NVN(nvnCommandBufferBindVertexBuffer) {
    Snap s = snap(c);
    CmdRec *r = record(c, CMD_BIND_VERTEX_BUFFERS, 16, &s);
    r->x[0] = s.x[1]; r->x[1] = 1;
    memcpy(r->extra, &s.x[2], 16);
}
// (cmd, stage, first, count, const NVNbufferRange*)
// NX_LOG_UBO: each (stage, first index, count) of uniform buffer bindings once (which constant banks a game uses)
static void ubo_log(uint64_t stage, uint64_t first, uint64_t n) {
    static uint32_t seen[256];
    static int nseen;
    if (!ENV("NX_LOG_UBO")) return;
    uint32_t k = (uint32_t)(stage << 16 | first << 8 | n);
    for (int i = 0; i < nseen; i++) if (seen[i] == k) return;
    if (nseen < 256) seen[nseen++] = k;
    LOG("[ubo] stage %llu index %llu count %llu\n", (unsigned long long)stage, (unsigned long long)first, (unsigned long long)n);
}
NVN(nvnCommandBufferBindUniformBuffers) {
    ubo_log(A(1), A(2), A(3));
    record_copy(c, CMD_BIND_UNIFORM_BUFFERS, 4, (uint32_t)A(3) * 16);
}
NVN(nvnCommandBufferBindUniformBuffer) {
    ubo_log(A(1), A(2), 1);
    Snap s = snap(c);
    CmdRec *r = record(c, CMD_BIND_UNIFORM_BUFFERS, 16, &s);
    r->x[0] = s.x[1]; r->x[1] = s.x[2]; r->x[2] = 1;
    memcpy(r->extra, &s.x[3], 16);
}
#define PUSH_MAX 0x100  // (NVN2's driver takes at most 0x100 bytes a call)
NVN(nvnCommandBufferPushGraphicsConstants) {
    record_copy(c, CMD_PUSH_GRAPHICS_CONSTANTS, 4, (uint32_t)(A(3) < PUSH_MAX ? A(3) : PUSH_MAX) & ~3u);
}
NVN(nvnCommandBufferPushComputeConstants) {
    record_copy(c, CMD_PUSH_COMPUTE_CONSTANTS, 4, (uint32_t)(A(3) < PUSH_MAX ? A(3) : PUSH_MAX) & ~3u);
}
NVN(nvnCommandBufferBindStorageBuffers) { record_copy(c, CMD_BIND_STORAGE_BUFFERS, 4, (uint32_t)A(3) * 16); }
NVN(nvnCommandBufferBindStorageBuffer) {
    Snap s = snap(c);
    CmdRec *r = record(c, CMD_BIND_STORAGE_BUFFERS, 16, &s);
    r->x[0] = s.x[1]; r->x[1] = s.x[2]; r->x[2] = 1;
    memcpy(r->extra, &s.x[3], 16);
}
// (cmd, stage, first, count, const handle*)
// NX_LOG_TEXREG: a bound handle whose pool slot is one the game re-registers (a per-frame ring) but was last registered
// frames ago - a stale descriptor (objects.c register_texture keeps the frames)
uint32_t g_texreg_frame[1 << 20];
uint64_t g_texreg_addr[1 << 20];  // (NX_CHECK_TEXREG: the address a slot's texture had when registered)
uint16_t g_texreg_count[1 << 20];
static void texreg_check(Cpu *c, int stage, uint64_t first, const uint64_t *h, uint64_t n) {
    if (!ENV("NX_LOG_TEXREG")) return;
    uint64_t renderer_present_count(void);
    uint32_t now = (uint32_t)renderer_present_count();
    static int nlog;
    for (uint64_t i = 0; i < n; i++) {
        uint32_t slot = (uint32_t)(h[i] & 0xFFFFF);
        const char *fr = ENV("NX_TEXREG_FRAME");
        const char *bb = ENV("NX_TEXREG_BINDING");  // (every recorded bind of that stage:binding, all frames)
        if ((fr && (uint32_t)atoi(fr) == now) || (bb && atoi(bb) == stage && atoi(strchr(bb, ':') ? strchr(bb, ':') + 1 : "-1") == (int)(first + i)))
            LOG("[texreg] recorded frame %u stage %d binding %llu handle %llx slot %u (registered at %u, cmdbuf %llx lr %llx)\n", now,
                stage, (unsigned long long)(first + i), (unsigned long long)h[i], slot, g_texreg_frame[slot],
                (unsigned long long)c->x[0], (unsigned long long)c->x[30]);
        const char *w = ENV("NX_LOG_TEXREG");
        if (atoi(w) == (int)slot && w[0] != '-')
            LOG("[texreg] bind (recorded) frame %u stage %d binding %llu handle %llx (slot registered at %u, lr %llx)\n", now, stage,
                (unsigned long long)(first + i), (unsigned long long)h[i], g_texreg_frame[slot], (unsigned long long)c->x[30]);
        if (g_texreg_count[slot] >= 2 && now - g_texreg_frame[slot] > 2 && nlog++ < 200)
            LOG("[texreg] STALE frame %u stage %d binding %llu handle %llx: slot %u last registered at frame %u (lr %llx)\n", now,
                stage, (unsigned long long)(first + i), (unsigned long long)h[i], slot, g_texreg_frame[slot],
                (unsigned long long)c->x[30]);
    }
}
NVN(nvnCommandBufferBindTextures) {
    texreg_check(c, (int)A(1), A(2), (const uint64_t *)AP(4), A(3));
    record_copy(c, CMD_BIND_TEXTURES, 4, (uint32_t)A(3) * 8);
}
NVN(nvnCommandBufferBindTexture) {
    texreg_check(c, (int)A(1), A(2), &A(3), 1);
    Snap s = snap(c);
    CmdRec *r = record(c, CMD_BIND_TEXTURES, 8, &s);
    r->x[0] = s.x[1]; r->x[1] = s.x[2]; r->x[2] = 1;
    memcpy(r->extra, &s.x[3], 8);
}
NVN(nvnCommandBufferBindImages) { record_copy(c, CMD_BIND_IMAGES, 4, (uint32_t)A(3) * 8); }
NVN(nvnCommandBufferBindImage) {
    Snap s = snap(c);
    CmdRec *r = record(c, CMD_BIND_IMAGES, 8, &s);
    r->x[0] = s.x[1]; r->x[1] = s.x[2]; r->x[2] = 1;
    memcpy(r->extra, &s.x[3], 8);
}
// Separate textures and samplers have binding tables of their own (cbuf 2 after the combined textures and the
// images: the backends' SEPTEX_HANDLE_BASE / SEPSMP_HANDLE_BASE). They went into the combined texture slots, and the
// samplers nowhere: Unreal binds every texture so - Pikmin 4's screens drew with no textures.
static void sepbind_log(Cpu *c, const char *what, uint64_t stage, uint64_t first, const uint64_t *h, uint64_t n) {
    static int on = -1, nlog;  // NX_LOG_SEPBIND=1: the first 400 separate texture / sampler binds
    if (on < 0) on = getenv("NX_LOG_SEPBIND") != NULL;
    if (!on || nlog++ >= 400) return;
    LOG("[sepbind] %s stage %llu first %llu:", what, (unsigned long long)stage, (unsigned long long)first);
    for (uint64_t i = 0; i < n && i < 8; i++) LOG(" %llx", (unsigned long long)h[i]);
    LOG(" (lr %llx)\n", (unsigned long long)c->x[30]);
}
NVN(nvnCommandBufferBindSeparateTextures) {
    sepbind_log(c, "textures", A(1), A(2), (const uint64_t *)AP(4), A(3));
    record_copy(c, CMD_BIND_SEPARATE_TEXTURES, 4, (uint32_t)A(3) * 8);
}
NVN(nvnCommandBufferBindSeparateTexture) {
    sepbind_log(c, "texture", A(1), A(2), &A(3), 1);
    Snap s = snap(c);
    CmdRec *r = record(c, CMD_BIND_SEPARATE_TEXTURES, 8, &s);
    r->x[0] = s.x[1]; r->x[1] = s.x[2]; r->x[2] = 1;
    memcpy(r->extra, &s.x[3], 8);
}
NVN(nvnCommandBufferBindSeparateSamplers) {
    sepbind_log(c, "samplers", A(1), A(2), (const uint64_t *)AP(4), A(3));
    record_copy(c, CMD_BIND_SEPARATE_SAMPLERS, 4, (uint32_t)A(3) * 8);
}
NVN(nvnCommandBufferBindSeparateSampler) {
    sepbind_log(c, "sampler", A(1), A(2), &A(3), 1);
    Snap s = snap(c);
    CmdRec *r = record(c, CMD_BIND_SEPARATE_SAMPLERS, 8, &s);
    r->x[0] = s.x[1]; r->x[1] = s.x[2]; r->x[2] = 1;
    memcpy(r->extra, &s.x[3], 8);
}
// NVN 55's Deferred binds (totk): the same arguments, but the handles / ranges are read from the pointer when the
// command runs instead of when it is recorded. Copied at recording as the plain binds are, and copied again when the
// command runs (cmd_refresh_deferred): totk records its movie's bind once, with a placeholder texture, and puts each
// frame's textures in the array afterwards - copied only at recording, the movie was the placeholder (black, white).
// (Unimplemented, they bound nothing: totk's post-processing sampled empty slots.)
static void record_deferred_(Cpu *c, NvnArgs *na, uint32_t op, uint32_t len) {
    CmdRec *r = record_copy_(c, na, op, 4, len);
    r->x[5] = len;
    r->x[6] = CMD_DEFERRED_TAG;
}
#define record_deferred(c, op, len) record_deferred_(c, na, op, len)
void cmd_deferred_gone(const CmdRec *r) {
    static int n;
    if (n++ < 5) LOG("[nvn] deferred bind (op %u): its array at %llx (%llu bytes) is unmapped when it runs; the recorded copy is used\n",
                     r->op, (unsigned long long)r->x[3], (unsigned long long)r->x[5]);
}
NVN(nvnCommandBufferBindUniformBuffersDeferred) { record_deferred(c, CMD_BIND_UNIFORM_BUFFERS, (uint32_t)A(3) * 16); }
NVN(nvnCommandBufferBindStorageBuffersDeferred) { record_deferred(c, CMD_BIND_STORAGE_BUFFERS, (uint32_t)A(3) * 16); }
NVN(nvnCommandBufferBindTexturesDeferred) {
    texreg_check(c, (int)A(1), A(2), (const uint64_t *)AP(4), A(3));
    record_deferred(c, CMD_BIND_TEXTURES, (uint32_t)A(3) * 8);
}
NVN(nvnCommandBufferBindImagesDeferred) { record_deferred(c, CMD_BIND_IMAGES, (uint32_t)A(3) * 8); }
NVN(nvnCommandBufferBindSeparateTexturesDeferred) { record_deferred(c, CMD_BIND_SEPARATE_TEXTURES, (uint32_t)A(3) * 8); }
NVN(nvnCommandBufferBindSeparateSamplersDeferred) { record_deferred(c, CMD_BIND_SEPARATE_SAMPLERS, (uint32_t)A(3) * 8); }
NVN(nvnCommandBufferBindTransformFeedbackBuffers) { redline("NVN call ignored: BindTransformFeedbackBuffers", "-"); (void)c; }
NVN(nvnCommandBufferBindTransformFeedbackBuffer) { redline("NVN call ignored: BindTransformFeedbackBuffer", "-"); (void)c; }
NVN(nvnCommandBufferBindCoverageModulationTable) { redline("NVN call ignored: BindCoverageModulationTable", "-"); (void)c; }

NVN(nvnCommandBufferSetTexturePool) {
    Snap s = snap(c);
    CmdRec *r = record(c, CMD_SET_TEXTURE_POOL, 0, &s);
    r->x[0] = (uint64_t)(uintptr_t)HOST(NvnDescPool, s.x[1]);
}
NVN(nvnCommandBufferSetSamplerPool) {
    Snap s = snap(c);
    CmdRec *r = record(c, CMD_SET_SAMPLER_POOL, 0, &s);
    r->x[0] = (uint64_t)(uintptr_t)HOST(NvnDescPool, s.x[1]);
}

// SetRenderTargets(cmd, n, colors[], colorViews[], depth, depthView)
// extra: { u64 tex[8]; NvnTextureView views[8]; u8 has_view[8]; u64 depth; NvnTextureView dview; u8 has_dview }
typedef struct {
    uint64_t tex[8];
    NvnTextureView views[8];
    uint8_t has_view[8];
    uint64_t depth;
    NvnTextureView dview;
    uint8_t has_dview;
} RtRec;
NVN(nvnCommandBufferSetRenderTargets) {
    Snap s = snap(c);
    int n = (int)s.x[1];
    if (n > 8) n = 8;
    RtRec rt = {0};
    for (int i = 0; i < n; i++) {
        uint64_t color = s.x[2] ? LDPTR(s.x[2], i) : 0, view = s.x[3] ? LDPTR(s.x[3], i) : 0;
        rt.tex[i] = color ? (uint64_t)(uintptr_t)HOST(NvnTexture, color) : 0;
        if (view) { rt.has_view[i] = 1; memcpy(&rt.views[i], GP(view), sizeof(NvnTextureView)); }
    }
    rt.depth = s.x[4] ? (uint64_t)(uintptr_t)HOST(NvnTexture, s.x[4]) : 0;
    if (s.x[5]) { rt.has_dview = 1; memcpy(&rt.dview, GP(s.x[5]), sizeof(NvnTextureView)); }
    if (ENV("NX_LOG_RT_LIST")) {  // (debug) each texture drawn into, once: which of them the CPU could read (pitch-linear
        static uint64_t seen[512];  // flags 0x10/0x40, a CPU-visible pool) - the GPU's output never reaches guest memory
        static int nseen;
        for (int i = 0; i <= n; i++) {
            const NvnTexture *t = (const NvnTexture *)(uintptr_t)(i < n ? rt.tex[i] : rt.depth);
            int k = 0;
            if (!t) continue;
            while (k < nseen && seen[k] != (uint64_t)(uintptr_t)t) k++;
            if (k < nseen || nseen == 512) continue;
            seen[nseen++] = (uint64_t)(uintptr_t)t;
            LOG("[rtlist] %s %ux%ux%u fmt %#x flags %#x levels %u addr %llx pool flags %#x stride %llu '%s'\n",
                i < n ? "color" : "depth", t->width, t->height, t->depth, t->format, t->flags, t->levels,
                (unsigned long long)t->addr, t->pool ? t->pool->flags : 0, (unsigned long long)t->stride, t->label);
        }
    }
    CmdRec *r = record(c, CMD_SET_RENDER_TARGETS, sizeof rt, &s);
    r->x[0] = (uint64_t)n;
    memcpy(r->extra, &rt, sizeof rt);
}

// viewports/scissors/depth ranges
NVN(nvnCommandBufferSetViewports) { record_copy(c, CMD_SET_VIEWPORTS, 3, (uint32_t)A(2) * 16); }
NVN(nvnCommandBufferSetViewport) {
    Snap s = snap(c);
    CmdRec *r = record(c, CMD_SET_VIEWPORTS, 16, &s);
    float v[4] = {(float)(int32_t)s.x[1], (float)(int32_t)s.x[2], (float)(int32_t)s.x[3], (float)(int32_t)s.x[4]};
    r->x[0] = 0; r->x[1] = 1;
    memcpy(r->extra, v, 16);
}
NVN(nvnCommandBufferSetScissors) {
    if (ENV("NX_LOG_SCISSOR")) {  // (debug) the rectangles and the caller
        const int32_t *v = (const int32_t *)AP(3);
        LOG("[scissor] first %d count %d: %d %d %d %d (lr %llx)\n", (int)A(1), (int)A(2), v[0], v[1], v[2], v[3],
            (unsigned long long)c->x[30]);
    }
    record_copy(c, CMD_SET_SCISSORS, 3, (uint32_t)A(2) * 16);
}
NVN(nvnCommandBufferSetScissor) {
    Snap s = snap(c);
    CmdRec *r = record(c, CMD_SET_SCISSORS, 16, &s);
    int32_t v[4] = {(int32_t)s.x[1], (int32_t)s.x[2], (int32_t)s.x[3], (int32_t)s.x[4]};
    if (ENV("NX_LOG_SCISSOR"))
        LOG("[scissor] single: %d %d %d %d (lr %llx)\n", v[0], v[1], v[2], v[3], (unsigned long long)c->x[30]);
    r->x[0] = 0; r->x[1] = 1;
    memcpy(r->extra, v, 16);
}
NVN(nvnCommandBufferSetDepthRanges) { record_copy(c, CMD_SET_DEPTH_RANGES, 3, (uint32_t)A(2) * 8); }
NVN(nvnCommandBufferSetDepthRange) {
    Snap s = snap(c);
    CmdRec *r = record(c, CMD_SET_DEPTH_RANGES, 8, &s);
    r->x[0] = 0; r->x[1] = 1;
    memcpy(r->extra, s.f, 8);
}
NVN(nvnCommandBufferSetBlendColor) { record_copy(c, CMD_SET_BLEND_COLOR, 1, 16); }
NVN(nvnCommandBufferSetStencilRef) { Snap s = snap(c); CmdRec *r = record(c, CMD_SET_STENCIL, 0, &s); r->x[6] = 0; }
NVN(nvnCommandBufferSetStencilMask) { Snap s = snap(c); CmdRec *r = record(c, CMD_SET_STENCIL, 0, &s); r->x[6] = 1; }
NVN(nvnCommandBufferSetStencilValueMask) { Snap s = snap(c); CmdRec *r = record(c, CMD_SET_STENCIL, 0, &s); r->x[6] = 2; }
PLAIN(nvnCommandBufferSetPrimitiveRestart, CMD_SET_PRIMITIVE_RESTART)
PLAIN(nvnCommandBufferSetAlphaRef, CMD_SET_ALPHA_REF)
PLAIN(nvnCommandBufferSetDepthBounds, CMD_SET_DEPTH_BOUNDS)
PLAIN(nvnCommandBufferSetPolygonOffsetClamp, CMD_SET_POLYGON_OFFSET)
PLAIN(nvnCommandBufferSetLineWidth, CMD_SET_LINE_WIDTH)
PLAIN(nvnCommandBufferSetPointSize, CMD_SET_POINT_SIZE)
PLAIN(nvnCommandBufferSetSampleMask, CMD_SET_SAMPLE_MASK)
// Occlusion culling (Super Mario Odyssey): ResetCounter(SAMPLES_PASSED), a bounding box, ReportCounter(SAMPLES_PASSED,
// slot); then SetRenderEnableConditional(mode, slot) before the object's draws and SetRenderEnable(true) after
// (vulkan/exec.c occlusion).
PLAIN(nvnCommandBufferSetRenderEnable, CMD_SET_RENDER_ENABLE)
PLAIN(nvnCommandBufferSetRenderEnableConditional, CMD_SET_RENDER_ENABLE_COND)
PLAIN(nvnCommandBufferSetDepthClamp, CMD_SET_DEPTH_CLAMP)
NVN(nvnCommandBufferSetRasterizerDiscard) { if (A(1)) redline("NVN call ignored: SetRasterizerDiscard(true)", "-"); }
NVN(nvnCommandBufferSetConservativeRasterEnable) { if (A(1)) redline("NVN call ignored: SetConservativeRasterEnable(true)", "-"); }
NVN(nvnCommandBufferSetConservativeRasterDilate) { (void)c; }
NVN(nvnCommandBufferSetSubpixelPrecisionBias) { (void)c; }
NVN(nvnCommandBufferSetViewportSwizzles) { redline("NVN call ignored: SetViewportSwizzles", "-"); (void)c; }
NVN(nvnCommandBufferSetStencilCullCriteria) { (void)c; }
NVN(nvnCommandBufferSetColorReductionEnable) { if (A(1)) redline("NVN call ignored: SetColorReductionEnable(true)", "-"); }
NVN(nvnCommandBufferSetColorReductionThresholds) { (void)c; }
NVN(nvnCommandBufferSetTiledCacheAction) { (void)c; }
NVN(nvnCommandBufferSetTiledCacheTileSize) { (void)c; }
NVN(nvnCommandBufferSetShaderScratchMemory) { (void)c; }
NVN(nvnCommandBufferSetPatchSize) { redline("NVN call ignored: SetPatchSize", "-"); (void)c; }
NVN(nvnCommandBufferSetInnerTessellationLevels) { redline("NVN call ignored: SetInnerTessellationLevels", "-"); (void)c; }
NVN(nvnCommandBufferSetOuterTessellationLevels) { redline("NVN call ignored: SetOuterTessellationLevels", "-"); (void)c; }
NVN(nvnCommandBufferSetProgramSubroutines) { redline("NVN call ignored: SetProgramSubroutines", "-"); (void)c; }
NVN(nvnCommandBufferSaveZCullData) { (void)c; }
NVN(nvnCommandBufferRestoreZCullData) { (void)c; }

static uint64_t copy_row_stride, copy_image_stride;
NVN(nvnCommandBufferSetCopyRowStride) {
    Snap s = snap(c);
    copy_row_stride = s.x[1];
    CmdRec *r = record(c, CMD_SET_COPY_STRIDES, 0, &s);
    r->x[0] = copy_row_stride; r->x[1] = copy_image_stride;
}
NVN(nvnCommandBufferSetCopyImageStride) {
    Snap s = snap(c);
    copy_image_stride = s.x[1];
    CmdRec *r = record(c, CMD_SET_COPY_STRIDES, 0, &s);
    r->x[0] = copy_row_stride; r->x[1] = copy_image_stride;
}
NVN(nvnCommandBufferGetCopyRowStride) { RET(copy_row_stride); }
NVN(nvnCommandBufferGetCopyImageStride) { RET(copy_image_stride); }

// ---- clears
NVN(nvnCommandBufferClearColor) {
    {   // (debug) NX_LOG_CLEAR_CALLERS=1: where the game clears each target index from (distinct call sites)
        static int on = -1, n;
        static uint64_t seen[64];
        if (on < 0) on = getenv("NX_LOG_CLEAR_CALLERS") != NULL;
        uint64_t lr = c->x[30] ^ (A(1) << 56);
        int k = 0;
        while (on && k < n && seen[k] != lr) k++;
        if (on && k == n && n < 64) { seen[n++] = lr; LOG("[clearcall] index %llu lr %llx\n", (unsigned long long)A(1), (unsigned long long)c->x[30]); }
    }
    record_copy(c, CMD_CLEAR_COLOR, 2, 16);
}
NVN(nvnCommandBufferClearColori) { CmdRec *r = record_copy(c, CMD_CLEAR_COLOR, 2, 16); r->x[5] = 1; }
NVN(nvnCommandBufferClearColorui) { CmdRec *r = record_copy(c, CMD_CLEAR_COLOR, 2, 16); r->x[5] = 2; }
PLAIN(nvnCommandBufferClearDepthStencil, CMD_CLEAR_DEPTH_STENCIL)
// ClearTexture(cmd, texture, view, region, color, mask)
typedef struct { uint64_t tex; NvnTextureView view; uint8_t has_view; int32_t region[6]; float color[4]; } ClearTexRec;
static void clear_texture(Cpu *c, NvnArgs *na, int kind) {
    Snap s = snap(c);
    ClearTexRec ct = {0};
    ct.tex = (uint64_t)(uintptr_t)HOST(NvnTexture, s.x[1]);
    if (s.x[2]) { ct.has_view = 1; memcpy(&ct.view, GP(s.x[2]), sizeof ct.view); }
    if (s.x[3]) memcpy(ct.region, GP(s.x[3]), sizeof ct.region);
    if (s.x[4]) memcpy(ct.color, GP(s.x[4]), 16);
    CmdRec *r = record(c, CMD_CLEAR_TEXTURE, sizeof ct, &s);
    r->x[6] = (uint64_t)kind;
    memcpy(r->extra, &ct, sizeof ct);
}
NVN(nvnCommandBufferClearTexture) { clear_texture(c, na, 0); }
NVN(nvnCommandBufferClearTexturei) { clear_texture(c, na, 1); }
NVN(nvnCommandBufferClearTextureui) { clear_texture(c, na, 2); }
PLAIN(nvnCommandBufferClearBuffer, CMD_CLEAR_BUFFER)
// DiscardColor(cmdbuf, index): the target's contents become undefined. On the Switch a discarded (compressed)
// target reads back cleared; areas the game then leaves undrawn (e.g. a pit after a floor tile falls away) stay
// black there. Treated as a clear to (0,0,0,0) (NX_KEEP_DISCARD=1: old no-op behaviour).
NVN(nvnCommandBufferDiscardColor) {
    static int keep = -1, logged;
    if (keep < 0) keep = getenv("NX_KEEP_DISCARD") != NULL;
    if (logged < 5) { logged++; LOG("[nvn] DiscardColor index %llu%s\n", (unsigned long long)A(1), keep ? " (kept)" : " -> clear"); }
    if (keep) return;
    Snap s = snap(c);
    CmdRec *r = record(c, CMD_CLEAR_COLOR, 16, &s);
    memset(r->extra, 0, 16);
    r->x[2] = 0xF;  // all channels
    r->x[5] = 0;    // float clear
}
NVN(nvnCommandBufferDiscardDepthStencil) { (void)c; }

// ---- draws (all integer arguments fit in x1..x7)
NVN(nvnCommandBufferDrawArrays) { Snap s = snap(c); CmdRec *r = record(c, CMD_DRAW_ARRAYS, 0, &s); r->x[3] = 0; r->x[4] = 1; }
NVN(nvnCommandBufferDrawArraysInstanced) { Snap s = snap(c); record(c, CMD_DRAW_ARRAYS, 0, &s); }
// Debug: NX_TRACE_COUNT=<n> logs the guest call chain of indexed draws with n indices.
static void trace_draw(Cpu *c, uint64_t count) {
    static long want = -2;
    if (want == -2) want = getenv("NX_TRACE_COUNT") ? atol(getenv("NX_TRACE_COUNT")) : -1;
    if (want < 0 || (long)count != want) return;
    static int n;
    if (n++ > 40) return;
    LOG("[trace] draw count %llu\n", (unsigned long long)count);
    rt_guest_backtrace(c);
}

NVN(nvnCommandBufferDrawElements) {
    trace_draw(c, A(3));
    Snap s = snap(c);
    CmdRec *r = record(c, CMD_DRAW_ELEMENTS, 0, &s);
    r->x[4] = 0; r->x[5] = 0; r->x[6] = 1;  // base vertex, base instance, instances
}
NVN(nvnCommandBufferDrawElementsBaseVertex) {
    trace_draw(c, A(3));
    Snap s = snap(c);
    CmdRec *r = record(c, CMD_DRAW_ELEMENTS, 0, &s);
    r->x[5] = 0; r->x[6] = 1;
}
NVN(nvnCommandBufferDrawElementsInstanced) { trace_draw(c, A(3)); Snap s = snap(c); record(c, CMD_DRAW_ELEMENTS, 0, &s); }
PLAIN(nvnCommandBufferDrawArraysIndirect, CMD_DRAW_ARRAYS_INDIRECT)
PLAIN(nvnCommandBufferDrawElementsIndirect, CMD_DRAW_ELEMENTS_INDIRECT)
PLAIN(nvnCommandBufferMultiDrawArraysIndirectCount, CMD_MULTI_DRAW_ARRAYS_INDIRECT)
PLAIN(nvnCommandBufferMultiDrawElementsIndirectCount, CMD_MULTI_DRAW_ELEMENTS_INDIRECT)
NVN(nvnCommandBufferDrawMeshTasks) {
    Snap s = snap(c);
    if (ENV("NX_LOG_MESH")) { static int n; if (n++ < 60) LOG("[mesh] DrawMeshTasks %llx %llx %llx\n", (unsigned long long)s.x[1], (unsigned long long)s.x[2], (unsigned long long)s.x[3]); }
    record(c, CMD_DRAW_MESH_TASKS, 0, &s);
}
NVN(nvnCommandBufferDrawMeshTasksIndirect) {  // (cmdbuf, address of { count, first }, draws: the groups read when translated)
    Snap s = snap(c);
    s.x[3] = 0x4d455348;  // (exec.c draw_mesh)
    record(c, CMD_DRAW_MESH_TASKS, 0, &s);
}
NVN(nvnCommandBufferSetGeometryProcessingMode) {
    if (ENV("NX_LOG_MESH")) { static int n; if (n++ < 40) LOG("[mesh] SetGeometryProcessingMode %llx %llx\n", (unsigned long long)A(1), (unsigned long long)A(2)); }
    (void)c;
}
NVN(nvnCommandBufferBindShadingRateImage) { (void)c; }    // (variable rate shading: a speed-up only)
NVN(nvnCommandBufferShadingRateImagePalette) { (void)c; }
NVN(nvnCommandBufferDrawTransformFeedback) { redline("NVN call ignored: DrawTransformFeedback", "-"); (void)c; }
NVN(nvnCommandBufferDrawTexture) { redline("NVN call ignored: DrawTexture", "-"); (void)c; }
PLAIN(nvnCommandBufferDispatchCompute, CMD_DISPATCH)
PLAIN(nvnCommandBufferDispatchComputeIndirect, CMD_DISPATCH_INDIRECT)
NVN(nvnCommandBufferBeginTransformFeedback) { redline("NVN call ignored: BeginTransformFeedback", "-"); (void)c; }
NVN(nvnCommandBufferEndTransformFeedback) { redline("NVN call ignored: EndTransformFeedback", "-"); (void)c; }
NVN(nvnCommandBufferPauseTransformFeedback) { redline("NVN call ignored: PauseTransformFeedback", "-"); (void)c; }
NVN(nvnCommandBufferResumeTransformFeedback) { redline("NVN call ignored: ResumeTransformFeedback", "-"); (void)c; }

// ---- copies
typedef struct { uint64_t tex; NvnTextureView view; uint8_t has_view; int32_t region[6]; } TexRef;
static void tex_ref(TexRef *t, uint64_t tex, uint64_t view, uint64_t region) {
    t->tex = tex ? (uint64_t)(uintptr_t)HOST(NvnTexture, tex) : 0;
    if (view) { t->has_view = 1; memcpy(&t->view, GP(view), sizeof t->view); }
    if (region) memcpy(t->region, GP(region), sizeof t->region);
}
// (debug) NX_LOG_COPY1X1=1: each copy from or to a 1x1 texture, when recorded (the first 60)
static void copy1x1_log(const char *what, const TexRef *a, const TexRef *b, uint64_t buf) {
    static int on = -1, n;
    if (on < 0) on = getenv("NX_LOG_COPY1X1") != NULL;
    const NvnTexture *x = a && a->tex ? (const NvnTexture *)(uintptr_t)a->tex : NULL;
    const NvnTexture *y = b && b->tex ? (const NvnTexture *)(uintptr_t)b->tex : NULL;
    if (!on || !((x && x->width == 1 && x->height == 1) || (y && y->width == 1 && y->height == 1)) || n++ >= 60) return;
    LOG("[copy1x1] %s: %llx (%ux%u fmt %#x flags %#x) -> %llx (%ux%u fmt %#x flags %#x) buffer %llx\n", what,
        x ? (unsigned long long)x->addr : 0ull, x ? x->width : 0, x ? x->height : 0, x ? x->format : 0, x ? x->flags : 0,
        y ? (unsigned long long)y->addr : 0ull, y ? y->width : 0, y ? y->height : 0, y ? y->format : 0, y ? y->flags : 0,
        (unsigned long long)buf);
}
NVN(nvnCommandBufferCopyBufferToTexture) {  // (cmd, src, dst, dstView, dstRegion, flags)
    Snap s = snap(c);
    TexRef t = {0};
    tex_ref(&t, s.x[2], s.x[3], s.x[4]);
    copy1x1_log("buffer -> texture", NULL, &t, s.x[1]);
    {   // (ASTC stored as BC3: its decode starts now, the backend gets here later. astc.c)
        const NvnTexture *x = t.tex ? (const NvnTexture *)(uintptr_t)t.tex : NULL;
        const FormatInfo *fi = x ? nvn_format_info(x->format) : NULL;
        if (fi && fi->bpb == 16 && fi->bw >= 4 && !(fi->bw & 3) && !(fi->bh & 3) && fi->name && !strncmp(fi->name, "ASTC", 4) && s.x[1] && t.region[5] <= 1) {
            uint32_t w = t.region[3] ? (uint32_t)t.region[3] : x->width, h = t.region[4] ? (uint32_t)t.region[4] : x->height;
            uint32_t wb = (w + fi->bw - 1) / fi->bw, hb = (h + fi->bh - 1) / fi->bh;
            astc_bc_prefetch((const uint8_t *)GP(s.x[1]), copy_row_stride ? copy_row_stride : (uint64_t)wb * 16, wb, hb, fi->bw, fi->bh, x->format >= 0x87);
        }
    }
    CmdRec *r = record(c, CMD_COPY_BUFFER_TO_TEXTURE, sizeof t, &s);
    memcpy(r->extra, &t, sizeof t);
}
NVN(nvnCommandBufferCopyTextureToBuffer) {  // (cmd, src, srcView, srcRegion, dst, flags)
    Snap s = snap(c);
    TexRef t = {0};
    tex_ref(&t, s.x[1], s.x[2], s.x[3]);
    copy1x1_log("texture -> buffer", &t, NULL, s.x[4]);
    CmdRec *r = record(c, CMD_COPY_TEXTURE_TO_BUFFER, sizeof t, &s);
    memcpy(r->extra, &t, sizeof t);
}
NVN(nvnCommandBufferCopyTextureToTexture) {  // (cmd, src, srcView, srcRegion, dst, dstView, dstRegion, flags)
    Snap s = snap(c);
    TexRef t[2] = {{0}};
    tex_ref(&t[0], s.x[1], s.x[2], s.x[3]);
    tex_ref(&t[1], s.x[4], s.x[5], s.x[6]);
    copy1x1_log("texture -> texture", &t[0], &t[1], 0);
    {   // each new value of the flags, once: what the game asks of a copy
        static uint64_t seen[16];
        static int nseen;
        uint64_t fl = s.x[7];
        int k = 0;
        while (k < nseen && seen[k] != fl) k++;
        if (k == nseen && nseen < 16) {
            const NvnTexture *a = (const NvnTexture *)(uintptr_t)t[0].tex, *b = (const NvnTexture *)(uintptr_t)t[1].tex;
            seen[nseen++] = fl;
            LOG("[copy] flags %#llx first on %ux%u fmt %#x -> %ux%u fmt %#x\n", (unsigned long long)fl, a ? a->width : 0, a ? a->height : 0,
                a ? a->format : 0, b ? b->width : 0, b ? b->height : 0, b ? b->format : 0);
        }
    }
    CmdRec *r = record(c, CMD_COPY_TEXTURE_TO_TEXTURE, sizeof t, &s);
    memcpy(r->extra, t, sizeof t);
}
PLAIN(nvnCommandBufferCopyBufferToBuffer, CMD_COPY_BUFFER_TO_BUFFER)
NVN(nvnCommandBufferDownsample) {
    Snap s = snap(c);
    TexRef t[2] = {{0}};
    tex_ref(&t[0], s.x[1], 0, 0);
    tex_ref(&t[1], s.x[2], 0, 0);
    CmdRec *r = record(c, CMD_DOWNSAMPLE, sizeof t, &s);
    memcpy(r->extra, t, sizeof t);
}
// ---- NVN2 DLSS: the upscale is a linear blit of the input rectangle onto the output's (eden-nx2 does the same; the
// console runs a tensor-core network). A parameters object is the game's memory: its setters are kept here by its
// address. The network: its output resolution (the game sizes its render targets from it), always "initialized".
typedef struct { uint64_t key; TexRef in, out, mv, depth; int32_t in_x, in_y, in_w, in_h, out_x, out_y; float jitter[2], mv_scale[2]; bool reset; } DlssParams;
static DlssParams dlss_params[32];
static DlssParams *dlss_of(uint64_t key) {
    for (int i = 0; i < 32; i++) if (dlss_params[i].key == key) return &dlss_params[i];
    for (int i = 0; i < 32; i++) if (!dlss_params[i].key) { dlss_params[i].key = key; return &dlss_params[i]; }
    return &dlss_params[(key >> 4) & 31];  // (more than 32 alive: reuse one)
}
NVN(nvnDlssParametersSetDefaults) { DlssParams *p = dlss_of(A(0)); memset(p, 0, sizeof *p); p->key = A(0); }
NVN(nvnDlssParametersSetInputColor) { tex_ref(&dlss_of(A(0))->in, A(1), A(2), 0); }
NVN(nvnDlssParametersSetOutputColor) { tex_ref(&dlss_of(A(0))->out, A(1), A(2), 0); }
NVN(nvnDlssParametersSetInputSubrectangleSize) { DlssParams *p = dlss_of(A(0)); p->in_w = (int32_t)A(1), p->in_h = (int32_t)A(2); }
NVN(nvnDlssParametersSetInputColorSubrectangleBase) { DlssParams *p = dlss_of(A(0)); p->in_x = (int32_t)A(1), p->in_y = (int32_t)A(2); }
NVN(nvnDlssParametersSetOutputSubrectangleBase) { DlssParams *p = dlss_of(A(0)); p->out_x = (int32_t)A(1), p->out_y = (int32_t)A(2); }
NVN(nvnDlssParametersSetDepth) { tex_ref(&dlss_of(A(0))->depth, A(1), A(2), 0); }
NVN(nvnDlssParametersSetDepthSubrectangleBase) { (void)c; }
NVN(nvnDlssParametersSetMotionVectors) { tex_ref(&dlss_of(A(0))->mv, A(1), A(2), 0); }
NVN(nvnDlssParametersSetMotionVectorSubrectangleBase) { (void)c; }
NVN(nvnDlssParametersSetMotionVectorScale) {  // (params, x, y: what turns the vectors into input pixels)
    Snap s = snap(c);
    DlssParams *p = dlss_of(s.x[0]);
    p->mv_scale[0] = s.f[0], p->mv_scale[1] = s.f[1];
}
NVN(nvnDlssParametersSetHistoryReset) { dlss_of(A(0))->reset = (A(1) & 1) != 0; }
NVN(nvnDlssParametersSetJitterOffset) {  // (params, x, y: the sub-pixel camera offset of this frame, in input pixels)
    Snap s = snap(c);
    DlssParams *p = dlss_of(s.x[0]);
    p->jitter[0] = s.f[0], p->jitter[1] = s.f[1];
}
NVN(nvnDlssParametersSetEvaluationIndex) { (void)c; }
NVN(nvnDlssParametersSetExposureTexture) { static int n; (void)c; if (!n++) LOG("[dlss] the game gives an exposure texture (not passed on)\n"); }
NVN(nvnDlssParametersSetPreExposure) { static int n; (void)c; if (!n++) LOG("[dlss] the game gives a pre-exposure (not passed on)\n"); }
NVN(nvnCommandBufferEvaluateDlss) {  // (cmd, network, parameters)
    Snap s = snap(c);
    const DlssParams *p = dlss_of(s.x[2]);
    const NvnTexture *ot = (const NvnTexture *)(uintptr_t)p->out.tex;
    if (!p->in.tex || !ot || p->in_w <= 0 || p->in_h <= 0) return;
    TexRef t[4] = {p->in, p->out, p->mv, p->depth};  // (motion vectors third, flag 0x20; depth fourth, flag 0x40)
    int32_t src[6] = {p->in_x, p->in_y, 0, p->in_w, p->in_h, 1};
    // (experiment) NX_DLSS_JITTER=1 / -1: move the stretched image back by the frame's jitter, in whole output pixels.
    // Off: measured on Fire Emblem Fortune's Weave's battle map (consecutive frames, mean change per pixel), the moved
    // image changed more from frame to frame (8.2 / 10.7) than the plain stretch (3.4).
    static int js = 2;
    if (js == 2) js = getenv("NX_DLSS_JITTER") ? atoi(getenv("NX_DLSS_JITTER")) : 0;
    int32_t ow = (int32_t)ot->width - p->out_x, oh = (int32_t)ot->height - p->out_y;
    int32_t jx = (int32_t)lroundf(-js * p->jitter[0] * (float)ow / (float)p->in_w);
    int32_t jy = (int32_t)lroundf(-js * p->jitter[1] * (float)oh / (float)p->in_h);
    {
        static int n;
        if (getenv("NX_LOG_DLSS") && n++ < 16)
            LOG("[dlss] %dx%d -> %dx%d, jitter %.3f %.3f: output moved %d %d\n", p->in_w, p->in_h, ow, oh, p->jitter[0],
                p->jitter[1], jx, jy);
    }
    // (a blit's destination must stay in the texture: biased by one pixel and two narrower, the offset 0..2 is always
    // inside - the constant pixel doesn't move; a negative one lost the device)
    if (jx < -1) jx = -1;
    if (jx > 1) jx = 1;
    if (jy < -1) jy = -1;
    if (jy > 1) jy = 1;
    int32_t dst[6] = {p->out_x, p->out_y, 0, ow, oh, 1};
    if (js) dst[0] += jx + 1, dst[1] += jy + 1, dst[3] -= 2, dst[4] -= 2;
    memcpy(t[0].region, src, sizeof src);
    memcpy(t[1].region, dst, sizeof dst);
    CmdRec *r = record(c, CMD_COPY_TEXTURE_TO_TEXTURE, sizeof t, &s);
    memcpy(r->extra, t, sizeof t);
    r->f[0] = p->mv_scale[0], r->f[1] = p->mv_scale[1];
    {
        static int n;
        const NvnTexture *mt = (const NvnTexture *)(uintptr_t)p->mv.tex;
        if (getenv("NX_LOG_DLSS") && n++ < 4)
            LOG("[dlss] motion vectors %ux%u fmt %#x, scale %g %g\n", mt ? mt->width : 0, mt ? mt->height : 0, mt ? mt->format : 0,
                p->mv_scale[0], p->mv_scale[1]);
    }
    // (NVN_COPY_FLAGS_LINEAR_FILTER; 0x10: the DLSS stand-in, exec.c dlss_resolve - with this frame's jitter in input pixels
    // above bit 32, two int16 in 1/4096ths)
    int16_t jq[2] = {(int16_t)lroundf(p->jitter[0] * 4096.0f), (int16_t)lroundf(p->jitter[1] * 4096.0f)};
    r->x[6] = 1 | 0x10 | (p->mv.tex ? 0x20 : 0) | (p->depth.tex ? 0x40 : 0) | (p->reset ? 0x80 : 0) | (uint64_t)(uint16_t)jq[0] << 32 | (uint64_t)(uint16_t)jq[1] << 48;
}
NVN(nvnDlssNetworkBuilderSetDefaults) { (void)c; }
NVN(nvnDlssNetworkBuilderSetDevice) { (void)c; }
NVN(nvnDlssNetworkBuilderSetOutputResolution) { (void)c; }
NVN(nvnDlssNetworkBuilderSetMethod) { LOG("[dlss] method %llu\n", (unsigned long long)A(1)); }
NVN(nvnDlssNetworkBuilderSetPreset) { LOG("[dlss] preset %llu\n", (unsigned long long)A(1)); }
NVN(nvnDlssNetworkBuilderSetTextureIDs) { (void)c; }
NVN(nvnDlssNetworkBuilderSetFlags) { LOG("[dlss] network flags %#llx\n", (unsigned long long)A(1)); }
NVN(nvnDlssNetworkBuilderSetMaxEvaluationEntries) { (void)c; }
NVN(nvnDlssNetworkBuilderGetStorageSize) { RET(0x1000); }
NVN(nvnDlssNetworkBuilderSetStorage) { (void)c; }
NVN(nvnDlssNetworkBuilderGetOptimalSettings) { (void)c; }  // (the game keeps its own render size)
NVN(nvnDlssNetworkInitialize) { RET(1); }
NVN(nvnDlssNetworkFinalize) { (void)c; }
// (NVN2: how commands are recorded / compute overlaps / a depth compression hint - nothing for the host to do)
NVN(nvnCommandBufferSetRecordingMode) { (void)c; }
NVN(nvnCommandBufferSetComputeOverlapMode) { (void)c; }
NVN(nvnCommandBufferSetZCullZF32CompressionEnable) { (void)c; }

NVN(nvnCommandBufferDownsampleTextureView) {
    Snap s = snap(c);
    TexRef t[2] = {{0}};
    tex_ref(&t[0], s.x[1], s.x[2], 0);
    tex_ref(&t[1], s.x[3], s.x[4], 0);
    CmdRec *r = record(c, CMD_DOWNSAMPLE, sizeof t, &s);
    memcpy(r->extra, t, sizeof t);
}
NVN(nvnCommandBufferTiledDownsample) { redline("NVN call ignored: TiledDownsample", "-"); (void)c; }
NVN(nvnCommandBufferTiledDownsampleTextureView) { redline("NVN call ignored: TiledDownsampleTextureView", "-"); (void)c; }
NVN(nvnCommandBufferResolveDepthBuffer) { redline("NVN call ignored: ResolveDepthBuffer", "-"); (void)c; }
// UpdateUniformBuffer(cmd, buffer, size, offset, dataSize, data)
NVN(nvnCommandBufferUpdateUniformBuffer) {
    CmdRec *r = record_copy(c, CMD_UPDATE_UNIFORM_BUFFER, 5, (uint32_t)A(4));
    static long want = -2;  // (debug) NX_LOG_UBO_UPDATE=<bytes>[:<word>]: updates of that size - the word (default 545)
    static long word;       // and the guest call chain, the first 20
    if (want == -2) {
        const char *e = getenv("NX_LOG_UBO_UPDATE");
        want = e ? atol(e) : -1;
        word = e && strchr(e, ':') ? atol(strchr(e, ':') + 1) : 545;
    }
    if (want > 0 && (long)A(4) == want && (long)A(4) >= (word + 2) * 4) {
        static int n;
        const float *f = (const float *)r->extra;
        if (n++ < 20) {
            LOG("[ubo] update %llx+%llu (%u bytes): word %ld = %g, %g\n", (unsigned long long)A(1), (unsigned long long)A(3),
                (uint32_t)A(4), word, (double)f[word], (double)f[word + 1]);
            rt_guest_backtrace(c);
        }
    }
}

// ---- synchronization and misc
NVN(nvnCommandBufferFenceSync) {
    // work executes at submit time, so the sync is satisfied once this list has run
    extern void nvn_sync_recorded(uint64_t guest);  // (objects.c: NX_ASYNC_SUBMIT - not before the backend thread runs it)
    if (A(1)) nvn_sync_recorded(A(1));
    Snap s = snap(c);
    record(c, CMD_FENCE_SYNC, 0, &s);
}
PLAIN(nvnCommandBufferWaitSync, CMD_WAIT_SYNC)
PLAIN(nvnCommandBufferBarrier, CMD_BARRIER)
// SignalEvent(cmd, event, mode (0 write, 1 add), location (top / vertex / bottom of the pipe), flags, value)
NVN(nvnCommandBufferSignalEvent) {
    Snap s = snap(c);
    if (ENV("NX_LOG_EVENTS")) {  // (debug) who signals which event from the GPU, and with what
        static int n;
        if (n++ < 200)
            LOG("[event] SignalEvent recorded: event %llx (memory %llx) mode %d location %d flags %#x value %u (lr %llx)\n",
                (unsigned long long)s.x[1], (unsigned long long)(s.x[1] ? G(uint64_t, s.x[1], 0) : 0), (int)s.x[2], (int)s.x[3],
                (unsigned)s.x[4], (unsigned)s.x[5], (unsigned long long)c->x[30]);
    }
    record(c, CMD_SIGNAL_EVENT, 0, &s);
}
PLAIN(nvnCommandBufferWaitEvent, CMD_WAIT_EVENT)
PLAIN(nvnCommandBufferReportCounter, CMD_REPORT_COUNTER)
NVN(nvnCommandBufferReportValue) { redline("NVN call ignored: ReportValue", "-"); (void)c; }
PLAIN(nvnCommandBufferResetCounter, CMD_RESET_COUNTER)
static void call_log(Cpu *c, NvnArgs *na, const char *how) {
    const char *lo = ENV("NX_TEXREG_CALLS");  // NX_TEXREG_CALLS=<lo>-<hi>: who records calls into lists there, when
    if (!lo) return;
    uint64_t a = strtoull(lo, NULL, 16), b = strchr(lo, '-') ? strtoull(strchr(lo, '-') + 1, NULL, 16) : a + 1;
    uint64_t renderer_present_count(void);
    const uint64_t *h = AP(2);
    for (uint64_t i = 0; i < A(1); i++)
        if (h[i] >= a && h[i] < b)
            LOG("[texreg] %s recorded frame %llu: list %llx into cmdbuf %llx (lr %llx)\n", how,
                (unsigned long long)renderer_present_count(), (unsigned long long)h[i], (unsigned long long)A(0),
                (unsigned long long)c->x[30]);
}
NVN(nvnCommandBufferCallCommands) { call_log(c, na, "CallCommands"); record_copy(c, CMD_CALL, 2, (uint32_t)A(1) * 8); }
NVN(nvnCommandBufferCopyCommands) { call_log(c, na, "CopyCommands"); record_copy(c, CMD_CALL, 2, (uint32_t)A(1) * 8); }
NVN(nvnCommandBufferInsertDebugMarker) { (void)c; }
NVN(nvnCommandBufferInsertDebugMarkerDynamic) { (void)c; }
NVN(nvnCommandBufferInsertDebugMarkerStatic) { (void)c; }
NVN(nvnCommandBufferPushDebugGroup) { (void)c; }
NVN(nvnCommandBufferPushDebugGroupDynamic) { (void)c; }
NVN(nvnCommandBufferPushDebugGroupStatic) { (void)c; }
NVN(nvnCommandBufferPopDebugGroup) { (void)c; }
NVN(nvnCommandBufferPopDebugGroupId) { (void)c; }
