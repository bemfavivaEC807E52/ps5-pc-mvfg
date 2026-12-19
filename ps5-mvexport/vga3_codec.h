#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "lz4.h"

namespace vga3 {

constexpr uint32_t legacy_width = 320, legacy_height = 180, legacy_sparse_limit = 4096;
constexpr uint32_t v5_width = 480, v5_height = 270;
constexpr uint32_t max_width = 640, max_height = 360;
static_assert(v5_width <= max_width && v5_height <= max_height);
constexpr uint32_t v5_sparse_limit = 12288, v5_sparse_cell_bytes = 11;
// VGA5.5 carries up to a quarter of the 480x270 map and ranks the cells of a
// map that is still too large.
constexpr uint32_t v55_sparse_limit = 32768;
// What a VGA5.5 or VGA5.6 sender keeps of a map. A frame of 32768 cells took
// long enough to encode and send that the receiver lost its place in the
// stream; the wire format and the receiver still hold v55_sparse_limit.
constexpr uint32_t v56_sparse_limit = 16384;
static_assert(v56_sparse_limit <= v55_sparse_limit);
// A mixed VGA5 cell is neither bad nor all sentinel, and the exporter keeps
// its colour hint in those two bits of w1: 0 none, 1 the near layer is the
// darker, 2 the near layer is the brighter, 3 colour does not tell them apart.
constexpr uint32_t sparse_hint_shift = 30;
// VGA5.6 ends the sparse block with the hints of the cells it sends: two bits
// each in wire order, four cells to a byte from bit 0. Bit 7 of the section
// mask says the plane is there.
constexpr uint16_t section_sparse_hints = 0x0080;
constexpr uint32_t sparse_hint_bytes(uint32_t count)
{
    return (count + 3) / 4;
}
constexpr uint32_t strip_rows = 32;
constexpr uint32_t fingerprint_width = 16;
constexpr uint32_t fingerprint_height = 9;
constexpr size_t fingerprint_bytes = fingerprint_width * fingerprint_height;
constexpr size_t primary_bytes_bound(uint32_t width, uint32_t height)
{
    return width * height * 6 + ((height + strip_rows - 1) / strip_rows) * 8;
}
constexpr size_t max_primary_bytes = primary_bytes_bound(max_width, max_height);
constexpr uint32_t ui_width = 960, ui_height = 540, ui_bpp = 2;
constexpr size_t ui_raw_bytes = (ui_width * ui_height * ui_bpp) / 8;
constexpr size_t max_vga3_payload = 8 + fingerprint_bytes + primary_bytes_bound(legacy_width, legacy_height) +
    8 + legacy_sparse_limit * 9;
constexpr size_t max_payload = max_vga3_payload + 16 + ui_raw_bytes;
constexpr size_t max_vga5_payload = 8 + fingerprint_bytes + max_primary_bytes +
    8 + v5_sparse_limit * v5_sparse_cell_bytes + 16 + ui_raw_bytes;
static_assert(ui_raw_bytes == 129600 && max_payload == 512288 && max_vga5_payload == 1647440);
// VGA5.4 appends one fixed block of per-frame metadata after every other section.
constexpr size_t frame_ext_bytes = 8;
constexpr uint8_t frame_ext_version = 1;
constexpr size_t max_vga54_payload = max_vga5_payload + frame_ext_bytes;
// VGA5.5 adds the floor of a truncated sparse map to that block.
constexpr size_t frame_ext55_bytes = 10;
constexpr uint8_t frame_ext55_version = 2;
constexpr uint8_t frame_ext_flag_sky_only_trunc = 0x01;
constexpr size_t max_vga55_payload = max_vga5_payload +
    (v55_sparse_limit - v5_sparse_limit) * v5_sparse_cell_bytes + frame_ext55_bytes;
static_assert(max_vga55_payload == 1872730);
constexpr size_t max_vga56_payload = max_vga55_payload + sparse_hint_bytes(v55_sparse_limit);
static_assert(max_vga56_payload == 1880922);
// VGA5 datagrams leave in batches of four, paced to this rate on the wire.
constexpr uint64_t udp_pace_bytes_per_second = 100000000; // 800 Mbit/s
// Ticks after the first datagram of a frame at which wire_bytes have left.
constexpr uint64_t pace_ticks(uint64_t wire_bytes, uint64_t ticks_per_second)
{
    return wire_bytes * ticks_per_second / udp_pace_bytes_per_second;
}

constexpr uint8_t has_luma_fp = 0x04;
constexpr uint8_t has_sparse_bg = 0x08;
constexpr uint8_t has_ui_mask = 0x10;
constexpr uint8_t has_sparse_mask16 = 0x20;
constexpr uint8_t has_sparse_truncated = 0x40;
constexpr uint8_t has_frame_ext = 0x80;
constexpr uint32_t cell_has_sparse_bg = 0x80000000u;

struct Cell {
    uint32_t w0, w1, w2, w3;
};
static_assert(sizeof(Cell) == 16);

struct Workspace {
    static constexpr size_t strip = strip_rows * max_width * 6;
    static constexpr size_t sparse = v55_sparse_limit * v5_sparse_cell_bytes + sparse_hint_bytes(v55_sparse_limit);
    uint8_t planes[strip > sparse ? strip : sparse];
};
static_assert(sizeof(Workspace::planes) == 368640 && legacy_sparse_limit * 9 <= sizeof(Workspace::planes));

struct Payload {
    size_t bytes;
    uint8_t flags;
    // VGA5 only. A truncated map holds every mixed cell whose sparse_rank is
    // at least sparse_floor. Zero when complete, 0xffff when it holds no such set.
    uint16_t sparse_floor;
    uint32_t sparse_hits; // mixed cells before the limit
    uint8_t ext_flags = 0;
};

inline void store_be16(uint8_t* out, uint16_t value)
{
    out[0] = uint8_t(value >> 8);
    out[1] = uint8_t(value);
}

inline void store_be32(uint8_t* out, uint32_t value)
{
    store_be16(out, uint16_t(value >> 16));
    store_be16(out + 2, uint16_t(value));
}

constexpr uint16_t zigzag_delta(uint16_t current, uint16_t previous)
{
    // The sign bit belongs to the 16-bit wrapping difference. Use unsigned
    // arithmetic for both shifts and for the sign mask.
    const uint32_t delta = uint16_t(current - previous);
    return uint16_t((delta << 1) ^ (0u - (delta >> 15)));
}

inline size_t encode_block(const uint8_t* planes, uint32_t raw_size, uint8_t* output, size_t capacity)
{
    if (capacity < size_t(raw_size) + 8)
        return 0;
    // Keep the original VGA2 compressor mode when its full bound fits.
    const int bound = LZ4_compressBound(int(raw_size));
    const int destination = capacity - 8 >= size_t(bound) ? bound : int(raw_size);
    const int compressed = LZ4_compress_default(reinterpret_cast<const char*>(planes),
        reinterpret_cast<char*>(output + 8), int(raw_size), destination);
    const bool use_compressed = compressed > 0 && uint32_t(compressed) < raw_size;
    store_be32(output, raw_size);
    store_be32(output + 4, use_compressed ? uint32_t(compressed) : 0u);
    if (use_compressed)
        return size_t(compressed) + 8;
    memcpy(output + 8, planes, raw_size);
    return size_t(raw_size) + 8;
}

template<bool ZigZag>
inline size_t encode_primary_strips(const Cell* cells, uint32_t gw, uint32_t gh, uint8_t* output,
                                    size_t capacity, Workspace& workspace)
{
    if (!cells || !output || !gw || gw > (ZigZag ? max_width : legacy_width) ||
        !gh || gh > (ZigZag ? max_height : legacy_height))
        return 0;

    size_t position = 0;
    for (uint32_t y = 0; y < gh; y += strip_rows)
    {
        const uint32_t rows = gh - y < strip_rows ? gh - y : strip_rows;
        const uint32_t count = rows * gw;
        uint8_t* const p0 = workspace.planes;
        uint8_t* const p1 = p0 + count;
        uint8_t* const p2 = p1 + count;
        uint8_t* const p3 = p2 + count;
        uint8_t* const p4 = p3 + count;
        uint8_t* const p5 = p4 + count;
        for (uint32_t row = 0; row < rows; ++row)
        {
            uint16_t previous_x = 0, previous_y = 0, previous_depth = 0;
            for (uint32_t x = 0; x < gw; ++x)
            {
                const Cell& cell = cells[(y + row) * gw + x];
                const uint16_t mx = uint16_t(cell.w0);
                const uint16_t my = uint16_t(cell.w0 >> 16);
                const uint16_t depth = uint16_t(cell.w1);
                const uint16_t dx = ZigZag ? zigzag_delta(mx, previous_x) : uint16_t(mx ^ previous_x);
                const uint16_t dy = ZigZag ? zigzag_delta(my, previous_y) : uint16_t(my ^ previous_y);
                const uint16_t dd = ZigZag ? zigzag_delta(depth, previous_depth) : uint16_t(depth ^ previous_depth);
                const uint32_t offset = row * gw + x;
                p0[offset] = uint8_t(dx);
                p1[offset] = uint8_t(dx >> 8);
                p2[offset] = uint8_t(dy);
                p3[offset] = uint8_t(dy >> 8);
                p4[offset] = uint8_t(dd);
                p5[offset] = uint8_t(dd >> 8);
                previous_x = mx;
                previous_y = my;
                previous_depth = depth;
            }
        }
        const size_t bytes = encode_block(workspace.planes, count * 6, output + position, capacity - position);
        if (!bytes)
            return 0;
        position += bytes;
    }
    return position;
}

inline void make_fingerprint(const Cell* cells, uint32_t gw, uint32_t gh, uint8_t* output)
{
    for (uint32_t fy = 0; fy < fingerprint_height; ++fy)
    {
        const uint32_t y0 = fy * gh / fingerprint_height;
        uint32_t y1 = (fy + 1) * gh / fingerprint_height;
        if (y1 == y0)
            ++y1;
        for (uint32_t fx = 0; fx < fingerprint_width; ++fx)
        {
            const uint32_t x0 = fx * gw / fingerprint_width;
            uint32_t x1 = (fx + 1) * gw / fingerprint_width;
            if (x1 == x0)
                ++x1;
            uint32_t sum = 0;
            for (uint32_t y = y0; y < y1; ++y)
                for (uint32_t x = x0; x < x1; ++x)
                    sum += (cells[y * gw + x].w1 >> 16) & 0x3fffu;
            const uint32_t denominator = (y1 - y0) * (x1 - x0) * 16383u;
            // A bright 40x40 VGA5 tile exceeds 32 bits when scaled to 255.
            output[fy * fingerprint_width + fx] = uint8_t((sum * 255ull + denominator / 2) / denominator);
        }
    }
}

// The CRC-32 of a datagram's header and payload (IEEE 802.3, reflected), eight
// bytes to a step: a frame of 400 KB is summed before its first datagram leaves.
struct CrcTables {
    uint32_t t[8][256];
};
constexpr CrcTables make_crc_tables()
{
    CrcTables tables{};
    for (uint32_t i = 0; i < 256; ++i)
    {
        uint32_t c = i;
        for (int bit = 0; bit < 8; ++bit)
            c = (c & 1u) ? (0xedb88320u ^ (c >> 1)) : (c >> 1);
        tables.t[0][i] = c;
    }
    for (uint32_t k = 1; k < 8; ++k)
        for (uint32_t i = 0; i < 256; ++i)
            tables.t[k][i] = tables.t[0][tables.t[k - 1][i] & 255u] ^ (tables.t[k - 1][i] >> 8);
    return tables;
}
inline constexpr CrcTables crc_tables = make_crc_tables();
static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__);
inline uint32_t crc32(uint32_t crc, const uint8_t* data, size_t size)
{
    const auto& t = crc_tables.t;
    uint32_t c = ~crc;
    for (; size >= 8; data += 8, size -= 8)
    {
        uint32_t lo, hi;
        memcpy(&lo, data, 4);
        memcpy(&hi, data + 4, 4);
        lo ^= c;
        c = t[7][lo & 255u] ^ t[6][(lo >> 8) & 255u] ^ t[5][(lo >> 16) & 255u] ^ t[4][lo >> 24] ^
            t[3][hi & 255u] ^ t[2][(hi >> 8) & 255u] ^ t[1][(hi >> 16) & 255u] ^ t[0][hi >> 24];
    }
    for (; size; ++data, --size)
        c = t[0][(c ^ *data) & 255u] ^ (c >> 8);
    return ~c;
}

// Whether the closest and the farthest texel of a VGA5 cell lie 8% apart in
// depth and 1.5 render pixels apart in motion: the exporter's first test for a
// mixed cell and, until VGA5.7, its only one. From the cell's words, so depth
// counts in 16-bit steps. For statistics: how many cells VGA5.7 turns away.
inline bool layer_pair(const Cell& cell)
{
    if ((cell.w3 >> 16) != 0xffffu)
        return true;
    if (cell.w1 >> 30)
        return false; // bad or sentinel
    const int32_t best = int32_t(cell.w1 & 0xffffu), far_depth = int32_t(cell.w3 & 0xffffu);
    const int32_t dx = int32_t(int16_t(cell.w0)) - int32_t(int16_t(cell.w2));
    const int32_t dy = int32_t(int16_t(cell.w0 >> 16)) - int32_t(int16_t(cell.w2 >> 16));
    // 0.0005 of the depth range is 32.77 steps; 1.5 pixels are 24 sixteenths.
    const int32_t apart = best * 2 > 819 ? best * 2 : 819;
    return (best - far_depth) * 25 > apart && int64_t(dx) * dx + int64_t(dy) * dy > 576;
}

// Four times the squared motion difference between a mixed cell's two layers,
// in render pixels and capped at 16 bits. Without its far layer a cell moves
// its background by that difference, so a truncated VGA5 map keeps the cells
// where it is largest.
inline uint32_t sparse_rank(const Cell& cell)
{
    const int64_t dx = int32_t(int16_t(cell.w0)) - int32_t(int16_t(cell.w2));
    const int64_t dy = int32_t(int16_t(cell.w0 >> 16)) - int32_t(int16_t(cell.w2 >> 16));
    const uint64_t rank = uint64_t(dx * dx + dy * dy) >> 6;
    return rank < 0xffffu ? uint32_t(rank) : 0xffffu;
}

inline bool is_sky_backed(const Cell& cell)
{
    return (cell.w3 & 0xffffu) == 0;
}

template<bool Mask16>
inline Payload encode_layers(const Cell* cells, uint32_t gw, uint32_t gh, uint8_t* output,
                             size_t capacity, Workspace& workspace, uint32_t sparse_limit, bool hints = false,
                             bool prioritize_non_sky = false)
{
    constexpr size_t primary_offset = 8 + fingerprint_bytes;
    constexpr uint32_t sparse_bytes_per_cell = Mask16 ? v5_sparse_cell_bytes : 9u;
    if (capacity <= primary_offset || !cells || !output || !gw || gw > (Mask16 ? max_width : legacy_width) ||
        !gh || gh > (Mask16 ? max_height : legacy_height) ||
        sparse_limit > (Mask16 ? v55_sparse_limit : legacy_sparse_limit) || (hints && !Mask16))
        return {};
    const size_t primary_bytes = encode_primary_strips<true>(
        cells, gw, gh, output + primary_offset, capacity - primary_offset, workspace);
    if (!primary_bytes)
        return {};

    // In VGA5 every high bit of w3 is a depth bit. All-FG is the sole sentinel.
    const auto eligible = [](const Cell& cell) {
        return Mask16 ? (cell.w3 >> 16) != 0xffffu : (cell.w3 & cell_has_sparse_bg) != 0;
    };
    uint32_t hits = 0;
    uint32_t non_sky_hits = 0;
    for (uint32_t i = 0; i < gw * gh; ++i)
    {
        const bool mixed = eligible(cells[i]);
        hits += mixed;
        if (prioritize_non_sky)
            non_sky_hits += mixed && !is_sky_backed(cells[i]);
    }
    const uint32_t count = hits < sparse_limit ? hits : sparse_limit;
    // Every rank at or above floor is sent, and tie_keep of the tie_total
    // cells one below it. Legacy maps and complete maps are all one tie.
    uint32_t floor = 1, tie_keep = count, tie_total = hits;
    const bool ranked = Mask16 && hits > sparse_limit;
    // Reserving every non-sky entry leaves the same floor guarantee for
    // both classes. If they alone overflow, rank the whole map as before.
    const bool sky_only = prioritize_non_sky && ranked && non_sky_hits <= sparse_limit;
    const uint32_t budget = sky_only ? sparse_limit - non_sky_hits : sparse_limit;
    const auto competes = [&](const Cell& cell) {
        return eligible(cell) && (!sky_only || is_sky_backed(cell));
    };
    if (ranked && !budget)
        floor = 0x10000u; // no rank promised, including saturated 0xffff
    else if (ranked)
    {
        // Radix select the budget highest ranks, high byte first.
        uint32_t coarse[256] = {}, fine[256] = {};
        for (uint32_t i = 0; i < gw * gh; ++i)
            if (competes(cells[i]))
                ++coarse[sparse_rank(cells[i]) >> 8];
        uint32_t above = 0, high = 255, low = 255;
        while (above + coarse[high] <= budget)
            above += coarse[high--];
        for (uint32_t i = 0; i < gw * gh; ++i)
            if (competes(cells[i]) && (sparse_rank(cells[i]) >> 8) == high)
                ++fine[sparse_rank(cells[i]) & 255u];
        while (above + fine[low] <= budget)
            above += fine[low--];
        floor = ((high << 8) | low) + 1;
        tie_keep = budget - above;
        tie_total = fine[low];
    }
    size_t position = primary_offset + primary_bytes;
    // A map with no cell has no block to end with a plane of hints.
    const bool hinted = hints && count;
    if (count)
    {
        const uint32_t cell_planes = sparse_bytes_per_cell * count;
        if (hinted)
            memset(workspace.planes + cell_planes, 0, sparse_hint_bytes(count));
        uint32_t accumulator = 0, entry = 0, previous_idx = 0;
        for (uint32_t i = 0; i < gw * gh; ++i)
        {
            const Cell& cell = cells[i];
            if (!eligible(cell))
                continue;
            const bool reserved = sky_only && !is_sky_backed(cell);
            if (!reserved && ranked && !budget)
                continue;
            const uint32_t rank = ranked && !reserved ? sparse_rank(cell) : 0;
            if (!reserved && rank + 1 < floor)
                continue;
            if (!reserved && rank + 1 == floor)
            {
                // Select an evenly distributed subset while retaining wire order.
                accumulator += tie_keep;
                if (accumulator < tie_total)
                    continue;
                accumulator -= tie_total;
            }
            const uint32_t delta = i - previous_idx;
            previous_idx = i;
            workspace.planes[entry] = uint8_t(delta);
            workspace.planes[count + entry] = uint8_t(delta >> 8);
            if constexpr (Mask16)
                workspace.planes[2 * count + entry] = uint8_t(delta >> 16);
            uint8_t* const far = workspace.planes + (Mask16 ? 3u : 2u) * count + entry;
            far[0] = uint8_t(cell.w2);
            far[count] = uint8_t(cell.w2 >> 8);
            far[2 * count] = uint8_t(cell.w2 >> 16);
            far[3 * count] = uint8_t(cell.w2 >> 24);
            far[4 * count] = uint8_t(cell.w3);
            far[5 * count] = uint8_t(cell.w3 >> 8);
            far[6 * count] = uint8_t((cell.w3 >> 16) & (Mask16 ? 0xffu : 0xfu));
            if constexpr (Mask16)
                far[7 * count] = uint8_t(cell.w3 >> 24);
            if (hinted)
                workspace.planes[cell_planes + entry / 4] |=
                    uint8_t((cell.w1 >> sparse_hint_shift) << (2 * (entry % 4)));
            ++entry;
        }
        const size_t sparse_bytes = encode_block(workspace.planes,
                                                 cell_planes + (hinted ? sparse_hint_bytes(count) : 0u),
                                                 output + position, capacity - position);
        if (!sparse_bytes)
            return {};
        position += sparse_bytes;
    }
    const uint8_t flags = has_luma_fp | (count ? has_sparse_bg : 0) | (Mask16 ? has_sparse_mask16 : 0) |
                          (Mask16 && hits > sparse_limit ? has_sparse_truncated : 0);
    // Subflag 0 is primary. Each additional section uses its outer flag shifted right once.
    // The outer flags are full, so only the section mask states the hints.
    store_be16(output, uint16_t(1u | (flags >> 1) | (hinted ? section_sparse_hints : 0u)));
    store_be16(output + 2, uint16_t(count));
    store_be32(output + 4, uint32_t(primary_bytes));
    make_fingerprint(cells, gw, gh, output + 8);
    return {position, flags, uint16_t(!ranked ? 0u : floor < 0xffffu ? floor : 0xffffu), hits,
            uint8_t(sky_only ? frame_ext_flag_sky_only_trunc : 0)};
}

// VGA4 and VGA5 use the same optional, little-endian packed UI words.
inline Payload append_ui(Payload payload, uint8_t* output, size_t capacity, const uint32_t* ui_words)
{
    if (!payload.bytes || !ui_words)
        return payload;
    if (capacity - payload.bytes < 16 + ui_raw_bytes)
        return {};
    auto* header = output + payload.bytes;
    store_be16(header, ui_width);
    store_be16(header + 2, ui_height);
    store_be16(header + 4, ui_bpp);
    store_be16(header + 6, 0);
    const auto bytes = encode_block(reinterpret_cast<const uint8_t*>(ui_words), uint32_t(ui_raw_bytes),
                                    header + 8, capacity - payload.bytes - 8);
    if (!bytes)
        return {};
    output[1] |= 0x08u;
    payload.flags |= has_ui_mask;
    payload.bytes += 8 + bytes;
    return payload;
}

inline Payload encode_vga3_payload(const Cell* cells, uint32_t gw, uint32_t gh, uint8_t* output,
                                   size_t capacity, Workspace& workspace)
{
    return encode_layers<false>(cells, gw, gh, output, capacity, workspace, legacy_sparse_limit);
}

inline Payload encode_vga4_payload(const Cell* cells, uint32_t gw, uint32_t gh, uint8_t* output,
                                   size_t capacity, Workspace& workspace, const uint32_t* ui_words)
{
    const auto prefix = encode_vga3_payload(cells, gw, gh, output, capacity, workspace);
    return append_ui(prefix, output, capacity, ui_words);
}

inline Payload encode_vga5_payload(const Cell* cells, uint32_t gw, uint32_t gh, uint8_t* output,
                                   size_t capacity, Workspace& workspace, const uint32_t* ui_words,
                                   uint32_t sparse_limit = v5_sparse_limit, bool hints = false,
                                   bool prioritize_non_sky = false)
{
    const auto prefix = encode_layers<true>(cells, gw, gh, output, capacity, workspace, sparse_limit, hints,
                                            prioritize_non_sky);
    return append_ui(prefix, output, capacity, ui_words);
}

// The centre of jittered render texel (i, j) samples the unjittered image at
// (i + 0.5 + x, j + 0.5 + y), in render pixels with +X right and +Y down.
struct FrameExt {
    int16_t jitter_x_q14, jitter_y_q14; // render pixels * 16384
    uint8_t upscaler;                   // 1 = fallback TAAU, 2 = PSSR
    uint8_t version = frame_ext_version; // frame_ext55_version also sends Payload::sparse_floor
};

// VGA5 only. The length and version close the block so a receiver can find it
// from the end of the payload, and a later version can add fields before them.
inline Payload append_frame_ext(Payload payload, uint8_t* output, size_t capacity, const FrameExt& ext)
{
    if (!payload.bytes)
        return payload;
    const bool with_floor = ext.version == frame_ext55_version;
    const size_t bytes = with_floor ? frame_ext55_bytes : frame_ext_bytes;
    if (!(payload.flags & has_sparse_mask16) || (payload.flags & has_frame_ext) ||
        (!with_floor && ext.version != frame_ext_version) ||
        capacity < payload.bytes || capacity - payload.bytes < bytes)
        return {};
    auto* block = output + payload.bytes;
    store_be16(block, uint16_t(ext.jitter_x_q14));
    store_be16(block + 2, uint16_t(ext.jitter_y_q14));
    block[4] = ext.upscaler;
    block[5] = with_floor ? payload.ext_flags : 0;
    if (with_floor)
        store_be16(block + 6, payload.sparse_floor);
    block[bytes - 2] = uint8_t(bytes);
    block[bytes - 1] = ext.version;
    output[1] |= 0x40u;
    payload.flags |= has_frame_ext;
    payload.bytes += bytes;
    return payload;
}

} // namespace vga3
