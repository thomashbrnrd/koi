// The front end: the platform's window, input and audio, behind one interface (docs/IOS.md, after d2r-mobile's
// dm/host/front.h, MIT).
//   desktop (macOS, Windows): front/sdl/  - SDL3 window, keyboard / mouse / gamepads, SDL audio
//   iOS:                      front/ios/  - UIKit: a CAMetalLayer view, touch (screen + on-screen pad),
//                                           GameController pads, an AudioUnit
// The runtime calls front_*; the front end feeds the controller state in through input_* (hle/input64.c).
// (The Vulkan backend's window, nvn/vulkan/device.c, still talks to SDL itself: desktop only.)
#pragma once
#include <stdbool.h>
#include <stdint.h>

// ---- window and frames
void front_init(void);                      // main thread, once: the window and its CAMetalLayer
void *front_metal_layer(void);              // that CAMetalLayer * (Apple), NULL before front_init
void front_drawable_size(int *w, int *h);   // its size in pixels (any thread)
// Started by Koï there is no layer: a texture for the next frame, in an image that Koï shows in its own window
void *front_shared_image(void *device, int w, int h);  // id<MTLTexture>, NULL: none free
void front_shared_show(void *texture);                 // (any thread) once it is drawn
int front_run(void);                        // the platform's event loop; returns a reboot request's code
void front_set_title(const char *text);     // window title (desktop) / status line (iOS: logged)
void front_save_image(const char *path, const uint8_t *rgba, uint32_t w, uint32_t h);  // screenshots: BMP

// ---- audio: output streams the runtime pushes interleaved samples into (services/audio64.c: the renderer's float
// stereo, audout's s16), each converted to the device and mixed by the front end
typedef struct FrontAudio FrontAudio;
FrontAudio *front_audio_open(int rate, int channels, bool f32);  // NULL: no audio (the reason is logged)
bool front_audio_device(FrontAudio *a, int *rate, int *period_frames);  // the device's rate and period
void front_audio_put(FrontAudio *a, const void *data, int bytes);
int front_audio_queued(FrontAudio *a);  // bytes not played yet
void front_audio_set_gain(FrontAudio *a, float g);
float front_audio_gain(FrontAudio *a);
void front_audio_close(FrontAudio *a);

// ---- input, called by the front end (hle/input64.c). The Switch's buttons:
enum {
    NX_BTN_A = 0, NX_BTN_B, NX_BTN_X, NX_BTN_Y, NX_BTN_LSTICK, NX_BTN_RSTICK, NX_BTN_L, NX_BTN_R, NX_BTN_ZL, NX_BTN_ZR,
    NX_BTN_PLUS, NX_BTN_MINUS, NX_BTN_LEFT, NX_BTN_UP, NX_BTN_RIGHT, NX_BTN_DOWN, NX_BTN_COUNT
};
// sources: keyboard, gamepad and on-screen pad are summed into player 1; the other gamepads are players 2 to 4
enum { NX_SRC_KEYS, NX_SRC_PAD, NX_SRC_SCREEN, NX_SRC_PAD2, NX_SRC_PAD3, NX_SRC_PAD4, NX_SRC_COUNT };
// A source's whole state: buttons (1 << NX_BTN_*), sticks -32767..32767 (y up)
void input_set(int source, uint64_t buttons, int32_t lx, int32_t ly, int32_t rx, int32_t ry);
void input_pad_connected(int player, bool connected);  // players 2 to 4 (1 to 3 here) are there while their gamepad is
// The touch screen: a point in drawable pixels (mapped onto the game image's place), or up
void input_touch(bool down, float px, float py);
enum { NX_HOTKEY_DEBUG_FRAME, NX_HOTKEY_SNAPSHOT, NX_HOTKEY_FPS };  // F9 (the next frame's passes), F10 (the player's snapshot),
                                                                    // F11 (the frame-rate overlay: nvn/fps_overlay.h)
void input_hotkey(int which);
// F10's pause (feedback.c): the captured frame stays in the window until F10 / Esc (or the pad's snapshot button) again;
// meanwhile a click on the game image marks a spot that looks wrong. feedback_mark: drawable pixels, false when not paused
bool feedback_holding(void);
bool feedback_mark(float px, float py);
bool feedback_resume(void);
void input_focus_lost(void);                // (everything released)
bool input_replay_blocks_user(void);        // nx.py play --replay: the player's input is dropped until its frame
// Who plays, with which pad: Koï's screen, for the console's own. Waits for the players. -> how many, -1: no such
// screen here, -2: they gave up
int front_seats(int min, int max);
void front_rumble(int player, float low, float high);  // 0..1, until the next call
void input_note_pad(const char *name);      // (log) a controller connected
