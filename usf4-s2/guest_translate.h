// Replaces REX_PHYS_HOST_OFFSET on Switch 2: folds the 0xC0000000 and 0xE0000000
// mirrors onto 0xA0000000, so one flat 3 GiB block backs the guest.
// Returns a signed offset to add to (u32)addr.
#pragma once
#include <stdint.h>

static inline int64_t rex_s2_offset(uint32_t a)
{
    if (__builtin_expect(a < 0xC0000000u, 1))
        return 0;
    uint32_t t = 0xA0000000u + (a & 0x1FFFFFFFu) + (a >= 0xE0000000u ? 0x1000u : 0u);
    return (int64_t)t - (int64_t)a;
}
#define REX_PHYS_HOST_OFFSET(addr) rex_s2_offset((uint32_t)(addr))
