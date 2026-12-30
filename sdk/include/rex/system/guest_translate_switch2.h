// Switch 2: one flat 3 GiB block backs the guest. Mirrored ranges are folded in software.
#pragma once
#include <stdint.h>

static inline uint32_t rex_s2_guest(uint32_t a) {
  if (__builtin_expect(a < 0x7F000000u, 1)) return a;
  if (a < 0x7FC00000u) return 0xA0000000u + (a - 0x7F000000u);  // GPU writeback: physical
  if (a < 0x90000000u) return a;                                // MMIO, image
  if (a < 0xA0000000u) return a - 0x10000000u;                  // image mirror
  if (a < 0xC0000000u) return a;                                // physical, canonical
  if (a < 0xE0000000u) return a - 0x20000000u;                  // physical mirror
  return a - 0x40000000u + 0x1000u;                             // physical mirror, +4 KiB
}

static inline int64_t rex_s2_offset(uint32_t a) {
  return (int64_t)rex_s2_guest(a) - (int64_t)a;
}
