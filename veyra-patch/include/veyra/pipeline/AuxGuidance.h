#pragma once
// External motion and depth, synchronized to captured pictures.
#include <cstddef>
#include <cstdint>
#include <array>
#include <memory>

#include "veyra/pipeline/AuxCameraMotion.h"

struct ID3D12Device;
struct ID3D12Fence;
struct ID3D12GraphicsCommandList;
struct ID3D12Resource;

namespace veyra::pipeline::aux {
constexpr unsigned maxGridW = 320, maxGridH = 180, slots = 16;
constexpr unsigned maxPayload = maxGridW * maxGridH * 6;
constexpr uint64_t maxAgeUs = 400'000;
constexpr uint32_t FLAG_CUT = 0x01u;
constexpr uint32_t FLAG_MV_INVALID = 0x02u;
constexpr uint32_t FLAG_HAS_LUMA_FP = 0x04u;
constexpr uint32_t FLAG_HAS_SPARSE_BG = 0x08u;
constexpr uint32_t FLAG_HAS_UI_MASK = 0x10u;
constexpr unsigned uiWidth = 960, uiHeight = 540, uiBpp = 2;
constexpr unsigned uiRawBytes = uiWidth * uiHeight * uiBpp / 8;
constexpr unsigned uiWords = uiRawBytes / sizeof(uint32_t);
using UiMask = std::array<uint32_t, uiWords>;
static_assert(sizeof(UiMask) == 129600 && uiWords == 32400);
constexpr unsigned lumaFpW = 16, lumaFpH = 9, maxSparse = 4096;
using LumaFingerprint = std::array<uint8_t, lumaFpW * lumaFpH>;

struct SparseBgCell {
    uint32_t index;
    int16_t x, y;
    uint16_t depth;
    uint8_t quadMask;
    uint8_t reserved = 0;
};
static_assert(sizeof(SparseBgCell) == 12 && offsetof(SparseBgCell, depth) == 8);

struct Marker {
    uint32_t stream = 0, frame = 0;
    explicit operator bool() const { return stream != 0 && frame != 0; }
};

// Reads the top-left 192 x 8 patch from a full-resolution luma plane.
Marker readMarker(const uint8_t* luma, int stride, int width, int height, bool p010);

constexpr unsigned kThumbW = 160, kThumbH = 90;
struct LumaThumb {
    uint8_t y[kThumbW * kThumbH];
    bool valid = false;
    uint64_t captureUs = 0;
};
uint64_t qpcUs();
bool guidanceEnabled();
bool nrGuidanceEnabled();
void extractLumaThumb(const uint8_t* luma, int stride, int width, int height, bool p010, LumaThumb& out);

#pragma pack(push, 1)
struct Entry {
    char magic[4];
    uint32_t stream, frame, previous;
    uint64_t sourceUs;
    uint16_t renderW, renderH, displayW, displayH, gridW, gridH;
    float nearM, fovY;
    uint64_t receivedUs;
    uint32_t flags, bytes, reserved;
};
#pragma pack(pop)
static_assert(sizeof(Entry) == 64);
static_assert(offsetof(Entry, receivedUs) == 44);
constexpr size_t slotBytes = sizeof(Entry) + maxPayload;

struct Selection {
    bool depthValid = false;
    bool mvValid = false;
    bool mvFlaggedInvalid = false;
    bool mvSanityRejected = false;
    bool mvHoldActive = false;
    bool cut = false;
    bool reusePreviousDepth = false;
};

enum class Mode { Raw, Native, Hybrid };
const char* modeName(Mode mode);

enum class SyncState { Search, Locked, Coast };
struct SyncStats {
    SyncState state = SyncState::Search;
    Marker match{};
    double leadMs = 0, learnedLeadMs = 0, leadJitterMs = 0;
    bool hasLearnedLead = false;
    float r0 = 0, rhoExpected = -1, rhoBest = -1;
    uint64_t slips = 0, matched = 0, mvFallback = 0, depthHoldCount = 0;
    uint64_t checked = 0, clear = 0, own = 0;
    uint64_t minus2 = 0, minus1 = 0, plus1 = 0, plus2 = 0;
    uint64_t fpHits = 0, fpLocked = 0;
    float fpCorrelation = -1;
};

struct SyncReplayStats {
    SyncStats sync;
    unsigned locked = 0, coast = 0, search = 0;
    unsigned cuts = 0, recoveredCuts = 0, unresolvedCuts = 0, maxRecoveryFrames = 0;
    double leadP50Ms = 0, leadP99Ms = 0, jitterP50Ms = 0, jitterP99Ms = 0;
};

// Reads the paired observations collected with VEYRA_AUX_DUMP. No GPU required.
bool replaySyncDump(const wchar_t* path, SyncReplayStats& result);

// The caller holds the supplied textures in NON_PIXEL_SHADER_RESOURCE through record().
struct FusionInputs {
    ID3D12Resource* current = nullptr;
    ID3D12Resource* previous = nullptr;
    ID3D12Resource* flow = nullptr;
};

// The render thread takes nonblocking UDP snapshots or tries the legacy
// mailbox mutex. A busy upload slot falls back until its fence completes.
class Input {
public:
    // An explicit channel selects the shared-memory transport.
    explicit Input(const wchar_t* channel = nullptr);
    ~Input();
    Input(const Input&) = delete;
    Input& operator=(const Input&) = delete;
    bool initialize(ID3D12Device* device, unsigned workW, unsigned workH, unsigned nrW = 0, unsigned nrH = 0);
    Selection select(Marker marker, unsigned width, unsigned height, bool reset, unsigned parity,
                     const LumaThumb* thumbnail = nullptr, bool estimateFgCameraMotion = true);
    Mode mode(const FusionInputs& inputs) const;
    Mode configuredMode() const;
    bool cameraFuseEnabled() const;
    const SyncStats& syncStats() const;
    Mode record(ID3D12GraphicsCommandList* list, unsigned parity, const FusionInputs& inputs = {});
    Mode recordNr(ID3D12GraphicsCommandList* list, unsigned parity, const FusionInputs& inputs = {}, bool useMotion = true);
    void submitted(unsigned parity, ID3D12Fence* fence, uint64_t value);
    ID3D12Resource* motion() const;
    ID3D12Resource* depth() const;
    ID3D12Resource* nrMotion() const;
    ID3D12Resource* nrDepth() const;
    bool fgDepthReady() const;
    bool nrDepthReady() const;
    float fovY() const;
    CameraMotion cameraMotion() const;
private:
    struct Impl;
    std::unique_ptr<Impl> p_;
};
} // namespace veyra::pipeline::aux
