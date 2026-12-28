// SDK HLE support (runtime64/hle/sdk_hle.h).
#include "sdk_hle.h"

void rt_hle_unimplemented(Cpu *c, const char *mangled) {
    FATAL("SDK HLE: %s is marked HLE but not implemented (lr %llx)\n", mangled, (unsigned long long)c->x[30]);
}
