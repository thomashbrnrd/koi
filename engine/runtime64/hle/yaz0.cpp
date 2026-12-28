// Yaz0 decompression as typed C++: what SMO 1.4.1's main does at 0x700097dae4 (a whole buffer) and 0x700097cfd0 (a
// stream, chunk by chunk), its two hottest functions of plain guest code. Written from their AArch64.
//
// Yaz0: "Yaz0", the decompressed size (big-endian u32), 8 reserved bytes, then groups: a flag byte, top bit first, for
// each of the next 8 items: 1 = a literal byte; 0 = a back reference, two bytes NR RR: distance RRR + 1, length N + 2,
// or when N is 0 a third byte, length that + 0x12.
//
// A back reference may reach into what it is writing (distance < length): that repeats the last `distance` bytes, so
// a plain memcpy would be wrong; copy_match takes wide copies only where the result is the byte loop's.
extern "C" {
#include "cpu.h"
}

namespace yaz0 {

using u8 = uint8_t;
using u16 = uint16_t;
using u32 = uint32_t;

constexpr u32 kHeaderSize = 0x10;
constexpr u32 kShortBase = 2;   // length N + 2
constexpr u32 kLongBase = 0x12;  // length byte + 0x12
constexpr u32 kMaxDistanceBits = 12;

template <class T>
inline T load(const u8 *p) {
    T v;
    __builtin_memcpy(&v, p, sizeof v);
    return v;
}
template <class T>
inline void store(u8 *p, T v) {
    __builtin_memcpy(p, &v, sizeof v);
}
typedef u8 Block __attribute__((vector_size(16), aligned(1)));

// Writes exactly dst[0 .. length), as the byte loop would: never past the end, so what is around dst stays the guest's.
// A block is read whole before it is written, which needs distance >= its size; the last block overlaps the one
// before it rather than running on, and its source is final by then because distance >= 16.
inline void copy_match(u8 *dst, u32 distance, u32 length) {
    const u8 *src = dst - distance;
    if (distance >= 16 && length >= 16) {
        u32 at = 0;
        for (; at + 16 <= length; at += 16) store<Block>(dst + at, load<Block>(src + at));
        if (at != length) store<Block>(dst + length - 16, load<Block>(src + length - 16));
    } else if (distance == 1 && length >= 16) {
        Block run;
        for (int i = 0; i < 16; i++) run[i] = *src;
        u32 at = 0;
        for (; at + 16 <= length; at += 16) store<Block>(dst + at, run);
        store<Block>(dst + length - 16, run);
    } else if (distance >= length && length >= 8) {
        uint64_t head = load<uint64_t>(src), tail = load<uint64_t>(src + length - 8);
        store(dst, head);
        store(dst + length - 8, tail);
    } else if (distance >= length && length >= 4) {
        u32 head = load<u32>(src), tail = load<u32>(src + length - 4);
        store(dst, head);
        store(dst + length - 4, tail);
    } else {
        for (u32 i = 0; i < length; i++) dst[i] = src[i];
    }
}

// The most one flag byte can produce and take: 8 references of the longest length, 8 items of 3 bytes and itself.
constexpr u32 kGroupOut = 8 * (0xFF + 0x12), kGroupIn = 1 + 8 * 3;

// One flag byte and its 8 items, with no checks between them: the caller has made sure of kGroupOut and kGroupIn.
struct Group {
    const u8 *in;
    u8 *dst;
    u32 flags, distance, pair_high;
};
inline void decode_group(Group &g) {
    const u8 *in = g.in;
    u8 *dst = g.dst;
    u32 flags = *in++;
    g.flags = flags;
    for (int item = 0; item < 8; item++, flags <<= 1) {
        if (flags & 0x80) {
            *dst++ = *in++;
            continue;
        }
        u32 high = in[0], pair = high << 8 | in[1];
        in += 2;
        u32 nibble = pair >> kMaxDistanceBits;
        u32 distance = (pair & ((1u << kMaxDistanceBits) - 1)) + 1;
        u32 length = nibble ? nibble + kShortBase : *in++ + kLongBase;
        copy_match(dst, distance, length);
        dst += length;
        g.distance = distance;
        g.pair_high = high;
    }
    g.in = in;
    g.dst = dst;
}

inline u32 read_be32(const u8 *p) { return u32(p[0]) << 24 | u32(p[1]) << 16 | u32(p[2]) << 8 | p[3]; }

// The whole stream at `file` into dst; the decompressed size. Stops when exactly that many bytes are out, and
// trusts the stream as the guest does: a reference running past the size does not end it.
u32 decompress(u8 *dst, const u8 *file) {
    const u32 size = read_be32(file + 4);
    const u8 *in = file + kHeaderSize;
    u32 left = size, flags = 0, mask = 0;
    while (left >= kGroupOut) {
        Group g{in, dst};
        decode_group(g);
        left -= u32(g.dst - dst);
        in = g.in;
        dst = g.dst;
    }
    do {
        mask >>= 1;
        if (!mask) {
            flags = *in++;
            mask = 0x80;
        }
        if (flags & mask) {
            *dst++ = *in++;
            left--;
            continue;
        }
        u32 pair = u32(in[0]) << 8 | in[1];
        in += 2;
        u32 nibble = pair >> kMaxDistanceBits;
        u32 distance = (pair & ((1u << kMaxDistanceBits) - 1)) + 1;
        u32 length = nibble ? nibble + kShortBase : *in++ + kLongBase;
        left -= length;
        copy_match(dst, distance, length);
        dst += length;
    } while (left);
    return size;
}

// sead's streaming state, in the guest's layout: the caller's object, kept between chunks.
struct Stream {
    u8 *dst;        // 0x00
    int32_t left;   // 0x08 bytes still to come (the header's size, or `limit` when that is smaller)
    int32_t limit;  // 0x0C the output buffer's size; 0: none, and a reference past `left` is an error
    u8 mask;        // 0x10 flag bit of the next item
    u8 flags;       // 0x11
    u8 pair_high;   // 0x12 first byte of a back reference
    u8 pad13;
    int32_t step;   // 0x14 what the next input byte is
    u16 distance;   // 0x18
    u8 header_left; // 0x1A bytes of the header still to read
};
static_assert(offsetof(Stream, left) == 8 && offsetof(Stream, mask) == 0x10 && offsetof(Stream, step) == 0x14 &&
              offsetof(Stream, distance) == 0x18 && offsetof(Stream, header_left) == 0x1A);

enum Step { kItem = 0, kPairLow = 1, kLongLength = 2 };
constexpr int32_t kBadHeader = -1, kOverrun = -2;

// Chunk by chunk through the header. -> bytes of it taken, or sets *result and returns -1 to stop.
inline int64_t read_header(Stream *s, const u8 *in, u32 n, int32_t *result, bool *more_header) {
    constexpr u8 kMagic[4] = {'Y', 'a', 'z', '0'};
    u32 pos = 0;
    *more_header = false;
    while (s->header_left) {
        u32 left_before = s->header_left;
        s->header_left = u8(left_before - 1);
        u32 left_now = s->header_left;
        if (left_before >= 13 && left_before <= 16) {
            if (in[pos] != kMagic[16 - left_before]) {
                *result = kBadHeader;
                return -1;
            }
        } else if (left_now >= 8) {
            s->left |= int32_t(u32(in[pos]) << ((left_now * 8) & 31));
        }
        pos++;
        if (s->header_left && pos == n) {
            *more_header = true;
            return pos;
        }
    }
    if (s->limit > 0 && s->limit < s->left) s->left = s->limit;
    return pos;
}

// One chunk of the stream. -> the bytes still to come; -1: a bad header, or the file ended early; -2: a reference
// past the end with no limit set.
int32_t decompress_chunk(Stream *s, const u8 *in, u32 n) {
    if (s->header_left) {
        int32_t result;
        bool more_header;
        int64_t taken = read_header(s, in, n, &result, &more_header);
        if (taken < 0) return result;
        n -= u32(taken);
        if (n == 0) return more_header ? kBadHeader : s->left;
        in += taken;
    }

    // (in locals across the loop, as the guest does: a -2 return leaves the object as it was on entry to the chunk)
    int32_t left = s->left, step = s->step;
    u8 *dst = s->dst;
    u32 distance = s->distance;
    u8 mask = s->mask, flags = s->flags, pair_high = s->pair_high;

    auto finish_reference = [&](u32 length) {
        copy_match(dst, distance, length);
        dst += length;
        left -= int32_t(length);
        step = kItem;
    };

    while (left >= 1) {
        if (mask == 0 && step == kItem) {  // (at a flag byte with room for all of its items)
            while (left >= int32_t(kGroupOut) && n > kGroupIn) {
                Group g{in, dst, flags, distance, pair_high};
                decode_group(g);
                left -= int32_t(g.dst - dst);
                n -= u32(g.in - in);
                in = g.in;
                dst = g.dst;
                flags = u8(g.flags);
                distance = g.distance;
                pair_high = u8(g.pair_high);
            }
            if (left < 1) break;  // (a group can end the output exactly)
        }
        if (step == kPairLow) {
            distance = ((u32(pair_high) << 8 & 0xF00) | *in) + 1;
            u32 nibble = pair_high >> 4;
            if (nibble == 0) {
                step = kLongLength;
            } else {
                u32 length = nibble + kShortBase;
                if (length > u32(left)) {
                    if (s->limit == 0) return kOverrun;
                    length = u32(left) & 0xFFFF;
                }
                finish_reference(length);
            }
        } else if (step == kLongLength) {
            u32 length = *in + kLongBase;
            if (length > u32(left)) {
                if (s->limit == 0) return kOverrun;
                length = u32(left) & 0xFFFF;
            }
            finish_reference(length);
        } else {
            if (mask == 0) {
                flags = *in++;
                mask = 0x80;
                if (--n == 0) break;
            }
            if (flags & mask) {
                left--;
                *dst++ = *in;
            } else {
                step = kPairLow;
                pair_high = *in;
            }
            mask >>= 1;
        }
        if (--n == 0) break;
        in++;
    }

    s->left = left;
    s->step = step;
    s->dst = dst;
    s->distance = u16(distance);
    s->mask = mask;
    s->flags = flags;
    s->pair_high = pair_high;
    if (left == 0 && n > 0x20 && s->limit == 0) return kBadHeader;  // (input left over: more than the file's padding)
    return left;
}

}  // namespace yaz0

extern "C" void hle_yaz0_decompress(Cpu *c) {
    c->x[0] = yaz0::decompress(reinterpret_cast<uint8_t *>(c->x[0]), reinterpret_cast<const uint8_t *>(c->x[1]));
}

extern "C" void hle_yaz0_decompress_chunk(Cpu *c) {
    c->x[0] = uint32_t(yaz0::decompress_chunk(reinterpret_cast<yaz0::Stream *>(c->x[0]),
                                              reinterpret_cast<const uint8_t *>(c->x[1]), uint32_t(c->x[2])));
}
