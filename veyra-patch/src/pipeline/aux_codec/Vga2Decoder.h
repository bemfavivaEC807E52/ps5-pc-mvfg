#pragma once

// Adapted from ps5-pc-mvfg's pc-bridge/vga2_decode.c (GPL-3.0).
#include "veyra/pipeline/AuxGuidance.h"

#include <algorithm>
#include <array>
#include <span>

namespace veyra::pipeline::aux {

constexpr unsigned vga3HeaderBytes = 8, sparseWireCellBytes = 9, uiHeaderBytes = 8;
constexpr unsigned sparseWireCellBytesV5 = 11;
constexpr unsigned lz4Bound(unsigned bytes) { return bytes + bytes / 255 + 16; }

class Vga2Decoder {
public:
    static constexpr unsigned stripRows = 32, stripHeader = 8;
    static constexpr unsigned maxStrips = (maxGridH + stripRows - 1) / stripRows;

    // Validate/decompress every strip before changing a published slot. The
    // scratch data is in XOR planes; writeCells reconstructs directly into its sink.
    bool prepare(std::span<const uint8_t> wire, unsigned width, unsigned height);
    bool prepareVga3(std::span<const uint8_t> wire, unsigned width, unsigned height, unsigned flags);
    bool prepareVga4(std::span<const uint8_t> wire, unsigned width, unsigned height, unsigned flags, unsigned version);
    const LumaFingerprint& fingerprint() const { return fingerprint_; }
    std::span<const SparseBgCell> sparse() const { return {sparse_.data(), sparseCount_}; }
    std::span<const uint8_t> uiMask() const { return uiMask_; }
    uint16_t uiFlags() const { return uiFlags_; }
    // Set by prepareVga4 for a frame with FLAG_HAS_FRAME_EXT, cleared otherwise.
    const TaaJitter& jitter() const { return jitter_; }
    // The VGA5.5 floor from the same block, or zero.
    uint8_t frameExtFlags() const { return frameExtFlags_; }
    uint16_t sparseFloor() const { return sparseFloor_; }

    static constexpr unsigned maxPrimaryBytes(unsigned w, unsigned h) {
        return w * h * 6 + ((h + stripRows - 1) / stripRows) * stripHeader;
    }
    static constexpr unsigned maxVga3Bytes(unsigned w, unsigned h, unsigned flags) {
        const unsigned sparseBytes = std::min(w * h, legacyMaxSparse) * sparseWireCellBytes;
        return vga3HeaderBytes + maxPrimaryBytes(w, h) +
            ((flags & FLAG_HAS_LUMA_FP) ? unsigned(LumaFingerprint{}.size()) : 0) +
            ((flags & FLAG_HAS_SPARSE_BG) ? stripHeader + lz4Bound(sparseBytes) : 0);
    }
    static constexpr unsigned maxVga4Bytes(unsigned w, unsigned h, unsigned flags) {
        return maxVga3Bytes(w, h, flags) +
            ((flags & FLAG_HAS_UI_MASK) ? uiHeaderBytes + stripHeader + uiRawBytes : 0u);
    }
    // No outer flag states a plane of hints, so the bound holds one for any map.
    static constexpr unsigned maxVga5Bytes(unsigned w, unsigned h, unsigned flags) {
        const unsigned cells = std::min(w * h, maxSparse);
        const unsigned sparseBytes = cells * sparseWireCellBytesV5 + sparseHintBytes(cells);
        return maxVga4Bytes(w, h, flags & ~FLAG_HAS_SPARSE_BG) +
            ((flags & FLAG_HAS_SPARSE_BG) ? stripHeader + lz4Bound(sparseBytes) : 0u) +
            ((flags & FLAG_HAS_FRAME_EXT) ? maxFrameExtBytes : 0u);
    }

    template<bool ZigZag = false, class StoreCell>
    void writeCells(StoreCell&& storeCell) const {
        for (unsigned i = 0; i < count_; ++i) {
            const auto [data, rows] = strips_[i];
            const unsigned cells = rows * width_;
            std::array<const uint8_t*, 6> planes;
            for (unsigned b = 0; b < planes.size(); ++b)
                planes[b] = data + b * cells;
            for (unsigned y = 0; y < rows; ++y) {
                uint64_t previous = 0;
                for (unsigned x = 0; x < width_; ++x) {
                    uint64_t delta = 0;
                    for (unsigned b = 0; b < planes.size(); ++b)
                        delta |= uint64_t(*planes[b]++) << (8 * b);
                    if constexpr (ZigZag) {
                        uint64_t next = 0;
                        for (unsigned bit = 0; bit < 48; bit += 16) {
                            const auto code = uint16_t(delta >> bit);
                            const auto step = uint16_t((code >> 1) ^ uint16_t(0u - (code & 1u)));
                            next |= uint64_t(uint16_t((previous >> bit) + step)) << bit;
                        }
                        previous = next;
                    } else previous ^= delta;
                    storeCell(previous);
                }
            }
        }
    }

private:
    bool prepareStrips(std::span<const uint8_t> wire, unsigned width, unsigned height);
    // Consume the common prefix, leaving only the optional VGA4/VGA5 UI section.
    bool prepareLayers(std::span<const uint8_t>& wire, unsigned width, unsigned height, unsigned flags);
    // Remove the trailing VGA5.4 block from wire.
    bool takeFrameExt(std::span<const uint8_t>& wire);
    struct Strip { const uint8_t* data; unsigned rows; };
    std::array<Strip, maxStrips> strips_;
    std::array<uint8_t, maxPayload> planes_;
    LumaFingerprint fingerprint_{};
    std::array<SparseBgCell, maxSparse> sparse_;
    std::array<uint8_t, maxSparse * sparseWireCellBytesV5 + sparseHintBytes(maxSparse)> sparsePlanes_;
    std::array<uint8_t, uiRawBytes> uiMask_;
    uint16_t uiFlags_ = 0;
    TaaJitter jitter_{};
    uint8_t frameExtFlags_ = 0;
    uint16_t sparseFloor_ = 0;
    unsigned sparseCount_ = 0;
    unsigned count_ = 0, width_ = 0;
};

} // namespace veyra::pipeline::aux
