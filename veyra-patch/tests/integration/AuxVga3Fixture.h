#pragma once

#include <winsock2.h>
#include <ws2tcpip.h>

#include "AuxMailbox.h"
#include "veyra/pipeline/AuxUdpReceiver.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <span>
#include <thread>

namespace veyra::testing {

class AuxFixtureEnv {
public:
    explicit AuxFixtureEnv(const wchar_t* name) : name_(name) {
        const auto capacity = GetEnvironmentVariableW(name, nullptr, 0);
        if (capacity) {
            previous_.resize(capacity);
            previous_.resize(GetEnvironmentVariableW(name, previous_.data(), capacity));
        }
    }
    AuxFixtureEnv(const AuxFixtureEnv&) = delete;
    AuxFixtureEnv& operator=(const AuxFixtureEnv&) = delete;
    ~AuxFixtureEnv() { set(previous_.empty() ? nullptr : previous_.c_str()); }

    bool set(const wchar_t* value) const { return SetEnvironmentVariableW(name_, value) != FALSE; }

private:
    const wchar_t* name_;
    std::wstring previous_;
};

// Send loopback datagrams to the registry-backed AuxUdpReceiver used by Input.
// Raw strips keep fixture encoding independent of the donor LZ4 implementation.
class AuxVga3Fixture {
    using LumaFingerprint = pipeline::aux::LumaFingerprint;
    using SparseBgCell = pipeline::aux::SparseBgCell;
    using UiMask = pipeline::aux::UiMask;
    using Bytes = std::vector<uint8_t>;

public:
    AuxVga3Fixture() {
        auto probe = pipeline::aux::AuxUdpReceiver::listen(L"127.0.0.1:0", L"127.0.0.1");
        if (!probe) return;
        const auto port = probe->port();
        probe.reset();
        const std::wstring endpoint = L"127.0.0.1:" + std::to_wstring(port);
        receiver_ = pipeline::aux::AuxUdpReceiver::acquire(endpoint, L"127.0.0.1");
        if (!receiver_) return;

        socket_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (socket_ == INVALID_SOCKET) return;
        address_.sin_family = AF_INET;
        address_.sin_addr.S_un.S_addr = htonl(INADDR_LOOPBACK);
        address_.sin_port = htons(port);
        ready_ = bind_.set(endpoint.c_str()) && peer_.set(L"127.0.0.1");
    }
    AuxVga3Fixture(const AuxVga3Fixture&) = delete;
    AuxVga3Fixture& operator=(const AuxVga3Fixture&) = delete;
    ~AuxVga3Fixture() { if (socket_ != INVALID_SOCKET) closesocket(socket_); }

    explicit operator bool() const { return ready_; }

    uint64_t publish(uint16_t renderW, uint16_t renderH, uint16_t gridW, uint16_t gridH,
                     uint32_t stream, uint32_t frame, uint32_t flags, std::span<const AuxCell> cells,
                     const LumaFingerprint* fp = nullptr, std::span<const SparseBgCell> sparse = {}) {
        return publishFrame(renderW,renderH,gridW,gridH,stream,frame,flags,cells,fp,sparse,nullptr,3);
    }

    uint64_t publishVga4(uint16_t renderW, uint16_t renderH, uint16_t gridW, uint16_t gridH,
                         uint32_t stream, uint32_t frame, uint32_t flags, std::span<const AuxCell> cells,
                         const LumaFingerprint* fp, std::span<const SparseBgCell> sparse, const UiMask* ui) {
        return publishFrame(renderW,renderH,gridW,gridH,stream,frame,flags,cells,fp,sparse,ui,4);
    }

    uint64_t publishVga5(uint16_t renderW, uint16_t renderH, uint16_t gridW, uint16_t gridH,
                         uint32_t stream, uint32_t frame, uint32_t flags, std::span<const AuxCell> cells,
                         const LumaFingerprint* fp, std::span<const SparseBgCell> sparse, const UiMask* ui) {
        return publishFrame(renderW,renderH,gridW,gridH,stream,frame,
                            flags | pipeline::aux::FLAG_SPARSE_MASK16,cells,fp,sparse,ui,5);
    }

    // VGA5.4: the same frame with the per-frame extension. The jitter is the
    // render-pixel sample offset in Q14, as the exporter sends it.
    uint64_t publishVga54(uint16_t renderW, uint16_t renderH, uint16_t gridW, uint16_t gridH,
                          uint32_t stream, uint32_t frame, uint32_t flags, std::span<const AuxCell> cells,
                          std::span<const SparseBgCell> sparse, int16_t jitterX, int16_t jitterY,
                          const UiMask* ui = nullptr) {
        const FrameExt ext{jitterX,jitterY,1};
        return publishFrame(renderW,renderH,gridW,gridH,stream,frame,
                            flags | pipeline::aux::FLAG_SPARSE_MASK16 | pipeline::aux::FLAG_HAS_FRAME_EXT,
                            cells,nullptr,sparse,ui,5,&ext);
    }

    // VGA5.5: the ten-byte extension, which also states a truncated map's floor.
    uint64_t publishVga55(uint16_t renderW, uint16_t renderH, uint16_t gridW, uint16_t gridH,
                          uint32_t stream, uint32_t frame, uint32_t flags, std::span<const AuxCell> cells,
                          std::span<const SparseBgCell> sparse, int16_t jitterX, int16_t jitterY,
                          uint16_t sparseFloor, const UiMask* ui = nullptr) {
        const FrameExt ext{jitterX,jitterY,1,2,sparseFloor};
        return publishFrame(renderW,renderH,gridW,gridH,stream,frame,
                            flags | pipeline::aux::FLAG_SPARSE_MASK16 | pipeline::aux::FLAG_HAS_FRAME_EXT,
                            cells,nullptr,sparse,ui,5,&ext);
    }

    // VGA5.6: the VGA5.5 frame, and the plane of the colour hints that the
    // cells hold above their indices.
    uint64_t publishVga56(uint16_t renderW, uint16_t renderH, uint16_t gridW, uint16_t gridH,
                          uint32_t stream, uint32_t frame, uint32_t flags, std::span<const AuxCell> cells,
                          std::span<const SparseBgCell> sparse, int16_t jitterX, int16_t jitterY,
                          uint16_t sparseFloor, const UiMask* ui = nullptr, uint8_t extFlags = 0) {
        const FrameExt ext{jitterX,jitterY,1,2,sparseFloor,extFlags};
        return publishFrame(renderW,renderH,gridW,gridH,stream,frame,
                            flags | pipeline::aux::FLAG_SPARSE_MASK16 | pipeline::aux::FLAG_HAS_FRAME_EXT,
                            cells,nullptr,sparse,ui,5,&ext,true);
    }

    struct FrameExt {
        int16_t jitterX, jitterY;
        uint8_t source;
        uint8_t version = 1;
        uint16_t sparseFloor = 0; // version 2 only
        uint8_t flags = 0;
    };

private:
    uint64_t publishFrame(uint16_t renderW, uint16_t renderH, uint16_t gridW, uint16_t gridH,
                          uint32_t stream, uint32_t frame, uint32_t flags, std::span<const AuxCell> cells,
                          const LumaFingerprint* fp, std::span<const SparseBgCell> sparse, const UiMask* ui,
                          unsigned version, const FrameExt* ext = nullptr, bool hints = false) {
        if (!ready_ || !gridW || !gridH || cells.size() != unsigned(gridW) * gridH) return 0;
        if (fp) flags |= pipeline::aux::FLAG_HAS_LUMA_FP;
        if (!sparse.empty()) flags |= pipeline::aux::FLAG_HAS_SPARSE_BG;
        if (ui) flags |= pipeline::aux::FLAG_HAS_UI_MASK;
        auto wire = rawPayload(gridW, gridH, cells, fp, sparse, ui, flags, hints);
        if (ext) appendFrameExt(wire, *ext);
        const auto packets = makePackets(wire, renderW, renderH, gridW, gridH, stream, frame, uint8_t(flags), version);
        for (const auto& packet : packets) {
            const int sent = sendto(socket_, reinterpret_cast<const char*>(packet.data()), int(packet.size()),
                0, reinterpret_cast<const sockaddr*>(&address_), sizeof(address_));
            if (sent != int(packet.size())) return 0;
        }
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(800);
        while (std::chrono::steady_clock::now() < deadline) {
            const auto snapshot = receiver_->snapshot(frame % pipeline::aux::slots);
            if (snapshot && snapshot.entry.stream == stream && snapshot.entry.frame == frame)
                return snapshot.hasUiMask == (ui != nullptr) ? snapshot.entry.receivedUs : 0;
            std::this_thread::yield();
        }
        return 0;
    }

public:
    static Bytes rawPayload(uint16_t gridW, uint16_t gridH, std::span<const AuxCell> cells,
                            const LumaFingerprint* fp = nullptr, std::span<const SparseBgCell> sparse = {},
                            const UiMask* ui = nullptr, uint32_t flags = 0, bool hints = false) {
        const bool v5 = (flags & pipeline::aux::FLAG_SPARSE_MASK16) != 0;
        const bool truncated = (flags & pipeline::aux::FLAG_SPARSE_TRUNCATED) != 0;
        // Only a frame with hints sends what a cell holds above its index.
        hints = hints && v5 && !sparse.empty();
        Bytes wire(8);
        putBe(wire, 0, uint16_t(1u | (fp ? 2u : 0u) | (sparse.empty() ? 0u : 4u) | (ui ? 8u : 0u) |
                                (v5 ? 16u : 0u) | (truncated ? 32u : 0u) |
                                (hints ? pipeline::aux::sectionSparseHints : 0u)));
        putBe(wire, 2, uint16_t(sparse.size()));
        if (fp) wire.insert(wire.end(), fp->begin(), fp->end());
        const auto primary = wire.size();
        for (unsigned top = 0; top < gridH; top += 32) {
            const auto rows = std::min(32u, unsigned(gridH) - top);
            const auto count = gridW * rows;
            const auto start = wire.size();
            wire.resize(start + 8 + count * 6);
            putBe(wire, start, uint32_t(count * 6));
            auto* planes = wire.data() + start + 8;
            for (unsigned y = 0; y < rows; ++y) {
                std::array<uint16_t,3> previous{};
                for (unsigned x = 0; x < gridW; ++x) {
                    const auto& c = cells[(top + y) * gridW + x];
                    const std::array<uint16_t,3> current{uint16_t(c.mx), uint16_t(c.my), c.z};
                    for (unsigned lane = 0; lane < current.size(); ++lane) {
                        const auto delta = uint16_t(current[lane] - previous[lane]);
                        const auto value = uint16_t((unsigned(delta) << 1u) ^ (0u - (delta >> 15u)));
                        putPlanes(planes, count, y * gridW + x, lane, value);
                    }
                    previous = current;
                }
            }
        }
        putBe(wire, 4, uint32_t(wire.size() - primary));
        if (!sparse.empty()) {
            const auto start = wire.size();
            const auto count = sparse.size();
            const auto size = count * (v5 ? 11u : 9u) + (hints ? (count + 3) / 4 : 0u);
            wire.resize(start + 8 + size);
            putBe(wire, start, uint32_t(size));
            auto* planes = wire.data() + start + 8;
            uint32_t previous = 0;
            for (size_t i = 0; i < count; ++i) {
                const auto& c = sparse[i];
                const auto index = c.index & pipeline::aux::sparseIndexMask;
                const auto delta = index - previous;
                if (hints)
                    planes[11 * count + i / 4] |= uint8_t((c.index >> pipeline::aux::sparseHintShift) << (2 * (i % 4)));
                putPlanes(planes, count, i, 0, uint16_t(delta));
                if (v5) planes[2 * count + i] = uint8_t(delta >> 16);
                auto* fields = planes + (v5 ? 3u : 2u)*count;
                putPlanes(fields, count, i, 0, uint16_t(c.x));
                putPlanes(fields, count, i, 1, uint16_t(c.y));
                putPlanes(fields, count, i, 2, c.depth);
                fields[6 * count + i] = uint8_t(c.mask);
                if (v5) fields[7 * count + i] = uint8_t(c.mask >> 8);
                previous = index;
            }
        }
        if (ui) {
            const auto pos = wire.size();
            wire.resize(pos + 16 + sizeof(*ui));
            putBe(wire,pos,uint16_t(960));
            putBe(wire,pos+2,uint16_t(540));
            putBe(wire,pos+4,uint16_t(2));
            putBe(wire,pos+8,uint32_t(sizeof(*ui)));
            std::memcpy(wire.data()+pos+16,ui->data(),sizeof(*ui));
        }
        return wire;
    }

    // The block closes the payload and sets section bit 0x40: eight bytes in
    // VGA5.4, ten with the floor in VGA5.5.
    static void appendFrameExt(Bytes& wire, const FrameExt& ext) {
        wire[1] |= 0x40u;
        const auto pos = wire.size();
        const auto bytes = ext.version >= 2 ? pipeline::aux::frameExt55Bytes : pipeline::aux::frameExtBytes;
        wire.resize(pos + bytes);
        putBe(wire, pos, uint16_t(ext.jitterX));
        putBe(wire, pos + 2, uint16_t(ext.jitterY));
        wire[pos + 4] = ext.source;
        wire[pos + 5] = ext.flags;
        if (ext.version >= 2) putBe(wire, pos + 6, ext.sparseFloor);
        wire[pos + bytes - 2] = uint8_t(bytes);
        wire[pos + bytes - 1] = ext.version;
    }

    static std::vector<Bytes> makePackets(std::span<const uint8_t> wire, uint16_t renderW,
                                          uint16_t renderH, uint16_t gridW, uint16_t gridH,
                                          uint32_t stream, uint32_t frame, uint8_t flags,
                                          unsigned version = 3) {
        constexpr size_t metaSize = 52, headerSize = 60;
        const size_t chunkSize = version == 5 ? 1400 : 1140;
        constexpr const char* magic[] = {"", "VGA1", "VGA2", "VGA3", "VGA4", "VGA5"};
        Bytes meta(metaSize);
        std::memcpy(meta.data(), magic[version], 4);
        meta[4] = uint8_t(version);
        meta[5] = flags;
        putBe(meta, 6, uint16_t(headerSize));
        putBe(meta, 8, stream);
        putBe(meta, 12, frame);
        putBe(meta, 16, frame - 1);
        putBe(meta, 20, frame * 25'000ull);
        putBe(meta, 28, renderW);
        putBe(meta, 30, renderH);
        putBe(meta, 32, renderW);
        putBe(meta, 34, renderH);
        putBe(meta, 36, gridW);
        putBe(meta, 38, gridH);
        putBe(meta, 40, std::bit_cast<uint32_t>(.05f));
        putBe(meta, 44, std::bit_cast<uint32_t>(1.15f));
        putBe(meta, 48, uint32_t(wire.size()));
        const uint32_t crc = ~crc32(crc32(0xffffffffu, meta), wire);
        const auto count = uint16_t((wire.size() + chunkSize - 1) / chunkSize);
        std::vector<Bytes> packets(count);
        for (uint16_t i = 0; i < count; ++i) {
            auto& packet = packets[i];
            packet = meta;
            packet.resize(headerSize);
            putBe(packet, 52, crc);
            putBe(packet, 56, i);
            putBe(packet, 58, count);
            const auto offset = size_t(i) * chunkSize;
            const auto part = wire.subspan(offset, std::min(chunkSize, wire.size() - offset));
            packet.insert(packet.end(), part.begin(), part.end());
        }
        return packets;
    }

private:
    template<class UInt>
    static void putBe(Bytes& wire, size_t offset, UInt value) {
        for (size_t i = 0; i < sizeof(UInt); ++i)
            wire[offset + i] = uint8_t(value >> (8 * (sizeof(UInt) - 1 - i)));
    }

    static void putPlanes(uint8_t* planes, size_t count, size_t i, unsigned lane, uint16_t v) {
        planes[(lane * 2) * count + i] = uint8_t(v);
        planes[(lane * 2 + 1) * count + i] = uint8_t(v >> 8u);
    }

    static uint32_t crc32(uint32_t crc, std::span<const uint8_t> bytes) {
        for (const auto byte : bytes) {
            crc ^= byte;
            for (unsigned bit = 0; bit < 8; ++bit)
                crc = (crc >> 1u) ^ ((crc & 1u) ? 0xedb88320u : 0u);
        }
        return crc;
    }

    AuxFixtureEnv bind_{L"VEYRA_AUX_UDP_BIND"}, peer_{L"VEYRA_AUX_UDP_PEER"};
    std::shared_ptr<pipeline::aux::AuxUdpReceiver> receiver_;
    SOCKET socket_ = INVALID_SOCKET;
    sockaddr_in address_{};
    bool ready_ = false;
};

} // namespace veyra::testing
