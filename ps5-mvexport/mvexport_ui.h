#pragma once

#include <stdint.h>
#include <stdlib.h>
#include "vga3_codec.h"

namespace mv_ui {

// GTA VI UI targets documented by Swordpdf/ps5-mvfg (dcbprobe.inc, mvfg.inc).
constexpr uint64_t padded_bytes = 0x1fe0000ull;
static_assert(padded_bytes == 3840ull * 2176 * 4);

inline uint64_t base(const uint32_t *d)
{
    return (uint64_t(d[0]) << 8) | (uint64_t(d[1] & 0xffu) << 40);
}

inline bool known_descriptor(uint64_t direct_bytes, uint32_t rh, uint32_t *d)
{
    // Match native/one/patches.inc: 12438 MiB on Base, 13654 MiB on Pro.
    if (direct_bytes < (8ull << 30))
        return false;
    const uint64_t addr = direct_bytes >= (13056ull << 20) ? 0xfbdbf80000ull :
                          rh <= 1152 ? 0xfbe3880000ull : 0xfbdd080000ull;
    d[0] = uint32_t(addr >> 8);
    d[1] = 0xc3800000u | uint32_t((addr >> 40) & 0xffu);
    d[2] = 0x021bc3bfu;
    d[3] = 0x91b00facu;
    d[4] = 0u;
    d[5] = 0x00700000u;
    d[6] = 0x006b0000u;
    d[7] = uint32_t((addr + padded_bytes) >> 16);
    return true;
}

inline bool parse_descriptor(const char *p, uint32_t *d)
{
    for (int i = 0; i < 8; ++i)
    {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
            ++p;
        if (*p == '-' || *p == '+')
            return false;
        char *end = nullptr;
        const unsigned long long word = strtoull(p, &end, 16);
        if (end == p || word > UINT32_MAX)
            return false;
        d[i] = uint32_t(word);
        p = end;
    }
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
        ++p;
    return *p == '\0' && (d[1] & ~0xffu) == 0xc3800000u && d[2] == 0x021bc3bfu &&
           d[3] == 0x91b00facu && base(d) && base(d) <= (1ull << 40) - padded_bytes;
}

using Query = int (*)(void *, void **, void **, uint32_t *);

inline bool gpu_readable(Query query, uint64_t address, uint64_t bytes)
{
    if (!query || !address || !bytes || address > UINT64_MAX - bytes)
        return false;
    const uint64_t limit = address + bytes;
    uint64_t cursor = address;
    for (unsigned i = 0; i < 16 && cursor < limit; ++i)
    {
        void *start = nullptr, *end = nullptr;
        uint32_t prot = 0;
        if (query((void *)(uintptr_t)cursor, &start, &end, &prot) != 0 || !(prot & 0x10u) ||
            uintptr_t(start) > cursor || (i && uintptr_t(start) != cursor) || uintptr_t(end) <= cursor)
            return false;
        cursor = uintptr_t(end);
    }
    return cursor >= limit;
}

inline bool mapped(Query query, const uint32_t *d)
{
    return gpu_readable(query, base(d), padded_bytes) &&
           gpu_readable(query, uint64_t(d[7]) << 16, 0x10000ull);
}

inline uint32_t strong_cells(const uint32_t *words)
{
    // Only the high bit of a two-bit class locks a pixel in AuxFuse.
    uint32_t cells = 0;
    for (size_t i = 0; i < vga3::ui_raw_bytes / sizeof(uint32_t); ++i)
        cells += __builtin_popcount(words[i] & 0xaaaaaaaau);
    return cells;
}

inline uint32_t nonempty_cells(const uint32_t *words)
{
    uint32_t cells = 0;
    for (size_t i = 0; i < vga3::ui_raw_bytes / sizeof(uint32_t); ++i)
        cells += __builtin_popcount((words[i] | (words[i] >> 1)) & 0x55555555u);
    return cells;
}

} // namespace mv_ui
