// I3DL2 reverb (audren effect type 5): ApplyI3dl2ReverbEffect on the host, on the SDK's own state.
//
// Written from the game SDK's nn::audio::ApplyI3dl2ReverbEffect (FE3H sdk, AArch64; tools/annotate_asm.py), not
// from an emulator: the operations and their order are the SDK's, so results are bit-identical
// (audio64.c NX_FX_COMPARE checks it against the SDK function). Initialize / Update stay the SDK's (they run
// once per parameter change and use Nintendo's fixed-point math library): this file only reads the state they
// build.
//
// State (I3dl2ReverbState, 0x380 bytes): lowpass {state, a, b} at 0x0; the early-reflection delay line at 0x10;
// 20 early tap lengths at 0x40; early gain 0x90, late gain 0x94, early-to-late tap 0x98; four FDN delay lines at
// 0xa0, four decay lines (all-pass 1) at 0x160, four more (all-pass 2) at 0x220, the centre delay line at 0x2e8;
// per FDN line low-shelf coefficients c0 at 0x318, c1 at 0x328, c2 at 0x338 and its filter state at 0x348; dry
// gain 0x358. A delay line (0x30 bytes): float *buf, *end (= buf + max: max + 1 slots), u32 max, float *in, *out,
// u32 delay, float wet gain. Samples are floats in 1/65536 units of the int32 mix buffers.
#include "i3dl2_sdk.h"

#include <stddef.h>
#include <string.h>

#pragma STDC FP_CONTRACT OFF  // (the SDK multiplies and adds separately: no fused multiply-add)

typedef struct {
    float *buf, *end;
    uint32_t max, _pad;
    float *in, *out;
    uint32_t delay;
    float wet;
} Line;

typedef struct {
    float lp, lp_a, lp_b;
    uint32_t _pad0;
    Line early;
    int32_t taps[20];
    float early_gain, late_gain;
    int32_t early_to_late;
    uint32_t _pad1;
    Line fdn[4], ap1[4], ap2[4];
    uint8_t _pad2[8];
    Line center;
    float c0[4], c1[4], c2[4], shelf[4];
    float dry;
} State;

_Static_assert(offsetof(State, early) == 0x10, "early");
_Static_assert(offsetof(State, taps) == 0x40, "taps");
_Static_assert(offsetof(State, early_gain) == 0x90, "gains");
_Static_assert(offsetof(State, early_to_late) == 0x98, "e2l");
_Static_assert(offsetof(State, fdn) == 0xa0, "fdn");
_Static_assert(offsetof(State, ap1) == 0x160, "ap1");
_Static_assert(offsetof(State, ap2) == 0x220, "ap2");
_Static_assert(offsetof(State, center) == 0x2e8, "center");
_Static_assert(offsetof(State, c0) == 0x318, "coefficients");
_Static_assert(offsetof(State, shelf) == 0x348, "shelf");
_Static_assert(offsetof(State, dry) == 0x358, "dry");
_Static_assert(sizeof(Line) == 0x30, "line");

// the SDK's rodata: tap gains, and the output channel of each tap for 2, 4 and 6 channels
static const float TapGain[20] = {
    0.6709579825401306f, 0.610273003578186f, 1.0f, 0.35680100321769714f, 0.6836069822311401f,
    0.6597809791564941f, 0.5193910002708435f, 0.2471199929714203f, 0.4594520032405853f, 0.4502139985561371f,
    0.641963005065918f, 0.5487899780273438f, 0.929252028465271f, 0.3827039897441864f, 0.7286720275878906f,
    0.6979420185089111f, 0.546396017074585f, 0.2456279993057251f, 0.45213600993156433f, 0.44042399525642395f,
};
static const uint8_t Tap2[20] = {0, 0, 0, 1, 1, 1, 1, 0, 0, 0, 1, 1, 1, 0, 0, 0, 0, 1, 1, 1};
static const uint8_t Tap4[20] = {0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 1, 1, 1, 0, 0, 0, 0, 3, 3, 3};
static const uint8_t Tap6[20] = {4, 0, 0, 1, 1, 1, 1, 2, 2, 2, 1, 1, 1, 0, 0, 0, 0, 3, 3, 3};

static const float InScale = 1.52587890625e-05f, OutScale = 65536.0f;

static inline float tap(const Line *l, int32_t idx) {
    const float *p = l->in - (idx + 1);
    if (p < l->buf) p += l->max + 1;
    return *p;
}

static inline void wrap(Line *l) {
    if (l->in > l->end) l->in = l->buf;
    if (l->out > l->end) l->out = l->buf;
}

static inline void push(Line *l, float v) {  // write, both pointers forward (the early and FDN lines)
    *l->in++ = v;
    l->out++;
    wrap(l);
}

static inline float tick(Line *l, float v) {  // write, then read the output (the centre line)
    *l->in++ = v;
    float r = *l->out++;
    wrap(l);
    return r;
}

// one all-pass stage (both decay lines), then into the FDN line (nn::audio::Axfx2AllPassTick)
static inline float allpass(Line *a, Line *b, Line *fdn, float m) {
    float wet = a->wet;
    float mixed = m - wet * *a->out;
    *a->in++ = mixed;
    float rd = *a->out++;
    wrap(a);
    float o = wet * mixed + rd;
    wet = b->wet;
    mixed = o - wet * *b->out;
    *b->in++ = mixed;
    rd = *b->out++;
    wrap(b);
    o = wet * mixed + rd;
    push(fdn, o);
    return o;
}

static inline int32_t to_out(float v) {
    v = v * OutScale;
    if (v != v) return 0;  // (FCVTZS of NaN)
    v = v < -8388608.0f ? -8388608.0f : v;
    v = v > 8388607.0f ? 8388607.0f : v;
    return (int32_t)v;
}

// the part every channel layout shares: lowpass into the early line, FDN shelf filters, the four all-pass
// stages; ap[] gets their outputs
static inline void late_part(State *s, float in_f, float e2l, float ap[4]) {
    s->lp = in_f * s->lp_b + s->lp * s->lp_a;
    push(&s->early, s->lp);
    float f[4];
    for (int d = 0; d < 4; d++) {
        float r = *s->fdn[d].out;
        f[d] = r * s->c0[d] + s->shelf[d];
        s->shelf[d] = r * s->c1[d] + f[d] * s->c2[d];
    }
    float mix[4] = {f[1] + f[2], -f[0] - f[3], f[0] - f[3], f[1] - f[2]};
    float late = e2l * s->late_gain;
    for (int d = 0; d < 4; d++) ap[d] = allpass(&s->ap1[d], &s->ap2[d], &s->fdn[d], mix[d] + late);
}

void nx_i3dl2_sdk_apply(void *state, uint16_t channels, int enabled, const int32_t *const *in, int32_t *const *out,
                        uint32_t n) {
    State *s = state;
    if (!enabled || !(channels == 1 || channels == 2 || channels == 4 || channels == 6)) {
        for (uint32_t c = 0; c < channels; c++)  // (bypass; 0 channels: nothing)
            if (in[c] != out[c]) memmove(out[c], in[c], n * sizeof(int32_t));
        return;
    }
    const float dry = s->dry;
    for (uint32_t i = 0; i < n; i++) {
        float e2l = tap(&s->early, s->early_to_late);
        float ap[4];
        if (channels == 1) {
            float in_f = (float)in[0][i] * InScale, acc = 0.0f;
            for (int k = 0; k < 20; k++) acc = acc + tap(&s->early, s->taps[k]) * TapGain[k];
            acc = acc * s->early_gain;
            late_part(s, in_f, e2l, ap);
            float v = acc + ap[0] + ap[1];
            out[0][i] = to_out(dry * ((float)in[0][i] * InScale) + v);
            continue;
        }
        int32_t sum = 0;
        for (uint32_t c = 0; c < channels; c++) sum = (int32_t)((uint32_t)sum + (uint32_t)in[c][i]);
        float in_f = (float)sum * InScale;
        float e[6] = {0};
        const uint8_t *tab = channels == 2 ? Tap2 : channels == 4 ? Tap4 : Tap6;
        for (int k = 0; k < 20; k++) {
            float t = tap(&s->early, s->taps[k]) * TapGain[k];
            e[tab[k]] = t + e[tab[k]];
            if (channels == 6) e[5] = t + e[5];  // (every tap also feeds channel 5)
        }
        for (uint32_t c = 0; c < channels; c++) e[c] = s->early_gain * e[c];
        late_part(s, in_f, e2l, ap);
        float part[6];
        if (channels == 6) {
            float ctr = tick(&s->center, (ap[2] - ap[3]) * 0.5f);
            part[0] = e[0] + ap[0], part[1] = e[1] + ap[1], part[2] = e[2] + ap[2];
            part[3] = e[3] + ap[3], part[4] = e[4] + ctr, part[5] = e[5] + ap[3];
        } else {
            for (uint32_t c = 0; c < channels; c++) part[c] = e[c] + ap[c];
        }
        for (uint32_t c = 0; c < channels; c++)  // (in order: an output may be the next channel's input)
            out[c][i] = to_out(part[c] + dry * ((float)in[c][i] * InScale));
    }
}
