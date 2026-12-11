#pragma once

#include "veyra/pipeline/AuxGuidance.h"
#include <array>
#include <cmath>
#include <emmintrin.h>

namespace veyra::pipeline::aux {

constexpr unsigned fpW = 16, fpH = 9;
static_assert(LumaFingerprint{}.size() == fpW * fpH);
static_assert(kThumbW == fpW * 10 && kThumbH == fpH * 10);

inline LumaFingerprint boxLumaFingerprint(const LumaThumb& thumb) {
    LumaFingerprint result;
    const auto zero = _mm_setzero_si128();
    for (unsigned by = 0; by < fpH; ++by) {
        const auto* row = thumb.y + by * 10 * kThumbW;
        std::array<uint16_t,kThumbW> columns;
        // Accumulate the ten rows into 16-bit column sums before reducing
        // the ten columns per box. A column is at most 2550.
        for (unsigned x = 0; x < kThumbW; x += 16) {
            auto lo = zero, hi = zero;
            for (unsigned y = 0; y < 10; ++y) {
                const auto v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(row + y*kThumbW + x));
                lo = _mm_add_epi16(lo,_mm_unpacklo_epi8(v,zero));
                hi = _mm_add_epi16(hi,_mm_unpackhi_epi8(v,zero));
            }
            _mm_storeu_si128(reinterpret_cast<__m128i*>(columns.data()+x),lo);
            _mm_storeu_si128(reinterpret_cast<__m128i*>(columns.data()+x+8),hi);
        }
        for (unsigned bx = 0; bx < fpW; ++bx) {
            unsigned sum = 0;
            for (unsigned x = 0; x < 10; ++x) sum += columns[bx*10 + x];
            result[by*fpW + bx] = uint8_t((sum + 50) / 100);
        }
    }
    return result;
}

constexpr auto fingerprintSample = [] {
    std::array<unsigned,fpW*fpH - 3*(5+4)> samples;
    unsigned i = 0;
    for (unsigned y = 0; y < fpH; ++y)
        for (unsigned x = 0; x < fpW; ++x)
            if (y < 6 || (x >= 5 && x < 12)) samples[i++] = y*fpW + x;
    return samples;
}();

struct RankedFingerprint {
    std::array<int16_t,fingerprintSample.size()> ranks;
    int32_t norm = 0;
};

inline RankedFingerprint rankFingerprint(const LumaFingerprint& fingerprint) {
    std::array<unsigned,256> bins{};
    for (auto i : fingerprintSample) ++bins[fingerprint[i]];

    // Twice the average zero-based rank for ties. The mean doubled rank
    // is N-1 even with ties, so center it without floating-point rounding.
    constexpr unsigned count = unsigned(fingerprintSample.size());
    std::array<int16_t,256> midRanks;
    unsigned below = 0, low = 0, high = 0;
    for (unsigned i = 0; i < bins.size(); ++i) {
        const unsigned through = below + bins[i];
        midRanks[i] = int16_t(int(below + through) - int(count));
        if (below <= count/10 && through > count/10) low = i;
        if (below <= 9*count/10 && through > 9*count/10) high = i;
        below = through;
    }
    RankedFingerprint ranked{};
    // A percentile span suppresses near-solid frames and isolated bright
    // graphics without treating quantization ties as evidence of motion.
    if (high - low < 4) return ranked;
    for (unsigned i = 0; i < count; ++i) {
        const auto rank = midRanks[fingerprint[fingerprintSample[i]]];
        ranked.ranks[i] = rank;
        ranked.norm += int32_t(rank) * rank;
    }
    return ranked;
}

inline float rankZncc(const RankedFingerprint& a, const RankedFingerprint& b) {
    if (!a.norm || !b.norm) return -2.f;
    int32_t product = 0;
    for (unsigned i = 0; i < a.ranks.size(); ++i)
        product += int32_t(a.ranks[i]) * b.ranks[i];
    return float(double(product) / std::sqrt(double(a.norm) * b.norm));
}

} // namespace veyra::pipeline::aux
