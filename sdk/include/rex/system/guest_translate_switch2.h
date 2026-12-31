// Switch 2: one flat 3 GiB block backs the guest. Mirrored ranges are folded in software.
#pragma once
#include <stdint.h>

// One entry per 4 MiB of guest space: what to add (mod 2^32) to get the canonical address.
// A table keeps each access to a few instructions; a compare chain doubled the code size.
struct RexS2Table {
  uint32_t delta[1024];
};
constexpr RexS2Table RexS2MakeTable() {
  RexS2Table t{};
  for (uint32_t i = 0; i < 1024; ++i) {
    const uint32_t a = i << 22;
    uint32_t d = 0;                                             // identity
    if (a >= 0x7F000000u && a < 0x7FC00000u) d = 0x21000000u;   // GPU writeback -> 0xA0000000
    else if (a >= 0x90000000u && a < 0xA0000000u) d = 0u - 0x10000000u;  // image mirror
    else if (a >= 0xC0000000u && a < 0xE0000000u) d = 0u - 0x20000000u;  // physical mirror
    else if (a >= 0xE0000000u) d = 0u - 0x40000000u + 0x1000u;  // physical mirror, +4 KiB
    t.delta[i] = d;
  }
  return t;
}
inline constexpr RexS2Table kRexS2Table = RexS2MakeTable();

static inline uint32_t rex_s2_guest(uint32_t a) {
#if !defined(__SWITCH2__) && defined(__SWITCH__)
  return a;  // Switch 1 keeps its aliased views
#else
  return a + kRexS2Table.delta[a >> 22];
#endif
}

static inline int64_t rex_s2_offset(uint32_t a) {
  return (int64_t)rex_s2_guest(a) - (int64_t)a;
}
