#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

// Wire format: S2, sequence (4 hex), brightness (2 hex), L(ive) or P(artial),
// zero to 256 host/state pairs, '*', CRC-16/CCITT-FALSE (4 hex), newline.
namespace matrix {
constexpr char hosts[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
constexpr size_t limit = 256;
constexpr size_t maxLine = 14 + 2 * limit;
constexpr uint32_t timeoutMs = 5000;

inline uint16_t crc(const char *data, size_t n) {
  uint16_t v = 0xffff;
  while (n--) {
    v ^= uint16_t(uint8_t(*data++)) << 8;
    for (int i = 0; i < 8; ++i)
      v = (v & 0x8000) ? (v << 1) ^ 0x1021 : v << 1;
  }
  return v;
}

inline int hexValue(const char *s, int n = 4) {
  int v = 0;
  for (int i = 0; i < n; ++i) {
    const char *p = strchr("0123456789ABCDEF", s[i]);
    if (!s[i] || !p)
      return -1;
    v = v * 16 + (s[i] <= '9' ? s[i] - '0' : s[i] - 'A' + 10);
  }
  return v;
}

struct Snapshot {
  char pairs[limit * 2]{};
  size_t count = 0;
  uint16_t seq = 0;
  bool partial = false;
  int brightness = 100;
  bool accept(const char *s, size_t n) {
    if (n < 14 || n > maxLine || (n & 1) || s[0] != 'S' || s[1] != '2' ||
        (s[8] != 'P' && s[8] != 'L') || s[n - 5] != '*' ||
        hexValue(s + 2) < 0 || hexValue(s + n - 4) != crc(s, n - 5))
      return false;
    const int percent = hexValue(s + 6, 2);
    if (percent < 1 || percent > 100)
      return false;
    for (size_t i = 9; i < n - 5; i += 2) {
      if (!s[i] || !strchr(hosts, s[i]) || !s[i + 1] ||
          !strchr("wiaug", s[i + 1]))
        return false;
    }
    brightness = percent;
    seq = hexValue(s + 2);
    partial = s[8] == 'P';
    count = (n - 14) / 2;
    memcpy(pairs, s + 9, count * 2);
    return true;
  }
};

struct View {
  // '*' for the fleet, '?' for input only, or the selected host.
  char mode = '*';
  bool dim = false;
  uint32_t started = 0;

  void nextHost(const Snapshot &s, uint32_t now) {
    const char *start = strchr(hosts, mode);
    for (const char *p = start ? start + 1 : hosts; *p; ++p) {
      for (size_t i = 0; i < s.count; ++i) {
        if (s.pairs[2 * i] == *p) {
          mode = *p;
          started = now;
          return;
        }
      }
    }
    mode = '*';
  }

  void expire(uint32_t now) {
    if (mode != '*' && now - started >= 10000)
      mode = '*';
  }

  // A question outside the first 25 still gets an edge pulse. The
  // input view considers the entire feed, including other hosts.
  bool select(const Snapshot &s, char out[26]) const {
    size_t used = 0;
    bool hidden = false;
    for (size_t i = 0; i < s.count; ++i) {
      char host = s.pairs[2 * i], code = s.pairs[2 * i + 1];
      if (mode == '?' && code != 'a')
        continue;
      if ((mode != '*' && mode != '?' && mode != host) || used == 25) {
        if (code == 'a')
          hidden = true;
        continue;
      }
      out[used++] = code;
    }
    memset(out + used, '.', 25 - used);
    out[25] = 0;
    return hidden;
  }
};

struct Button {
  bool raw = false, pressed = false, held = false, pending = false;
  uint32_t changed = 0, down = 0, up = 0;
  void sample(bool low, uint32_t now, View &v, const Snapshot &s) {
    if (low != raw) {
      raw = low;
      changed = now;
    }
    if (now - changed >= 25 && pressed != raw) {
      pressed = raw;
      if (pressed) {
        down = now;
        held = false;
      } else if (!held) {
        if (pending) {
          pending = false;
          v.nextHost(s, now);
        } else {
          up = now;
          pending = true;
        }
      }
    }
    if (pressed && !held && now - down >= 800) {
      held = true;
      pending = false;
      v.dim = !v.dim;
    }
    if (!pressed && pending && now - up >= 310) {
      pending = false;
      v.mode = v.mode == '?' ? '*' : '?';
      v.started = now;
    }
  }
};

// Values below are actual LED channel levels (out of 255). Never exceed
// the Atom Matrix manufacturer's recommended maximum brightness of 20.
struct RGB {
  uint8_t r, g, b;
};
inline RGB color(char state, int index, uint32_t now) {
  switch (state) {
  case 'w': {
    const uint32_t p = (now + index * 1399u) % 3600;
    const uint32_t t = p < 1800 ? p : 3600 - p;
    const uint8_t b = 9 + (t * 11 / 1800);
    return {0, b, b};
  }
  case 'a': {
    const uint32_t p = now % 2600;
    return p < 190 || (p >= 360 && p < 550) ? RGB{20, 10, 0} : RGB{8, 3, 0};
  }
  case 'i':
    return {1, 3, 20};
  case 'u':
    return {18, 1, 20};
  case 'g':
    return {0, 20, 3};
  case 'x':
    return {10, 0, 0};
  default:
    return {0, 0, 0};
  }
}

inline void render(const char *states, uint32_t now, bool dim, bool blank,
                   bool hidden, bool partial, RGB out[25], int percent = 100) {
  for (int i = 0; i < 25; ++i) {
    RGB c = color(states[i], i, now);
    const bool edge = i < 5 || i >= 20 || i % 5 == 0 || i % 5 == 4;
    if (hidden && edge && now % 6000 < 320)
      c = {16, 6, 0};
    // A short pair of red corner marks warns of missing fleet data.
    if (partial && (i == 20 || i == 24) && now % 8000 >= 7600)
      c = {9, 0, 0};
    if (percent < 100) {
      c.r = (c.r * percent + 50) / 100;
      c.g = (c.g * percent + 50) / 100;
      c.b = (c.b * percent + 50) / 100;
    }
    if (dim) {
      c.r = (c.r + 3) / 4;
      c.g = (c.g + 3) / 4;
      c.b = (c.b + 3) / 4;
    }
    out[i] = blank ? RGB{0, 0, 0} : c;
  }
}
} // namespace matrix
