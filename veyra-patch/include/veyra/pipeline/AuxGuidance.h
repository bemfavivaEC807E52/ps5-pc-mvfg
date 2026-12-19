#pragma once
// External motion and depth, synchronized to captured pictures.
#include <cstddef>
#include <cstdint>
#include <array>
#include <functional>
#include <memory>

#include "veyra/pipeline/AuxCameraMotion.h"

struct ID3D12Device;
struct ID3D12Fence;
struct ID3D12GraphicsCommandList;
struct ID3D12Resource;

namespace veyra::pipeline::aux {
constexpr unsigned legacyMaxGridW = 320, legacyMaxGridH = 180;
constexpr unsigned legacyMaxPayload = legacyMaxGridW * legacyMaxGridH * 6;
constexpr unsigned legacyMaxSparse = 4096;
constexpr unsigned maxGridW = 640, maxGridH = 360, slots = 16;
constexpr unsigned maxPayload = maxGridW * maxGridH * 6;
constexpr unsigned maxSparse = 32768;
constexpr unsigned waitSliceUs = 500;
constexpr uint64_t maxAgeUs = 400'000;
constexpr uint32_t FLAG_CUT = 0x01u;
constexpr uint32_t FLAG_MV_INVALID = 0x02u;
constexpr uint32_t FLAG_HAS_LUMA_FP = 0x04u;
constexpr uint32_t FLAG_HAS_SPARSE_BG = 0x08u;
constexpr uint32_t FLAG_HAS_UI_MASK = 0x10u;
constexpr uint32_t FLAG_SPARSE_MASK16 = 0x20u;
constexpr uint32_t FLAG_SPARSE_TRUNCATED = 0x40u;
// VGA5.4 wire flag. The receiver consumes it: an Entry never carries this bit.
constexpr uint32_t FLAG_HAS_FRAME_EXT = 0x80u;
constexpr unsigned frameExtBytes = 8, maxFrameExtBytes = 64;
// VGA5.5 adds the floor of a truncated sparse map to that block. Such a map
// keeps the cells whose two layers move furthest apart: every mixed cell with
// floor(4 * |near motion - far motion|^2) >= floor, in render pixels, is
// present. Zero states nothing and 0xffff promises nothing.
constexpr unsigned frameExt55Bytes = 10;
constexpr uint16_t sparseFloorUnbounded = 0xffff;
constexpr uint8_t frameExtFlagSkyOnlyTrunc = 0x01; // VGA5.8, FrameExt v2 byte 5
// VGA5.6 ends the sparse block with two bits for each cell it sends, four
// cells to a byte from bit 0, and sets bit 7 of the section mask. They state
// how the exporter's linear colours of the cell's near samples lie against
// those of its far samples: 0 nothing, 1 every near sample is darker than
// every far one by half a stop, 2 brighter by as much, 3 neither side lies an
// eighth of a stop above the other in R, G, B or luma. A SparseBgCell holds
// them above its index.
constexpr unsigned sectionSparseHints = 0x80;
constexpr unsigned sparseHintShift = 30;
constexpr uint32_t sparseIndexMask = (1u << sparseHintShift) - 1u;
constexpr unsigned sparseHintBytes(unsigned count) { return (count + 3) / 4; }
static_assert(maxGridW * maxGridH <= sparseIndexMask);

// Sub-pixel offset of the source frame's render texels: the centre of texel
// (i, j) samples the unjittered image at (i + 0.5 + x, j + 0.5 + y), in render
// pixels with +X right and +Y down. source is 0 when the stream carries none.
struct TaaJitter {
    float x = 0, y = 0;
    uint8_t source = 0; // 1 = fallback TAAU, 2 = PSSR
    explicit operator bool() const { return source != 0; }
};
constexpr unsigned uiWidth = 960, uiHeight = 540, uiBpp = 2;
constexpr unsigned uiRawBytes = uiWidth * uiHeight * uiBpp / 8;
constexpr unsigned uiWords = uiRawBytes / sizeof(uint32_t);
using UiMask = std::array<uint32_t, uiWords>;
static_assert(sizeof(UiMask) == 129600 && uiWords == 32400);
constexpr unsigned lumaFpW = 16, lumaFpH = 9;
using LumaFingerprint = std::array<uint8_t, lumaFpW * lumaFpH>;

struct SparseBgCell {
    uint32_t index; // and a VGA5.6 colour hint in bits 30 and 31
    int16_t x, y;
    uint16_t depth;
    uint16_t mask = 0; // VGA3/4 use the low nibble. VGA5 uses all 16 bits.
};
static_assert(sizeof(SparseBgCell) == 12 && offsetof(SparseBgCell, depth) == 8 &&
              offsetof(SparseBgCell, mask) == 10);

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
// VGM2 is the fixed-stride legacy shared mailbox. VGA5 only arrives via UDP.
constexpr size_t slotBytes = sizeof(Entry) + legacyMaxPayload;
static_assert(slotBytes == 345664);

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
    uint64_t waitCalls = 0, waitHits = 0;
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
    // Call at a preview checkpoint only. select() never waits for a packet.
    bool waitForExpectedFrame(unsigned parity, const std::function<void()>& checkpoint) const;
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
