// unistd.h for MSVC builds (runtime32): what the code copied from runtime/ uses.
#pragma once
#include <direct.h>
#include <io.h>
#include <process.h>
#include <stdlib.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

static inline int usleep(unsigned us) { Sleep(us / 1000); return 0; }
