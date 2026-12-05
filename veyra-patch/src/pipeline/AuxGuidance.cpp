#include "veyra/pipeline/AuxGuidance.h"
#include "veyra/Log.h"
#include "AuxFuse.h"
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <emmintrin.h>
#include <wrl/client.h>
#include <array>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>
#include <string>
#include <vector>

namespace veyra::pipeline::aux {
using Microsoft::WRL::ComPtr;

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
    for (unsigned y = 0; y < kThumbH; ++y) {
        for (unsigned x = 0; x < kThumbW; ++x) {
            auto sum = zero;
            const auto* block = luma + ptrdiff_t(16*y)*stride + cellBytes*x;
            for (unsigned dy = 0; dy < 16; ++dy) {
                const auto* row = block + ptrdiff_t(dy)*stride;
                auto pixels = _mm_loadu_si128(reinterpret_cast<const __m128i*>(row));
                if constexpr (p010) {
                    const auto right = _mm_loadu_si128(reinterpret_cast<const __m128i*>(row+16));
                    pixels = _mm_packus_epi16(_mm_srli_epi16(pixels,8),_mm_srli_epi16(right,8));
                }
                sum = _mm_add_epi16(sum,_mm_sad_epu8(pixels,zero));
            }
            *out++ = uint8_t((_mm_extract_epi16(sum,0) + _mm_extract_epi16(sum,4) + 128) >> 8);
        }
    }
}
} // namespace

void extractLumaThumb(const uint8_t* luma, int stride, int width, int height, bool p010, LumaThumb& out) {
    out.valid = false;
    const unsigned pixelBytes = p010 ? 2 : 1, highByte = p010 ? 1 : 0;
    if (!luma || width < int(kThumbW) || height < int(kThumbH) ||
        std::abs(int64_t(stride)) < int64_t(width)*pixelBytes) return;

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
    out.captureMs = GetTickCount64();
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
constexpr float searchThreshold = 0.75f, searchMargin = 0.08f, slipMargin = 0.15f;
constexpr float warmSearchThreshold = 0.80f, warmSearchMargin = 0.05f;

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
    const unsigned hugeLimit = (totalCells + 99) / 100;
    for (unsigned i = 0; i < totalCells; ++i, payload += 6) {
        const auto mv = loadMotion(payload);
        const int x = std::abs(int(mv.x)), y = std::abs(int(mv.y));
        clampCells += x >= 32767 || y >= 32767;
        hugeCells += x > 8192 || y > 8192;
        if (clampCells >= 8 || hugeCells >= hugeLimit) return true;
    }
    return false;
}

bool validEntry(const Entry& e, uint64_t now) {
    return std::memcmp(e.magic,"VGM1",4)==0 && e.stream && e.frame &&
        e.previous!=UINT32_MAX && e.frame==e.previous+1 && e.sourceUs!=0 &&
        !(e.flags & ~(FLAG_CUT | FLAG_MV_INVALID)) && !e.reserved &&
        e.displayW && e.displayH && e.renderW && e.renderH &&
        e.gridW && e.gridH && e.gridW<=maxGridW && e.gridH<=maxGridH && e.gridW<=e.renderW && e.gridH<=e.renderH &&
        uint32_t(e.renderW)*e.displayH==uint32_t(e.renderH)*e.displayW &&
        e.bytes==unsigned(e.gridW)*e.gridH*6 && std::isfinite(e.nearM) && e.nearM>=.001f && e.nearM<=10 &&
        std::isfinite(e.fovY) && e.fovY>=.1f && e.fovY<=3.1f && e.receivedMs<=now && now-e.receivedMs<=maxAgeMs;
}

bool matchesCapture(const Entry& e, unsigned width, unsigned height, unsigned workW, unsigned workH) {
    return e.displayW == width && e.displayH == height && uint64_t(workW)*e.displayH == uint64_t(workH)*e.displayW;
}

struct Candidate {
    Entry entry{};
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

    bool staticMotion() const {
        if (entry.flags) return false;
        for (unsigned offset = 0; offset < entry.bytes; offset += 6) {
            const auto mv = loadMotion(payload + offset);
            if (std::abs(int(mv.x)) >= 4 || std::abs(int(mv.y)) >= 4 ||
                int(mv.x)*mv.x + int(mv.y)*mv.y >= 16) return false;
        }
        return true;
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
    unsigned streak = 0, misses = 0, absentMisses = 0;
    bool cut = false, streamChanged = false, holdDepth = false, slipped = false;

    void search() {
        stats.state = SyncState::Search;
        stats.match = {stream, 0};
        stats.leadMs = 0;
        searchFrame = streak = misses = absentMisses = 0;
        expectedFrame = 0;
    }

    void reset() {
        search();
        previous.valid = false;
    }

    void prepare() {
        if (!data.empty()) return;
        data.resize(slots * maxPayload);
        for (unsigned i = 0; i < slots; ++i) candidates[i].payload = data.data() + i*maxPayload;
    }

    // Under the mailbox lock, copy only entries that changed. All payload
    // scans and warps run on private memory after releasing the producer.
    Entry snapshot(const uint8_t* view, unsigned w, unsigned h, unsigned workW, unsigned workH, uint64_t now) {
        Entry mismatch{};
        for (unsigned i = 0; i < slots; ++i) {
            auto& c = candidates[i];
            const auto* base = view + i*slotBytes;
            Entry e;
            std::memcpy(&e, base, sizeof(e));
            c.fresh = validEntry(e, now) && e.frame % slots == i;
            if (c.fresh && !matchesCapture(e,w,h,workW,workH)) {
                c.fresh = false;
                if ((e.displayW != w || e.displayH != h) && (!mismatch.stream || e.receivedMs >= mismatch.receivedMs))
                    mismatch = e;
            }
            if (!c.fresh || std::memcmp(&c.entry, &e, sizeof(e)) == 0) continue;
            c.entry = e;
            c.sanityKnown = c.sanityRejected = false;
            std::memcpy(c.payload, base + sizeof(e), e.bytes);
        }
        return mismatch;
    }

    Candidate* find(uint32_t frame) {
        auto& c = candidates[frame % slots];
        return c.fresh && c.entry.stream == stream && c.entry.frame == frame ? &c : nullptr;
    }

    bool gapStatic(uint32_t expected, uint32_t frame) {
        if (frame <= expected || frame - expected >= slots) return false;
        for (uint32_t f = expected; f < frame; ++f) {
            auto* c = find(f);
            if (!c || !c->staticMotion()) return false;
        }
        return true;
    }

    static int64_t lead(const Candidate& c, const LumaThumb& current) {
        return int64_t(current.captureMs) - int64_t(c.entry.receivedMs);
    }

    bool withinLead(const Candidate& c, const LumaThumb& current, double tolerance) const {
        return !stats.hasLearnedLead || std::abs(double(lead(c,current)) - stats.learnedLeadMs) <= tolerance;
    }

    void accept(const Candidate& c, const LumaThumb& current, SyncState state, bool learn = false, bool rebaseLead = false) {
        stats.state = state;
        stats.match = {stream, c.entry.frame};
        expectedFrame = c.entry.frame + 1;
        stats.leadMs = lead(c,current);
        if (learn) {
            const double measured = double(stats.leadMs);
            const double estimate = stats.hasLearnedLead && !rebaseLead ? std::lerp(stats.learnedLeadMs,measured,0.10) : measured;
            stats.learnedLeadMs = std::clamp(estimate,0.0,350.0);
            stats.hasLearnedLead = true;
        }
        ++stats.matched;
        misses = absentMisses = 0;
    }

    Candidate* match(const LumaThumb& current) {
        cut = streamChanged = holdDepth = slipped = false;
        stats.r0 = previous.valid ? residual(current, previous) : 0;
        stats.rhoExpected = stats.rhoBest = -1;
        const Candidate* newest = nullptr;
        for (const auto& c : candidates) {
            if (!c.fresh) continue;
            if (!newest || c.entry.receivedMs > newest->entry.receivedMs) {
                newest = &c;
            } else if (c.entry.receivedMs == newest->entry.receivedMs) {
                // GetTickCount64 can tie adjacent publications. Preserve the
                // active stream on a tie and compare sequence within it.
                if (c.entry.stream == newest->entry.stream ? c.entry.frame > newest->entry.frame :
                    c.entry.stream == stream || (newest->entry.stream != stream && c.entry.sourceUs > newest->entry.sourceUs))
                    newest = &c;
            }
        }
        if (newest && newest->entry.stream != stream) {
            streamChanged = stream != 0;
            stream = newest->entry.stream;
            cutThrough = 0;
            stats.hasLearnedLead = false;
            stats.learnedLeadMs = 0;
            search();
            if (streamChanged) return nullptr;
        }
        if (!previous.valid) return nullptr;

        const bool still = stats.r0 < staticResidual;
        const bool lowMotion = stats.r0 < 0.015f;
        const float gapThreshold = lowMotion ? 0.96f : 0.85f;
        if (stats.state != SyncState::Search) {
            const uint32_t expected = expectedFrame;
            auto* e = find(expected);
            if (e && (e->entry.flags & FLAG_CUT)) {
                cutThrough = expected;
                cut = true;
                search();
                return nullptr;
            }
            const bool repeated = stats.r0 == 0.f && (!e || !e->staticMotion());
            if (repeated && !std::any_of(candidates.begin(),candidates.end(),[&](const Candidate& c) {
                return c.fresh && c.entry.stream == stream && c.entry.frame > expected;
            })) {
                holdDepth = true;
                return nullptr;
            }
            if (still && e) {
                if (repeated) return nullptr;
                accept(*e, current, SyncState::Coast);
                return e;
            }
            if (e && e->badMotion()) {
                accept(*e, current, SyncState::Locked);
                return e;
            }

            Candidate* best = nullptr;
            float bestScore = INFINITY;
            for (auto& c : candidates) {
                if (still || !c.fresh || c.entry.stream != stream || (c.entry.flags & FLAG_CUT)) continue;
                const uint32_t frame = c.entry.frame;
                if ((uint64_t(frame) + 1 < expected || uint64_t(frame) > uint64_t(expected) + 2) &&
                    !gapStatic(expected, frame)) continue;
                if (c.badMotion()) continue;
                const float score = residual(current, previous, &c) / std::max(stats.r0, 1e-4f);
                if (&c == e) stats.rhoExpected = score;
                if (score < bestScore) { bestScore = score; best = &c; }
            }
            if (best) stats.rhoBest = bestScore;
            // With little visual change, lighting and temporal noise can raise
            // the residual even when the expected candidate is still the best.
            if (e && stats.rhoExpected >= 0 && withinLead(*e,current,lowMotion ? 65.0 : 85.0) &&
                (lowMotion || stats.rhoExpected <= 0.85f) &&
                (!best || stats.rhoExpected - bestScore < slipMargin)) {
                accept(*e, current, SyncState::Locked,stats.rhoExpected <= searchThreshold);
                return e;
            }
            if (best && withinLead(*best,current,85.0) && bestScore <= gapThreshold && gapStatic(expected, best->entry.frame)) {
                accept(*best, current, SyncState::Locked);
                return best;
            }
            ++expectedFrame;
            const bool exhausted = e ? ++misses >= 3 : ++absentMisses > 8;
            if (!exhausted) {
                holdDepth = true;
                return nullptr;
            }
            ++stats.slips;
            slipped = true;
            search();
            return nullptr;
        }

        const double cutLead = stats.hasLearnedLead ? stats.learnedLeadMs - 20.0 : 0.0;
        for (const auto& c : candidates) {
            if (c.fresh && c.entry.stream == stream && (c.entry.flags & FLAG_CUT) && c.entry.frame > cutThrough &&
                double(lead(c,current)) >= cutLead) {
                cutThrough = c.entry.frame;
                cut = true;
            }
        }
        if (cut) { search(); return nullptr; }
        if (still) return nullptr;
        const bool warm = stats.hasLearnedLead;
        const auto eligible = [&](Candidate& c) {
            return c.fresh && c.entry.stream == stream && !(c.entry.flags & FLAG_CUT) &&
                   c.entry.frame > cutThrough && !c.badMotion();
        };
        const bool gateLead = warm && std::any_of(candidates.begin(),candidates.end(),[&](Candidate& c) {
            return eligible(c) && withinLead(c,current,65.0);
        });
        Candidate* best = nullptr;
        float bestScore = INFINITY;
        float runnerUpScore = INFINITY;
        for (auto& c : candidates) {
            if (!eligible(c) || (gateLead && !withinLead(c,current,65.0))) continue;
            const float score = residual(current, previous, &c) / std::max(stats.r0, 1e-4f);
            if (score < bestScore) {
                runnerUpScore = bestScore;
                bestScore = score;
                best = &c;
            } else runnerUpScore = std::min(runnerUpScore,score);
        }
        stats.rhoBest = best ? bestScore : -1;
        if (!best || bestScore > (warm ? warmSearchThreshold : searchThreshold) ||
            runnerUpScore - bestScore < (warm ? warmSearchMargin : searchMargin)) {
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

// Two Q12.4 motion components + UNORM16 reversed-infinite depth in 6 bytes.
// Convert geometry to FSR's existing normal-Z 0.1..1000 metre projection.
constexpr char unpack[] = R"(
cbuffer Params : register(b0) {
    uint workW, workH, gridW, gridH, renderW, renderH; float sourceNear;
};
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
    motion[p.xy] = (float2(pixels)/16.0) * float2(workW,workH)/float2(renderW,renderH);
#if AUX_NR
    depth[p.xy] = z/65535.0;
#else
    depth[p.xy] = saturate((1000.0/999.9) * (1.0 - 0.1*(z/65535.0)/sourceNear));
#endif
})";

D3D12_RESOURCE_BARRIER change(ID3D12Resource* res, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
    return b;
}
} // namespace

struct Input::Impl {
    explicit Impl(const wchar_t* name) : mapName(std::wstring(name)+L".Frames"), lockName(std::wstring(name)+L".Lock") {}
    std::wstring mapName, lockName;
    HANDLE mapping = nullptr, mutex = nullptr;
    const uint8_t* view = nullptr;
    ULONGLONG retryAt = 0;
    struct Outputs {
        unsigned width = 0, height = 0, descriptorBase = 0;
        bool ready = false, hudReset = true;
        ComPtr<ID3D12PipelineState> unpack, fuse;
        ComPtr<ID3D12Resource> motion, depth, hud;
    } fg, nr;
    static constexpr unsigned descriptorsPerOutput = 9;
    Marker last{};
    Entry meta{};
    unsigned mvHoldPairsRemaining = 0;
    CleanSync sync;
    std::array<unsigned,3> warnedMapping{};
    std::array<unsigned,5> warnedExtent{};
    Mode configured = readMode();
    float fgFovY = 0;
    unsigned descriptorSize = 0;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12DescriptorHeap> descriptors;
    ComPtr<ID3D12Resource> upload[2];
    ComPtr<ID3D12Fence> uploadFence[2];
    uint64_t readThrough[2]{};
    uint8_t* mapped[2]{};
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
        retryAt = now + 250;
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
    }

    void dispatch(ID3D12GraphicsCommandList* list, unsigned parity, Outputs& output, Mode mode, const FusionInputs& inputs);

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
        meta = e;
        return result;
    }
};

Input::Input(const wchar_t* channel) : p_(std::make_unique<Impl>(channel)) {}
Input::~Input() = default;

bool Input::initialize(ID3D12Device* device, unsigned width, unsigned height, unsigned nrW, unsigned nrH) {
    if (!device || !width || !height || width>8192 || height>8192 ||
        bool(nrW) != bool(nrH) || nrW>8192 || nrH>8192) return false;
    auto& p = *p_;
    p.device = device;
    p.descriptorSize = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_DESCRIPTOR_RANGE uav{D3D12_DESCRIPTOR_RANGE_TYPE_UAV,3,0,0,0};
    D3D12_DESCRIPTOR_RANGE srv{D3D12_DESCRIPTOR_RANGE_TYPE_SRV,3,1,0,0};
    D3D12_ROOT_PARAMETER params[4]{};
    params[0].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants={0,0,10};
    params[1].ParameterType=D3D12_ROOT_PARAMETER_TYPE_SRV;
    params[1].Descriptor={0,0};
    params[2].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[2].DescriptorTable={1,&uav};
    params[3].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[3].DescriptorTable={1,&srv};
    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxAnisotropy = 1;
    sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    D3D12_ROOT_SIGNATURE_DESC sig{4,params,1,&sampler,D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> blob;
    if (FAILED(D3D12SerializeRootSignature(&sig,D3D_ROOT_SIGNATURE_VERSION_1,&blob,nullptr)) ||
        FAILED(device->CreateRootSignature(0,blob->GetBufferPointer(),blob->GetBufferSize(),IID_PPV_ARGS(&p.root)))) return false;
    const auto compile = [&](const char* text, size_t bytes, const char* name, bool reversed,
                             ComPtr<ID3D12PipelineState>& pso) {
        ComPtr<ID3DBlob> shader, errors;
        const D3D_SHADER_MACRO defines[] = {{"AUX_NR",reversed ? "1" : "0"}, {nullptr,nullptr}};
        if (FAILED(D3DCompile(text, bytes, name, defines, nullptr, "main", "cs_5_1",
                             D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &shader, &errors))) {
            if (errors) OutputDebugStringA(static_cast<const char*>(errors->GetBufferPointer()));
            return false;
        }
        D3D12_COMPUTE_PIPELINE_STATE_DESC compute{};
        compute.pRootSignature = p.root.Get();
        compute.CS = {shader->GetBufferPointer(), shader->GetBufferSize()};
        return SUCCEEDED(device->CreateComputePipelineState(&compute, IID_PPV_ARGS(&pso)));
    };
    // Per output: three UAVs and two independent SRV sets, one per upload parity.
    D3D12_DESCRIPTOR_HEAP_DESC heapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
        Impl::descriptorsPerOutput*(nrW ? 2u : 1u),D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,0};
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
        out.descriptorBase = reversed ? Impl::descriptorsPerOutput : 0;
        desc.Width = w; desc.Height = h;
        handle = p.descriptors->GetCPUDescriptorHandleForHeapStart();
        handle.ptr += out.descriptorBase*p.descriptorSize;
        if (!compile(unpack,sizeof(unpack)-1,reversed ? "AuxUnpackNr" : "AuxUnpack",reversed,out.unpack) ||
            !texture(DXGI_FORMAT_R16G16_FLOAT,out.motion,D3D12_RESOURCE_STATE_COMMON) ||
            !texture(DXGI_FORMAT_R32_FLOAT,out.depth,D3D12_RESOURCE_STATE_COMMON)) return false;
        if (p.configured == Mode::Raw) return true;
        return compile(fuseShader,sizeof(fuseShader)-1,reversed ? "AuxFuseNr" : "AuxFuse",reversed,out.fuse) &&
               texture(DXGI_FORMAT_R32_FLOAT,out.hud,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    };
    if (!initializeOutput(p.fg,width,height,false) || (nrW && !initializeOutput(p.nr,nrW,nrH,true))) return false;
    heap.Type=D3D12_HEAP_TYPE_UPLOAD; desc={};
    desc.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER; desc.Width=maxPayload+4; desc.Height=1;
    desc.DepthOrArraySize=desc.MipLevels=1; desc.SampleDesc.Count=1; desc.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    const D3D12_RANGE noRead{0,0};
    for (unsigned i=0;i<2;++i) {
        if (FAILED(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_GENERIC_READ,nullptr,IID_PPV_ARGS(&p.upload[i]))) ||
            FAILED(p.upload[i]->Map(0,&noRead,reinterpret_cast<void**>(&p.mapped[i])))) return false;
    }
    return true;
}

Selection Input::select(Marker current, unsigned width, unsigned height, bool reset, unsigned parity,
                        const LumaThumb* thumbnail) {
    auto& p = *p_;
    const Marker previous = p.last;
    p.last = current;
    if (reset || (current && current.stream != p.meta.stream)) {
        p.mvHoldPairsRemaining = 0;
        p.invalidateOutputs();
    }
    if (reset) p.sync.reset();
    if (!p.fg.unpack || parity > 1) return {};
    // If a discarded list never reached submitted(), its outputs are not ready.
    p.fgRecorded[parity] = p.nrRecorded[parity] = false;
    const auto now = GetTickCount64();
    if (current || !thumbnail || !thumbnail->valid) {
        if (current && p.sync.previous.valid) {
            p.sync.reset();
            p.mvHoldPairsRemaining = 0;
            p.invalidateOutputs();
        }
        if (reset || !current || !previous || current.stream != previous.stream ||
            current.frame <= previous.frame || !p.canUpload(parity) || !p.lockMailbox(now,width,height,current.stream)) return {};
        const auto* base = p.view + (current.frame % slots)*slotBytes;
        Entry e;
        std::memcpy(&e, base, sizeof(e));
        Selection result;
        const bool matchingMarker = validEntry(e,now) && e.stream == current.stream && e.frame == current.frame;
        if (matchingMarker && matchesCapture(e,width,height,p.fg.width,p.fg.height) &&
            e.previous == previous.frame && !(e.flags & FLAG_CUT) &&
            (p.meta.stream != e.stream || p.meta.frame != e.previous || e.sourceUs > p.meta.sourceUs)) {
            const auto* payload = base + sizeof(e);
            const bool bad = (e.flags & FLAG_MV_INVALID) || motionFailsSanity(payload, unsigned(e.gridW)*e.gridH);
            result = p.stage(e, payload, parity, bad);
        }
        ReleaseMutex(p.mutex);
        if (matchingMarker) p.warnExtent(e,width,height);
        return result;
    }

    p.sync.prepare();
    if (p.lockMailbox(now,width,height,p.sync.stream)) {
        const auto mismatch = p.sync.snapshot(p.view,width,height,p.fg.width,p.fg.height,now);
        ReleaseMutex(p.mutex);
        p.warnExtent(mismatch,width,height);
    } else {
        for (auto& c : p.sync.candidates) c.fresh = false;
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
    if (!result.mvValid) ++p.sync.stats.mvFallback;
    return result;
}

Mode Input::configuredMode() const { return p_->configured; }
const SyncStats& Input::syncStats() const { return p_->sync.stats; }

Mode Input::mode(const FusionInputs& inputs) const {
    return p_->fg.fuse && inputs.current && inputs.previous && inputs.flow ? p_->configured : Mode::Raw;
}

void Input::Impl::dispatch(ID3D12GraphicsCommandList* list, unsigned parity, Outputs& out,
                           Mode active, const FusionInputs& inputs) {
    auto* mv = out.motion.Get();
    auto* z = out.depth.Get();
    const D3D12_RESOURCE_BARRIER before[] = {change(mv,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
        change(z,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_UNORDERED_ACCESS)};
    list->ResourceBarrier(2,before);
    ID3D12DescriptorHeap* heaps[] = {descriptors.Get()};
    list->SetDescriptorHeaps(1,heaps);
    list->SetComputeRootSignature(root.Get());
    list->SetPipelineState(active == Mode::Raw ? out.unpack.Get() : out.fuse.Get());
    struct Params { uint32_t w,h,gw,gh,rw,rh; float nearM; uint32_t flow,resetHud,hasColor; };
    const bool hasColor = inputs.current && inputs.previous;
    const Params c{out.width,out.height,meta.gridW,meta.gridH,meta.renderW,meta.renderH,meta.nearM,
                   active == Mode::Hybrid && inputs.flow, out.hudReset, hasColor};
    list->SetComputeRoot32BitConstants(0,10,&c,0);
    list->SetComputeRootShaderResourceView(1,upload[parity]->GetGPUVirtualAddress());
    auto gpu = descriptors->GetGPUDescriptorHandleForHeapStart();
    gpu.ptr += out.descriptorBase*descriptorSize;
    list->SetComputeRootDescriptorTable(2,gpu);
    if (active != Mode::Raw) {
        const auto base = (3 + 3*parity) * descriptorSize;
        auto cpu = descriptors->GetCPUDescriptorHandleForHeapStart();
        cpu.ptr += out.descriptorBase*descriptorSize + base;
        ID3D12Resource* resources[] = {inputs.current,inputs.previous,inputs.flow};
        for (unsigned i = 0; i < 3; ++i) {
            D3D12_SHADER_RESOURCE_VIEW_DESC nullView{};
            nullView.Format = i == 2 ? DXGI_FORMAT_R16G16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM;
            nullView.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            nullView.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            nullView.Texture2D.MipLevels = 1;
            device->CreateShaderResourceView(resources[i],resources[i] ? nullptr : &nullView,cpu);
            cpu.ptr += descriptorSize;
        }
        list->SetComputeRootDescriptorTable(3,{gpu.ptr + base});
        out.hudReset = !hasColor;
    }
    list->Dispatch((out.width+7)/8,(out.height+7)/8,1);
    D3D12_RESOURCE_BARRIER after[] = {change(mv,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COMMON),
        change(z,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COMMON), {}};
    after[2].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    after[2].UAV.pResource = out.hud.Get();
    // This UAV is private to AuxFuse and stays in UAV state between passes.
    list->ResourceBarrier(active == Mode::Raw || !hasColor ? 2 : 3, after);
}

Mode Input::record(ID3D12GraphicsCommandList* list, unsigned parity, const FusionInputs& inputs) {
    auto& p = *p_;
    const auto active = mode(inputs);
    p.dispatch(list,parity,p.fg,active,inputs);
    p.fgRecorded[parity] = true;
    p.fgFovY = p.meta.fovY;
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
} // namespace veyra::pipeline::aux
