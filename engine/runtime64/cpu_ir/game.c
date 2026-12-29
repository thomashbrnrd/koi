// What a translated game's library (game.dll) holds besides the game: no C runtime comes with it. pipeline/ir.py
#include "../cpu.h"

int _fltused;
volatile int g_fnprof, g_hle_check;  // (the engine's tools, not for a player's game)

// Its thread-local variables, as the C runtime does it
unsigned long _tls_index;
__attribute__((section(".tls"))) char _tls_start;
__attribute__((section(".tls$ZZZ"))) char _tls_end;
__attribute__((section(".rdata$T"), used)) const struct {
    void *start, *end, *index, *callbacks;
    unsigned zeroes, flags;
} _tls_used = {&_tls_start, &_tls_end, &_tls_index, 0, 0, 0};
