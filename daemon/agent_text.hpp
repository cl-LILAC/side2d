#pragma once
#include "shared/protocol.hpp"
#include <algorithm>

namespace side2 {
// One literal line. No terminal controls, command prefixes, keyboard escapes,
// directional overrides, or secondary lines inside a submit operation.
inline bool valid_agent_text(std::string_view text) {
  if (text.empty() || text.size() > 2048 || !valid_utf8(text))
    return false;
  auto first = static_cast<unsigned char>(text.front());
  if (first < 128 &&
      !(('A' <= first && first <= 'Z') || ('a' <= first && first <= 'z') ||
        ('0' <= first && first <= '9')))
    return false;
  for (size_t i = 0; i < text.size();) {
    uint32_t cp = static_cast<unsigned char>(text[i++]);
    if (cp >= 128) {
      unsigned n = cp < 224 ? 1 : (cp < 240 ? 2 : 3);
      cp &= 0x7f >> (n + 1);
      for (unsigned j = 0; j < n; ++j)
        cp = cp << 6 | (text[i++] & 0x3f);
    }
    if (cp < 32 || (cp >= 0x7f && cp <= 0xa0) || cp == 0x1680 ||
        (cp >= 0x2000 && cp <= 0x200f) || (cp >= 0x2028 && cp <= 0x202f) ||
        (cp >= 0x205f && cp <= 0x206f) || cp == 0x3000 || cp == 0xfeff)
      return false;
  }
  return true;
}
} // namespace side2
