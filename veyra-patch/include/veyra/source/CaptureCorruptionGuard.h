#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>

namespace veyra::source {

struct P010CorruptionView {
    const uint8_t* luma;
    const uint8_t* chroma;
    unsigned width, height, lumaStride, chromaStride;
};

class CaptureCorruptionGuard {
public:
    static constexpr unsigned columns = 96, rows = 54;
    enum class Cause { None, Chroma, ChromaNoise, PhaseCadence };
    struct Decision {
        Cause cause = Cause::None;
        unsigned seamRows = 0, quietPercent = 0, chromaPercent = 0, lumaStepPoints = 0;
        unsigned saturatedPercent = 0, flipXPercent = 0, flipYPercent = 0;
        unsigned byteOffsetPercent = 0;
        double chromaDeviation = 0;
        int64_t baselinePhase100ns = 0, phase100ns = 0;
        unsigned novel = 0;
        bool drop = false, reconnect = false, firstDrop = false;
    };

    Decision observe(const P010CorruptionView& frame, std::optional<int64_t> phase100ns) {
        Decision result;
        result.baselinePhase100ns = phaseBaseline_;
        result.phase100ns = phase100ns.value_or(0);
        if (confirmed_ != Cause::None) {
            result.cause = confirmed_;
            result.drop = true;
            return result;
        }
        if (!frame.luma || !frame.chroma || frame.width < 2*columns || frame.height < 2*rows ||
            frame.lumaStride < 2*frame.width || frame.chromaStride < 2*frame.width) return result;

        std::array<unsigned, columns> offsets;
        for (unsigned x = 0; x < columns; ++x)
            offsets[x] = ((2*x + 1) * (frame.width/2) / (2*columns)) * 4;
        NoiseStats noise;
        unsigned changed = 0, index = 0;
        for (unsigned y = 0; y < rows; ++y) {
            const auto row = (2*y + 1) * (frame.height/2) / (2*rows);
            const auto* chroma = frame.chroma + size_t(row)*frame.chromaStride;
            const auto* luma = frame.luma + size_t(2*row)*frame.lumaStride;
            uint32_t leftChroma = 0;
            for (unsigned x = 0; x < columns; ++x) {
                const auto uWord = readWord(chroma + offsets[x]);
                const auto vWord = readWord(chroma + offsets[x] + 2);
                const unsigned u = uWord >> 6;
                const unsigned v = vWord >> 6;
                const unsigned l = readWord(luma + offsets[x]) >> 6;
                const auto difference = int(v) - int(u);
                const auto mean = (u+v)/2;
                grid_[y*columns+x] = {classify(difference), uint16_t(mean), int16_t(difference), uint16_t(l)};
                leftChroma = noise.observe(l, u, v, mean, x, y, leftChroma, uWord | vWord);
                if (y % 3 == 1 && x % 4 == 1) {
                    const auto previous = previous_[index];
                    changed += std::abs(int(l)-int(previous & 1023)) >= 8 ||
                        std::abs(int(u)-int((previous >> 10) & 1023)) +
                        std::abs(int(v)-int(previous >> 20)) >= 16;
                    previous_[index++] = l | (u << 10) | (v << 20);
                }
            }
        }
        const bool novel = !previousValid_ || changed >= 12;
        previousValid_ = true;
        const int64_t refPhase = (stableWindows_ && phaseBaseline_ > 0) ? phaseBaseline_ :
            (staticWindows_ >= 3 && staticPhaseBaseline_ > 0) ? staticPhaseBaseline_ : 0;
        const bool phaseRaised = refPhase > 0 && phase100ns && (*phase100ns - refPhase) >= 25'000;
        if (noise.matches(result)) result.cause = Cause::ChromaNoise;
        else if (findSeam(grid_, result, phaseRaised)) result.cause = Cause::Chroma;
        if (result.cause != Cause::None) {
            chromaRun_ += novel;
            ++chromaSamples_;
        } else {
            chromaRun_ = chromaSamples_ = 0;
            updateCadence(phase100ns, novel, result);
        }
        result.drop = result.cause != Cause::None;
        result.firstDrop = result.drop && !dropping_;
        dropping_ = result.drop;
        result.reconnect = chromaRun_ >= 3 || chromaSamples_ >= 24 || phaseWindows_ >= 2;
        if (result.reconnect) confirmed_ = result.cause;
        return result;
    }

private:
    struct NoiseStats {
        // Packed 10-bit UV neighbors, populated by the same sparse sample loop.
        std::array<uint32_t, columns> above;
        uint64_t sum = 0, squares = 0;
        unsigned green = 0, magenta = 0, saturated = 0, flipsX = 0, flipsY = 0;
        unsigned byteOffset = 0, zeroChroma = 0;

        static bool largeJump(uint32_t previous, int u, int v) {
            return std::abs(u-int(previous&1023)) + std::abs(v-int(previous>>10)) >= 512;
        }

        uint32_t observe(unsigned l, unsigned u, unsigned v, unsigned mean, unsigned x, unsigned y, uint32_t left,
                         unsigned wordBits) {
            // Check for both green and magenta without excluding cyan, yellow
            // and other neighboring colors in the full-screen noise.
            green += mean <= 352 && std::max(u,v) <= 416;
            magenta += mean >= 672 && std::min(u,v) >= 608;
            // Out-of-gamut neon green from zeroed or dark-luma-spilled P010 UV
            // planes: across all valid RGB in [0,1]^3 (BT.709/BT.2020, limited
            // and full range), pure green has U >= 117..189 and satisfies
            // (1024 - U - V) <= 1.35 * Y. Adding a +120 margin on 1.5 * Y gives
            // zero false positives on valid video while catching both zeroed
            // chroma (U,V <= 112) and dark-scene luma-in-UV (e.g. Y=U=V=180).
            const bool outOfGamutGreen = l >= 64 && (
                (u <= 112 && v <= 112) ||
                (u <= 320 && v <= 320 && std::abs(int(u) - int(v)) <= 32 &&
                 (1024 - int(u) - int(v)) > int(l) * 3 / 2 + 120));
            zeroChroma += outOfGamutGreen;
            const bool extreme = std::max(std::abs(int(u)-512),std::abs(int(v)-512)) >= 248;
            saturated += extreme;
            flipsX += x && largeJump(left,int(u),int(v));
            flipsY += y && largeJump(above[x],int(u),int(v));
            // A one-byte slip puts the adjacent word's six padding bits in
            // bits 8..13. Require extreme chroma so neutral 512..515 words
            // with non-zero FPGA/CSC low bits never trigger on black/gray screens.
            byteOffset += extreme && (wordBits & 0x3F00) == 0 && (wordBits & 0x003F) != 0;
            const auto packed = u|(v<<10);
            above[x] = packed;
            sum += mean;
            squares += mean*mean;
            return packed;
        }

        bool matches(Decision& result) const {
            constexpr unsigned points = columns*rows;
            constexpr unsigned edgesX = (columns-1)*rows, edgesY = columns*(rows-1);
            constexpr uint64_t pointSquares = uint64_t(points)*points;
            const auto spread = squares*points-sum*sum;
            // Raw-word evidence survives mixing half a corrupt frame with
            // aligned pixels, while still requiring chroma spread and spatial flips.
            const bool shiftedBytes = byteOffset*100 >= 35*points &&
                flipsX*100 >= 12*edgesX && flipsY*100 >= 12*edgesY &&
                spread >= 120*120*pointSquares;
            const bool zeroedChromaGreen = zeroChroma*100 >= 15*points;
            if (!zeroedChromaGreen && !shiftedBytes && (saturated*100 < 45*points ||
                green*100 < 12*points || magenta*100 < 5*points ||
                flipsX*100 < 30*edgesX || flipsY*100 < 30*edgesY ||
                spread < 195*195*pointSquares)) return false;
            result.chromaDeviation = std::sqrt(double(spread)/double(pointSquares));
            result.saturatedPercent = saturated*100/points;
            result.flipXPercent = flipsX*100/edgesX;
            result.flipYPercent = flipsY*100/edgesY;
            result.byteOffsetPercent = byteOffset*100/points;
            return true;
        }
    };

    // Near-equal U and V in one strip, a signed chroma split in the other.
    // Require support beyond the seam so a narrow HUD edge cannot qualify.
    struct Chroma { int8_t kind; uint16_t average; int16_t difference; uint16_t luma; };
    static int8_t classify(int difference) {
        if (difference >= 70) return 1;
        if (difference <= -70) return -1;
        return std::abs(difference) <= 25 ? 0 : 2;
    }
    static uint16_t readWord(const uint8_t* pixel) {
        uint16_t value;
        std::memcpy(&value, pixel, sizeof(value));
        return value;
    }
    static bool findSeam(const std::array<Chroma, columns*rows>& grid, Decision& result, bool phaseRaised) {
        constexpr unsigned bandHeight = 18, stripWidth = 12;
        std::array<int, columns> lumaSteps;
        lumaSteps.fill(-1);
        std::array<std::array<uint8_t, columns+1>, rows-1> lumaPrefix;
        bool lumaReady = false;
        struct StripStats {
            unsigned quiet, positive, negative;
            unsigned sum, squares, differenceSquares;
            int differenceSum;
        };
        std::array<StripStats, columns+1> stripPrefix;
        for (unsigned top : {3u, 13u, 23u, 33u}) {
            bool stripReady = false;
            for (unsigned x = 1; x+2 < columns; ++x) {
                unsigned votes[4]{};
                for (unsigned y = top; y < top+bandHeight; ++y) {
                    const auto left = grid[y*columns+x].kind;
                    const auto right = grid[y*columns+x+1].kind;
                    votes[0] += left == 0 && right == 1;
                    votes[1] += left == 0 && right == -1;
                    votes[2] += right == 0 && left == 1;
                    votes[3] += right == 0 && left == -1;
                }
                for (unsigned mode = 0; mode < 4; ++mode) {
                    result.seamRows = std::max(result.seamRows, votes[mode]);
                    if (votes[mode] < 6) continue;
                    const bool quietLeft = mode < 2;
                    const unsigned left = x >= stripWidth-1 ? x-(stripWidth-1) : 0;
                    const auto right = std::min(x+2+stripWidth, columns);
                    const unsigned leftCount = (x-left)*bandHeight;
                    const unsigned rightCount = (right-x-2)*bandHeight;
                    const auto quietCount = quietLeft ? leftCount : rightCount;
                    const auto chromaCount = quietLeft ? rightCount : leftCount;
                    if (quietCount < 2*bandHeight || chromaCount < 2*bandHeight) continue;
                    if (!lumaReady) {
                        for (unsigned y = 0; y+1 < rows; ++y) {
                            unsigned jumps = 0;
                            lumaPrefix[y][0] = 0;
                            for (unsigned i = 0; i < columns; ++i) {
                                jumps += std::abs(int(grid[y*columns+i].luma)-int(grid[(y+1)*columns+i].luma)) >= 100;
                                lumaPrefix[y][i+1] = uint8_t(jumps);
                            }
                        }
                        lumaReady = true;
                    }
                    auto& lumaStep = lumaSteps[x];
                    if (lumaStep < 0) {
                        lumaStep = 0;
                        for (const auto& row : lumaPrefix)
                            lumaStep = std::max(lumaStep, row[right]-row[left]);
                    }
                    if (unsigned(lumaStep)*2 < right-left) continue;
                    // Tally each point once per band so adjacent candidate seams
                    // and both polarities share the strip statistics.
                    if (!stripReady) {
                        StripStats running{};
                        stripPrefix[0] = running;
                        for (unsigned i = 0; i < columns; ++i) {
                            for (unsigned y = top; y < top+bandHeight; ++y) {
                                const auto point = grid[y*columns+i];
                                running.quiet += point.kind == 0;
                                running.positive += point.kind == 1;
                                running.negative += point.kind == -1;
                                running.sum += point.average;
                                running.squares += unsigned(point.average)*point.average;
                                running.differenceSum += point.difference;
                                running.differenceSquares += unsigned(int(point.difference)*point.difference);
                            }
                            stripPrefix[i+1] = running;
                        }
                        stripReady = true;
                    }
                    const auto& quietBegin = stripPrefix[quietLeft ? left : x+2];
                    const auto& quietEnd = stripPrefix[quietLeft ? x : right];
                    const auto& chromaBegin = stripPrefix[quietLeft ? x+2 : left];
                    const auto& chromaEnd = stripPrefix[quietLeft ? right : x];
                    const auto quiet = quietEnd.quiet-quietBegin.quiet;
                    const auto chroma = mode % 2 == 0 ? chromaEnd.positive-chromaBegin.positive :
                        chromaEnd.negative-chromaBegin.negative;
                    if (quiet*100 < 60*quietCount || chroma*100 < 22*chromaCount) continue;
                    const auto sum = uint64_t(quietEnd.sum-quietBegin.sum);
                    const auto squareSum = uint64_t(quietEnd.squares-quietBegin.squares);
                    const auto chromaSum = int64_t(chromaEnd.differenceSum-chromaBegin.differenceSum);
                    const auto chromaSquareSum = int64_t(chromaEnd.differenceSquares-chromaBegin.differenceSquares);
                    const auto variance = (squareSum*quietCount-sum*sum) /
                        (double(quietCount)*quietCount);
                    const auto chromaVariance = (chromaSquareSum*chromaCount-chromaSum*chromaSum) /
                        (double(chromaCount)*chromaCount);
                    const double minVariance = phaseRaised ? 35.0*35.0 : 55.0*55.0;
                    if (variance < minVariance || chromaVariance < 144) continue;
                    result.seamRows = votes[mode];
                    result.quietPercent = quiet*100/quietCount;
                    result.chromaPercent = chroma*100/chromaCount;
                    result.chromaDeviation = std::sqrt(variance);
                    result.lumaStepPoints = unsigned(lumaStep);
                    return true;
                }
            }
        }
        return false;
    }

    void updateCadence(std::optional<int64_t> phase, bool novel, Decision& result) {
        if (!phase) {
            phaseCount_ = novelCount_ = stableWindows_ = baseNovel_ = phaseWindows_ = 0;
            phaseTransitionWindows_ = cadenceChangeWindows_ = phaseOnlyWindows_ = 0;
            staticWindows_ = staticPhaseOnlyWindows_ = 0;
            phaseBaseline_ = staticPhaseBaseline_ = 0;
            return;
        }
        // Keep discarding while the second timing window is being verified.
        if (phaseWindows_) result.cause = Cause::PhaseCadence;
        phases_[phaseCount_++] = *phase;
        novelCount_ += novel;
        if (phaseCount_ != phases_.size()) return;
        auto midpoint = phases_.begin() + phases_.size()/2;
        std::nth_element(phases_.begin(), midpoint, phases_.end());
        const auto current = *midpoint;
        const bool usingStaticBaseline = !baseNovel_ && staticWindows_ >= 3;
        result.baselinePhase100ns = usingStaticBaseline ? staticPhaseBaseline_ : phaseBaseline_;
        result.phase100ns = current;
        result.novel = novelCount_;

        if (staticWindows_ && (current - staticPhaseBaseline_ > 250'000 || current - staticPhaseBaseline_ < -250'000)) {
            staticWindows_ = staticPhaseOnlyWindows_ = 0;
            staticPhaseBaseline_ = 0;
        }
        const auto shift = current-phaseBaseline_;
        if (stableWindows_ && (shift > 250'000 || shift < -250'000)) {
            // Start the new phase baseline with this window after a PTS jump.
            stableWindows_ = baseNovel_ = phaseWindows_ = 0;
            phaseTransitionWindows_ = cadenceChangeWindows_ = phaseOnlyWindows_ = 0;
        }
        const bool raisedPhase = shift >= 8'000;
        const bool fast = novelCount_ >= std::max(baseNovel_+5, (baseNovel_*7+3)/4);
        const bool accelerated = novelCount_ >= std::max(baseNovel_+4, (baseNovel_*3+1)/2);
        const bool staticSlip = usingStaticBaseline && (current - staticPhaseBaseline_) >= 25'000 && novelCount_ >= 12;
        if ((baseNovel_ && ((raisedPhase && fast) || (shift >= 25'000 && accelerated))) || staticSlip) {
            ++phaseWindows_;
            phaseTransitionWindows_ = cadenceChangeWindows_ = phaseOnlyWindows_ = 0;
            result.cause = Cause::PhaseCadence;
        } else {
            const auto [low, high] = std::minmax({cadence_[1],cadence_[2],novelCount_});
            const bool changedCadence = novelCount_ >= baseNovel_+3 || novelCount_+2 < baseNovel_ ||
                high-low > 2;
            const bool stillRaised = usingStaticBaseline ? (current - staticPhaseBaseline_) >= 25'000 : raisedPhase;
            const bool stillElevatedNovel = usingStaticBaseline ? novelCount_ >= 12 : novelCount_ > baseNovel_;
            if (phaseWindows_ && (!stillRaised || !stillElevatedNovel || ++phaseTransitionWindows_ > 2)) {
                phaseWindows_ = phaseTransitionWindows_ = 0;
            }
            if (!phaseWindows_) result.cause = Cause::None;
            if (baseNovel_ && changedCadence) {
                phaseOnlyWindows_ = 0;
                // Never wipe a clean baseline into a +2.5 ms accelerated slip.
                if (shift < 25'000 || novelCount_ <= baseNovel_) {
                    if (++cadenceChangeWindows_ >= 8) {
                        stableWindows_ = baseNovel_ = cadenceChangeWindows_ = 0;
                    }
                }
            } else {
                cadenceChangeWindows_ = 0;
                if (!raisedPhase) phaseOnlyWindows_ = 0;
                // After six phase-only windows, follow clock drift with the
                // existing smoother until phase returns inside the margin.
                if (baseNovel_ && raisedPhase && phaseOnlyWindows_ < 6) ++phaseOnlyWindows_;
            }
            if (!baseNovel_ || (!changedCadence && (!raisedPhase || phaseOnlyWindows_ == 6))) {
                learnCadence(current);
            }
            if (novelCount_ <= 2) {
                const bool staticRaised = staticWindows_ >= 3 && (current - staticPhaseBaseline_) >= 8'000;
                if (!staticRaised) staticPhaseOnlyWindows_ = 0;
                else if (staticPhaseOnlyWindows_ < 6) ++staticPhaseOnlyWindows_;
                if (!staticRaised || staticPhaseOnlyWindows_ == 6) {
                    staticPhaseBaseline_ = staticWindows_ ? staticPhaseBaseline_ + (current - staticPhaseBaseline_)/4 : current;
                    if (staticWindows_ < 3) ++staticWindows_;
                }
            } else {
                staticWindows_ = staticPhaseOnlyWindows_ = 0;
                staticPhaseBaseline_ = 0;
            }
        }
        phaseCount_ = novelCount_ = 0;
    }

    void learnCadence(int64_t phase) {
        if (novelCount_ < 3 || novelCount_ > 18) {
            stableWindows_ = baseNovel_ = 0;
            return;
        }
        phaseBaseline_ = stableWindows_ ? phaseBaseline_+(phase-phaseBaseline_)/4 : phase;
        if (stableWindows_ < cadence_.size()) cadence_[stableWindows_++] = novelCount_;
        else cadence_ = {cadence_[1],cadence_[2],novelCount_};
        if (stableWindows_ == cadence_.size()) {
            const auto [low, high] = std::minmax_element(cadence_.begin(),cadence_.end());
            baseNovel_ = *high-*low <= 2 ? cadence_[0]+cadence_[1]+cadence_[2]-*low-*high : 0;
        }
    }

    std::array<Chroma, columns*rows> grid_;
    std::array<uint32_t, (rows/3)*(columns/4)> previous_{};
    std::array<int64_t, 24> phases_{};
    std::array<unsigned, 3> cadence_{};
    int64_t phaseBaseline_ = 0, staticPhaseBaseline_ = 0;
    unsigned phaseCount_ = 0, novelCount_ = 0, stableWindows_ = 0, baseNovel_ = 0, phaseWindows_ = 0;
    unsigned phaseTransitionWindows_ = 0, cadenceChangeWindows_ = 0, phaseOnlyWindows_ = 0;
    unsigned staticWindows_ = 0, staticPhaseOnlyWindows_ = 0;
    unsigned chromaRun_ = 0, chromaSamples_ = 0;
    bool previousValid_ = false, dropping_ = false;
    Cause confirmed_ = Cause::None;
};

class CaptureCorruptionRetry {
public:
    using Clock = std::chrono::steady_clock;
    std::chrono::seconds delay(Clock::time_point now) {
        using namespace std::chrono;
        const bool repeat = last_ && now-*last_ < seconds(60);
        const bool burst = earlier_ && now-*earlier_ < seconds(60);
        earlier_ = last_;
        last_ = now;
        return burst ? seconds(30) : repeat ? seconds(1) : seconds(0);
    }

private:
    std::optional<Clock::time_point> earlier_, last_;
};

}
