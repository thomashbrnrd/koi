// nn::codec's video decoders on the host (Switch 2 SDKs): VP9 with libvpx. Mario Kart World's player is compiled into
// main (no symbols) and talks to nn::codec directly; the SDK would decode on the console's hardware through the graphics
// server, which isn't there.
//
// The protocol, from the player (main+0x19e5748..0x19e8200): a frame is an image pool of one image, registered with the
// decoder (Register*DecoderBuffer). Acquire*DecoderOutputBuffer hands back the next free output and a sync handle, which
// the player waits on through nn::syncpt's SyncPointEvent in a MultiWait: the fence means a decoded picture is in that
// output. Then it reads the properties, and the pixels (ReadDecoderOutputImageNv12, or the pool's native image), and
// gives the output back with Release*DecoderOutputBuffer. Submit* decodes here, on the caller's thread: a picture goes to
// the oldest acquired output, or waits in a short queue; a full queue answers 0x1c266f (busy: try again).
#include "../kernel64.h"
#include <vpx/vp8dx.h>
#include <vpx/vpx_decoder.h>

#define MAX_DEC 16
#define MAX_POOL 128
#define MAX_FENCE 1024
#define MAX_EV 256
#define MAX_OUT 32
#define QUEUE 4
#define R_BUSY 0x1c266fu

typedef struct {
    uint64_t obj, buf, size;
    uint32_t w, h, fmt, mode;
    uint8_t *y, *uv;       // the picture: NV12, pitch w
    uint32_t pw, ph;       // its size
    int64_t pts;
    bool eos, have;
    uint32_t handle;
} Pool;

typedef struct { uint8_t *y, *uv; uint32_t w, h; int64_t pts; bool eos; } Pic;

typedef struct {
    uint64_t obj;
    bool ok;
    vpx_codec_ctx_t vpx;
    uint64_t pool_of[MAX_OUT];   // output index -> pool
    uint32_t nout;
    int fifo[MAX_OUT], nfifo;    // outputs not acquired yet, in order
    struct { int idx; uint32_t fence; } wait[MAX_OUT];  // acquired, no picture yet
    int nwait;
    Pic q[QUEUE];
    int nq;
    uint64_t ev;
    KEvent *kev;
    uint64_t frames;
} Dec;

typedef struct { bool done; uint32_t ev; } Fence;   // ev: 1 + the SyncPointEvent waiting on it
typedef struct { uint64_t obj, sysev; KEvent *k; uint32_t fence; bool used; } SEv;

static OsMutex lock = OS_MUTEX_INIT;
static Dec decs[MAX_DEC];
static Pool pools[MAX_POOL];
static Fence fences[MAX_FENCE];
static uint32_t next_fence;
static SEv sevs[MAX_EV];

static Dec *dec_of(uint64_t obj) {
    for (int i = 0; i < MAX_DEC; i++) if (decs[i].obj == obj) return &decs[i];
    for (int i = 0; i < MAX_DEC; i++) if (!decs[i].obj) { memset(&decs[i], 0, sizeof decs[i]); decs[i].obj = obj; return &decs[i]; }
    FATAL("codec: more than %d video decoders\n", MAX_DEC);
}
static Pool *pool_of(uint64_t obj) {
    for (int i = 0; i < MAX_POOL; i++) if (pools[i].obj == obj) return &pools[i];
    for (int i = 0; i < MAX_POOL; i++)
        if (!pools[i].obj) { memset(&pools[i], 0, sizeof pools[i]); pools[i].obj = obj; pools[i].handle = 0x200 + i; return &pools[i]; }
    FATAL("codec: more than %d image pools\n", MAX_POOL);
}
static void ev_set(KEvent *k, bool on) {
    os_mutex_lock(&g_klock);
    if (on) kernel_signal((KObject *)k);
    else k->signaled = false;
    os_mutex_unlock(&g_klock);
}
static uint64_t new_event(Cpu *c, KEvent **k) {
    static uint64_t attach;
    if (!attach) attach = loader_find_symbol("_ZN2nn2os33AttachReadableHandleToSystemEventEPNS0_15SystemEventTypeEjbNS0_14EventClearModeE");
    if (!attach) FATAL("nn::os::AttachReadableHandleToSystemEvent not found\n");
    uint32_t w, r;
    *k = kernel_create_event_pair(&w, &r);
    uint64_t ev = H2G(hle_alloc(0x40));
    uint64_t saved = c->x[30];
    c->x[0] = ev; c->x[1] = r; c->x[2] = 0; c->x[3] = 0;  // (not managed, manual clear)
    guest_call(c, attach);
    c->x[30] = saved;
    return ev;
}

static void fence_done(uint32_t id) {  // (lock held)
    Fence *f = &fences[id % MAX_FENCE];
    f->done = true;
    if (f->ev) ev_set(sevs[f->ev - 1].k, true);
}
static void deliver(Dec *d, Pic *p) {  // a picture into the oldest acquired output (lock held)
    int idx = d->wait[0].idx;
    uint32_t fence = d->wait[0].fence;
    d->nwait--;
    memmove(&d->wait[0], &d->wait[1], (size_t)d->nwait * sizeof d->wait[0]);
    Pool *o = pool_of(d->pool_of[idx]);
    free(o->y);
    free(o->uv);
    o->y = p->y, o->uv = p->uv, o->pw = p->w, o->ph = p->h, o->pts = p->pts, o->eos = p->eos, o->have = true;
    fence_done(fence);
}
static void pump(Dec *d) {  // (lock held)
    while (d->nq && d->nwait) {
        deliver(d, &d->q[0]);
        d->nq--;
        memmove(&d->q[0], &d->q[1], (size_t)d->nq * sizeof d->q[0]);
    }
    if (d->kev) ev_set(d->kev, d->nq < QUEUE);
}
static void push(Dec *d, Pic p) {  // (lock held)
    if (d->nq == QUEUE) { free(p.y); free(p.uv); return; }
    d->q[d->nq++] = p;
    pump(d);
}

static void decode(Dec *d, const uint8_t *data, uint64_t size, int64_t pts) {
    if (vpx_codec_decode(&d->vpx, data, (unsigned)size, NULL, 0) != VPX_CODEC_OK) {
        static int nlog;
        if (nlog++ < 5) LOG("[codec] vp9 decode error: %s\n", vpx_codec_error(&d->vpx));
        return;
    }
    vpx_codec_iter_t it = NULL;
    vpx_image_t *img;
    while ((img = vpx_codec_get_frame(&d->vpx, &it))) {
        uint32_t w = img->d_w, h = img->d_h, cw = (w + 1) / 2, ch = (h + 1) / 2;
        if (img->fmt != VPX_IMG_FMT_I420) continue;
        Pic p = {malloc((size_t)w * h), malloc((size_t)cw * 2 * ch), w, h, pts, false};
        for (uint32_t y = 0; y < h; y++) memcpy(p.y + (size_t)y * w, img->planes[0] + (size_t)y * img->stride[0], w);
        for (uint32_t y = 0; y < ch; y++) {
            const uint8_t *u = img->planes[1] + (size_t)y * img->stride[1], *v = img->planes[2] + (size_t)y * img->stride[2];
            uint8_t *o = p.uv + (size_t)y * cw * 2;
            for (uint32_t x = 0; x < cw; x++) o[2 * x] = u[x], o[2 * x + 1] = v[x];
        }
        if (d->frames++ == 0) LOG("[codec] vp9 %ux%u\n", w, h);
        push(d, p);
    }
}

HLE_FUNC("_ZN2nv9InitCheckEv", nv_init_check) { (void)c; }
HLE_FUNC("_ZN2nn5codec5video10InitializeEv", codec_init) { c->x[0] = 0; }
HLE_FUNC("_ZN2nn5codec5video8FinalizeEv", codec_fini) { c->x[0] = 0; }

// VideoDecoderImagePreference (the caller's 0x40 bytes): width, height, format, mode
static void make_pref(Cpu *c) {
    ST32(c->x[8], (uint32_t)c->x[0] & 0xFFFF);
    ST32(c->x[8] + 4, (uint32_t)c->x[1] & 0xFFFF);
    ST32(c->x[8] + 8, (uint32_t)c->x[2]);
    ST32(c->x[8] + 12, (uint32_t)c->x[3]);
}
HLE_FUNC("_ZN2nn5codec25MakeDecodeImagePreferenceEttNS0_24VideoDecoderOutputFormatENS0_9CodecModeE", codec_pref) { make_pref(c); }
HLE_FUNC("_ZN2nn5codec3sdk34MakeDecodeImagePreferenceForCompatEttNS0_24VideoDecoderOutputFormatENS0_9CodecModeE", codec_pref2) { make_pref(c); }
HLE_FUNC("_ZN2nn5codec31CalculateDecoderImagePoolBufferEPmS1_RKNS0_27VideoDecoderImagePreferenceEj", codec_pool_size) {
    uint32_t w = LD32(c->x[2]), h = LD32(c->x[2] + 4), n = (uint32_t)c->x[3];
    ST64(c->x[0], (((uint64_t)w * h * 3 / 2 + 0xFFFF) & ~0xFFFFull) * n);
    ST64(c->x[1], 0x1000);
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn5codec26InitializeDecoderImagePoolEPNS0_25VideoDecoderImagePoolTypeEPvmRKNS0_27VideoDecoderImagePreferenceEjNS0_9CodecModeE", codec_pool_init) {
    os_mutex_lock(&lock);
    Pool *p = pool_of(c->x[0]);
    p->buf = c->x[1], p->size = c->x[2];
    p->w = LD32(c->x[3]), p->h = LD32(c->x[3] + 4), p->fmt = LD32(c->x[3] + 8), p->mode = LD32(c->x[3] + 12);
    static int nlog;
    if (nlog++ < 4) LOG("[codec] image pool %ux%u format %u mode %u\n", p->w, p->h, p->fmt, p->mode);
    os_mutex_unlock(&lock);
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn5codec24FinalizeDecoderImagePoolEPNS0_25VideoDecoderImagePoolTypeE", codec_pool_fini) {
    os_mutex_lock(&lock);
    Pool *p = pool_of(c->x[0]);
    free(p->y);
    free(p->uv);
    memset(p, 0, sizeof *p);
    os_mutex_unlock(&lock);
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn5codec36GetDecoderImagePoolNativeImageHandleEPKNS0_25VideoDecoderImagePoolTypeEj", codec_pool_handle) {
    os_mutex_lock(&lock);
    c->x[0] = pool_of(c->x[0])->handle;
    os_mutex_unlock(&lock);
}
HLE_FUNC("_ZN2nn5codec26ReadDecoderOutputImageNv12EPKNS0_25VideoDecoderImagePoolTypeEjttttPvmmS4_mm", codec_read_nv12) {
    uint32_t x0 = (uint32_t)c->x[2] & 0xFFFF, y0 = (uint32_t)c->x[3] & 0xFFFF, w = (uint32_t)c->x[4] & 0xFFFF, h = (uint32_t)c->x[5] & 0xFFFF;
    uint8_t *yd = G2H(c->x[6]);
    uint64_t ys = c->x[7], uvp = LD64(c->sp + 8), uvs = LD64(c->sp + 16);
    uint8_t *ud = G2H(uvp);
    os_mutex_lock(&lock);
    Pool *p = pool_of(c->x[0]);
    if (p->y && w && h) {
        uint32_t cw = (p->pw + 1) / 2;
        if (x0 + w > p->pw) w = p->pw - x0;
        if (y0 + h > p->ph) h = p->ph - y0;
        for (uint32_t y = 0; y < h; y++) memcpy(yd + y * ys, p->y + (size_t)(y0 + y) * p->pw + x0, w);
        for (uint32_t y = 0; y < h / 2; y++) memcpy(ud + y * uvs, p->uv + (size_t)(y0 / 2 + y) * cw * 2 + (x0 & ~1u), w);
    }
    os_mutex_unlock(&lock);
    c->x[0] = 0;
}

HLE_FUNC("_ZN2nn5codec29CalculateVp9DecoderWorkBufferEPmS1_mtt", vp9_work) {
    ST64(c->x[0], 0x1000);
    ST64(c->x[1], 0x1000);
    c->x[0] = 0;
}
static void dec_open(Cpu *c) {
    os_mutex_lock(&lock);
    Dec *d = dec_of(c->x[0]);
    if (!d->ok) {
        vpx_codec_dec_cfg_t cfg = {.threads = 4};
        d->ok = vpx_codec_dec_init(&d->vpx, vpx_codec_vp9_dx(), &cfg, 0) == VPX_CODEC_OK;
        if (!d->ok) LOG("[codec] vp9: decoder init failed\n");
    }
    os_mutex_unlock(&lock);
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn5codec20InitializeVp9DecoderEPNS0_14Vp9DecoderTypeEPvmmttjNS0_23VideoDecoderInputFormatENS0_24VideoDecoderOutputFormatE", vp9_init_a) { dec_open(c); }
HLE_FUNC("_ZN2nn5codec20InitializeVp9DecoderEPNS0_14Vp9DecoderTypeEmmttjNS0_23VideoDecoderInputFormatENS0_24VideoDecoderOutputFormatE", vp9_init_b) { dec_open(c); }
HLE_FUNC("_ZN2nn5codec18FinalizeVp9DecoderEPNS0_14Vp9DecoderTypeE", vp9_fini) {
    os_mutex_lock(&lock);
    Dec *d = dec_of(c->x[0]);
    if (d->ok) vpx_codec_destroy(&d->vpx);
    for (int i = 0; i < d->nq; i++) { free(d->q[i].y); free(d->q[i].uv); }
    memset(d, 0, sizeof *d);
    os_mutex_unlock(&lock);
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn5codec24RegisterVp9DecoderBufferEPNS0_14Vp9DecoderTypeEjPNS0_25VideoDecoderImagePoolTypeEj", vp9_register) {
    uint32_t idx = (uint32_t)c->x[1];
    os_mutex_lock(&lock);
    Dec *d = dec_of(c->x[0]);
    if (idx >= MAX_OUT) FATAL("codec: output %u\n", idx);
    d->pool_of[idx] = c->x[2];
    if (idx >= d->nout) d->nout = idx + 1;
    d->fifo[d->nfifo++] = (int)idx;
    os_mutex_unlock(&lock);
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn5codec15StartVp9DecoderEPNS0_14Vp9DecoderTypeE", vp9_start) { c->x[0] = 0; }
HLE_FUNC("_ZN2nn5codec14StopVp9DecoderEPNS0_14Vp9DecoderTypeE", vp9_stop) { c->x[0] = 0; }
HLE_FUNC("_ZN2nn5codec15FlushVp9DecoderEPNS0_14Vp9DecoderTypeE", vp9_flush) {
    os_mutex_lock(&lock);
    Dec *d = dec_of(c->x[0]);
    static int nlog;
    if (nlog++ < 8) LOG("[codec] flush: %d queued, %d waiting\n", d->nq, d->nwait);
    for (int i = 0; i < d->nq; i++) { free(d->q[i].y); free(d->q[i].uv); }
    d->nq = 0;
    pump(d);
    os_mutex_unlock(&lock);
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn5codec33GetVp9DecoderSubmissionReadyEventEPPNS_2os15SystemEventTypeEPNS0_14Vp9DecoderTypeE", vp9_ready_event) {
    uint64_t out = c->x[0], obj = c->x[1];
    os_mutex_lock(&lock);
    Dec *d = dec_of(obj);
    uint64_t ev = d->ev;
    os_mutex_unlock(&lock);
    if (!ev) {
        KEvent *k;
        ev = new_event(c, &k);
        os_mutex_lock(&lock);
        d->ev = ev, d->kev = k;
        pump(d);
        os_mutex_unlock(&lock);
    }
    ST64(out, ev);
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn5codec27SubmitVp9DecoderInputBufferEPmPNS0_14Vp9DecoderTypeEPKvmNS_8TimeSpanEb", vp9_submit) {
    uint64_t out = c->x[0], size = c->x[3];
    int64_t pts = (int64_t)c->x[4];
    bool end = c->x[5] & 1;
    os_mutex_lock(&lock);
    Dec *d = dec_of(c->x[1]);
    static int nlog;
    if (nlog++ < 6) LOG("[codec] submit %llu bytes, pts %lld, flag %d\n", (unsigned long long)size, (long long)pts, end);
    if (d->nq == QUEUE) {
        os_mutex_unlock(&lock);
        c->x[0] = R_BUSY;
        return;
    }
    if (d->ok && size) decode(d, G2H(c->x[2]), size, pts);
    if (end) {
        Pic p = {0};
        p.eos = true, p.pts = pts;
        push(d, p);
    }
    os_mutex_unlock(&lock);
    if (out) ST64(out, size);
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn5codec29AcquireVp9DecoderOutputBufferEPjPNS_2gs16NativeSyncHandleEPNS0_14Vp9DecoderTypeE", vp9_acquire) {
    uint64_t oi = c->x[0], os = c->x[1];
    os_mutex_lock(&lock);
    Dec *d = dec_of(c->x[2]);
    if (!d->nfifo) {
        os_mutex_unlock(&lock);
        LOG("[codec] acquire with no free output\n");
        c->x[0] = R_BUSY;
        return;
    }
    int idx = d->fifo[0];
    d->nfifo--;
    memmove(&d->fifo[0], &d->fifo[1], (size_t)d->nfifo * sizeof d->fifo[0]);
    uint32_t id = ++next_fence;
    Fence *f = &fences[id % MAX_FENCE];
    f->done = false, f->ev = 0;
    d->wait[d->nwait].idx = idx, d->wait[d->nwait].fence = id;
    d->nwait++;
    pump(d);
    os_mutex_unlock(&lock);
    ST32(oi, (uint32_t)idx);
    ST64(os, id);
    ST64(os + 8, 0);
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn5codec29ReleaseVp9DecoderOutputBufferEPNS0_14Vp9DecoderTypeEjNS_2gs16NativeSyncHandleE", vp9_release) {
    os_mutex_lock(&lock);
    Dec *d = dec_of(c->x[0]);
    d->fifo[d->nfifo++] = (int)c->x[1];
    os_mutex_unlock(&lock);
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn5codec35GetVp9DecoderOutputBufferPropertiesEPtS1_S1_S1_PNS_5movie10ColorSpaceEPNS_8TimeSpanEPbPNS0_14Vp9DecoderTypeEj", vp9_props) {
    uint64_t a = c->x[0], b = c->x[1], e = c->x[2], f = c->x[3], cs = c->x[4], ts = c->x[5], eos = c->x[6];
    uint32_t idx = LD32(c->sp);
    os_mutex_lock(&lock);
    Dec *d = dec_of(c->x[7]);
    Pool *p = pool_of(d->pool_of[idx < MAX_OUT ? idx : 0]);
    ST16(a, 0); ST16(b, 0); ST16(e, (uint16_t)p->pw); ST16(f, (uint16_t)p->ph);
    ST32(cs, 0);
    ST64(ts, (uint64_t)p->pts);
    *(uint8_t *)G2H(eos) = p->eos;
    static int nlog;
    if (nlog++ < 6) LOG("[codec] output %u: %ux%u pts %lld eos %d\n", idx, p->pw, p->ph, (long long)p->pts, p->eos);
    os_mutex_unlock(&lock);
    c->x[0] = 0;
}

// nn::syncpt: an event that the sync handles above signal
static SEv *sev_of(uint64_t obj) {
    uint32_t i = LD32(obj);
    if (i && i <= MAX_EV && sevs[i - 1].obj == obj) return &sevs[i - 1];
    return NULL;
}
HLE_FUNC("_ZN2nn6syncpt3sdk20CreateSyncPointEventEPNS1_18SyncPointEventTypeE", sp_create) {
    uint64_t obj = c->x[0];
    KEvent *k;
    uint64_t ev = new_event(c, &k);
    os_mutex_lock(&lock);
    int i = 0;
    while (i < MAX_EV && sevs[i].used) i++;
    if (i == MAX_EV) FATAL("codec: more than %d sync point events\n", MAX_EV);
    sevs[i] = (SEv){.obj = obj, .sysev = ev, .k = k, .used = true};
    ST32(obj, (uint32_t)i + 1);
    os_mutex_unlock(&lock);
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn6syncpt3sdk21DestroySyncPointEventEPNS1_18SyncPointEventTypeE", sp_destroy) {
    os_mutex_lock(&lock);
    SEv *s = sev_of(c->x[0]);
    if (s) { s->used = false; s->obj = 0; }
    os_mutex_unlock(&lock);
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn6syncpt3sdk25InitializeMultiWaitHolderEPNS_2os19MultiWaitHolderTypeEPNS1_18SyncPointEventTypeE", sp_holder) {
    static uint64_t fn;
    if (!fn) fn = loader_find_symbol("_ZN2nn2os25InitializeMultiWaitHolderEPNS0_19MultiWaitHolderTypeEPNS0_15SystemEventTypeE");
    if (!fn) FATAL("nn::os::InitializeMultiWaitHolder(SystemEvent) not found\n");
    SEv *s = sev_of(c->x[1]);
    uint64_t saved = c->x[30];
    c->x[1] = s ? s->sysev : 0;
    guest_call(c, fn);
    c->x[30] = saved;
}
HLE_FUNC("_ZN2nn6syncpt3sdk21RequestSyncPointEventEPNS1_18SyncPointEventTypeERKNS1_15SyncPointHandleE", sp_request) {
    uint32_t id = (uint32_t)LD64(c->x[1]);
    os_mutex_lock(&lock);
    SEv *s = sev_of(c->x[0]);
    if (s) {
        ev_set(s->k, false);
        s->fence = id;
        Fence *f = &fences[id % MAX_FENCE];
        f->ev = (uint32_t)(s - sevs) + 1;
        if (f->done) ev_set(s->k, true);
    }
    os_mutex_unlock(&lock);
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn6syncpt3sdk20CancelSyncPointEventEPNS1_18SyncPointEventTypeE", sp_cancel) {
    os_mutex_lock(&lock);
    SEv *s = sev_of(c->x[0]);
    if (s) {
        if (s->fence) fences[s->fence % MAX_FENCE].ev = 0;
        s->fence = 0;
        ev_set(s->k, false);
    }
    os_mutex_unlock(&lock);
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn6syncpt3sdk21TryWaitSyncPointEventEPKNS1_18SyncPointEventTypeE", sp_trywait) {
    os_mutex_lock(&lock);
    SEv *s = sev_of(c->x[0]);
    c->x[0] = !s || !s->fence || fences[s->fence % MAX_FENCE].done;
    os_mutex_unlock(&lock);
}
