// The desktop front end on SDL3 (front.h): keyboard, mouse and gamepads into input_set / input_touch, audio streams,
// the window title, screenshots. The window itself: front_sdl_metal.m (macOS, Metal) or nvn/vulkan/device.c.
//   keyboard: WASD left stick, numpad 8/4/5/6 right stick, arrows d-pad, K/J/L/I = A/B/X/Y, Q/E = L/R,
//             1/3 = ZL/ZR, F/Keypad 0 = stick clicks, Enter / Backspace = Plus / Minus, F9 / F10 / F11 hotkeys,
//             Alt+Enter = fullscreen on / off
//   controller: by position (Switch A = east, B = south, X = north, Y = west), triggers = ZL/ZR; the first one is
//             player 1 (with the keyboard), a second one player 2
//   mouse: the left button held touches the screen where the cursor is; paused after F10, a click marks a wrong spot
//          (feedback.c) and Esc goes on
#include "front_sdl.h"

#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../nvn/las_compat.h"
#include "../../rt64.h"
#include "../../../hub/nxhost.h"

enum { PADB_LTRIGGER = SDL_GAMEPAD_BUTTON_COUNT, PADB_RTRIGGER };
static const int16_t bind_pad[NX_BTN_COUNT] = {
    SDL_GAMEPAD_BUTTON_EAST, SDL_GAMEPAD_BUTTON_SOUTH, SDL_GAMEPAD_BUTTON_NORTH, SDL_GAMEPAD_BUTTON_WEST,
    SDL_GAMEPAD_BUTTON_LEFT_STICK, SDL_GAMEPAD_BUTTON_RIGHT_STICK, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER,
    SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, PADB_LTRIGGER, PADB_RTRIGGER, SDL_GAMEPAD_BUTTON_START, SDL_GAMEPAD_BUTTON_BACK,
    SDL_GAMEPAD_BUTTON_DPAD_LEFT, SDL_GAMEPAD_BUTTON_DPAD_UP, SDL_GAMEPAD_BUTTON_DPAD_RIGHT, SDL_GAMEPAD_BUTTON_DPAD_DOWN};
static const int16_t bind_key[NX_BTN_COUNT] = {
    SDL_SCANCODE_K, SDL_SCANCODE_J, SDL_SCANCODE_L, SDL_SCANCODE_I, SDL_SCANCODE_F, SDL_SCANCODE_KP_0,
    SDL_SCANCODE_Q, SDL_SCANCODE_E, SDL_SCANCODE_1, SDL_SCANCODE_3, SDL_SCANCODE_RETURN, SDL_SCANCODE_BACKSPACE,
    SDL_SCANCODE_LEFT, SDL_SCANCODE_UP, SDL_SCANCODE_RIGHT, SDL_SCANCODE_DOWN};

static uint8_t keys_down[SDL_SCANCODE_COUNT];
static SDL_Gamepad *pads[4];   // by player
static SDL_Gamepad *spare[4];  // connected, without a place
static bool seating;           // (Koï's screen is up: the game gets no button)
static bool resting;           // (nor behind Koï's menu)

// the mouse in window points -> drawable pixels -> input_touch (paused after F10: feedback_mark, the game gets nothing)
static void mouse_touch(SDL_WindowID win, float x, float y, bool down, bool click) {
    SDL_Window *w = SDL_GetWindowFromID(win);
    int ww = 0, wh = 0, pw = 0, ph = 0;
    if (!w || !SDL_GetWindowSize(w, &ww, &wh) || !SDL_GetWindowSizeInPixels(w, &pw, &ph) || ww <= 0 || wh <= 0) return;
    if (feedback_holding()) {
        if (click) feedback_mark(x * pw / ww, y * ph / wh);
        return;
    }
    input_touch(down, x * pw / ww, y * ph / wh);
}

static void recompute_keyboard(void) {
    uint64_t b = 0;
    for (int i = 0; i < NX_BTN_COUNT; i++)
        if (keys_down[bind_key[i]]) b |= 1ull << i;
    input_set(NX_SRC_KEYS, b, (keys_down[SDL_SCANCODE_D] - keys_down[SDL_SCANCODE_A]) * 32767,
              (keys_down[SDL_SCANCODE_W] - keys_down[SDL_SCANCODE_S]) * 32767,
              (keys_down[SDL_SCANCODE_KP_6] - keys_down[SDL_SCANCODE_KP_4]) * 32767,
              (keys_down[SDL_SCANCODE_KP_8] - keys_down[SDL_SCANCODE_KP_5]) * 32767);
}

// A stick through a radial dead zone (10% of the range), the rest stretched back to the full range. The console's hid
// reports a centred stick as exactly 0; a pad read raw rests a little off (the clone DS4 under 1/128 of the range),
// and Captain Toad turns its hero towards any stick that isn't 0 - he faced right, as if walking, after each push.
static void stick_dead_zone(int32_t *x, int32_t *y) {
    const float dz = 3277.0f;
    float fx = (float)*x, fy = (float)*y, m = sqrtf(fx * fx + fy * fy);
    if (m <= dz) {
        *x = *y = 0;
        return;
    }
    float s = (m - dz) / (32767.0f - dz) * 32767.0f / m;
    *x = (int32_t)(fx * s), *y = (int32_t)(fy * s);
}

static void recompute_one(SDL_Gamepad *gp, int source) {
    uint32_t host = 0;
    if (gp) {
        for (int i = 0; i < SDL_GAMEPAD_BUTTON_COUNT; i++)
            if (SDL_GetGamepadButton(gp, (SDL_GamepadButton)i)) host |= 1u << i;
        if (SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > 16000) host |= 1u << PADB_LTRIGGER;
        if (SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) > 16000) host |= 1u << PADB_RTRIGGER;
    }
    uint64_t b = 0;
    for (int i = 0; i < NX_BTN_COUNT; i++)
        if (host >> bind_pad[i] & 1) b |= 1ull << i;
    int32_t lx = 0, ly = 0, rx = 0, ry = 0;
    if (gp) {
        lx = SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTX), ly = -SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTY);
        rx = SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_RIGHTX), ry = -SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_RIGHTY);
        stick_dead_zone(&lx, &ly);
        stick_dead_zone(&rx, &ry);
    }
    input_set(source, b, lx, ly, rx, ry);
}

static void recompute_pad(void) {
    for (int i = 0; i < 4; i++) recompute_one(seating || resting ? NULL : pads[i], i ? NX_SRC_PAD2 + i - 1 : NX_SRC_PAD);
}

// a gamepad plugged in: the first player's without one
static void open_pad(SDL_JoystickID id) {
    int slot = -1, room = -1;
    for (int i = 3; i >= 0; i--) {
        if (!pads[i]) slot = i;
        else if (SDL_GetGamepadID(pads[i]) == id) return;
        if (!spare[i]) room = i;
        else if (SDL_GetGamepadID(spare[i]) == id) return;
    }
    if (seating || slot < 0) {
        if (room >= 0) spare[room] = SDL_OpenGamepad(id);
        return;
    }
    pads[slot] = SDL_OpenGamepad(id);
    if (pads[slot]) {
        input_note_pad(SDL_GetGamepadName(pads[slot]));
        if (slot) input_pad_connected(slot, true);
    }
    recompute_pad();
}

// The pad's Home and Capture / Share buttons take F10's problem snapshot (the game gets neither: Home is the system's
// on a Switch, Capture its screenshot button). macOS may keep Home for itself (Launchpad / Game Center). Hosted by
// nxhub (host64.c) they are nxhub's (the HOME screen, quick resume): no snapshot (F10 still takes one).
extern NxHost *g_nxhost;
bool front_launched(void) {
    static int v = -1;
    if (v < 0) v = getenv("NX_LAUNCHER") != NULL;
    return v;
}
static bool pad_snapshot_button(const SDL_Event *e) {
    return !g_nxhost && !front_launched() && (e->gbutton.button == SDL_GAMEPAD_BUTTON_GUIDE || e->gbutton.button == SDL_GAMEPAD_BUTTON_MISC1);
}

static void seats_forget(SDL_Gamepad *gp);  // (below)
void input_handle_event(const SDL_Event *e) {
    // A hidden run (nx.py run / repro: the agent's, no player) takes no gamepad: a pad left plugged in fired snapshots
    // with its Home / Share and moved replays off course (repros captured frame 31 instead of the recording's 2051).
    static int hidden = -1;
    if (hidden < 0) hidden = getenv("NX_HIDDEN") && *getenv("NX_HIDDEN");
    if (hidden && (e->type == SDL_EVENT_GAMEPAD_ADDED || e->type == SDL_EVENT_GAMEPAD_REMOVED || e->type == SDL_EVENT_GAMEPAD_AXIS_MOTION ||
                   e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN || e->type == SDL_EVENT_GAMEPAD_BUTTON_UP))
        return;
    static bool scanned;  // pads already plugged in at startup
    if (hidden) scanned = true;
    if (!scanned) {
        scanned = true;
        int n = 0;
        SDL_JoystickID *ids = SDL_GetGamepads(&n);
        for (int i = 0; i < n; i++) open_pad(ids[i]);
        SDL_free(ids);
    }
    switch (e->type) {
    case SDL_EVENT_KEY_DOWN: case SDL_EVENT_KEY_UP:
        if (e->key.scancode == SDL_SCANCODE_RETURN && (e->key.mod & SDL_KMOD_ALT)) {  // Alt+Enter: fullscreen on / off
            SDL_Window *w = SDL_GetWindowFromID(e->key.windowID);  // (the game gets no Enter: it is Plus)
            if (w && e->type == SDL_EVENT_KEY_DOWN && !e->key.repeat)
                SDL_SetWindowFullscreen(w, !(SDL_GetWindowFlags(w) & SDL_WINDOW_FULLSCREEN));
            break;
        }
        if (e->key.scancode < SDL_SCANCODE_COUNT) keys_down[e->key.scancode] = e->type == SDL_EVENT_KEY_DOWN;
        if (e->type == SDL_EVENT_KEY_DOWN && e->key.scancode == SDL_SCANCODE_F9 && !e->key.repeat)
            input_hotkey(NX_HOTKEY_DEBUG_FRAME);
        if (e->type == SDL_EVENT_KEY_DOWN && e->key.scancode == SDL_SCANCODE_F10 && !e->key.repeat)
            input_hotkey(NX_HOTKEY_SNAPSHOT);
        if (e->type == SDL_EVENT_KEY_DOWN && e->key.scancode == SDL_SCANCODE_F11 && !e->key.repeat)
            input_hotkey(NX_HOTKEY_FPS);
        if (e->type == SDL_EVENT_KEY_DOWN && e->key.scancode == SDL_SCANCODE_ESCAPE && !e->key.repeat)
            feedback_resume();  // (paused after F10: go on)
        recompute_keyboard();
        break;
    case SDL_EVENT_WINDOW_FOCUS_LOST:  // (keys released elsewhere never come back up)
        memset(keys_down, 0, sizeof keys_down);
        recompute_keyboard();
        input_focus_lost();
        break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP:
        if (e->button.button == SDL_BUTTON_LEFT || (e->button.button == SDL_BUTTON_RIGHT && feedback_holding()))
            mouse_touch(e->button.windowID, e->button.x, e->button.y, e->type == SDL_EVENT_MOUSE_BUTTON_DOWN,
                        e->type == SDL_EVENT_MOUSE_BUTTON_DOWN);
        break;
    case SDL_EVENT_MOUSE_MOTION:
        if (e->motion.state & SDL_BUTTON_LMASK) mouse_touch(e->motion.windowID, e->motion.x, e->motion.y, true, false);
        break;
    case SDL_EVENT_GAMEPAD_ADDED:
        open_pad(e->gdevice.which);
        break;
    case SDL_EVENT_GAMEPAD_REMOVED:
        for (int i = 0; i < 4; i++)  // (the others keep their player: the pad plugged back in gets its place again)
            if (pads[i] && SDL_GetGamepadID(pads[i]) == e->gdevice.which) {
                seats_forget(pads[i]);
                SDL_CloseGamepad(pads[i]);
                pads[i] = NULL;
                if (i) input_pad_connected(i, false);
            }
        for (int i = 0; i < 4; i++)
            if (spare[i] && SDL_GetGamepadID(spare[i]) == e->gdevice.which) {
                seats_forget(spare[i]);
                SDL_CloseGamepad(spare[i]);
                spare[i] = NULL;
            }
        recompute_pad();
        break;
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: case SDL_EVENT_GAMEPAD_BUTTON_DOWN: case SDL_EVENT_GAMEPAD_BUTTON_UP:
        if (e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && pad_snapshot_button(e)) input_hotkey(NX_HOTKEY_SNAPSHOT);
        if (front_launched() && !seating && !resting && e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && e->gbutton.button == SDL_GAMEPAD_BUTTON_GUIDE) {
            puts("home");  // (Koï opens its menu)
            fflush(stdout);
        }
        recompute_pad();
        break;
    }
}

// nx.py play --replay (input64.c input_replay_blocks_user): F9 / F10 and the pad's snapshot buttons still pass
bool input_user_blocked(const SDL_Event *e) {
    static bool was_blocked;
    bool blocked = input_replay_blocks_user();
    if (was_blocked && !blocked) {  // (handed over: what is held right now counts, keys from their next press)
        memset(keys_down, 0, sizeof keys_down);
        recompute_keyboard();
        recompute_pad();
    }
    was_blocked = blocked;
    if (!blocked) return false;
    switch (e->type) {
    case SDL_EVENT_KEY_DOWN: case SDL_EVENT_KEY_UP:
        return e->key.scancode != SDL_SCANCODE_F9 && e->key.scancode != SDL_SCANCODE_F10 && e->key.scancode != SDL_SCANCODE_F11 &&
               !(e->key.scancode == SDL_SCANCODE_ESCAPE && feedback_holding());
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN: case SDL_EVENT_GAMEPAD_BUTTON_UP:
        return !pad_snapshot_button(e);
    case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP:
        return !feedback_holding();  // (paused after F10: the clicks are marks, not the game's)
    case SDL_EVENT_MOUSE_MOTION:
    case SDL_EVENT_GAMEPAD_AXIS_MOTION:
        return true;
    default:
        return false;
    }
}

// ---- LAS's start screen / overlay menu (none yet)
bool menu_handle_event(const SDL_Event *e) { (void)e; return false; }

// ---- vibration: sent by the game's threads, given to the pads by the window's
static _Atomic uint32_t rumble[4];  // low << 16 | high
static uint32_t strength(float v) { return v <= 0 ? 0 : v >= 1 ? 0xFFFF : (uint32_t)(v * 0xFFFF); }
void front_rumble(int player, float low, float high) { rumble[player] = strength(low) << 16 | strength(high); }
static void rumble_pads(bool quiet) {
    static uint32_t given[4];
    static uint64_t at[4];
    for (int i = 0; i < 4; i++) {
        uint32_t v = quiet ? 0 : rumble[i];
        if (!pads[i] || (v == given[i] && (!v || SDL_GetTicks() - at[i] < 500))) continue;
        SDL_RumbleGamepad(pads[i], v >> 16, v & 0xFFFF, 1000);  // (stops by itself, should the game hang)
        given[i] = v, at[i] = SDL_GetTicks();
    }
}

// ---- who plays (Koï's screen): each player holds L and R to take the next place, then one of them presses A.
// The pads are read here and not by Koï, which could not tell which of ours is which. To Koï, on stdout:
// "seats <min> <max>" and a tab and a name for each player, whenever it changes, then "seated". From Koï, on stdin:
// "ok" or "cancel", for the mouse and the keyboard.
enum { SEATS_NONE, SEATS_ASKED, SEATS_OPEN, SEATS_LEAVING };
static _Atomic int seats_state, seats_word;  // (seats_word: 'o' or 'c', from Koï)
static int seats_min, seats_max, seats_result;
static SDL_Gamepad *seats[4];
static int nseats;

int front_seats(int min, int max) {
    if (!front_launched()) return -1;
    seats_max = max > 4 ? 4 : max;
    seats_min = min < 1 ? 1 : min > seats_max ? seats_max : min;
    seats_state = SEATS_ASKED;
    while (seats_state != SEATS_NONE) os_sleep_ns(16000000);
    return seats_result;
}

// From Koï, a line each: "size <w> <h>", "focus 0" or "focus 1", "res <RES_*>", "key <SDL scancode> <0 or 1>", and the
// seats' "ok" and "cancel". The end of it: Koï is gone.
static _Atomic bool koi_away;
static _Atomic uint64_t koi_size;  // w << 32 | h
static int listen_koi(void *unused) {
    (void)unused;
    for (char line[64]; fgets(line, sizeof line, stdin);) {
        int a = 0, b = 0;
        SDL_Event e = {0};
        if (sscanf(line, "size %d %d", &a, &b) == 2) {
            if (a > 0 && b > 0) koi_size = (uint64_t)a << 32 | (uint32_t)b;
        } else if (sscanf(line, "focus %d", &a) == 1) {
            koi_away = !a;
            e.type = SDL_EVENT_WINDOW_FOCUS_LOST;  // (the keys held are let go)
            if (!a) SDL_PushEvent(&e);
        } else if (sscanf(line, "res %d", &a) == 1) {
            g_settings.res_mode = a;
        } else if (sscanf(line, "key %d %d", &a, &b) == 2) {
            e.type = b ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
            e.key.scancode = (SDL_Scancode)a;
            if (a > 0 && a < SDL_SCANCODE_COUNT) SDL_PushEvent(&e);
        } else {
            seats_word = line[0];
        }
    }
    SDL_Event quit = {.type = SDL_EVENT_QUIT};
    SDL_PushEvent(&quit);
    return 0;
}
// To Koï, on stdout: "fps <n>", each second
static int tell_fps(void *unused) {
    (void)unused;
    extern uint64_t renderer_present_count(void);
    for (uint64_t frames = renderer_present_count(), at = SDL_GetTicksNS();;) {
        SDL_Delay(1000);
        uint64_t now = SDL_GetTicksNS(), n = renderer_present_count();
        printf("fps %.0f\n", (double)(n - frames) * 1e9 / (double)(now - at));
        fflush(stdout);
        frames = n, at = now;
    }
    return 0;
}
void front_listen(void) {
    SDL_DetachThread(SDL_CreateThread(listen_koi, "koi", NULL));
    SDL_DetachThread(SDL_CreateThread(tell_fps, "fps", NULL));
}
void front_koi_size(int *w, int *h) {
    uint64_t v = koi_size;
    *w = v >> 32, *h = (int)v;
}

static void seats_tell(void) {
    printf("seats %d %d", seats_min, seats_max);
    for (int i = 0; i < nseats; i++) printf("\t%s", SDL_GetGamepadName(seats[i]) ? SDL_GetGamepadName(seats[i]) : "");
    puts("");
    fflush(stdout);
}

static void seats_forget(SDL_Gamepad *gp) {
    for (int i = 0; i < nseats; i++)
        if (seats[i] == gp) {
            for (nseats--; i < nseats; i++) seats[i] = seats[i + 1];
            if (seats_state == SEATS_OPEN) seats_tell();
        }
}

static bool held(SDL_Gamepad *gp, SDL_GamepadButton b) { return SDL_GetGamepadButton(gp, b); }
// Koï's own rule: the button marked A, or the bottom one where none is
static SDL_GamepadButton yes_button(SDL_Gamepad *gp) {
    return SDL_GetGamepadButtonLabel(gp, SDL_GAMEPAD_BUTTON_EAST) == SDL_GAMEPAD_BUTTON_LABEL_A ? SDL_GAMEPAD_BUTTON_EAST : SDL_GAMEPAD_BUTTON_SOUTH;
}

static bool answering(void) {  // the button that answered Koï's screen is still down
    bool down = false;
    for (int i = 0; i < 4; i++) down |= pads[i] && (held(pads[i], SDL_GAMEPAD_BUTTON_EAST) || held(pads[i], SDL_GAMEPAD_BUTTON_SOUTH));
    return down;
}

static void seats_take(void) {  // the pads change places: the players', in their order, then the others
    SDL_Gamepad *rest[8];
    int n = 0;
    for (int i = 0; i < 8; i++) {
        SDL_Gamepad *gp = i < 4 ? pads[i] : spare[i - 4];
        bool sits = !gp;
        for (int k = 0; k < nseats; k++) sits |= seats[k] == gp;
        if (!sits) rest[n++] = gp;
    }
    for (int i = 0; i < 4; i++) {
        bool was = pads[i];
        pads[i] = i < nseats ? seats[i] : NULL;
        spare[i] = i < n ? rest[i] : NULL;
        rumble[i] = 0;
        if (i && was != !!pads[i]) input_pad_connected(i, pads[i]);
        if (pads[i]) SDL_SetGamepadPlayerIndex(pads[i], i);  // (its lights)
    }
}

// -> the screen is up
static bool seats_run(void) {
    static uint64_t since;
    static uint32_t before;  // the buttons A and B held, by pad: one held since the game does not count
    if (seats_state == SEATS_NONE) return false;
    if (seats_state == SEATS_ASKED) {
        seating = true, nseats = 0, seats_word = 0, before = ~0u;
        recompute_pad();
        rumble_pads(true);
        seats_state = SEATS_OPEN;
        seats_tell();
    }
    if (seats_state == SEATS_OPEN) {
        int word = seats_word;
        uint32_t now = 0;
        for (int i = 0; i < 8; i++) {
            SDL_Gamepad *gp = i < 4 ? pads[i] : spare[i - 4];
            if (!gp) continue;
            bool sits = false, yes = held(gp, yes_button(gp)),
                 no = held(gp, yes_button(gp) == SDL_GAMEPAD_BUTTON_EAST ? SDL_GAMEPAD_BUTTON_SOUTH : SDL_GAMEPAD_BUTTON_EAST);
            for (int k = 0; k < nseats; k++) sits |= seats[k] == gp;
            if (!sits && nseats < seats_max && held(gp, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER) && held(gp, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER)) {
                seats[nseats++] = gp;
                SDL_RumbleGamepad(gp, 0x6000, 0x6000, 150);
                seats_tell();
            }
            now |= (uint32_t)yes << 2 * i | (uint32_t)no << (2 * i + 1);
            if (sits && yes && !(before >> 2 * i & 1)) word = 'o';
            if (no && !(before >> (2 * i + 1) & 1)) word = 'c';
        }
        before = now;
        seats_word = 0;
        if (word == 'c' || (word == 'o' && (nseats >= seats_min || (seats_min == 1 && !nseats)))) {
            seats_result = word == 'c' ? -2 : nseats;
            if (word == 'o' && nseats) seats_take();
            puts("seated");
            fflush(stdout);
            seats_state = SEATS_LEAVING;
            since = SDL_GetTicks();
        }
    }
    if (seats_state == SEATS_LEAVING) {  // until the button that ended it is up
        if (answering() && SDL_GetTicks() - since < 2000) return true;
        seating = false;
        recompute_pad();
        LOG("[input] places: %d\n", seats_result);
        seats_state = SEATS_NONE;
    }
    return false;
}

// Started by Koï: the game rests while the player is elsewhere, as behind a Switch's HOME screen.
extern void am_set_focus(int state);  // (services/am64.c)
static _Atomic bool audio_rests;
void menu_apply_window_requests(SDL_Window *w) {
    (void)w;
    static bool away, frozen;
    static uint64_t since;
    if (seats_run()) return;
    rumble_pads(koi_away);
    if (away != koi_away) {
        away = !away;
        if (away) resting = true, recompute_pad();
        since = SDL_GetTicks();
        if (frozen) os_clock_thaw();
        frozen = audio_rests = false;
        am_set_focus(away ? 3 : 1);
    }
    if (away && !frozen && SDL_GetTicks() - since > 300) {  // (time for the game to pause itself)
        os_clock_freeze();
        frozen = audio_rests = true;
    }
    if (resting && !away && !answering()) resting = false, recompute_pad();
}
void rt_window_icon(SDL_Window *w) { (void)w; }

// ---- window title, screenshots
void front_set_title(const char *text) {
    if (ui_window()) SDL_SetWindowTitle(ui_window(), text);
}

void front_save_image(const char *path, const uint8_t *rgba, uint32_t w, uint32_t h) {
    SDL_Surface *s = SDL_CreateSurfaceFrom((int)w, (int)h, SDL_PIXELFORMAT_ABGR8888, (void *)rgba, (int)w * 4);
    if (!s || !SDL_SaveBMP(s, path)) LOG("[front] saving %s failed: %s\n", path, SDL_GetError());  // (BMP: SDL has no PNG writer)
    else LOG("[front] saved %s (%ux%u)\n", path, w, h);
    SDL_DestroySurface(s);
}

// ---- audio: an SDL audio stream each
struct FrontAudio { SDL_AudioStream *st; bool rests; };

FrontAudio *front_audio_open(int rate, int channels, bool f32) {
    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        LOG("[front] SDL audio init failed: %s\n", SDL_GetError());
        return NULL;
    }
    SDL_AudioSpec spec = {f32 ? SDL_AUDIO_F32 : SDL_AUDIO_S16, channels, rate};
    SDL_AudioStream *st = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL);
    if (!st) {
        LOG("[front] SDL audio open failed: %s\n", SDL_GetError());
        return NULL;
    }
    SDL_ResumeAudioStreamDevice(st);
    FrontAudio *a = calloc(1, sizeof *a);
    a->st = st;
    return a;
}

bool front_audio_device(FrontAudio *a, int *rate, int *period_frames) {
    SDL_AudioSpec dev;
    if (!SDL_GetAudioDeviceFormat(SDL_GetAudioStreamDevice(a->st), &dev, period_frames)) return false;
    *rate = dev.freq;
    return true;
}
void front_audio_put(FrontAudio *a, const void *data, int bytes) { SDL_PutAudioStreamData(a->st, data, bytes); }
int front_audio_queued(FrontAudio *a) {
    if (a->rests != audio_rests) {  // (here: the sound's own thread asks all the time, and waits while nothing is played)
        a->rests = !a->rests;
        a->rests ? SDL_PauseAudioStreamDevice(a->st) : SDL_ResumeAudioStreamDevice(a->st);
    }
    return SDL_GetAudioStreamQueued(a->st);
}
void front_audio_set_gain(FrontAudio *a, float g) { SDL_SetAudioStreamGain(a->st, g); }
float front_audio_gain(FrontAudio *a) { return SDL_GetAudioStreamGain(a->st); }
void front_audio_close(FrontAudio *a) {
    if (!a) return;
    SDL_DestroyAudioStream(a->st);
    free(a);
}
