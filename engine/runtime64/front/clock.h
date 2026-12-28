// SDL's timer / delay / CPU-count calls in code the desktop and iOS share (nvn/metal): SDL's own where SDL is the
// front end, os.h's on iOS (NX_FRONT_IOS: no SDL there, front/ios is UIKit).
#pragma once
#ifdef NX_FRONT_IOS
#include <stdint.h>
#include <unistd.h>

#include "../os.h"
static inline uint64_t SDL_GetTicksNS(void) { return os_host_now_ns(); }
static inline uint64_t SDL_GetTicks(void) { return os_host_now_ns() / 1000000; }
static inline void SDL_Delay(uint32_t ms) { os_sleep_ns(ms * 1000000ull); }
static inline int SDL_GetNumLogicalCPUCores(void) { return (int)sysconf(_SC_NPROCESSORS_ONLN); }
#else
#include <SDL3/SDL_cpuinfo.h>
#include <SDL3/SDL_timer.h>
#endif
