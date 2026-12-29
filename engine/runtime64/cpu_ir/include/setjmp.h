#pragma once
typedef struct { _Alignas(16) unsigned long long part[2]; } jmp_buf[16];  // (x64 Windows)
int _setjmp(jmp_buf) __attribute__((returns_twice));
#define setjmp _setjmp
