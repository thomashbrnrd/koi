// audren:u (audio renderer) and audout:u.
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include <time.h>

#include "../front.h"

#include <pthread.h>
#include "../ipc64.h"
#include "../rt64.h"
#include "audio_fx/i3dl2_sdk.h"
#include "audren_sdk.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define nanosleep(ts, rem) os_sleep_ns((uint64_t)(ts)->tv_sec * 1000000000ull + (uint64_t)(ts)->tv_nsec)



// ------------------------------------------------------------------ audren: a CPU mixer modelled on
// Ryujinx's AudioRenderer (VoiceState / DataSourceHelper / StateUpdater, copies in notes/ryujinx_audio).
// Voices decode PCM16 / ADPCM wave buffers, resample to 48 kHz, and mix into their destination mix's
// buffers; sub mixes route into their destination; the final mix feeds the device sink, which we
// downmix to stereo and push to the front end's audio stream (front.h). Splitters route voices and sub mixes to several
// destination mixes; effects: reverb (4), aux send/return (2: the game's own CPU-side DSP), and I3DL2 reverb (5:
// the game SDK's own implementation, called as guest code).
#define WB_COUNT 4
#define MIXBUF_MAX 24
#define HIST 4

typedef struct {
    uint64_t addr, size, ctx;
    uint32_t start, end, loop_start, loop_end;
    int32_t loop_count;
    uint8_t loop, eos, sent;  // sent = IsSendToAudioProcessor
} WaveBuf;

typedef struct {  // per channel resource, "VoiceUpdateState"
    uint8_t valid[WB_COUNT];
    uint32_t wb_index, consumed;
    uint64_t played;
    int32_t offset, loop_count;
    float fraction;
    int16_t hist[HIST];
    int16_t pred_scale, h0, h1;
    float bq[2][2];  // biquad filter state per voice filter
} ChanState;

typedef struct {
    float mix[MIXBUF_MAX], prev[MIXBUF_MAX];
    uint8_t used;
} ChanRes;

typedef struct {
    uint8_t in_use, is_new, play_state;  // play_state: 0 started, 1 stopped, 2 stopping, 3 paused
    uint8_t fmt, chans, drop;
    uint32_t rate, wb_count, flush;
    float pitch, volume, prev_volume;
    int32_t mix_id;
    uint32_t splitter_id;
    uint32_t chan_ids[6];
    uint64_t ds_addr;
    uint16_t behaviour;
    uint8_t bq_on[2], bq_reset[2];
    float bq[2][5];  // a0 a1 a2 b1 b2
    WaveBuf wb[WB_COUNT];
} Voice;

typedef struct {
    uint8_t used;
    float volume;
    uint32_t bufs;
    int32_t dest;
    uint32_t dest_splitter;
    float vol[MIXBUF_MAX * MIXBUF_MAX];
    float *buf;  // bufs * sample_count
} Mix;

typedef struct Effect Effect;

// Splitters (the SNDH section of RequestUpdate; switchbrew, Ryujinx SplitterContext): a splitter lists destination
// ids; a destination is a mix id with per-buffer volumes. A voice channel c sends to its splitter's destinations
// c, c + channels, ...; a sub mix sends its buffer (k % buffers) to destination k.
typedef struct {
    uint8_t used;
    int32_t mix;
    float vol[MIXBUF_MAX], prev[MIXBUF_MAX];
} SplitDest;

typedef struct {
    uint32_t n;
    int32_t *dest;
} Splitter;

typedef struct {
    uint32_t sample_rate, sample_count, mix_buffers, submixes, voices, sinks, effects, perf_frames;
    uint32_t splitters, revision;
    uint64_t elapsed_frames;
    uint32_t event_r, event_w;
    KEvent *event;
    uint32_t state;  // 0 started, 1 stopped
    pthread_mutex_t lock;
    Voice *voice;
    ChanRes *chres;
    ChanState *chst;
    Mix *mix;
    uint32_t nmix;
    uint8_t sink_used, sink_inputs, sink_input[6];
    Effect *fx;
    Splitter *spl;
    SplitDest *sdst;
    uint32_t nspl, nsdst;
    FrontAudio *stream;
    FILE *wav;
    bool ended;  // (audio_end) silent from here
    uint32_t wav_bytes;
    pthread_t thread;
    volatile bool quit;  // reboot (audio_reset)
    AudrenSdk *sdk;      // NX_AUDREN=sdk: the game SDK's own renderer does the mixing (audren_sdk.c)
    uint64_t prof_ns, prof_frames;
} Renderer;

static float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

// One sample of DSP ADPCM at absolute sample index s (frames of 8 bytes: header + 14 nibbles).
static int16_t adpcm_next(const uint8_t *data, uint64_t size, uint32_t s, const int16_t *coefs, ChanState *cs) {
    uint32_t frame = s / 14, n = s % 14;
    uint64_t hdr = (uint64_t)frame * 8;
    if (hdr + 1 + n / 2 >= size) return 0;
    uint8_t ps = data[hdr];
    int scale = ps & 15, ci = (ps >> 4) & 7;
    uint8_t b = data[hdr + 1 + n / 2];
    int nib = (n & 1) ? (int8_t)(b << 4) >> 4 : (int8_t)b >> 4;
    int pred = coefs[ci * 2] * cs->h0 + coefs[ci * 2 + 1] * cs->h1;
    int v = ((nib * (2048 << scale)) + pred + 1024) >> 11;
    if (v > 32767) v = 32767;
    if (v < -32768) v = -32768;
    cs->h1 = cs->h0;
    cs->h0 = (int16_t)v;
    return (int16_t)v;
}

static uint64_t g_audio_starved;  // (decode_voice: the game's buffers ran out mid-sound - logged with the mixing time)
static void mark_end(ChanState *cs, WaveBuf *wb, uint32_t *idx) {
    cs->valid[*idx] = 0;
    *idx = (*idx + 1) % WB_COUNT;
    cs->loop_count = 0;
    cs->consumed++;
    if (wb->eos) cs->played = 0;
}

// Decode up to `need` samples of channel `ch` into out; returns how many were produced.
static int decode_voice(Voice *v, int ch, ChanState *cs, int16_t *out, int need) {
    int y = 0;
    uint32_t idx = cs->wb_index;
    const int16_t *coefs = (const int16_t *)G2H(v->ds_addr);
    while (y < need) {
        if (!cs->valid[idx]) {  // starving: mid-sound (the last buffer played wasn't its end), the game fell behind
            if (cs->played) {
                g_audio_starved++;
                static int on = -1, nl_;
                if (on < 0) on = getenv("NX_AUDIO_VOICES") ? 1 : 0;
                WaveBuf *pw = &v->wb[(idx + WB_COUNT - 1) % WB_COUNT];
                if (on && nl_++ < 200) LOG("[av] starved: fmt %u played %llu last buffer [%u,%u) eos %u loop %u%c", v->fmt, (unsigned long long)cs->played, pw->start, pw->end, pw->eos, pw->loop, 10);
            }
            break;
        }
        WaveBuf *wb = &v->wb[idx];
        if (cs->offset == 0 && v->fmt == 6 && wb->ctx) {
            const int16_t *c = (const int16_t *)G2H(wb->ctx);
            cs->pred_scale = c[0]; cs->h0 = c[1]; cs->h1 = c[2];
        }
        uint32_t start = wb->start, end = wb->end;
        if (cs->loop_count > 0 && wb->loop_start && wb->loop_end && wb->loop_start <= wb->loop_end) {
            start = wb->loop_start;
            end = wb->loop_end;
        }
        int total = (int)end - (int)start, n = 0;
        int avail = total - cs->offset;
        if (avail < 0) avail = 0;
        int want = need - y < avail ? need - y : avail;
        const uint8_t *data = (const uint8_t *)G2H(wb->addr);
        if (data && wb->size) {
            if (v->fmt == 2) {  // PCM16 interleaved
                const int16_t *pcm = (const int16_t *)data;
                uint64_t nsamp = wb->size / 2 / v->chans;
                for (; n < want; n++) {
                    uint64_t s = (uint64_t)start + cs->offset + n;
                    if (s >= nsamp) break;
                    out[y + n] = pcm[s * v->chans + ch];
                }
            } else if (v->fmt == 6 && coefs) {
                for (; n < want; n++) out[y + n] = adpcm_next(data, wb->size, start + cs->offset + n, coefs, cs);
            } else if (v->fmt == 3) {  // PCM float
                const float *pcm = (const float *)data;
                uint64_t nsamp = wb->size / 4 / v->chans;
                for (; n < want; n++) {
                    uint64_t s = (uint64_t)start + cs->offset + n;
                    if (s >= nsamp) break;
                    out[y + n] = (int16_t)clampf(pcm[s * v->chans + ch] * 32767.f, -32768.f, 32767.f);
                }
            }
        }
        y += n;
        cs->offset += n;
        cs->played += n;
        if (cs->offset >= total || n == 0) {
            cs->offset = 0;
            if (wb->loop) {
                cs->loop_count++;
                if (wb->loop_count >= 0 && (n == 0 || cs->loop_count > wb->loop_count)) mark_end(cs, wb, &idx);
                if (n == 0) break;
                if (v->behaviour & 1) cs->played = 0;  // PlayedSampleCountResetWhenLooping
            } else {
                mark_end(cs, wb, &idx);
            }
        }
    }
    cs->wb_index = idx;
    return y;
}

// UpdateParametersForCommandGeneration: returns whether the voice should be played this frame.
static int voice_prepare(Renderer *r, Voice *v) {
    int nch = v->chans > 6 ? 6 : v->chans;
    if (v->is_new) {
        for (int c = 0; c < nch; c++) memset(&r->chst[v->chan_ids[c] % r->voices], 0, sizeof(ChanState));
        v->prev_volume = v->volume;
        v->is_new = 0;
    }
    if (v->flush) {
        uint32_t wi = 0;
        for (uint32_t i = 0; i < v->flush; i++) {
            for (int c = 0; c < nch; c++) {
                ChanState *cs = &r->chst[v->chan_ids[c] % r->voices];
                if (i == 0) wi = cs->wb_index;
                cs->valid[(wi + i) % WB_COUNT] = 0;
                cs->wb_index = (cs->wb_index + 1) % WB_COUNT;
                cs->consumed++;
            }
            v->wb[(wi + i) % WB_COUNT].sent = 1;
        }
        v->flush = 0;
    }
    if (v->play_state == 0) {
        for (int i = 0; i < WB_COUNT; i++) {
            if (v->wb[i].sent) continue;
            for (int c = 0; c < nch; c++) r->chst[v->chan_ids[c] % r->voices].valid[i] = 1;
            v->wb[i].sent = 1;
        }
        ChanState *p = &r->chst[v->chan_ids[0] % r->voices];
        for (int i = 0; i < WB_COUNT; i++) if (p->valid[i]) return 1;
        return 0;
    }
    if (v->play_state == 2) {  // stopping: drop everything queued
        for (int i = 0; i < WB_COUNT; i++) {
            v->wb[i].sent = 1;
            for (int c = 0; c < nch; c++) {
                ChanState *cs = &r->chst[v->chan_ids[c] % r->voices];
                if (cs->valid[i]) { cs->wb_index = (cs->wb_index + 1) % WB_COUNT; cs->consumed++; }
                cs->valid[i] = 0;
            }
        }
        for (int c = 0; c < nch; c++) {
            ChanState *cs = &r->chst[v->chan_ids[c] % r->voices];
            cs->offset = 0; cs->played = 0; cs->fraction = 0; cs->loop_count = 0;
            memset(cs->hist, 0, sizeof cs->hist);
            cs->pred_scale = cs->h0 = cs->h1 = 0;
        }
        v->play_state = 1;
    }
    return 0;
}

static Mix *find_mix(Renderer *r, int32_t id) { return id >= 0 && (uint32_t)id < r->nmix && r->mix[id].used ? &r->mix[id] : NULL; }

// ------------------------------------------------------------------ reverb (port of Ryujinx ReverbState/Command)
typedef struct { float *buf; uint32_t sr, cur, last, count, max; } DelayLine;

static void dl_set(DelayLine *d, float ms) {
    uint32_t n = (uint32_t)roundf(d->sr * ms);
    d->count = n < d->max ? n : d->max;
    d->cur = 0;
    d->last = d->count ? d->count - 1 : 0;
}
static void dl_init(DelayLine *d, uint32_t sr, float ms_max) {
    d->sr = sr;
    d->max = (uint32_t)roundf(sr * ms_max);
    free(d->buf);
    d->buf = calloc(d->max + 1, sizeof(float));
    dl_set(d, ms_max);
}
static float dl_read(DelayLine *d) { return d->buf[d->cur]; }
static float dl_update(DelayLine *d, float v) {
    float o = d->buf[d->cur];
    d->buf[d->cur++] = v;
    if (d->cur >= d->last) d->cur = 0;
    return o;
}
static float dl_tap_unsafe(DelayLine *d, uint32_t idx, int off) {
    int t = (int)d->cur - ((int)idx + off);
    if (t < 0) t += (int)d->count;
    if (t < 0 || (uint32_t)t > d->max) return 0;
    return d->buf[t];
}
static float dl_tap(DelayLine *d, uint32_t idx) {
    if (idx >= d->count) idx = d->count ? d->count - 1 : 0;
    return dl_tap_unsafe(d, idx, -1);
}

typedef struct { DelayLine dl; float rate; } DecayDelay;
static float dd_update(DecayDelay *d, float v) {
    float p = v - d->rate * dl_read(&d->dl);
    return dl_update(&d->dl, p) + p * d->rate;
}

typedef struct {
    uint8_t input[6], output[6];
    uint16_t ch_max, ch;
    int32_t sample_rate, early_mode, early_gain, pre_delay, late_mode, late_gain, decay_time, hf_decay_ratio,
        coloration, reverb_gain, out_gain, dry_gain;
} ReverbParam;

typedef struct {
    int ready;
    uint8_t raw[0x44];  // last parameter bytes seen
    ReverbParam p;
    DelayLine fdn[4], pre, fc;
    DecayDelay decay[4];
    uint32_t early_time[10], pre_time;
    float early_gain[10], hf_direct[4], hf_prev[4], prev_fb[4];
} Reverb;

static const float rv_fdn_times[20] = {53.953247f, 79.192566f, 116.238770f, 130.615295f, 53.953247f, 79.192566f,
    116.238770f, 170.615295f, 5, 10, 5, 10, 47.03f, 71, 103, 170, 53.953247f, 79.192566f, 116.238770f, 170.615295f};
static const float rv_decay_times[20] = {7, 9, 13, 17, 7, 9, 13, 17, 1, 1, 1, 1, 7, 7, 13, 9, 7, 9, 13, 17};
static const float rv_early_times[50] = {0.0f, 3.5f, 2.8f, 3.9f, 2.7f, 13.4f, 7.9f, 8.4f, 9.9f, 12.0f,
    0.0f, 11.8f, 5.5f, 11.2f, 10.4f, 38.1f, 22.2f, 29.6f, 21.2f, 24.8f,
    0.0f, 41.5f, 20.5f, 41.3f, 0.0f, 29.5f, 33.8f, 45.2f, 46.8f, 0.0f,
    33.1f, 43.3f, 22.8f, 37.9f, 14.9f, 35.3f, 17.9f, 34.2f, 0.0f, 43.3f, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
static const float rv_early_gain[50] = {0.70f, 0.68f, 0.70f, 0.68f, 0.70f, 0.68f, 0.70f, 0.68f, 0.68f, 0.68f,
    0.70f, 0.68f, 0.70f, 0.68f, 0.70f, 0.68f, 0.68f, 0.68f, 0.68f, 0.68f,
    0.50f, 0.70f, 0.70f, 0.68f, 0.50f, 0.68f, 0.68f, 0.70f, 0.68f, 0.00f,
    0.93f, 0.92f, 0.87f, 0.86f, 0.94f, 0.81f, 0.80f, 0.77f, 0.76f, 0.65f, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
static const float rv_pre_times[5] = {12.5f, 40.0f, 50.0f, 50.0f, 0.0f};

static float q14(int32_t v) { return v / 16384.0f; }
static uint32_t rv_rate(const ReverbParam *p) {
    uint32_t sr = (uint32_t)q14(p->sample_rate);  // samples per millisecond
    return sr && sr <= 192 ? sr : 48;
}

static void reverb_update(Reverb *rv) {
    ReverbParam *p = &rv->p;
    uint32_t sr = rv_rate(p);
    float pre_ms = q14(p->pre_delay), early_gain = q14(p->early_gain), coloration = q14(p->coloration);
    float decay_time = q14(p->decay_time);
    int em = p->early_mode >= 0 && p->early_mode < 5 ? p->early_mode : 4;
    int lm = p->late_mode >= 0 && p->late_mode < 5 ? p->late_mode : 0;
    for (int i = 0; i < 10; i++) {
        uint32_t t = (uint32_t)roundf(sr * (rv_early_times[i] + pre_ms));
        rv->early_time[i] = (t < rv->pre.max ? t : rv->pre.max) + 1;
        rv->early_gain[i] = rv_early_gain[i] * early_gain;
    }
    if (p->ch == 2) { rv->early_gain[4] *= 0.5f; rv->early_gain[5] *= 0.5f; }
    uint32_t pt = (uint32_t)roundf(sr * (rv_pre_times[em] + pre_ms));
    rv->pre_time = pt < rv->pre.max ? pt : rv->pre.max;
    float hf_ratio = q14(p->hf_decay_ratio), hf_cos = cosf(1280.0f / sr);
    for (int i = 0; i < 4; i++) {
        dl_set(&rv->fdn[i], rv_fdn_times[lm * 4 + i]);
        dl_set(&rv->decay[i].dl, rv_decay_times[lm * 4 + i]);
        float a = -3.0f * (rv->decay[i].dl.count + rv->fdn[i].count);
        float b = decay_time > 0 ? a / (decay_time * sr) : -1000.0f;
        float c, d;
        if (hf_ratio < 0.995f && hf_ratio > 0) {
            float e = powf(10.0f, (((1.0f / hf_ratio) - 1.0f) * 2) / 100 * (b / 10));
            float f = 1.0f - e, g = 2.0f - (e * 2 * hf_cos);
            float h = sqrtf(fmaxf(0, g * g - f * f * 4));
            c = f != 0 ? (g - h) / (f * 2) : 0;
            d = 1.0f - c;
        } else {
            c = 0;
            d = 1;
        }
        rv->hf_direct[i] = powf(10.0f, b / 1000) * d * 0.7071f;
        rv->hf_prev[i] = c;
        rv->prev_fb[i] = 0;
        rv->decay[i].rate = 0.6f * (1.0f - coloration);
    }
}

static void reverb_init(Reverb *rv) {
    uint32_t sr = rv_rate(&rv->p);
    for (int i = 0; i < 4; i++) {
        dl_init(&rv->fdn[i], sr, rv_fdn_times[16 + i]);
        dl_init(&rv->decay[i].dl, sr, rv_decay_times[16 + i]);
    }
    dl_init(&rv->pre, sr, 150.0f);  // long pre-delay needs REV3+... 350 ms
    dl_init(&rv->fc, sr, 5.0f);
    reverb_update(rv);
    rv->ready = 1;
}

static void reverb_process(Reverb *rv, float *const *in, float *const *out, uint32_t n) {
    static const int8_t oe1[10] = {0}, te[10] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
    static const int8_t o1[4] = {0}, tf1[4] = {0, 1, 2, 3};
    static const int8_t oe2[10] = {0, 0, 1, 1, 0, 1, 0, 0, 1, 1}, o2[4] = {0, 0, 1, 1}, tf2[4] = {2, 0, 3, 1};
    static const int8_t oe4[10] = {0, 0, 1, 1, 0, 1, 2, 2, 3, 3}, o4[4] = {0, 1, 2, 3}, tf4[4] = {0, 1, 2, 3};
    static const int8_t oe6[20] = {0, 5, 0, 5, 1, 5, 1, 5, 4, 5, 4, 5, 2, 5, 2, 5, 3, 5, 3, 5};
    static const int8_t te6[20] = {0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9};
    static const int8_t o6[6] = {0, 1, 2, 3, 4, 5}, tf6[6] = {0, 1, 2, 3, -1, 3};
    int ch = rv->p.ch;
    const int8_t *oe, *tel, *o, *tf;
    int ne, nf;
    switch (ch) {
    case 1: oe = oe1; tel = te; o = o1; tf = tf1; ne = 10; nf = 4; break;
    case 2: oe = oe2; tel = te; o = o2; tf = tf2; ne = 10; nf = 4; break;
    case 4: oe = oe4; tel = te; o = o4; tf = tf4; ne = 10; nf = 4; break;
    case 6: oe = oe6; tel = te6; o = o6; tf = tf6; ne = 20; nf = 6; break;
    default: return;
    }
    float reverb_gain = q14(rv->p.reverb_gain), late_gain = q14(rv->p.late_gain);
    float out_gain = q14(rv->p.out_gain), dry_gain = q14(rv->p.dry_gain);
    for (uint32_t s = 0; s < n; s++) {
        float ov[6] = {0}, fb[4], fo[4], cin[6];
        for (int i = 0; i < ne; i++) ov[oe[i]] += dl_tap_unsafe(&rv->pre, rv->early_time[tel[i]], 0) * rv->early_gain[tel[i]];
        if (ch == 6) ov[5] *= 0.2f;
        float pre = 0;
        for (int c = 0; c < ch; c++) { cin[c] = in[c][s] * 64; pre += cin[c] * reverb_gain; }
        dl_update(&rv->pre, pre);
        float late = dl_tap(&rv->pre, rv->pre_time) * late_gain;
        for (int i = 0; i < 4; i++) {
            fo[i] = dl_read(&rv->fdn[i]) * rv->hf_direct[i] + rv->prev_fb[i] * rv->hf_prev[i];
            rv->prev_fb[i] = fo[i];
        }
        fb[0] = fo[2] + fo[1];
        fb[1] = -fo[0] - fo[3];
        fb[2] = fo[0] - fo[3];
        fb[3] = fo[1] - fo[2];
        for (int i = 0; i < 4; i++) {
            fo[i] = dd_update(&rv->decay[i], fb[i] + late);
            dl_update(&rv->fdn[i], fo[i]);
        }
        for (int i = 0; i < nf; i++) if (tf[i] >= 0) ov[o[i]] += fo[tf[i]];
        if (ch == 6) ov[4] += dl_update(&rv->fc, (fo[2] - fo[3]) * 0.5f);
        for (int c = 0; c < ch; c++) out[c][s] = (ov[c] * out_gain + cin[c] * dry_gain) / 64;
    }
}

// Aux (effect type 2): each frame the DSP writes the mix's input buffers into the send ring and reads the output
// buffers from the return ring; the game's CPU side (nn::audio::ReadAuxSendBuffer / WriteAuxReturnBuffer) does its
// own processing in between. Each ring has a 0x80-byte header: CPU {read, write offset} at +0, DSP {read, write
// offset} at +0x40 (the SDK's AuxInfo::Update, ReadAuxBuffer, WriteAuxBufferDsp); samples are int32. Channel i of a
// frame is at offset i * frame samples, and the last channel advances the DSP offset by channels * frame samples
// (CommandGenerator::GenerateAuxCommand).
typedef struct {
    uint8_t in[24], out[24];
    uint32_t ch, count_max;
    uint64_t send_info, send_buf, ret_info, ret_buf;
    uint32_t frames, last_cpu_w;
    uint8_t serviced, warned;
} Aux;

// I3DL2 reverb (effect type 5): run by the game's own SDK code. The SDK linked into the game carries the audio
// renderer's CPU command processor (nn::audio::dsp::CommandListProcessor) and the effect DSP it calls:
// nn::audio::InitializeI3dl2ReverbEffect(param, state, work buffer), UpdateI3dl2ReverbEffectParameter(param, state,
// false) and ApplyI3dl2ReverbEffect(param, state, enabled, const int32 *in[], int32 *out[], samples). They are
// recompiled with the rest of the game, so the runtime calls them (guest_call): Nintendo's algorithm, bit for bit.
// The parameter (I3dl2ReverbParameter, 0x4c bytes: Input[6], Output[6], channel count max / count, sample rate,
// room HF, HF reference, decay time, HF decay ratio, room, reflections, reverb, diffusion, reflection delay, reverb
// delay, density, dry gain, status at +0x48) is copied to host memory; the state (0x380 bytes: Initialize clears
// that much) is host memory; the delay lines go in the game's work buffer (the effect's +8).
#define I3DL2_PARAM 0x4c
#define I3DL2_STATE 0x380
typedef struct {
    uint8_t param[0x50] __attribute__((aligned(16)));
    uint8_t *state;
    uint64_t work;
    uint8_t inited, dirty, failed;
} I3dl2;

// Limiter (effect type 7; Ryujinx LimiterCommand): LimiterParameter Input[6], Output[6], channel count max / count,
// sample rate, look-ahead max / attack / release / look-ahead (us), attack / release coefficients, threshold, input /
// output gain. totk puts one on its final mix: unimplemented, loud moments (a sword hitting) clipped at full scale and
// crackled.
#define LIMITER_DELAY 64
typedef struct {
    uint8_t in[6], out[6];
    uint16_t ch;
    float attack, release, threshold, in_gain, out_gain;
    uint32_t delay;  // look-ahead in samples
    float detector[6], gain[6], line[6][LIMITER_DELAY];
    uint32_t pos[6];
} Limiter;

struct Effect {
    uint8_t type, enabled;
    int32_t mix_id;
    uint32_t order;
    Reverb rv;
    Aux aux;
    I3dl2 i3;
    Limiter lim;
};

// Effect slot update from EffectInParameterVersion1 (0xC0 bytes: type, is_new, enabled, mix, buffers, order, data).
static void effect_update(Effect *fx, const uint8_t *e) {
    if (fx->type != e[0]) memset(&fx->rv.p, 0, sizeof fx->rv.p), fx->rv.ready = 0;
    fx->type = e[0];
    fx->enabled = e[2];
    memcpy(&fx->mix_id, e + 4, 4);
    memcpy(&fx->order, e + 0x18, 4);
    if (fx->type == 2) {  // AuxParameter: Input[24], Output[24], channels, rate, ring samples, mix buffers,
        const uint8_t *d = e + 0x20;  // send info / storage, return info / storage
        Aux *a = &fx->aux;
        uint64_t old_send = a->send_info;
        memcpy(a->in, d, 24);
        memcpy(a->out, d + 24, 24);
        memcpy(&a->ch, d + 0x30, 4);
        memcpy(&a->count_max, d + 0x38, 4);
        memcpy(&a->send_info, d + 0x40, 8);
        memcpy(&a->send_buf, d + 0x48, 8);
        memcpy(&a->ret_info, d + 0x50, 8);
        memcpy(&a->ret_buf, d + 0x58, 8);
        if (a->ch > 24) a->ch = 24;
        if (e[1] || a->send_info != old_send) a->frames = a->serviced = 0;
        return;
    }
    if (fx->type == 5) {
        I3dl2 *x = &fx->i3;
        uint64_t work;
        memcpy(&work, e + 8, 8);
        if (e[1] || work != x->work) x->inited = 0;  // (new effect, or a new work buffer: initialize again)
        x->work = work;
        if (memcmp(x->param, e + 0x20, 0x48)) x->dirty = 1;  // (the status byte at +0x48 is ours)
        memcpy(x->param, e + 0x20, I3DL2_PARAM);
        return;
    }
    if (fx->type == 7) {
        const uint8_t *d = e + 0x20;
        Limiter *l = &fx->lim;
        int fresh = e[1] || !l->ch;
        memcpy(l->in, d, 6);
        memcpy(l->out, d + 6, 6);
        memcpy(&l->ch, d + 14, 2);
        if (l->ch > 6) l->ch = 6;
        int32_t rate, la;
        memcpy(&rate, d + 16, 4);
        memcpy(&la, d + 32, 4);
        memcpy(&l->attack, d + 36, 4);
        memcpy(&l->release, d + 40, 4);
        memcpy(&l->threshold, d + 44, 4);
        memcpy(&l->in_gain, d + 48, 4);
        memcpy(&l->out_gain, d + 52, 4);
        int64_t dl = (int64_t)la * (rate ? rate : 48000) / 1000000;
        l->delay = dl < 1 ? 1 : dl > LIMITER_DELAY ? LIMITER_DELAY : (uint32_t)dl;
        if (fresh) {
            memset(l->detector, 0, sizeof l->detector);
            memset(l->line, 0, sizeof l->line);
            memset(l->pos, 0, sizeof l->pos);
            for (int c = 0; c < 6; c++) l->gain[c] = 1.0f;
        }
        return;
    }
    if (fx->type != 4) return;
    const uint8_t *d = e + 0x20;
    uint16_t ch_max, ch;
    memcpy(&ch_max, d + 12, 2);
    memcpy(&ch, d + 14, 2);
    if (ch_max != 1 && ch_max != 2 && ch_max != 4 && ch_max != 6) return;
    if (ch != 1 && ch != 2 && ch != 4 && ch != 6) return;
    if (e[1] || !fx->rv.ready) {
        memcpy(fx->rv.raw, d, sizeof fx->rv.raw);
        memcpy(&fx->rv.p, d, sizeof fx->rv.p);
        if (getenv("NX_AUDIO_LOG"))
            LOG("[audren] reverb init: ch %u rate %d early %d/%d pre %d late %d/%d decay %d hf %d col %d gains %d/%d/%d\n",
                ch, fx->rv.p.sample_rate, fx->rv.p.early_mode, fx->rv.p.early_gain, fx->rv.p.pre_delay,
                fx->rv.p.late_mode, fx->rv.p.late_gain, fx->rv.p.decay_time, fx->rv.p.hf_decay_ratio,
                fx->rv.p.coloration, fx->rv.p.reverb_gain, fx->rv.p.out_gain, fx->rv.p.dry_gain);
        reverb_init(&fx->rv);
    } else if (memcmp(fx->rv.raw, d, 0x40)) {  // parameters changed (status byte at 0x40 ignored)
        memcpy(fx->rv.raw, d, sizeof fx->rv.raw);
        memcpy(&fx->rv.p, d, sizeof fx->rv.p);
        reverb_update(&fx->rv);
    }
}

// The DSP side of an aux ring (nn::audio::dsp::WriteAuxBufferDsp / ReadAuxBufferDsp): info points at the ring's
// DSP half (header + 0x40): +0 read offset, +4 write offset.
static void aux_write(uint64_t info, uint64_t buf, uint32_t max, const float *src, uint32_t n, uint32_t off, uint32_t upd) {
    if (!max || !info || !buf) return;
    volatile uint32_t *h = (volatile uint32_t *)G2H(info);
    uint32_t w = h[1] + off;
    if (w > max) return;
    int32_t *ring = (int32_t *)G2H(buf);
    for (uint32_t i = 0; i < n; i++) {
        if (w >= max) w -= max;
        float v = src[i];
        ring[w++] = v >= 2147483520.f ? INT32_MAX : v <= -2147483648.f ? INT32_MIN : (int32_t)lrintf(v);
    }
    if (upd) {
        __atomic_thread_fence(__ATOMIC_RELEASE);
        h[1] = (h[1] + upd) % max;
    }
}

static void aux_read(uint64_t info, uint64_t buf, uint32_t max, float *dst, uint32_t n, uint32_t off, uint32_t upd) {
    if (!max || !info || !buf) { memset(dst, 0, n * sizeof *dst); return; }
    volatile uint32_t *h = (volatile uint32_t *)G2H(info);
    uint32_t rd = h[0] + off;
    if (rd > max) { memset(dst, 0, n * sizeof *dst); return; }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    const int32_t *ring = (const int32_t *)G2H(buf);
    for (uint32_t i = 0; i < n; i++) {
        if (rd >= max) rd -= max;
        dst[i] = (float)ring[rd++];
    }
    if (upd) h[0] = (h[0] + upd) % max;
}

// The mixer reads a return ring on time whether or not the game has filled it: a late game means old samples, heard as
// crackles with the output queue still full (so no underrun is counted). Per 10 s, in renderer_tick.
static uint64_t g_aux_reads, g_aux_short;
static uint32_t g_aux_ahead_min = UINT32_MAX, g_aux_ahead_max;

static void aux_process(Renderer *r, Effect *fx, Mix *m) {
    uint32_t N = r->sample_count;
    Aux *a = &fx->aux;
    // A game that never writes its return ring (the CPU half's write offset, header + 4, stays put) would silence
    // this mix: it then passes through, as with the effect disabled. NX_AUX_PASSTHROUGH=1 forces that (A/B).
    static int force = -1;
    if (force < 0) force = getenv("NX_AUX_PASSTHROUGH") && strcmp(getenv("NX_AUX_PASSTHROUGH"), "0") ? 1 : 0;
    uint32_t cpu_w = a->ret_info ? ((volatile uint32_t *)G2H(a->ret_info))[1] : 0;
    if (a->frames && cpu_w != a->last_cpu_w) a->serviced = 1;
    a->last_cpu_w = cpu_w;
    a->frames++;
    int pass = force || !fx->enabled || (!a->serviced && a->frames > 100);
    if (pass && fx->enabled && !force && !a->warned) {
        a->warned = 1;
        LOG("[audren] aux on mix %d: the game does not service its return buffer; passing through\n", fx->mix_id);
    }
    if (a->serviced && !(a->warned & 2)) {
        a->warned |= 2;
        LOG("[audren] aux on mix %d: serviced by the game (%u channels, ring %u samples)\n", fx->mix_id, a->ch, a->count_max);
    }
    for (uint32_t c = 0; c < a->ch; c++) {
        if (a->in[c] >= m->bufs || a->out[c] >= m->bufs) continue;
        float *in = m->buf + a->in[c] * N, *out = m->buf + a->out[c] * N;
        uint32_t upd = c + 1 == a->ch ? a->ch * N : 0;
        if (pass) {
            if (in != out) memcpy(out, in, N * sizeof(float));
            continue;
        }
        if (c == 0 && a->count_max && a->ret_info) {  // (what the game has written ahead of this read: logged by renderer_tick)
            uint32_t ahead = (cpu_w + a->count_max - ((volatile uint32_t *)G2H(a->ret_info + 0x40))[0]) % a->count_max;
            g_aux_reads++;
            g_aux_short += ahead < a->ch * N;
            if (ahead < g_aux_ahead_min) g_aux_ahead_min = ahead;
            if (ahead > g_aux_ahead_max) g_aux_ahead_max = ahead;
        }
        aux_write(a->send_info + 0x40, a->send_buf, a->count_max, in, N, c * N, upd);
        aux_read(a->ret_info + 0x40, a->ret_buf, a->count_max, out, N, c * N, upd);
    }
}

// The SDK's I3DL2 functions, found by symbol in the loaded modules (0: this game's SDK has none).
static uint64_t i3dl2_fn(int which) {
    static uint64_t a[3];
    static int done;
    if (!done && !g_arm32) {  // (32-bit code cannot take the addresses it is given here)
        done = 1;
        a[0] = loader_find_symbol("_ZN2nn5audio27InitializeI3dl2ReverbEffectEPKNS0_20I3dl2ReverbParameterEPNS0_16I3dl2ReverbStateEPv");
        a[1] = loader_find_symbol("_ZN2nn5audio32UpdateI3dl2ReverbEffectParameterEPKNS0_20I3dl2ReverbParameterEPNS0_16I3dl2ReverbStateEb");
        a[2] = loader_find_symbol("_ZN2nn5audio22ApplyI3dl2ReverbEffectEPKNS0_20I3dl2ReverbParameterEPNS0_16I3dl2ReverbStateEbPPKiPPij");
        LOG("[audren] I3DL2 reverb: SDK functions %llx %llx %llx\n", (unsigned long long)a[0], (unsigned long long)a[1],
            (unsigned long long)a[2]);
    }
    return a[which];
}

// Guest code on the audio thread: one Cpu and a stack of its own (the functions are leaf DSP code plus memset).
static void dsp_guest_call(uint64_t fn, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    static Cpu cpu;
    static uint8_t *stack;
    enum { STACK = 1 << 19 };
    if (!stack) stack = calloc(1, STACK);
    Cpu *c = &cpu;
    uint64_t a[6] = {a0, a1, a2, a3, a4, a5};
    for (int i = 0; i < 6; i++) c->x[i] = a[i];
    c->sp = ((uint64_t)(uintptr_t)(stack + STACK)) & ~15ull;
    c->fpcr = c->fpsr = 0;
    guest_call(c, fn);
}

// NX_FX_COMPARE=1: the host ApplyI3dl2ReverbEffect (audio_fx/i3dl2_sdk.c) against the SDK's own, sample by sample.
// Two instances, both initialised and updated by the SDK; each frame one runs the SDK's Apply, the other ours, on
// the same mix-buffer bank (the effect's real input/output indices, so in-place channels alias as in the game):
// an impulse, then noise, a parameter update at frame 200, more noise; several channel layouts. Logs, per case:
// mismatching samples, the largest difference and the first mismatch.
static uint32_t cmp_rng = 12345;
static int32_t cmp_noise(void) {
    cmp_rng = cmp_rng * 1664525u + 1013904223u;
    return (int32_t)(cmp_rng >> 8) - (1 << 23);
}

static void i3dl2_compare(Renderer *r, const uint8_t *game_param) {
    uint64_t f_init = i3dl2_fn(0), f_update = i3dl2_fn(1), f_apply = i3dl2_fn(2);
    uint32_t N = r->sample_count;
    if (!f_init || N > 4096) return;
    static const struct { uint16_t ch; uint8_t in[6], out[6]; } cases[] = {
        {6, {0}, {0}}, {2, {0, 1}, {0, 1}}, {1, {3}, {3}}, {4, {0, 1, 2, 3}, {4, 5, 6, 7}},
        {6, {0, 1, 2, 3, 4, 5}, {6, 7, 8, 9, 10, 11}}, {2, {4, 5}, {5, 4}}, {6, {0, 1, 2, 6, 4, 5}, {0, 1, 2, 3, 4, 5}},
    };
    for (unsigned k = 0; k < sizeof cases / sizeof *cases; k++) {
        static uint8_t prm[0x50] __attribute__((aligned(16)));
        memcpy(prm, game_param, sizeof prm);
        if (k > 0) {  // (case 0: the game's own parameters and buffer indices)
            memcpy(prm + 0x0C, &cases[k].ch, 2);
            memcpy(prm + 0x0E, &cases[k].ch, 2);
            memset(prm, 0, 12);
            memcpy(prm, cases[k].in, cases[k].ch);
            memcpy(prm + 6, cases[k].out, cases[k].ch);
            // loud reflections and reverb (the game's own -10000 mB reflections leave the early part below one LSB,
            // which would hide it from the comparison), full diffusion, a dry signal
            float v;
            v = 0.0f, memcpy(prm + 0x28, &v, 4), memcpy(prm + 0x2c, &v, 4), memcpy(prm + 0x30, &v, 4);
            v = 0.5f, memcpy(prm + 0x44, &v, 4);
            v = 0.02f, memcpy(prm + 0x38, &v, 4);
        }
        uint16_t ch;
        memcpy(&ch, prm + 0x0E, 2);
        uint8_t *st[2], *wk[2];
        for (int j = 0; j < 2; j++) {
            st[j] = calloc(1, I3DL2_STATE + 0x80), wk[j] = calloc(1, 0x100000);
            dsp_guest_call(f_init, (uint64_t)(uintptr_t)prm, (uint64_t)(uintptr_t)st[j], (uint64_t)(uintptr_t)wk[j], 0, 0, 0);
        }
        static int32_t bank[2][MIXBUF_MAX][4096];
        const int32_t *ip[2][6];
        int32_t *op[2][6];
        for (int j = 0; j < 2; j++)
            for (int c = 0; c < ch; c++) ip[j][c] = bank[j][prm[c] % MIXBUF_MAX], op[j][c] = bank[j][prm[6 + c] % MIXBUF_MAX];
        uint64_t bad = 0, total = 0, t_sdk = 0, t_host = 0;
        int64_t maxd = 0;
        int first_f = -1, first_c = 0, first_i = 0;
        int32_t first_a = 0, first_b = 0;
        for (int f = 0; f < 400; f++) {
            if (f == 200) {  // a parameter change: denser, shorter, brighter
                float v;
                v = 50.0f, memcpy(prm + 0x40, &v, 4);
                v = 1.5f, memcpy(prm + 0x20, &v, 4);
                v = -500.0f, memcpy(prm + 0x18, &v, 4);
                for (int j = 0; j < 2; j++)
                    dsp_guest_call(f_update, (uint64_t)(uintptr_t)prm, (uint64_t)(uintptr_t)st[j], 0, 0, 0, 0);
            }
            for (int b = 0; b < MIXBUF_MAX; b++)
                for (uint32_t i = 0; i < N; i++) {
                    int32_t v = f == 0 ? (i == 0 && b == prm[0] ? 1 << 22 : 0) : f < 10 ? 0 : cmp_noise() >> (f % 7);
                    bank[0][b][i] = bank[1][b][i] = v;
                }
            uint64_t t0 = os_now_ns();
            dsp_guest_call(f_apply, (uint64_t)(uintptr_t)prm, (uint64_t)(uintptr_t)st[0], 1, (uint64_t)(uintptr_t)ip[0],
                           (uint64_t)(uintptr_t)op[0], N);
            uint64_t t1 = os_now_ns();
            nx_i3dl2_sdk_apply(st[1], ch, 1, ip[1], op[1], N);
            t_sdk += t1 - t0, t_host += os_now_ns() - t1;
            for (int b = 0; b < MIXBUF_MAX; b++)
                for (uint32_t i = 0; i < N; i++) {
                    int32_t a = bank[0][b][i], c2 = bank[1][b][i];
                    total++;
                    if (a == c2) continue;
                    bad++;
                    int64_t d = (int64_t)a - c2;
                    if (d < 0) d = -d;
                    if (d > maxd) maxd = d;
                    if (first_f < 0) first_f = f, first_c = b, first_i = (int)i, first_a = a, first_b = c2;
                }
        }
        LOG("[audren] I3DL2 compare case %u (%u ch): %llu of %llu samples differ, max diff %lld; per frame sdk %.1f us, host %.1f us",
            k, ch, (unsigned long long)bad, (unsigned long long)total, (long long)maxd, t_sdk / 400e3, t_host / 400e3);
        if (first_f >= 0) LOG("; first at frame %d buffer %d sample %d: sdk %d host %d", first_f, first_c, first_i, first_a, first_b);
        LOG("\n");
        for (int j = 0; j < 2; j++) free(st[j]), free(wk[j]);
    }
}

// The host Apply (audio_fx/i3dl2_sdk.c) works on the SDK's I3dl2ReverbState, whose layout and arithmetic belong to one
// build of the SDK: it is used only where the game's three I3DL2 functions are a build it was checked against
// (NX_FX_COMPARE: 0 differing samples), by body hash (tools/hle/hlehash.py; `hlekit hash --title <t> <name>`).
// Elsewhere the SDK's own Apply runs (guest code: slower, always right). To add an SDK build: run NX_FX_COMPARE=1
// in that game, and on 0 differences add its three hashes here.
// HLE-HASH: _ZN2nn5audio27InitializeI3dl2ReverbEffectEPKNS0_20I3dl2ReverbParameterEPNS0_16I3dl2ReverbStateEPv
// HLE-HASH: _ZN2nn5audio32UpdateI3dl2ReverbEffectParameterEPKNS0_20I3dl2ReverbParameterEPNS0_16I3dl2ReverbStateEb
// HLE-HASH: _ZN2nn5audio22ApplyI3dl2ReverbEffectEPKNS0_20I3dl2ReverbParameterEPNS0_16I3dl2ReverbStateEbPPKiPPij
static const char *const I3DL2_FNS[3] = {
    "_ZN2nn5audio27InitializeI3dl2ReverbEffectEPKNS0_20I3dl2ReverbParameterEPNS0_16I3dl2ReverbStateEPv",
    "_ZN2nn5audio32UpdateI3dl2ReverbEffectParameterEPKNS0_20I3dl2ReverbParameterEPNS0_16I3dl2ReverbStateEb",
    "_ZN2nn5audio22ApplyI3dl2ReverbEffectEPKNS0_20I3dl2ReverbParameterEPNS0_16I3dl2ReverbStateEbPPKiPPij",
};
static const char *const I3DL2_HOST_OK[][3] = {
    {"1e3a10582f26f9cb", "d94fc2633851435b", "59a3da7d92fad173"},  // FE3H v1.2.0 sdk (build b2872a7bcc589969)
};

static int i3dl2_host_usable(void) {
    static int ok = -1;
    if (ok >= 0) return ok;
    const char *h[3];
    for (int i = 0; i < 3; i++) {
        h[i] = rt_guest_fn_hash(I3DL2_FNS[i]);
        if (h[i] && h[i][0] == '#') h[i]++;
    }
    ok = 0;
    for (unsigned k = 0; k < sizeof I3DL2_HOST_OK / sizeof *I3DL2_HOST_OK && !ok; k++)
        ok = h[0] && h[1] && h[2] && !strcmp(h[0], I3DL2_HOST_OK[k][0]) && !strcmp(h[1], I3DL2_HOST_OK[k][1]) &&
             !strcmp(h[2], I3DL2_HOST_OK[k][2]);
    LOG("[audren] I3DL2 apply: %s (SDK hashes %s %s %s)\n", ok ? "host (a checked SDK build)" : "the game's own (SDK build not checked)",
        h[0] ? h[0] : "-", h[1] ? h[1] : "-", h[2] ? h[2] : "-");
    return ok;
}

static void i3dl2_process(Renderer *r, Effect *fx, Mix *m) {
    uint32_t N = r->sample_count;
    I3dl2 *x = &fx->i3;
    uint64_t f_init = i3dl2_fn(0), f_update = i3dl2_fn(1), f_apply = i3dl2_fn(2);
    const uint8_t *in_idx = x->param, *out_idx = x->param + 6;
    uint16_t ch;
    memcpy(&ch, x->param + 14, 2);
    if (ch > 6) ch = 6;
    if (!f_init || !f_update || !f_apply || !x->work || x->failed) {  // (no SDK code: dry signal passes)
        for (uint32_t c = 0; c < ch; c++)
            if (in_idx[c] < m->bufs && out_idx[c] < m->bufs && in_idx[c] != out_idx[c])
                memcpy(m->buf + out_idx[c] * N, m->buf + in_idx[c] * N, N * sizeof(float));
        return;
    }
    if (!x->state) x->state = calloc(1, I3DL2_STATE + 0x80);
    static int compare = -1;
    if (compare < 0) compare = getenv("NX_FX_COMPARE") ? 1 : 0;
    if (compare == 1) {
        compare = 2;
        i3dl2_compare(r, x->param);
    }
    // int32 copies of the mix buffers the effect reads or writes, one per buffer index (in place where the game
    // routes a channel's input and output to the same buffer, as on the hardware)
    static int32_t tmp[MIXBUF_MAX][4096];
    uint32_t used = 0;
    for (uint32_t c = 0; c < ch; c++) {
        if (in_idx[c] >= m->bufs || out_idx[c] >= m->bufs || N > 4096) {
            if (!x->failed++) LOG("[audren] I3DL2 on mix %d: buffer index out of range; passing through\n", fx->mix_id);
            return;
        }
        used |= 1u << in_idx[c] | 1u << out_idx[c];
    }
    for (uint32_t b = 0; b < MIXBUF_MAX; b++)
        if (used >> b & 1)
            for (uint32_t i = 0; i < N; i++) {
                float v = m->buf[b * N + i];
                tmp[b][i] = v >= 2147483520.f ? INT32_MAX : v <= -2147483648.f ? INT32_MIN : (int32_t)lrintf(v);
            }
    const int32_t *ins[6];
    int32_t *outs[6];
    for (uint32_t c = 0; c < ch; c++) ins[c] = tmp[in_idx[c]], outs[c] = tmp[out_idx[c]];
    uint64_t P = (uint64_t)(uintptr_t)x->param, S = (uint64_t)(uintptr_t)x->state;
    static int selftest = -1;  // NX_I3DL2_SELFTEST=1: an impulse through a separate instance, decay logged
    if (selftest < 0) selftest = getenv("NX_I3DL2_SELFTEST") ? 1 : 0;
    if (selftest == 1 && fx->enabled) {
        selftest = 2;
        uint64_t wsz = 0x40000;
        uint8_t *st = calloc(1, I3DL2_STATE + 0x80), *wk = calloc(1, wsz);
        static uint8_t prm[0x50] __attribute__((aligned(16)));
        memcpy(prm, x->param, sizeof prm);
        static int32_t ibuf[6][4096], obuf[6][4096];
        const int32_t *ti[6];
        int32_t *to[6];
        for (uint32_t c = 0; c < ch; c++) ti[c] = ibuf[c], to[c] = obuf[c];
        dsp_guest_call(f_init, (uint64_t)(uintptr_t)prm, (uint64_t)(uintptr_t)st, (uint64_t)(uintptr_t)wk, 0, 0, 0);
        float decay_ms, dry;
        memcpy(&decay_ms, prm + 0x20, 4);
        memcpy(&dry, prm + 0x44, 4);
        LOG("[audren] I3DL2 selftest: %u ch, decay %.2f s, dry %.1f; impulse on channel 0, rms per 0.25 s:\n", ch, decay_ms, dry);
        double win = 0;
        uint32_t frames_per = r->sample_rate / 4 / N, f = 0;
        for (uint32_t k = 0; k < 16 * frames_per; k++) {
            for (uint32_t c = 0; c < ch; c++) memset(ibuf[c], 0, N * sizeof(int32_t));
            if (k == 0) ibuf[0][0] = 1 << 24;
            dsp_guest_call(f_apply, (uint64_t)(uintptr_t)prm, (uint64_t)(uintptr_t)st, 1, (uint64_t)(uintptr_t)ti,
                           (uint64_t)(uintptr_t)to, N);
            for (uint32_t c = 0; c < ch; c++)
                for (uint32_t i = 0; i < N; i++) win += (double)obuf[c][i] * obuf[c][i];
            if (++f == frames_per) {
                LOG("  %.2fs: %.1f dB\n", (k + 1) * (double)N / r->sample_rate, 10 * log10(win / (frames_per * N * ch) + 1e-9));
                win = 0, f = 0;
            }
        }
        free(st);
        free(wk);
    }
    if (fx->enabled) {  // (CommandListProcessor: status 0 initialize, 1 update, then apply)
        if (!x->inited) {
            dsp_guest_call(f_init, P, S, x->work, 0, 0, 0);
            x->inited = 1;
            x->dirty = 0;
        } else if (x->dirty) {
            dsp_guest_call(f_update, P, S, 0, 0, 0, 0);
            x->dirty = 0;
        }
        x->param[0x48] = 2;
    }
    if (!x->inited) return;  // (never enabled yet: no state to run with)
    static int probe = -1;  // NX_I3DL2_PROBE=1: log input vs output energy (the same frame, before and after)
    if (probe < 0) probe = getenv("NX_I3DL2_PROBE") ? 1 : 0;
    double e_in = 0, e_out = 0, e_diff = 0;
    static int32_t before[6][4096];
    if (probe)
        for (uint32_t c = 0; c < ch; c++) {
            memcpy(before[c], ins[c], N * sizeof(int32_t));
            for (uint32_t i = 0; i < N; i++) e_in += (double)ins[c][i] * ins[c][i];
        }
    static int guest_apply = -1;  // NX_I3DL2_GUEST=1: the SDK's own Apply (guest code) instead of the host one
    if (guest_apply < 0) guest_apply = getenv("NX_I3DL2_GUEST") && strcmp(getenv("NX_I3DL2_GUEST"), "0") ? 1 : 0;
    if (guest_apply || !i3dl2_host_usable())
        dsp_guest_call(f_apply, P, S, fx->enabled ? 1 : 0, (uint64_t)(uintptr_t)ins, (uint64_t)(uintptr_t)outs, N);
    else
        nx_i3dl2_sdk_apply(x->state, ch, fx->enabled, ins, outs, N);
    if (probe) {
        static double acc[3];
        static uint32_t frames;
        for (uint32_t c = 0; c < ch; c++)
            for (uint32_t i = 0; i < N; i++) {
                double o = outs[c][i];
                e_out += o * o;
                e_diff += (o - before[c][i]) * (o - before[c][i]);
            }
        acc[0] += e_in, acc[1] += e_out, acc[2] += e_diff;
        if (++frames % 400 == 0) {
            LOG("[audren] I3DL2 mix %d: in %.1f out %.1f change %.1f (rms over %u frames)\n", fx->mix_id,
                sqrt(acc[0] / (400.0 * N * ch)), sqrt(acc[1] / (400.0 * N * ch)), sqrt(acc[2] / (400.0 * N * ch)), 400);
            acc[0] = acc[1] = acc[2] = 0;
        }
    }
    for (uint32_t c = 0; c < ch; c++) {
        float *o = m->buf + out_idx[c] * N;
        const int32_t *t = tmp[out_idx[c]];
        for (uint32_t i = 0; i < N; i++) o[i] = (float)t[i];
    }
}

static void apply_effects(Renderer *r, int32_t mix_id, Mix *m) {
    uint32_t N = r->sample_count;
    for (uint32_t order = 0; order < r->effects; order++) {
        for (uint32_t i = 0; i < r->effects; i++) {
            Effect *fx = &r->fx[i];
            if (fx->type == 2 && fx->mix_id == mix_id && fx->order == order) {
                aux_process(r, fx, m);
                continue;
            }
            if (fx->type == 7 && fx->mix_id == mix_id && fx->order == order) {
                static int off = -1;  // NX_NO_LIMITER=1: pass through (A/B)
                if (off < 0) off = getenv("NX_NO_LIMITER") && strcmp(getenv("NX_NO_LIMITER"), "0") ? 1 : 0;
                Limiter *l = &fx->lim;
                for (uint32_t c = 0; c < l->ch; c++) {
                    if (l->in[c] >= m->bufs || l->out[c] >= m->bufs) continue;
                    float *in = m->buf + l->in[c] * N, *out = m->buf + l->out[c] * N;
                    if (!fx->enabled || off) { if (in != out) memcpy(out, in, N * sizeof(float)); continue; }
                    for (uint32_t s = 0; s < N; s++) {  // (Ryujinx LimiterCommand; samples normalized to +-1)
                        float x = in[s] / 32768.0f * l->in_gain, ax = fabsf(x);
                        float k = ax > l->detector[c] ? l->attack : l->release;
                        l->detector[c] += k * (ax - l->detector[c]);
                        float att = l->detector[c] > l->threshold ? l->threshold / l->detector[c] : 1.0f;
                        k = l->gain[c] > att ? l->attack : l->release;
                        l->gain[c] += k * (att - l->gain[c]);
                        float *slot = &l->line[c][l->pos[c]];
                        float y = *slot * l->gain[c] * l->out_gain;
                        *slot = x;
                        l->pos[c] = (l->pos[c] + 1) % l->delay;
                        out[s] = y * 32768.0f;
                    }
                }
                continue;
            }
            if (fx->type == 5 && fx->mix_id == mix_id && fx->order == order) {
                static int off = -1;
                if (off < 0) off = getenv("NX_NO_I3DL2") && strcmp(getenv("NX_NO_I3DL2"), "0") ? 1 : 0;
                if (!off) i3dl2_process(r, fx, m);
                continue;
            }
            if (fx->type != 4 || fx->mix_id != mix_id || fx->order != order || !fx->rv.ready) continue;
            int ch = fx->rv.p.ch;
            float *in[6], *out[6];
            int ok = 1;
            for (int c = 0; c < ch; c++) {
                if (fx->rv.p.input[c] >= m->bufs || fx->rv.p.output[c] >= m->bufs) ok = 0;
                in[c] = m->buf + (fx->rv.p.input[c] % MIXBUF_MAX) * N;
                out[c] = m->buf + (fx->rv.p.output[c] % MIXBUF_MAX) * N;
            }
            if (!ok) continue;
            static int no_reverb = -1;
            if (no_reverb < 0) no_reverb = getenv("NX_NO_REVERB") ? 1 : 0;
            static int toggle = -1;
            if (toggle < 0) toggle = getenv("NX_REVERB_TOGGLE") ? atoi(getenv("NX_REVERB_TOGGLE")) : 0;
            int off = no_reverb || !1 || (toggle && (r->elapsed_frames / toggle) % 2);
            if (fx->enabled && !off) reverb_process(&fx->rv, in, out, N);
            else
                for (int c = 0; c < ch; c++) if (in[c] != out[c]) memcpy(out[c], in[c], N * sizeof(float));
        }
    }
}

static void mix_ramp(float *o, const float *smp, uint32_t N, float g0, float g1) {
    if (g0 == 0 && g1 == 0) return;
    float dg = (g1 - g0) / N;
    for (uint32_t i = 0; i < N; i++) o[i] += smp[i] * (g0 + dg * i);
}

// Mix graph depth (0 = the final mix) over mix and splitter destinations. memo: -2 not yet, -1 being computed.
static int mix_depth(Renderer *r, uint32_t m, int *memo) {
    if (m == 0) return 0;
    if (memo[m] != -2) return memo[m] < 0 ? 0 : memo[m];  // (a cycle counts as depth 0 from here)
    memo[m] = -1;
    Mix *s = &r->mix[m];
    int d = 0;
    if (find_mix(r, s->dest) && s->dest != (int32_t)m) {
        d = mix_depth(r, (uint32_t)s->dest, memo);
    } else if (s->dest_splitter < r->nspl) {
        const Splitter *sp = &r->spl[s->dest_splitter];
        for (uint32_t k = 0; k < sp->n; k++) {
            int32_t di = sp->dest[k];
            if (di < 0 || (uint32_t)di >= r->nsdst || !r->sdst[di].used || !find_mix(r, r->sdst[di].mix)) continue;
            int x = mix_depth(r, (uint32_t)r->sdst[di].mix, memo);
            if (x > d) d = x;
        }
    }
    return memo[m] = d + 1;
}

static int hf_log = -1;
static double hf[1024];

static void render_frame(Renderer *r, float *stereo) {
    if (hf_log < 0) hf_log = getenv("NX_AUDIO_HF") ? 1 : 0;
    uint32_t N = r->sample_count;
    for (uint32_t m = 0; m < r->nmix; m++)
        if (r->mix[m].buf) memset(r->mix[m].buf, 0, sizeof(float) * MIXBUF_MAX * N);
    int16_t tmp[HIST + 4096];
    float smp[4096];
    // (debug) NX_AUDIO_VOICES=1: every second, the loudest voices and each mix before and after its effects
    static int vlog_on = -1;
    static double venergy[1024], mpre[256], mpost[256];
    if (vlog_on < 0) vlog_on = getenv("NX_AUDIO_VOICES") ? 1 : 0;
    for (uint32_t vi = 0; vi < r->voices; vi++) {
        Voice *v = &r->voice[vi];
        if (!v->in_use) continue;
        int play = voice_prepare(r, v);
        if (!play || v->wb_count == 0 || v->drop) continue;
        Mix *dst = find_mix(r, v->mix_id);
        float ratio = (float)v->rate / r->sample_rate * v->pitch;
        if (!(ratio > 0) || ratio > 8) ratio = 1;
        int nch = v->chans > 6 ? 6 : v->chans;
        for (int c = 0; c < nch; c++) {
            uint32_t rid = v->chan_ids[c] % r->voices;
            ChanState *cs = &r->chst[rid];
            ChanRes *cr = &r->chres[rid];
            int need = (int)(cs->fraction + ratio * N);
            if (need > 4096) need = 4096;
            memcpy(tmp, cs->hist, sizeof cs->hist);
            int got = decode_voice(v, c, cs, tmp + HIST, need);
            if (got < need) memset(tmp + HIST + got, 0, (need - got) * 2);
            float pos = cs->fraction;
            for (uint32_t i = 0; i < N; i++, pos += ratio) {
                int k = (int)pos;
                float f = pos - k;
                if (k + 3 > need + HIST - 1) k = need + HIST - 4;
                float y0 = tmp[k], y1 = tmp[k + 1], y2 = tmp[k + 2], y3 = tmp[k + 3];
                if (ratio == 1.0f && f == 0) { smp[i] = y1; continue; }
                // 4-point Hermite between y1 and y2
                float c1 = 0.5f * (y2 - y0), c2 = y0 - 2.5f * y1 + 2 * y2 - 0.5f * y3;
                float c3 = 0.5f * (y3 - y0) + 1.5f * (y1 - y2);
                smp[i] = ((c3 * f + c2) * f + c1) * f + y1;
            }
            for (int fi = 0; fi < 2; fi++) {
                if (!v->bq_on[fi]) continue;
                float *st = cs->bq[fi], *k = v->bq[fi];
                if (v->bq_reset[fi]) st[0] = st[1] = 0;
                for (uint32_t i = 0; i < N; i++) {
                    float in = smp[i], o = in * k[0] + st[0];
                    st[0] = in * k[1] + o * k[3] + st[1];
                    st[1] = in * k[2] + o * k[4];
                    smp[i] = o;
                }
            }
            cs->fraction = cs->fraction + ratio * N - need;
            if (cs->fraction < 0 || cs->fraction >= 1) cs->fraction = 0;
            memcpy(cs->hist, tmp + need, sizeof cs->hist);
            if (hf_log) {
                // Goertzel power around 19.6 kHz (scaled by volume)
                double w = 2 * M_PI * 19582.0 / r->sample_rate, cw = 2 * cos(w), q1 = 0, q2 = 0;
                for (uint32_t i = 0; i < N; i++) { double q0 = cw * q1 - q2 + smp[i]; q2 = q1; q1 = q0; }
                double e = (q1 * q1 + q2 * q2 - q1 * q2 * cw) * v->volume * v->volume / N;
                hf[vi] += e;
            }
            if (vlog_on) {
                double e = 0;
                for (uint32_t i = 0; i < N; i++) e += (double)smp[i] * smp[i];
                venergy[vi] += e * v->volume * v->volume / N;
            }
            static int solo = -2;
            if (solo == -2) solo = getenv("NX_AUDIO_SOLO") ? atoi(getenv("NX_AUDIO_SOLO")) : -1;
            if (solo >= 0 && (int)vi != solo) continue;
            if (v->splitter_id < r->nspl) {  // splitter: this channel's destinations c, c + channels, ...
                const Splitter *sp = &r->spl[v->splitter_id];
                for (uint32_t k = (uint32_t)c; k < sp->n; k += (uint32_t)nch) {
                    int32_t di = sp->dest[k];
                    if (di < 0 || (uint32_t)di >= r->nsdst) continue;
                    const SplitDest *sd = &r->sdst[di];
                    Mix *t = sd->used ? find_mix(r, sd->mix) : NULL;
                    if (!t) continue;
                    for (uint32_t b = 0; b < t->bufs && b < MIXBUF_MAX; b++)
                        mix_ramp(t->buf + b * N, smp, N, v->prev_volume * sd->prev[b], v->volume * sd->vol[b]);
                }
                continue;
            }
            if (!dst) continue;
            for (uint32_t b = 0; b < dst->bufs && b < MIXBUF_MAX; b++)
                mix_ramp(dst->buf + b * N, smp, N, v->prev_volume * cr->prev[b], v->volume * cr->mix[b]);
        }
        for (int c = 0; c < nch; c++) {
            ChanRes *cr = &r->chres[v->chan_ids[c] % r->voices];
            memcpy(cr->prev, cr->mix, sizeof cr->prev);
        }
        v->bq_reset[0] = v->bq_reset[1] = 0;
        v->prev_volume = v->volume;
    }
    if (hf_log && r->elapsed_frames % 200 == 0) {
        LOG("[audren] hf f%llu:", (unsigned long long)r->elapsed_frames);
        for (uint32_t k = 0; k < r->voices; k++)
            if (hf[k] > 1e6)
                LOG(" v%u=%.0f(%llx bq %d%d %.3f/%.3f fmt %u rate %u pitch %.3f)", k, hf[k] / 1e6,
                    (unsigned long long)r->voice[k].wb[0].addr, r->voice[k].bq_on[0], r->voice[k].bq_on[1],
                    r->voice[k].bq[1][0], r->voice[k].bq[1][3], r->voice[k].fmt, r->voice[k].rate, r->voice[k].pitch);
        LOG("\n");
        memset(hf, 0, sizeof hf);
    }
    // sub mixes, deepest first (depth over mix and splitter destinations)
    int depth[256], memo[256];
    int maxd = 0;
    uint32_t nm = r->nmix < 256 ? r->nmix : 256;
    for (uint32_t m = 0; m < nm; m++) memo[m] = -2;
    for (uint32_t m = 1; m < nm; m++) {
        depth[m] = r->mix[m].used ? mix_depth(r, m, memo) : 0;
        if (depth[m] > maxd) maxd = depth[m];
    }
    for (int d = maxd; d >= 1; d--) {
        for (uint32_t m = 1; m < nm; m++) {
            Mix *s = &r->mix[m];
            if (!s->used || depth[m] != d) continue;
            if (vlog_on) for (uint32_t i = 0; i < N * s->bufs; i++) mpre[m] += (double)s->buf[i] * s->buf[i] / N;
            apply_effects(r, (int32_t)m, s);
            if (vlog_on) for (uint32_t i = 0; i < N * s->bufs; i++) mpost[m] += (double)s->buf[i] * s->buf[i] / N;
            Mix *t = find_mix(r, s->dest);
            if (t && t != s) {
                for (uint32_t i = 0; i < s->bufs; i++)
                    for (uint32_t j = 0; j < t->bufs; j++) {
                        float g = s->volume * s->vol[i * MIXBUF_MAX + j];
                        if (g == 0) continue;
                        float *src = s->buf + i * N, *o = t->buf + j * N;
                        for (uint32_t k = 0; k < N; k++) o[k] += src[k] * g;
                    }
            } else if (s->dest_splitter < r->nspl && s->bufs) {  // splitter: buffer k % bufs -> destination k
                const Splitter *sp = &r->spl[s->dest_splitter];
                for (uint32_t k = 0; k < sp->n; k++) {
                    int32_t di = sp->dest[k];
                    if (di < 0 || (uint32_t)di >= r->nsdst) continue;
                    const SplitDest *sd = &r->sdst[di];
                    Mix *td = sd->used ? find_mix(r, sd->mix) : NULL;
                    if (!td || td == s) continue;
                    const float *src = s->buf + (k % s->bufs) * N;
                    for (uint32_t j = 0; j < td->bufs && j < MIXBUF_MAX; j++) {
                        float g = s->volume * sd->vol[j];
                        if (g == 0) continue;
                        float *o = td->buf + j * N;
                        for (uint32_t i = 0; i < N; i++) o[i] += src[i] * g;
                    }
                }
            }
        }
    }
    for (uint32_t k = 0; k < r->nsdst; k++) memcpy(r->sdst[k].prev, r->sdst[k].vol, sizeof r->sdst[k].prev);
    if (vlog_on && r->elapsed_frames % 200 == 0) {
        LOG("[av] f%llu voices:", (unsigned long long)r->elapsed_frames);
        for (int n = 0; n < 10; n++) {
            int best = -1;
            for (uint32_t k = 0; k < r->voices && k < 1024; k++) if (venergy[k] > 1 && (best < 0 || venergy[k] > venergy[best])) best = (int)k;
            if (best < 0) break;
            Voice *v = &r->voice[best];
            LOG(" v%d=%.0f(f%u m%d s%d bq%d%d)", best, sqrt(venergy[best] / 200), v->fmt, v->mix_id, (int)v->splitter_id, v->bq_on[0], v->bq_on[1]);
            venergy[best] = 0;
        }
        LOG(" | mixes:");
        for (uint32_t m = 1; m < nm; m++)
            if (r->mix[m].used && mpre[m] > 1)
                LOG(" m%u %.0f->%.0f vol %.2f dst %d", m, sqrt(mpre[m] / 200), sqrt(mpost[m] / 200), r->mix[m].volume, r->mix[m].dest);
        LOG("%c", 10);
        memset(venergy, 0, sizeof venergy);
        memset(mpre, 0, sizeof mpre);
        memset(mpost, 0, sizeof mpost);
    }
    // final mix -> device sink (FL FR FC LFE BL BR) -> stereo
    Mix *f = find_mix(r, 0);
    if (f) apply_effects(r, 0, f);
    for (uint32_t i = 0; i < N; i++) {
        float ch[6] = {0};
        if (f && r->sink_used)
            for (int c = 0; c < r->sink_inputs && c < 6; c++)
                if (r->sink_input[c] < f->bufs) ch[c] = f->buf[r->sink_input[c] * N + i] * f->volume;
        float L = ch[0], R = ch[1];
        if (r->sink_inputs >= 6) {
            L += 0.707f * ch[2] + 0.251f * ch[3] + 0.707f * ch[4];
            R += 0.707f * ch[2] + 0.251f * ch[3] + 0.707f * ch[5];
        }
        stereo[i * 2] = clampf(L / 32768.f, -1, 1);
        stereo[i * 2 + 1] = clampf(R / 32768.f, -1, 1);
    }
}

// A frame by the game SDK's renderer (NX_AUDREN=sdk): its mix buffers after the command list ran; the device sink's
// inputs index the final mix's buffers, which come first.
static void sdk_render_frame(Renderer *r, float *stereo) {
    uint32_t nb = 0, ns = 0, N = r->sample_count;
    int16_t in[6] = {0};
    int ni = 0;
    const int32_t *mb = audren_sdk_render(r->sdk, &nb, &ns, in, &ni);
    for (uint32_t i = 0; i < N; i++) {
        float ch[6] = {0};
        if (mb && ns >= N)
            for (int c = 0; c < ni; c++)
                if (in[c] >= 0 && (uint32_t)in[c] < nb) ch[c] = (float)mb[(size_t)in[c] * ns + i];
        float L = ch[0], R = ch[1];
        if (ni >= 6) {
            L += 0.707f * ch[2] + 0.251f * ch[3] + 0.707f * ch[4];
            R += 0.707f * ch[2] + 0.251f * ch[3] + 0.707f * ch[5];
        }
        stereo[i * 2] = clampf(L / 32768.f, -1, 1);
        stereo[i * 2 + 1] = clampf(R / 32768.f, -1, 1);
    }
}

// Output gain: menu volume times NX_AUDIO_GAIN (applied live).
static void apply_gain(FrontAudio *st) {
    static double env = -1;
    if (env < 0) env = getenv("NX_AUDIO_GAIN") ? atof(getenv("NX_AUDIO_GAIN")) : 1.0;
    float g = (float)(env * 1.0);
    if (st && front_audio_gain(st) != g) front_audio_set_gain(st, g);
}

static void wav_header(FILE *f, uint32_t bytes) {
    uint32_t h[11] = {0x46464952, 36 + bytes, 0x45564157, 0x20746d66, 16, 0x00020003, 48000, 48000 * 8,
                      0x00200008, 0x61746164, bytes};
    fseek(f, 0, SEEK_SET);
    fwrite(h, 4, 11, f);
    fseek(f, 0, SEEK_END);
}

// The process ends: the sound goes down first, or cutting it clicks.
static volatile bool g_audio_ending;
void audio_end(void) {
    g_audio_ending = true;
    struct timespec ts = {0, 100000000};  // (what is queued, 60 ms, then the device's own)
    nanosleep(&ts, NULL);
}

static void *renderer_tick(void *arg) {
    Renderer *r = arg;
    float out[2 * 4096];
    uint32_t N = r->sample_count > 4096 ? 4096 : r->sample_count;
    int frame_bytes = (int)(N * 2 * sizeof(float));
    uint64_t next = 0;
    int target = 4 * frame_bytes;  // queued audio to keep ahead of the device: >= 2 device periods
    if (r->stream) {
        int dev_freq = 0, dev_frames = 0;
        if (front_audio_device(r->stream, &dev_freq, &dev_frames) && dev_frames > 0) {
            int t = (2 * dev_frames * (int)r->sample_rate / (dev_freq ? dev_freq : 48000) + (int)N) * 2 * (int)sizeof(float);
            if (t > target) target = t;
            // at least 60 ms queued: 25 ms (two device periods) ran dry in a stall of the host thread - the busy
            // machine during Fire Emblem Fortune's Weave's play session, heard as crackles
            int floor = (int)r->sample_rate * 60 / 1000 * 2 * (int)sizeof(float);
            if (floor > target) target = floor;
            LOG("[audren] device %d Hz, %d frames/period; queue target %d samples\n", dev_freq, dev_frames,
                target / (2 * (int)sizeof(float)));
        }
    }
    while (!r->quit) {
        if (r->stream) {
            while (front_audio_queued(r->stream) >= target && !r->quit) {
                struct timespec ts = {0, 1000000};
                nanosleep(&ts, NULL);
            }
        } else {
            uint64_t t = os_now_ns();
            if (!next) next = t;
            if (next > t) { struct timespec ts = {0, (long)(next - t)}; nanosleep(&ts, NULL); }
            next += (uint64_t)N * 1000000000ull / r->sample_rate;
        }
        pthread_mutex_lock(&r->lock);
        if (r->state == 0) {
            uint64_t t0 = os_now_ns();
            if (r->sdk)
                sdk_render_frame(r, out);
            else
                render_frame(r, out);
            r->prof_ns += os_now_ns() - t0;
            if (++r->prof_frames == 2000) {
                LOG("[audren] mixing (%s): %.1f us per %u-sample frame; voices starved mid-sound %llu times\n",
                    r->sdk ? "game SDK renderer" : "host mixer", r->prof_ns / 2000e3, r->sample_count,
                    (unsigned long long)g_audio_starved);
                g_audio_starved = 0;
                r->prof_ns = r->prof_frames = 0;
            }
            r->elapsed_frames++;
        } else {
            memset(out, 0, frame_bytes);
        }
        pthread_mutex_unlock(&r->lock);
        {
            static uint64_t since;
            uint64_t now = os_now_ns();
            if (!since) since = now;
            if (now - since >= 10000000000ull) {
                if (g_aux_reads)
                    LOG("[audren] aux return: %llu of %llu reads ahead of the game in 10 s (game ahead by %u..%u samples)\n",
                        (unsigned long long)g_aux_short, (unsigned long long)g_aux_reads, g_aux_ahead_min, g_aux_ahead_max);
                g_aux_reads = g_aux_short = g_aux_ahead_max = 0;
                g_aux_ahead_min = UINT32_MAX;
                since = now;
            }
        }
        if (r->stream) {
            // device underruns (the queue ran dry before this frame: a gap the player hears as a crackle), every 10 s
            static uint64_t frames, dry, since;
            if (frames++ > 200 && front_audio_queued(r->stream) == 0) dry++;
            uint64_t now = os_now_ns();
            if (!since) since = now;
            if (now - since >= 10000000000ull) {
                if (dry) LOG("[audren] %llu underruns in 10 s (the queue ran dry: heard as crackles)\n", (unsigned long long)dry);
                dry = 0;
                since = now;
            }
            if (g_audio_ending) {
                for (uint32_t i = 0; i < N * 2; i++) out[i] *= r->ended ? 0 : 1 - (float)(i / 2) / N;
                r->ended = true;
            }
            apply_gain(r->stream);
            front_audio_put(r->stream, out, frame_bytes);
        }
        if (r->wav && r->state == 0) {
            fwrite(out, 1, frame_bytes, r->wav);
            r->wav_bytes += frame_bytes;
            if ((r->elapsed_frames & 255) == 0) { wav_header(r->wav, r->wav_bytes); fflush(r->wav); }
        }
        os_mutex_lock(&g_klock);
        kernel_signal(r->event);
        os_mutex_unlock(&g_klock);
    }
    return NULL;
}

// v2: the 0x188-byte VoiceInParameter of newer SDKs (totk: nn::audio VoiceInfoManager::UpdateVoiceInParameter<1>):
// its two biquad filters have float coefficients (enable, pad, f32 numerator[3], denominator[2]: 24 bytes each, not
// 12), so every field after them is 0x18 bytes further on. Read as the 0x170 layout, no voice after the first was
// where it was looked for and no wave buffer was ever played (totk's opening waited on its streams for good)
static void update_voice(Renderer *r, Voice *v, const uint8_t *p0, uint8_t *out, int v2) {
    uint8_t shifted[0x170];
    const uint8_t *p = p0;
    if (v2) {  // (to the 0x170 layout: the filters converted, the rest moved back)
        memcpy(shifted, p0, 36);
        for (int f = 0; f < 2; f++) {
            const uint8_t *b = p0 + 36 + f * 24;
            uint8_t *o = shifted + 36 + f * 12;
            o[0] = b[0], o[1] = 0;
            for (int k = 0; k < 5; k++) {
                float x;
                memcpy(&x, b + 4 + k * 4, 4);
                float q = x * 16384.0f;
                int16_t s = q > 32767.0f ? 32767 : q < -32768.0f ? -32768 : (int16_t)lrintf(q);
                memcpy(o + 2 + k * 2, &s, 2);
            }
        }
        memcpy(shifted + 60, p0 + 60 + 0x18, 0x170 - 60);
        p = shifted;
    }
    uint8_t is_new = p[8];
    if (is_new) {
        memset(v, 0, sizeof *v);
        v->play_state = 1;
        v->mix_id = -1;
        v->splitter_id = 0xFFFFFFFF;
        for (int i = 0; i < WB_COUNT; i++) v->wb[i].sent = 1;
        v->is_new = 1;
    }
    v->in_use = 1;
    uint8_t ps = p[10];
    if (ps == 0) v->play_state = 0;
    else if (ps == 1) { if (v->play_state != 1) v->play_state = 2; }
    else if (ps == 2) v->play_state = 3;
    v->fmt = p[11];
    memcpy(&v->rate, p + 12, 4);
    uint32_t ch;
    memcpy(&ch, p + 24, 4);
    v->chans = ch > 6 ? 6 : (uint8_t)ch;
    memcpy(&v->pitch, p + 28, 4);
    memcpy(&v->volume, p + 32, 4);
    memcpy(&v->wb_count, p + 60, 4);
    memcpy(&v->ds_addr, p + 72, 8);
    memcpy(&v->mix_id, p + 88, 4);
    memcpy(&v->splitter_id, p + 92, 4);
    memcpy(v->chan_ids, p + 320, 24);
    v->flush += p[345];
    memcpy(&v->behaviour, p + 348, 2);
    if (p[344]) v->drop = 0;
    for (int f = 0; f < 2; f++) {  // BiquadFilterParameter: enable, reserved, s16 numerator[3], denominator[2] (Q14)
        const uint8_t *b = p + 36 + f * 12;
        if (b[0] && !v->bq_on[f]) {
            v->bq_reset[f] = 1;
            if (getenv("NX_AUDIO_LOG")) {
                int16_t k[5];
                memcpy(k, b + 2, 10);
                LOG("[audren] v%ld biquad%d on: %d %d %d / %d %d\n", (long)(v - r->voice), f, k[0], k[1], k[2], k[3], k[4]);
            }
        }
        v->bq_on[f] = b[0];
        int16_t c[5];
        memcpy(c, b + 2, 10);
        for (int k = 0; k < 5; k++) v->bq[f][k] = c[k] / 16384.0f;
    }
    ChanState *cs0 = &r->chst[v->chan_ids[0] % r->voices];
    if (is_new)
        for (int c = 0; c < v->chans; c++) memset(r->chst[v->chan_ids[c] % r->voices].valid, 0, WB_COUNT);
    for (int i = 0; i < WB_COUNT; i++) {
        const uint8_t *w = p + 96 + i * 0x38;
        WaveBuf *wb = &v->wb[i];
        if (!cs0->valid[i] && wb->sent) wb->addr = 0;
        if (!w[26]) {  // !SentToServer: a new buffer for the DSP
            memcpy(&wb->addr, w, 8);
            memcpy(&wb->size, w + 8, 8);
            memcpy(&wb->start, w + 16, 4);
            memcpy(&wb->end, w + 20, 4);
            wb->loop = w[24];
            wb->eos = w[25];
            memcpy(&wb->loop_count, w + 28, 4);
            memcpy(&wb->ctx, w + 32, 8);
            memcpy(&wb->loop_start, w + 48, 4);
            memcpy(&wb->loop_end, w + 52, 4);
            if ((r->revision >> 24) - '0' < 8) {  // WaveBuffer version 1: loop forever over [start, end)
                wb->loop_count = -1;
                wb->loop_start = wb->loop_end = 0;
            }
            wb->sent = 0;
            static int dumped;
            if (getenv("NX_AUDIO_DUMPWB") && !dumped && wb->size > 0x100000 && v->fmt == 6 && v->ds_addr) {
                dumped = 1;
                FILE *f = fopen("build/wb_dump.bin", "wb");
                if (f) {
                    uint32_t hdr[4] = {(uint32_t)wb->size, wb->start, wb->end, (uint32_t)(wb->ctx != 0)};
                    fwrite(hdr, 4, 4, f);
                    fwrite((const void *)G2H(v->ds_addr), 1, 32, f);
                    int16_t ctx[3] = {0};
                    if (wb->ctx) memcpy(ctx, G2H(wb->ctx), 6);
                    fwrite(ctx, 2, 3, f);
                    fwrite(G2H(wb->addr), 1, wb->size, f);
                    fclose(f);
                    LOG("[audren] dumped wave buffer %llx (%llx bytes) ds %llx ctx %d %d %d\n", (unsigned long long)wb->addr,
                        (unsigned long long)wb->size, (unsigned long long)v->ds_addr, ctx[0], ctx[1], ctx[2]);
                }
            }
            static int vlog = -1;
            if (vlog < 0) vlog = getenv("NX_AUDIO_LOG") ? 1 : 0;
            if (vlog)
                LOG("[audren] f%llu v%ld wb%d fmt %u rate %u ch %u pitch %.3f vol %.3f mix %d res %u addr %llx size %llx "
                    "[%u,%u) loop %u/%d eos %u ctx %llx ds %llx\n", (unsigned long long)r->elapsed_frames,
                    (long)(v - r->voice), i, v->fmt, v->rate, v->chans, v->pitch, v->volume, v->mix_id, v->chan_ids[0],
                    (unsigned long long)wb->addr, (unsigned long long)wb->size, wb->start, wb->end, wb->loop,
                    wb->loop_count, wb->eos, (unsigned long long)wb->ctx, (unsigned long long)v->ds_addr);
            if (vlog && v->ds_addr) {
                const int16_t *k = (const int16_t *)G2H(v->ds_addr);
                LOG("[audren]   coefs v%ld:", (long)(v - r->voice));
                for (int j = 0; j < 19; j++) LOG(" %d", k[j]);
                LOG("\n");
            }
        }
    }
    // VoiceOutStatus
    if (is_new || v->is_new) {
        memset(out, 0, 0x10);
    } else {
        memcpy(out, &cs0->played, 8);
        memcpy(out + 8, &cs0->consumed, 4);
        out[12] = v->drop;
    }
}

static void update_mix(Renderer *r, const uint8_t *p, int id) {
    if (id < 0 || (uint32_t)id >= r->nmix) return;
    Mix *m = &r->mix[id];
    memcpy(&m->volume, p, 4);
    memcpy(&m->bufs, p + 8, 4);
    if (m->bufs > MIXBUF_MAX) m->bufs = MIXBUF_MAX;
    m->used = p[12];
    memcpy(&m->dest, p + 0x924, 4);
    memcpy(&m->dest_splitter, p + 0x928, 4);
    memcpy(m->vol, p + 0x24, sizeof m->vol);
    if (!m->buf) m->buf = calloc(MIXBUF_MAX * r->sample_count, sizeof(float));
    if (ENV("NX_AUDIO_TRACE")) {
        LOG("[audren] mix %d used %u vol %.3f bufs %u dest %d:", id, m->used, m->volume, m->bufs, m->dest);
        for (int i = 0; i < MIXBUF_MAX * MIXBUF_MAX; i++)
            if (m->vol[i] != 0) LOG(" %d>%d=%.3f", i / MIXBUF_MAX, i % MIXBUF_MAX, m->vol[i]);
        LOG("\n");
    }
}

// SplitterInParameterHeader "SNDH" {count, destination count}, then `count` SplitterInParameter "SNDI" {id, sample
// rate, n, n destination ids} and `destination count` SplitterDestinationInParameter "SNDD" {id, float volume[24],
// mix id, used} (0x70 bytes; later revisions append fields: the stride is the distance to the next "SNDD").
static void update_splitters(Renderer *r, const uint8_t *p, const uint8_t *end) {
    uint32_t ns, nd;
    memcpy(&ns, p + 4, 4);
    memcpy(&nd, p + 8, 4);
    if ((ns || nd) && getenv("NX_AUDIO_SPLITDUMP")) {  // (debug: the raw section of the first few updates that have splitters)
        static int done;
        if (done < 4) {
            char path[1100];
            snprintf(path, sizeof path, "%s.%d", getenv("NX_AUDIO_SPLITDUMP"), done++);
            FILE *f = fopen(path, "wb");
            LOG("[audren] splitter section (%u splitters, %u destinations, %u bytes) -> %s%s\n", ns, nd, (unsigned)(end - p), path,
                f ? "" : " (cannot write)");
            if (f) { fwrite(p, 1, (size_t)(end - p), f); fclose(f); }
        }
    }
    // Each "SNDI" entry is 0x1C + 4n bytes: the header, the n ids, 12 bytes more. Those 12 the game does not always clear:
    // totk's held a stale "SNDI" (and "Main") now and then, and the scan for the next magic this used to do stopped
    // there - every entry and destination after it read shifted, mixes and volumes garbage: loud pops in the movies
    // (games/totk/NOTES.md, 2026-10-23). An entry without its magic ends the update, as Ryujinx's.
    const uint8_t *q = p + 0x20;
    for (uint32_t i = 0; i < ns; i++) {
        uint32_t magic, id, n;
        if (q + 0x1C > end) return;
        memcpy(&magic, q, 4);
        memcpy(&id, q + 4, 4);
        memcpy(&n, q + 12, 4);
        if (magic != 0x49444E53 || n > 4096 || q + 0x1C + 4 * (size_t)n > end) {
            static int nlog;
            if (nlog++ < 4) LOG("[audren] bad splitter entry %u (magic %08x, %u destinations): the update stops\n", i, magic, n);
            static int nbad;  // (debug: NX_AUDIO_SPLITDUMP also gets the first few sections that fail here, <path>.bad<k>)
            if (getenv("NX_AUDIO_SPLITDUMP") && nbad < 4) {
                char path[1100];
                snprintf(path, sizeof path, "%s.bad%d", getenv("NX_AUDIO_SPLITDUMP"), nbad++);
                FILE *f = fopen(path, "wb");
                if (f) { fwrite(p, 1, (size_t)(end - p), f); fclose(f); }
                LOG("[audren] the section that failed (entry at +%#x) -> %s\n", (unsigned)(q - p), path);
            }
            return;
        }
        if (id < r->nspl) {
            Splitter *sp = &r->spl[id];
            sp->dest = realloc(sp->dest, (size_t)(n ? n : 1) * sizeof *sp->dest);
            memcpy(sp->dest, q + 16, 4 * (size_t)n);
            sp->n = n;
        }
        q += 0x1C + 4 * (size_t)n;
    }
    // Destinations: 0x70 bytes, or 0xA8 in newer revisions (totk, REV15: two biquad filters after the mix id - 0x6C -
    // then "used" at 0x9C, "reset the previous volume" at 0x9D). Read at 0x6C, "used" was the first filter's enable
    // flag (0): the destinations counted as unused and what went through splitters - totk's sword swings - was silent.
    // An entry without its magic is one the update leaves alone (Ryujinx skips it): the next is a stride on.
    bool v2 = (r->revision >> 24) - '0' >= 13;
    size_t stride = v2 ? 0xA8 : 0x70;
    if (!v2 && nd > 1 && *(const uint32_t *)q == 0x44444E53)  // (older: the stride the data shows, two entries in a row)
        for (size_t s2 = 0x70; s2 <= 0x100 && q + s2 + 4 <= end; s2 += 4)
            if (*(const uint32_t *)(q + s2) == 0x44444E53) { stride = s2; break; }
    size_t used_at = stride >= 0xA8 ? 0x9C : 12 + MIXBUF_MAX * 4;
    for (uint32_t i = 0; i < nd && q + stride <= end; i++, q += stride) {
        uint32_t magic, id;
        memcpy(&magic, q, 4);
        if (magic != 0x44444E53) {
            static int nlog;
            if (magic && nlog++ < 4) LOG("[audren] bad splitter destination %u (magic %08x)\n", i, magic);
            continue;
        }
        memcpy(&id, q + 4, 4);
        if (id < r->nsdst) {
            SplitDest *d = &r->sdst[id];
            memcpy(d->vol, q + 8, sizeof d->vol);
            memcpy(&d->mix, q + 8 + sizeof d->vol, 4);
            d->used = q[used_at];
        }
    }
}

// RequestUpdate: input is an UpdateDataHeader + sections; write a matching output.
static void request_update(Renderer *r, IpcReq *req, IpcResp *resp) {
    IpcBuf *in = in_buf(req, 0), *out = out_buf(req, 0);
    if (!in || !out || !in->size || !out->size) return;
    const uint8_t *ip = (const uint8_t *)G2H(in->addr);
    uint8_t *op = (uint8_t *)G2H(out->addr);
    const uint32_t *h = (const uint32_t *)ip;
    uint32_t behavior_sz = h[1], pools_sz = h[2], voices_sz = h[3], chans_sz = h[4], effects_sz = h[5];
    uint32_t mixes_sz = h[6], sinks_sz = h[7], perf_sz = h[8];
    {
        static int dump_n = -1;
        static long count;
        if (dump_n < 0) dump_n = getenv("NX_AUDIO_DUMP") ? 1 : 0;
        count++;
        if (dump_n && (count == 300 || count == 2000 || count == 6000 || count == 12000)) {
            char path[64];
            snprintf(path, sizeof path, "build/audren_in_%ld.bin", count);
            FILE *f = fopen(path, "wb");
            if (f) { fwrite(ip, 1, in->size, f); fclose(f); }
            LOG("[audren] dumped %s (%llu bytes, rev %08x)\n", path, (unsigned long long)in->size, r->revision);
        }
    }
    // (a voice is 0x170 bytes, or 0x188 in newer SDKs - update_voice's v2: told apart by the section's size, as every
    // voice the renderer was opened with is in it)
    uint32_t vstride = r->voices && voices_sz == r->voices * 0x188u ? 0x188 : 0x170;
    static int sizes_logged;
    if (!sizes_logged++)
        LOG("[audren] RequestUpdate sections (rev %08x): behavior %u, pools %u, voices %u (%u voices: %#x each), channels %u, "
            "effects %u (%u), mixes %u, sinks %u (%u), perf %u\n", r->revision, behavior_sz, pools_sz, voices_sz, r->voices,
            r->voices ? voices_sz / r->voices : 0, chans_sz, effects_sz, r->effects, mixes_sz, sinks_sz, r->sinks, perf_sz);
    uint32_t npools = pools_sz / 0x20, nvoices = voices_sz / vstride, neffects = effects_sz / 0xC0;
    uint32_t nchans = chans_sz / 0x70, nsinks = sinks_sz / 0x140;
    if (nvoices > r->voices) nvoices = r->voices;
    if (nchans > r->voices) nchans = r->voices;
    memset(op, 0, out->size);
    uint32_t *oh = (uint32_t *)op;
    oh[0] = h[0];
    uint32_t o = 0x40;
    pthread_mutex_lock(&r->lock);
    // memory pools: acknowledge attach/detach requests
    const uint8_t *pin = ip + 0x40 + behavior_sz;
    oh[2] = npools * 0x10;
    for (uint32_t i = 0; i < npools && o + 0x10 <= out->size; i++, o += 0x10) {
        uint32_t st = *(const uint32_t *)(pin + i * 0x20 + 0x10);
        *(uint32_t *)(op + o) = st == 4 ? 5 : st == 2 ? 3 : st;
    }
    // voice channel resources
    const uint8_t *cin = pin + pools_sz;
    for (uint32_t i = 0; i < nchans; i++) {
        const uint8_t *c = cin + i * 0x70;
        uint32_t id;
        memcpy(&id, c, 4);
        if (id >= r->voices) continue;
        r->chres[id].used = c[0x64];
        if (c[0x64]) memcpy(r->chres[id].mix, c + 4, sizeof r->chres[id].mix);
    }
    // voices
    const uint8_t *vin = cin + chans_sz;
    oh[3] = r->voices * 0x10;
    for (uint32_t i = 0; i < r->voices; i++) r->voice[i].in_use = 0;
    for (uint32_t i = 0; i < nvoices && o + 0x10 <= out->size; i++, o += 0x10) {
        const uint8_t *v = vin + i * vstride;
        if (v[9]) update_voice(r, &r->voice[i], v, op + o, vstride == 0x188);
    }
    // effects (not processed): report them as enabled/disabled per request. REV9 on, an effect's status is version 2:
    // the state, then a 0x80-byte result block (limiter / compressor statistics, left zero) - 0x90 each; the SDK checks
    // the section is exactly that big (totk: nn::audio::EffectManager::UpdateEffectOutStatus<1>, else error 41)
    const uint8_t *ein = vin + voices_sz;
    uint32_t eout = (r->revision >> 24) - '0' >= 9 ? 0x90 : 0x10;
    oh[5] = neffects * eout;
    for (uint32_t i = 0; i < neffects && o + eout <= out->size; i++, o += eout) {
        const uint8_t *e = ein + i * 0xC0;
        op[o] = e[2] ? 3 : 4;  // EffectState Enabled / Disabled
        if (i < r->effects) effect_update(&r->fx[i], e);
        static uint32_t seen_types;
        if (e[0] && e[0] < 32 && !(seen_types & (1u << e[0]))) {
            seen_types |= 1u << e[0];
            LOG("[audren] effect type %u used%s: slot %u mix %d enabled %u\n", e[0], e[0] == 4 || e[0] == 2 || e[0] == 5 || e[0] == 7 ? "" : " (not implemented)", i,
                *(const int32_t *)(e + 4), e[2]);
        }
        if (e[0] && getenv("NX_AUDIO_LOG")) {
            static uint8_t last[16][0xC0];
            if (i < 16 && memcmp(last[i], e, 0xC0)) {
                memcpy(last[i], e, 0xC0);
                LOG("[audren] f%llu effect %u:", (unsigned long long)r->elapsed_frames, i);
                for (int k = 0; k < 0x70; k += 4) LOG(" %08x", *(const uint32_t *)(e + k));
                LOG("\n");
            }
        }
    }
    const uint8_t *min = ein + effects_sz;
    if (*(const uint32_t *)min == 0x48444E53) update_splitters(r, min, ip + in->size);
    // mixes: the section ends right before the sinks
    const uint8_t *sin = ip + h[15] - perf_sz - sinks_sz;
    min = sin - mixes_sz;
    if ((r->revision >> 24) - '0' >= 7 && *(const uint32_t *)min == 0xCAFEBABE) {
        uint32_t n = *(const uint32_t *)(min + 4);
        for (uint32_t i = 0; i < n; i++) {
            const uint8_t *m = min + 0x20 + i * 0x930;
            int32_t id;
            memcpy(&id, m + 16, 4);
            update_mix(r, m, id);
        }
    } else {
        for (uint32_t i = 0; i < mixes_sz / 0x930; i++) update_mix(r, min + i * 0x930, i);
    }
    // sinks
    oh[7] = nsinks * 0x20;
    for (uint32_t i = 0; i < nsinks; i++, o += 0x20) {
        const uint8_t *s = sin + i * 0x140;
        if (s[0] == 1) {  // device sink
            r->sink_used = s[1];
            uint32_t n;
            memcpy(&n, s + 0x20 + 0x100, 4);
            r->sink_inputs = n > 6 ? 6 : n;
            memcpy(r->sink_input, s + 0x124, 6);
        }
    }
    uint64_t elapsed = r->elapsed_frames;
    pthread_mutex_unlock(&r->lock);
    oh[8] = perf_sz ? 0x10 : 0;
    o += oh[8];
    oh[1] = 0xB0;  // behavior / error info
    o += 0xB0;
    if ((r->revision >> 24) - '0' >= 5) {  // render info (elapsed frame count): REV5 and later only
        oh[10] = 0x10;
        if (o + 0x10 <= out->size) *(uint64_t *)(op + o) = elapsed;
        o += 0x10;
    }
    oh[15] = o;
    (void)resp;
}

// No sound device: NX_NO_AUDIO (nx.py run / verify set it), or a hidden window (NX_HIDDEN: nobody is listening)
// unless NX_NO_AUDIO=0 asks for it
static bool audio_off(void) {
    const char *e = getenv("NX_NO_AUDIO");
    return e ? strcmp(e, "0") != 0 : getenv("NX_HIDDEN") != NULL;
}
static void renderer_open_output(Renderer *r) {
    if (getenv("NX_AUDIO_WAV")) {
        r->wav = fopen(getenv("NX_AUDIO_WAV"), "wb");
        if (r->wav) wav_header(r->wav, 0);
    }
    if (audio_off()) return;
    r->stream = front_audio_open((int)r->sample_rate, 2, true);
    if (!r->stream) return;
    if (getenv("NX_AUDIO_GAIN")) front_audio_set_gain(r->stream, (float)atof(getenv("NX_AUDIO_GAIN")));
}

static void audio_renderer(Service *s, IpcReq *req, IpcResp *resp) {
    Renderer *r = s->state;
    switch (req->cmd) {
    case 0: OUT(uint32_t, 0) = r->sample_rate; resp_size(resp, 4); break;
    case 1: OUT(uint32_t, 0) = r->sample_count; resp_size(resp, 4); break;
    case 2: OUT(uint32_t, 0) = r->mix_buffers; resp_size(resp, 4); break;
    case 3: OUT(uint32_t, 0) = r->state; resp_size(resp, 4); break;
    case 4: case 10: {
        request_update(r, req, resp);  // (the host mixer's state too: sinks for the SDK path, and a warm A/B)
        IpcBuf *in = in_buf(req, 0), *out = out_buf(req, 0), *perf = out_buf(req, 1);
        if (r->sdk && in && out && in->size && out->size) {  // the SDK's output replaces ours
            pthread_mutex_lock(&r->lock);
            uint32_t rc = audren_sdk_update(r->sdk, G2H(out->addr), out->size, perf && perf->size ? G2H(perf->addr) : NULL,
                                            perf ? perf->size : 0, G2H(in->addr), in->size);
            pthread_mutex_unlock(&r->lock);
            if (rc) {
                static int n;
                if (n++ < 8) LOG("[audren-sdk] RequestUpdate: result %#x\n", rc);
                resp->result = rc;
            }
        }
        break;
    }
    case 5:
        r->state = 0;
        if (r->sdk) audren_sdk_start(r->sdk);
        break;
    case 6:
        r->state = 1;
        if (r->sdk) audren_sdk_stop(r->sdk);
        break;
    case 7: resp->copy_handles[resp->ncopy++] = r->event_r; break;
    case 8: break;
    case 9: OUT(uint32_t, 0) = 100; resp_size(resp, 4); break;
    default: ipc_report_unhandled(s, req);
    }
}


static void audio_device(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 0: case 6: {  // ListAudioDeviceName(Auto)
        IpcBuf *b = out_buf(req, 0);
        if (b && b->size >= 0x100) strcpy((char *)G2H(b->addr), "AudioTvOutput");
        OUT(uint32_t, 0) = 1;
        resp_size(resp, 4);
        break;
    }
    case 3: case 10: {  // GetActiveAudioDeviceName(Auto)
        IpcBuf *b = out_buf(req, 0);
        if (b && b->size) strncpy((char *)G2H(b->addr), "AudioTvOutput", b->size);
        break;
    }
    case 4: case 11: case 12: resp->copy_handles[resp->ncopy++] = new_event_handle(); break;
    case 5: OUT(uint32_t, 0) = 2; resp_size(resp, 4); break;  // GetActiveChannelCount
    case 8: OUT(float, 0) = 1.0f; resp_size(resp, 4); break;
    default: break;
    }
}

typedef struct AudioOut AudioOut;
static void audio_track(Renderer *r, AudioOut *a);

SERVICE("audren:u", audren_u) {
    (void)s;
    if (ENV("NX_AUDIO_TRACE")) LOG("[audren] audren:u cmd %u (%u bytes in)\n", req->cmd, req->data_size);
    switch (req->cmd) {
    case 0: {  // OpenAudioRenderer(params, work size, aruid, pid, transfer mem, process)
        Renderer *r = calloc(1, sizeof *r);
        const uint32_t *p = (const uint32_t *)req->data;
        r->sample_rate = p[0]; r->sample_count = p[1]; r->mix_buffers = p[2]; r->submixes = p[3];
        r->voices = p[4]; r->sinks = p[5]; r->effects = p[6]; r->perf_frames = p[7];
        r->splitters = p[9];
        r->nspl = p[9] < 4096 ? p[9] : 4096;
        r->nsdst = p[10] < 16384 ? p[10] : 16384;
        r->spl = calloc(r->nspl ? r->nspl : 1, sizeof(Splitter));
        r->sdst = calloc(r->nsdst ? r->nsdst : 1, sizeof(SplitDest));
        r->revision = p[12];
        r->state = 1;
        if (r->voices > 1024) r->voices = 1024;
        r->nmix = r->submixes + 1;
        pthread_mutex_init(&r->lock, NULL);
        r->voice = calloc(r->voices, sizeof(Voice));
        r->chres = calloc(r->voices, sizeof(ChanRes));
        r->chst = calloc(r->voices, sizeof(ChanState));
        r->mix = calloc(r->nmix, sizeof(Mix));
        r->fx = calloc(r->effects ? r->effects : 1, sizeof(Effect));
        if (getenv("NX_AUDREN") && !strcmp(getenv("NX_AUDREN"), "sdk")) {
            r->sdk = audren_sdk_open((const uint8_t *)req->data);
            LOG("[audren] mixing by %s\n", r->sdk ? "the game SDK's renderer" : "the host mixer (no SDK renderer)");
        }
        renderer_open_output(r);
        r->event = kernel_create_event_pair(&r->event_w, &r->event_r);
        pthread_create(&r->thread, NULL, renderer_tick, r);
        audio_track(r, NULL);
        LOG("[audren] renderer %u Hz, %u samples/frame, %u voices, %u mixes, %u mix buffers, %u splitters (%u destinations), %u effects\n",
            r->sample_rate, r->sample_count, r->voices, r->nmix, r->mix_buffers, r->splitters, r->nsdst, r->effects);
        ipc_return_object(resp, service_new("IAudioRenderer", audio_renderer, r));
        break;
    }
    case 1: {  // GetWorkBufferSize: the host mixes (state lives host-side), so the guest's buffer goes unused;
        // 1 MB fits a 32-bit game's audio heap (LAS's 16 MB did not: sead::ExpHeap::tryAlloc halted)
        const char *e = getenv("NX_AUDREN_WORKBUF");
        OUT(uint64_t, 0) = e ? strtoull(e, NULL, 0) : 0x100000;
        resp_size(resp, 8);
        break;
    }
    case 2: case 4: ipc_return_object(resp, service_new("IAudioDevice", audio_device, NULL)); break;
    default: ipc_report_unhandled(s, req);
    }
}

// ------------------------------------------------------------------ audout (buffers released in real time)
typedef struct AudioOut {
    uint32_t rate, channels, state;
    uint64_t tags[64], sizes[64], datas[64];
    FrontAudio *stream;
    FILE *wav;
    uint32_t wav_bytes;
    int queued, released_n;
    uint64_t released[64];
    uint32_t ev_r, ev_w;
    KEvent *event;
    uint64_t played;
    pthread_mutex_t lock;
    pthread_t thread;
    volatile bool quit;  // reboot (audio_reset)
} AudioOut;

// Every renderer / audio out of this boot: a reboot stops their threads (they read guest memory and signal this
// boot's kernel events) and closes their output streams.
static Renderer *g_rens[8];
static AudioOut *g_outs[8];
static pthread_mutex_t g_track_lock = PTHREAD_MUTEX_INITIALIZER;
static void audio_track(Renderer *r, AudioOut *a) {
    pthread_mutex_lock(&g_track_lock);
    for (int i = 0; i < 8; i++) {
        if (r && !g_rens[i]) { g_rens[i] = r; r = NULL; }
        if (a && !g_outs[i]) { g_outs[i] = a; a = NULL; }
    }
    pthread_mutex_unlock(&g_track_lock);
}

static void audout_free(AudioOut *a) {
    a->quit = true;
    pthread_join(a->thread, NULL);
    if (a->stream) front_audio_close(a->stream);
    if (a->wav) fclose(a->wav);
    free(a);
}

// The game closes its IAudioOut after every movie (the title's attract loop opens one per showing): stop the
// thread and the output stream then, or each showing leaves both running and fills g_outs.
static void audout_close(Service *s) {
    AudioOut *a = s->state;
    bool mine = false;
    pthread_mutex_lock(&g_track_lock);
    for (int i = 0; i < 8; i++) if (g_outs[i] == a) { g_outs[i] = NULL; mine = true; }
    pthread_mutex_unlock(&g_track_lock);
    if (!mine) return;  // (a reboot already closed it)
    s->state = NULL;
    audout_free(a);
    LOG("[audout] closed\n");
}

static __attribute__((unused)) void audio_reset(void) {  // (LAS: an in-place reboot; none here)
    int n = 0;
    for (int i = 0; i < 8; i++) {
        Renderer *r = g_rens[i];
        if (r) {
            r->quit = true;
            pthread_join(r->thread, NULL);
            if (r->stream) front_audio_close(r->stream);
            if (r->wav) { wav_header(r->wav, r->wav_bytes); fclose(r->wav); }
            for (uint32_t m = 0; m < r->nmix; m++) free(r->mix[m].buf);
            free(r->voice), free(r->chres), free(r->chst), free(r->mix), free(r->fx);  // (reverb delay lines leak)
            free(r);
            g_rens[i] = NULL;
            n++;
        }
        if (g_outs[i]) { audout_free(g_outs[i]); g_outs[i] = NULL; n++; }
    }
    LOG("[audio] reboot: %d outputs closed\n", n);
}

// Buffers are copied into the front end's stream and released once the stream has drained below its target, so the
// stream plays the role of the hardware queue. Without a device, buffers are released in real time.
static void *audout_thread(void *arg) {
    AudioOut *a = arg;
    uint32_t ch = a->channels ? a->channels : 2;
    int target = 0;
    if (a->stream) {
        int dev_freq = 0, dev_frames = 0;
        if (!front_audio_device(a->stream, &dev_freq, &dev_frames) || dev_frames <= 0)
            dev_frames = 1024;
        target = 2 * dev_frames * 2 * (int)ch;  // bytes of s16 at the source rate (close enough at 48 kHz)
    }
    while (!a->quit) {
        pthread_mutex_lock(&a->lock);
        uint64_t size = 0, tag = 0, data = 0;
        if (a->state == 0 && a->queued) { size = a->sizes[0]; tag = a->tags[0]; data = a->datas[0]; }
        pthread_mutex_unlock(&a->lock);
        if (!size) { struct timespec ts = {0, 1000000}; nanosleep(&ts, NULL); continue; }
        uint64_t frames = size / (2 * ch);
        if (data && ENV("NX_AUDOUT_RAW")) {  // (debug) what the game plays: raw s16 at the opened rate / channels
            static FILE *raw;
            if (!raw) raw = fopen(ENV("NX_AUDOUT_RAW"), "wb");
            if (raw) fwrite(G2H(data), 1, size, raw);
        }
        if (a->stream) {
            apply_gain(a->stream);
            if (data) front_audio_put(a->stream, G2H(data), (int)size);
            while (front_audio_queued(a->stream) > target && !a->quit) { struct timespec ts = {0, 1000000}; nanosleep(&ts, NULL); }
        } else {
            uint64_t ns = frames * 1000000000ull / (a->rate ? a->rate : 48000);
            struct timespec ts = {(time_t)(ns / 1000000000ull), (long)(ns % 1000000000ull)};
            nanosleep(&ts, NULL);
        }
        if (a->wav && data) { fwrite(G2H(data), 1, size, a->wav); a->wav_bytes += (uint32_t)size; }
        pthread_mutex_lock(&a->lock);
        if (a->queued && a->tags[0] == tag) {
            if (a->released_n < 64) a->released[a->released_n++] = a->tags[0];
            memmove(a->tags, a->tags + 1, (a->queued - 1) * 8);
            memmove(a->sizes, a->sizes + 1, (a->queued - 1) * 8);
            memmove(a->datas, a->datas + 1, (a->queued - 1) * 8);
            a->queued--;
            a->played += frames;
        }
        pthread_mutex_unlock(&a->lock);
        os_mutex_lock(&g_klock);
        kernel_signal(a->event);
        os_mutex_unlock(&g_klock);
    }
    return NULL;
}

static void audio_out(Service *s, IpcReq *req, IpcResp *resp) {
    AudioOut *a = s->state;
    if (getenv("NX_AUDIO_LOG") && req->cmd != 3 && req->cmd != 7) {
        IpcBuf *ob = out_buf(req, 0);
        LOG("[audout] cmd %u out %llx/%llx\n", req->cmd, ob ? (unsigned long long)ob->addr : 0ull,
            ob ? (unsigned long long)ob->size : 0ull);
    }
    switch (req->cmd) {
    case 0: OUT(uint32_t, 0) = a->state; resp_size(resp, 4); break;   // GetAudioOutState
    case 1: a->state = 0; break;                                      // Start
    case 2: a->state = 1; break;                                      // Stop
    case 3: case 7: {  // AppendAudioOutBuffer(tag) <- AudioOutBuffer {next, samples, capacity, size, offset}
        IpcBuf *b = in_buf(req, 0);
        uint64_t tag = IN(uint64_t, 0);
        uint64_t size = b && b->size >= 0x28 ? ((uint64_t *)G2H(b->addr))[3] : 0;
        if (getenv("NX_AUDIO_LOG") && b)
            LOG("[audout] append tag %llx buf %llx size %llx: %llx %llx %llx %llx %llx\n", (unsigned long long)tag,
                (unsigned long long)b->addr, (unsigned long long)b->size, ((unsigned long long *)G2H(b->addr))[0],
                ((unsigned long long *)G2H(b->addr))[1], ((unsigned long long *)G2H(b->addr))[2],
                ((unsigned long long *)G2H(b->addr))[3], ((unsigned long long *)G2H(b->addr))[4]);
        pthread_mutex_lock(&a->lock);
        // AudioOutBuffer {next, samples, capacity, size, offset}
        uint64_t data = b && b->size >= 0x28 ? ((uint64_t *)G2H(b->addr))[1] + ((uint64_t *)G2H(b->addr))[4] : 0;
        if (a->queued < 64) {
            a->tags[a->queued] = tag;
            a->sizes[a->queued] = size ? size : 4096;
            a->datas[a->queued] = size ? data : 0;
            a->queued++;
        }
        pthread_mutex_unlock(&a->lock);
        break;
    }
    case 4: resp->copy_handles[resp->ncopy++] = a->ev_r; break;  // RegisterBufferEvent
    case 5: case 8: {  // GetReleasedAudioOutBuffers -> tags
        IpcBuf *b = out_buf(req, 0);
        pthread_mutex_lock(&a->lock);
        int n = a->released_n;
        int max = b ? (int)(b->size / 8) : 0;
        if (n > max) n = max;
        if (b && b->size) memset(G2H(b->addr), 0, b->size);  // SDK reads entry 0 even when n == 0
        for (int i = 0; i < n; i++) ((uint64_t *)G2H(b->addr))[i] = a->released[i];
        if (getenv("NX_AUDIO_LOG") && n) LOG("[audout] released %d (first %llx)\n", n, (unsigned long long)a->released[0]);
        memmove(a->released, a->released + n, (a->released_n - n) * 8);
        a->released_n -= n;
        pthread_mutex_unlock(&a->lock);
        OUT(uint32_t, 0) = (uint32_t)n;
        resp_size(resp, 4);
        break;
    }
    case 6: OUT(uint8_t, 0) = 0; resp_size(resp, 1); break;
    case 9: OUT(uint32_t, 0) = (uint32_t)a->queued; resp_size(resp, 4); break;
    case 10: OUT(uint64_t, 0) = a->played; resp_size(resp, 8); break;
    case 11: OUT(uint8_t, 0) = 1; resp_size(resp, 1); break;
    case 12: break;
    case 13: OUT(float, 0) = 1.0f; resp_size(resp, 4); break;
    default: ipc_report_unhandled(s, req);
    }
}

// Switch 2's audio entry (nn::audio::CreateUserClientSessionByHipc): cmd 2 returns an object used exactly like
// audren:u (GetWorkBufferSize, OpenAudioRenderer with the Switch 1 parameter block), as eden-nx2 serves it
SERVICE("aud:u", aud_u) {
    if (req->cmd == 2) ipc_return_object(resp, service_new("aud:u#IAudioRendererManager", audren_u, NULL));
    else ipc_report_unhandled(s, req);
}

SERVICE("audout:u", audout_u) {
    (void)s;
    switch (req->cmd) {
    case 0: case 2: {  // ListAudioOuts
        IpcBuf *b = out_buf(req, 0);
        if (b && b->size >= 0x100) strcpy((char *)G2H(b->addr), "DeviceOut");
        OUT(uint32_t, 0) = 1;
        resp_size(resp, 4);
        break;
    }
    case 1: case 3: {  // OpenAudioOut(rate, channels, aruid, name) -> rate, channels, format, state + IAudioOut
        AudioOut *a = calloc(1, sizeof *a);
        a->rate = IN(uint32_t, 0) ? IN(uint32_t, 0) : 48000;
        a->channels = IN(uint16_t, 4) ? IN(uint16_t, 4) : 2;
        if (a->channels != 1 && a->channels != 2 && a->channels != 6) a->channels = 2;
        a->state = 1;
        pthread_mutex_init(&a->lock, NULL);
        a->event = kernel_create_event_pair(&a->ev_w, &a->ev_r);
        if (getenv("NX_AUDOUT_WAV")) a->wav = fopen(getenv("NX_AUDOUT_WAV"), "wb");
        if (!audio_off()) {
            a->stream = front_audio_open((int)a->rate, (int)a->channels, false);
            if (a->stream && getenv("NX_AUDIO_GAIN")) front_audio_set_gain(a->stream, (float)atof(getenv("NX_AUDIO_GAIN")));
        }
        pthread_create(&a->thread, NULL, audout_thread, a);
        audio_track(NULL, a);
        IpcBuf *b = out_buf(req, 0);
        if (b && b->size) strncpy((char *)G2H(b->addr), "DeviceOut", b->size);
        OUT(uint32_t, 0) = a->rate;
        OUT(uint32_t, 4) = a->channels;
        OUT(uint32_t, 8) = 2;  // PCM16
        OUT(uint32_t, 12) = 1; // stopped
        resp_size(resp, 16);
        Service *svc = service_new("IAudioOut", audio_out, a);
        svc->on_close = audout_close;
        ipc_return_object(resp, svc);
        LOG("[audout] opened %u Hz, %u ch\n", a->rate, a->channels);
        break;
    }
    default: ipc_report_unhandled(s, req);
    }
}
