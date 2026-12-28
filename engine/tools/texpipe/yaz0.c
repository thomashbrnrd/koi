// Yaz0 for nxfmt.py: a game holds gigabytes of it, minutes of plain Python.
#include <stddef.h>
#include <stdint.h>

#ifdef _WIN32
__declspec(dllexport)
#endif
// Returns the bytes written (fewer than size: the input is cut short or invalid)
size_t yaz0_unpack(const uint8_t *in, size_t n, uint8_t *out, size_t size) {
    size_t s = 16, d = 0;
    while (d < size && s < n) {
        uint8_t code = in[s++];
        for (int bit = 7; bit >= 0 && d < size; bit--) {
            if (code >> bit & 1) {
                if (s >= n) return d;
                out[d++] = in[s++];
                continue;
            }
            if (s + 2 > n) return d;
            size_t dist = ((size_t)(in[s] & 0xF) << 8 | in[s + 1]) + 1, cnt = in[s] >> 4;
            s += 2;
            if (cnt) cnt += 2;
            else if (s < n) cnt = (size_t)in[s++] + 0x12;
            else return d;
            if (dist > d) return d;
            for (; cnt && d < size; cnt--, d++) out[d] = out[d - dist];
        }
    }
    return d;
}
