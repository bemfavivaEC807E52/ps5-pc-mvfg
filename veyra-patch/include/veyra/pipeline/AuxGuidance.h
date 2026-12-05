#pragma once
// External motion and depth, synchronized to captured pictures.
#include <cstddef>
#include <cstdint>
#include <memory>

struct ID3D12Device;
struct ID3D12Fence;
struct ID3D12GraphicsCommandList;
struct ID3D12Resource;

namespace veyra::pipeline::aux {
constexpr unsigned maxGridW = 320, maxGridH = 180, slots = 16;
constexpr unsigned maxPayload = maxGridW * maxGridH * 6;
constexpr uint64_t maxAgeMs = 400;
constexpr uint32_t FLAG_CUT = 0x01u;
constexpr uint32_t FLAG_MV_INVALID = 0x02u;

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
    uint64_t captureMs = 0;
};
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
    uint64_t receivedMs;
    uint32_t flags, bytes, reserved;
};
#pragma pack(pop)
static_assert(sizeof(Entry) == 64);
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
    int64_t leadMs = 0;
    double learnedLeadMs = 0;
    bool hasLearnedLead = false;
    float r0 = 0, rhoExpected = -1, rhoBest = -1;
    uint64_t slips = 0, matched = 0, mvFallback = 0, depthHoldCount = 0;
};

// The caller holds the supplied textures in NON_PIXEL_SHADER_RESOURCE through record().
struct FusionInputs {
    ID3D12Resource* current = nullptr;
    ID3D12Resource* previous = nullptr;
    ID3D12Resource* flow = nullptr;
};

// The render thread only tries the local shared-memory mutex; it never waits
// for the network. A busy upload slot falls back until its own fence completes.
class Input {
public:
    explicit Input(const wchar_t* channel = L"Local\\VeyraAuxV1");
    ~Input();
    Input(const Input&) = delete;
    Input& operator=(const Input&) = delete;
    bool initialize(ID3D12Device* device, unsigned workW, unsigned workH, unsigned nrW = 0, unsigned nrH = 0);
    Selection select(Marker marker, unsigned width, unsigned height, bool reset, unsigned parity,
                     const LumaThumb* thumbnail = nullptr);
    Mode mode(const FusionInputs& inputs) const;
    Mode configuredMode() const;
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
private:
    struct Impl;
    std::unique_ptr<Impl> p_;
};
} // namespace veyra::pipeline::aux
