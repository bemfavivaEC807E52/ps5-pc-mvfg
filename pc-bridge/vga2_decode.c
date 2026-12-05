#include "lz4.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define VGA2_API __declspec(dllexport)
#define MAX_W 320u
#define MAX_H 180u
#define STRIP_ROWS 32u
#define CELL_BYTES 6u
#define STRIP_BYTES (MAX_W * STRIP_ROWS * CELL_BYTES)
#define STRIP_HEADER 8u

static uint32_t read_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}

static void write_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static int valid_grid(uint32_t gw, uint32_t gh)
{
    return gw > 0 && gw <= MAX_W && gh > 0 && gh <= MAX_H;
}

static int lz4_length(const uint8_t **src, const uint8_t *end, size_t *length)
{
    if (*length == 15)
    {
        uint8_t extra;
        do
        {
            if (*src == end)
                return 0;
            extra = *(*src)++;
            *length += extra;
        } while (extra == 255);
    }
    return 1;
}

/* LZ4_decompress_safe can accept an offset of zero in a padded block.
 * Enforce the block format before calling the library's fast decoder. */
static int valid_lz4_block(const uint8_t *src, uint32_t comp, uint32_t raw)
{
    const uint8_t *const end = src + comp;
    size_t produced = 0;
    int matched = 0;
    while (src < end)
    {
        const uint8_t token = *src++;
        size_t literals = token >> 4;
        if (!lz4_length(&src, end, &literals) || literals > (size_t)(end - src) || literals > raw - produced)
            return 0;
        src += literals;
        produced += literals;
        if (src == end)
            return produced == raw && (!matched || literals >= 5);
        if (end - src < 2 || raw - produced < 12)
            return 0;

        const uint32_t offset = (uint32_t)src[0] | ((uint32_t)src[1] << 8);
        src += 2;
        size_t match = token & 15;
        if (!offset || offset > produced || !lz4_length(&src, end, &match) || match + 4 > raw - produced - 5)
            return 0;
        produced += match + 4;
        matched = 1;
    }
    return 0;
}

VGA2_API int vga2_decode_strips(const uint8_t *src, size_t src_len, uint32_t gw,
                               uint32_t gh, uint8_t *dst, size_t dst_len)
{
    if (!src || !dst || !valid_grid(gw, gh) || dst_len != (size_t)gw * gh * CELL_BYTES)
        return -1;

    uint8_t planes[STRIP_BYTES];
    for (uint32_t y = 0; y < gh; y += STRIP_ROWS)
    {
        if (src_len < STRIP_HEADER)
            return -2;
        const uint32_t rows = gh - y < STRIP_ROWS ? gh - y : STRIP_ROWS;
        const uint32_t cells = rows * gw;
        const uint32_t raw = read_be32(src);
        const uint32_t comp = read_be32(src + 4);
        src += STRIP_HEADER;
        src_len -= STRIP_HEADER;
        const uint32_t stored = comp ? comp : raw;
        if (raw != cells * CELL_BYTES || comp >= raw || stored > src_len)
            return -3;

        const uint8_t *plane_data = src;
        if (comp)
        {
            if (!valid_lz4_block(src, comp, raw) ||
                LZ4_decompress_safe((const char *)src, (char *)planes, (int)comp, (int)raw) != (int)raw)
                return -4;
            plane_data = planes;
        }
        const uint8_t *p[CELL_BYTES];
        for (unsigned b = 0; b < CELL_BYTES; ++b)
            p[b] = plane_data + b * cells;
        for (uint32_t row = 0; row < rows; ++row)
        {
            uint8_t previous[CELL_BYTES] = {0};
            for (uint32_t x = 0; x < gw; ++x)
            {
                for (unsigned b = 0; b < CELL_BYTES; ++b)
                    dst[b] = (previous[b] ^= *p[b]++);
                dst += CELL_BYTES;
            }
        }
        src += stored;
        src_len -= stored;
    }
    return src_len ? -5 : 0;
}

VGA2_API int vga2_encode_strips(const uint8_t *src_cells6, uint32_t gw, uint32_t gh,
                               uint8_t *dst, size_t dst_cap, size_t *out_len)
{
    if (!out_len)
        return -1;
    *out_len = 0;
    if (!src_cells6 || !dst || !valid_grid(gw, gh))
        return -1;

    uint8_t planes[STRIP_BYTES];
    char compressed[LZ4_COMPRESSBOUND(STRIP_BYTES)];
    size_t pos = 0;
    for (uint32_t y = 0; y < gh; y += STRIP_ROWS)
    {
        const uint32_t rows = gh - y < STRIP_ROWS ? gh - y : STRIP_ROWS;
        const uint32_t cells = rows * gw;
        const uint32_t raw = cells * CELL_BYTES;
        uint8_t *p[CELL_BYTES];
        for (unsigned b = 0; b < CELL_BYTES; ++b)
            p[b] = planes + b * cells;
        for (uint32_t row = 0; row < rows; ++row)
        {
            uint8_t previous[CELL_BYTES] = {0};
            for (uint32_t x = 0; x < gw; ++x)
            {
                for (unsigned b = 0; b < CELL_BYTES; ++b)
                {
                    *p[b]++ = src_cells6[b] ^ previous[b];
                    previous[b] = src_cells6[b];
                }
                src_cells6 += CELL_BYTES;
            }
        }

        const int n = LZ4_compress_default((const char *)planes, compressed, (int)raw,
                                           LZ4_compressBound((int)raw));
        const uint32_t comp = n > 0 && (uint32_t)n < raw ? (uint32_t)n : 0;
        const uint32_t stored = comp ? comp : raw;
        if (dst_cap - pos < STRIP_HEADER + stored)
            return -2;
        write_be32(dst + pos, raw);
        write_be32(dst + pos + 4, comp);
        memcpy(dst + pos + STRIP_HEADER, comp ? (const void *)compressed : planes, stored);
        pos += STRIP_HEADER + stored;
    }
    *out_len = pos;
    return 0;
}
