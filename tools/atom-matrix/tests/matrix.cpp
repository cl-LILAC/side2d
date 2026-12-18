#include "../src/matrix.h"
#include "../src/pairing.h"
#include <cassert>
#include <cstdio>
#include <string>
using namespace matrix;

static bool feed(Snapshot &s, std::string v) {
  char check[6];
  snprintf(check, sizeof(check), "*%04X", crc(v.data(), v.size()));
  v += check;
  return s.accept(v.data(), v.size());
}

int main() {
  pairing::Settings settings{};
  char wire[279] = {};
  // Match Python's packed record without using real network credentials.
  unsigned char pair[135] = {10, 0, 0, 7, 0x22, 0x55, 'a'};
  memset(pair + 39, 'x', 8);
  memset(pair + 103, 1, 32);
  memcpy(wire, "P1", 2);
  for (int i = 0; i < 135; ++i)
    snprintf(wire + 2 + i * 2, 3, "%02X", pair[i]);
  snprintf(wire + 272, 6, "*%04X", crc(wire, 272));
  assert(pairing::parse(wire, 277, settings) && settings.port() == 8789);
  assert(settings.ssid[0] == 'a' && strlen(settings.password) == 8);
  assert(!pairing::parse(wire, 2, settings));
  wire[3] = '2';
  assert(!pairing::parse(wire, 277, settings));
  settings.ip[0] = 0;
  assert(!settings.valid());
  Snapshot s;
  assert(crc("123456789", 9) == 0x29b1);
  assert(s.accept("S2000364LAwAwAwAiAiAuCiCw*216A", 30));
  assert(s.seq == 3 && s.count == 8 && !s.partial);
  assert(!s.accept("S2000364LAwAwAwAiAiAuCiCw*216B", 30));
  assert(!feed(s, "S2000564LAv") && !feed(s, "S2ZZZZ64LAi") &&
         !feed(s, "S2000164LA"));
  assert(!feed(s, "S2000264PAi!w"));
  assert(s.seq == 3 && s.count == 8);
  assert(!feed(s, "S2000065L") && !feed(s, "S2000000L"));
  assert(feed(s, "S2000032LAi") && s.brightness == 50);
  View v;
  char out[26];
  assert(feed(s, "S2000064L"));
  assert(!v.select(s, out) && std::string(out) == std::string(25, '.'));
  std::string full = "S2FFFF64P";
  for (int i = 0; i < 256; ++i)
    full += (i == 0 ? "Aa" : i == 25 ? "Ba" : "Ai");
  assert(feed(s, full) && s.count == 256 && s.partial);
  assert(!feed(s, full + "Ai") && s.count == 256);
  assert(v.select(s, out) && std::string(out) == "a" + std::string(24, 'i'));
  Button b;
  auto key = [&](bool pressed, uint32_t now) {
    b.sample(pressed, now, v, s);
    b.sample(pressed, now + 25, v, s);
  };
  key(true, 100);
  key(false, 210);
  key(false, 550);
  assert(v.mode == '?' && !v.select(s, out) &&
         std::string(out) == "aa" + std::string(23, '.'));
  key(true, 650);
  key(false, 720);
  key(true, 830);
  key(false, 950);
  assert(v.mode == 'A' && v.select(s, out));
  v.nextHost(s, 1000);
  assert(v.mode == 'B' && v.select(s, out) &&
         std::string(out) == "a" + std::string(24, '.'));
  v.expire(11000);
  assert(v.mode == '*');
  key(true, 15000);
  key(true, 15800);
  key(false, 16000);
  key(false, 16400);
  assert(v.dim && v.mode == '*');
  v.nextHost(s, 0xfffffff0u);
  v.expire(1);
  assert(v.mode == 'A');
  v.expire(10000);
  assert(v.mode == '*');
  RGB rgb[25];
  for (uint32_t t = 0; t < 18000; t += 23) {
    render("wiagu"
           "wiagu"
           "wiagu"
           "wiagu"
           "wiagu",
           t, false, false, true, true, rgb);
    for (auto c : rgb)
      assert(c.r <= 20 && c.g <= 20 && c.b <= 20);
  }
  render(out, 0, true, true, true, true, rgb);
  for (auto c : rgb)
    assert((c.r | c.g | c.b) == 0);
  render(out, 100, false, false, true, false, rgb);
  assert(rgb[0].r == 16 && rgb[6].r == 0 && rgb[24].r == 16);
  assert(color('w', 0, 0).b < color('w', 0, 1800).b);
  assert(color('a', 0, 0).r > color('a', 0, 250).r &&
         color('a', 0, 400).r > color('a', 0, 600).r);
  char blue[26] = "iiiiiiiiiiiiiiiiiiiiiiiii";
  render(blue, 1, false, false, false, false, rgb, 50);
  assert(rgb[0].b == 10);
  puts("matrix tests passed");
}
