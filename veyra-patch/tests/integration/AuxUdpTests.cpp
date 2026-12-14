#include <winsock2.h>
#include <ws2tcpip.h>

#include "veyra/gfx/D3D12DeviceContext.h"
#include "veyra/pipeline/AuxUdpReceiver.h"
#include "../../src/pipeline/aux_codec/lz4.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace aux = veyra::pipeline::aux;
namespace gfx = veyra::gfx;
using namespace std::chrono_literals;

namespace {

constexpr size_t headerSize = 60, chunkSize = 1140;
constexpr uint16_t renderW = 320, renderH = 180;
using Bytes = std::vector<uint8_t>;
using Packets = std::vector<Bytes>;

void require(bool pass, const char* message) {
    if (!pass) throw std::runtime_error(message);
}

template<class Predicate>
bool await(Predicate&& pass, std::chrono::milliseconds timeout = 800ms) {
    const auto end = std::chrono::steady_clock::now() + timeout;
    do {
        if (pass()) return true;
        std::this_thread::yield();
    } while (std::chrono::steady_clock::now() < end);
    return false;
}

template<class UInt>
void putBe(Bytes& bytes, size_t offset, UInt value) {
    for (size_t i = 0; i < sizeof(UInt); ++i)
        bytes[offset + i] = uint8_t(value >> (8 * (sizeof(UInt) - 1 - i)));
}

uint32_t crc32(const Bytes& metadata, const Bytes& payload) {
    uint32_t crc = 0xffffffff;
    for (const auto* bytes : {&metadata, &payload}) {
        for (auto byte : *bytes) {
            crc ^= byte;
            for (unsigned bit = 0; bit < 8; ++bit)
                crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320u : 0u);
        }
    }
    return ~crc;
}

uint16_t word(const Bytes& bytes, size_t pos) {
    return uint16_t(bytes[pos] | (unsigned(bytes[pos + 1]) << 8));
}

void putLe16(Bytes& bytes, size_t pos, uint16_t value) {
    bytes[pos] = uint8_t(value);
    bytes[pos + 1] = uint8_t(value >> 8);
}

void appendBlock(Bytes& wire, const Bytes& planes, bool compress) {
    Bytes block(size_t(LZ4_compressBound(int(planes.size()))));
    const auto size = compress ? LZ4_compress_default(reinterpret_cast<const char*>(planes.data()),
        reinterpret_cast<char*>(block.data()), int(planes.size()), int(block.size())) : 0;
    const bool compressed = size > 0 && size_t(size) < planes.size();
    const auto start = wire.size();
    wire.resize(start + 8);
    putBe(wire, start, uint32_t(planes.size()));
    putBe(wire, start + 4, compressed ? uint32_t(size) : 0u);
    if (compressed) wire.insert(wire.end(), block.begin(), block.begin() + size);
    else wire.insert(wire.end(), planes.begin(), planes.end());
}

Bytes packPrimary(const Bytes& cells, uint16_t width, uint16_t height, bool compress, bool zigzag = false) {
    Bytes wire;
    for (unsigned y = 0; y < height; y += 32) {
        const unsigned rows = std::min(32u, unsigned(height) - y);
        const unsigned count = width * rows;
        Bytes planes(count * 6);
        for (unsigned i = 0; i < count; ++i) {
            const auto pos = (y * width + i) * 6;
            for (unsigned b = 0; b < 6; b += 2) {
                const auto previous = i % width ? word(cells, pos + b - 6) : uint16_t{0};
                const auto current = word(cells, pos + b);
                const auto delta = uint16_t(current - previous);
                const auto code = zigzag ? uint16_t((unsigned(delta) << 1) ^ (delta >= 32768 ? 65535u : 0u)) :
                    uint16_t(current ^ previous);
                planes[b * count + i] = uint8_t(code);
                planes[(b + 1) * count + i] = uint8_t(code >> 8);
            }
        }
        appendBlock(wire, planes, compress);
    }
    return wire;
}

Bytes makeVga3(const Bytes& cells, uint16_t w, uint16_t h, const aux::LumaFingerprint* fp,
               std::span<const aux::SparseBgCell> sparse, bool compress = true) {
    const auto primary = packPrimary(cells, w, h, compress, true);
    Bytes wire(8);
    putBe(wire, 0, uint16_t(1 | (fp ? 2 : 0) | (sparse.empty() ? 0 : 4)));
    putBe(wire, 2, uint16_t(sparse.size()));
    putBe(wire, 4, uint32_t(primary.size()));
    if (fp) wire.insert(wire.end(), fp->begin(), fp->end());
    wire.insert(wire.end(), primary.begin(), primary.end());
    if (!sparse.empty()) {
        const size_t count = sparse.size();
        Bytes planes(count * 9);
        unsigned previous = 0;
        for (size_t i = 0; i < count; ++i) {
            const auto& cell = sparse[i];
            const std::array<uint16_t, 4> fields{uint16_t(cell.index - previous),
                                               uint16_t(cell.x), uint16_t(cell.y), cell.depth};
            for (size_t f = 0; f < fields.size(); ++f) {
                planes[2 * f * count + i] = uint8_t(fields[f]);
                planes[(2 * f + 1) * count + i] = uint8_t(fields[f] >> 8);
            }
            planes[8 * count + i] = cell.quadMask;
            previous = cell.index;
        }
        appendBlock(wire, planes, compress);
    }
    return wire;
}

Packets makePackets(const Bytes& wire, uint32_t frame, uint16_t width, uint16_t height,
                    unsigned version = 1, uint32_t stream = 11, uint8_t flags = 0) {
    Bytes meta(52);
    std::memcpy(meta.data(), "VGA", 3);
    meta[3] = uint8_t('0' + version);
    meta[4] = uint8_t(version);
    meta[5] = flags;
    putBe(meta, 6, uint16_t(headerSize));
    putBe(meta, 8, stream);
    putBe(meta, 12, frame);
    putBe(meta, 16, frame - 1);
    putBe(meta, 20, 0x1234567800000000ull + frame * 25'000ull);
    putBe(meta, 28, renderW);
    putBe(meta, 30, renderH);
    putBe(meta, 32, renderW);
    putBe(meta, 34, renderH);
    putBe(meta, 36, width);
    putBe(meta, 38, height);
    putBe(meta, 40, std::bit_cast<uint32_t>(.05f));
    putBe(meta, 44, std::bit_cast<uint32_t>(1.15f));
    putBe(meta, 48, uint32_t(wire.size()));
    const uint32_t crc = crc32(meta, wire);
    const auto count = uint16_t((wire.size() + chunkSize - 1) / chunkSize);
    Packets packets(count);
    for (uint16_t i = 0; i < count; ++i) {
        auto& part = packets[i];
        part = meta;
        part.resize(headerSize);
        putBe(part, 52, crc);
        putBe(part, 56, i);
        putBe(part, 58, count);
        const auto offset = i * chunkSize;
        part.insert(part.end(), wire.data() + offset, wire.data() + std::min(wire.size(), offset + chunkSize));
    }
    return packets;
}

class Sender {
public:
    explicit Sender(uint16_t port) {
        to_.sin_family = AF_INET;
        to_.sin_port = htons(port);
        to_.sin_addr.S_un.S_addr = htonl(INADDR_LOOPBACK);
        socket_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        require(socket_ != INVALID_SOCKET, "sender socket");
    }
    ~Sender() { closesocket(socket_); }
    Sender(const Sender&) = delete;
    Sender& operator=(const Sender&) = delete;

    void send(const Bytes& bytes) const {
        const auto length = int(bytes.size());
        require(sendto(socket_, reinterpret_cast<const char*>(bytes.data()), length, 0,
                       reinterpret_cast<const sockaddr*>(&to_), sizeof(to_)) == length, "sendto");
    }
    void send(const Packets& packets) const {
        for (const auto& packet : packets) send(packet);
    }

private:
    SOCKET socket_;
    sockaddr_in to_{};
};

std::unique_ptr<aux::AuxUdpReceiver> listen(std::wstring_view peer = L"127.0.0.1") {
    auto receiver = aux::AuxUdpReceiver::listen(L"127.0.0.1:0", peer);
    require(receiver && receiver->port(), "loopback listener");
    return receiver;
}

std::wstring endpoint(uint16_t port) { return L"127.0.0.1:" + std::to_wstring(port); }

aux::AuxUdpReceiver::Snapshot received(const aux::AuxUdpReceiver& receiver, uint32_t frame) {
    aux::AuxUdpReceiver::Snapshot result;
    require(await([&] {
        result = receiver.snapshot(frame % aux::slots);
        return result && result.entry.frame == frame;
    }), "expected frame was not published");
    return result;
}

void checkFrame(const aux::AuxUdpReceiver& receiver, const Bytes& cells, uint32_t frame,
                uint16_t width, uint16_t height, uint64_t sent, uint8_t flags = 0) {
    auto s = received(receiver, frame);
    const auto& e = s.entry;
    require(std::memcmp(e.magic, "VGM2", 4) == 0 && e.stream == 11 && e.frame == frame &&
            e.previous == frame - 1 && e.sourceUs == 0x1234567800000000ull + frame * 25'000ull &&
            e.renderW == renderW && e.displayW == renderW && e.renderH == renderH && e.displayH == renderH &&
            e.gridW == width && e.gridH == height && e.nearM == .05f && e.fovY == 1.15f &&
            e.flags == flags && e.bytes == cells.size() && !e.reserved &&
            e.receivedUs >= sent && e.receivedUs <= aux::qpcUs(), "VGM2 metadata/QPC parity");
    Bytes copied(cells.size());
    require(receiver.copy(frame % aux::slots, s, copied) && copied == cells, "decoded cell parity");
}

void protocol() {
    auto receiver = listen();
    Sender sender(receiver->port());
    // Odd width and multiple strips exercise both partial atomic words and strip resets.
    constexpr uint16_t w = 39, h = 35;
    Bytes cells(w * h * 6);
    for (size_t i = 0; i < cells.size(); ++i) cells[i] = uint8_t((i / 30 + i % 6) & 255);
    const auto plain = makePackets(cells, 1, w, h);
    auto start = aux::qpcUs();
    sender.send(plain.back());
    sender.send(plain.back());
    for (size_t i = plain.size() - 1; i-- > 0;) sender.send(plain[i]);
    checkFrame(*receiver, cells, 1, w, h, start);
    sender.send(plain);
    require(await([&] { return receiver->stats().packets >= 2 * plain.size() + 1; }), "replay received");
    require(receiver->stats().completedFrames == 1, "replay and duplicate are idempotent");

    for (unsigned versionCase = 0; versionCase < 2; ++versionCase) {
        const auto wire = packPrimary(cells, w, h, versionCase != 0);
        require((wire.size() < cells.size()) == (versionCase != 0), "raw and compressed VGA2 fixture");
        const uint32_t frame = 2 + versionCase;
        const auto flags = uint8_t(aux::FLAG_CUT | aux::FLAG_MV_INVALID);
        start = aux::qpcUs();
        sender.send(makePackets(wire, frame, w, h, 2, 11, flags));
        checkFrame(*receiver, cells, frame, w, h, start, flags);
    }

    auto parts = makePackets(cells, 4, w, h);
    sender.send(parts[0]);
    parts[0][headerSize] ^= 1;
    sender.send(parts[0]);
    sender.send(parts);
    parts = makePackets(cells, 5, w, h);
    sender.send(parts[0]);
    parts[1][5] = uint8_t(aux::FLAG_CUT); // independently valid header for the same key
    sender.send(parts[1]);
    sender.send(parts);

    parts = makePackets(cells, 6, w, h);
    parts.back().back() ^= 1;
    sender.send(parts);
    require(await([&] { return receiver->stats().badCrc == 1; }), "CRC mismatch rejected");

    parts = makePackets(cells, 7, w, h);
    auto invalid = parts[0];
    putBe(invalid, 6, uint16_t(59));
    sender.send(invalid);
    invalid = parts[0];
    putBe(invalid, 32, uint16_t(319));
    sender.send(invalid);
    invalid = parts[0];
    putBe(invalid, 36, uint16_t(321));
    sender.send(invalid);
    invalid = parts[0];
    putBe(invalid, 58, uint16_t(0));
    sender.send(invalid);
    invalid = parts[0];
    putBe(invalid, 40, uint32_t(0x7fc00000));
    sender.send(invalid);
    invalid = parts[0];
    invalid[5] = 4;
    sender.send(invalid);
    invalid = parts[0];
    invalid.pop_back();
    sender.send(invalid);
    require(await([&] { return receiver->stats().droppedFragments == 9; }), "conflicts and invalid packets");

    auto corrupt = packPrimary(cells, w, h, true);
    corrupt.push_back(0); // correct outer CRC, invalid trailing strip data
    sender.send(makePackets(corrupt, 3 + aux::slots, w, h, 2));
    require(await([&] { return receiver->stats().decodeErrors == 1; }), "invalid VGA2 payload");
    require(receiver->stats().completedFrames == 3 && receiver->snapshot(3).entry.frame == 3,
            "invalid replacement preserves the previous ring entry");

    auto filtered = listen(L"127.0.0.2");
    Sender wrongPeer(filtered->port());
    wrongPeer.send(plain);
    require(await([&] { return filtered->stats().peerFiltered == plain.size(); }) &&
            !filtered->stats().activeSlots && !filtered->stats().completedFrames, "peer IP filter");
    std::cout << "PASS VGA1/VGA2 parity, ordering, duplication, conflict, CRC, validation and peer filter\n";
}

void verifyVga3(const aux::AuxUdpReceiver& receiver, uint32_t frame, const Bytes& expected,
                const aux::LumaFingerprint* fp, std::span<const aux::SparseBgCell> sparse) {
    const auto s = received(receiver, frame);
    const auto index = frame % aux::slots;
    require(bool(s.entry.flags & aux::FLAG_HAS_LUMA_FP) == bool(fp) &&
            bool(s.entry.flags & aux::FLAG_HAS_SPARSE_BG) == !sparse.empty() &&
            s.sparseCount == sparse.size() && (!fp || *fp == s.lumaFp), "VGA3 fingerprint and sparse metadata");
    Bytes cells(expected.size());
    require(receiver.copy(index, s, cells) && cells == expected, "VGA3 ZigZag grid parity");
    if (!sparse.empty()) {
        std::vector<aux::SparseBgCell> copied(sparse.size());
        require(receiver.copySparse(index, s, copied) &&
                !std::memcmp(copied.data(), sparse.data(), sparse.size_bytes()), "VGA3 sparse planar parity");
    }
}

void vga3Protocol() {
    auto receiver = listen();
    Sender sender(receiver->port());
    constexpr uint16_t w = aux::maxGridW, h = aux::maxGridH;
    Bytes exhaustive(aux::maxPayload);
    for (unsigned row = 0; row < h; ++row) {
        std::array<uint16_t, 3> previous{};
        for (unsigned col = 0; col < w; ++col) {
            const size_t cell = row * w + col;
            for (unsigned ch = 0; ch < previous.size(); ++ch) {
                previous[ch] = uint16_t(previous[ch] + uint16_t(cell * 3 + ch));
                putLe16(exhaustive, cell * 6 + ch * 2, previous[ch]);
            }
        }
    }
    const auto allDeltas = makeVga3(exhaustive, w, h, nullptr, {});
    sender.send(makePackets(allDeltas, 1, w, h, 3));
    verifyVga3(*receiver, 1, exhaustive, nullptr, {});
    std::cout << "PASS VGA3 ZigZag all 65536 wrapped numeric deltas\n";

    aux::LumaFingerprint fp;
    for (unsigned i = 0; i < fp.size(); ++i) fp[i] = uint8_t(i * 31);
    const Bytes primary(aux::maxPayload, 47);
    std::vector<aux::SparseBgCell> sparse(aux::maxSparse);
    for (unsigned i = 0; i < sparse.size(); ++i)
        sparse[i] = {i * 13, int16_t(i - 2048u), int16_t(8000 - int(i)), uint16_t(i * 11),
                     uint8_t(i & 15)};
    uint32_t frame = 2;
    for (unsigned count : {0u, 1u, 512u, aux::maxSparse}) {
        const auto layer = std::span(sparse).first(count);
        const auto flags = uint8_t(aux::FLAG_HAS_LUMA_FP | (count ? aux::FLAG_HAS_SPARSE_BG : 0));
        sender.send(makePackets(makeVga3(primary, w, h, &fp, layer), frame, w, h, 3, 11, flags));
        verifyVga3(*receiver, frame++, primary, &fp, layer);
    }
    std::cout << "PASS VGA3 fingerprint=144 bytes and sparse counts 0,1,512,4096\n";

    const auto malformed = [&](const Bytes& wire, uint8_t flags, uint32_t id) {
        const auto rejects = [&] {
            const auto s = receiver->stats();
            return s.droppedFragments + s.decodeErrors;
        };
        const auto before = rejects();
        sender.send(makePackets(wire, id, w, h, 3, 11, flags));
        require(await([&] { return rejects() > before || receiver->stats().completedFrames > 5; }) &&
                receiver->stats().completedFrames == 5, "malformed VGA3 rejected with valid outer CRC");
    };
    constexpr uint8_t extras = aux::FLAG_HAS_LUMA_FP | aux::FLAG_HAS_SPARSE_BG;
    const auto valid = makeVga3(primary, w, h, &fp, std::span(sparse).first(3), false);
    const size_t sparseHeader = valid.size() - 27 - 8;
    Bytes bad = valid;
    putBe(bad, 2, uint16_t(4097));
    malformed(bad, extras, frame++);
    bad = valid;
    bad[sparseHeader + 8 + 1] = 0;  // delta from cell 0 to cell 13 becomes duplicate cell 0
    malformed(bad, extras, frame++);
    bad = valid;
    bad[sparseHeader + 8] = bad[sparseHeader + 8 + 3] = 255;
    malformed(bad, extras, frame++);
    bad = valid;
    bad.back() = 0x80;
    malformed(bad, extras, frame++);
    bad = valid;
    putBe(bad, sparseHeader, uint32_t(28));
    malformed(bad, extras, frame++);
    bad = valid;
    bad.push_back(0);
    malformed(bad, extras, frame++);
    malformed(valid, uint8_t(aux::FLAG_HAS_SPARSE_BG), frame++);

    // Deterministic truncation and invalid primary field variations exercise
    // every payload stage without assuming arbitrary bit flips are invalid.
    uint32_t rng = 0x83aa7b19u;
    for (unsigned i = 0; i < 64; ++i) {
        rng = rng * 1664525u + 1013904223u;
        bad = valid;
        if (i & 1) bad.resize(8 + rng % unsigned(valid.size() - 8));
        else putBe(bad, 4, 0x80000000u | rng);
        malformed(bad, extras, frame++);
    }
    require(receiver->snapshot(5).entry.frame == 5, "malformed VGA3 never replaces a committed slot");
    std::cout << "PASS VGA3 malformed/truncated rejection cases=71\n";
}

void appendUiMask(Bytes& wire, const Bytes& mask, bool compress) {
    wire[1] |= 8;
    const size_t header = wire.size();
    wire.resize(header + 8);
    putBe(wire, header, uint16_t(960));
    putBe(wire, header + 2, uint16_t(540));
    putBe(wire, header + 4, uint16_t(2));
    putBe(wire, header + 6, uint16_t(0));
    appendBlock(wire, mask, compress);
}

void verifyUiMask(const aux::AuxUdpReceiver& receiver, const aux::AuxUdpReceiver::Snapshot& s, const Bytes& mask) {
    const unsigned slot = s.entry.frame % aux::slots;
    std::vector<uint32_t> words(aux::uiWords);
    require(mask.size() == aux::uiRawBytes && s.hasUiMask && (s.entry.flags & aux::FLAG_HAS_UI_MASK) &&
            !s.entry.reserved && receiver.copyUiMask(slot, s, words) &&
            !std::memcmp(words.data(), mask.data(), mask.size()), "VGA4 exact UI word parity");
    require(!receiver.copyUiMask((slot + 1) % aux::slots, s, words) &&
            !receiver.copyUiMask(slot, s, std::span(words).first(words.size() - 1)), "VGA4 slot and size checks");
}

void vga4Protocol() {
    static_assert(sizeof(aux::Entry) == 64 && aux::FLAG_HAS_UI_MASK == 0x10 && aux::uiRawBytes == 129600);
    auto receiver = listen();
    Sender sender(receiver->port());
    constexpr uint16_t w = aux::maxGridW, h = aux::maxGridH;
    constexpr uint8_t extras = aux::FLAG_HAS_LUMA_FP | aux::FLAG_HAS_SPARSE_BG | aux::FLAG_HAS_UI_MASK;
    Bytes primary(aux::maxPayload), mask(aux::uiRawBytes);
    aux::LumaFingerprint fp{};
    std::vector<aux::SparseBgCell> sparse(aux::maxSparse);
    for (size_t i = 0; i < primary.size(); ++i) primary[i] = uint8_t(i * 157 + i / 13);
    for (size_t i = 0; i < fp.size(); ++i) fp[i] = uint8_t(i);
    for (unsigned i = 0; i < sparse.size(); ++i)
        sparse[i] = {i * 11, int16_t(i), int16_t(-int(i)), uint16_t(i * 5), uint8_t(i & 15)};
    for (size_t i = 0; i < mask.size(); ++i) mask[i] = uint8_t(0xe4 + i * 73 + i / 11);
    auto full = makeVga3(primary, w, h, &fp, sparse, false);
    appendUiMask(full, mask, false);
    auto packets = makePackets(full, 1, w, h, 4, 11, extras);
    require(full.size() == 512288 && packets.size() == 450, "VGA4 maximum raw layout");
    std::reverse(packets.begin(), packets.end());
    sender.send(packets);
    verifyVga3(*receiver, 1, primary, &fp, sparse);
    verifyUiMask(*receiver, received(*receiver, 1), mask);
    std::cout << "PASS VGA4 raw bytes=" << full.size() << " reverse fragments=" << packets.size()
              << " UI words=" << aux::uiWords << " Entry=" << sizeof(aux::Entry) << '\n';

    // Use a single datagram for each negative case, so reject counters cannot
    // be advanced by a trailing fragment from an earlier case.
    constexpr uint16_t sw = 32, sh = 8;
    const Bytes cells(sw * sh * 6, 0x55);
    const auto noMask = makeVga3(cells, sw, sh, nullptr, {});
    auto compressed = noMask;
    std::fill(mask.begin(), mask.end(), uint8_t{0});
    mask.front() = 0xe4; // classes 0,1,2,3, LSB first
    mask.back() = 0xc0;
    appendUiMask(compressed, mask, true);
    const size_t ui = noMask.size();
    require(compressed.size() < chunkSize && compressed.size() > ui + 19, "VGA4 compressed UI fixture");
    uint32_t frame = 1;
    const auto publish = [&](const Bytes& wire, unsigned version, uint8_t flags) {
        frame += aux::slots;
        sender.send(makePackets(wire, frame, sw, sh, version, 11, flags));
        return received(*receiver, frame);
    };
    std::vector<uint32_t> words(aux::uiWords);
    for (unsigned version : {4u, 3u, 2u, 1u}) {
        const auto s = publish(compressed, 4, aux::FLAG_HAS_UI_MASK);
        verifyUiMask(*receiver, s, mask);
        const auto replacement = publish(version >= 3 ? noMask :
            version == 2 ? packPrimary(cells, sw, sh, true) : cells, version, 0);
        require(!replacement.hasUiMask && !replacement.entry.reserved && !replacement.entry.flags &&
                !receiver->copyUiMask(1, replacement, words) && !receiver->copyUiMask(1, s, words),
                "VGA4 stale mask cleared across slot wrap");
        if (version >= 3) verifyVga3(*receiver, frame, cells, nullptr, {});
    }
    std::cout << "PASS VGA4 LZ4 UI bytes=" << compressed.size() - ui - 16
              << " mask cleared on VGA4/VGA3/VGA2/VGA1 slot reuse\n";

    const auto good = publish(compressed, 4, aux::FLAG_HAS_UI_MASK);
    const auto completed = receiver->stats().completedFrames;
    frame += aux::slots;
    auto crc = makePackets(compressed, frame, sw, sh, 4, 11, aux::FLAG_HAS_UI_MASK);
    crc.back().back() ^= 1;
    sender.send(crc);
    require(await([&] { return receiver->stats().badCrc == 1; }), "VGA4 UI bytes covered by CRC");
    unsigned rejected = 0;
    const auto malformed = [&](const Bytes& wire, uint8_t flags = aux::FLAG_HAS_UI_MASK, unsigned version = 4) {
        frame += aux::slots;
        const auto before = receiver->stats();
        sender.send(makePackets(wire, frame, sw, sh, version, 11, flags));
        require(await([&] {
            const auto after = receiver->stats();
            return after.decodeErrors > before.decodeErrors || after.droppedFragments > before.droppedFragments;
        }) && receiver->stats().completedFrames == completed, "malformed VGA4 rejected with valid CRC");
        ++rejected;
    };
    malformed(compressed, aux::FLAG_HAS_UI_MASK, 3);
    malformed(compressed, 0);
    malformed(noMask);
    auto bad = compressed;
    bad[1] ^= 8;
    malformed(bad);
    for (const auto offset : {0u, 2u, 4u, 6u, 8u}) {
        bad = compressed;
        bad[ui + offset] ^= 1;
        malformed(bad);
    }
    bad = compressed;
    putBe(bad, ui + 12, uint32_t(aux::uiRawBytes));
    malformed(bad);
    bad = compressed;
    bad[ui + 16] = bad[ui + 17] = bad[ui + 18] = 0; // invalid LZ4 offset
    malformed(bad);
    bad = compressed;
    bad.push_back(0);
    malformed(bad);
    bad.resize(compressed.size() - 1);
    malformed(bad);
    bad.resize(ui + 15);
    malformed(bad);
    verifyUiMask(*receiver, good, mask);
    std::cout << "PASS VGA4 CRC and malformed UI rejection cases=" << rejected
              << " previous slot preserved\n";
}

Bytes loadFixture(const std::filesystem::path& file) {
    std::ifstream stream(file, std::ios::binary | std::ios::ate);
    const auto end = stream.tellg();
    require(end > 0 && end < 512 * 1024, "invalid PS5 encoder fixture size");
    Bytes data(static_cast<size_t>(end));
    stream.seekg(0);
    require(bool(stream.read(reinterpret_cast<char*>(data.data()), std::streamsize(data.size()))), "read PS5 encoder fixture");
    return data;
}

void ps5Fixture(const std::filesystem::path& dir, bool vga4) {
    auto receiver = listen();
    Sender sender(receiver->port());
    const auto wire = loadFixture(dir / (vga4 ? "vga4-payload.bin" : "vga3-payload.bin"));
    const auto primary = loadFixture(dir / "vga3-primary.bin");
    const auto fpBytes = loadFixture(dir / "vga3-fingerprint.bin");
    const auto sparseBytes = loadFixture(dir / "vga3-sparse.bin");
    aux::LumaFingerprint fp;
    require(primary.size() == aux::maxPayload && fpBytes.size() == fp.size() &&
            sparseBytes.size() % sizeof(aux::SparseBgCell) == 0, "PS5 fixture extents");
    std::copy(fpBytes.begin(), fpBytes.end(), fp.begin());
    std::vector<aux::SparseBgCell> sparse(sparseBytes.size() / sizeof(aux::SparseBgCell));
    std::memcpy(sparse.data(), sparseBytes.data(), sparseBytes.size());
    const auto flags = uint8_t(aux::FLAG_HAS_LUMA_FP | aux::FLAG_HAS_SPARSE_BG | (vga4 ? aux::FLAG_HAS_UI_MASK : 0));
    sender.send(makePackets(wire, 1, aux::maxGridW, aux::maxGridH, vga4 ? 4 : 3, 11, flags));
    verifyVga3(*receiver, 1, primary, &fp, sparse);
    if (vga4) verifyUiMask(*receiver, received(*receiver, 1), loadFixture(dir / "vga4-ui.bin"));
    std::cout << "PASS exact PS5 encoder -> loopback PC decoder bytes=" << wire.size()
              << " sparse=" << sparse.size() << (vga4 ? " VGA4 UI verified" : "") << '\n';
}

void assemblyLimits() {
    auto receiver = listen();
    Sender sender(receiver->port());
    constexpr uint16_t w = 40, h = 5;
    const Bytes cells(w * h * 6, 13);
    for (uint32_t frame = 1; frame <= 5; ++frame)
        sender.send(makePackets(cells, frame, w, h)[0]);

    const auto victim = makePackets(cells, 1, w, h);
    sender.send(victim[1]);
    sender.send(victim);
    sender.send(makePackets(cells, 5, w, h)[1]);
    require(await([&] { return receiver->stats().overflow == 1 && receiver->stats().completedFrames == 1; }),
            "fifth frame evicts the oldest of four assemblies");
    require(!receiver->snapshot(1) && receiver->snapshot(5), "evicted frame cannot be resurrected");

    const auto parts = makePackets(cells, 6, w, h);
    const auto start = aux::qpcUs();
    sender.send(parts[0]);
    require(await([&] { return receiver->stats().activeSlots == 4; }), "four active assembly slots");
    require(await([&] { return receiver->stats().expired == 4; }), "50 ms expiry on idle socket");
    const auto elapsed = aux::qpcUs() - start;
    require(elapsed >= 50'000 && elapsed < 200'000, "assembly expiry time");
    sender.send(parts[1]);
    sender.send(parts);
    require(await([&] { return receiver->stats().packets == 13; }), "late fragments arrived");
    require(!receiver->snapshot(6) && receiver->stats().completedFrames == 1 &&
            !receiver->stats().activeSlots, "late fragments remain retired");
    std::cout << "PASS assembly limit, overflow and expiry observedUs=" << elapsed << '\n';
}

uint8_t pattern(uint32_t frame, size_t offset) {
    return uint8_t((frame * 99) ^ (frame >> 5) ^ (offset * 73 + offset / 31));
}

void seqlockStress() {
    auto receiver = listen();
    Sender sender(receiver->port());
    constexpr uint16_t w = 67, h = 11;
    constexpr uint32_t frameCount = 4'096;
    constexpr size_t bytes = w * h * 6;
    Bytes cells(bytes);
    std::vector<Packets> frames;
    frames.reserve(frameCount);
    for (uint32_t frame = 1; frame <= frameCount; ++frame) {
        for (size_t i = 0; i < bytes; ++i) cells[i] = pattern(frame, i);
        frames.push_back(makePackets(cells, frame, w, h));
    }
    const auto observeFirst = [&] {
        sender.send(frames.front());
        return received(*receiver, 1);
    };
    const auto first = observeFirst();

    std::atomic<uint64_t> accepted{0}, races{0}, torn{0};
    const auto reader = [&](std::stop_token stop) {
        Bytes copied(bytes);
        while (!stop.stop_requested()) {
            for (unsigned slot = 0; slot < aux::slots; ++slot) {
                const auto s = receiver->snapshot(slot);
                if (!s) continue;
                if (!receiver->copy(slot, s, copied)) {
                    races.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                bool correct = s.entry.frame % aux::slots == slot && s.entry.previous + 1 == s.entry.frame;
                for (size_t i = 0; i < copied.size() && correct; ++i)
                    correct = copied[i] == pattern(s.entry.frame, i);
                if (!correct) torn.fetch_add(1, std::memory_order_relaxed);
                accepted.fetch_add(1, std::memory_order_relaxed);
            }
        }
    };
    const auto start = aux::qpcUs();
    std::jthread a(reader), b(reader);
    for (uint32_t frame = 2; frame <= frameCount; ++frame) {
        sender.send(frames[frame - 1]);
        if (frame % 32 == 0)
            require(await([&] { return receiver->stats().completedFrames == frame; }), "stress publish count");
    }
    const auto elapsed = aux::qpcUs() - start;
    a.request_stop();
    b.request_stop();
    a.join();
    b.join();
    require(!receiver->copy(1, first, cells), "stale sequence rejected after wraparound");
    for (unsigned i = 0; i < aux::slots; ++i)
        require(received(*receiver, frameCount - i).entry.bytes == bytes, "last 16 frames retained");
    require(accepted >= 1'000 && !torn, "no torn reads in concurrent snapshot stress");
    std::cout << "PASS seqlock wraparound frames=" << frameCount << " snapshots=" << accepted
              << " rejectedConcurrent=" << races << " torn=" << torn
              << " elapsedUs=" << elapsed << '\n';
}

void registryOverlap() {
    auto probe = listen();
    const auto bind = endpoint(probe->port());
    probe.reset();
    auto a = aux::AuxUdpReceiver::acquire(bind, L"127.0.0.1");
    require(bool(a), "first registered socket");
    Sender sender(a->port());
    const Bytes cells(1200, 8);
    sender.send(makePackets(cells, 1, 40, 5));
    const auto original = received(*a, 1);
    auto b = aux::AuxUdpReceiver::acquire(bind, L"127.0.0.1");
    require(a == b && b->snapshot(1).entry.receivedUs == original.entry.receivedUs,
            "overlapping graph instance inherits warm ring");
    a.reset();
    sender.send(makePackets(cells, 2, 40, 5));
    received(*b, 2);
    const auto start = aux::qpcUs();
    b.reset();
    const auto closeUs = aux::qpcUs() - start;
    auto c = aux::AuxUdpReceiver::acquire(bind, L"127.0.0.1");
    require(c && !c->snapshot(2) && closeUs <= 50'000, "last reference closes and permits clean rebind");
    std::cout << "PASS registry overlap and final close closeUs=" << closeUs << '\n';
}

void benchmark() {
    auto receiver = listen();
    Sender sender(receiver->port());
    constexpr uint32_t count = 180;
    const Bytes cells(aux::maxPayload, 0x13);
    const auto wire = packPrimary(cells, aux::maxGridW, aux::maxGridH, true);
    std::vector<Packets> packets;
    for (uint32_t i = 1; i <= count; ++i)
        packets.push_back(makePackets(wire, i, aux::maxGridW, aux::maxGridH, 2));
    std::vector<uint64_t> latency;
    latency.reserve(count);
    const auto begin = aux::qpcUs();
    for (uint32_t i = 1; i <= count; ++i) {
        const auto sent = aux::qpcUs();
        sender.send(packets[i - 1]);
        const auto s = received(*receiver, i);
        require(s.entry.receivedUs >= sent, "benchmark timestamp");
        latency.push_back(s.entry.receivedUs - sent);
    }
    const auto elapsed = aux::qpcUs() - begin;
    std::sort(latency.begin(), latency.end());
    const double seconds = double(elapsed) / 1'000'000;
    const auto wireBytes = wire.size() + packets.front().size() * headerSize;
    std::cout << "BENCH VGA2 320x180 samples=" << count << " wireBytesPerFrame=" << wireBytes
              << " loopbackP50Us=" << latency[count / 2] << " loopbackP99Us=" << latency[count * 99 / 100]
              << " framesPerSecond=" << count / seconds
              << " wireMiBPerSecond=" << double(wireBytes * count) / (1'048'576 * seconds)
              << " decodedMiBPerSecond=" << double(cells.size() * count) / (1'048'576 * seconds) << '\n';
}

void readFirstPixel(ID3D12GraphicsCommandList* list, ID3D12Resource* texture, ID3D12Resource* staging,
                    DXGI_FORMAT format, uint64_t offset) {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {texture, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                          D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE};
    list->ResourceBarrier(1, &barrier);
    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = staging;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = {offset, {format, 1, 1, 1, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT}};
    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = texture;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    const D3D12_BOX box{0,0,0,1,1,1};
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
    std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    list->ResourceBarrier(1, &barrier);
}

void gpuIntegration() {
    gfx::D3D12DeviceContext ctx;
    veyra::Status status;
    require(ctx.initialize({}, status), "D3D12 device");
    auto probe = listen();
    const auto bind = endpoint(probe->port());
    probe.reset();
    require(SetEnvironmentVariableW(L"VEYRA_AUX_UDP_BIND", bind.c_str()) &&
            SetEnvironmentVariableW(L"VEYRA_AUX_UDP_PEER", L"127.0.0.1") &&
            SetEnvironmentVariableW(L"VEYRA_AUX_MODE", L"hybrid"), "test process environment");

    auto input = std::make_unique<aux::Input>();
    require(input->initialize(ctx.device(), renderW, renderH, renderW, renderH), "UDP Input initialize");
    auto receiver = aux::AuxUdpReceiver::acquire(bind, L"127.0.0.1");
    require(bool(receiver), "attach to Input receiver");
    Sender sender(receiver->port());
    constexpr uint16_t w = 40, h = 25;
    constexpr std::array<uint8_t,6> cell{16,0,240,255,0,64};
    Bytes cells(w * h * 6);
    for (size_t i = 0; i < cells.size(); i += cell.size())
        std::copy(cell.begin(), cell.end(), cells.begin() + i);
    const auto wire = packPrimary(cells, w, h, true);
    sender.send(makePackets(wire, 1, w, h, 2));
    received(*receiver, 1);
    require(!input->select({11,1}, renderW, renderH, true, 0).depthValid, "first Input seeds history");

    aux::Input next;
    require(next.initialize(ctx.device(), renderW, renderH, renderW, renderH), "overlapping UDP Input initializes");
    require(!next.select({11,1}, renderW, renderH, true, 0).depthValid, "replacement seeds history");
    sender.send(makePackets(wire, 2, w, h, 2));
    received(*receiver, 2);
    const auto first = input->select({11,2}, renderW, renderH, false, 0);
    require(first.depthValid && first.mvValid, "original Input selects loopback frame");
    input.reset();
    const auto selection = next.select({11,2}, renderW, renderH, false, 0);
    require(selection.depthValid && selection.mvValid, "replacement selects warm frame after original closes");

    gfx::ComPtr<ID3D12CommandAllocator> alloc;
    gfx::ComPtr<ID3D12GraphicsCommandList> list;
    require(SUCCEEDED(ctx.device()->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) &&
            SUCCEEDED(ctx.device()->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
                                                     IID_PPV_ARGS(&list))), "test command list");
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = 1024;
    desc.Height = 1;
    desc.DepthOrArraySize = desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    gfx::ComPtr<ID3D12Resource> staging;
    require(SUCCEEDED(ctx.device()->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&staging))), "test readback");
    require(next.recordNr(list.Get(), 0) == aux::Mode::Hybrid, "D3D12 NR fusion dispatch");
    readFirstPixel(list.Get(), next.nrMotion(), staging.Get(), DXGI_FORMAT_R16G16_FLOAT, 0);
    readFirstPixel(list.Get(), next.nrDepth(), staging.Get(), DXGI_FORMAT_R32_FLOAT, 512);
    require(SUCCEEDED(list->Close()), "close fusion commands");
    ID3D12CommandList* lists[] = {list.Get()};
    ctx.directQueue()->ExecuteCommandLists(1, lists);
    const auto fence = ctx.fenceCompletedValue() + 1;
    require(SUCCEEDED(ctx.directQueue()->Signal(ctx.fence(), fence)) && ctx.waitForFenceValue(fence),
            "finish fusion and readback");
    next.submitted(0, ctx.fence(), fence);
    const D3D12_RANGE read{0, 516};
    void* mapped = nullptr;
    require(SUCCEEDED(staging->Map(0, &read, &mapped)), "map fusion output");
    const auto* result = static_cast<const uint8_t*>(mapped);
    std::array<uint16_t,2> motion;
    float depth = 0;
    std::memcpy(motion.data(), result, sizeof(motion));
    std::memcpy(&depth, result + 512, sizeof(depth));
    const D3D12_RANGE noWrite{0,0};
    staging->Unmap(0, &noWrite);
    require(motion == std::array<uint16_t,2>{0x3c00,0xbc00} &&
            std::abs(depth - 16384.f / 65535.f) < .0001f, "fused motion and depth contents");

    sender.send(makePackets(wire, 3, w, h, 2));
    received(*receiver, 3);
    std::this_thread::sleep_for(410ms);
    require(!next.select({11,3}, renderW, renderH, false, 1).depthValid, "expired UDP ring slot rejected by Input");
    std::cout << "PASS UDP Input graph swap, 400 ms freshness and D3D12 AuxFuse readback depth=" << depth << '\n';
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    try {
        if (argc == 3 && (std::wstring_view(argv[1]) == L"--ps5-vga3-fixture" ||
                          std::wstring_view(argv[1]) == L"--ps5-vga4-fixture")) {
            ps5Fixture(argv[2], std::wstring_view(argv[1]) == L"--ps5-vga4-fixture");
            return 0;
        }
        protocol();
        vga3Protocol();
        vga4Protocol();
        assemblyLimits();
        seqlockStress();
        registryOverlap();
        gpuIntegration();
        benchmark();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL aux UDP: " << error.what() << '\n';
        return 1;
    }
}
