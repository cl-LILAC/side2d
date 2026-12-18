#pragma once

#include "matrix.h"

namespace pairing {
// All fields have byte alignment. Port is big endian, strings are NUL-padded.
struct Settings {
  uint8_t ip[4], portBytes[2];
  char ssid[33], password[64];
  uint8_t key[32];

  uint16_t port() const { return uint16_t(portBytes[0]) << 8 | portBytes[1]; }

  bool valid() const {
    bool lan = ip[0] == 10 || (ip[0] == 172 && ip[1] >= 16 && ip[1] <= 31) ||
               (ip[0] == 192 && ip[1] == 168);
    uint8_t any = 0;
    for (auto b : key)
      any |= b;
    return lan && port() >= 1024 && any && ssid[0] && !ssid[32] &&
           !password[63] && strlen(password) >= 8;
  }
};
static_assert(sizeof(Settings) == 135, "pairing wire layout changed");

// USB only. The CRC detects interrupted or corrupted writes.
inline bool parse(const char *s, size_t n, Settings &dst) {
  if (n != 2 + 2 * sizeof(dst) + 5 || s[0] != 'P' || s[1] != '1' ||
      s[n - 5] != '*' || matrix::hexValue(s + n - 4) != matrix::crc(s, n - 5))
    return false;
  auto *p = reinterpret_cast<uint8_t *>(&dst);
  for (size_t i = 0; i < sizeof(dst); ++i) {
    int b = matrix::hexValue(s + 2 + 2 * i, 2);
    if (b < 0)
      return false;
    p[i] = static_cast<uint8_t>(b);
  }
  return dst.valid();
}
} // namespace pairing
