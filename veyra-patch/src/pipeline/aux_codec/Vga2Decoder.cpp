#include "Vga2Decoder.h"
#include "lz4.h"

#include <algorithm>
#include <bit>

namespace veyra::pipeline::aux {
namespace {

uint16_t readBe16(const uint8_t* p) {
    return uint16_t((unsigned(p[0]) << 8) | p[1]);
}

uint32_t readBe32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) |
           (uint32_t(p[2]) << 8) | p[3];
}

bool lz4Length(const uint8_t*& src, const uint8_t* end, size_t& length) {
    if (length == 15) {
        uint8_t extra;
        do {
            if (src == end) return false;
            extra = *src++;
            length += extra;
        } while (extra == 255);
    }
    return true;
}

// Match the native donor's format check, including rejecting a zero offset
// before calling LZ4_decompress_safe on padded blocks.
bool validLz4Block(const uint8_t* src, uint32_t comp, uint32_t raw) {
    const auto* const end = src + comp;
    size_t produced = 0;
    bool matched = false;
    while (src < end) {
        const uint8_t token = *src++;
        size_t literals = token >> 4;
        if (!lz4Length(src, end, literals) || literals > size_t(end - src) || literals > raw - produced)
            return false;
        src += literals;
        produced += literals;
        if (src == end) return produced == raw && (!matched || literals >= 5);
        if (end - src < 2 || raw - produced < 12) return false;

        const uint32_t offset = uint32_t(src[0]) | (uint32_t(src[1]) << 8);
        src += 2;
        size_t match = token & 15;
        if (!offset || offset > produced || !lz4Length(src, end, match) || match + 4 > raw - produced - 5)
            return false;
        produced += match + 4;
        matched = true;
    }
    return false;
}

} // namespace

bool Vga2Decoder::prepare(std::span<const uint8_t> wire, unsigned width, unsigned height) {
    return width <= legacyMaxGridW && height <= legacyMaxGridH && prepareStrips(wire, width, height);
}

bool Vga2Decoder::prepareStrips(std::span<const uint8_t> wire, unsigned width, unsigned height) {
    if (!width || width > maxGridW || !height || height > maxGridH) return false;
    count_ = 0;
    width_ = width;
    size_t scratchOffset = 0;
    for (unsigned y = 0; y < height; y += stripRows) {
        if (wire.size() < stripHeader) return false;
        const unsigned rows = std::min(stripRows, height - y);
        const uint32_t raw = readBe32(wire.data());
        const uint32_t comp = readBe32(wire.data() + 4);
        const uint32_t stored = comp ? comp : raw;
        wire = wire.subspan(stripHeader);
        if (raw != rows * width * 6 || comp >= raw || stored > wire.size()) return false;
        const auto* data = wire.data();
        if (comp) {
            auto* unpacked = planes_.data() + scratchOffset;
            if (!validLz4Block(data, comp, raw) ||
                LZ4_decompress_safe(reinterpret_cast<const char*>(data), reinterpret_cast<char*>(unpacked),
                                    int(comp), int(raw)) != int(raw)) return false;
            scratchOffset += raw;
            data = unpacked;
        }
        strips_[count_++] = {data, rows};
        wire = wire.subspan(stored);
    }
    return wire.empty();
}

bool Vga2Decoder::prepareVga3(std::span<const uint8_t> wire, unsigned width, unsigned height, unsigned flags) {
    return !(flags & (FLAG_HAS_UI_MASK | FLAG_SPARSE_MASK16 | FLAG_SPARSE_TRUNCATED | FLAG_HAS_FRAME_EXT)) &&
           prepareLayers(wire, width, height, flags) && wire.empty();
}

bool Vga2Decoder::takeFrameExt(std::span<const uint8_t>& wire) {
    if (wire.size() < vga3HeaderBytes + frameExtBytes) return false;
    // The block ends with its own length and version. A later version may
    // append fields between the first six bytes and that trailer.
    const unsigned bytes = wire[wire.size() - 2], version = wire[wire.size() - 1];
    if (!version || bytes < frameExtBytes || bytes > maxFrameExtBytes ||
        bytes > wire.size() - vga3HeaderBytes) return false;
    const auto* block = wire.data() + wire.size() - bytes;
    const int x = std::bit_cast<int16_t>(readBe16(block)), y = std::bit_cast<int16_t>(readBe16(block + 2));
    const unsigned source = block[4];
    if (x < -16384 || x > 16384 || y < -16384 || y > 16384 || (source != 1 && source != 2) ||
        (block[5] && (version != 2 || block[5] != frameExtFlagSkyOnlyTrunc)) ||
        (version >= 2 && bytes < frameExt55Bytes)) return false;
    jitter_ = {float(x) / 16384.0f, float(y) / 16384.0f, uint8_t(source)};
    frameExtFlags_ = block[5];
    sparseFloor_ = version >= 2 ? readBe16(block + 6) : uint16_t{0};
    wire = wire.first(wire.size() - bytes);
    return true;
}

bool Vga2Decoder::prepareVga4(std::span<const uint8_t> wire, unsigned width, unsigned height, unsigned flags,
                             unsigned version) {
    jitter_ = {};
    frameExtFlags_ = 0;
    sparseFloor_ = 0;
    if ((version != 4 && version != 5) ||
        ((flags & FLAG_SPARSE_MASK16) != 0) != (version == 5) ||
        ((flags & FLAG_HAS_FRAME_EXT) != 0 && (version != 5 || !takeFrameExt(wire))) ||
        (frameExtFlags_ && (!(flags & FLAG_SPARSE_TRUNCATED) || !(flags & FLAG_HAS_SPARSE_BG) || !sparseFloor_)) ||
        !prepareLayers(wire, width, height, flags)) return false;
    if (!(flags & FLAG_HAS_UI_MASK)) return wire.empty();
    if (wire.size() < uiHeaderBytes + stripHeader) return false;
    uiFlags_ = readBe16(wire.data() + 6);
    if (readBe16(wire.data()) != uiWidth || readBe16(wire.data() + 2) != uiHeight ||
        readBe16(wire.data() + 4) != uiBpp || uiFlags_ != 0) return false;
    wire = wire.subspan(uiHeaderBytes);
    const auto raw = readBe32(wire.data()), comp = readBe32(wire.data() + 4);
    wire = wire.subspan(stripHeader);
    if (raw != uiRawBytes || comp >= raw || wire.size() != (comp ? comp : raw)) return false;
    // Only the headers are big-endian; packed little-endian UI words pass through unchanged.
    if (!comp) {
        std::copy(wire.begin(), wire.end(), uiMask_.begin());
        return true;
    }
    return validLz4Block(wire.data(), comp, raw) &&
           LZ4_decompress_safe(reinterpret_cast<const char*>(wire.data()), reinterpret_cast<char*>(uiMask_.data()),
                               int(comp), int(raw)) == int(raw);
}

bool Vga2Decoder::prepareLayers(std::span<const uint8_t>& wire, unsigned width, unsigned height, unsigned flags) {
    const bool mask16 = (flags & FLAG_SPARSE_MASK16) != 0;
    const bool truncated = (flags & FLAG_SPARSE_TRUNCATED) != 0;
    if (wire.size() < vga3HeaderBytes || (truncated && !mask16) ||
        !width || width > (mask16 ? maxGridW : legacyMaxGridW) ||
        !height || height > (mask16 ? maxGridH : legacyMaxGridH)) return false;
    const unsigned subFlags = readBe16(wire.data());
    const unsigned count = readBe16(wire.data() + 2);
    const unsigned primaryBytes = readBe32(wire.data() + 4);
    const bool hasLuma = (flags & FLAG_HAS_LUMA_FP) != 0;
    const bool hasSparse = (flags & FLAG_HAS_SPARSE_BG) != 0;
    const bool hasUi = (flags & FLAG_HAS_UI_MASK) != 0;
    const unsigned expected = 1u | (hasLuma ? 2u : 0u) | (hasSparse ? 4u : 0u) | (hasUi ? 8u : 0u) |
                              (mask16 ? 16u : 0u) | (truncated ? 32u : 0u) |
                              ((flags & FLAG_HAS_FRAME_EXT) ? 64u : 0u);
    // The outer flags are full: only the section mask states a VGA5.6 plane
    // of hints, which belongs to the sparse block of a VGA5 map.
    const bool hinted = (subFlags & sectionSparseHints) != 0;
    if ((subFlags & ~sectionSparseHints) != expected || (hinted && !(mask16 && hasSparse)) ||
        count > std::min(mask16 ? maxSparse : legacyMaxSparse, width * height) ||
        hasSparse != (count != 0)) return false;

    wire = wire.subspan(vga3HeaderBytes);
    const unsigned lumaBytes = hasLuma ? unsigned(fingerprint_.size()) : 0u;
    if (wire.size() < lumaBytes || primaryBytes > wire.size() - lumaBytes ||
        primaryBytes > maxPrimaryBytes(width, height)) return false;
    if (hasLuma) std::copy_n(wire.data(), lumaBytes, fingerprint_.data());
    wire = wire.subspan(lumaBytes);
    if (!prepareStrips(wire.first(primaryBytes), width, height)) return false;
    wire = wire.subspan(primaryBytes);
    sparseCount_ = 0;
    if (!hasSparse) return true;
    if (wire.size() < stripHeader) return false;

    const unsigned raw = readBe32(wire.data()), comp = readBe32(wire.data() + 4);
    wire = wire.subspan(stripHeader);
    const unsigned stored = comp ? comp : raw;
    const unsigned cellBytes = count * (mask16 ? sparseWireCellBytesV5 : sparseWireCellBytes);
    if (raw != cellBytes + (hinted ? sparseHintBytes(count) : 0u) ||
        comp > lz4Bound(raw) || stored > wire.size()) return false;
    const auto* planes = wire.data();
    wire = wire.subspan(stored);
    if (comp) {
        if (!validLz4Block(planes, comp, raw) ||
            LZ4_decompress_safe(reinterpret_cast<const char*>(planes), reinterpret_cast<char*>(sparsePlanes_.data()),
                                int(comp), int(raw)) != int(raw)) return false;
        planes = sparsePlanes_.data();
    }

    unsigned index = 0;
    for (unsigned i = 0; i < count; ++i) {
        const auto field = [&](unsigned plane) {
            return uint16_t(unsigned(planes[plane * count + i]) |
                            (unsigned(planes[(plane + 1) * count + i]) << 8));
        };
        const unsigned delta = field(0) | (mask16 ? unsigned(planes[2 * count + i]) << 16 : 0u);
        const unsigned mv = mask16 ? 3u : 2u;
        const uint16_t mask = mask16 ? field(9) : uint16_t(planes[8 * count + i]);
        index += delta;
        if ((i && !delta) || index >= width * height || (mask16 ? mask == 0xffffu : mask > 15u)) return false;
        const unsigned hint = hinted ? (unsigned(planes[cellBytes + i / 4]) >> (2 * (i % 4))) & 3u : 0u;
        sparse_[i] = {index | (hint << sparseHintShift), std::bit_cast<int16_t>(field(mv)),
                      std::bit_cast<int16_t>(field(mv+2)), field(mv+4), mask};
    }
    // The last byte holds no more cells than the map has.
    if (hinted && (count & 3u) && (planes[raw - 1] >> (2 * (count & 3u)))) return false;
    sparseCount_ = count;
    return true;
}

} // namespace veyra::pipeline::aux
