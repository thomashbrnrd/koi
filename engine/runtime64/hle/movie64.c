// nn::movie decoders (the SDK's "multimedia" library) on the host: VP9 with libvpx, Vorbis with libvorbis.
//
// The SDK decodes through Android's MediaCodec on NVIDIA's hardware decoder (NvMM / nvhost-nvdec), which isn't
// there. The game only constructs movie::Decoder directly (an import of main); everything else goes through its
// vtable, so the constructor installs a vtable of host functions here. The library's WebM extractor stays
// recompiled and feeds us the compressed samples. Contract (statuses, events, Buffer layout, output formats):
// docs/movie-decoder.md, reverse-engineered from Fire Emblem: Three Houses' copy of the library.
//
// Model: MediaCodec in asynchronous mode. Free input indices and filled output indices sit in FIFOs; the client
// learns about them from its DecoderEvents (nn::os events: input +0, output +8, format changed +0x10, error +0x18).
// Samples are decoded as output slots free up (the client releases them when it has presented / played them), so
// a movie is never decoded far ahead of playback.
#include <math.h>

#include <vorbis/codec.h>
#include <vpx/vp8dx.h>
#include <vpx/vpx_decoder.h>
#ifdef NX_HAVE_OPENH264  // (CMakeLists.txt: OpenH264 found)
#include <wels/codec_api.h>
#endif
#ifdef NX_HAVE_FAAD  // (CMakeLists.txt: FAAD2 found)
#include <neaacdec.h>
#endif

#include "../rt64.h"

enum { ST_OK = 0, ST_ERROR = 0x1000, ST_INVALID = 0x100b, ST_NO_OUTPUT = 0x100e, ST_NO_INPUT = 0x1011,
       ST_UNSUPPORTED = 0x4000, ST_TOO_SMALL = 0x1005 };
enum { TYPE_H264 = 1, TYPE_VP9 = 3, TYPE_AAC = 4, TYPE_VORBIS = 5 };
enum { MODE_BUFFER = 1, MODE_TEXTURE = 2 };  // DecoderMode: frames into the client's buffers / into its NVN texture
enum { FLAG_EOS = 4 };
enum { EV_INPUT = 1, EV_OUTPUT = 2, EV_FORMAT = 4 };
#define MAX_IN 8
#define MAX_OUT 64
#define AUDIO_CHUNK 1024  // frames per output buffer (the game's PCM buffers hold channels * 2048 bytes)

volatile int g_movie_video;  // a video frame has been decoded (objects.c NX_UNLOCK_FPS_UNTIL=movie)

typedef struct { int idx; uint32_t flags; int64_t pts; uint8_t *data; uint32_t size, alloc; bool busy, copied; } OutSlot;
typedef struct { int idx; uint8_t *data; uint32_t size; int64_t pts; uint32_t flags; } Pending;

typedef struct Dec {
    OsMutex lock;
    int type, fmt, mode;
    uint64_t events;  // guest DecoderEvents*
    bool configured, started, eos_in, eos_out;
    // input: guest buffers handed to the extractor
    int nin;
    uint64_t in_addr[MAX_IN];
    uint32_t in_cap;
    int in_fifo[MAX_IN], in_n;
    Pending pend[MAX_IN];
    int npend;
    // output
    int nout;
    OutSlot out[MAX_OUT];
    int out_fifo[MAX_OUT], out_n;
    // video
    int w, h;
    int cs, full;  // (VP9: the stream's colour space, VPX_CS_*, and range - 1: full; else 0, 0: BT.709/601 by size, limited)
    bool fmt_queried;  // the client has read the current format (its textures exist): frames may follow
    bool client_releases;  // (mode 2) the client releases the indices it copied itself (m_release_output)
    vpx_codec_ctx_t vpx;
    bool vpx_ok;
#ifdef NX_HAVE_OPENH264
    ISVCDecoder *h264;  // (OpenH264)
#endif
    // audio
    int channels, rate;
    vorbis_info vi;
    vorbis_comment vc;
    vorbis_dsp_state vd;
    vorbis_block vb;
    bool vorbis_ok;
#ifdef NX_HAVE_FAAD
    NeAACDecHandle aac;  // (FAAD2)
#endif
} Dec;

// NX_LOG_MOVIE=1 (debug): the client's calls, the first 80 of each kind ("[movie] type N: ..."); =<n>: the first n
static int mtrace_max(void) {
    static int max = -1;
    if (max < 0) max = !getenv("NX_LOG_MOVIE") ? 0 : atoi(getenv("NX_LOG_MOVIE")) > 1 ? atoi(getenv("NX_LOG_MOVIE")) : 80;
    return max;
}
static bool mtrace_on(void) { return mtrace_max() > 0; }
#define MTRACE(...) do { static int n_; if (n_ < mtrace_max()) n_++, LOG(__VA_ARGS__); } while (0)

// ---- guest helpers (called on the guest thread that called us; scratch space below its stack pointer)
static uint64_t sym(const char *name, uint64_t *cache) {
    if (!*cache) *cache = guest_sym(name);
    return *cache;
}
static uint64_t scratch(Cpu *c, size_t n) {
    c->sp = (c->sp - n) & ~15ull;
    return c->sp;
}
static uint64_t gstr(Cpu *c, const char *s) {
    uint64_t a = scratch(c, strlen(s) + 1);
    memcpy(G2H(a), s, strlen(s) + 1);
    return a;
}
static bool md_find_int32(Cpu *c, uint64_t md, const char *key, int32_t *out) {
    static uint64_t fn;
    uint64_t sp = c->sp, k = gstr(c, key), o = scratch(c, 16);
    ST32(o, 0);
    c->x[0] = md; c->x[1] = k; c->x[2] = o;
    guest_call(c, sym("_ZNK5movie9MediaData9FindInt32EPKcPi", &fn));
    bool found = (uint8_t)c->x[0] != 0;
    if (found) *out = (int32_t)LD32(o);
    c->sp = sp;
    return found;
}
static void md_set_int32(Cpu *c, uint64_t md, const char *key, int32_t v) {
    static uint64_t fn;
    uint64_t sp = c->sp, k = gstr(c, key);
    c->x[0] = md; c->x[1] = k; c->x[2] = (uint32_t)v;
    guest_call(c, sym("_ZN5movie9MediaData8SetInt32EPKci", &fn));
    c->sp = sp;
}
static void md_set_rect(Cpu *c, uint64_t md, const char *key, int l, int t, int r, int b) {
    static uint64_t fn;
    uint64_t sp = c->sp, k = gstr(c, key);
    c->x[0] = md; c->x[1] = k; c->x[2] = (uint32_t)l; c->x[3] = (uint32_t)t; c->x[4] = (uint32_t)r; c->x[5] = (uint32_t)b;
    guest_call(c, sym("_ZN5movie9MediaData7SetRectEPKciiii", &fn));
    c->sp = sp;
}
// a Buffer entry's bytes (movie::Buffer: offset +0, size +4, base +0x28)
static const uint8_t *md_find_buffer(Cpu *c, uint64_t md, const char *key, uint32_t *size) {
    static uint64_t fn;
    uint64_t sp = c->sp, k = gstr(c, key), o = scratch(c, 16);
    ST64(o, 0);
    c->x[0] = md; c->x[1] = k; c->x[2] = o;
    guest_call(c, sym("_ZNK5movie9MediaData10FindBufferEPKcPPNS_6BufferE", &fn));
    bool found = (uint8_t)c->x[0] != 0;
    uint64_t b = LD64(o);
    c->sp = sp;
    if (!found || !b || !LD64(b + 0x28)) return NULL;
    *size = LD32(b + 4);
    return (const uint8_t *)G2H(LD64(b + 0x28) + LD32(b));
}
static void signal_events(Cpu *c, uint64_t events, int which) {
    static uint64_t fn;
    if (!events) return;
    for (int i = 0; i < 3; i++) {
        if (!(which & (1 << i))) continue;
        uint64_t ev = LD64(events + 8 * i);
        if (!ev) continue;
        uint64_t lr = c->x[30];
        c->x[0] = ev;
        guest_call(c, sym("_ZN2nn2os11SignalEventEPNS0_9EventTypeE", &fn));
        c->x[30] = lr;
    }
}

// ---- guest memory for input buffers: reused between movies (the HLE heap is never freed)
static struct { uint64_t addr; uint32_t size; bool used; } blocks[64];
static OsMutex blocks_lock = OS_MUTEX_INIT;
static uint64_t block_get(uint32_t size) {
    os_mutex_lock(&blocks_lock);
    uint64_t a = 0;
    for (int i = 0; i < 64 && !a; i++)
        if (blocks[i].addr && !blocks[i].used && blocks[i].size >= size) { blocks[i].used = true; a = blocks[i].addr; }
    for (int i = 0; i < 64 && !a; i++)
        if (!blocks[i].addr) {
            blocks[i].addr = H2G(hle_alloc(size));
            blocks[i].size = size;
            blocks[i].used = true;
            a = blocks[i].addr;
        }
    os_mutex_unlock(&blocks_lock);
    if (!a) FATAL("[movie] out of input buffer blocks\n");
    return a;
}
static void block_put(uint64_t a) {
    os_mutex_lock(&blocks_lock);
    for (int i = 0; i < 64; i++)
        if (blocks[i].addr == a) blocks[i].used = false;
    os_mutex_unlock(&blocks_lock);
}

// ---- output slots
static int free_slots(Dec *d) {
    int n = 0;
    for (int i = 0; i < d->nout; i++) n += !d->out[i].busy;
    return n;
}
static OutSlot *push_out(Dec *d, uint32_t size, int64_t pts, uint32_t flags) {
    for (int i = 0; i < d->nout; i++) {
        OutSlot *s = &d->out[i];
        if (s->busy) continue;
        if (s->alloc < size) { free(s->data); s->data = malloc(size); s->alloc = size; }
        s->busy = true;
        s->size = size;
        s->pts = pts;
        s->flags = flags;
        d->out_fifo[d->out_n++] = i;
        return s;
    }
    return NULL;  // (pump checks for room first)
}

// ---- decoding
// One decoded I420 picture into an output slot as packed NV12: Y w*h (pitch w), then interleaved UV (w/2 pairs per
// row) for h/2 rows. A new size first asks the client to read the format again. Returns the events.
static int emit_i420(Dec *d, int w, int h, const uint8_t *py, int ys, const uint8_t *pu, const uint8_t *pv, int uvs, int64_t pts) {
    int ev = 0;
    if (w != d->w || h != d->h) {  // (new size: the client must read the format again before more frames)
        LOG("[movie] video size %dx%d\n", w, h);
        d->w = w, d->h = h;
        d->fmt_queried = false;
        ev |= EV_FORMAT;
    }
    uint32_t ysz = (uint32_t)(w * h), uvw = (uint32_t)(w / 2), uvh = (uint32_t)(h / 2);
    OutSlot *s = push_out(d, ysz + 2 * uvw * uvh, pts, 0);
    if (!s) return ev;
    g_movie_video = 1;
    static int nframes;
    if (nframes++ % 300 == 0) LOG("[movie] video frame %d (pts %lld us)\n", nframes, (long long)pts);
    uint8_t *dst = s->data;
    for (int y = 0; y < h; y++) memcpy(dst + (size_t)y * w, py + (size_t)y * ys, (size_t)w);
    uint8_t *uv = dst + ysz;
    for (uint32_t y = 0; y < uvh; y++) {
        const uint8_t *u = pu + (size_t)y * uvs, *v = pv + (size_t)y * uvs;
        uint8_t *o = uv + (size_t)y * uvw * 2;
        for (uint32_t x = 0; x < uvw; x++) { o[2 * x] = u[x]; o[2 * x + 1] = v[x]; }
    }
    return ev | EV_OUTPUT;
}

// H.264 for OpenH264 wants Annex B (start codes). Android's extractors hand samples and csd-0 / csd-1 (SPS / PPS)
// over that way already; a length-prefixed (AVCC, 4-byte lengths) sample is converted. Returns a malloc'd copy.
static uint8_t *annexb(const uint8_t *p, uint32_t n, uint32_t *out_n) {
    bool sc = n >= 4 && p[0] == 0 && p[1] == 0 && (p[2] == 1 || (p[2] == 0 && p[3] == 1));
    uint8_t *o = malloc((size_t)n + 64);
    if (sc) { memcpy(o, p, n); *out_n = n; return o; }
    uint32_t k = 0, m = 0, cap = n + 64;
    while (k + 4 <= n) {
        uint32_t len = (uint32_t)p[k] << 24 | (uint32_t)p[k + 1] << 16 | (uint32_t)p[k + 2] << 8 | p[k + 3];
        k += 4;
        if (len > n - k) break;
        if (m + 4 + len > cap) o = realloc(o, cap = (m + 4 + len) * 2);
        o[m] = 0, o[m + 1] = 0, o[m + 2] = 0, o[m + 3] = 1;
        memcpy(o + m + 4, p + k, len);
        m += 4 + len, k += len;
    }
    *out_n = m;
    return o;
}

// An MP4 avcC record (version 1: profile, compatibility, level, length size, then counted SPS and PPS entries, each
// with a 16-bit length) as Annex B SPS and PPS. Returns a malloc'd copy.
static uint8_t *avcc_config(const uint8_t *p, uint32_t n, uint32_t *out_n) {
    uint8_t *o = malloc((size_t)n * 2 + 16);
    uint32_t k = 5, m = 0;
    for (int set = 0; set < 2 && k < n; set++) {
        uint32_t cnt = set ? p[k] : p[k] & 0x1F;
        k++;
        for (uint32_t i = 0; i < cnt && k + 2 <= n; i++) {
            uint32_t len = (uint32_t)p[k] << 8 | p[k + 1];
            k += 2;
            if (len > n - k) break;
            o[m] = 0, o[m + 1] = 0, o[m + 2] = 0, o[m + 3] = 1;
            memcpy(o + m + 4, p + k, len);
            m += 4 + len, k += len;
        }
    }
    *out_n = m;
    return o;
}

#ifndef NX_HAVE_OPENH264
static int decode_h264(Dec *d, const Pending *p) { (void)d, (void)p; return 0; }
#else
static int decode_h264(Dec *d, const Pending *p) {
    uint32_t n;
    uint8_t *buf = annexb(p->data, p->size, &n);
    uint8_t *pl[3] = {0};
    SBufferInfo bi;
    memset(&bi, 0, sizeof bi);
    bi.uiInBsTimeStamp = (unsigned long long)p->pts;  // (B-frames: pictures come out in display order, their own pts)
    DECODING_STATE st = (*d->h264)->DecodeFrameNoDelay(d->h264, buf, (int)n, pl, &bi);
    free(buf);
    if (st != dsErrorFree) {
        static int nlog;
        if (nlog++ < 5) LOG("[movie] h264 decode state %#x (pts %lld)\n", (unsigned)st, (long long)p->pts);
    }
    if (bi.iBufferStatus != 1 || !pl[0]) return 0;
    const SSysMEMBuffer *sb = &bi.UsrData.sSystemBuffer;
    return emit_i420(d, sb->iWidth, sb->iHeight, pl[0], sb->iStride[0], pl[1], pl[2], sb->iStride[1], (int64_t)bi.uiOutYuvTimeStamp);
}
#endif

static int decode_vp9(Dec *d, const Pending *p) {
    int ev = 0;
    if (vpx_codec_decode(&d->vpx, p->data, p->size, NULL, 0) != VPX_CODEC_OK) {
        static int nlog;
        if (nlog++ < 5) LOG("[movie] vp9 decode error: %s\n", vpx_codec_error_detail(&d->vpx) ? vpx_codec_error_detail(&d->vpx) : vpx_codec_error(&d->vpx));
        return 0;
    }
    vpx_codec_iter_t it = NULL;
    vpx_image_t *img;
    while ((img = vpx_codec_get_frame(&d->vpx, &it))) {
        int w = (int)img->d_w, h = (int)img->d_h;
        if (w != d->w || h != d->h) {  // (new size: the client must read the format again before more frames)
            LOG("[movie] video size %dx%d\n", w, h);
            d->w = w, d->h = h;
            d->fmt_queried = false;
            ev |= EV_FORMAT;
        }
        if ((int)img->cs != d->cs || (img->range == VPX_CR_FULL_RANGE) != d->full) {
            d->cs = (int)img->cs, d->full = img->range == VPX_CR_FULL_RANGE;
            LOG("[movie] vp9 colour space %d (1 BT.601, 2 BT.709, 3 SMPTE-170, 4 SMPTE-240, 5 BT.2020, 7 sRGB), %s range\n",
                d->cs, d->full ? "full" : "limited");
        }
        // packed NV12: Y w*h (pitch w), then interleaved UV (w/2 pairs per row) for h/2 rows
        uint32_t ysz = (uint32_t)(w * h), uvw = (uint32_t)(w / 2), uvh = (uint32_t)(h / 2);
        OutSlot *s = push_out(d, ysz + 2 * uvw * uvh, p->pts, 0);
        if (!s) break;
        g_movie_video = 1;
        static int nframes;
        if (nframes++ % 300 == 0) LOG("[movie] video frame %d (pts %lld us)\n", nframes, (long long)p->pts);
        uint8_t *dst = s->data;
        if (img->fmt != VPX_IMG_FMT_I420) {
            static int nlog;
            if (nlog++ < 3) LOG("[movie] vp9 image format %#x (only I420 converts)\n", img->fmt);
            memset(dst, 0x80, s->size);
        } else {
            for (int y = 0; y < h; y++) memcpy(dst + (size_t)y * w, img->planes[0] + (size_t)y * img->stride[0], (size_t)w);
            uint8_t *uv = dst + ysz;
            for (uint32_t y = 0; y < uvh; y++) {
                const uint8_t *u = img->planes[1] + (size_t)y * img->stride[1], *v = img->planes[2] + (size_t)y * img->stride[2];
                uint8_t *o = uv + (size_t)y * uvw * 2;
                for (uint32_t x = 0; x < uvw; x++) { o[2 * x] = u[x]; o[2 * x + 1] = v[x]; }
            }
        }
        ev |= EV_OUTPUT;
    }
    return ev;
}

static int16_t pcm16(float f) {
    int v = (int)lrintf(f * 32767.0f);
    return (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
}
static int decode_vorbis(Dec *d, const Pending *p) {
    ogg_packet op = {.packet = p->data, .bytes = p->size, .packetno = 3};
    if (vorbis_synthesis(&d->vb, &op) != 0) return 0;
    vorbis_synthesis_blockin(&d->vd, &d->vb);
    int ev = 0;
    int64_t done = 0;
    float **pcm;
    int n;
    while ((n = vorbis_synthesis_pcmout(&d->vd, &pcm)) > 0) {
        if (n > AUDIO_CHUNK) n = AUDIO_CHUNK;
        int ch = d->channels;
        OutSlot *s = push_out(d, (uint32_t)(n * ch * 2), p->pts + done * 1000000 / d->rate, 0);
        if (!s) break;
        int16_t *o = (int16_t *)s->data;
        for (int i = 0; i < n; i++)
            for (int k = 0; k < ch; k++) o[i * ch + k] = pcm16(pcm[k][i]);
        vorbis_synthesis_read(&d->vd, n);
        done += n;
        ev |= EV_OUTPUT;
    }
    return ev;
}

#ifndef NX_HAVE_FAAD
static int decode_aac(Dec *d, const Pending *p) { (void)d, (void)p; return 0; }
#else
// The AudioSpecificConfig in an MP4 "esds" (as the MP4 extractor hands it over: ES_Descriptor 0x03 -> DecoderConfig
// Descriptor 0x04 -> DecoderSpecificInfo 0x05; with or without the box's 4 version / flags bytes). NULL: none.
static const uint8_t *esds_asc(const uint8_t *p, uint32_t n, uint32_t *out_n) {
    uint32_t k = n > 4 && p[0] == 0 && p[4] == 3 ? 4 : 0;
    for (int want = 3; want <= 5 && k < n; want++) {
        uint8_t tag = p[k++];
        uint32_t len = 0;
        for (int i = 0; i < 4 && k < n; i++) {
            uint8_t b = p[k++];
            len = len << 7 | (b & 0x7F);
            if (!(b & 0x80)) break;
        }
        if (tag != want || len > n - k) return NULL;
        if (want == 5) { *out_n = len; return p + k; }
        if (want == 3) {  // ES_ID, flags, then the optional dependsOn ES_ID, URL, OCR ES_ID
            if (k + 3 > n) return NULL;
            uint8_t fl = p[k + 2];
            k += 3;
            if (fl & 0x80) k += 2;
            if ((fl & 0x40) && k < n) k += 1u + p[k];
            if (fl & 0x20) k += 2;
        } else
            k += 13;  // (DecoderConfigDescriptor: object type, stream type, buffer size, max / average bitrate)
    }
    return NULL;
}

// One raw AAC frame (the MP4 extractor's sample: no ADTS header) into PCM16 output slots of AUDIO_CHUNK frames.
static int decode_aac(Dec *d, const Pending *p) {
    NeAACDecFrameInfo fi;
    int16_t *pcm = NeAACDecDecode(d->aac, &fi, p->data, p->size);
    if (fi.error) {
        static int nlog;
        if (nlog++ < 5) LOG("[movie] aac decode error: %s (pts %lld)\n", NeAACDecGetErrorMessage(fi.error), (long long)p->pts);
        return 0;
    }
    int ch = fi.channels ? fi.channels : d->channels;
    if (!pcm || !ch || !fi.samples) return 0;
    if (ch != d->channels) {  // (the stream's own channel count wins over the container's: the client re-reads it)
        static int nlog;
        if (nlog++ < 3) LOG("[movie] aac: %d channels in the stream, %d in the format\n", ch, d->channels);
    }
    int ev = 0, frames = (int)(fi.samples / (unsigned long)ch);
    for (int done = 0; done < frames;) {
        int n = frames - done > AUDIO_CHUNK ? AUDIO_CHUNK : frames - done;
        OutSlot *s = push_out(d, (uint32_t)(n * d->channels * 2), p->pts + (int64_t)done * 1000000 / d->rate, 0);
        if (!s) break;
        int16_t *o = (int16_t *)s->data;
        for (int i = 0; i < n; i++)
            for (int k = 0; k < d->channels; k++) o[i * d->channels + k] = k < ch ? pcm[(done + i) * ch + k] : 0;
        done += n;
        ev |= EV_OUTPUT;
    }
    return ev;
}
#endif

// Decode pending samples while there is room for their output (lock held). Returns the events to signal.
static int pump(Dec *d) {
    int ev = 0;
    while (d->npend && d->started) {
        bool video = d->type == TYPE_VP9 || d->type == TYPE_H264;
        if (video && !d->fmt_queried) break;
        if (free_slots(d) < (video ? 2 : 6)) break;
        Pending p = d->pend[0];
        memmove(d->pend, d->pend + 1, (size_t)--d->npend * sizeof *d->pend);
        if (p.size && !((p.flags & FLAG_EOS) && p.size == d->in_cap))  // (GRID ends its movies with a whole buffer of nothing)
            ev |= d->type == TYPE_VP9 ? decode_vp9(d, &p) : d->type == TYPE_H264 ? decode_h264(d, &p)
                : d->type == TYPE_AAC ? decode_aac(d, &p) : decode_vorbis(d, &p);
        free(p.data);
        if ((p.flags & FLAG_EOS) && !d->eos_out) {
            if (push_out(d, 0, p.pts, FLAG_EOS)) { d->eos_out = true; ev |= EV_OUTPUT; }
        }
        if (p.flags & FLAG_EOS) d->eos_in = true;  // (end-of-stream inputs aren't handed out again: the client
        else {                                       // sends every free index with the flag when its file ends)
            d->in_fifo[d->in_n++] = p.idx;
            ev |= EV_INPUT;
        }
    }
    return ev;
}

// ---- the vtable (x0 = the movie::Decoder; its +8 holds our Dec)
static Dec *dec_of(Cpu *c) { return (Dec *)(uintptr_t)LD64(c->x[0] + 8); }

static void free_codec(Dec *d) {
    if (d->vpx_ok) vpx_codec_destroy(&d->vpx);
#ifdef NX_HAVE_OPENH264
    if (d->h264) {
        (*d->h264)->Uninitialize(d->h264);
        WelsDestroyDecoder(d->h264);
        d->h264 = NULL;
    }
#endif
#ifdef NX_HAVE_FAAD
    if (d->aac) {
        NeAACDecClose(d->aac);
        d->aac = NULL;
    }
#endif
    if (d->vorbis_ok) {
        vorbis_block_clear(&d->vb);
        vorbis_dsp_clear(&d->vd);
    }
    if (d->type == TYPE_VORBIS) {
        vorbis_comment_clear(&d->vc);
        vorbis_info_clear(&d->vi);
    }
    d->vpx_ok = d->vorbis_ok = false;
}

static void m_dtor(Cpu *c) {
    Dec *d = dec_of(c);
    if (d) {
        free_codec(d);
        for (int i = 0; i < d->nin; i++) block_put(d->in_addr[i]);
        for (int i = 0; i < d->npend; i++) free(d->pend[i].data);
        for (int i = 0; i < MAX_OUT; i++) free(d->out[i].data);
        free(d);
        ST64(c->x[0] + 8, 0);
    }
    c->x[0] = 0;
}

// Vorbis headers: csd-0 = identification, csd-1 = setup (Matroska's CodecPrivate split as Android does). A csd-0
// holding all three Xiph-laced headers (CodecPrivate as is) works too.
static bool vorbis_setup(Dec *d, const uint8_t *id, uint32_t idn, const uint8_t *setup, uint32_t setupn) {
    static const uint8_t comment[] = {3, 'v', 'o', 'r', 'b', 'i', 's', 0, 0, 0, 0, 0, 0, 0, 0, 1};
    const uint8_t *pk[3] = {id, comment, setup};
    long len[3] = {idn, sizeof comment, setupn};
    if (id && idn > 3 && id[0] == 2 && !setup) {  // laced: count - 1, then sizes of all but the last
        const uint8_t *q = id + 1, *end = id + idn;
        long sz[2] = {0, 0};
        for (int k = 0; k < 2; k++) {
            while (q < end && *q == 255) { sz[k] += 255; q++; }
            if (q < end) sz[k] += *q++;
        }
        pk[0] = q; len[0] = sz[0];
        pk[1] = q + sz[0]; len[1] = sz[1];
        pk[2] = q + sz[0] + sz[1]; len[2] = end - pk[2];
    }
    if (!pk[0] || !pk[2] || len[2] <= 0) return false;
    vorbis_info_init(&d->vi);
    vorbis_comment_init(&d->vc);
    for (int k = 0; k < 3; k++) {
        ogg_packet op = {.packet = (unsigned char *)pk[k], .bytes = len[k], .b_o_s = k == 0, .packetno = k};
        if (vorbis_synthesis_headerin(&d->vi, &d->vc, &op) != 0) {
            LOG("[movie] vorbis header %d rejected\n", k);
            return false;
        }
    }
    if (vorbis_synthesis_init(&d->vd, &d->vi) != 0) return false;
    vorbis_block_init(&d->vd, &d->vb);
    d->vorbis_ok = true;
    d->channels = d->vi.channels;
    d->rate = (int)d->vi.rate;
    return true;
}

static void m_configure(Cpu *c) {
    Dec *d = dec_of(c);
    uint64_t md = c->x[1];
    if (!d || !md) { c->x[0] = ST_INVALID; return; }
    os_mutex_lock(&d->lock);
    free_codec(d);
    bool ok = false;
    if (d->type == TYPE_VP9 && ((d->mode == MODE_BUFFER && d->fmt == 4) || d->mode == MODE_TEXTURE)) {
        int32_t w = 0, h = 0, maxin = 0;
        md_find_int32(c, md, "width", &w);
        md_find_int32(c, md, "height", &h);
        md_find_int32(c, md, "max-input-size", &maxin);
        d->w = w, d->h = h;
        vpx_codec_dec_cfg_t cfg = {.threads = 4, .w = (unsigned)w, .h = (unsigned)h};
        ok = vpx_codec_dec_init(&d->vpx, vpx_codec_vp9_dx(), &cfg, 0) == VPX_CODEC_OK;
        d->vpx_ok = ok;
        d->nin = 4;
        // (16 frames: a player holds the decoded frames it pre-rolls (Smash's, all of them until playback starts), and
        // its readers take samples in timestamp order across the file's tracks - with 6 slots the video stopped the
        // reader at 5 frames, and the audio behind it at 14 of the 16 buffers Smash's pre-roll waits to fill:
        // games/smash/patches.py has the rest of it.)
        d->nout = 16;
        d->in_cap = maxin > 0 ? (uint32_t)maxin : (uint32_t)(w * h * 3 / 2);
        if (d->in_cap < 0x40000) d->in_cap = 0x40000;
        LOG("[movie] VP9 %dx%d, input buffers %u bytes\n", w, h, d->in_cap);
#ifdef NX_HAVE_OPENH264
    } else if (d->type == TYPE_H264 && ((d->mode == MODE_BUFFER && d->fmt == 4) || d->mode == MODE_TEXTURE)) {
        // (OpenH264: SPS / PPS from csd-0 / csd-1 first, then the samples - Mario Kart 8 Deluxe's course previews)
        int32_t w = 0, h = 0, maxin = 0;
        md_find_int32(c, md, "width", &w);
        md_find_int32(c, md, "height", &h);
        md_find_int32(c, md, "max-input-size", &maxin);
        d->w = w, d->h = h;
        SDecodingParam prm;
        memset(&prm, 0, sizeof prm);
        prm.sVideoProperty.eVideoBsType = VIDEO_BITSTREAM_AVC;
        prm.eEcActiveIdc = ERROR_CON_SLICE_COPY;
        ok = WelsCreateDecoder(&d->h264) == 0 && d->h264 && (*d->h264)->Initialize(d->h264, &prm) == cmResultSuccess;
        if (ok) {
            int threads = 0;
            (*d->h264)->SetOption(d->h264, DECODER_OPTION_NUM_OF_THREADS, &threads);
            // (the SPS / PPS: csd-0 / csd-1 as Android's MediaCodec gets them, or the MP4 extractor's "avcc" record,
            // which this library's client hands over as it is - Mario Kart 8 Deluxe's samples carry none in-band)
            uint32_t an = 0, am = 0;
            const uint8_t *avcc = md_find_buffer(c, md, "avcc", &an);
            if (avcc && an > 7 && avcc[0] == 1) {
                uint8_t *ab = avcc_config(avcc, an, &am), *pl[3] = {0};
                SBufferInfo bi;
                memset(&bi, 0, sizeof bi);
                (*d->h264)->DecodeFrameNoDelay(d->h264, ab, (int)am, pl, &bi);
                free(ab);
                LOG("[movie] H.264 avcc: %u bytes -> %u bytes of SPS / PPS\n", an, am);
            }
            for (int k = 0; k < 2; k++) {
                uint32_t n = 0, m = 0;
                const uint8_t *csd = md_find_buffer(c, md, k ? "csd-1" : "csd-0", &n);
                if (!csd || !n) continue;
                uint8_t *ab = csd[0] == 1 && n > 7 ? avcc_config(csd, n, &m) : annexb(csd, n, &m), *pl[3] = {0};
                SBufferInfo bi;
                memset(&bi, 0, sizeof bi);
                (*d->h264)->DecodeFrameNoDelay(d->h264, ab, (int)m, pl, &bi);
                free(ab);
            }
        }
        d->nin = 4;
        d->nout = 16;  // (as VP9's: a player pre-rolls decoded frames)
        d->in_cap = maxin > 0 ? (uint32_t)maxin : (uint32_t)(w * h * 3 / 2);
        if (d->in_cap < 0x40000) d->in_cap = 0x40000;
        LOG("[movie] H.264 %dx%d %s, input buffers %u bytes\n", w, h, ok ? "ok" : "FAILED", d->in_cap);
#endif
    } else if (d->type == TYPE_VORBIS && d->mode == 1 && d->fmt == 1) {
        uint32_t idn = 0, setupn = 0;
        const uint8_t *id = md_find_buffer(c, md, "csd-0", &idn), *setup = md_find_buffer(c, md, "csd-1", &setupn);
        ok = vorbis_setup(d, id, idn, setup, setupn);
        d->nin = 8;
        d->nout = MAX_OUT;
        d->in_cap = 0x10000;
        LOG("[movie] Vorbis %s: %d channels, %d Hz (csd-0 %u bytes, csd-1 %u bytes)\n", ok ? "ok" : "FAILED",
            d->channels, d->rate, idn, setupn);
#ifdef NX_HAVE_FAAD
    } else if (d->type == TYPE_AAC && d->mode == MODE_BUFFER && d->fmt == 1) {
        // (FAAD2: csd-0 is the MP4 esds AudioSpecificConfig - Darksiders II's MP4 movies; PCM16 out, as Vorbis's)
        uint32_t n = 0, en = 0;
        const uint8_t *asc = md_find_buffer(c, md, "csd-0", &n), *esds = asc ? NULL : md_find_buffer(c, md, "esds", &en);
        if (esds) asc = esds_asc(esds, en, &n);  // (the MP4 extractor: an esds, not a csd-0)
        int32_t ch = 0, rate = 0;
        md_find_int32(c, md, "channel-count", &ch);
        md_find_int32(c, md, "sample-rate", &rate);
        d->aac = NeAACDecOpen();
        unsigned long r = 0;
        unsigned char k = 0;
        if (d->aac) {
            NeAACDecConfigurationPtr cfg = NeAACDecGetCurrentConfiguration(d->aac);
            cfg->outputFormat = FAAD_FMT_16BIT;
            cfg->downMatrix = 0;
            NeAACDecSetConfiguration(d->aac, cfg);
            ok = asc && n >= 2 && NeAACDecInit2(d->aac, (unsigned char *)asc, n, &r, &k) == 0;
        }
        d->channels = k ? k : ch;
        d->rate = r ? (int)r : rate;
        ok = ok && d->channels > 0 && d->rate > 0;
        d->nin = 8;
        d->nout = MAX_OUT;
        d->in_cap = 0x10000;
        LOG("[movie] AAC %s: %d channels, %d Hz (container %d / %d, config %u bytes%s)\n", ok ? "ok" : "FAILED",
            d->channels, d->rate, ch, rate, n, esds ? " from the esds" : "");
#endif
    } else {
        LOG("[movie] decoder type %d / format %d / mode %d not supported\n", d->type, d->fmt, d->mode);
    }
    if (ok && !d->in_addr[0])
        for (int i = 0; i < d->nin; i++) d->in_addr[i] = block_get(d->in_cap);
    d->configured = ok;
    os_mutex_unlock(&d->lock);
    c->x[0] = ok ? ST_OK : ST_UNSUPPORTED;
}

static void m_register_events(Cpu *c) {
    Dec *d = dec_of(c);
    MTRACE("[movie] type %d: RegisterClientEvents %llx (started %d)\n", d ? d->type : -1, (unsigned long long)c->x[1],
           d ? d->started : -1);
    if (d) d->events = c->x[1];
    c->x[0] = d ? ST_OK : ST_ERROR;
}

// the format keys of the current output (GetOutputFormat) or of one output buffer (GetOutputBufferFormat)
static void put_format(Cpu *c, Dec *d, uint64_t md) {
    if (d->type == TYPE_VP9 || d->type == TYPE_H264) {
        md_set_int32(c, md, "width", d->w);
        md_set_int32(c, md, "height", d->h);
        md_set_int32(c, md, "stride", d->w);
        md_set_int32(c, md, "slice-height", d->h);
        md_set_rect(c, md, "crop", 0, 0, d->w - 1, d->h - 1);
        // (the packed NV12 layout, as DecoderImpl::GetOutputFormat reports it with a crop: newer players - Smash's -
        // place the UV plane by these instead of assuming it)
        md_set_int32(c, md, "nv12-y-offset", 0);
        md_set_int32(c, md, "nv12-y-stride", d->w);
        md_set_int32(c, md, "nv12-uv-offset", d->w * d->h);
        md_set_int32(c, md, "nv12-uv-stride", d->w);
    } else {
        md_set_int32(c, md, "channel-count", d->channels);
        md_set_int32(c, md, "sample-rate", d->rate);
    }
}

static void m_get_output_format(Cpu *c) {
    Dec *d = dec_of(c);
    uint64_t md = c->x[1];
    if (!d || !md) { c->x[0] = ST_INVALID; return; }
    put_format(c, d, md);
    os_mutex_lock(&d->lock);
    d->fmt_queried = true;
    int ev = pump(d);
    uint64_t events = d->events;
    MTRACE("[movie] type %d: GetOutputFormat (pending %d) -> signals %d\n", d->type, d->npend, ev);
    os_mutex_unlock(&d->lock);
    signal_events(c, events, ev);
    c->x[0] = ST_OK;
}

static void m_start(Cpu *c) {
    Dec *d = dec_of(c);
    if (!d || !d->configured) { c->x[0] = 0x2002; return; }
    os_mutex_lock(&d->lock);
    int ev = 0;
    if (!d->started) {
        d->started = true;
        d->in_n = 0;
        for (int i = 0; i < d->nin; i++) d->in_fifo[d->in_n++] = i;
        // the format event for audio too (MediaCodec's first onOutputFormatChanged): Smash's player reads both formats
        // only after both events, and without the audio one it waited out a 5 s timeout - the opening movie and the
        // main thread (blocked on the player's lock) stood still that long, a black screen at every start. (Video:
        // the client creates its textures on the format.)
        ev = EV_INPUT | EV_FORMAT;
    }
    uint64_t events = d->events;
    MTRACE("[movie] type %d: Start (events %llx, signals %d)\n", d->type, (unsigned long long)events, ev);
    os_mutex_unlock(&d->lock);
    signal_events(c, events, ev);
    c->x[0] = ST_OK;
}

static void m_stop(Cpu *c) {
    Dec *d = dec_of(c);
    if (d) { os_mutex_lock(&d->lock); d->started = false; os_mutex_unlock(&d->lock); }
    c->x[0] = ST_OK;
}

static void m_flush(Cpu *c) {  // (Reset and Flush: never used by the game; drop what is queued)
    Dec *d = dec_of(c);
    if (d) {
        os_mutex_lock(&d->lock);
        for (int i = 0; i < d->npend; i++) { free(d->pend[i].data); d->in_fifo[d->in_n++] = d->pend[i].idx; }
        d->npend = 0;
        d->out_n = 0;
        for (int i = 0; i < d->nout; i++) d->out[i].busy = false;
        d->eos_in = d->eos_out = false;
        os_mutex_unlock(&d->lock);
    }
    c->x[0] = ST_OK;
}

static void m_acquire_input(Cpu *c) {
    Dec *d = dec_of(c);
    uint64_t pidx = c->x[1], prem = c->x[2];
    if (!d || !pidx || !prem) { c->x[0] = ST_INVALID; return; }
    os_mutex_lock(&d->lock);
    ST32(pidx, (uint32_t)-1);
    ST32(prem, 0);
    uint32_t r = ST_NO_INPUT;
    if (d->in_n) {
        ST32(pidx, (uint32_t)d->in_fifo[0]);
        ST32(prem, (uint32_t)(d->in_n - 1));
        memmove(d->in_fifo, d->in_fifo + 1, (size_t)--d->in_n * sizeof *d->in_fifo);
        r = ST_OK;
    }
    MTRACE("[movie] type %d: AcquireInput -> %#x (left %d)\n", d->type, r, d->in_n);
    os_mutex_unlock(&d->lock);
    c->x[0] = r;
}

// movie::Buffer: offset +0, size +4, capacity +0x18, base +0x28
static void m_get_input_buffer(Cpu *c) {
    Dec *d = dec_of(c);
    int idx = (int32_t)c->x[1];
    uint64_t b = c->x[2];
    if (!d || !b) { c->x[0] = ST_INVALID; return; }
    if (idx < 0 || idx >= d->nin) { ST32(b, 0); ST32(b + 4, 0); c->x[0] = ST_ERROR; return; }
    ST32(b, 0);
    ST32(b + 4, d->in_cap);
    ST64(b + 0x18, d->in_cap);
    ST64(b + 0x28, d->in_addr[idx]);
    c->x[0] = ST_OK;
}

static void m_send_input(Cpu *c) {
    Dec *d = dec_of(c);
    int idx = (int32_t)c->x[1], off = (int32_t)c->x[2], size = (int32_t)c->x[3];
    int64_t pts = (int64_t)c->x[4];
    uint32_t flags = (uint32_t)c->x[5];
    if (!d || idx < 0 || idx >= d->nin || off < 0 || size < 0 || (uint32_t)(off + size) > d->in_cap) { c->x[0] = ST_INVALID; return; }
    os_mutex_lock(&d->lock);
    Pending p = {idx, NULL, (uint32_t)size, pts, flags};
    if (size) { p.data = malloc((size_t)size); memcpy(p.data, G2H(d->in_addr[idx] + (uint64_t)off), (size_t)size); }
    if (d->npend < MAX_IN) d->pend[d->npend++] = p;
    else free(p.data);
    int ev = pump(d);
    uint64_t events = d->events;
    MTRACE("[movie] type %d: SendInput %d size %d flags %#x (pending %d, fmt read %d) -> signals %d\n", d->type, idx, size,
           flags, d->npend, d->fmt_queried, ev);
    os_mutex_unlock(&d->lock);
    signal_events(c, events, ev);
    c->x[0] = ST_OK;
}

static void m_acquire_output(Cpu *c) {
    Dec *d = dec_of(c);
    uint64_t pidx = c->x[1], ppts = c->x[2], pflags = c->x[3], prem = c->x[4];
    if (!d || !pidx || !ppts || !pflags || !prem) { c->x[0] = ST_INVALID; return; }
    os_mutex_lock(&d->lock);
    int ev = 0;
    bool freed = false;
    // (mode 2) the frames the client copied out go back to the decoder when it releases them. Taken back here at the
    // next acquire instead (as if the copy released them), Pikmin 4's ReleaseOutputBufferIndex for the copied frame
    // came after its next acquire had been handed the same index with a new frame: it freed that, the decoder - ~15
    // frames ahead - wrote a frame 0.1-0.5 s later into it before the copy, and the title movie jumped ahead and back
    // every ~10 frames (a flicker). A client that never releases gets them back here: while it has released none, and
    // only when the decoder has no other slot (its first release comes after a free slot's frames, not before).
    if (!d->client_releases && !free_slots(d))
        for (int i = 0; i < d->nout; i++)
            if (d->out[i].copied) d->out[i].busy = d->out[i].copied = false, freed = true;
    if (freed) ev = pump(d);
    uint64_t events = d->events;
    ST32(pidx, (uint32_t)-1);
    ST64(ppts, 0);
    ST32(pflags, 0);
    ST32(prem, 0);
    uint32_t r = ST_NO_OUTPUT;
    if (d->out_n) {
        OutSlot *s = &d->out[d->out_fifo[0]];
        ST32(pidx, (uint32_t)d->out_fifo[0]);
        ST64(ppts, (uint64_t)s->pts);
        ST32(pflags, s->flags);
        ST32(prem, (uint32_t)(d->out_n - 1));
        memmove(d->out_fifo, d->out_fifo + 1, (size_t)--d->out_n * sizeof *d->out_fifo);
        r = ST_OK;
    }
    MTRACE("[movie] type %d: AcquireOutput -> %#x index %d pts %lld (left %d, pending %d)\n", d->type, r, (int32_t)LD32(pidx),
           r == ST_OK ? (long long)LD64(ppts) : -1ll, d->out_n, d->npend);
    os_mutex_unlock(&d->lock);
    signal_events(c, events, ev);
    c->x[0] = r;
}

// Mode 2 (DecoderImpl::CopyOutputBufferToClientTextureAndRelease): the Buffer's base is the client's NVNtexture
// (its +0x30 / +0x38 the device and a sync); the frame goes into it as its format holds colour, and the output index
// stays the client's until it releases it (m_release_output; m_acquire_output for a client that doesn't).
static uint8_t clamp8(int v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }
static uint32_t copy_to_texture(Dec *d, OutSlot *s, uint64_t tex) {
    uint32_t tw, th, fmt, bpb;
    if (!s->size) return ST_OK;
    if (!nvn_texture_info(tex, &tw, &th, &fmt, &bpb)) return ST_INVALID;
    static int nlog;
    if (nlog++ < 2) LOG("[movie] frame %dx%d -> texture %ux%u format %#x (%u bytes per texel)\n", d->w, d->h, tw, th, fmt, bpb);
    if (bpb != 4) {
        static int nbad;
        if (nbad++ < 3) LOG("[movie] texture format %#x: no conversion\n", fmt);
        os_mutex_lock(&d->lock);
        s->copied = true;
        os_mutex_unlock(&d->lock);
        return ST_OK;
    }
    uint8_t *px = calloc((size_t)tw * th, 4);
    const uint8_t *yp = s->data, *uv = s->data + (size_t)d->w * d->h;
    uint32_t w = (uint32_t)d->w < tw ? (uint32_t)d->w : tw, h = (uint32_t)d->h < th ? (uint32_t)d->h : th;
    // The stream's matrix (VP9 says which; else BT.709 for HD, BT.601 below 720 lines) and range, 16.16 fixed point
    int m = d->cs == 1 || d->cs == 3 ? 601 : d->cs == 2 || d->cs == 4 || d->cs == 7 ? 709 : d->cs == 5 ? 2020 : d->h >= 720 ? 709 : 601;
    double Kr = m == 601 ? 0.299 : m == 709 ? 0.2126 : 0.2627, Kb = m == 601 ? 0.114 : m == 709 ? 0.0722 : 0.0593;
    double ysc = d->full ? 1.0 : 255.0 / 219.0, csc = d->full ? 1.0 : 255.0 / 224.0;  // (limited: Y 16..235, C 16..240)
    int ky = (int)lround(ysc * 65536), y0 = d->full ? 0 : 16;
    int kr = (int)lround(2 * (1 - Kr) * csc * 65536), kb = (int)lround(2 * (1 - Kb) * csc * 65536);
    int kgu = (int)lround(2 * (1 - Kb) * Kb / (1 - Kr - Kb) * csc * 65536);
    int kgv = (int)lround(2 * (1 - Kr) * Kr / (1 - Kr - Kb) * csc * 65536);
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *yr = yp + (size_t)y * d->w, *cr = uv + (size_t)(y / 2) * (d->w & ~1);
        uint8_t *o = px + (size_t)y * tw * 4;
        for (uint32_t x = 0; x < w; x++) {
            int Y = (yr[x] - y0) * ky, U = cr[x & ~1u] - 128, V = cr[(x & ~1u) + 1] - 128;
            o[4 * x] = clamp8((Y + kr * V + 32768) >> 16);
            o[4 * x + 1] = clamp8((Y - kgu * U - kgv * V + 32768) >> 16);
            o[4 * x + 2] = clamp8((Y + kb * U + 32768) >> 16);
            o[4 * x + 3] = 255;
        }
    }
    // (only now: the copy releases the slot - an AcquireOutputBufferIndex on another thread meanwhile handed it to the
    // decoder, which wrote the next frame into it under the conversion: the top of the picture from one frame, the rest
    // from the next - the torn title movie)
    os_mutex_lock(&d->lock);
    s->copied = true;
    os_mutex_unlock(&d->lock);
    extern uint32_t nvn_present_count(void);
    MTRACE("[movie] frame %u: index %d pts %lld -> texture %llx\n", nvn_present_count(), (int)(s - d->out), (long long)s->pts,
           (unsigned long long)tex);
    nvn_texture_upload_rgba(tex, px, tw, th, tw * 4);
    free(px);
    return ST_OK;
}

static void m_get_output_buffer(Cpu *c) {
    Dec *d = dec_of(c);
    int idx = (int32_t)c->x[1];
    uint64_t b = c->x[2];
    if (!d || !b) { c->x[0] = ST_INVALID; return; }
    ST32(b, 0);
    ST32(b + 4, 0);
    if (idx < 0 || idx >= d->nout || !d->out[idx].busy) { c->x[0] = ST_ERROR; return; }
    OutSlot *s = &d->out[idx];
    if (d->mode == MODE_TEXTURE) { c->x[0] = copy_to_texture(d, s, LD64(b + 0x28)); return; }
    uint64_t base = LD64(b + 0x28), cap = LD64(b + 0x18);
    static int nlog;
    if ((d->type == TYPE_VP9 || d->type == TYPE_H264) && nlog++ < 3)
        LOG("[movie] GetOutputBuffer: base %llx capacity %llu offset %u size %u; frame %u bytes (lr %llx)\n",
            (unsigned long long)base, (unsigned long long)cap, LD32(b), LD32(b + 4), s->size, (unsigned long long)c->x[30]);
    if (!s->size) { c->x[0] = ST_OK; return; }
    if (!base || s->size > cap) { c->x[0] = ST_TOO_SMALL; return; }
    memcpy(G2H(base), s->data, s->size);
    ST32(b + 4, s->size);
    c->x[0] = ST_OK;
}

static void m_get_output_buffer_size(Cpu *c) {
    Dec *d = dec_of(c);
    uint64_t psize = c->x[1], pcount = c->x[2];
    if (!d || !psize || !pcount) { c->x[0] = ST_INVALID; return; }
    bool video = d->type == TYPE_VP9 || d->type == TYPE_H264;
    ST32(psize, video ? (uint32_t)(d->w * d->h * 3 / 2) : (uint32_t)(d->channels * 4096));
    ST32(pcount, 1);
    c->x[0] = ST_OK;
}

static void m_release_output(Cpu *c) {
    Dec *d = dec_of(c);
    int idx = (int32_t)c->x[1];
    if (!d) { c->x[0] = ST_ERROR; return; }
    os_mutex_lock(&d->lock);
    MTRACE("[movie] type %d: ReleaseOutput %d (busy %d copied %d pts %lld)\n", d->type, idx,
           idx >= 0 && idx < d->nout ? d->out[idx].busy : -1, idx >= 0 && idx < d->nout ? d->out[idx].copied : -1,
           idx >= 0 && idx < d->nout ? (long long)d->out[idx].pts : -1ll);
    if (idx >= 0 && idx < d->nout) {
        if (d->out[idx].copied) d->client_releases = true;  // (from now on its copies wait for this: m_acquire_output)
        d->out[idx].busy = d->out[idx].copied = false;
        for (int i = 0; i < d->out_n; i++)  // (released without being acquired: drop it from the queue too)
            if (d->out_fifo[i] == idx) { memmove(d->out_fifo + i, d->out_fifo + i + 1, (size_t)(--d->out_n - i) * sizeof *d->out_fifo); break; }
    }
    int ev = pump(d);
    uint64_t events = d->events;
    os_mutex_unlock(&d->lock);
    signal_events(c, events, ev);
    c->x[0] = ST_OK;
}

static void m_get_last_error(Cpu *c) { c->x[0] = ST_OK; }
// GetOutputBuffer(index, Buffer *, MediaData *): GRID Autosport reads the frame's layout from the same call
static void m_get_output_buffer3(Cpu *c) {
    Dec *d = dec_of(c);
    uint64_t md = c->x[3], lr = c->x[30];
    m_get_output_buffer(c);
    if (c->x[0] != ST_OK || !d || !md) return;
    uint64_t b = c->x[2];
    bool video = d->type == TYPE_VP9 || d->type == TYPE_H264;
    // the empty end-of-stream output: the client copies a picture of the format's size, the one its buffer still holds
    if (video && !LD32(b + 4) && LD64(b + 0x18) >= (uint64_t)d->w * d->h * 3 / 2) ST32(b + 4, (uint32_t)(d->w * d->h * 3 / 2));
    put_format(c, d, md);
    c->x[0] = ST_OK;
    c->x[30] = lr;
}
// GetOutputBufferFormat(index, MediaData *): Smash's player reads each frame's plane layout from this
static void m_get_output_buffer_format(Cpu *c) {
    Dec *d = dec_of(c);
    uint64_t md = c->x[2];
    if (!d || !md) { c->x[0] = ST_INVALID; return; }
    put_format(c, d, md);
    c->x[0] = ST_OK;
}

// movie::Decoder::Decoder(DecoderType, DecoderOutputFormat, DecoderMode, int priority)
HLE_FUNC("_ZN5movie7DecoderC1ENS_11DecoderTypeENS_19DecoderOutputFormatENS_11DecoderModeEi", movie_decoder_ctor) {
    static uint64_t vtable;
    static OsMutex once = OS_MUTEX_INIT;
    os_mutex_lock(&once);
    if (!vtable) {
        static const struct { const char *name; HostFn fn; } slots[] = {
            {"<movie::Decoder::~Decoder>", m_dtor}, {"<movie::Decoder::~Decoder (deleting)>", m_dtor},
            {"<movie::Decoder::Configure>", m_configure}, {"<movie::Decoder::RegisterClientEvents>", m_register_events},
            {"<movie::Decoder::GetOutputFormat>", m_get_output_format}, {"<movie::Decoder::Start>", m_start},
            {"<movie::Decoder::Stop>", m_stop}, {"<movie::Decoder::Reset>", m_flush}, {"<movie::Decoder::Flush>", m_flush},
            {"<movie::Decoder::AcquireInputBufferIndex>", m_acquire_input},
            {"<movie::Decoder::GetInputBuffer>", m_get_input_buffer},
            {"<movie::Decoder::SendInputBufferForDecode>", m_send_input},
            {"<movie::Decoder::AcquireOutputBufferIndex>", m_acquire_output},
            {"<movie::Decoder::GetOutputBuffer>", m_get_output_buffer},
            {"<movie::Decoder::GetOutputBufferSize>", m_get_output_buffer_size},
            {"<movie::Decoder::ReleaseOutputBufferIndex>", m_release_output},
            {"<movie::Decoder::GetLastError>", m_get_last_error},
            {"<movie::Decoder::GetOutputBuffer (format)>", m_get_output_buffer3},
            {"<movie::Decoder::GetOutputBufferFormat>", m_get_output_buffer_format},
        };
        uint64_t *v = hle_alloc(sizeof slots / sizeof *slots * 8);
        for (size_t i = 0; i < sizeof slots / sizeof *slots; i++) v[i] = hle_register(slots[i].name, slots[i].fn);
        vtable = H2G(v);
    }
    os_mutex_unlock(&once);
    Dec *d = calloc(1, sizeof *d);  // (zeroed: an unlocked OsMutex)
    d->type = (int)(uint32_t)c->x[1];
    d->fmt = (int)(uint32_t)c->x[2];
    d->mode = (int)(uint32_t)c->x[3];
    LOG("[movie] Decoder(type %d, format %d, mode %d)\n", d->type, d->fmt, d->mode);
    if (getenv("NX_MOVIE_BT")) rt_guest_backtrace(c);  // (debug: who opens a movie, and from which thread)
    ST64(c->x[0], vtable);
    ST64(c->x[0] + 8, (uint64_t)(uintptr_t)d);
}
// The older library's constructor, without the priority (Mario Kart 8 Deluxe: its course previews went down
// NVIDIA's hardware decoder path and aborted opening nvhost-nvdec). Its vtable has the same slots in the same order.
__attribute__((used, RT_SECTION(hle))) static const HleImplEntry hle_entry_movie_decoder_ctor3 = {
    "_ZN5movie7DecoderC1ENS_11DecoderTypeENS_19DecoderOutputFormatENS_11DecoderModeE", movie_decoder_ctor};
