#include "aes.h"

#include <array>
#include <cstdint>
#include <stdexcept>

using Box = std::array<uint8_t, 256>;
using Block = std::array<uint8_t, 16>;

static constexpr uint8_t twice(uint8_t x) { return uint8_t(x << 1 ^ (x >> 7) * 0x1b); }

static constexpr uint8_t times(uint8_t x, uint8_t y) {
  uint8_t out = 0;
  for (; y; y >>= 1, x = twice(x))
    if (y & 1) out ^= x;
  return out;
}

static constexpr Box substitution = [] {
  Box box{};
  uint8_t p = 1, q = 1;  // q: the inverse of p
  do {
    p = uint8_t(p ^ twice(p));
    q ^= uint8_t(q << 1);
    q ^= uint8_t(q << 2);
    q ^= uint8_t(q << 4);
    if (q & 0x80) q ^= 0x09;
    const auto turned = [q](int by) { return uint8_t(q << by | q >> (8 - by)); };
    box[p] = uint8_t(q ^ turned(1) ^ turned(2) ^ turned(3) ^ turned(4) ^ 0x63);
  } while (p != 1);
  box[0] = 0x63;
  return box;
}();

static constexpr Box inverted = [] {
  Box box{};
  for (int i = 0; i < 256; i++) box[substitution[i]] = uint8_t(i);
  return box;
}();

static constexpr Box multiples(uint8_t by) {
  Box box{};
  for (int i = 0; i < 256; i++) box[i] = times(uint8_t(i), by);
  return box;
}
static constexpr Box by2 = multiples(2), by3 = multiples(3), by9 = multiples(9), by11 = multiples(11), by13 = multiples(13),
                     by14 = multiples(14);

static std::array<Block, 11> round_keys(const std::string& key) {
  if (key.size() != 16) throw std::runtime_error("cannot decrypt");
  std::array<Block, 11> all;
  for (int i = 0; i < 16; i++) all[0][i] = uint8_t(key[i]);
  uint8_t constant = 1;
  for (int round = 1; round < 11; round++, constant = twice(constant)) {
    const Block& last = all[round - 1];
    for (int i = 0; i < 16; i++) {
      const uint8_t before = i < 4 ? substitution[last[12 + (i + 1) % 4]] : all[round][i - 4];
      all[round][i] = uint8_t(last[i] ^ before ^ (i ? 0 : constant));
    }
  }
  return all;
}

template <class Work>
static std::string each_block(std::string data, Work work) {
  if (data.size() % 16) throw std::runtime_error("cannot decrypt");
  Block b;
  for (size_t at = 0; at < data.size(); at += 16) {
    for (int i = 0; i < 16; i++) b[i] = uint8_t(data[at + i]);
    work(b);
    for (int i = 0; i < 16; i++) data[at + i] = char(b[i]);
  }
  return data;
}

static void mix(Block& b, const Block& with) {
  for (int i = 0; i < 16; i++) b[i] ^= with[i];
}

std::string aes_encrypt(const std::string& key, std::string data) {
  const auto keys = round_keys(key);
  return each_block(std::move(data), [&keys](Block& b) {
    mix(b, keys[0]);
    for (int round = 1; round < 11; round++) {
      Block s;
      for (int i = 0; i < 16; i++) s[i] = substitution[b[(i + 4 * (i % 4)) % 16]];
      b = s;
      for (int c = 0; c < 16 && round < 10; c += 4)
        for (int r = 0; r < 4; r++) b[c + r] = uint8_t(by2[s[c + r]] ^ by3[s[c + (r + 1) % 4]] ^ s[c + (r + 2) % 4] ^ s[c + (r + 3) % 4]);
      mix(b, keys[round]);
    }
  });
}

std::string aes_decrypt(const std::string& key, std::string data) {
  const auto keys = round_keys(key);
  return each_block(std::move(data), [&keys](Block& b) {
    for (int round = 10; round > 0; round--) {
      mix(b, keys[round]);
      Block s = b;
      for (int c = 0; c < 16 && round < 10; c += 4)
        for (int r = 0; r < 4; r++)
          s[c + r] = uint8_t(by14[b[c + r]] ^ by11[b[c + (r + 1) % 4]] ^ by13[b[c + (r + 2) % 4]] ^ by9[b[c + (r + 3) % 4]]);
      for (int i = 0; i < 16; i++) b[(i + 4 * (i % 4)) % 16] = inverted[s[i]];
    }
    mix(b, keys[0]);
  });
}
