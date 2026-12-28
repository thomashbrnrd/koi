// The link between nxhub (hub/nxhub.c) and a game it hosts (runtime64/host64.c): one shared memory block per game.
//
// The game runs with `--hosted <mapping name>` and has no window of its own: nxhub owns the window, the keyboard
// and the HOME button, and shows the game's frames.
//
// Frames: nxhub creates NXH_SLOTS shared D3D11 textures (B8G8R8A8, the size nxhub's window had when the game
// started) and duplicates their NT handles into the game, which imports them as Vulkan images and renders into
// them instead of a swapchain. Each slot has an owner state (slot_state), changed only with interlocked
// compare-exchange:
//   FREE -> WRITING (game picks it) -> READY (game: its GPU work is done; frame number in slot_frame)
//   READY -> READING (nxhub shows it) -> RETIRED (nxhub shows a newer one) -> FREE (nxhub: a few presents later,
//   once its GPU can no longer be reading it)
//   READY -> FREE (nxhub drops a frame that a newer one replaced; or the game takes back its own oldest)
//
// Commands (nxhub -> game, cmd): the game answers by setting cmd_done to the command's serial.
//   SUSPEND: the game tells the guest it lost focus (am: FocusStateChanged, Background) and stops its clock; then
//            nxhub freezes the whole process (NtSuspendProcess).
//   RESUME:  sent after nxhub thawed the process: the clock goes on without the time spent frozen, focus back.
//   QUIT:    the game exits (as when its window is closed).
// Keyboard events (nxhub -> game) go through a ring; the game replays them as SDL events.
//
// Linux (nxhub: hub/hosting_linux.c, OpenGL through EGL) turns the frames around: the game makes the NXH_SLOTS
// images (Vulkan, exported as dmabufs with a DRM format modifier nxhub's EGL can import, listed by nxhub in
// dmabuf_mods) and puts their file descriptors, as numbers in its own process, in handles (new_handles is unused:
// a resize puts the new set in handles too), with the layout in dmabuf_*; nxhub takes them with pidfd_getfd once
// images_serial moves (the first set) or resize_done does. The block is a POSIX shared memory object; freezing is
// SIGSTOP / SIGCONT.
#pragma once
#include <stddef.h>
#include <stdint.h>

#define NXH_VERSION 1
#define NXH_SLOTS 6

enum { NXH_FREE, NXH_WRITING, NXH_READY, NXH_READING, NXH_RETIRED };
enum { NXH_CMD_NONE, NXH_CMD_SUSPEND, NXH_CMD_RESUME, NXH_CMD_QUIT };
enum { NXH_STARTING, NXH_RUNNING, NXH_SUSPENDED };

typedef struct {
    uint32_t type;      // SDL_EVENT_KEY_DOWN / SDL_EVENT_KEY_UP
    uint32_t scancode, key;
    uint16_t mod;
    uint8_t repeat, pad;
} NxhKey;

#define NXH_KEYS 256

typedef struct {
    uint32_t version, size;
    // ---- set by nxhub before the game starts
    uint32_t hub_pid;                        // the game ends when nxhub does
    uint32_t width, height;                  // frame size in pixels
    uint32_t adapter_luid_low;               // the GPU nxhub renders with (DXGI adapter LUID): the game picks the
    int32_t adapter_luid_high;               // Vulkan device with this LUID, or the textures can't be shared
    uint64_t handles[NXH_SLOTS];             // NT handles of the shared textures, valid in the game's process
    // ---- frames
    volatile int32_t slot_state[NXH_SLOTS];  // NXH_FREE...
    volatile int64_t slot_frame[NXH_SLOTS];  // frame number of a READY slot
    // ---- commands
    volatile int32_t cmd, cmd_serial, cmd_done;
    volatile int32_t state;                  // NXH_STARTING / RUNNING / SUSPENDED (game)
    // ---- keyboard, nxhub -> game
    volatile int32_t key_head, key_tail;     // head: next write (nxhub); tail: next read (game)
    NxhKey keys[NXH_KEYS];
    // ---- (after the first version: `size` stays NXH_SIZE_V1, so games built before still take the block)
    volatile int32_t game_caps;              // NXH_CAP_* (game, once attached)
    // Resize (nxhub's window changed size): nxhub makes a new set of textures and puts it in new_*, then bumps
    // resize_serial. The game, before its next frame: waits for its GPU, drops the old set (and its pending frames),
    // takes the new one into width/height/handles, sets every slot FREE and answers with resize_done = resize_serial.
    // Its frames from then on are of the new set, at the new size.
    volatile int32_t resize_serial, resize_done;
    uint32_t new_width, new_height;
    uint64_t new_handles[NXH_SLOTS];
    // ---- Linux (dmabufs): nxhub's GPU (its DRM render node, 0: unknown) and what its EGL imports for ARGB8888
    uint64_t render_dev;                     // dev_t of the render node
    uint32_t dmabuf_nmods;
    uint64_t dmabuf_mods[32];
    // the game's images: their modifier and plane layout, then images_serial bumped (each set, the first included)
    uint64_t dmabuf_mod;
    uint32_t dmabuf_offset[NXH_SLOTS], dmabuf_stride[NXH_SLOTS];
    volatile int32_t images_serial;
} NxHost;

#define NXH_SIZE_V1 ((uint32_t)offsetof(NxHost, game_caps))
#define NXH_CAP_RESIZE 1
