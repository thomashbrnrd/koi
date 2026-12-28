// hwopus: the hardware Opus decoder (nn::codec::HardwareOpusDecoder) - Smash's music and voices.
// Decoded with libopus, loaded at run time from opus.dll next to the exe (build64.py copies one in; it is the
// official library, as Wireshark and Moonlight ship it); elsewhere the system's libopus. Without it the packets decode to silence: each is still
// consumed with the right length and yields the right number of samples (from its TOC byte), which keeps the
// game's streams on time.
// Packets come with an 8-byte header: u32 payload size, u32 final range (both big-endian), then the Opus payload.
#include <stdlib.h>

#include "../ipc64.h"

typedef struct OpusDecoder OpusDecoder;
typedef struct OpusMSDecoder OpusMSDecoder;
static struct {
    int tried, ok;
    OpusDecoder *(*create)(int32_t rate, int channels, int *err);
    int (*decode)(OpusDecoder *d, const uint8_t *data, int32_t len, int16_t *pcm, int frame_size, int fec);
    int (*ctl)(OpusDecoder *d, int request, ...);
    OpusMSDecoder *(*ms_create)(int32_t rate, int channels, int streams, int coupled, const uint8_t *mapping, int *err);
    int (*ms_decode)(OpusMSDecoder *d, const uint8_t *data, int32_t len, int16_t *pcm, int frame_size, int fec);
    int (*ms_ctl)(OpusMSDecoder *d, int request, ...);
} lib;
#define OPUS_RESET_STATE 4028

static bool opus_lib(void) {
    if (lib.tried) return lib.ok;
    lib.tried = 1;
#if defined(_WIN32)
    static const char *const names[] = {"opus.dll"};
#elif defined(__APPLE__)
    static const char *const names[] = {"libopus.0.dylib", "/opt/homebrew/lib/libopus.0.dylib", "/usr/local/lib/libopus.0.dylib"};
#else
    static const char *const names[] = {"libopus.so.0"};
#endif
    char path[1100];
    void *h = NULL;
    if (os_exe_path(path, sizeof path)) {  // (next to the exe first)
        char *slash = strrchr(path, '/');
        if (!slash) slash = strrchr(path, '\\');
        if (slash) {
            snprintf(slash + 1, sizeof path - (size_t)(slash + 1 - path), "%s", names[0]);
            h = os_dl_open(path);
        }
    }
    for (size_t i = 0; !h && i < sizeof names / sizeof *names; i++) h = os_dl_open(names[i]);
    if (h) {
        lib.create = os_dl_sym(h, "opus_decoder_create");
        lib.decode = os_dl_sym(h, "opus_decode");
        lib.ctl = os_dl_sym(h, "opus_decoder_ctl");
        lib.ms_create = os_dl_sym(h, "opus_multistream_decoder_create");
        lib.ms_decode = os_dl_sym(h, "opus_multistream_decode");
        lib.ms_ctl = os_dl_sym(h, "opus_multistream_decoder_ctl");
        lib.ok = lib.create && lib.decode && lib.ctl && lib.ms_create && lib.ms_decode && lib.ms_ctl;
    }
    LOG("[hwopus] %s\n", lib.ok ? "libopus loaded" : "no libopus: Opus audio decodes to silence");
    return lib.ok;
}

typedef struct {
    uint32_t rate, channels;
    OpusDecoder *dec;      // one stream
    OpusMSDecoder *ms;     // multistream
} Opus;

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

// samples per channel at 48 kHz in one packet (RFC 6716 3.1: the TOC byte's config and frame-count code)
static uint32_t packet_samples(const uint8_t *d, uint32_t n) {
    if (!n) return 0;
    uint32_t cfg = d[0] >> 3, per;
    if (cfg < 12) per = (uint32_t[]){480, 960, 1920, 2880}[cfg & 3];
    else if (cfg < 16) per = cfg & 1 ? 960 : 480;
    else per = 120u << (cfg & 3);
    uint32_t frames = (d[0] & 3) == 0 ? 1 : (d[0] & 3) < 3 ? 2 : n > 1 ? d[1] & 0x3f : 0;
    return per * frames;
}

static void decode(Opus *o, IpcReq *req, IpcResp *resp, bool perf, bool has_reset) {
    IpcBuf *in = in_buf(req, 0), *out = out_buf(req, 0);
    uint32_t consumed = 0, samples = 0;
    if (has_reset && req->data_size >= 1 && IN(uint8_t, 0)) {
        if (o->dec) lib.ctl(o->dec, OPUS_RESET_STATE);
        if (o->ms) lib.ms_ctl(o->ms, OPUS_RESET_STATE);
    }
    if (in && in->size >= 8) {
        const uint8_t *p = G2H(in->addr);
        uint32_t size = be32(p);
        if (size > in->size - 8) size = (uint32_t)in->size - 8;
        consumed = 8 + size;
        int max = out && out->addr ? (int)(out->size / (o->channels * 2)) : 0;
        int r = -1;
        if (max > 0 && o->dec) r = lib.decode(o->dec, p + 8, (int32_t)size, (int16_t *)G2H(out->addr), max, 0);
        else if (max > 0 && o->ms) r = lib.ms_decode(o->ms, p + 8, (int32_t)size, (int16_t *)G2H(out->addr), max, 0);
        if (r >= 0) {
            samples = (uint32_t)r;
            if (ENV("NX_OPUS_LOG")) {  // (debug) the peak of every 500th packet
                static int npk;
                if (npk++ % 500 == 0) {
                    const int16_t *pcm = (const int16_t *)G2H(out->addr);
                    int peak = 0;
                    for (uint32_t i = 0; i < samples * o->channels; i++) peak = abs(pcm[i]) > peak ? abs(pcm[i]) : peak;
                    LOG("[hwopus] packet %d: %u samples x %u ch, peak %d\n", npk, samples, o->channels, peak);
                }
            }
        } else {  // no library, or a bad packet: silence of the packet's length
            static int nlog;
            if ((o->dec || o->ms) && nlog++ < 8) LOG("[hwopus] decode error %d (%u bytes)\n", r, size);
            samples = (uint32_t)((uint64_t)packet_samples(p + 8, size) * o->rate / 48000);
            if (out && out->addr) {
                uint64_t bytes = (uint64_t)samples * o->channels * 2;
                if (bytes > out->size) { bytes = out->size; samples = (uint32_t)(bytes / (o->channels * 2)); }
                memset(G2H(out->addr), 0, bytes);
            }
        }
    }
    OUT(uint32_t, 0) = consumed;
    OUT(uint32_t, 4) = samples;
    if (perf) { OUT(uint64_t, 8) = 0; resp_size(resp, 16); }
    else resp_size(resp, 8);
}

static void decoder(Service *s, IpcReq *req, IpcResp *resp) {
    Opus *o = s->state;
    switch (req->cmd) {
    case 0: case 2: decode(o, req, resp, false, false); break;  // DecodeInterleaved(ForMultiStream)Old
    case 4: case 5: decode(o, req, resp, true, false); break;   // ...WithPerfOld
    case 6: case 7: case 8: case 9: decode(o, req, resp, true, true); break;  // ...WithPerfAndResetOld / DecodeInterleaved
    case 1: case 3: break;                                       // SetContext
    default: ipc_report_unhandled(s, req);
    }
}

static void close_decoder(Service *s) { free(s->state); }  // (the libopus states are small; left to the process)

static Service *open_decoder(uint32_t rate, uint32_t channels, const uint8_t *ms) {
    Opus *o = calloc(1, sizeof *o);
    o->rate = rate ? rate : 48000;
    o->channels = channels ? channels : 1;
    if (opus_lib()) {
        int err = 0;
        if (ms) o->ms = lib.ms_create((int32_t)o->rate, (int)o->channels, (int)((const uint32_t *)ms)[2],
                                       (int)((const uint32_t *)ms)[3], ms + 16, &err);
        else o->dec = lib.create((int32_t)o->rate, (int)o->channels, &err);
        if (err) LOG("[hwopus] decoder create error %d (rate %u, %u channels%s)\n", err, o->rate, o->channels,
                     ms ? ", multistream" : "");
    }
    Service *s = service_new("IHardwareOpusDecoder", decoder, o);
    s->on_close = close_decoder;
    return s;
}

static uint32_t work_size(uint32_t channels) { return 0x4000 + 0x8000 * (channels ? channels : 1); }

SERVICE("hwopus", hwopus) {
    (void)s;
    IpcBuf *x = in_buf(req, 0);
    // multistream params: {u32 rate, channels, streams, stereo streams; u8 mapping[256]}
    const uint8_t *ms = x && x->size >= 16 ? G2H(x->addr) : NULL;
    switch (req->cmd) {
    case 0: case 4:  // OpenHardwareOpusDecoder(Ex)(params {rate, channels, ...}, work size, transfer memory)
        ipc_return_object(resp, open_decoder(IN(uint32_t, 0), IN(uint32_t, 4), NULL));
        break;
    case 2: case 6:  // ...ForMultiStream(Ex)
        ipc_return_object(resp, open_decoder(ms ? *(const uint32_t *)ms : 48000, ms ? ((const uint32_t *)ms)[1] : 2, ms));
        break;
    case 1: case 5: case 8:  // GetWorkBufferSize(Ex)(ExEx)
        OUT(uint32_t, 0) = work_size(IN(uint32_t, 4));
        resp_size(resp, 4);
        break;
    case 3: case 7: case 9:  // ...ForMultiStream
        OUT(uint32_t, 0) = work_size(ms ? ((const uint32_t *)ms)[1] : 2) * 2;
        resp_size(resp, 4);
        break;
    default: ipc_report_unhandled(s, req);
    }
}
