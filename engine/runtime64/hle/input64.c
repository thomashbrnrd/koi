// Controller input: the front end's sources (front.h input_set: keyboard, gamepad, on-screen pad) -> nn::hid Npad
// state, in the layout of LAS's runtime/hle/input.c. The bindings are the front end's (front/sdl: keyboard and SDL
// gamepads; front/ios: GameController pads and the on-screen pad).
// We report docked mode with FullKey controllers: player 1 (No1) always, players 2 to 4 while their gamepad is
// connected (NX_PLAYER2=keys: the keyboard is player 2 instead, the gamepad stays player 1). The game asks the hid
// library for the style set and the state history, both answered here (the SDK's shared-memory readers are bypassed).
// NX_INPUT="frame:BUTTON:frames,..." holds buttons from a script (frame = present count; BUTTON as LAS:
// A B X Y L R ZL ZR PLUS MINUS LEFT UP RIGHT DOWN LSTICK RSTICK, STICK_UP/DOWN/LEFT/RIGHT, RSTICK_*).
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "../front.h"
#include "../rt64.h"

enum { BTN_COUNT = NX_BTN_COUNT };

// The touch screen: where the front end's pointer or finger is, on the game image's place in the drawable, scaled to
// the 1280x720 panel. Captain Toad's touch blocks (wheels, sliding platforms) need it. Desktop: the mouse's left
// button (front/sdl); iOS: a finger off the on-screen pad (front/ios).
float g_present_rect[4];  // (nvn/*/device.*, each present) x, y, w, h of the game image in drawable pixels
float g_present_crop[4] = {0, 0, 1, 1};  // (the same) the part of the presented texture shown there: uv origin, size
static _Atomic int32_t touch_x = -1, touch_y = -1;  // panel coordinates while touched, else -1
void input_touch(bool down, float px, float py) {
    const float *r = g_present_rect;
    if (!down || r[2] <= 0 || r[3] <= 0 || px < r[0] || py < r[1] || px >= r[0] + r[2] || py >= r[1] + r[3]) {
        touch_x = touch_y = -1;
        return;
    }
    touch_x = (int32_t)((px - r[0]) * 1280.0f / r[2]);
    touch_y = (int32_t)((py - r[1]) * 720.0f / r[3]);
}

// Each source's state as the front end last set it (keyboard, gamepads, on-screen pad): summed into the
// controller of the player it belongs to (source_player)
static _Atomic uint64_t src_buttons[NX_SRC_COUNT];
static _Atomic int32_t src_lx[NX_SRC_COUNT], src_ly[NX_SRC_COUNT], src_rx[NX_SRC_COUNT], src_ry[NX_SRC_COUNT];
void input_set(int source, uint64_t buttons, int32_t lx, int32_t ly, int32_t rx, int32_t ry) {
    if (source < 0 || source >= NX_SRC_COUNT) return;
    src_buttons[source] = buttons;
    src_lx[source] = lx, src_ly[source] = ly, src_rx[source] = rx, src_ry[source] = ry;
}

static bool keys_are_p2(void) {
    static int v = -1;
    if (v < 0) {
        v = ENV("NX_PLAYER2") && !strcmp(ENV("NX_PLAYER2"), "keys");
        if (v) LOG("[input] NX_PLAYER2=keys: the keyboard is player 2\n");
    }
    return v;
}
static int source_player(int src) { return src >= NX_SRC_PAD2 ? src - NX_SRC_PAD2 + 1 : src == NX_SRC_KEYS && keys_are_p2(); }

static _Atomic bool pads[4];
void input_pad_connected(int player, bool connected) {
    pads[player] = connected;
    LOG("[input] player %d %s\n", player + 1, connected ? "connected" : "disconnected");
}
static bool connected(uint32_t id) { return id == 0 || (id < 4 && pads[id]) || (id == 1 && keys_are_p2()); }
int input_players(void) { return 1 + connected(1) + connected(2) + connected(3); }  // (hid64.c: the controller applet's answer)

void input_hotkey(int which) {
    if (which == NX_HOTKEY_DEBUG_FRAME) {
        extern volatile int g_debug_frame_request;  // (nvn/*/device.*) the next frame's passes -> build/pass_*.png
        g_debug_frame_request = 1;
        void input_record_mark(const char *what);
        input_record_mark("F9");
    } else if (which == NX_HOTKEY_SNAPSHOT) {
        if (feedback_resume()) return;  // (paused after the last one: this press goes on)
        extern volatile int g_feedback_request;  // (feedback.c) a problem snapshot at the next frame
        g_feedback_request = 1;
    } else if (which == NX_HOTKEY_FPS) {
        extern void fps_overlay_toggle(void);  // (nvn/fps_overlay.c)
        fps_overlay_toggle();
    }
}

void input_focus_lost(void) { touch_x = touch_y = -1; }
void input_note_pad(const char *name) { LOG("[input] gamepad: %s\n", name); }

// NX_REPLAY_UNTIL=<frame> (nx.py play --replay): until that frame the recording plays (NX_INPUT) and the player's
// keyboard, mouse, touches and pads do nothing - a stray press or a drifting stick would take the replay elsewhere.
// The hotkeys (F9 / F10 / F11, the pad's snapshot buttons) still work: the front end asks before passing anything else on.
// From that frame on, the input is the player's.
bool input_replay_blocks_user(void) {
    static long until = -1;
    static bool handed;
    if (until < 0) until = ENV("NX_REPLAY_UNTIL") ? atol(ENV("NX_REPLAY_UNTIL")) : 0;
    if (!until || handed) return false;
    extern uint64_t renderer_present_count(void);
    if ((long)renderer_present_count() >= until) {
        handed = true;
        LOG("[replay] frame %ld reached: the input is the player's\n", until);
        return false;
    }
    return true;
}

// ---- scripted input (NX_INPUT), evaluated against the present count
// Two kinds of event: presses "frame:NAME:frames" (hand-written scripts: buttons, sticks pushed all the way) and
// the recorder's states "frame:S:<buttons hex>:<lx>:<ly>:<rx>:<ry>:<touch x>:<touch y>" - the whole pad, analog
// values as they were (to 1/128 of the range), and the touch screen (-1: not touched), from that frame until the next
// state. "frame:S:-" ends them: from there the input is the player's again (nx.py play --replay cuts the recording
// there).
typedef struct { uint64_t frame, b; int32_t lx, ly, rx, ry, tx, ty; bool end; } RecState;
static RecState *rstates;
static int nrstates;
static void script_states_parse(const char *spec) {
    size_t cap = 1;
    for (const char *p = spec; *p; p++) cap += *p == ',';
    rstates = calloc(cap, sizeof *rstates);
    for (const char *p = spec; *p;) {
        RecState r = {0};  // (end: an ordinary state's was left as whatever the stack held - every state an end, the
                           // replay doing nothing - depending on the build)
        unsigned long long f, b;
        int end = 0;
        if (sscanf(p, "%llu:S:%llx:%d:%d:%d:%d:%d:%d", &f, &b, &r.lx, &r.ly, &r.rx, &r.ry, &r.tx, &r.ty) == 8 ||
            (sscanf(p, "%llu:S:-%n", &f, &end) == 1 && end)) {
            if (end) r = (RecState){.end = true};
            r.frame = f, r.b = end ? 0 : b;
            if (!nrstates || rstates[nrstates - 1].frame <= f) rstates[nrstates++] = r;
        }
        const char *c = strchr(p, ',');
        if (!c) break;
        p = c + 1;
    }
    if (nrstates) LOG("[input] script: %d recorded pad states\n", nrstates);
}
static const RecState *script_state_at(uint64_t frame) {  // the last state at or before frame (frames only grow)
    static int i;
    if (!nrstates || frame < rstates[0].frame) return NULL;
    if (i >= nrstates || rstates[i].frame > frame) i = 0;
    while (i + 1 < nrstates && rstates[i + 1].frame <= frame) i++;
    return rstates[i].end ? NULL : &rstates[i];
}
static bool script_touch(int32_t *x, int32_t *y) {
    if (!ENV("NX_INPUT")) return false;
    extern uint64_t renderer_present_count(void);
    const RecState *rs = script_state_at(renderer_present_count());
    if (!rs) return false;
    *x = rs->tx, *y = rs->ty;
    return true;
}

static void script_state(uint64_t *b, int32_t *lx, int32_t *ly, int32_t *rx, int32_t *ry) {
    const char *spec = ENV("NX_INPUT");
    if (!spec) return;
    extern uint64_t renderer_present_count(void);
    uint64_t frame = renderer_present_count();
    static const char *const names[BTN_COUNT] = {"A", "B", "X", "Y", "LSTICK", "RSTICK", "L", "R", "ZL", "ZR",
                                                 "PLUS", "MINUS", "LEFT", "UP", "RIGHT", "DOWN"};
    // parsed once (scripts run to tens of KB: a fixed buffer used to drop everything past its first 4 KB)
    typedef struct { uint64_t start, len; char name[16]; } Ev;
    static Ev *ev;
    static int nev = -1;
    if (nev < 0) {
        script_states_parse(spec);
        char *buf = strdup(spec), *save = NULL;
        size_t cap = 1;
        for (const char *p = spec; *p; p++) cap += *p == ',';
        ev = calloc(cap, sizeof *ev);
        nev = 0;
        for (char *tok = strtok_r(buf, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
            unsigned long long start = 0, len = 10;
            char name[32] = "";
            if (tok[strspn(tok, "0123456789")] == ':' && !strncmp(tok + strspn(tok, "0123456789"), ":S:", 3)) continue;  // (states)
            if (sscanf(tok, "%llu:%31[A-Z_]:%llu", &start, name, &len) < 2) continue;
            ev[nev] = (Ev){start, len, ""};
            snprintf(ev[nev].name, sizeof ev[nev].name, "%s", name);
            nev++;
        }
        free(buf);
        LOG("[input] script: %d events\n", nev);
    }
    const RecState *rs = script_state_at(frame);
    if (ENV("NX_LOG_SCRIPT")) {  // (debug) what the recording gives each poll
        static int n;
        if (n++ < 400)
            LOG("[input] script frame %llu: %s %llx (state %lld; %d states from %lld, end %d)\n", (unsigned long long)frame,
                rs ? "buttons" : "no state", rs ? (unsigned long long)rs->b : 0ull, rs ? (long long)rs->frame : -1ll, nrstates,
                nrstates ? (long long)rstates[0].frame : -1ll, nrstates ? rstates[0].end : -1);
    }
    if (rs) {
        *b |= rs->b;
        *lx = rs->lx, *ly = rs->ly, *rx = rs->rx, *ry = rs->ry;
    }
    for (int e = 0; e < nev; e++) {
        if (frame < ev[e].start || frame >= ev[e].start + ev[e].len) continue;
        const char *name = ev[e].name;
        if (!strcmp(name, "STICK_UP")) *ly = 32767;
        else if (!strcmp(name, "STICK_DOWN")) *ly = -32767;
        else if (!strcmp(name, "STICK_LEFT")) *lx = -32767;
        else if (!strcmp(name, "STICK_RIGHT")) *lx = 32767;
        else if (!strcmp(name, "RSTICK_UP")) *ry = 32767;
        else if (!strcmp(name, "RSTICK_DOWN")) *ry = -32767;
        else if (!strcmp(name, "RSTICK_LEFT")) *rx = -32767;
        else if (!strcmp(name, "RSTICK_RIGHT")) *rx = 32767;
        for (int i = 0; i < BTN_COUNT; i++)
            if (!strcmp(name, names[i])) *b |= 1ull << i;
    }
}

static int32_t clamp_axis(int32_t v) { return v > 32767 ? 32767 : v < -32767 ? -32767 : v; }

// NX_INPUT_RECORD=<file>: the player's input as a NX_INPUT script (a state token each time the pad or the touch
// screen changes, see script_states_parse), so a manual run to a scene replays unattended. F9 presses go in as "#F9:<frame>," (skipped
// by the script parser): the frames to give NX_DEBUG_FRAME on replay; F10 snapshots (feedback.c) as "#F10:<frame>,".
static FILE *rec_file(void) {
    static FILE *f;
    static int init;
    if (!init) {
        init = 1;
        const char *path = ENV("NX_INPUT_RECORD");
        if (path && (f = fopen(path, "w"))) LOG("[input] recording to %s\n", path);
    }
    return f;
}
static int32_t rec_axis(int32_t v) { return v / 256 * 256; }  // (1/128 of the range: drops the stick's noise)
static void record_state(uint64_t b, int32_t lx, int32_t ly, int32_t rx, int32_t ry) {  // user input only
    FILE *f = rec_file();
    if (!f) return;
    extern uint64_t renderer_present_count(void);
    RecState r = {renderer_present_count(), b, rec_axis(lx), rec_axis(ly), rec_axis(rx), rec_axis(ry), touch_x, touch_y};
    static RecState last = {.tx = -1, .ty = -1};
    if (r.b == last.b && r.lx == last.lx && r.ly == last.ly && r.rx == last.rx && r.ry == last.ry && r.tx == last.tx &&
        r.ty == last.ty)
        return;
    last = r;
    fprintf(f, "%llu:S:%llx:%d:%d:%d:%d:%d:%d,", (unsigned long long)r.frame, (unsigned long long)r.b, r.lx, r.ly, r.rx,
            r.ry, r.tx, r.ty);
    fflush(f);
}
void input_record_mark(const char *what) {
    FILE *f = rec_file();
    if (!f) return;
    extern uint64_t renderer_present_count(void);
    fprintf(f, "#%s:%llu,", what, (unsigned long long)renderer_present_count());
    fflush(f);
}

static uint32_t npad_style(void);  // (below: the style GetNpadStyleSet reports)

// NpadFullKeyState / NpadHandheldState / NpadJoy*State (0x28 bytes, the same in the 32-bit ABI):
// {int64 samplingNumber, u64 buttons, AnalogStickState L {x, y}, R {x, y}, u32 attributes}
// style: the state type asked for (1 FullKey, 2 Handheld, 4 JoyDual, 8 JoyLeft, 0x10 JoyRight). Only the style the
// controller is connected as (npad_style) has input, as on the console - once the game has asked for that one: a
// game polling every style of No1 (chickenrun, Unreal) saw each press once per style (a menu moved two items).
static _Atomic bool read_own_style;
static void fill_state(uint64_t s, uint32_t id, int64_t sampling, uint32_t style) {
    uint8_t *p = (uint8_t *)G2H(s);
    memset(p, 0, 0x28);
    *(int64_t *)p = sampling;
    int player = (int)id;  // docked, FullKey: No1, and No2 to No4 when they are there
    if (!connected(id)) return;
    if (style == npad_style()) read_own_style = true;
    else if (read_own_style) return;
    uint64_t b = 0;
    int32_t lx = 0, ly = 0, rx = 0, ry = 0;
    for (int i = 0; i < NX_SRC_COUNT; i++) {
        if (source_player(i) != player) continue;
        b |= src_buttons[i];
        lx += src_lx[i], ly += src_ly[i], rx += src_rx[i], ry += src_ry[i];
    }
    if (player == 0) {  // (recordings and scripts are player 1's)
        if (ENV("NX_INPUT_RECORD")) record_state(b, clamp_axis(lx), clamp_axis(ly), clamp_axis(rx), clamp_axis(ry));
        script_state(&b, &lx, &ly, &rx, &ry);
        extern void ctl_pad_merge(uint64_t *, int32_t *, int32_t *, int32_t *, int32_t *);  // (ctl64.c: nx.py ctl)
        ctl_pad_merge(&b, &lx, &ly, &rx, &ry);
    }
    lx = clamp_axis(lx), ly = clamp_axis(ly), rx = clamp_axis(rx), ry = clamp_axis(ry);
    // A single right Joy-Con (the style a game that takes only single Joy-Cons gets) has its one stick on R: the
    // gamepad's left stick (keyboard WASD) drives it, the right one is left out (a stick of its own the Joy-Con
    // doesn't have - and a clone DS4's idle right stick moved Super Mario Party's menus by itself). Held sideways
    // (hold type 1) the system reports it
    // as it is and the game turns it (Super Mario Party's own remap: its A is the Joy-Con's X, B its A, X its Y, Y its
    // B, SL / SR its L / R; stick x = R.y, y = -R.x), so the gamepad's buttons go in turned the other way.
    extern uint32_t g_hid_hold_type;
    uint32_t attr = 1;  // IsConnected
    if (npad_style() == 0x10) {
        attr |= 1u << 4;  // IsRightConnected
        rx = lx, ry = ly;
        lx = ly = 0;
        if (g_hid_hold_type == 1) {
            uint64_t f = b;
            b &= ~(0xFull | 1ull << 6 | 1ull << 7 | 1ull << 8 | 0xFFull << 16);  // (R goes to SR below, not on as R as well)
            b |= (f & 1) << 2 | (f >> 1 & 1) | (f >> 2 & 1) << 3 | (f >> 3 & 1) << 1;  // A->X, B->A, X->Y, Y->B
            b |= (f >> 6 & 1) << 26 | ((f >> 8 | f >> 7) & 1) << 27;                   // L->SL, ZL or R->SR (a pad's L1+R1 is SL+SR)
            int32_t ux = rx, uy = ry;
            rx = -uy, ry = ux;
        }
    }
    // the sticks' directions are buttons too (bits 16-23)
    if (lx < -16000) b |= 1ull << 16;
    if (ly > 16000) b |= 1ull << 17;
    if (lx > 16000) b |= 1ull << 18;
    if (ly < -16000) b |= 1ull << 19;
    if (rx < -16000) b |= 1ull << 20;
    if (ry > 16000) b |= 1ull << 21;
    if (rx > 16000) b |= 1ull << 22;
    if (ry < -16000) b |= 1ull << 23;
    static uint64_t last_b[4];
    if (b != last_b[player] && ENV("NX_INPUT_TRACE"))
        LOG("[input] P%d buttons %#llx stick %d,%d\n", player + 1, (unsigned long long)b, lx, ly);
    last_b[player] = b;
    *(uint64_t *)(p + 8) = b;
    *(int32_t *)(p + 16) = lx;
    *(int32_t *)(p + 20) = ly;
    *(int32_t *)(p + 24) = rx;
    *(int32_t *)(p + 28) = ry;
    *(uint32_t *)(p + 32) = attr;
}

// GetNpadStates(State *out, int count, const NpadIdType &id) -> int: newest first. Each call is one new sample
// (the game polls once per frame), so only the newest is returned.
static _Atomic int64_t sampling;
static void get_states(Cpu *c, uint32_t style) {
    uint64_t out = c->x[0];
    uint32_t id = LD32(c->x[2]);
    int count = (int32_t)c->x[1];
    static int nlog;
    if (nlog < 4) { nlog++; LOG("[input] GetNpadStates id %#x count %d\n", id, count); }
    if (count <= 0 || !out) { c->x[0] = 0; return; }
    fill_state(out, id, ++sampling, style);
    c->x[0] = 1;
}
HLE_FUNC("_ZN2nn3hid13GetNpadStatesEPNS0_16NpadFullKeyStateEiRKj", hid_states_fullkey) { get_states(c, 1); }
HLE_FUNC("_ZN2nn3hid13GetNpadStatesEPNS0_16NpadJoyDualStateEiRKj", hid_states_dual) { get_states(c, 4); }
HLE_FUNC("_ZN2nn3hid13GetNpadStatesEPNS0_16NpadJoyLeftStateEiRKj", hid_states_left) { get_states(c, 8); }
HLE_FUNC("_ZN2nn3hid13GetNpadStatesEPNS0_17NpadHandheldStateEiRKj", hid_states_handheld) { get_states(c, 2); }
HLE_FUNC("_ZN2nn3hid13GetNpadStatesEPNS0_17NpadJoyRightStateEiRKj", hid_states_right) { get_states(c, 0x10); }

// GetNpadState(State *out, const NpadIdType &id): the newest sample only (Fire Emblem: Three Houses polls this way)
static void get_state(Cpu *c, uint32_t style) {
    uint64_t out = c->x[0];
    uint32_t id = LD32(c->x[1]);
    static int nlog;
    if (nlog < 4) { nlog++; LOG("[input] GetNpadState id %#x\n", id); }
    if (out) fill_state(out, id, ++sampling, style);
}
HLE_FUNC("_ZN2nn3hid12GetNpadStateEPNS0_16NpadFullKeyStateERKj", hid_state_fullkey) { get_state(c, 1); }
HLE_FUNC("_ZN2nn3hid12GetNpadStateEPNS0_16NpadJoyDualStateERKj", hid_state_dual) { get_state(c, 4); }
HLE_FUNC("_ZN2nn3hid12GetNpadStateEPNS0_16NpadJoyLeftStateERKj", hid_state_left) { get_state(c, 8); }
HLE_FUNC("_ZN2nn3hid12GetNpadStateEPNS0_17NpadHandheldStateERKj", hid_state_handheld) { get_state(c, 2); }
HLE_FUNC("_ZN2nn3hid12GetNpadStateEPNS0_17NpadJoyRightStateERKj", hid_state_right) { get_state(c, 0x10); }

// GetNpadStyleSet(const NpadIdType &id) -> NpadStyleSet (a 4-byte struct: w0) for No1, and No2 to No4 while
// connected; nothing for the others. FullKey, unless the game doesn't take it (SetSupportedNpadStyleSet,
// hidmore64.c): then the first of JoyDual, JoyRight, JoyLeft it does - Super Mario Party takes single Joy-Cons only,
// and keeps asking for controllers while the one connected is a style it can't use. (The state layout is the same
// for every style: get_states fills each.)
extern uint32_t g_hid_supported_styles;
static uint32_t npad_style(void) {
    uint32_t s = g_hid_supported_styles;
    if (!s || (s & 1)) return 1;  // FullKey
    static const uint32_t pref[] = {4, 0x10, 8, 2};  // JoyDual, JoyRight, JoyLeft, Handheld
    for (int i = 0; i < 4; i++)
        if (s & pref[i]) return pref[i];
    return 1;
}
HLE_FUNC("_ZN2nn3hid15GetNpadStyleSetERKj", hid_style_set) {
    uint32_t id = LD32(c->x[0]);
    static int nlog;
    if (nlog < 8) { nlog++; LOG("[input] GetNpadStyleSet id %#x -> %#x\n", id, npad_style()); }
    c->x[0] = connected(id) ? npad_style() : 0;
}

// ---- vibration (the SDK's vibration node graph stays recompiled)
// handle: {u8 type, u8 player, u8 position, u8 reserved}; the SDK's own checks want them to look real
static uint32_t device_handle(uint32_t type, uint32_t id, uint32_t pos) { return type | (id & 0xFF) << 8 | pos << 16; }
HLE_FUNC("_ZN2nn3hid25InitializeVibrationDeviceERKNS0_21VibrationDeviceHandleE", hid_init_vibration) { (void)c; }
// VibrationValue: {float amplitudeLow, frequencyLow, amplitudeHigh, frequencyHigh}, one for each side of the controller.
// A gamepad has a low and a high motor instead: each takes the stronger side.
void input_vibrate(uint32_t handle, const float *v) {
    static float low[4][2], high[4][2];
    uint32_t player = handle >> 8 & 0xFF, side = handle >> 16 & 1;
    if (player > 3) return;
    low[player][side] = v[0], high[player][side] = v[2];
    front_rumble((int)player, fmaxf(low[player][0], low[player][1]), fmaxf(high[player][0], high[player][1]));
}
HLE_FUNC("_ZN2nn3hid18SendVibrationValueERKNS0_21VibrationDeviceHandleERKNS0_14VibrationValueE", hid_send_vibration) {
    input_vibrate(LD32(c->x[0]), (const float *)G2H(c->x[1]));
}
// GetVibrationDeviceHandles(Handle *out, int n, const NpadIdType &id, NpadStyleSet style) -> int
HLE_FUNC("_ZN2nn3hid25GetVibrationDeviceHandlesEPNS0_21VibrationDeviceHandleEiRKjNS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE",
         hid_vibration_handles) {
    uint64_t out = c->x[0];
    uint32_t id = LD32(c->x[2]);
    int n = (int32_t)c->x[1] < 2 ? (int32_t)c->x[1] : 2;
    for (int i = 0; i < n; i++) ST32(out + 4 * i, device_handle(3, id, (uint32_t)i));
    c->x[0] = (uint32_t)(n > 0 ? n : 0);
}

// ---- six-axis sensors: a controller lying still, face up (identity orientation)
// GetSixAxisSensorHandles(Handle *out, int n, const NpadIdType &id, NpadStyleSet style) -> int
HLE_FUNC("_ZN2nn3hid23GetSixAxisSensorHandlesEPNS0_19SixAxisSensorHandleEiRKjNS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE",
         hid_sixaxis_handles) {
    uint64_t out = c->x[0];
    uint32_t id = LD32(c->x[2]);
    if ((int32_t)c->x[1] < 1 || !out) { c->x[0] = 0; return; }
    ST32(out, device_handle(3, id, 0));
    c->x[0] = 1;
}
HLE_FUNC("_ZN2nn3hid18StartSixAxisSensorERKNS0_19SixAxisSensorHandleE", hid_sixaxis_start) { (void)c; }
HLE_FUNC("_ZN2nn3hid17StopSixAxisSensorERKNS0_19SixAxisSensorHandleE", hid_sixaxis_stop) { (void)c; }
HLE_FUNC("_ZN2nn3hid21IsSixAxisSensorAtRestERKNS0_19SixAxisSensorHandleE", hid_sixaxis_rest) { c->x[0] = 1; }
HLE_FUNC("_ZN2nn3hid25GetGyroscopeZeroDriftModeERKNS0_19SixAxisSensorHandleE", hid_gyro_drift_get) { c->x[0] = 1; }
HLE_FUNC("_ZN2nn3hid25SetGyroscopeZeroDriftModeERKNS0_19SixAxisSensorHandleERKNS0_22GyroscopeZeroDriftModeE",
         hid_gyro_drift_set) { (void)c; }
// GetSixAxisSensorStates(SixAxisSensorState *out, int count, const SixAxisSensorHandle &h) -> int
// SixAxisSensorState (0x60): {int64 deltaTime, int64 sampling, float3 accel, float3 angularVelocity, float3 angle,
//                             float3 direction[3], u32 attributes}
HLE_FUNC("_ZN2nn3hid22GetSixAxisSensorStatesEPNS0_18SixAxisSensorStateEiRKNS0_19SixAxisSensorHandleE", hid_sixaxis_states) {
    uint64_t out = c->x[0];
    static bool logged;
    if (!logged) { logged = true; LOG("[input] the game reads the six-axis sensor (motion: a controller lying still)\n"); }
    if ((int32_t)c->x[1] < 1 || !out) { c->x[0] = 0; return; }
    static _Atomic int64_t n;
    uint8_t *p = (uint8_t *)G2H(out);
    memset(p, 0, 0x60);
    *(int64_t *)p = 5000000;  // 5 ms
    *(int64_t *)(p + 8) = ++n;
    float *f = (float *)(p + 16);
    f[2] = -1.0f;                          // acceleration: gravity
    f[9 + 0] = f[9 + 4] = f[9 + 8] = 1.0f;  // direction: identity
    *(uint32_t *)(p + 0x54) = 1;            // IsConnected
    c->x[0] = 1;
}
// GetSixAxisSensorState(SixAxisSensorState *out, const SixAxisSensorHandle &h): one sample, as above
HLE_FUNC("_ZN2nn3hid21GetSixAxisSensorStateEPNS0_18SixAxisSensorStateERKNS0_19SixAxisSensorHandleE", hid_sixaxis_state) {
    uint64_t lr = c->x[30];
    c->x[2] = c->x[1];
    c->x[1] = 1;
    hid_sixaxis_states(c);
    c->x[30] = lr;
}

// GameCube controller state (NpadGcState: the full-key layout, then the analog triggers L / R as int32): Smash
HLE_FUNC("_ZN2nn3hid12GetNpadStateEPNS0_11NpadGcStateERKj", hid_state_gc) {
    uint64_t out = c->x[0];
    get_state(c, npad_style());  // (always the input, as before: GC is not a style npad_style reports)
    if (out) { ST32(out + 0x28, 0); ST32(out + 0x2c, 0); }
}

// ---- USB keyboard and mouse: none attached. The SDK's own readers take them from the hid shared memory, which
// the runtime doesn't provide: chickenrun (Unreal) read a key held / mouse motion there, and its menus moved down by
// themselves.
// KeyboardState (0x30): {int64 samplingNumber, u32 modifiers, u32 attributes, KeyboardKeySet keys (256 bits)}
// MouseState (0x28): {int64 samplingNumber, int32 x, y, deltaX, deltaY, wheelDeltaX, wheelDeltaY, u32 buttons,
//                     u32 attributes (bit 1 IsConnected: clear)}
HLE_FUNC("_ZN2nn3hid18InitializeKeyboardEv", hid_keyboard_init) { (void)c; }
HLE_FUNC("_ZN2nn3hid15InitializeMouseEv", hid_mouse_init) { (void)c; }
HLE_FUNC("_ZN2nn3hid16GetKeyboardStateEPNS0_13KeyboardStateE", hid_keyboard_state) {
    static _Atomic int64_t n;
    if (c->x[0]) { memset(G2H(c->x[0]), 0, 0x30); ST64(c->x[0], (uint64_t)++n); }
}
HLE_FUNC("_ZN2nn3hid13GetMouseStateEPNS0_10MouseStateE", hid_mouse_state) {
    static _Atomic int64_t n;
    if (c->x[0]) { memset(G2H(c->x[0]), 0, 0x28); ST64(c->x[0], (uint64_t)++n); }
}
// (states, count) -> how many written: one, as above (Pikmin 4 reads these; with InitializeMouse replaced, the SDK's
// own reader aborted on the uninitialized mouse - Result 202-61)
HLE_FUNC("_ZN2nn3hid14GetMouseStatesEPNS0_10MouseStateEi", hid_mouse_states) {
    static _Atomic int64_t n;
    if (!c->x[0] || (int32_t)c->x[1] < 1) { c->x[0] = 0; return; }
    memset(G2H(c->x[0]), 0, 0x28);
    ST64(c->x[0], (uint64_t)++n);
    c->x[0] = 1;
}

// ---- touch screen: none touched. TouchScreenState<N>: {int64 samplingNumber, int32 count, pad, TouchState[N]}
HLE_FUNC("_ZN2nn3hid21InitializeTouchScreenEv", hid_touch_init) { (void)c; }
// (every TouchScreenState<N> a game may use: with InitializeTouchScreen replaced, the SDK's own readers would
// assert on the uninitialized touch screen - Captain Toad reads <1>, Smash <16>)
// TouchState (0x28): {u64 deltaTime, u32 attributes (1 start, 2 end), u32 fingerId, u32 x, u32 y, u32 diameterX,
// u32 diameterY, s32 rotationAngle, u32 reserved}: the mouse's one finger (mouse_touch above)
static void touch_state(Cpu *c, int touches) {
    static _Atomic int64_t n;
    static bool logged, was_down;
    if (!logged) { logged = true; LOG("[input] the game reads the touch screen (TouchScreenState<%d>): mouse left button = touch\n", touches); }
    uint64_t out = c->x[0];
    if (!out) return;
    uint8_t *p = (uint8_t *)G2H(out);
    memset(p, 0, 0x10 + (size_t)touches * 0x28);
    ST64(out, (uint64_t)++n);
    int32_t x = touch_x, y = touch_y;
    script_touch(&x, &y);  // (a replay: the recording's touches)
    bool down = x >= 0 && y >= 0 && touches > 0;
    if (down) {
        *(int32_t *)(p + 8) = 1;
        uint8_t *t = p + 0x10;
        *(uint32_t *)(t + 8) = was_down ? 0 : 1;  // attributes: start on the first sample
        *(uint32_t *)(t + 0x10) = (uint32_t)x;
        *(uint32_t *)(t + 0x14) = (uint32_t)y;
        *(uint32_t *)(t + 0x18) = *(uint32_t *)(t + 0x1c) = 15;  // a fingertip
    }
    was_down = down;
}
HLE_FUNC("_ZN2nn3hid19GetTouchScreenStateILm1EEEvPNS0_16TouchScreenStateIXT_EEE", hid_touch_state1) { touch_state(c, 1); }
HLE_FUNC("_ZN2nn3hid19GetTouchScreenStateILm2EEEvPNS0_16TouchScreenStateIXT_EEE", hid_touch_state2) { touch_state(c, 2); }
HLE_FUNC("_ZN2nn3hid19GetTouchScreenStateILm4EEEvPNS0_16TouchScreenStateIXT_EEE", hid_touch_state4) { touch_state(c, 4); }
HLE_FUNC("_ZN2nn3hid19GetTouchScreenStateILm5EEEvPNS0_16TouchScreenStateIXT_EEE", hid_touch_state5) { touch_state(c, 5); }
HLE_FUNC("_ZN2nn3hid19GetTouchScreenStateILm10EEEvPNS0_16TouchScreenStateIXT_EEE", hid_touch_state10) { touch_state(c, 10); }
HLE_FUNC("_ZN2nn3hid19GetTouchScreenStateILm16EEEvPNS0_16TouchScreenStateIXT_EEE", hid_touch_state16) { touch_state(c, 16); }
// int GetTouchScreenStates<N>(TouchScreenState<N> *out, int count): the newest sample only (Labo reads <16>)
static void touch_states(Cpu *c, int touches) {
    int count = (int)c->x[1];
    if (count > 0) touch_state(c, touches);
    c->x[0] = count > 0 ? 1 : 0;
}
HLE_FUNC("_ZN2nn3hid20GetTouchScreenStatesILm1EEEiPNS0_16TouchScreenStateIXT_EEEi", hid_touch_states1) { touch_states(c, 1); }
HLE_FUNC("_ZN2nn3hid20GetTouchScreenStatesILm2EEEiPNS0_16TouchScreenStateIXT_EEEi", hid_touch_states2) { touch_states(c, 2); }
HLE_FUNC("_ZN2nn3hid20GetTouchScreenStatesILm4EEEiPNS0_16TouchScreenStateIXT_EEEi", hid_touch_states4) { touch_states(c, 4); }
HLE_FUNC("_ZN2nn3hid20GetTouchScreenStatesILm5EEEiPNS0_16TouchScreenStateIXT_EEEi", hid_touch_states5) { touch_states(c, 5); }
HLE_FUNC("_ZN2nn3hid20GetTouchScreenStatesILm10EEEiPNS0_16TouchScreenStateIXT_EEEi", hid_touch_states10) { touch_states(c, 10); }
HLE_FUNC("_ZN2nn3hid20GetTouchScreenStatesILm16EEEiPNS0_16TouchScreenStateIXT_EEEi", hid_touch_states16) { touch_states(c, 16); }
