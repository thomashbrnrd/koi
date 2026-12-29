#pragma once
#define FE_TONEAREST 0  // (Microsoft's values)
#define FE_DOWNWARD 0x100
#define FE_UPWARD 0x200
#define FE_TOWARDZERO 0x300
int fesetround(int);
int fegetround(void);
