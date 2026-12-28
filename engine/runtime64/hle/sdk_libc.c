// Native C library (SDK HLE): see tools/hle/README.md. Each function replaces the recompiled one named in its HLE mark.
#include <string.h>

#include "sdk_hle.h"

// size_t strlen(const char *s)
// HLE: strlen #b50d04cff8161a8c,#b6f329b6fe02b5f4,#dff0e568cf6b1640
void hle_strlen(Cpu *c) {
    c->x[0] = strlen(G(const char, c->x[0]));
}

// The comparisons return the difference of the first differing bytes (unsigned) as a 32-bit int, zero-extended into
// x0 the way the guest's `sub w0, ...` leaves it.
static inline uint64_t cmp_result(int d) { return (uint32_t)d; }

// void *memcpy(void *dst, const void *src, size_t n)
// HLE: memcpy #7959e2ea55be3454,#6d7be096ba5a0517
void hle_memcpy(Cpu *c) {
    memmove(G(void, c->x[0]), G(const void, c->x[1]), c->x[2]);  // (memmove: the same result where they overlap)
}

// void *memmove(void *dst, const void *src, size_t n)
// HLE: memmove #24f49c2b867b7e3f
void hle_memmove(Cpu *c) {
    memmove(G(void, c->x[0]), G(const void, c->x[1]), c->x[2]);
}

// void *memset(void *s, int c, size_t n)
// HLE: memset #d791369db3c28ec6,#96377367f579275a
void hle_memset(Cpu *c) {
    memset(G(void, c->x[0]), (int)(uint8_t)c->x[1], c->x[2]);
}

// void bzero(void *s, size_t n)
// HLE: bzero
void hle_bzero(Cpu *c) {
    memset(G(void, c->x[0]), 0, c->x[1]);  // (x0 stays s: the guest's tail call to memset returns it)
}

// int memcmp(const void *a, const void *b, size_t n)
// HLE: memcmp #7c438663738e932e
void hle_memcmp(Cpu *c) {
    const uint8_t *a = G(const uint8_t, c->x[0]), *b = G(const uint8_t, c->x[1]);
    size_t n = c->x[2], i = 0;
    while (i < n && a[i] == b[i]) i++;
    c->x[0] = i < n ? cmp_result(a[i] - b[i]) : 0;
}

// int strcmp(const char *a, const char *b)
// HLE: strcmp #dea336fbdaa24608
void hle_strcmp(Cpu *c) {
    const uint8_t *a = G(const uint8_t, c->x[0]), *b = G(const uint8_t, c->x[1]);
    while (*a && *a == *b) a++, b++;
    c->x[0] = cmp_result(*a - *b);
}

// int strncmp(const char *a, const char *b, size_t n)
// HLE: strncmp #3a01474f6222ec80
void hle_strncmp(Cpu *c) {
    const uint8_t *a = G(const uint8_t, c->x[0]), *b = G(const uint8_t, c->x[1]);
    size_t n = c->x[2], i = 0;
    while (i < n && a[i] && a[i] == b[i]) i++;
    c->x[0] = i < n ? cmp_result(a[i] - b[i]) : 0;
}

// void *memchr(const void *s, int c, size_t n)
// HLE: memchr #60e4b6854a9d44b1,#6f255b5b78b7be9e
void hle_memchr(Cpu *c) {
    c->x[0] = (uintptr_t)memchr(G(const void, c->x[0]), (int)(uint8_t)c->x[1], c->x[2]);
}

// char *strchr(const char *s, int c)
// HLE: strchr #73e1dc218eb489c4
void hle_strchr(Cpu *c) {
    c->x[0] = (uintptr_t)strchr(G(const char, c->x[0]), (int)(uint8_t)c->x[1]);
}

// char *strrchr(const char *s, int c)
// HLE: strrchr #ad6afd6bb5d5a3a1
void hle_strrchr(Cpu *c) {
    c->x[0] = (uintptr_t)strrchr(G(const char, c->x[0]), (int)(uint8_t)c->x[1]);
}

// size_t strnlen(const char *s, size_t n)
// HLE: strnlen #f7475768fc35f769
void hle_strnlen(Cpu *c) {
    const char *s = G(const char, c->x[0]);
    const char *z = memchr(s, 0, c->x[1]);
    c->x[0] = z ? (uint64_t)(z - s) : c->x[1];
}

// char *strcpy(char *dst, const char *src)
// HLE: strcpy #e63ec1befff5008b
void hle_strcpy(Cpu *c) {
    const char *src = G(const char, c->x[1]);
    memmove(G(char, c->x[0]), src, strlen(src) + 1);
}

// char *strncpy(char *dst, const char *src, size_t n)
// HLE: strncpy #698f7fd180a95690
void hle_strncpy(Cpu *c) {
    char *dst = G(char, c->x[0]);
    const char *src = G(const char, c->x[1]);
    size_t n = c->x[2], k = 0;
    while (k < n && src[k]) k++;
    memmove(dst, src, k);
    memset(dst + k, 0, n - k);
}

// char *strcat(char *dst, const char *src)
// HLE: strcat
void hle_strcat(Cpu *c) {
    char *dst = G(char, c->x[0]);
    const char *src = G(const char, c->x[1]);
    memmove(dst + strlen(dst), src, strlen(src) + 1);
}
