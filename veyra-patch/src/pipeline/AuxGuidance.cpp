#include "veyra/pipeline/AuxGuidance.h"
#include "veyra/pipeline/AuxUdpReceiver.h"
#include "veyra/Log.h"
#include "AuxFuse.h"
#include "AuxLumaFingerprint.h"
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <emmintrin.h>
#include <wrl/client.h>
#include <array>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cwchar>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <limits>
#include <semaphore>
#include <string>
#include <thread>
#include <vector>

namespace veyra::pipeline::aux {
using Microsoft::WRL::ComPtr;

uint64_t qpcUs() {
    static const uint64_t frequency = [] {
        LARGE_INTEGER value;
        QueryPerformanceFrequency(&value);
        return uint64_t(value.QuadPart);
    }();
    LARGE_INTEGER ticks;
    QueryPerformanceCounter(&ticks);
    const auto counter = uint64_t(ticks.QuadPart);
    return (counter / frequency) * 1'000'000ULL + ((counter % frequency) * 1'000'000ULL) / frequency;
}

Marker readMarker(const uint8_t* luma, int stride, int width, int height, bool p010) {
    if (!luma || width < 192 || height < 8 || std::abs(int64_t(stride)) < (p010 ? 384 : 192)) return {};
    std::array<uint8_t, 12> bytes{};
    for (unsigned bit = 0; bit < 96; ++bit) {
        const unsigned x = 4 * (bit % 48) + 2, y = 4 * (bit / 48) + 2;
        const auto* row = luma + ptrdiff_t(y) * stride;
        unsigned value;
        if (p010) {
            uint16_t sample;
            std::memcpy(&sample, row + 2*x, 2);
            value = sample >> 8; // high 8 bits of left-aligned P010 luma
        } else value = row[x];
        if (value > 80 && value < 170) return {};
        bytes[bit/8] |= uint8_t((value >= 170) << (7 - bit%8));
    }
    if (bytes[0] != 'V' || bytes[1] != 'G') return {};
    uint16_t crc = 0xffff;
    for (unsigned i = 0; i < 10; ++i) {
        crc ^= uint16_t(bytes[i]) << 8;
        for (int j = 0; j < 8; ++j) crc = uint16_t((crc << 1) ^ ((crc & 0x8000) ? 0x1021 : 0));
    }
    if (crc != uint16_t((bytes[10] << 8) | bytes[11])) return {};
    auto word = [&](unsigned i) {
        return (uint32_t(bytes[i]) << 24) | (uint32_t(bytes[i+1]) << 16) |
               (uint32_t(bytes[i+2]) << 8) | bytes[i+3];
    };
    Marker marker{word(2),word(6)};
    return marker ? marker : Marker{};
}

bool guidanceEnabled() {
    static const bool enabled = [] {
        wchar_t value[2]{};
        return GetEnvironmentVariableW(L"VEYRA_AUX_GUIDANCE",value,2) == 1 && value[0] == L'1';
    }();
    return enabled;
}

bool nrGuidanceEnabled() {
    static const bool enabled = [] {
        wchar_t value[2]{};
        return GetEnvironmentVariableW(L"VEYRA_AUX_NR",value,2) != 1 || value[0] != L'0';
    }();
    return enabled;
}

namespace {
template<bool p010>
void boxLuma16(const uint8_t* luma, ptrdiff_t stride, uint8_t* out) {
    constexpr unsigned cellBytes = p010 ? 32 : 16;
    const auto zero = _mm_setzero_si128();
    const auto tileHalves = [&](const uint8_t* cell) {
        auto pixels = _mm_loadu_si128(reinterpret_cast<const __m128i*>(cell));
        if constexpr (p010) {
            const auto right = _mm_loadu_si128(reinterpret_cast<const __m128i*>(cell+16));
            pixels = _mm_packus_epi16(_mm_srli_epi16(pixels,8),_mm_srli_epi16(right,8));
        }
        return _mm_sad_epu8(pixels,zero);
    };
    const auto tilePair = [&](const uint8_t* cell) {
        const auto left = tileHalves(cell), right = tileHalves(cell+cellBytes);
        const auto sums = _mm_add_epi64(_mm_unpacklo_epi64(left,right),_mm_unpackhi_epi64(left,right));
        return _mm_shuffle_epi32(sums,_MM_SHUFFLE(2,0,2,0));
    };
    static_assert(kThumbW%8==0);
    for (unsigned y = 0; y < kThumbH; ++y) {
        // At most 16*16*255 = 65280 per thumbnail cell.
        alignas(16) uint16_t accum[kThumbW]{};
        for (unsigned dy = 0; dy < 16; ++dy) {
            const auto* row = luma + ptrdiff_t(16*y+dy)*stride;
            for (unsigned x = 0; x < kThumbW; x += 8) {
                const auto* cell = row + cellBytes*x;
                const auto a = _mm_unpacklo_epi64(tilePair(cell),tilePair(cell+2*cellBytes));
                const auto b = _mm_unpacklo_epi64(tilePair(cell+4*cellBytes),tilePair(cell+6*cellBytes));
                auto* target = reinterpret_cast<__m128i*>(accum+x);
                _mm_store_si128(target,_mm_add_epi16(_mm_load_si128(target),_mm_packs_epi32(a,b)));
            }
        }
        for (const auto sum : accum) *out++ = uint8_t((unsigned(sum)+128)>>8);
    }
}
} // namespace

void extractLumaThumb(const uint8_t* luma, int stride, int width, int height, bool p010, LumaThumb& out) {
    out.valid = false;
    const unsigned pixelBytes = p010 ? 2 : 1, highByte = p010 ? 1 : 0;
    if (!luma || width < int(kThumbW) || height < int(kThumbH) ||
        std::abs(int64_t(stride)) < int64_t(width)*pixelBytes) return;

    out.captureUs = qpcUs();
    if (width == int(16*kThumbW) && height == int(16*kThumbH)) {
        if (p010) boxLuma16<true>(luma,stride,out.y);
        else boxLuma16<false>(luma,stride,out.y);
    } else {
        std::array<unsigned, kThumbW + 1> column;
        for (unsigned x = 0; x <= kThumbW; ++x)
            column[x] = unsigned(uint64_t(x)*width/kThumbW);
        for (unsigned y = 0; y < kThumbH; ++y) {
            const auto top = ptrdiff_t(uint64_t(y)*height/kThumbH);
            const auto bottom = ptrdiff_t(uint64_t(y+1)*height/kThumbH);
            for (unsigned x = 0; x < kThumbW; ++x) {
                uint64_t sum = 0;
                for (auto row = top; row < bottom; ++row) {
                    const auto* src = luma + row*stride + highByte;
                    for (unsigned col = column[x]; col < column[x+1]; ++col) sum += src[col*pixelBytes];
                }
                const auto count = uint64_t(bottom-top) * (column[x+1]-column[x]);
                out.y[y*kThumbW+x] = uint8_t((sum + count/2)/count);
            }
        }
    }
    out.valid = true;
}

const char* modeName(Mode mode) {
    switch (mode) {
    case Mode::Raw: return "raw";
    case Mode::Native: return "native";
    default: return "hybrid";
    }
}

namespace {
constexpr unsigned mvHoldPairs = 10;
constexpr float staticResidual = 0.004f;
constexpr float activeResidual = 0.015f, lockThreshold = 0.85f;
constexpr double leadWindowMs = 65.0;
constexpr unsigned maxAbsentPairs = 8, shiftWins = 3;
constexpr float searchThreshold = 0.75f, searchMargin = 0.08f, slipMargin = 0.15f;
constexpr float warmSearchThreshold = 0.80f, warmSearchMargin = 0.05f;
constexpr float fingerprintThreshold = 0.88f, fingerprintMargin = 0.04f;

Mode readMode() {
    wchar_t value[16]{};
    const auto length = GetEnvironmentVariableW(L"VEYRA_AUX_MODE", value, unsigned(std::size(value)));
    if (length && length < std::size(value)) {
        if (_wcsicmp(value, L"raw") == 0) return Mode::Raw;
        if (_wcsicmp(value, L"native") == 0) return Mode::Native;
    }
    return Mode::Hybrid;
}

struct Motion { int16_t x, y; };

Motion loadMotion(const uint8_t* cell) {
    Motion mv;
    std::memcpy(&mv, cell, sizeof(mv));
    return mv;
}

bool motionFailsSanity(const uint8_t* payload, unsigned totalCells) {
    unsigned clampCells = 0, hugeCells = 0;
    const unsigned clampLimit = std::max(8u, (totalCells + 7199u) / 7200u);
    const unsigned hugeLimit = (totalCells + 99) / 100;
    for (unsigned i = 0; i < totalCells; ++i, payload += 6) {
        const auto mv = loadMotion(payload);
        const int x = std::abs(int(mv.x)), y = std::abs(int(mv.y));
        clampCells += x >= 32767 || y >= 32767;
        hugeCells += x > 8192 || y > 8192;
        if (clampCells >= clampLimit || hugeCells >= hugeLimit) return true;
    }
    return false;
}

// Only VGM2 mappings have the legacy stride. Motion-only replay records and
// UDP slots have their own larger buffers.
bool fitsMailbox(const Entry& e) {
    return e.bytes <= legacyMaxPayload && e.gridW <= legacyMaxGridW && e.gridH <= legacyMaxGridH;
}

bool validEntry(const Entry& e, uint64_t now, bool embedded = false) {
    const unsigned allowedFlags = FLAG_CUT | FLAG_MV_INVALID |
        (embedded ? FLAG_HAS_LUMA_FP | FLAG_HAS_SPARSE_BG | FLAG_HAS_UI_MASK |
                    FLAG_SPARSE_MASK16 | FLAG_SPARSE_TRUNCATED : 0);
    return std::memcmp(e.magic,"VGM2",4)==0 && e.stream && e.frame &&
        e.previous!=UINT32_MAX && e.frame==e.previous+1 && e.sourceUs!=0 &&
        !(e.flags & ~allowedFlags) && !e.reserved &&
        e.displayW && e.displayH && e.renderW && e.renderH &&
        e.gridW && e.gridH && e.gridW<=maxGridW && e.gridH<=maxGridH && e.gridW<=e.renderW && e.gridH<=e.renderH &&
        uint32_t(e.renderW)*e.displayH==uint32_t(e.renderH)*e.displayW &&
        e.bytes==unsigned(e.gridW)*e.gridH*6 && std::isfinite(e.nearM) && e.nearM>=.001f && e.nearM<=10 &&
        std::isfinite(e.fovY) && e.fovY>=.1f && e.fovY<=3.1f && e.receivedUs<=now && now-e.receivedUs<=maxAgeUs;
}

bool matchesCapture(const Entry& e, unsigned width, unsigned height, unsigned workW, unsigned workH) {
    return e.displayW == width && e.displayH == height && uint64_t(workW)*e.displayH == uint64_t(workH)*e.displayW;
}

struct Candidate {
    Entry entry{};
    AuxUdpReceiver::Snapshot udpSnapshot;
    uint8_t* payload = nullptr;
    bool fresh = false;
    bool sanityKnown = false, sanityRejected = false;

    bool badMotion() {
        if (entry.flags & FLAG_MV_INVALID) return true;
        if (!sanityKnown) {
            sanityRejected = motionFailsSanity(payload, unsigned(entry.gridW) * entry.gridH);
            sanityKnown = true;
        }
        return sanityRejected;
    }

    bool lowMedianMotion() const {
        // Central 7x7 strata, with an odd sample count and Q4 squared lengths.
        std::array<int64_t, 49> magnitudes;
        for (unsigned y = 0; y < 7; ++y) {
            const auto row = (2*y + 8) * entry.gridH / 28;
            for (unsigned x = 0; x < 7; ++x) {
                const auto col = (2*x + 8) * entry.gridW / 28;
                const auto mv = loadMotion(payload + (row * entry.gridW + col) * 6);
                magnitudes[y*7+x] = int64_t(mv.x)*mv.x + int64_t(mv.y)*mv.y;
            }
        }
        auto middle = magnitudes.begin() + magnitudes.size()/2;
        std::nth_element(magnitudes.begin(), middle, magnitudes.end());
        return *middle < 32*32;
    }
};

float sample(const LumaThumb& t, float x, float y) {
    x = std::clamp(x, 0.f, float(kThumbW - 1));
    y = std::clamp(y, 0.f, float(kThumbH - 1));
    const auto x0 = unsigned(x), y0 = unsigned(y);
    const auto x1 = std::min(x0 + 1, kThumbW - 1), y1 = std::min(y0 + 1, kThumbH - 1);
    const auto a = std::lerp(float(t.y[y0*kThumbW + x0]), float(t.y[y0*kThumbW + x1]), x - x0);
    const auto b = std::lerp(float(t.y[y1*kThumbW + x0]), float(t.y[y1*kThumbW + x1]), x - x0);
    return std::lerp(a, b, y - y0);
}

float residual(const LumaThumb& current, const LumaThumb& previous, const Candidate* candidate = nullptr) {
    constexpr unsigned x0 = 16, x1 = 144, y0 = 9, y1 = 81;
    float sum = 0;
    if (!candidate) {
        for (unsigned y = y0; y < y1; ++y)
            for (unsigned x = x0; x < x1; ++x)
                sum += float(std::abs(int(current.y[y*kThumbW + x]) - previous.y[y*kThumbW + x]));
    } else {
        const auto& e = candidate->entry;
        const float scaleX = float(kThumbW) / (16.f * e.renderW);
        const float scaleY = float(kThumbH) / (16.f * e.renderH);
        std::array<unsigned, x1-x0> cellOffset;
        for (unsigned x = x0; x < x1; ++x) cellOffset[x-x0] = ((2*x + 1) * e.gridW / (2*kThumbW)) * 6;
        for (unsigned y = y0; y < y1; ++y) {
            const auto* row = candidate->payload + (2*y + 1) * e.gridH / (2*kThumbH) * e.gridW * 6;
            for (unsigned x = x0; x < x1; ++x) {
                const auto mv = loadMotion(row + cellOffset[x-x0]);
                const float predicted = sample(previous, float(x) + mv.x*scaleX, float(y) + mv.y*scaleY);
                sum += std::abs(current.y[y*kThumbW + x] - predicted);
            }
        }
    }
    return sum / (255.f * (x1 - x0) * (y1 - y0));
}

struct CleanSync {
    std::array<Candidate, slots> candidates{};
    std::vector<uint8_t> data;
    LumaThumb previous{};
    SyncStats stats{};
    uint32_t stream = 0, cutThrough = 0, searchFrame = 0, expectedFrame = 0;
    unsigned streak = 0, absentMisses = 0, phaseWins = 0;
    int phaseDirection = 0;
    std::array<double, 64> leadErrors{};
    unsigned nextLeadError = 0;
    bool cut = false, postCut = false, streamChanged = false;
    bool holdDepth = false, depthOnly = false, slipped = false;
    const bool lumaSync = [] {
        wchar_t value[2]{};
        return GetEnvironmentVariableW(L"VEYRA_AUX_LUMA_SYNC",value,2) != 1 || value[0] != L'0';
    }();

    void search() {
        stats.state = SyncState::Search;
        stats.match = {stream, 0};
        stats.leadMs = 0;
        searchFrame = streak = absentMisses = phaseWins = 0;
        expectedFrame = 0;
    }

    void reset() {
        search();
        postCut = false;
        previous.valid = false;
    }

    void prepare() {
        if (!data.empty()) return;
        data.resize(slots * maxPayload);
        for (unsigned i = 0; i < slots; ++i) candidates[i].payload = data.data() + i*maxPayload;
    }

    // Copy only changed candidates. The legacy caller holds the mailbox lock.
    // UDP snapshots verify the sequence across the header and cell reads.
    Entry snapshot(const uint8_t* view, const AuxUdpReceiver* udp, unsigned w, unsigned h,
                   unsigned workW, unsigned workH, uint64_t now) {
        Entry mismatch{};
        for (unsigned i = 0; i < slots; ++i) {
            auto& c = candidates[i];
            const auto* base = view ? view + i*slotBytes : nullptr;
            AuxUdpReceiver::Snapshot snapshot;
            Entry e{};
            if (udp) {
                snapshot = udp->snapshot(i);
                e = snapshot.entry;
            } else std::memcpy(&e, base, sizeof(e));
            c.fresh = (udp || fitsMailbox(e)) && validEntry(e, now, udp != nullptr) && e.frame % slots == i;
            if (c.fresh && !matchesCapture(e,w,h,workW,workH)) {
                c.fresh = false;
                if ((e.displayW != w || e.displayH != h) && (!mismatch.stream || e.receivedUs >= mismatch.receivedUs))
                    mismatch = e;
            }
            if (!c.fresh || (snapshot.sequence == c.udpSnapshot.sequence &&
                             std::memcmp(&c.entry, &e, sizeof(e)) == 0)) continue;
            if (udp) {
                if (!udp->copy(i, snapshot, {c.payload,e.bytes})) {
                    c.fresh = false;
                    c.entry = {};
                    continue;
                }
            } else std::memcpy(c.payload, base + sizeof(e), e.bytes);
            c.entry = e;
            c.udpSnapshot = snapshot;
            c.sanityKnown = c.sanityRejected = false;
        }
        return mismatch;
    }

    Candidate* find(uint32_t frame) {
        auto& c = candidates[frame % slots];
        return c.fresh && c.entry.stream == stream && c.entry.frame == frame ? &c : nullptr;
    }

    static double lead(const Candidate& c, const LumaThumb& current) {
        // Subtract unsigned timestamps before conversion so a newer packet
        // yields a negative lead without truncating either timestamp.
        const auto rx = c.entry.receivedUs;
        return current.captureUs >= rx ? double(current.captureUs - rx) / 1000.0 :
                                         -double(rx - current.captureUs) / 1000.0;
    }

    bool withinLead(const Candidate& c, const LumaThumb& current, double tolerance = leadWindowMs) const {
        return !stats.hasLearnedLead || std::abs(lead(c,current) - stats.learnedLeadMs) <= tolerance;
    }

    bool eligible(Candidate& c) const {
        return c.fresh && c.entry.stream == stream && !(c.entry.flags & FLAG_CUT) &&
               c.entry.frame > cutThrough && !c.badMotion();
    }

    struct FingerprintVote {
        Candidate* best = nullptr;
        float score = -2.f, runnerUp = -2.f, expectedScore = -2.f;
        unsigned scored = 0;

        bool decisive() const {
            return scored >= 2 && score >= fingerprintThreshold && score - runnerUp >= fingerprintMargin;
        }
    };

    FingerprintVote fingerprintVote(const LumaThumb& current, uint32_t expected = 0) {
        FingerprintVote vote;
        if (!lumaSync) return vote;
        RankedFingerprint captureRank{};
        for (auto& c : candidates) {
            if (!(c.entry.flags & FLAG_HAS_LUMA_FP) || !c.udpSnapshot || !c.fresh ||
                (expected && (c.entry.frame <= stats.match.frame ||
                              std::abs(int64_t(c.entry.frame) - expected) > 2))) continue;
            const auto ms = lead(c,current);
            if (ms < -8.0 || ms > 350.0 || !withinLead(c,current) || !eligible(c)) continue;
            if (!captureRank.norm)
                captureRank = rankFingerprint(boxLumaFingerprint(current));
            if (!captureRank.norm) return {};
            const auto candidateRank = rankFingerprint(c.udpSnapshot.lumaFp);
            if (!candidateRank.norm) continue;
            const auto score = rankZncc(captureRank,candidateRank);
            ++vote.scored;
            if (c.entry.frame == expected) vote.expectedScore = score;
            if (score > vote.score) {
                vote.runnerUp = vote.score;
                vote.score = score;
                vote.best = &c;
            } else vote.runnerUp = std::max(vote.runnerUp,score);
        }
        return vote;
    }

    void recordFingerprint(float score, bool acquire) {
        stats.fpCorrelation = score;
        ++stats.fpHits;
        if (acquire) ++stats.fpLocked;
    }

    Candidate* closestPrior(const LumaThumb& current, uint32_t after) {
        if (!stats.hasLearnedLead) return nullptr;
        Candidate* nearest = nullptr;
        double distance = leadWindowMs;
        for (auto& c : candidates) {
            if (!c.fresh || c.entry.stream != stream || c.entry.frame <= after) continue;
            const auto error = std::abs(lead(c,current) - stats.learnedLeadMs);
            if (error > distance || (nearest && error == distance && c.entry.frame > nearest->entry.frame)) continue;
            if (!eligible(c)) continue;
            distance = error;
            nearest = &c;
        }
        return nearest;
    }

    void consumeCut(uint32_t frame) {
        cutThrough = frame;
        cut = postCut = true;
        search();
    }

    bool cutBefore(uint32_t frame) {
        uint32_t newestCut = cutThrough;
        for (const auto& c : candidates) {
            if (c.fresh && c.entry.stream == stream && (c.entry.flags & FLAG_CUT) &&
                c.entry.frame > stats.match.frame && c.entry.frame < frame)
                newestCut = std::max(newestCut,c.entry.frame);
        }
        if (newestCut == cutThrough) return false;
        consumeCut(newestCut);
        return true;
    }

    void accept(const Candidate& c, const LumaThumb& current, SyncState state, bool learn = false, bool rebaseLead = false) {
        stats.state = state;
        stats.match = {stream, c.entry.frame};
        expectedFrame = c.entry.frame + 1;
        stats.leadMs = lead(c,current);
        if (stats.hasLearnedLead && !rebaseLead && state == SyncState::Locked) {
            leadErrors[nextLeadError++ % leadErrors.size()] = std::abs(stats.leadMs - stats.learnedLeadMs);
            stats.leadJitterMs = *std::max_element(leadErrors.begin(),leadErrors.end());
        }
        if (learn) {
            const double measured = stats.leadMs;
            const double estimate = stats.hasLearnedLead && !rebaseLead ? std::lerp(stats.learnedLeadMs,measured,0.10) : measured;
            stats.learnedLeadMs = std::clamp(estimate,0.0,350.0);
            stats.hasLearnedLead = true;
        }
        if (rebaseLead) {
            leadErrors.fill(0);
            stats.leadJitterMs = 0;
        }
        ++stats.matched;
        absentMisses = phaseWins = 0;
        postCut = false;
    }

    Candidate* match(const LumaThumb& current) {
        cut = streamChanged = holdDepth = depthOnly = slipped = false;
        stats.r0 = previous.valid ? residual(current, previous) : 0;
        stats.rhoExpected = stats.rhoBest = stats.fpCorrelation = -1;
        const Candidate* newest = nullptr;
        for (const auto& c : candidates) {
            if (!c.fresh) continue;
            if (!newest || c.entry.receivedUs > newest->entry.receivedUs) {
                newest = &c;
            } else if (c.entry.receivedUs == newest->entry.receivedUs) {
                // A replay or batched publisher can stamp adjacent entries at
                // the same instant. Prefer the active stream on a tie.
                if (c.entry.stream == newest->entry.stream ? c.entry.frame > newest->entry.frame :
                    c.entry.stream == stream || (newest->entry.stream != stream && c.entry.sourceUs > newest->entry.sourceUs))
                    newest = &c;
            }
        }
        if (newest && newest->entry.stream != stream) {
            streamChanged = stream != 0;
            stream = newest->entry.stream;
            cutThrough = 0;
            postCut = false;
            stats.hasLearnedLead = false;
            stats.learnedLeadMs = stats.leadJitterMs = 0;
            leadErrors.fill(0);
            search();
            if (streamChanged) return nullptr;
        }
        // Keep the legacy first-pair seed. A VGA3 visual match can also
        // establish its phase without a previous capture, using depth only.
        if (!previous.valid && std::none_of(candidates.begin(),candidates.end(),[&](const Candidate& c) {
            return lumaSync && c.fresh && (c.entry.flags & FLAG_HAS_LUMA_FP);
        })) return nullptr;

        const bool still = stats.r0 < staticResidual;
        const bool active = stats.r0 >= activeResidual;
        if (stats.state != SyncState::Search) {
            const uint32_t expected = expectedFrame;
            auto* e = find(expected);
            if (e && (e->entry.flags & FLAG_CUT)) {
                consumeCut(expected);
                return nullptr;
            }
            auto* prior = closestPrior(current, still ? stats.match.frame : expected - 1);
            auto fingerprint = !active ? fingerprintVote(current,expected) : FingerprintVote{};
            const auto canShiftByFingerprint = [&] { return fingerprint.decisive() && fingerprint.best != e; };
            if (still && prior && prior->lowMedianMotion() && !canShiftByFingerprint()) {
                // Never cross a cut while re-anchoring to a newer still pair.
                if (cutBefore(prior->entry.frame)) return nullptr;
                accept(*prior, current, SyncState::Coast);
                return prior;
            }
            if (e && !still && e->badMotion()) {
                accept(*e, current, SyncState::Locked);
                return e;
            }

            Candidate* best = nullptr;
            float bestScore = INFINITY;
            for (auto& c : candidates) {
                if (still || std::abs(int64_t(c.entry.frame) - expected) > 2 || !eligible(c)) continue;
                if (&c != e && !withinLead(c,current)) continue;
                const float score = residual(current, previous, &c) / std::max(stats.r0, 1e-4f);
                if (&c == e) stats.rhoExpected = score;
                if (score < bestScore || (score == bestScore && &c == e)) { bestScore = score; best = &c; }
            }
            if (best) stats.rhoBest = bestScore;
            const bool checked = active && stats.rhoExpected >= 0.f;
            const bool contradiction = best && best != e && stats.rhoExpected - bestScore >= slipMargin;
            const bool clear = checked && contradiction && bestScore <= lockThreshold;
            const bool geometryExpected = e && stats.rhoExpected >= 0.f &&
                withinLead(*e,current,active ? 85.0 : leadWindowMs) &&
                (!active || stats.rhoExpected <= lockThreshold) && !contradiction;
            if (active && !clear && !geometryExpected) fingerprint = fingerprintVote(current,expected);
            auto* phaseMatch = clear ? best : canShiftByFingerprint() ? fingerprint.best : nullptr;
            if (checked) ++stats.checked;
            if (phaseMatch) {
                ++stats.clear;
                const auto offset = int64_t(phaseMatch->entry.frame) - expected;
                if (offset == -2) ++stats.minus2;
                if (offset == -1) ++stats.minus1;
                if (offset == 1) ++stats.plus1;
                if (offset == 2) ++stats.plus2;
                const int direction = offset < 0 ? -1 : 1;
                phaseWins = direction == phaseDirection ? phaseWins + 1 : 1;
                phaseDirection = direction;
                if (phaseWins >= shiftWins) {
                    if (cutBefore(phaseMatch->entry.frame)) return nullptr;
                    ++stats.slips;
                    slipped = true;
                    accept(*phaseMatch,current,SyncState::Locked,true,true);
                    if (!clear) recordFingerprint(fingerprint.score,false);
                    return phaseMatch;
                }
            } else {
                phaseWins = 0;
            }
            if (!phaseMatch && e && fingerprint.expectedScore >= fingerprintThreshold) {
                if (cutBefore(e->entry.frame)) return nullptr;
                // Similar pictures can confirm the expected phase without measuring a new lead.
                accept(*e,current,SyncState::Locked,false);
                recordFingerprint(fingerprint.expectedScore,false);
                return e;
            }
            if (!phaseMatch && geometryExpected) {
                if (checked) ++stats.own;
                accept(*e, current, SyncState::Locked,stats.rhoExpected <= searchThreshold);
                return e;
            }
            if (e || prior) absentMisses = 0;
            else if (++absentMisses > maxAbsentPairs) {
                ++stats.slips;
                slipped = true;
                search();
                return nullptr;
            }
            const bool hitch = stats.r0 == 0.f && std::none_of(candidates.begin(),candidates.end(),[&](const Candidate& c) {
                return c.fresh && c.entry.stream == stream && c.entry.frame > expected;
            });
            if (!hitch) ++expectedFrame;
            if (prior && !hitch) stats.state = SyncState::Coast;
            if (!phaseMatch && prior && !still) {
                if (cutBefore(prior->entry.frame)) return nullptr;
                // Timing keeps depth anchored while the visual lane waits for
                // evidence. This does not commit a new frame offset or learn lead.
                depthOnly = true;
                return prior;
            }
            holdDepth = true;
            return nullptr;
        }

        const double cutLead = stats.hasLearnedLead ? stats.learnedLeadMs - 20.0 : 0.0;
        for (const auto& c : candidates) {
            if (c.fresh && c.entry.stream == stream && (c.entry.flags & FLAG_CUT) && c.entry.frame > cutThrough &&
                lead(c,current) >= cutLead) {
                cutThrough = c.entry.frame;
                cut = true;
            }
        }
        if (cut) { consumeCut(cutThrough); return nullptr; }
        const auto fingerprint = fingerprintVote(current);
        if (fingerprint.decisive()) {
            if (cutBefore(fingerprint.best->entry.frame)) return nullptr;
            accept(*fingerprint.best,current,SyncState::Locked,true);
            recordFingerprint(fingerprint.score,true);
            depthOnly = !previous.valid;
            return fingerprint.best;
        }
        if (!previous.valid) return nullptr;
        if (auto* prior = closestPrior(current, cutThrough)) {
            if (still && prior->lowMedianMotion()) {
                accept(*prior,current,SyncState::Coast);
                return prior;
            }
            if (postCut && !still) {
                stats.rhoBest = residual(current,previous,prior) / std::max(stats.r0,1e-4f);
                if (stats.rhoBest <= lockThreshold) {
                    accept(*prior,current,SyncState::Locked);
                    return prior;
                }
            }
        }
        if (still) return nullptr;
        const bool warm = stats.hasLearnedLead;
        const bool gateLead = warm && std::any_of(candidates.begin(),candidates.end(),[&](Candidate& c) {
            return eligible(c) && withinLead(c,current);
        });
        Candidate* best = nullptr;
        Candidate* tightPrior = nullptr;
        double tightPriorErr = 12.0;
        float bestScore = INFINITY;
        float runnerUpScore = INFINITY;
        float tightPriorScore = INFINITY;
        for (auto& c : candidates) {
            if (!eligible(c) || (gateLead && !withinLead(c,current))) continue;
            const float score = residual(current, previous, &c) / std::max(stats.r0, 1e-4f);
            if (score < bestScore) {
                runnerUpScore = bestScore;
                bestScore = score;
                best = &c;
            } else runnerUpScore = std::min(runnerUpScore,score);
            if (warm && score <= warmSearchThreshold) {
                const double err = std::abs(lead(c, current) - stats.learnedLeadMs);
                if (err <= tightPriorErr &&
                    (!tightPrior || err < tightPriorErr || c.entry.frame > tightPrior->entry.frame)) {
                    tightPriorErr = err;
                    tightPrior = &c;
                    tightPriorScore = score;
                }
            }
        }
        stats.rhoBest = best ? bestScore : -1;
        const bool marginOk = best && runnerUpScore - bestScore >= (warm ? warmSearchMargin : searchMargin);
        if (best && bestScore <= (warm ? warmSearchThreshold : searchThreshold) && !marginOk && tightPrior) {
            // Steady-speed walking or panning ties adjacent frames' warps; break
            // the tie using the candidate sitting tightly (< half a 40 FPS period)
            // on the learned lead while still requiring streak >= 2 below.
            best = tightPrior;
            bestScore = tightPriorScore;
            stats.rhoBest = tightPriorScore;
        } else if (!best || bestScore > (warm ? warmSearchThreshold : searchThreshold) || !marginOk) {
            best = nullptr;
        }
        if (!best) {
            streak = searchFrame = 0;
            return nullptr;
        }
        streak = (streak && best->entry.previous == searchFrame) ? streak + 1 : 1;
        searchFrame = best->entry.frame;
        stats.match = {stream, searchFrame};
        stats.leadMs = lead(*best,current);
        if (streak < (warm ? 2u : 3u)) return nullptr;
        accept(*best, current, SyncState::Locked,true,warm && !gateLead);
        return best;
    }
};

constexpr char dumpMagic[] = "VAUXD01";
constexpr unsigned dumpFrameCap = 2400;
constexpr size_t dumpByteCap = 768 * 1024 * 1024;
struct DumpFrame {
    uint64_t captureUs, observedUs;
    uint16_t fresh, changed;
    uint32_t reset;
};
static_assert(sizeof(DumpFrame) == 24 && sizeof(Motion) == 4 && slots == 16);

// An opt-in diagnostic writes only changed motion grids, excluding depth, on
// a background thread. If the fixed queue fills, keep a contiguous prefix.
class SyncDump {
public:
    static std::unique_ptr<SyncDump> open() {
        const auto length = GetEnvironmentVariableW(L"VEYRA_AUX_DUMP",nullptr,0);
        if (!length) return {};
        std::wstring path(length,L'\0');
        const auto copied = GetEnvironmentVariableW(L"VEYRA_AUX_DUMP",path.data(),length);
        if (!copied || copied >= length) return {};
        auto dump = std::make_unique<SyncDump>();
        dump->file_ = CreateFileW(path.c_str(),GENERIC_WRITE,FILE_SHARE_READ,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr);
        if (dump->file_ == INVALID_HANDLE_VALUE || !dump->write(dumpMagic,sizeof(dumpMagic))) {
            log::warn("aux-sync",std::format("paired dump open failed win32={}",GetLastError()));
            return {};
        }
        constexpr size_t recordBytes = sizeof(DumpFrame) + kThumbW*kThumbH +
            slots*(sizeof(Entry) + maxGridW*maxGridH*sizeof(Motion));
        for (auto& record : dump->records_) record.reserve(recordBytes);
        dump->writer_ = std::thread([ptr = dump.get()] { ptr->drain(); });
        return dump;
    }

    ~SyncDump() {
        if (writer_.joinable()) {
            stopping_.store(true,std::memory_order_release);
            queued_.release();
            writer_.join();
        }
        if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_);
    }

    void push(const LumaThumb& thumbnail, const CleanSync& sync, uint64_t observedUs, bool reset) {
        if (finished_ || writeFailed_.load(std::memory_order_relaxed)) return;
        if (produced_ - consumed_.load(std::memory_order_acquire) == records_.size()) {
            finished_ = true;
            log::warn("aux-sync","paired dump stopped at the writer queue limit");
            return;
        }
        DumpFrame header{thumbnail.captureUs,observedUs,0,0,reset};
        size_t size = sizeof(header) + sizeof(thumbnail.y);
        for (unsigned i = 0; i < slots; ++i) {
            const auto& c = sync.candidates[i];
            if (!c.fresh) continue;
            const auto bit = uint16_t(1u << i);
            header.fresh |= bit;
            if (std::memcmp(&previous_[i],&c.entry,sizeof(Entry)) == 0) continue;
            header.changed |= bit;
            size += sizeof(Entry) + (c.entry.bytes/6)*sizeof(Motion);
        }
        if (bytes_ + size > dumpByteCap) { finished_ = true; return; }
        auto& record = records_[produced_ % records_.size()];
        record.resize(size);
        auto* out = record.data();
        const auto append = [&](const void* src, size_t len) { std::memcpy(out,src,len); out += len; };
        append(&header,sizeof(header));
        append(thumbnail.y,sizeof(thumbnail.y));
        for (unsigned i = 0; i < slots; ++i) {
            if (!(header.changed & (1u << i))) continue;
            const auto& c = sync.candidates[i];
            // VAUXD01 contains only motion, so preserve its legacy flag contract.
            Entry stored = c.entry;
            stored.flags &= FLAG_CUT | FLAG_MV_INVALID;
            append(&stored,sizeof(stored));
            for (unsigned offset = 0; offset < c.entry.bytes; offset += 6) append(c.payload+offset,sizeof(Motion));
            previous_[i] = c.entry;
        }
        bytes_ += size;
        finished_ = ++produced_ == dumpFrameCap;
        published_.store(produced_,std::memory_order_release);
        queued_.release();
    }

private:
    bool write(const void* data, DWORD size) {
        DWORD written = 0;
        return WriteFile(file_,data,size,&written,nullptr) && written == size;
    }

    void drain() {
        unsigned consumed = 0;
        for (;;) {
            queued_.acquire();
            const bool stopping = stopping_.load(std::memory_order_acquire);
            if (consumed == published_.load(std::memory_order_acquire)) {
                if (stopping) return;
                continue;
            }
            const auto& record = records_[consumed % records_.size()];
            if (!writeFailed_.load(std::memory_order_relaxed) && !write(record.data(),DWORD(record.size()))) {
                writeFailed_.store(true,std::memory_order_relaxed);
                log::warn("aux-sync",std::format("paired dump write failed win32={}",GetLastError()));
            }
            consumed_.store(++consumed,std::memory_order_release);
        }
    }

    HANDLE file_ = INVALID_HANDLE_VALUE;
    std::array<Entry, slots> previous_{};
    static constexpr unsigned buffers = 4;
    std::array<std::vector<uint8_t>, buffers> records_;
    std::counting_semaphore<buffers+1> queued_{0};
    std::atomic<unsigned> published_{0}, consumed_{0};
    std::atomic<bool> stopping_{false}, writeFailed_{false};
    unsigned produced_ = 0;
    size_t bytes_ = sizeof(dumpMagic);
    bool finished_ = false;
    std::thread writer_;
};

// Two Q12.4 motion components + UNORM16 reversed-infinite depth in 6 bytes.
// Convert geometry to FSR's existing normal-Z 0.1..1000 metre projection.
constexpr char unpack[] = R"(
ByteAddressBuffer cells : register(t0);
RWTexture2D<float2> motion : register(u0);
RWTexture2D<float>  depth  : register(u1);
[numthreads(8,8,1)]
void main(uint3 p : SV_DispatchThreadID) {
    if (p.x >= workW || p.y >= workH) return;
    uint2 grid = (2*p.xy+1)*uint2(gridW,gridH)/(2*uint2(workW,workH));
    uint index = grid.y*gridW + grid.x;
    uint2 words = cells.Load2((index*6)&~3u);
    uint xy = (index&1) ? ((words.x>>16) | (words.y<<16)) : words.x;
    uint z = (index&1) ? (words.y>>16) : (words.y&65535u);
    int2 pixels = int2(asint(xy<<16)>>16, asint(xy)>>16);
    float2 mv = (float2(pixels)/16.0) * float2(workW,workH)/float2(renderW,renderH);
    bool hud = colorlessHud(p.xy, mv, nativeUiAt(p.xy));
    motion[p.xy] = hud ? float2(0,0) : mv;
#if AUX_NR
    depth[p.xy] = hud ? 1.0 : z/65535.0;
#else
    depth[p.xy] = hud ? 0.0 : saturate((1000.0/999.9) * (1.0 - 0.1*(z/65535.0)/sourceNear));
#endif
})";

D3D12_RESOURCE_BARRIER change(ID3D12Resource* res, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
    return b;
}
} // namespace

bool replaySyncDump(const wchar_t* path, SyncReplayStats& result) {
    result = {};
    std::ifstream file(std::filesystem::path(path),std::ios::binary);
    char magic[sizeof(dumpMagic)];
    if (!file.read(magic,sizeof(magic)) || std::memcmp(magic,dumpMagic,sizeof(magic)) != 0) return false;
    const auto read = [&](void* data, size_t size) {
        return bool(file.read(static_cast<char*>(data),static_cast<std::streamsize>(size)));
    };
    CleanSync sync;
    sync.prepare();
    std::vector<uint8_t> motion(maxGridW*maxGridH*sizeof(Motion));
    std::vector<double> leads, jitter;
    unsigned frames = 0, cutAt = 0;
    while (file.peek() != EOF) {
        DumpFrame header;
        LumaThumb thumb{};
        if (++frames > dumpFrameCap || !read(&header,sizeof(header)) || !read(thumb.y,sizeof(thumb.y)) ||
            (header.changed & ~header.fresh) || header.reset > 1) return false;
        thumb.captureUs = header.captureUs;
        thumb.valid = true;
        if (header.reset) sync.reset();
        for (unsigned i = 0; i < slots; ++i) {
            auto& c = sync.candidates[i];
            const auto bit = 1u << i;
            c.fresh = (header.fresh & bit) != 0;
            if (header.changed & bit) {
                if (!read(&c.entry,sizeof(c.entry)) || !validEntry(c.entry,header.observedUs)) return false;
                const auto cells = c.entry.bytes/6;
                if (!read(motion.data(),cells*sizeof(Motion))) return false;
                for (unsigned n = 0; n < cells; ++n)
                    std::memcpy(c.payload + n*6,motion.data() + n*sizeof(Motion),sizeof(Motion));
                c.sanityKnown = c.sanityRejected = false;
            }
            if (c.fresh && (!validEntry(c.entry,header.observedUs) || c.entry.frame % slots != i)) return false;
        }
        if (file.tellg() > static_cast<std::streamoff>(dumpByteCap)) return false;
        const auto prior = sync.stats.learnedLeadMs;
        const bool learned = sync.stats.hasLearnedLead;
        const auto matched = sync.stats.matched;
        sync.match(thumb);
        sync.previous = thumb;
        if (sync.streamChanged) cutAt = 0;
        switch (sync.stats.state) {
        case SyncState::Locked: ++result.locked; break;
        case SyncState::Coast: ++result.coast; break;
        case SyncState::Search: ++result.search; break;
        }
        if (sync.cut) {
            ++result.cuts;
            cutAt = frames;
        }
        if (sync.stats.matched != matched) {
            leads.push_back(sync.stats.leadMs);
            if (learned && sync.stats.state == SyncState::Locked) jitter.push_back(std::abs(sync.stats.leadMs - prior));
            if (cutAt) {
                ++result.recoveredCuts;
                result.maxRecoveryFrames = std::max(result.maxRecoveryFrames,frames-cutAt);
                cutAt = 0;
            }
        }
    }
    const auto percentile = [](std::vector<double>& values, size_t pct) {
        if (values.empty()) return 0.0;
        std::sort(values.begin(),values.end());
        return values[(values.size()*pct+99)/100-1];
    };
    result.unresolvedCuts = result.cuts - result.recoveredCuts;
    result.leadP50Ms = percentile(leads,50);
    result.leadP99Ms = percentile(leads,99);
    result.jitterP50Ms = percentile(jitter,50);
    result.jitterP99Ms = percentile(jitter,99);
    result.sync = sync.stats;
    return frames && !file.bad();
}

struct alignas(16) AuxDispatchParams {
    uint32_t w, h, gw, gh, rw, rh;
    float nearM;
    uint32_t flow, resetHud, hasColor;
    uint32_t sparseCount = 0, uiHistory = 0;
    float camRows[3][4]{};
    float camScale[2]{};
    uint32_t useCamCandidate = 0;
    uint32_t sparseMaskMode = 0;
    uint32_t uiW = 0, uiH = 0, uiFlags = 0, hasUiMask = 0;
    // VGA5.4: render-pixel sample offset of the source texels, see TaaJitter.
    // Only the aligned fuse permutation declares it.
    float jitterPx[2]{};
    // VGA5.5: see splitByExporter. 2.5 render pixels for a complete map.
    float splitSq = 6.25f;
    uint32_t alignedPad = 0;
};
static_assert(offsetof(AuxDispatchParams,sparseCount) == 40);
static_assert(offsetof(AuxDispatchParams,uiHistory) == 44);
static_assert(offsetof(AuxDispatchParams,camRows) == 48);
static_assert(offsetof(AuxDispatchParams,camScale) == 96);
static_assert(offsetof(AuxDispatchParams,useCamCandidate) == 104);
static_assert(offsetof(AuxDispatchParams,uiW) == 112 && offsetof(AuxDispatchParams,hasUiMask) == 124);
static_assert(offsetof(AuxDispatchParams,sparseMaskMode) == 108);
static_assert(offsetof(AuxDispatchParams,jitterPx) == 128 && offsetof(AuxDispatchParams,splitSq) == 136 &&
              sizeof(AuxDispatchParams) == 144);

struct Input::Impl {
    explicit Impl(const wchar_t* name) : mapName(std::wstring(name)+L".Frames"), lockName(std::wstring(name)+L".Lock") {}
    std::wstring mapName, lockName;
    std::shared_ptr<AuxUdpReceiver> udp;
    unsigned waitUs = 3500;
    bool waitUsExplicit = false;
    mutable uint32_t lastWaitTimeoutStream = 0;
    mutable uint32_t lastWaitTimeoutLatest = 0;
    std::array<SparseBgCell, maxSparse> sparseScratch;
    bool useDefaultTransport = false;
    HANDLE mapping = nullptr, mutex = nullptr;
    const uint8_t* view = nullptr;
    ULONGLONG retryAt = 0;
    struct Outputs {
        unsigned width = 0, height = 0, descriptorBase = 0;
        unsigned masklessFrames = 0;
        bool ready = false, hudReset = true, uiHistory = false;
        // fuseAligned serves frames that carry a TAA jitter. Null when none can arrive.
        ComPtr<ID3D12PipelineState> unpack, fuse, fuseAligned, clean;
        ComPtr<ID3D12Resource> motion, depth, hud, rawMotion, rawDepth;
    } fg, nr;
    // Final UAVs plus one input SRV table per parity. Only fused FG has
    // two more immutable tables, before any NR descriptors.
    static constexpr unsigned descriptorsPerOutput = 9;
    static constexpr unsigned rawUavs = descriptorsPerOutput, rawSrvs = rawUavs + 3;
    static constexpr unsigned fusedFgDescriptors = rawSrvs + 3;
    static constexpr size_t sparseIndexOffset = (maxPayload + 4 + 15) & ~size_t{15};
    static constexpr size_t sparseEntryOffset = sparseIndexOffset + maxGridW * maxGridH * sizeof(uint16_t);
    static constexpr size_t sparseUploadBytes = sparseEntryOffset + maxSparse * sizeof(SparseBgCell);
    static constexpr size_t uiOffset = (sparseUploadBytes + 15) & ~size_t{15};
    static_assert(uiOffset % 16 == 0);
    static_assert(sparseIndexOffset % 16 == 0 && sparseEntryOffset % 16 == 0);
    static_assert(offsetof(SparseBgCell,x) == 4 && offsetof(SparseBgCell,mask) == 10);
    Marker last{};
    Entry meta{};
    unsigned mvHoldPairsRemaining = 0;
    CleanSync sync;
    std::unique_ptr<SyncDump> dump = SyncDump::open();
    bool dumpReset = false;
    std::array<unsigned,3> warnedMapping{};
    std::array<unsigned,5> warnedExtent{};
    Mode configured = readMode();
    bool cameraFuse = [] {
        wchar_t value[2]{};
        return GetEnvironmentVariableW(L"VEYRA_AUX_CAMERA_FUSE",value,2) != 1 || value[0] != L'0';
    }();
    float fgFovY = 0;
    CameraMotion stagedCamera[2]{}, fgCamera;
    std::array<uint8_t, maxPayload> markerCameraPayload;
    bool loggedCameraMotion = false;
    unsigned descriptorSize = 0;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12DescriptorHeap> descriptors;
    ComPtr<ID3D12Resource> upload[2];
    ComPtr<ID3D12Fence> uploadFence[2];
    uint64_t readThrough[2]{};
    uint8_t* mapped[2]{};
    unsigned sparseCounts[2]{};
    bool sparseEnabled = false;
    bool uiEnabled = false, uiValid[2]{};
    // VEYRA_AUX_JITTER: 1 uses the stream's TAA jitter, 0 ignores it, -1 negates it.
    int jitterSign = 1;
    TaaJitter jitter[2]{};
    uint8_t frameExtFlags[2]{};
    uint16_t sparseFloor[2]{};
    bool rimDilate = true;
    // These bits belong to the next graph submission for this upload parity.
    // Separate descriptor tables keep NR and FG from rewriting each other's SRVs.
    bool fgRecorded[2]{}, nrRecorded[2]{};
    ~Impl() {
        for (unsigned i=0; i<2; ++i) if (mapped[i]) upload[i]->Unmap(0,nullptr);
        if (view) UnmapViewOfFile(view);
        if (mapping) CloseHandle(mapping);
        if (mutex) CloseHandle(mutex);
    }
    bool connect(ULONGLONG now, unsigned captureW, unsigned captureH, uint32_t stream) {
        if (view) return true;
        if (now < retryAt) return false;
        retryAt = now + 250'000;
        if (!mutex) mutex = OpenMutexW(SYNCHRONIZE | MUTEX_MODIFY_STATE,FALSE,lockName.c_str());
        if (!mapping) mapping = OpenFileMappingW(FILE_MAP_READ,FALSE,mapName.c_str());
        if (mutex && mapping) {
            view = static_cast<const uint8_t*>(MapViewOfFile(mapping,FILE_MAP_READ,0,0,slotBytes*slots));
            if (!view) {
                const auto error = GetLastError();
                // A running Phase 1 sender may still own the smaller mapping.
                // Release the handle so its replacement can create 16 slots.
                CloseHandle(mapping);
                mapping = nullptr;
                const std::array<unsigned,3> key{stream,captureW,captureH};
                if (warnedMapping != key) {
                    warnedMapping = key;
                    log::warn("aux-sync",std::format("mailbox map failed win32={} stream={} capture={}x{} requiredSlots={}",
                        error,stream,captureW,captureH,slots));
                }
            }
        }
        return view != nullptr;
    }

    bool lockMailbox(uint64_t now, unsigned captureW, unsigned captureH, uint32_t stream) {
        if (!connect(now,captureW,captureH,stream)) return false;
        const auto lock = WaitForSingleObject(mutex, 0);
        if (lock == WAIT_ABANDONED) ReleaseMutex(mutex);
        return lock == WAIT_OBJECT_0;
    }

    void warnExtent(const Entry& e, unsigned captureW, unsigned captureH) {
        if (!e.stream || (e.displayW == captureW && e.displayH == captureH)) return;
        const std::array<unsigned,5> key{e.stream,captureW,captureH,e.displayW,e.displayH};
        if (warnedExtent == key) return;
        warnedExtent = key;
        log::warn("aux-sync",std::format("mailbox capture extent mismatch stream={} wire={}x{} capture={}x{}",
            e.stream,e.displayW,e.displayH,captureW,captureH));
    }

    bool canUpload(unsigned parity) const {
        if (!uploadFence[parity]) return true;
        const auto completed = uploadFence[parity]->GetCompletedValue();
        return completed != UINT64_MAX && completed >= readThrough[parity];
    }

    void invalidateOutputs() {
        fg.ready = nr.ready = false;
        fg.hudReset = nr.hudReset = true;
        fg.uiHistory = nr.uiHistory = false;
        fg.masklessFrames = nr.masklessFrames = 0;
        clearCameraMotion();
    }

    void clearCameraMotion() {
        stagedCamera[0] = stagedCamera[1] = fgCamera = {};
    }

    void dispatch(ID3D12GraphicsCommandList* list, unsigned parity, Outputs& output, Mode mode,
                  const FusionInputs& inputs, const CameraMotion* camera = nullptr);

    void writeSrvs(unsigned base, ID3D12Resource* first, ID3D12Resource* second, ID3D12Resource* flow) {
        auto cpu = descriptors->GetCPUDescriptorHandleForHeapStart();
        cpu.ptr += base*descriptorSize;
        ID3D12Resource* resources[] = {first,second,flow};
        for (unsigned i = 0; i < 3; ++i) {
            D3D12_SHADER_RESOURCE_VIEW_DESC nullView{};
            nullView.Format = i == 2 ? DXGI_FORMAT_R16G16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM;
            nullView.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            nullView.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            nullView.Texture2D.MipLevels = 1;
            device->CreateShaderResourceView(resources[i],resources[i] ? nullptr : &nullView,cpu);
            cpu.ptr += descriptorSize;
        }
    }

    // The primary cell data and its sparse regions share the existing per-parity
    // upload fence. A frame without sparse entries leaves both regions untouched.
    void stageSparse(unsigned parity, std::span<const SparseBgCell> sparse) {
        if (!sparseEnabled || sparse.empty()) return;
        auto* indices = reinterpret_cast<uint16_t*>(mapped[parity] + sparseIndexOffset);
        auto* entries = mapped[parity] + sparseEntryOffset;
        const auto roundedCells = (unsigned(meta.gridW) * meta.gridH + 1u) & ~1u;
        std::fill_n(indices, roundedCells, uint16_t{0});
        // The aligned shader reads a cell's colour hint from above its index.
        for (unsigned i = 0; i < sparse.size(); ++i)
            indices[sparse[i].index & sparseIndexMask] = uint16_t(i + 1);
        std::memcpy(entries, sparse.data(), sparse.size_bytes());
        sparseCounts[parity] = unsigned(sparse.size());
    }

    Selection stage(const Entry& e, const uint8_t* payload, unsigned parity, bool badMotion) {
        Selection result;
        result.depthValid = true;
        result.mvFlaggedInvalid = (e.flags & FLAG_MV_INVALID) != 0;
        result.mvSanityRejected = badMotion && !result.mvFlaggedInvalid;
        if (badMotion) mvHoldPairsRemaining = mvHoldPairs;
        else if (mvHoldPairsRemaining) {
            --mvHoldPairsRemaining;
            result.mvHoldActive = true;
        } else result.mvValid = true;
        std::memcpy(mapped[parity], payload, e.bytes);
        std::memset(mapped[parity] + e.bytes, 0, 4); // pad the final aligned GPU load
        sparseCounts[0] = sparseCounts[1] = 0;
        jitter[0] = jitter[1] = {};
        frameExtFlags[0] = frameExtFlags[1] = 0;
        sparseFloor[0] = sparseFloor[1] = 0;
        meta = e;
        return result;
    }
};

Input::Input(const wchar_t* channel)
    : p_(std::make_unique<Impl>(channel ? channel : L"Local\\VeyraAuxV1")) {
    p_->useDefaultTransport = !channel;
}
Input::~Input() = default;

bool Input::initialize(ID3D12Device* device, unsigned width, unsigned height, unsigned nrW, unsigned nrH) {
    if (!device || !width || !height || width>8192 || height>8192 ||
        bool(nrW) != bool(nrH) || nrW>8192 || nrH>8192) return false;
    auto& p = *p_;
    if (p.useDefaultTransport) {
        wchar_t bind[22]{}, peer[16]{};
        const auto bindSize = GetEnvironmentVariableW(L"VEYRA_AUX_UDP_BIND", bind, DWORD(std::size(bind)));
        if (bindSize) {
            if (bindSize >= std::size(bind) ||
                GetEnvironmentVariableW(L"VEYRA_AUX_UDP_PEER", peer, DWORD(std::size(peer))) >= std::size(peer)) {
                log::warn("aux-udp", "IPv4 bind or peer exceeds the supported length");
                return false;
            }
            p.udp = AuxUdpReceiver::acquire(bind, peer);
            if (!p.udp) return false;
            wchar_t value[32]{};
            const auto length = GetEnvironmentVariableW(L"VEYRA_AUX_WAIT_MS",value,DWORD(std::size(value)));
            if (length && length < std::size(value)) {
                wchar_t* end = nullptr;
                const double ms = std::wcstod(value,&end);
                if (end != value && !*end && std::isfinite(ms)) {
                    p.waitUs = unsigned(std::lround(std::clamp(ms,0.0,8.0)*1000.0));
                    p.waitUsExplicit = true;
                }
            }
            p.sync.prepare();
        }
    }
    p.device = device;
    wchar_t rimSetting[2]{};
    p.rimDilate = GetEnvironmentVariableW(L"VEYRA_AUX_RIM_DILATE",rimSetting,2) != 1 || rimSetting[0] != L'0';
    wchar_t sparseSetting[2]{};
    p.sparseEnabled = p.udp && p.configured != Mode::Raw &&
        (GetEnvironmentVariableW(L"VEYRA_AUX_SPARSE_BG", sparseSetting, 2) != 1 || sparseSetting[0] != L'0');
    wchar_t uiSetting[2]{};
    p.uiEnabled = p.udp && (GetEnvironmentVariableW(L"VEYRA_AUX_UI_MASK",uiSetting,2) != 1 || uiSetting[0] != L'0');
    // The jitter sign comes from disassembly. 0 and -1 are the live A/B for it.
    wchar_t jitterSetting[3]{};
    const auto jitterLength = GetEnvironmentVariableW(L"VEYRA_AUX_JITTER",jitterSetting,3);
    p.jitterSign = jitterLength == 1 && jitterSetting[0] == L'0' ? 0 :
        (jitterLength == 2 && jitterSetting[0] == L'-' && jitterSetting[1] == L'1' ? -1 : 1);
    if (p.jitterSign != 1) log::info("aux-guidance",std::format("VEYRA_AUX_JITTER sign={}",p.jitterSign));
    p.descriptorSize = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_DESCRIPTOR_RANGE uav{D3D12_DESCRIPTOR_RANGE_TYPE_UAV,3,0,0,0};
    // Separate t3 so clean can reuse the current colour in this parity's
    // fuse table. Neither the heap nor the immutable raw pair grows.
    D3D12_DESCRIPTOR_RANGE srv{D3D12_DESCRIPTOR_RANGE_TYPE_SRV,2,1,0,0};
    D3D12_DESCRIPTOR_RANGE third{D3D12_DESCRIPTOR_RANGE_TYPE_SRV,1,3,0,0};
    // 36 constants, four root SRVs and three tables = 47 DWORDs.
    D3D12_ROOT_PARAMETER params[8]{};
    params[0].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants={0,0,sizeof(AuxDispatchParams)/sizeof(uint32_t)};
    params[1].ParameterType=D3D12_ROOT_PARAMETER_TYPE_SRV;
    params[1].Descriptor={0,0};
    params[2].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[2].DescriptorTable={1,&uav};
    params[3].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[3].DescriptorTable={1,&srv};
    params[4].ParameterType=D3D12_ROOT_PARAMETER_TYPE_SRV;
    params[4].Descriptor={4,0};
    params[5].ParameterType=D3D12_ROOT_PARAMETER_TYPE_SRV;
    params[5].Descriptor={5,0};
    params[6].ParameterType=D3D12_ROOT_PARAMETER_TYPE_SRV;
    params[6].Descriptor={6,0};
    params[7].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[7].DescriptorTable={1,&third};
    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxAnisotropy = 1;
    sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    D3D12_ROOT_SIGNATURE_DESC sig{UINT(std::size(params)),params,1,&sampler,D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> blob;
    if (FAILED(D3D12SerializeRootSignature(&sig,D3D_ROOT_SIGNATURE_VERSION_1,&blob,nullptr)) ||
        FAILED(device->CreateRootSignature(0,blob->GetBufferPointer(),blob->GetBufferSize(),IID_PPV_ARGS(&p.root)))) return false;
    const auto compile = [&](const char* text, size_t bytes, const char* name, bool reversed,
                             ComPtr<ID3D12PipelineState>& pso, bool aligned = false) {
        ComPtr<ID3DBlob> shader, errors;
        const D3D_SHADER_MACRO defines[] = {{"AUX_NR",reversed ? "1" : "0"}, {"AUX_ALIGNED",aligned ? "1" : "0"},
                                            {nullptr,nullptr}};
        std::string source(auxShaderCommon);
        source.append(text,bytes);
        if (FAILED(D3DCompile(source.data(), source.size(), name, defines, nullptr, "main", "cs_5_1",
                             D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &shader, &errors))) {
            if (errors) OutputDebugStringA(static_cast<const char*>(errors->GetBufferPointer()));
            return false;
        }
        D3D12_COMPUTE_PIPELINE_STATE_DESC compute{};
        compute.pRootSignature = p.root.Get();
        compute.CS = {shader->GetBufferPointer(), shader->GetBufferSize()};
        return SUCCEEDED(device->CreateComputePipelineState(&compute, IID_PPV_ARGS(&pso)));
    };
    const unsigned fgDescriptors = p.configured == Mode::Raw ? Impl::descriptorsPerOutput : Impl::fusedFgDescriptors;
    D3D12_DESCRIPTOR_HEAP_DESC heapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
        fgDescriptors + (nrW ? Impl::descriptorsPerOutput : 0u),D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,0};
    if (FAILED(device->CreateDescriptorHeap(&heapDesc,IID_PPV_ARGS(&p.descriptors)))) return false;
    auto handle=p.descriptors->GetCPUDescriptorHandleForHeapStart();
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type=D3D12_HEAP_TYPE_DEFAULT; heap.CreationNodeMask=heap.VisibleNodeMask=1;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.DepthOrArraySize=desc.MipLevels=1;
    desc.SampleDesc.Count=1;
    desc.Flags=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    auto texture=[&](DXGI_FORMAT format, ComPtr<ID3D12Resource>& result, D3D12_RESOURCE_STATES initial){
        desc.Format=format;
        if (FAILED(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,initial,nullptr,IID_PPV_ARGS(&result)))) return false;
        D3D12_UNORDERED_ACCESS_VIEW_DESC v{};
        v.Format=format; v.ViewDimension=D3D12_UAV_DIMENSION_TEXTURE2D;
        device->CreateUnorderedAccessView(result.Get(),nullptr,&v,handle);
        handle.ptr += p.descriptorSize;
        return true;
    };
    const auto initializeOutput = [&](Impl::Outputs& out, unsigned w, unsigned h, bool reversed) {
        out.width = w; out.height = h;
        out.descriptorBase = reversed ? fgDescriptors : 0;
        desc.Width = w; desc.Height = h;
        handle = p.descriptors->GetCPUDescriptorHandleForHeapStart();
        handle.ptr += out.descriptorBase*p.descriptorSize;
        if (!compile(unpack,sizeof(unpack)-1,reversed ? "AuxUnpackNr" : "AuxUnpack",reversed,out.unpack) ||
            !texture(DXGI_FORMAT_R16G16_FLOAT,out.motion,D3D12_RESOURCE_STATE_COMMON) ||
            !texture(DXGI_FORMAT_R32_FLOAT,out.depth,D3D12_RESOURCE_STATE_COMMON)) return false;
        if (p.configured == Mode::Raw) {
            if (p.uiEnabled) return texture(DXGI_FORMAT_R32_FLOAT,out.hud,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            D3D12_UNORDERED_ACCESS_VIEW_DESC nullHud{};
            nullHud.Format = DXGI_FORMAT_R32_FLOAT;
            nullHud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            device->CreateUnorderedAccessView(nullptr,nullptr,&nullHud,handle);
            return true;
        }
        if (!compile(fuseShader,sizeof(fuseShader)-1,reversed ? "AuxFuseNr" : "AuxFuse",reversed,out.fuse) ||
            (p.udp && p.jitterSign && !compile(fuseShader,sizeof(fuseShader)-1,
                reversed ? "AuxFuseAlignedNr" : "AuxFuseAligned",reversed,out.fuseAligned,true)) ||
            !texture(DXGI_FORMAT_R32_FLOAT,out.hud,D3D12_RESOURCE_STATE_UNORDERED_ACCESS)) return false;
        if (reversed) return true;
        handle = p.descriptors->GetCPUDescriptorHandleForHeapStart();
        handle.ptr += Impl::rawUavs*p.descriptorSize;
        if (!compile(cleanShader,sizeof(cleanShader)-1,"AuxClean",false,out.clean) ||
            !texture(DXGI_FORMAT_R16G16_FLOAT,out.rawMotion,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) ||
            !texture(DXGI_FORMAT_R32_FLOAT,out.rawDepth,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)) return false;
        device->CreateUnorderedAccessView(out.hud.Get(),nullptr,nullptr,handle);
        p.writeSrvs(Impl::rawSrvs,out.rawMotion.Get(),out.rawDepth.Get(),nullptr);
        return true;
    };
    if (!initializeOutput(p.fg,width,height,false) || (nrW && !initializeOutput(p.nr,nrW,nrH,true))) return false;
    heap.Type=D3D12_HEAP_TYPE_UPLOAD; desc={};
    desc.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width=p.uiEnabled ? Impl::uiOffset + uiRawBytes : p.sparseEnabled ? Impl::sparseUploadBytes : maxPayload+4;
    desc.Height=1;
    desc.DepthOrArraySize=desc.MipLevels=1; desc.SampleDesc.Count=1; desc.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    const D3D12_RANGE noRead{0,0};
    for (unsigned i=0;i<2;++i) {
        if (FAILED(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_GENERIC_READ,nullptr,IID_PPV_ARGS(&p.upload[i]))) ||
            FAILED(p.upload[i]->Map(0,&noRead,reinterpret_cast<void**>(&p.mapped[i])))) return false;
    }
    return true;
}

bool Input::waitForExpectedFrame(unsigned parity, const std::function<void()>& checkpoint) const {
    auto& p = *p_;
    auto& sync = p.sync;
    const auto stream = sync.stream, expected = sync.expectedFrame;
    const bool tracking = sync.stats.state == SyncState::Locked || sync.stats.state == SyncState::Coast;
    if (!p.udp || !p.waitUs || !tracking || !stream || !expected ||
        !sync.previous.valid || parity > 1 || !p.canUpload(parity) ||
        p.udp->hasReached(stream,expected) || p.udp->streamChanged(stream)) return false;

    // On a stalled/paused stream, latestFrame does not advance after a timeout,
    // so consecutive misses still spend only one wait budget (even when static
    // hitch handling keeps expectedFrame unchanged). On an active stream where
    // a new frame arrived just after timeout, resume waiting so tight-phase
    // jitter does not snowball into depth-hold and SEARCH.
    constexpr uint64_t activeStreamMaxAgeUs = 80'000;
    constexpr unsigned tightPhaseWaitUs = 7500;
    constexpr double tightPhaseLeadMs = 12.0;
    const uint32_t latest = p.udp->latestFrame(stream);
    const bool progressedAfterTimeout =
        p.lastWaitTimeoutStream != stream || int32_t(latest - p.lastWaitTimeoutLatest) > 0;
    const bool allowRetryWait = sync.absentMisses == 0 ||
        (sync.absentMisses <= 2 && progressedAfterTimeout);
    const uint64_t startUs = qpcUs();
    if (!allowRetryWait || !p.udp->isRecent(stream, startUs, activeStreamMaxAgeUs)) return false;

    const bool tightPhase = (sync.stats.hasLearnedLead && sync.stats.learnedLeadMs < tightPhaseLeadMs) ||
                            (sync.stats.match.frame != 0 && sync.stats.leadMs < tightPhaseLeadMs);
    const unsigned budgetUs = (!p.waitUsExplicit && tightPhase)
                                  ? std::max(p.waitUs, tightPhaseWaitUs)
                                  : p.waitUs;
    const uint64_t deadline = startUs + budgetUs;
    ++sync.stats.waitCalls;
    for (;;) {
        const auto now = qpcUs();
        if (now >= deadline) {
            p.lastWaitTimeoutStream = stream;
            p.lastWaitTimeoutLatest = p.udp->latestFrame(stream);
            return false;
        }
        const auto sliceUs = std::min(waitSliceUs, unsigned(deadline - now));
        if (p.udp->waitForFrame(stream,expected,sliceUs)) {
            p.lastWaitTimeoutStream = 0;
            ++sync.stats.waitHits;
            return true;
        }
        if (checkpoint) checkpoint();
        if (p.udp->streamChanged(stream)) return false;
    }
}

Selection Input::select(Marker current, unsigned width, unsigned height, bool reset, unsigned parity,
                        const LumaThumb* thumbnail, bool estimateFgCameraMotion) {
    auto& p = *p_;
    // The next FG record can only expose a solution for this fresh upload.
    p.clearCameraMotion();
    p.uiValid[0] = p.uiValid[1] = false;
    const Marker previous = p.last;
    p.last = current;
    if (reset || (current && current.stream != p.meta.stream)) {
        p.mvHoldPairsRemaining = 0;
        p.invalidateOutputs();
    }
    if (reset) {
        p.sync.reset();
        p.dumpReset = true;
    }
    if (!p.fg.unpack || parity > 1) return {};
    // If a discarded list never reached submitted(), its outputs are not ready.
    p.fgRecorded[parity] = p.nrRecorded[parity] = false;
    const auto now = qpcUs();
    const auto stageLayers = [&](const AuxUdpReceiver::Snapshot& snapshot, const Selection& selection) {
        if (!snapshot || !selection.mvValid) return;
        const auto index = snapshot.entry.frame % slots;
        if (p.uiEnabled && snapshot.hasUiMask) {
            // A failed sequence check leaves any copied bytes inaccessible to the GPU.
            auto* words = reinterpret_cast<uint32_t*>(p.mapped[parity] + Impl::uiOffset);
            p.uiValid[parity] = p.udp->copyUiMask(index,snapshot,{words,uiWords});
        }
        if (p.sparseEnabled && snapshot.sparseCount && snapshot.sparseCount <= maxSparse) {
            auto cells = std::span(p.sparseScratch).first(snapshot.sparseCount);
            if (p.udp->copySparse(index,snapshot,cells)) p.stageSparse(parity,cells);
        }
        if (p.jitterSign) {
            p.jitter[parity] = snapshot.jitter;
            p.frameExtFlags[parity] = snapshot.frameExtFlags;
            p.sparseFloor[parity] = snapshot.sparseFloor;
        }
    };
    if (current || !thumbnail || !thumbnail->valid) {
        if (current && p.sync.previous.valid) {
            p.sync.reset();
            p.dumpReset = true;
            p.mvHoldPairsRemaining = 0;
            p.invalidateOutputs();
        }
        if (reset || !current || !previous || current.stream != previous.stream ||
            current.frame <= previous.frame || !p.canUpload(parity)) return {};
        const unsigned index = current.frame % slots;
        const uint8_t* payload = nullptr;
        AuxUdpReceiver::Snapshot udpSnapshot;
        Entry e{};
        if (p.udp) {
            udpSnapshot = p.udp->snapshot(index);
            e = udpSnapshot.entry;
        } else {
            if (!p.lockMailbox(now,width,height,current.stream)) return {};
            const auto* base = p.view + index*slotBytes;
            std::memcpy(&e, base, sizeof(e));
            payload = base + sizeof(e);
        }
        Selection result;
        const bool matchingMarker = (p.udp || fitsMailbox(e)) && validEntry(e,now,bool(p.udp)) &&
                                    e.stream == current.stream && e.frame == current.frame;
        if (matchingMarker && matchesCapture(e,width,height,p.fg.width,p.fg.height) &&
            e.previous == previous.frame &&
            (p.meta.stream != e.stream || p.meta.frame != e.previous || e.sourceUs > p.meta.sourceUs)) {
            if (e.flags & FLAG_CUT) {
                p.mvHoldPairsRemaining = 0;
                p.invalidateOutputs();
                result.cut = true;
            } else {
                if (p.udp) {
                    auto cells = std::span(p.markerCameraPayload).first(e.bytes);
                    if (!p.udp->copy(index, udpSnapshot, cells)) return {};
                    payload = cells.data();
                }
                const bool bad = (e.flags & FLAG_MV_INVALID) || motionFailsSanity(payload, unsigned(e.gridW)*e.gridH);
                result = p.stage(e, payload, parity, bad);
                stageLayers(udpSnapshot, result);
                if (!p.udp && estimateFgCameraMotion && result.mvValid)
                    std::memcpy(p.markerCameraPayload.data(),payload,e.bytes);
            }
        }
        if (!p.udp) ReleaseMutex(p.mutex);
        if (matchingMarker) p.warnExtent(e,width,height);
        if (estimateFgCameraMotion && result.depthValid && result.mvValid)
            p.stagedCamera[parity] = estimateCameraMotion(e,p.markerCameraPayload.data(),p.fg.width,p.fg.height);
        return result;
    }

    p.sync.prepare();
    if (p.udp || p.lockMailbox(now,width,height,p.sync.stream)) {
        const auto mismatch = p.sync.snapshot(p.view,p.udp.get(),width,height,p.fg.width,p.fg.height,now);
        if (!p.udp) ReleaseMutex(p.mutex);
        p.warnExtent(mismatch,width,height);
    } else {
        for (auto& c : p.sync.candidates) c.fresh = false;
    }
    if (p.dump) {
        p.dump->push(*thumbnail,p.sync,now,p.dumpReset);
        p.dumpReset = false;
    }
    auto* candidate = p.sync.match(*thumbnail);
    p.sync.previous = *thumbnail;
    if (p.sync.streamChanged || p.sync.cut) {
        p.mvHoldPairsRemaining = 0;
        p.invalidateOutputs();
    }
    if (!candidate || !p.canUpload(parity)) {
        Selection result;
        result.cut = p.sync.cut;
        if (p.sync.slipped) p.invalidateOutputs();
        if (p.sync.holdDepth && (p.fg.ready || p.nr.ready)) {
            result.depthValid = result.reusePreviousDepth = true;
            ++p.sync.stats.depthHoldCount;
            ++p.sync.stats.mvFallback;
        }
        return result;
    }

    auto result = p.stage(candidate->entry, candidate->payload, parity, candidate->badMotion());
    if (p.sync.depthOnly) result.mvValid = false;
    if (p.sync.stats.state != SyncState::Search) stageLayers(candidate->udpSnapshot, result);
    if (!result.mvValid) ++p.sync.stats.mvFallback;
    if (estimateFgCameraMotion && result.depthValid && result.mvValid &&
        !reset && !p.sync.cut && !p.sync.streamChanged && !p.sync.slipped)
        p.stagedCamera[parity] = estimateCameraMotion(p.meta,candidate->payload,p.fg.width,p.fg.height);
    return result;
}

Mode Input::configuredMode() const { return p_->configured; }
bool Input::cameraFuseEnabled() const { return p_->cameraFuse; }
const SyncStats& Input::syncStats() const { return p_->sync.stats; }

Mode Input::mode(const FusionInputs& inputs) const {
    return p_->fg.fuse && inputs.current && inputs.previous ? p_->configured : Mode::Raw;
}

void Input::Impl::dispatch(ID3D12GraphicsCommandList* list, unsigned parity, Outputs& out,
                           Mode active, const FusionInputs& inputs, const CameraMotion* camera) {
    auto* mv = out.motion.Get();
    auto* z = out.depth.Get();
    const bool hasColor = inputs.current && inputs.previous;
    const bool clean = active != Mode::Raw && hasColor && out.clean;
    constexpr auto srv = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    constexpr auto uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    // Both passes run on the graph queue. The private pair starts and ends
    // each recording in SRV state, independent of the CPU upload parity.
    const D3D12_RESOURCE_BARRIER before[] = {
        change(mv,D3D12_RESOURCE_STATE_COMMON,uav), change(z,D3D12_RESOURCE_STATE_COMMON,uav),
        change(out.rawMotion.Get(),srv,uav), change(out.rawDepth.Get(),srv,uav)};
    list->ResourceBarrier(clean ? 4 : 2,before);
    ID3D12DescriptorHeap* heaps[] = {descriptors.Get()};
    list->SetDescriptorHeaps(1,heaps);
    list->SetComputeRootSignature(root.Get());
    // Fallback suppresses the current mask. Only invalidateOutputs resets history.
    out.uiHistory |= uiValid[parity];
    out.masklessFrames = uiValid[parity] ? 0u : std::min(out.masklessFrames + 1u, 16u);
    AuxDispatchParams c{out.width,out.height,meta.gridW,meta.gridH,meta.renderW,meta.renderH,meta.nearM,
                        active == Mode::Hybrid && inputs.flow, out.hudReset, hasColor};
    // Bit 0 retains the colourless history contract. Only AuxClean needs bit 1.
    c.uiHistory = out.uiHistory ? (out.masklessFrames <= 8u ? 3u : 1u) : 0u;
    if (uiValid[parity]) {
        c.uiW = uiWidth;
        c.uiH = uiHeight;
        c.uiFlags = meta.reserved;
        c.hasUiMask = 1;
    }
    if (active != Mode::Raw && hasColor) c.sparseCount = sparseCounts[parity];
    const bool v5Mask = active != Mode::Raw && hasColor && (meta.flags & FLAG_SPARSE_MASK16) != 0;
    // If sparse staging was skipped, an absent slot cannot certify a pure cell.
    const bool v5Truncated = (meta.flags & FLAG_SPARSE_TRUNCATED) != 0 ||
        ((meta.flags & FLAG_HAS_SPARSE_BG) != 0 && sparseCounts[parity] == 0);
    c.sparseMaskMode = v5Mask ? (1u | (v5Truncated ? 2u : 0u)) : 0u;
    // A frame with a TAA jitter runs the aligned permutation. Every other
    // frame runs the VGA5.3 shader.
    const bool aligned = v5Mask && jitter[parity] && out.fuseAligned;
    if (aligned) {
        c.jitterPx[0] = float(jitterSign) * jitter[parity].x;
        c.jitterPx[1] = float(jitterSign) * jitter[parity].y;
        // A VGA5.5 map that states its floor is still complete for layers
        // moving further apart: bit 2 replaces the frame-wide fallback. A
        // dropped cell has 4 * |difference|^2 < floor, and the shader's limit
        // is 5/3 of that distance, as 2.5 is of the exporter's 1.5.
        const unsigned floor = sparseFloor[parity];
        if ((meta.flags & FLAG_SPARSE_TRUNCATED) != 0 && sparseCounts[parity] != 0 && floor != 0) {
            // Bit 3 limits the floor to sky. 0xffff promises no sky rank,
            // even when the motion exceeds the 16-bit rank range.
            const bool skyOnly = clean && (frameExtFlags[parity] & frameExtFlagSkyOnlyTrunc) != 0;
            if (skyOnly || floor != sparseFloorUnbounded) {
                c.sparseMaskMode = 1u | (skyOnly ? 8u : 4u);
                c.splitSq = floor == sparseFloorUnbounded ? std::numeric_limits<float>::max() :
                    std::max(c.splitSq, float(floor) * (25.f / 36.f));
            }
        }
    }
    if (clean && rimDilate) c.sparseMaskMode |= 16u;
    list->SetPipelineState(active == Mode::Raw ? out.unpack.Get() :
                           aligned ? out.fuseAligned.Get() : out.fuse.Get());
    if (active != Mode::Raw && hasColor && camera && camera->valid) {
        for (unsigned row = 0; row < 3; ++row) {
            std::copy_n(camera->rot[row],3,c.camRows[row]);
            c.camRows[row][3] = camera->trans[row];
        }
        c.camScale[0] = camera->scaleX;
        c.camScale[1] = camera->scaleY;
        c.useCamCandidate = 1;
    }
    list->SetComputeRoot32BitConstants(0,sizeof(c)/sizeof(uint32_t),&c,0);
    const auto uploadAddress = upload[parity]->GetGPUVirtualAddress();
    list->SetComputeRootShaderResourceView(1,uploadAddress);
    list->SetComputeRootShaderResourceView(6,uploadAddress + (c.hasUiMask ? uiOffset : 0));
    if (active != Mode::Raw) {
        list->SetComputeRootShaderResourceView(4,uploadAddress + (c.sparseCount ? sparseIndexOffset : 0));
        list->SetComputeRootShaderResourceView(5,uploadAddress + (c.sparseCount ? sparseEntryOffset : 0));
    }
    const auto gpu = [&](unsigned base) {
        auto handle = descriptors->GetGPUDescriptorHandleForHeapStart();
        handle.ptr += base*descriptorSize;
        return handle;
    };
    list->SetComputeRootDescriptorTable(2,gpu(clean ? rawUavs : out.descriptorBase));
    if (active != Mode::Raw) {
        const unsigned base = out.descriptorBase + 3 + 3*parity;
        writeSrvs(base,inputs.current,inputs.previous,inputs.flow);
        list->SetComputeRootDescriptorTable(3,gpu(base));
        list->SetComputeRootDescriptorTable(7,gpu(base + 2));
        out.hudReset = !hasColor && !out.uiHistory;
    }
    if (out.uiHistory) out.hudReset = false;
    list->Dispatch((out.width+7)/8,(out.height+7)/8,1);
    D3D12_RESOURCE_BARRIER hudBarrier{};
    hudBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    hudBarrier.UAV.pResource = out.hud.Get();
    if (clean) {
        const D3D12_RESOURCE_BARRIER between[] = {
            change(out.rawMotion.Get(),uav,srv), change(out.rawDepth.Get(),uav,srv), hudBarrier};
        list->ResourceBarrier(out.uiHistory ? 3 : 2,between);
        list->SetPipelineState(out.clean.Get());
        list->SetComputeRootDescriptorTable(2,gpu(out.descriptorBase));
        list->SetComputeRootDescriptorTable(3,gpu(rawSrvs));
        list->SetComputeRootDescriptorTable(7,gpu(out.descriptorBase + 3 + 3*parity));
        list->Dispatch((out.width+7)/8,(out.height+7)/8,1);
    }
    const D3D12_RESOURCE_BARRIER after[] = {change(mv,uav,D3D12_RESOURCE_STATE_COMMON),
        change(z,uav,D3D12_RESOURCE_STATE_COMMON), hudBarrier};
    list->ResourceBarrier(out.uiHistory || (active != Mode::Raw && hasColor) ? 3 : 2, after);
}

Mode Input::record(ID3D12GraphicsCommandList* list, unsigned parity, const FusionInputs& inputs) {
    auto& p = *p_;
    const auto active = mode(inputs);
    p.dispatch(list,parity,p.fg,active,inputs,p.cameraFuse ? &p.stagedCamera[parity] : nullptr);
    p.fgRecorded[parity] = true;
    p.fgFovY = p.meta.fovY;
    p.fgCamera = p.stagedCamera[parity];
    if (p.fgCamera.valid && !p.loggedCameraMotion) {
        p.loggedCameraMotion = true;
        log::info("aux-guidance",std::format("first DLSS-G camera fit stream={} frame={} medianErrorPx={:.4f} inlierRatio={:.3f} translationM=({:.5f},{:.5f},{:.5f})",
            p.meta.stream,p.meta.frame,p.fgCamera.medianErrorPx,p.fgCamera.inlierRatio,
            p.fgCamera.trans[0],p.fgCamera.trans[1],p.fgCamera.trans[2]));
    }
    return active;
}

Mode Input::recordNr(ID3D12GraphicsCommandList* list, unsigned parity, const FusionInputs& inputs, bool useMotion) {
    auto& p = *p_;
    if (!p.nr.unpack) return Mode::Raw;
    const auto active = useMotion && p.nr.fuse ? p.configured : Mode::Raw;
    p.dispatch(list,parity,p.nr,active,inputs);
    p.nrRecorded[parity] = true;
    return active;
}

void Input::submitted(unsigned parity,ID3D12Fence* fence,uint64_t value) {
    auto& p = *p_;
    p.uploadFence[parity] = fence;
    p.readThrough[parity] = value;
    p.fg.ready |= p.fgRecorded[parity];
    p.nr.ready |= p.nrRecorded[parity];
    p.fgRecorded[parity] = p.nrRecorded[parity] = false;
}
ID3D12Resource* Input::motion() const { return p_->fg.motion.Get(); }
ID3D12Resource* Input::depth() const { return p_->fg.depth.Get(); }
ID3D12Resource* Input::nrMotion() const { return p_->nr.motion.Get(); }
ID3D12Resource* Input::nrDepth() const { return p_->nr.depth.Get(); }
bool Input::fgDepthReady() const { return p_->fg.ready; }
bool Input::nrDepthReady() const { return p_->nr.ready; }
float Input::fovY() const { return p_->fgFovY; }
CameraMotion Input::cameraMotion() const { return p_->fgCamera; }
} // namespace veyra::pipeline::aux
