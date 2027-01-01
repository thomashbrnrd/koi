// setjmp / longjmp across recompiled code (Lua's error handling: luaD_rawrunprotected / luaD_throw).
// A guest longjmp returns into the middle of the function that called setjmp, which the recompiled code can't
// enter. So gen.py wraps each call to setjmp with RT_SETJMP (cpu.h): a host setjmp in the calling
// function's own frame, plus a record, keyed by the guest jmp_buf address, of the registers setjmp keeps (x19-x30,
// sp, d8-d15; a 32-bit game's are x4-x14, q4-q7: tools/a32). The guest setjmp still runs and fills its own buffer. longjmp
// is replaced: it restores the record's registers, sets x0, and longjmps on the host, where the caller goes on as if its
// setjmp returned that value.
#include <setjmp.h>
#include <stdlib.h>

#include "../rt64.h"

typedef struct {
    uint64_t buf;  // guest jmp_buf (0: free)
    uint64_t x[27], sp;
    __uint128_t v[12];
    jmp_buf jb;
} SjRec;

enum { SJ_N = 1024 };
static SjRec sj[SJ_N];  // (guest jmp_bufs live on the stacks, so their addresses are reused; a hash keeps it bounded)
static OsMutex sj_lock = OS_MUTEX_INIT;

static SjRec *find(uint64_t buf, bool add) {
    uint32_t h = (uint32_t)((buf >> 3) * 0x9E3779B1u) % SJ_N;
    for (int i = 0; i < SJ_N; i++) {
        SjRec *r = &sj[(h + i) % SJ_N];
        if (r->buf == buf) return r;
        if (!r->buf) {
            if (!add) return NULL;
            r->buf = buf;
            return r;
        }
    }
    if (!add) return NULL;
    SjRec *r = &sj[h];  // full: take the home slot
    r->buf = buf;
    return r;
}

jmp_buf *rt_setjmp_slot(Cpu *c) {
    os_mutex_lock(&sj_lock);
    SjRec *r = find(c->x[0], true);
    memcpy(r->x, &c->x[4], sizeof r->x);
    r->sp = c->sp;
    memcpy(r->v, &c->v[4], sizeof r->v);
    os_mutex_unlock(&sj_lock);
    return &r->jb;
}

static _Noreturn void do_longjmp(Cpu *c) {
    uint64_t buf = c->x[0];
    int val = (int)c->x[1];
    os_mutex_lock(&sj_lock);
    SjRec *r = find(buf, false);
    os_mutex_unlock(&sj_lock);
    if (!r) {
        LOG("FATAL: longjmp to %llx, which no recompiled setjmp recorded\n", (unsigned long long)buf);
        abort();
    }
    memcpy(&c->x[4], r->x, sizeof r->x);
    c->sp = r->sp;
    memcpy(&c->v[4], r->v, sizeof r->v);
    c->x[0] = val ? (uint64_t)(uint32_t)val : 1;
    longjmp(r->jb, 1);
}

#ifndef NX_CPU_NCE  // (NCE: the guest's own setjmp / longjmp run as they are)
HLE_FORCE("longjmp", hle_longjmp) { do_longjmp(c); }
HLE_FORCE("_longjmp", hle__longjmp) { do_longjmp(c); }
#endif
