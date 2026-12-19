#pragma once

#include "veyra/pipeline/AuxGuidance.h"

#include <span>
#include <string_view>

namespace veyra::pipeline::aux {

// One receiver per configured IPv4 endpoint tuple. Input attaches during graph
// initialization. Every data copy is checked against the selected snapshot.
class AuxUdpReceiver {
public:
    struct Stats {
        uint64_t packets, completedFrames, badCrc, droppedFragments, peerFiltered, decodeErrors;
        uint64_t expired, overflow;
        unsigned activeSlots;
        uint64_t frameExt; // published frames that carried a VGA5.4 extension
    };

    struct Snapshot {
        Entry entry{};
        uint64_t sequence = 0;
        LumaFingerprint lumaFp{};
        unsigned sparseCount = 0;
        bool hasUiMask = false;
        TaaJitter jitter{};
        uint8_t frameExtFlags = 0;
        uint16_t sparseFloor = 0; // VGA5.5, see frameExt55Bytes
        explicit operator bool() const { return sequence != 0; }
    };

    static std::shared_ptr<AuxUdpReceiver> acquire(std::wstring_view bind, std::wstring_view peer = {});
    static std::unique_ptr<AuxUdpReceiver> listen(std::wstring_view bind, std::wstring_view peer = {});
    ~AuxUdpReceiver();

    uint16_t port() const;
    Stats stats() const;
    bool hasReached(uint32_t stream, uint32_t frame) const;
    bool streamChanged(uint32_t stream) const;
    uint32_t latestFrame(uint32_t stream) const;
    bool isRecent(uint32_t stream, uint64_t nowUs, uint64_t maxIdleUs) const;
    // Callers keep their shared_ptr<AuxUdpReceiver> alive throughout the wait.
    // The receiver joins its publisher and closes the event on final release.
    bool waitForFrame(uint32_t stream, uint32_t frame, unsigned timeoutUs) const;
    Snapshot snapshot(unsigned slot) const;
    bool copy(unsigned slot, const Snapshot& snapshot, std::span<uint8_t> cells) const;
    bool copySparse(unsigned slot, const Snapshot& snapshot, std::span<SparseBgCell> cells) const;
    bool copyUiMask(unsigned slot, const Snapshot& snapshot, std::span<uint32_t> words) const;

private:
    AuxUdpReceiver();
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace veyra::pipeline::aux
