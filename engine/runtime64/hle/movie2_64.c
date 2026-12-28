// Switch 2's video decoder: movie::VideoDecoder and movie::VideoFrame (the SDK's newer multimedia API, in subsdk2),
// on the host. The SDK decodes on the console's hardware through the graphics server, which isn't there; the
// game's own nn::movie::MediaExtractor stays recompiled and feeds DecodeAsync with the WebM's samples.
//
// AV1 (mime 3: the WebMs are AV1) decodes with dav1d on a thread of each decoder's (built without dav1d - CMakeLists.txt -
// each movie ends as it starts). The game registers its frames (RegisterVideoFrame),
// each with a native image (pixel storage 3: Fire Emblem: Fortune's Weave, output format 2 = RGBA8 sRGB) or its own
// buffer (storage 1); a decoded picture goes to a free frame as RGBA, and into the texture the game made from that
// frame's native image (nvnTextureInitializeFromNativeImage: the frame's handle) when the game acquires it. The SDK's
// own decoder runs on the console's hardware through the graphics server (its Initialize aborted in nv::InitCheck).
// The input's end: an empty Buffer with flag 8 (nn::movie's BufferFlags; 4 is a key frame), or none for
// NX_MOVIE2_EOS_IDLE_MS of idle.
#include "../kernel64.h"
#include <math.h>
#ifdef NX_HAVE_DAV1D
#include <dav1d/dav1d.h>
#endif

#define MAX_DEC 8
#define MAX_FRAMES 64
#define MAX_REG 16
#define ST_OK 0

typedef struct {
    uint64_t obj, buf, size;
    int storage;
    bool eos, busy, ready;  // busy: the game's (acquired) or being filled; ready: decoded, not yet acquired
    uint32_t handle;        // (its native image's: 0x100 + its index here)
    int64_t pts;            // ns
    uint64_t seq;
    uint8_t *rgba;          // the decoded picture (w x h, pitch w * 4)
    int w, h;
    uint64_t plane[2];      // (storage 1: the bytes of its Y and UV planes in the game's buffer)
} VFrame;

typedef struct Sample { struct Sample *next; uint8_t *data; uint32_t size, flags; int64_t pts; } Sample;

typedef struct {
    uint64_t obj;
    uint64_t ev_in, ev_out;  // guest nn::os::SystemEventType
    KEvent *kin, *kout;
    uint64_t reg[MAX_REG];
    int nreg;
    int mime, fmt, mode, width, height;
    bool started;
    uint64_t inputs;
    // the decoding thread's
    Sample *q, *qtail;
    bool in_eos, busy_decoding, quit;
    uint64_t last_input_ns, seq;
    OsThread thread;
#ifdef NX_HAVE_DAV1D
    Dav1dContext *av1;
#endif
    bool codec_ok;
} VDec;

static VDec decs[MAX_DEC];
static VFrame frames[MAX_FRAMES];
static OsMutex lock = OS_MUTEX_INIT;
static OsCond wake = OS_COND_INIT;  // (an input or a released frame: the decoding threads look again)
static uint64_t tex_of_handle[MAX_FRAMES];  // (the texture made from a frame's native image)

static VDec *dec_of(uint64_t obj) {
    for (int i = 0; i < MAX_DEC; i++) if (decs[i].obj == obj) return &decs[i];
    for (int i = 0; i < MAX_DEC; i++)
        if (!decs[i].obj) { memset(&decs[i], 0, sizeof decs[i]); decs[i].obj = obj; return &decs[i]; }
    FATAL("movie: more than %d video decoders\n", MAX_DEC);
}
static VFrame *frame_of(uint64_t obj) {
    for (int i = 0; i < MAX_FRAMES; i++) if (frames[i].obj == obj) return &frames[i];
    for (int i = 0; i < MAX_FRAMES; i++)
        if (!frames[i].obj) { memset(&frames[i], 0, sizeof frames[i]); frames[i].obj = obj; return &frames[i]; }
    FATAL("movie: more than %d video frames\n", MAX_FRAMES);
}

// A guest SystemEvent backed by one of ours: manual clear, so once signalled it stays so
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
static void movie_signal(KEvent *k) {
    os_mutex_lock(&g_klock);
    kernel_signal(k);
    os_mutex_unlock(&g_klock);
}

// nn::movie::MediaProperty's own accessors (guest code): int32 by key
static int prop_get_i32(Cpu *c, uint64_t prop, const char *key, int def) {
    static uint64_t fn;
    if (!fn) fn = loader_find_symbol("_ZNK2nn5movie13MediaProperty8GetInt32EPiPKc");
    if (!fn || !prop) return def;
    int32_t *out = hle_alloc(4 + 64);
    char *k = (char *)(out + 1);
    snprintf(k, 64, "%s", key);
    *out = def;
    uint64_t saved = c->x[30];
    c->x[0] = prop; c->x[1] = H2G(out); c->x[2] = H2G(k);
    guest_call(c, fn);
    c->x[30] = saved;
    return *out;
}
// (setter: SetInt32 / SetSize / Clear, the mangled name; a key and a value)
static void prop_call(Cpu *c, const char *setter, uint64_t prop, const char *key, uint64_t v) {
    uint64_t fn = loader_find_symbol(setter);
    if (!fn || !prop) return;
    char *k = hle_alloc(64);
    snprintf(k, 64, "%s", key ? key : "");
    uint64_t saved = c->x[30];
    c->x[0] = prop; c->x[1] = H2G(k); c->x[2] = v;
    guest_call(c, fn);
    c->x[30] = saved;
}
#define SET_I32 "_ZN2nn5movie13MediaProperty8SetInt32EPKci"
#define SET_SIZE "_ZN2nn5movie13MediaProperty7SetSizeEPKcm"
#define CLEAR "_ZN2nn5movie13MediaProperty5ClearEv"

static uint8_t clamp8(int v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }
// A decoded 8-bit 4:2:0 picture: its planes, and the stream's matrix (601, 709, 2020) and range
typedef struct {
    const uint8_t *y, *u, *v;
    ptrdiff_t ys, cs;
    int w, h, matrix;
    bool full;
} Pic;
// -> RGBA, 16.16 fixed point
static void pic_to_rgba(const Pic *p, uint8_t *px) {
    int m = p->matrix;
    double Kr = m == 601 ? 0.299 : m == 709 ? 0.2126 : 0.2627, Kb = m == 601 ? 0.114 : m == 709 ? 0.0722 : 0.0593;
    double ysc = p->full ? 1.0 : 255.0 / 219.0, csc = p->full ? 1.0 : 255.0 / 224.0;
    int ky = (int)lround(ysc * 65536), y0 = p->full ? 0 : 16;
    int kr = (int)lround(2 * (1 - Kr) * csc * 65536), kb = (int)lround(2 * (1 - Kb) * csc * 65536);
    int kgu = (int)lround(2 * (1 - Kb) * Kb / (1 - Kr - Kb) * csc * 65536);
    int kgv = (int)lround(2 * (1 - Kr) * Kr / (1 - Kr - Kb) * csc * 65536);
    for (int y = 0; y < p->h; y++) {
        const uint8_t *yr = p->y + y * p->ys, *ur = p->u + (y / 2) * p->cs, *vr = p->v + (y / 2) * p->cs;
        uint8_t *o = px + (size_t)y * p->w * 4;
        for (int x = 0; x < p->w; x++) {
            int Y = (yr[x] - y0) * ky, U = ur[x / 2] - 128, V = vr[x / 2] - 128;
            o[4 * x] = clamp8((Y + kr * V + 32768) >> 16);
            o[4 * x + 1] = clamp8((Y - kgu * U - kgv * V + 32768) >> 16);
            o[4 * x + 2] = clamp8((Y + kb * U + 32768) >> 16);
            o[4 * x + 3] = 255;
        }
    }
}

// A registered frame the game doesn't hold and that isn't waiting to be acquired (lock held)
static VFrame *free_frame(VDec *d) {
    for (int i = 0; i < d->nreg; i++) {
        VFrame *f = frame_of(d->reg[i]);
        if (!f->busy && !f->ready) return f;
    }
    return NULL;
}
static void drop_queue(VDec *d) {  // (lock held)
    for (Sample *s = d->q, *n; s; s = n) n = s->next, free(s->data), free(s);
    d->q = d->qtail = NULL;
}

// A picture into a free frame (waiting for the game to release one), then the output ready event; false: stopped
static bool put_picture(VDec *d, const Pic *p, int64_t pts) {
    os_mutex_lock(&lock);
    VFrame *f;
    while (!(f = free_frame(d)) && !d->quit && d->started) os_cond_wait(&wake, &lock, 5000000);
    if (f) f->busy = true;  // (ours while it is filled)
    os_mutex_unlock(&lock);
    if (!f) return false;
    uint64_t ybytes = (uint64_t)p->w * p->h, cw = (uint64_t)p->w / 2, ch = (uint64_t)p->h / 2;
    if (f->storage == 1 && f->buf && ybytes + cw * ch * 2 <= f->size) {
        // Its own buffer (Ocarina of Time, output format 3): NV12, Y then interleaved UV, no padding - the game copies
        // both planes (GetPixelPlaneFilledDataSize) to its textures and converts them itself, with its video network
        uint8_t *o = G2H(f->buf);
        for (int y = 0; y < p->h; y++) memcpy(o + (size_t)y * p->w, p->y + y * p->ys, (size_t)p->w);
        o += ybytes;
        for (uint64_t y = 0; y < ch; y++) {
            const uint8_t *u = p->u + y * p->cs, *v = p->v + y * p->cs;
            uint8_t *r = o + y * cw * 2;
            for (uint64_t x = 0; x < cw; x++) r[2 * x] = u[x], r[2 * x + 1] = v[x];
        }
        f->plane[0] = ybytes, f->plane[1] = cw * ch * 2;
        f->w = p->w, f->h = p->h;
    } else {
        if (!f->rgba || f->w != p->w || f->h != p->h) {
            free(f->rgba);
            f->rgba = malloc((size_t)p->w * p->h * 4);
            f->w = p->w, f->h = p->h;
        }
        pic_to_rgba(p, f->rgba);
    }
    os_mutex_lock(&lock);
    f->busy = false, f->ready = true, f->eos = false;
    f->pts = pts, f->seq = ++d->seq;
    KEvent *kout = d->kout;
    os_mutex_unlock(&lock);
    movie_signal(kout);
    static int nframes;
    if (nframes++ % 300 == 0)
        LOG("[movie2] video frame %d %dx%d (pts %lld ms)\n", nframes, p->w, p->h, (long long)(pts / 1000000));
    return true;
}

#ifdef NX_HAVE_DAV1D
static void av1_pictures(VDec *d) {
    Dav1dPicture pic = {0};
    while (dav1d_get_picture(d->av1, &pic) == 0) {
        static int nlog;
        if (pic.p.bpc != 8 || pic.p.layout != DAV1D_PIXEL_LAYOUT_I420) {
            if (nlog++ < 3) LOG("[movie2] av1 picture: %d bits, layout %d (only 8-bit 4:2:0 converts)\n", pic.p.bpc, pic.p.layout);
        } else {
            const Dav1dSequenceHeader *sh = pic.seq_hdr;
            int mc = sh ? (int)sh->mtrx : DAV1D_MC_BT709;
            if (nlog++ < 1) LOG("[movie2] av1 %dx%d, matrix %d, %s range\n", pic.p.w, pic.p.h, mc, sh && sh->color_range ? "full" : "limited");
            Pic p = {pic.data[0], pic.data[1], pic.data[2], pic.stride[0], pic.stride[1], pic.p.w, pic.p.h,
                     mc == DAV1D_MC_BT601 || mc == DAV1D_MC_SMPTE240 || mc == DAV1D_MC_BT470BG ? 601
                     : mc == DAV1D_MC_BT2020_NCL || mc == DAV1D_MC_BT2020_CL ? 2020 : 709,
                     sh && sh->color_range};
            if (!put_picture(d, &p, pic.m.timestamp)) { dav1d_picture_unref(&pic); return; }
        }
        dav1d_picture_unref(&pic);
    }
}
static void av1_decode(VDec *d, const Sample *s) {
    if (!d->codec_ok) {
        Dav1dSettings st;
        dav1d_default_settings(&st);
        st.n_threads = 4;
        st.max_frame_delay = 1;  // (a picture per sample, at once)
        d->codec_ok = dav1d_open(&d->av1, &st) == 0;
        if (!d->codec_ok) LOG("[movie2] dav1d_open failed\n");
    }
    if (!d->codec_ok || !s->size) return;
    Dav1dData data = {0};
    memcpy(dav1d_data_create(&data, s->size), s->data, s->size);
    data.m.timestamp = s->pts;
    while (data.sz) {
        int r = dav1d_send_data(d->av1, &data);
        if (r < 0 && r != DAV1D_ERR(EAGAIN)) {
            static int nlog;
            if (nlog++ < 5) LOG("[movie2] av1 decode error %d\n", r);
            dav1d_data_unref(&data);
            break;
        }
        av1_pictures(d);
    }
}
#endif

// Each decoder's thread: its samples in order through the decoder
static void dec_thread(void *arg) {
    VDec *d = arg;
    os_thread_set_name("movie2");
    os_mutex_lock(&lock);
    while (!d->quit) {
        Sample *s = d->q;
        if (!s || !d->started) { os_cond_wait(&wake, &lock, 5000000); continue; }
        d->q = s->next;
        if (!d->q) d->qtail = NULL;
        d->busy_decoding = true;
        os_mutex_unlock(&lock);
#ifdef NX_HAVE_DAV1D
        if (d->mime == 3) av1_decode(d, s);
#endif
        free(s->data);
        free(s);
        os_mutex_lock(&lock);
        d->busy_decoding = false;
        os_cond_broadcast(&wake);
    }
    os_mutex_unlock(&lock);
}

// ---- movie::VideoDecoder
HLE_FUNC("_ZN5movie12VideoDecoderC1Ev", vdec_ctor) {
    os_mutex_lock(&lock);
    dec_of(c->x[0]);
    os_mutex_unlock(&lock);
}
HLE_FUNC("_ZN5movie12VideoDecoderD1Ev", vdec_dtor) {
    os_mutex_lock(&lock);
    VDec *d = dec_of(c->x[0]);
    memset(d, 0, sizeof *d);
    os_mutex_unlock(&lock);
}
HLE_FUNC("_ZN5movie12VideoDecoder10InitializeEPvmN2nn5movie13MediaMimeTypeENS_24VideoDecoderOutputFormatENS_14VideoCodecModeE",
         vdec_initialize) {
    uint64_t obj = c->x[0];
    int mime = (int)c->x[3], fmt = (int)c->x[4], mode = (int)c->x[5];
    KEvent *kin, *kout;
    uint64_t ev_in = new_event(c, &kin), ev_out = new_event(c, &kout);
    os_mutex_lock(&lock);
    VDec *d = dec_of(obj);
    d->mime = mime, d->fmt = fmt, d->mode = mode;
    d->ev_in = ev_in, d->ev_out = ev_out, d->kin = kin, d->kout = kout;
    d->quit = false;
    if (!d->thread) d->thread = os_thread_create(dec_thread, d, 1 << 20);
    os_mutex_unlock(&lock);
    LOG("[movie2] decoder %llx: mime %d, output format %d, codec mode %d\n", (unsigned long long)obj, mime, fmt, mode);
    movie_signal(kin);  // (input always welcome)
    c->x[0] = ST_OK;
}
HLE_FUNC("_ZN5movie12VideoDecoder9ConfigureEPKN2nn5movie13MediaPropertyEPKvm", vdec_configure) {
    uint64_t obj = c->x[0], prop = c->x[1];
    int w = prop_get_i32(c, prop, "width", 0), h = prop_get_i32(c, prop, "height", 0);
    os_mutex_lock(&lock);
    VDec *d = dec_of(obj);
    d->width = w, d->height = h;
    os_mutex_unlock(&lock);
    LOG("[movie2] decoder %llx: %dx%d\n", (unsigned long long)obj, w, h);
    c->x[0] = ST_OK;
}
HLE_FUNC("_ZN5movie12VideoDecoder25GetVideoFrameRequirementsEPN2nn5movie13MediaPropertyE", vdec_frame_requirements) {
    uint64_t obj = c->x[0], prop = c->x[1];
    os_mutex_lock(&lock);
    VDec *d = dec_of(obj);
    int w = d->width ? d->width : 1920, h = d->height ? d->height : 1080;
    os_mutex_unlock(&lock);
    // as the SDK's (subsdk2 VideoDecoder::GetVideoFrameRequirements): the size, colour (Android's MediaFormat
    // values: BT.709, limited range, SDR) and the buffers - an NV12 frame out
    prop_call(c, CLEAR, prop, NULL, 0);
    prop_call(c, SET_I32, prop, "width", (uint32_t)w);
    prop_call(c, SET_I32, prop, "height", (uint32_t)h);
    prop_call(c, SET_I32, prop, "color-standard", 1);
    prop_call(c, SET_I32, prop, "color-range", 2);
    prop_call(c, SET_I32, prop, "color-transfer", 3);
    prop_call(c, SET_SIZE, prop, "input-buf-size", 4u << 20);
    prop_call(c, SET_SIZE, prop, "output-buf-size", (uint64_t)w * h * 3 / 2);
    c->x[0] = ST_OK;
}
HLE_FUNC("_ZN5movie12VideoDecoder18RegisterVideoFrameEPPNS_10VideoFrameEi", vdec_register_frames) {
    uint64_t obj = c->x[0];
    const uint64_t *list = G2H(c->x[1]);
    int n = (int)c->x[2];
    os_mutex_lock(&lock);
    VDec *d = dec_of(obj);
    for (int i = 0; i < n && d->nreg < MAX_REG; i++) {
        VFrame *f = frame_of(list[i]);
        f->handle = 0x100 + (uint32_t)(f - frames);
        d->reg[d->nreg++] = list[i];
    }
    os_mutex_unlock(&lock);
    c->x[0] = ST_OK;
}
HLE_FUNC("_ZN5movie12VideoDecoder18GetInputReadyEventEPPN2nn2os15SystemEventTypeE", vdec_input_event) {
    os_mutex_lock(&lock);
    ST64(c->x[1], dec_of(c->x[0])->ev_in);
    os_mutex_unlock(&lock);
    c->x[0] = ST_OK;
}
HLE_FUNC("_ZN5movie12VideoDecoder19GetOutputReadyEventEPPN2nn2os15SystemEventTypeE", vdec_output_event) {
    os_mutex_lock(&lock);
    ST64(c->x[1], dec_of(c->x[0])->ev_out);
    os_mutex_unlock(&lock);
    c->x[0] = ST_OK;
}
HLE_FUNC("_ZN5movie12VideoDecoder5StartEv", vdec_start) {
    os_mutex_lock(&lock);
    VDec *d = dec_of(c->x[0]);
    d->started = true;
    d->in_eos = false;
    d->last_input_ns = os_now_ns();
    os_cond_broadcast(&wake);
    os_mutex_unlock(&lock);
    c->x[0] = ST_OK;
}
HLE_FUNC("_ZN5movie12VideoDecoder4StopEv", vdec_stop) {
    os_mutex_lock(&lock);
    dec_of(c->x[0])->started = false;
    os_cond_broadcast(&wake);
    os_mutex_unlock(&lock);
    c->x[0] = ST_OK;
}
HLE_FUNC("_ZN5movie12VideoDecoder5FlushEv", vdec_flush) {
    os_mutex_lock(&lock);
    VDec *d = dec_of(c->x[0]);
    drop_queue(d);
    for (int i = 0; i < d->nreg; i++) { VFrame *f = frame_of(d->reg[i]); f->busy = f->ready = false; }
    d->in_eos = false;
    os_cond_broadcast(&wake);
    os_mutex_unlock(&lock);
    c->x[0] = ST_OK;
}
HLE_FUNC("_ZN5movie12VideoDecoder8FinalizeEv", vdec_finalize) {
    os_mutex_lock(&lock);
    VDec *d = dec_of(c->x[0]);
    d->quit = true;
    os_cond_broadcast(&wake);
    OsThread t = d->thread;
    d->thread = NULL;
    os_mutex_unlock(&lock);
    if (t) os_thread_join(t);
    os_mutex_lock(&lock);
    drop_queue(d);
#ifdef NX_HAVE_DAV1D
    if (d->codec_ok) dav1d_close(&d->av1);
#endif
    d->codec_ok = false;
    d->nreg = 0;
    d->started = false;
    os_mutex_unlock(&lock);
    c->x[0] = ST_OK;
}
HLE_FUNC("_ZN5movie12VideoDecoder11DecodeAsyncEPKN2nn5movie6BufferE", vdec_decode_async) {
    // nn::movie::Buffer: data @0, capacity @8, size @0x10, the time stamp (ns) @0x18, flags @0x20
    const uint8_t *b = G2H(c->x[1]);
    uint64_t data = *(const uint64_t *)b, size = *(const uint64_t *)(b + 0x10);
    int64_t pts = *(const int64_t *)(b + 0x18);
    uint32_t flags = *(const uint32_t *)(b + 0x20);
    static int nlog;
    if ((flags & ~4u) && nlog++ < 8)
        LOG("[movie2] DecodeAsync: %llu bytes, pts %lld ms, flags %#x\n", (unsigned long long)size, (long long)(pts / 1000000), flags);
    Sample *s = calloc(1, sizeof *s);
    s->size = size < (64u << 20) ? (uint32_t)size : 0;
    s->data = malloc(s->size ? s->size : 1);
    if (s->size) memcpy(s->data, G2H(data), s->size);
    s->pts = pts, s->flags = flags;
    os_mutex_lock(&lock);
    VDec *d = dec_of(c->x[0]);
    d->inputs++;
    {   // (debug) NX_MOVIE2_SKIP=<samples>: the second movie on ends there (past the title's, to the game without its opening)
        static int64_t skip = -2;
        static uint64_t seen_start;
        if (skip == -2) skip = getenv("NX_MOVIE2_SKIP") ? atoi(getenv("NX_MOVIE2_SKIP")) : -1;
        if (d->inputs == 1) seen_start++;
        if (skip >= 0 && seen_start > 1 && (int64_t)d->inputs > skip) s->size = 0, flags |= 8, s->flags = flags;
    }
    d->last_input_ns = os_now_ns();
    if (flags & 8) {
        d->in_eos = true;
        LOG("[movie2] decoder %llx: end of input after %llu samples, %llu pictures decoded\n", (unsigned long long)d->obj,
            (unsigned long long)d->inputs - 1, (unsigned long long)d->seq);
    }
    if (d->qtail) d->qtail->next = s; else d->q = s;
    d->qtail = s;
    os_cond_broadcast(&wake);
    KEvent *kout = d->kout;
    os_mutex_unlock(&lock);
    if (flags & 8) movie_signal(kout);  // (the end of stream may be the next frame out)
    c->x[0] = ST_OK;
}
HLE_FUNC("_ZN5movie12VideoDecoder17AcquireVideoFrameEPPNS_10VideoFrameE", vdec_acquire_frame) {
    uint64_t obj = c->x[0], out = c->x[1], got = 0, tex = 0;
    static int64_t idle_ms = -1;
    if (idle_ms < 0) idle_ms = getenv("NX_MOVIE2_EOS_IDLE_MS") ? atoi(getenv("NX_MOVIE2_EOS_IDLE_MS")) : 1000;
    os_mutex_lock(&lock);
    VDec *d = dec_of(obj);
    VFrame *best = NULL;
    for (int i = 0; i < d->nreg; i++) {
        VFrame *f = frame_of(d->reg[i]);
        if (f->ready && (!best || f->seq < best->seq)) best = f;
    }
    // nothing more to come (the input ended, or stopped coming, and all of it is decoded): a frame with the end
    bool drained = !d->q && !d->busy_decoding &&
                   (d->in_eos || !d->codec_ok || (os_now_ns() - d->last_input_ns) / 1000000 > (uint64_t)idle_ms);
    if (best) {
        best->ready = false, best->busy = true, got = best->obj;
        if (best->handle >= 0x100 && best->handle < 0x100 + MAX_FRAMES) tex = tex_of_handle[best->handle - 0x100];
    } else if (drained) {
        VFrame *f = free_frame(d);
        if (f) f->busy = true, f->eos = true, got = f->obj;
    }
    os_mutex_unlock(&lock);
    if (tex && best->rgba) nvn_texture_upload_rgba(tex, best->rgba, (uint32_t)best->w, (uint32_t)best->h, (uint32_t)best->w * 4);
    ST64(out, got);
    c->x[0] = got ? ST_OK : 1;
}
HLE_FUNC("_ZN5movie12VideoDecoder17ReleaseVideoFrameEPNS_10VideoFrameE", vdec_release_frame) {
    os_mutex_lock(&lock);
    frame_of(c->x[1])->busy = false;
    os_cond_broadcast(&wake);
    // (the last picture gone and nothing more to decode: the output event once more, for the frame with the end of stream -
    // Ocarina of Time acquires only on the event: its opening movie never ended and the screen stayed black)
    VDec *d = dec_of(c->x[0]);
    KEvent *kout = d->in_eos && !d->q && !d->busy_decoding ? d->kout : NULL;
    os_mutex_unlock(&lock);
    if (kout) movie_signal(kout);
    c->x[0] = ST_OK;
}

// ---- movie::VideoFrame (the game's objects; their state is kept here)
HLE_FUNC("_ZN5movie10VideoFrameC1Ev", vframe_ctor) {
    os_mutex_lock(&lock);
    VFrame *f = frame_of(c->x[0]);
    free(f->rgba);
    memset(f, 0, sizeof *f);
    f->obj = c->x[0];
    os_mutex_unlock(&lock);
}
HLE_FUNC("_ZN5movie10VideoFrame5ClearEv", vframe_clear) {
    os_mutex_lock(&lock);
    VFrame *f = frame_of(c->x[0]);
    f->eos = false;
    os_mutex_unlock(&lock);
    c->x[0] = ST_OK;
}
HLE_FUNC("_ZN5movie10VideoFrame19SetPixelStorageTypeENS_16PixelStorageTypeE", vframe_set_storage) {
    os_mutex_lock(&lock);
    frame_of(c->x[0])->storage = (int)c->x[1];
    LOG("[movie2] frame %llx: pixel storage %d\n", (unsigned long long)c->x[0], (int)c->x[1]);
    os_mutex_unlock(&lock);
    c->x[0] = ST_OK;
}
HLE_FUNC("_ZN5movie10VideoFrame9SetBufferEPvm", vframe_set_buffer) {
    os_mutex_lock(&lock);
    VFrame *f = frame_of(c->x[0]);
    f->buf = c->x[1], f->size = c->x[2];
    os_mutex_unlock(&lock);
    c->x[0] = ST_OK;
}
HLE_FUNC("_ZN5movie10VideoFrame9GetBufferEPPvPm", vframe_get_buffer) {
    os_mutex_lock(&lock);
    VFrame *f = frame_of(c->x[0]);
    uint64_t buf = f->buf, size = f->size;
    os_mutex_unlock(&lock);
    if (c->x[1]) ST64(c->x[1], buf);
    if (c->x[2]) ST64(c->x[2], size);
    c->x[0] = ST_OK;
}
HLE_FUNC("_ZN5movie10VideoFrame27GetPixelPlaneFilledDataSizeEPmNS_10PixelPlaneE", vframe_plane_size) {
    os_mutex_lock(&lock);
    uint64_t n = (uint32_t)c->x[2] < 2 ? frame_of(c->x[0])->plane[(uint32_t)c->x[2]] : 0;
    os_mutex_unlock(&lock);
    if (c->x[1]) ST64(c->x[1], n);
    c->x[0] = ST_OK;
}
HLE_FUNC("_ZN5movie10VideoFrame12GetTimeStampEPN2nn8TimeSpanE", vframe_timestamp) {
    os_mutex_lock(&lock);
    int64_t pts = frame_of(c->x[0])->pts;
    os_mutex_unlock(&lock);
    if (c->x[1]) ST64(c->x[1], pts);
    c->x[0] = ST_OK;
}
HLE_FUNC("_ZN5movie10VideoFrame19GetEndOfStreamStateEPb", vframe_get_eos) {
    os_mutex_lock(&lock);
    bool eos = frame_of(c->x[0])->eos;
    os_mutex_unlock(&lock);
    if (c->x[1]) ST8(c->x[1], eos);
    c->x[0] = ST_OK;
}
HLE_FUNC("_ZN5movie10VideoFrame19SetEndOfStreamStateEb", vframe_set_eos) {
    os_mutex_lock(&lock);
    frame_of(c->x[0])->eos = c->x[1] & 1;
    os_mutex_unlock(&lock);
    c->x[0] = ST_OK;
}
HLE_FUNC("_ZN5movie10VideoFrame20GetNativeImageHandleEPN2nn2gs17NativeImageHandleE", vframe_native_image) {
    os_mutex_lock(&lock);
    uint32_t h = frame_of(c->x[0])->handle;
    os_mutex_unlock(&lock);
    if (c->x[1]) ST32(c->x[1], h);
    c->x[0] = ST_OK;
}

// ---- NVN2 native images (nn::gs images a decoder writes; here, the frames' textures): imported by name by the game,
// so they stay off the SDK's NVN2 driver (which asks the graphics server - not there). An image is its builder's
// format and its frame's size; a texture made from one is an ordinary one of ours (nvnTextureInitialize through its
// host entry, with our TextureBuilder layout: objects.c), without storage - black until frames are decoded.
typedef struct { uint64_t obj; uint32_t format, handle; } NImage;
static NImage nimages[MAX_FRAMES];
static NImage *nimage_of(uint64_t obj) {
    for (int i = 0; i < MAX_FRAMES; i++) if (nimages[i].obj == obj) return &nimages[i];
    for (int i = 0; i < MAX_FRAMES; i++)
        if (!nimages[i].obj) { memset(&nimages[i], 0, sizeof nimages[i]); nimages[i].obj = obj; return &nimages[i]; }
    return &nimages[0];
}
// NativeImageBuilder (the game's memory, our layout): format @0, handle @4
HLE_FUNC("_Z32nvnNativeImageBuilderSetDefaultsP21NVNnativeImageBuilder", nimgb_defaults) { ST64(c->x[0], 0); }
HLE_FUNC("_Z30nvnNativeImageBuilderSetDeviceP21NVNnativeImageBuilderP9NVNdevice", nimgb_device) { (void)c; }
HLE_FUNC("_Z30nvnNativeImageBuilderSetFormatP21NVNnativeImageBuilder9NVNformat", nimgb_format) { ST32(c->x[0], c->x[1]); }
HLE_FUNC("_Z40nvnNativeImageBuilderSetMemoryPermissionP21NVNnativeImageBuilder30NVNnativeImageMemoryPermission",
         nimgb_permission) { (void)c; }
HLE_FUNC("_Z41nvnNativeImageBuilderSetNativeImageHandleP21NVNnativeImageBuilderN2nn2gs17NativeImageHandleE",
         nimgb_handle) { ST32(c->x[0] + 4, c->x[1]); }
HLE_FUNC("_Z24nvnNativeImageInitializeP14NVNnativeImagePK21NVNnativeImageBuilder", nimg_initialize) {
    os_mutex_lock(&lock);
    NImage *n = nimage_of(c->x[0]);
    n->format = *(const uint32_t *)G2H(c->x[1]);
    n->handle = *(const uint32_t *)G2H(c->x[1] + 4);
    LOG("[movie2] native image %llx: format %#x handle %#x\n", (unsigned long long)c->x[0], n->format, n->handle);
    os_mutex_unlock(&lock);
    c->x[0] = 1;
}
HLE_FUNC("_Z22nvnNativeImageFinalizeP14NVNnativeImage", nimg_finalize) {
    os_mutex_lock(&lock);
    memset(nimage_of(c->x[0]), 0, sizeof(NImage));
    os_mutex_unlock(&lock);
}
HLE_FUNC("_Z35nvnTextureInitializeFromNativeImageP10NVNtextureP14NVNnativeImage", tex_from_nimage) {
    static uint64_t init;
    if (!init) init = hle_register("nvnTextureInitialize", hle_lookup_impl("nvnTextureInitialize"));
    uint64_t tex = c->x[0];
    os_mutex_lock(&lock);
    uint32_t fmt = nimage_of(c->x[1])->format, handle = nimage_of(c->x[1])->handle, w = 0, h = 0;
    if (handle >= 0x100 && handle < 0x100 + MAX_FRAMES) tex_of_handle[handle - 0x100] = tex;
    for (int i = 0; i < MAX_DEC; i++) if (decs[i].obj && decs[i].width) w = decs[i].width, h = decs[i].height;
    os_mutex_unlock(&lock);
    uint8_t *b = hle_alloc(0x80);  // (objects.c's TextureBuilder: target @0xC, width, height, depth, levels, format @0x20)
    *(uint32_t *)(b + 0xC) = 1;   // 2D
    *(uint32_t *)(b + 0x10) = w ? w : 16;
    *(uint32_t *)(b + 0x14) = h ? h : 16;
    *(uint32_t *)(b + 0x18) = 1;
    *(uint32_t *)(b + 0x1C) = 1;
    *(uint32_t *)(b + 0x20) = fmt;
    b[0x28] = 2, b[0x29] = 3, b[0x2A] = 4, b[0x2B] = 5;  // (swizzle RGBA)
    uint64_t saved = c->x[30];
    c->x[1] = H2G(b);
    guest_call(c, init);
    c->x[30] = saved;
    c->x[0] = 1;
    static int nlog;
    if (nlog++ < 8)
        LOG("[movie2] texture %llx from native image (handle %#x) %ux%u format %#x\n", (unsigned long long)tex, handle, w, h, fmt);
}
