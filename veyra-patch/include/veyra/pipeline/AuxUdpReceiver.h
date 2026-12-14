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
    };

    struct Snapshot {
        Entry entry{};
        uint64_t sequence = 0;
        LumaFingerprint lumaFp{};
        unsigned sparseCount = 0;
        bool hasUiMask = false;
        explicit operator bool() const { return sequence != 0; }
    };

    static std::shared_ptr<AuxUdpReceiver> acquire(std::wstring_view bind, std::wstring_view peer = {});
    static std::unique_ptr<AuxUdpReceiver> listen(std::wstring_view bind, std::wstring_view peer = {});
    ~AuxUdpReceiver();

    uint16_t port() const;
    Stats stats() const;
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
