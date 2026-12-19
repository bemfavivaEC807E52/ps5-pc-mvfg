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

constexpr size_t headerSize = 60, chunkSizeLegacy = 1140, chunkSizeV5 = 1400;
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

// hints adds the VGA5.6 plane of what each cell holds above its index.
Bytes makeLayers(const Bytes& cells, uint16_t w, uint16_t h, const aux::LumaFingerprint* fp,
                 std::span<const aux::SparseBgCell> sparse, bool compress = true, unsigned version = 3,
                 bool hints = false) {
    const auto primary = packPrimary(cells, w, h, compress, true);
    const bool v5 = version == 5;
    Bytes wire(8);
    putBe(wire, 0, uint16_t(1 | (fp ? 2 : 0) | (sparse.empty() ? 0 : 4) | (v5 ? 16 : 0) | (hints ? 0x80 : 0)));
    putBe(wire, 2, uint16_t(sparse.size()));
    putBe(wire, 4, uint32_t(primary.size()));
    if (fp) wire.insert(wire.end(), fp->begin(), fp->end());
    wire.insert(wire.end(), primary.begin(), primary.end());
    if (!sparse.empty()) {
        const size_t count = sparse.size();
        Bytes planes(count * (v5 ? 11 : 9) + (hints ? (count + 3) / 4 : 0));
        unsigned previous = 0;
        for (size_t i = 0; i < count; ++i) {
            const auto& cell = sparse[i];
            const unsigned index = cell.index & aux::sparseIndexMask;
            const unsigned delta = index - previous;
            if (hints) planes[count * 11 + i / 4] |= uint8_t((cell.index >> aux::sparseHintShift) << (2 * (i % 4)));
            size_t cursor = i;
            const auto put = [&](unsigned value) {
                planes[cursor] = uint8_t(value);
                cursor += count;
            };
            put(delta);
            put(delta >> 8);
            if (v5) put(delta >> 16);
            for (uint16_t value : {uint16_t(cell.x), uint16_t(cell.y), cell.depth}) {
                put(value);
                put(value >> 8);
            }
            put(cell.mask);
            if (v5) put(cell.mask >> 8);
            previous = index;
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
    // Oversize legacy grids must fail their version limit even with a large
    // enough render extent. Keep the original 320x180 for the old fixtures.
    const bool large = version == 5 || width > renderW || height > renderH;
    putBe(meta, 28, uint16_t(large ? 1984 : renderW));
    putBe(meta, 30, uint16_t(large ? 1116 : renderH));
    putBe(meta, 32, uint16_t(large ? 3840 : renderW));
    putBe(meta, 34, uint16_t(large ? 2160 : renderH));
    putBe(meta, 36, width);
    putBe(meta, 38, height);
    putBe(meta, 40, std::bit_cast<uint32_t>(.05f));
    putBe(meta, 44, std::bit_cast<uint32_t>(1.15f));
    putBe(meta, 48, uint32_t(wire.size()));
    const uint32_t crc = crc32(meta, wire);
    const size_t chunkSize = version == 5 ? chunkSizeV5 : chunkSizeLegacy;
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

void arrivalWait() {
    std::shared_ptr<aux::AuxUdpReceiver> receiver = listen();
    Sender sender(receiver->port());
    const Bytes cells(8*4*6,0);
    const auto packet = [&](uint32_t frame, uint32_t stream = 11) {
        return makePackets(cells,frame,8,4,1,stream);
    };
    require(!receiver->waitForFrame(11,1,0), "empty zero-budget wait");
    sender.send(packet(10));
    received(*receiver,10);
    const auto begin = aux::qpcUs();
    const bool ready = receiver->waitForFrame(11,10,3500);
    const auto fast = aux::qpcUs() - begin;
    require(ready && fast < 500 && receiver->waitForFrame(11,9,0) &&
            !receiver->waitForFrame(11,11,0), "published and zero-budget fast paths");

    // A stale auto-reset event must neither satisfy the wait nor start a
    // second timeout. Include the first thread-local timer creation here.
    constexpr unsigned budget = 3500;
    const auto start = aux::qpcUs();
    const bool unexpected = receiver->waitForFrame(11,11,budget);
    const auto elapsed = aux::qpcUs() - start;
    std::cout << "UDP wait fastUs=" << fast << " timeoutUs=" << elapsed << " budgetUs=" << budget << '\n';
    require(!unexpected && elapsed >= budget && elapsed <= budget+500, "high-res deadline within +500 us");

    const auto delayed = [&](uint32_t requested, uint32_t published, uint32_t stream, bool expected) {
        const auto data = packet(published,stream);
        std::atomic<bool> armed{false};
        std::atomic<uint64_t> at{0};
        std::thread publish([&] {
            armed.store(true);
            while (!at.load()) YieldProcessor();
            const auto due = at.load();
            while (aux::qpcUs() < due) YieldProcessor();
            sender.send(data);
        });
        while (!armed.load()) YieldProcessor();
        const auto t = aux::qpcUs();
        at.store(t+1500);
        const bool result = receiver->waitForFrame(11,requested,20000);
        const auto us = aux::qpcUs() - t;
        publish.join();
        std::cout << "UDP wait expected=" << requested << " published=" << stream << '/' << published
                  << " result=" << result << " elapsedUs=" << us << '\n';
        require(result == expected && us >= 1500 && us < 10000, "event wakes on target, newer frame or reset");
    };
    delayed(11,11,11,true);
    delayed(12,14,11,true);
    sender.send(packet(12));
    received(*receiver,12);
    require(receiver->hasReached(11,13), "out-of-order completion cannot regress latestPublished");
    delayed(15,1,12,false);
    require(receiver->hasReached(11,14) && receiver->hasReached(12,1) && !receiver->hasReached(11,15),
            "stream switch preserves exact slot hits but not cross-stream progress");
    std::cout << "PASS UDP event wait fast path, timeout, exact/newer publication and stream switch\n";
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

void verifyLayers(const aux::AuxUdpReceiver& receiver, uint32_t frame, const Bytes& expected,
                const aux::LumaFingerprint* fp, std::span<const aux::SparseBgCell> sparse) {
    const auto s = received(receiver, frame);
    const auto index = frame % aux::slots;
    require(bool(s.entry.flags & aux::FLAG_HAS_LUMA_FP) == bool(fp) &&
            bool(s.entry.flags & aux::FLAG_HAS_SPARSE_BG) == !sparse.empty() &&
            s.sparseCount == sparse.size() && (!fp || *fp == s.lumaFp), "fingerprint and sparse metadata");
    Bytes cells(expected.size());
    require(receiver.copy(index, s, cells) && cells == expected, "ZigZag grid parity");
    if (!sparse.empty()) {
        std::vector<aux::SparseBgCell> copied(sparse.size());
        require(receiver.copySparse(index, s, copied) &&
                !std::memcmp(copied.data(), sparse.data(), sparse.size_bytes()), "sparse planar parity");
    }
}

void vga3Protocol() {
    auto receiver = listen();
    Sender sender(receiver->port());
    constexpr uint16_t w = aux::legacyMaxGridW, h = aux::legacyMaxGridH;
    Bytes exhaustive(aux::legacyMaxPayload);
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
    const auto allDeltas = makeLayers(exhaustive, w, h, nullptr, {});
    sender.send(makePackets(allDeltas, 1, w, h, 3));
    verifyLayers(*receiver, 1, exhaustive, nullptr, {});
    std::cout << "PASS VGA3 ZigZag all 65536 wrapped numeric deltas\n";

    aux::LumaFingerprint fp;
    for (unsigned i = 0; i < fp.size(); ++i) fp[i] = uint8_t(i * 31);
    const Bytes primary(aux::legacyMaxPayload, 47);
    std::vector<aux::SparseBgCell> sparse(aux::legacyMaxSparse);
    for (unsigned i = 0; i < sparse.size(); ++i)
        sparse[i] = {i * 13, int16_t(i - 2048u), int16_t(8000 - int(i)), uint16_t(i * 11),
                     uint8_t(i & 15)};
    uint32_t frame = 2;
    for (unsigned count : {0u, 1u, 512u, aux::legacyMaxSparse}) {
        const auto layer = std::span(sparse).first(count);
        const auto flags = uint8_t(aux::FLAG_HAS_LUMA_FP | (count ? aux::FLAG_HAS_SPARSE_BG : 0));
        sender.send(makePackets(makeLayers(primary, w, h, &fp, layer), frame, w, h, 3, 11, flags));
        verifyLayers(*receiver, frame++, primary, &fp, layer);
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
    const auto valid = makeLayers(primary, w, h, &fp, std::span(sparse).first(3), false);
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
            !std::memcmp(words.data(), mask.data(), mask.size()), "exact UI word parity");
    require(!receiver.copyUiMask((slot + 1) % aux::slots, s, words) &&
            !receiver.copyUiMask(slot, s, std::span(words).first(words.size() - 1)), "UI slot and size checks");
}

void vga4Protocol() {
    static_assert(sizeof(aux::Entry) == 64 && aux::FLAG_HAS_UI_MASK == 0x10 && aux::uiRawBytes == 129600);
    auto receiver = listen();
    Sender sender(receiver->port());
    constexpr uint16_t w = aux::legacyMaxGridW, h = aux::legacyMaxGridH;
    constexpr uint8_t extras = aux::FLAG_HAS_LUMA_FP | aux::FLAG_HAS_SPARSE_BG | aux::FLAG_HAS_UI_MASK;
    Bytes primary(aux::legacyMaxPayload), mask(aux::uiRawBytes);
    aux::LumaFingerprint fp{};
    std::vector<aux::SparseBgCell> sparse(aux::legacyMaxSparse);
    for (size_t i = 0; i < primary.size(); ++i) primary[i] = uint8_t(i * 157 + i / 13);
    for (size_t i = 0; i < fp.size(); ++i) fp[i] = uint8_t(i);
    for (unsigned i = 0; i < sparse.size(); ++i)
        sparse[i] = {i * 11, int16_t(i), int16_t(-int(i)), uint16_t(i * 5), uint8_t(i & 15)};
    for (size_t i = 0; i < mask.size(); ++i) mask[i] = uint8_t(0xe4 + i * 73 + i / 11);
    auto full = makeLayers(primary, w, h, &fp, sparse, false);
    appendUiMask(full, mask, false);
    auto packets = makePackets(full, 1, w, h, 4, 11, extras);
    require(full.size() == 512288 && packets.size() == 450, "VGA4 maximum raw layout");
    std::reverse(packets.begin(), packets.end());
    sender.send(packets);
    verifyLayers(*receiver, 1, primary, &fp, sparse);
    verifyUiMask(*receiver, received(*receiver, 1), mask);
    std::cout << "PASS VGA4 raw bytes=" << full.size() << " reverse fragments=" << packets.size()
              << " UI words=" << aux::uiWords << " Entry=" << sizeof(aux::Entry) << '\n';

    // Use a single datagram for each negative case, so reject counters cannot
    // be advanced by a trailing fragment from an earlier case.
    constexpr uint16_t sw = 32, sh = 8;
    const Bytes cells(sw * sh * 6, 0x55);
    const auto noMask = makeLayers(cells, sw, sh, nullptr, {});
    auto compressed = noMask;
    std::fill(mask.begin(), mask.end(), uint8_t{0});
    mask.front() = 0xe4; // classes 0,1,2,3, LSB first
    mask.back() = 0xc0;
    appendUiMask(compressed, mask, true);
    const size_t ui = noMask.size();
    require(compressed.size() < chunkSizeLegacy && compressed.size() > ui + 19, "VGA4 compressed UI fixture");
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
        if (version >= 3) verifyLayers(*receiver, frame, cells, nullptr, {});
    }
    std::cout << "PASS VGA4 LZ4 UI bytes=" << compressed.size() - ui - 16
              << " mask cleared on VGA4/VGA3/VGA2/VGA1 slot reuse\n";

    const auto good = publish(compressed, 4, aux::FLAG_HAS_UI_MASK);
    // A slot is visible before its producer finishes waking waiters and
    // accounting for the frame. Establish the exact valid-frame count first.
    constexpr uint64_t completed = 1 + 2 * 4 + 1;
    require(await([&] { return receiver->stats().completedFrames == completed; }),
            "all ten valid VGA4 compatibility frames accounted for");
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

void vga5Protocol() {
    static_assert(aux::legacyMaxGridW == 320 && aux::legacyMaxGridH == 180 && aux::legacyMaxSparse == 4096 &&
                  aux::legacyMaxPayload == 345600 && aux::slotBytes == 345664);
    static_assert(aux::maxGridW == 640 && aux::maxGridH == 360 && aux::maxSparse == 32768 &&
                  aux::FLAG_SPARSE_MASK16 == 0x20 && aux::FLAG_SPARSE_TRUNCATED == 0x40);
    auto receiver = listen();
    Sender sender(receiver->port());
    constexpr uint16_t w = aux::maxGridW, h = aux::maxGridH;
    constexpr uint8_t flags = aux::FLAG_HAS_LUMA_FP | aux::FLAG_HAS_SPARSE_BG |
                              aux::FLAG_HAS_UI_MASK | aux::FLAG_SPARSE_MASK16;
    Bytes primary(aux::maxPayload), mask(aux::uiRawBytes);
    aux::LumaFingerprint fp{};
    std::vector<aux::SparseBgCell> sparse(aux::maxSparse);
    for (size_t i = 0; i < primary.size(); ++i) primary[i] = uint8_t(i * 53 + i / 17);
    for (size_t i = 0; i < fp.size(); ++i) fp[i] = uint8_t(i * 43);
    for (size_t i = 0; i < mask.size(); ++i) mask[i] = uint8_t(i * 73 + 0xe4);
    // Test a legal zero first delta, followed by a delta needing all three
    // bytes. Every depth bit is exercised independently, including bit 15.
    for (unsigned i = 1; i < sparse.size(); ++i)
        sparse[i] = {189999 + i, int16_t(-int(i)), int16_t(i), uint16_t(i * 11), uint16_t(1u << (i % 16))};
    sparse.back().index = w*h - 1;
    sparse.back().mask = 0xa55a;
    auto full = makeLayers(primary, w, h, &fp, sparse, false, 5);
    appendUiMask(full, mask, false);
    auto parts = makePackets(full, 1, w, h, 5, 11, flags);
    require(full.size() == 1872720 && parts.size() == 1338 &&
            parts.front().size() == headerSize + 1400 && parts.back().size() == headerSize + 920,
            "VGA5 maximum raw layout, 12 strips and 1400-byte chunks");
    std::reverse(parts.begin(), parts.end());
    sender.send(parts);
    const auto first = received(*receiver, 1);
    require(first.entry.flags == flags && first.entry.gridW == w && first.entry.gridH == h &&
            first.entry.renderW == 1984 && first.entry.renderH == 1116 && first.entry.displayW == 3840 &&
            first.entry.displayH == 2160 && first.entry.bytes == primary.size(), "VGA5 full grid metadata");
    verifyLayers(*receiver, 1, primary, &fp, sparse);
    verifyUiMask(*receiver, first, mask);
    std::cout << "PASS VGA5 640x360 raw bytes=" << full.size() << " reverse fragments=" << parts.size()
              << " chunk=1400 delta=190000 maskBits=16 sparse=" << sparse.size() << " UI words=" << aux::uiWords << '\n';

    // Exercise all three compressed layer types and the truncation flag on
    // the same slot. Neither old sparse entries nor the UI may survive reuse.
    uint32_t frame = 1 + aux::slots;
    std::fill(primary.begin(), primary.end(), uint8_t{0});
    std::fill(mask.begin(), mask.end(), uint8_t{0xaa});
    auto compressed = makeLayers(primary, w, h, &fp, sparse, true, 5);
    compressed[1] |= 0x20;
    appendUiMask(compressed, mask, true);
    const auto truncated = uint8_t(flags | aux::FLAG_SPARSE_TRUNCATED);
    sender.send(makePackets(compressed, frame, w, h, 5, 11, truncated));
    const auto second = received(*receiver, frame);
    require(second.entry.flags == truncated && !receiver->copySparse(1, first, sparse), "VGA5 truncation and stale slot");
    verifyLayers(*receiver, frame, primary, &fp, sparse);
    verifyUiMask(*receiver, second, mask);
    for (unsigned version : {5u,4u}) {
        constexpr uint16_t sw = 32, sh = 8;
        const Bytes cells(sw * sh * 6, 23);
        const auto wire = makeLayers(cells, sw, sh, nullptr, {}, true, version);
        const auto onlyPrimary = uint8_t(version == 5 ? aux::FLAG_SPARSE_MASK16 : 0);
        frame += aux::slots;
        sender.send(makePackets(wire, frame, sw, sh, version, 11, onlyPrimary));
        const auto s = received(*receiver, frame);
        require(s.entry.flags == onlyPrimary && !s.sparseCount && !s.hasUiMask, "VGA5/VGA4 optional layers reset");
        verifyLayers(*receiver, frame, cells, nullptr, {});
    }
    require(await([&] { return receiver->stats().completedFrames == 4; }),
            "VGA5 completion counters caught up to the last published slot");
    const auto stats = receiver->stats();
    require(stats.completedFrames == 4 && !stats.badCrc && !stats.droppedFragments && !stats.decodeErrors &&
            !stats.expired && !stats.overflow, "all valid VGA5 packets accepted");
    std::cout << "PASS VGA5 compressed bytes=" << compressed.size()
              << " truncation, layer reset and VGA4 downgrade, badCrc=0 droppedFragments=0 decodeErrors=0\n";
}

void vga5Rejections() {
    auto receiver = listen();
    Sender sender(receiver->port());
    constexpr uint16_t w = 16, h = 4;
    constexpr uint8_t flags = aux::FLAG_SPARSE_MASK16 | aux::FLAG_HAS_SPARSE_BG;
    const Bytes cells(w*h*6);
    const std::array<aux::SparseBgCell,2> sparse{{{0,-7,9,1234,0x8001},{w*h-1,9,-7,4321,0x0070}}};
    const auto good = makeLayers(cells, w, h, nullptr, sparse, false, 5);
    uint32_t frame = 1;
    sender.send(makePackets(good, frame, w, h, 5, 11, flags));
    verifyLayers(*receiver, frame, cells, nullptr, sparse);

    // Each replacement targets the same slot and carries a correct outer
    // CRC. A failed decode must preserve the last valid frame.
    const auto rejectPacket = [&](const auto& packet, const char* reason) {
        const auto before = receiver->stats();
        sender.send(packet);
        require(await([&] {
            const auto after = receiver->stats();
            return after.decodeErrors > before.decodeErrors || after.droppedFragments > before.droppedFragments;
        }) && receiver->stats().completedFrames == 1, reason);
    };
    const auto reject = [&](const Bytes& wire, unsigned version, uint16_t gw, uint16_t gh, uint8_t bits,
                            const char* reason) {
        frame += aux::slots;
        const auto packets = makePackets(wire, frame, gw, gh, version, 11, bits);
        require(packets.size() == 1, "single-packet rejection fixture");
        rejectPacket(packets.front(), reason);
    };
    reject(good, 5, w, h, aux::FLAG_HAS_SPARSE_BG, "VGA5 missing mandatory mask flag");
    reject(good, 5, w, h, flags | aux::FLAG_HAS_FRAME_EXT, "VGA5 frame-extension flag without a block");
    reject(good, 5, w, h, flags | aux::FLAG_SPARSE_TRUNCATED, "VGA5 missing inner truncation flag");
    reject(good, 4, w, h, flags, "VGA4 mask16 flag");
    for (const unsigned mismatch : {4u,16u,32u}) {
        auto bad = good;
        bad[1] ^= uint8_t(mismatch);
        reject(bad, 5, w, h, flags, "VGA5 inconsistent section flags");
    }
    const size_t block = good.size() - (8 + 11*sparse.size());
    const size_t data = block + 8;
    auto bad = good;
    bad[data+1] = 0;
    reject(bad, 5, w, h, flags, "VGA5 duplicate index");
    bad = good;
    bad[data+2*sparse.size()+1] = 1;
    reject(bad, 5, w, h, flags, "VGA5 cumulative index out of range");
    bad = good;
    bad[data+9*sparse.size()] = bad[data+10*sparse.size()] = 0xff;
    reject(bad, 5, w, h, flags, "VGA5 non-sparse sentinel in sparse section");
    bad = good;
    putBe(bad, block, uint32_t(9*sparse.size()));
    reject(bad, 5, w, h, flags, "VGA5 legacy sparse byte count");
    bad = good;
    putBe(bad, block+4, uint32_t(3));
    bad.resize(data);
    bad.insert(bad.end(), {0,0,0});
    reject(bad, 5, w, h, flags, "VGA5 invalid sparse LZ4 offset");
    bad = good;
    bad.pop_back();
    reject(bad, 5, w, h, flags, "VGA5 incomplete sparse data");

    // A 1216-byte payload fits one VGA5 datagram but needs two on VGA4.
    // Frame each using the other version's chunk size, retaining a valid CRC.
    const Bytes wideCells(40*5*6);
    const auto single = makeLayers(wideCells, 40, 5, nullptr, {}, false, 5);
    frame += aux::slots;
    auto split = makePackets(single, frame, 40, 5, 5, 11, aux::FLAG_SPARSE_MASK16).front();
    split.resize(headerSize + chunkSizeLegacy);
    putBe(split, 58, uint16_t(2));
    rejectPacket(split, "VGA5 legacy 1140-byte chunk");
    const auto dual = makeLayers(wideCells, 40, 5, nullptr, {}, false);
    frame += aux::slots;
    auto merged = makePackets(dual, frame, 40, 5, 4).front();
    merged.insert(merged.end(), dual.begin() + chunkSizeLegacy, dual.end());
    putBe(merged, 58, uint16_t(1));
    rejectPacket(merged, "VGA4 chunk exceeds 1140 bytes");

    // Valid compressed payloads that exceed exactly one version-specific
    // limit. A larger render extent keeps the render-grid check independent.
    for (const unsigned version : {4u,5u}) {
        const bool v5 = version == 5;
        const auto mode = uint8_t(v5 ? aux::FLAG_SPARSE_MASK16 : 0);
        const uint16_t wide = uint16_t(v5 ? 641 : 321), tall = uint16_t(v5 ? 361 : 181);
        reject(makeLayers(Bytes(wide*6), wide, 1, nullptr, {}, true, version),
               version, wide, 1, mode, "grid width limit");
        reject(makeLayers(Bytes(tall*6), 1, tall, nullptr, {}, true, version),
               version, 1, tall, mode, "grid height limit");
        // One cell more than the map holds, in a grid with room for it.
        // That many VGA5 cells need more than one datagram.
        std::vector<aux::SparseBgCell> extra((v5 ? aux::maxSparse : aux::legacyMaxSparse) + 1);
        for (unsigned i = 0; i < extra.size(); ++i) extra[i].index = i;
        const uint16_t columns = uint16_t(v5 ? 256 : 128), lines = uint16_t(v5 ? 129 : 128);
        frame += aux::slots;
        rejectPacket(makePackets(makeLayers(Bytes(columns*lines*6), columns, lines, nullptr, extra, true, version),
                                 frame, columns, lines, version, 11, uint8_t(mode | aux::FLAG_HAS_SPARSE_BG)),
                     "sparse count limit");
    }
    verifyLayers(*receiver, 1, cells, nullptr, sparse);
    std::cout << "PASS VGA5 malformed and VGA4/VGA5 cap rejections=" << (frame-1)/aux::slots
              << " legacy=320x180/4096 VGA5=640x360/32768 prior slot intact\n";
}

Bytes loadFixture(const std::filesystem::path& file) {
    std::ifstream stream(file, std::ios::binary | std::ios::ate);
    const auto end = stream.tellg();
    require(end > 0 && end <= 1'660'000, "invalid PS5 encoder fixture size");
    Bytes data(static_cast<size_t>(end));
    stream.seekg(0);
    require(bool(stream.read(reinterpret_cast<char*>(data.data()), std::streamsize(data.size()))), "read PS5 encoder fixture");
    return data;
}

// The VGA5.4 block closes the payload: jitter, source, reserved, then any
// later fields, then its own length and version.
void appendFrameExt(Bytes& wire, int16_t x, int16_t y, uint8_t source, uint8_t bytes = aux::frameExtBytes,
                    uint8_t version = 1, uint8_t reserved = 0) {
    wire[1] |= 0x40;
    const size_t pos = wire.size();
    wire.resize(pos + std::max<size_t>(bytes, 8), 0xee);
    putBe(wire, pos, uint16_t(x));
    putBe(wire, pos + 2, uint16_t(y));
    wire[pos + 4] = source;
    wire[pos + 5] = reserved;
    wire[wire.size() - 2] = bytes;
    wire[wire.size() - 1] = version;
}

void vga54Protocol() {
    static_assert(aux::FLAG_HAS_FRAME_EXT == 0x80 && aux::frameExtBytes == 8 && aux::maxFrameExtBytes == 64 &&
                  sizeof(aux::Entry) == 64 && aux::slotBytes == 345664);
    auto receiver = listen();
    Sender sender(receiver->port());
    constexpr uint16_t w = 16, h = 4;
    constexpr uint8_t base = aux::FLAG_SPARSE_MASK16 | aux::FLAG_HAS_SPARSE_BG;
    constexpr uint8_t flags = base | aux::FLAG_HAS_FRAME_EXT;
    const Bytes cells(w*h*6, 7);
    const std::array<aux::SparseBgCell,2> sparse{{{0,-7,9,1234,0x8001},{w*h-1,9,-7,4321,0x0070}}};
    const auto legacy = makeLayers(cells, w, h, nullptr, sparse, false, 5);
    const auto extended = [&](int16_t x, int16_t y, uint8_t source, uint8_t bytes = aux::frameExtBytes,
                              uint8_t version = 1, uint8_t reserved = 0) {
        auto wire = legacy;
        appendFrameExt(wire, x, y, source, bytes, version, reserved);
        return wire;
    };
    uint32_t frame = 1;
    uint64_t completed = 0;
    const auto accept = [&](const Bytes& wire, uint8_t bits, uint8_t entryFlags) {
        sender.send(makePackets(wire, frame, w, h, 5, 11, bits));
        const auto s = received(*receiver, frame);
        // The mailbox entry never sees the wire-only bit.
        require(s.entry.flags == entryFlags && !(s.entry.flags & aux::FLAG_HAS_FRAME_EXT) && !s.entry.reserved,
                "VGA5.4 entry keeps the pre-5.4 flag set");
        ++completed;
        return s;
    };

    // Both signs and the end of the Q14 range.
    auto s = accept(extended(-4915, 16384, 2), flags, base);
    require(s.jitter && s.jitter.source == 2 && s.jitter.x == -4915.f/16384.f && s.jitter.y == 1.f &&
            receiver->stats().frameExt == 1, "VGA5.4 PSSR jitter");
    verifyLayers(*receiver, frame, cells, nullptr, sparse);

    // A frame without the block clears the reused slot.
    frame += aux::slots;
    s = accept(legacy, base, base);
    require(!s.jitter && s.jitter.x == 0 && s.jitter.y == 0 && receiver->stats().frameExt == 1,
            "VGA5.3 frame has no jitter");
    verifyLayers(*receiver, frame, cells, nullptr, sparse);

    // Behind a UI block, and on a frame with only the primary layer.
    Bytes mask(aux::uiRawBytes);
    for (size_t i = 0; i < mask.size(); ++i) mask[i] = uint8_t(i * 29 + 3);
    auto ui = legacy;
    appendUiMask(ui, mask, true);
    appendFrameExt(ui, 5120, -16384, 1);
    frame += aux::slots;
    s = accept(ui, uint8_t(flags | aux::FLAG_HAS_UI_MASK), uint8_t(base | aux::FLAG_HAS_UI_MASK));
    require(s.jitter.source == 1 && s.jitter.x == .3125f && s.jitter.y == -1.f && s.hasUiMask, "VGA5.4 fallback jitter after UI");
    verifyLayers(*receiver, frame, cells, nullptr, sparse);
    verifyUiMask(*receiver, s, mask);
    auto primary = makeLayers(cells, w, h, nullptr, {}, true, 5);
    appendFrameExt(primary, 0, 0, 1);
    frame += aux::slots;
    s = accept(primary, uint8_t(aux::FLAG_SPARSE_MASK16 | aux::FLAG_HAS_FRAME_EXT), uint8_t(aux::FLAG_SPARSE_MASK16));
    require(s.jitter && s.jitter.x == 0 && s.jitter.y == 0 && !s.sparseCount, "VGA5.4 zero jitter is still a jitter");

    // A later version may add fields between the first six bytes and the trailer.
    frame += aux::slots;
    s = accept(extended(-1, 1, 2, 16, 2), flags, base);
    require(s.jitter.source == 2 && s.jitter.x == -1.f/16384.f && s.jitter.y == 1.f/16384.f &&
            receiver->stats().frameExt == 4, "VGA5.4 longer block keeps its first fields");
    verifyLayers(*receiver, frame, cells, nullptr, sparse);

    const auto reject = [&](const Bytes& wire, unsigned version, uint8_t bits, const char* reason) {
        frame += aux::slots;
        const auto packets = makePackets(wire, frame, w, h, version, 11, bits);
        require(packets.size() == 1, "single-packet rejection fixture");
        const auto before = receiver->stats();
        sender.send(packets.front());
        require(await([&] {
            const auto after = receiver->stats();
            return after.decodeErrors > before.decodeErrors || after.droppedFragments > before.droppedFragments;
        }) && receiver->stats().completedFrames == completed, reason);
    };
    reject(extended(1, 1, 1, 8, 0), 5, flags, "VGA5.4 version zero");
    reject(extended(1, 1, 1, 7), 5, flags, "VGA5.4 block shorter than its fixed fields");
    reject(extended(1, 1, 1, 65), 5, flags, "VGA5.4 block above the size limit");
    reject(extended(1, 1, 0), 5, flags, "VGA5.4 unknown jitter source 0");
    reject(extended(1, 1, 3), 5, flags, "VGA5.4 unknown jitter source 3");
    reject(extended(1, 1, 1, 8, 1, 1), 5, flags, "VGA5.4 reserved byte");
    reject(extended(16385, 0, 1), 5, flags, "VGA5.4 jitter above one pixel");
    reject(extended(0, -16385, 1), 5, flags, "VGA5.4 jitter below minus one pixel");
    reject(legacy, 5, flags, "VGA5.4 flag without section bit or block");
    auto bare = legacy;
    bare[1] |= 0x40;
    reject(bare, 5, flags, "VGA5.4 section bit without a block");
    reject(extended(1, 1, 1), 5, base, "VGA5.4 block without the header flag");
    auto silent = extended(1, 1, 1);
    silent[1] &= uint8_t(~0x40);
    reject(silent, 5, base, "VGA5 trailing bytes");
    reject(silent, 5, flags, "VGA5.4 block without the section bit");
    // The block may not swallow the layers in front of it.
    auto tiny = makeLayers(cells, w, h, nullptr, {}, true, 5);
    appendFrameExt(tiny, 1, 1, 1, 64);
    tiny.resize(tiny.size() - 56);
    tiny[tiny.size() - 2] = uint8_t(tiny.size() - 7);
    tiny[tiny.size() - 1] = 1;
    reject(tiny, 5, uint8_t(aux::FLAG_SPARSE_MASK16 | aux::FLAG_HAS_FRAME_EXT), "VGA5.4 block overlapping the layer header");
    for (unsigned version : {4u,3u}) {
        auto old = makeLayers(cells, w, h, nullptr, {}, true, version);
        appendFrameExt(old, 1, 1, 1);
        reject(old, version, uint8_t(aux::FLAG_HAS_FRAME_EXT), "frame extension on a legacy version");
    }
    const auto stats = receiver->stats();
    require(stats.completedFrames == completed && stats.frameExt == 4 && !stats.badCrc, "VGA5.4 counters");
    std::cout << "PASS VGA5.4 frame extension accepted=" << completed << " frameExt=" << stats.frameExt
              << " rejected=16 entryFlagsUnchanged=1\n";
}

// VGA5.5: version 2 of the block adds the floor of a truncated sparse map
// after the six bytes of VGA5.4.
void vga55Protocol() {
    static_assert(aux::frameExt55Bytes == 10 && aux::sparseFloorUnbounded == 0xffff && aux::maxSparse == 32768);
    auto receiver = listen();
    Sender sender(receiver->port());
    constexpr uint16_t w = 16, h = 4;
    constexpr uint8_t base = aux::FLAG_SPARSE_MASK16 | aux::FLAG_HAS_SPARSE_BG;
    constexpr uint8_t cut = base | aux::FLAG_SPARSE_TRUNCATED;
    const Bytes cells(w*h*6, 7);
    const std::array<aux::SparseBgCell,2> sparse{{{0,-7,9,1234,0x8001},{w*h-1,9,-7,4321,0x0070}}};
    const auto layers = [&](bool truncated) {
        auto wire = makeLayers(cells, w, h, nullptr, sparse, false, 5);
        if (truncated) wire[1] |= 0x20;
        return wire;
    };
    const auto extended = [&](bool truncated, uint16_t floor, uint8_t bytes = aux::frameExt55Bytes,
                              uint8_t version = 2) {
        auto wire = layers(truncated);
        appendFrameExt(wire, 1234, -4321, 2, bytes, version);
        if (bytes >= aux::frameExt55Bytes) putBe(wire, wire.size() - bytes + 6, floor);
        return wire;
    };
    // Every frame lands in the same slot, so nothing may survive from the last.
    uint32_t frame = 1;
    uint64_t completed = 0;
    const auto accept = [&](const Bytes& wire, uint8_t entryFlags, bool block = true) {
        sender.send(makePackets(wire, frame, w, h, 5, 11,
                                uint8_t(entryFlags | (block ? aux::FLAG_HAS_FRAME_EXT : 0))));
        const auto s = received(*receiver, frame);
        require(s.entry.flags == entryFlags && s.sparseCount == sparse.size() && bool(s.jitter) == block,
                "VGA5.5 entry flags, sparse count and jitter");
        ++completed;
        frame += aux::slots;
        return s;
    };
    auto s = accept(extended(true, 17), cut);
    require(s.sparseFloor == 17 && s.jitter.source == 2 && s.jitter.x == 1234.f/16384.f &&
            s.jitter.y == -4321.f/16384.f, "VGA5.5 floor of a truncated map");
    require(accept(extended(true, 0, aux::frameExtBytes, 1), cut).sparseFloor == 0, "VGA5.4 block states no floor");
    require(accept(extended(true, aux::sparseFloorUnbounded), cut).sparseFloor == aux::sparseFloorUnbounded,
            "VGA5.5 map that promises nothing");
    require(accept(layers(true), cut, false).sparseFloor == 0, "VGA5.3 frame states no floor");
    require(accept(extended(false, 0), base).sparseFloor == 0, "VGA5.5 complete map");
    // A later version keeps the first eight bytes.
    require(accept(extended(true, 4660, 16, 3), cut).sparseFloor == 4660, "VGA5.5 longer block keeps its floor");

    const auto reject = [&](const Bytes& wire, const char* reason) {
        const auto packets = makePackets(wire, frame, w, h, 5, 11, uint8_t(cut | aux::FLAG_HAS_FRAME_EXT));
        frame += aux::slots;
        require(packets.size() == 1, "single-packet rejection fixture");
        const auto before = receiver->stats();
        sender.send(packets.front());
        require(await([&] {
            const auto after = receiver->stats();
            return after.decodeErrors > before.decodeErrors || after.droppedFragments > before.droppedFragments;
        }) && receiver->stats().completedFrames == completed, reason);
    };
    reject(extended(true, 0, 8, 2), "VGA5.5 version without its floor");
    reject(extended(true, 0, 9, 2), "VGA5.5 block one byte short");
    reject(extended(true, 0, 9, 3), "later version one byte short of the floor");
    const auto stats = receiver->stats();
    require(stats.completedFrames == completed && stats.frameExt == 5 && !stats.badCrc, "VGA5.5 counters");
    std::cout << "PASS VGA5.5 sparse floor accepted=" << completed << " frameExt=" << stats.frameExt
              << " rejected=3 floors=17,0,65535,0,0,4660\n";
}

void vga58Protocol() {
    auto receiver = listen();
    Sender sender(receiver->port());
    constexpr uint16_t w = 16, h = 4;
    constexpr uint8_t base = aux::FLAG_SPARSE_MASK16 | aux::FLAG_HAS_SPARSE_BG | aux::FLAG_HAS_FRAME_EXT;
    const Bytes cells(w*h*6, 7);
    const std::array<aux::SparseBgCell,2> sparse{{{0,-7,9,1234,0x8001},{w*h-1,9,-7,0,0x0070}}};
    uint32_t frame = 1;
    const auto send = [&](uint8_t flag, uint16_t floor, bool truncated, bool valid, uint8_t version = 2) {
        auto wire = makeLayers(cells, w, h, nullptr, sparse, false, 5);
        if (truncated) wire[1] |= 0x20;
        appendFrameExt(wire, 0, 0, 2, 10, version, flag);
        putBe(wire, wire.size()-4, floor);
        const auto before = receiver->stats();
        sender.send(makePackets(wire, frame, w, h, 5, 11, uint8_t(base | (truncated ? aux::FLAG_SPARSE_TRUNCATED : 0))));
        if (valid) {
            const auto s = received(*receiver, frame);
            require(s.sparseFloor == floor && s.frameExtFlags == flag && s.jitter.source == 2 &&
                    s.sparseCount == 2, "VGA5.8 byte 5 and floor survive same-slot reuse");
        } else {
            require(await([&] { return receiver->stats().decodeErrors > before.decodeErrors; }) &&
                    receiver->stats().completedFrames == before.completedFrames, "invalid VGA5.8 flag rejected");
        }
        frame += aux::slots;
    };
    send(1,785,true,true);
    send(0,17,true,true);
    send(1,65535,true,true);
    send(0,0,false,true);
    send(1,0,true,false);
    send(1,17,false,false);
    send(3,17,true,false);
    send(1,17,true,false,1);
    std::cout << "PASS VGA5.8 sky-only FrameExt accepted=4 rejected=4 same-slot reset exact\n";
}

void ps5Vga58Fixture(const std::filesystem::path& dir) {
    auto receiver = listen();
    Sender sender(receiver->port());
    const auto wire = loadFixture(dir / "vga58-payload.bin");
    constexpr uint8_t flags = aux::FLAG_HAS_LUMA_FP | aux::FLAG_HAS_SPARSE_BG | aux::FLAG_SPARSE_MASK16 |
                              aux::FLAG_SPARSE_TRUNCATED | aux::FLAG_HAS_FRAME_EXT;
    sender.send(makePackets(wire, 1, 480, 270, 5, 11, flags));
    const auto s = received(*receiver, 1);
    std::vector<aux::SparseBgCell> copied(16384);
    require(s.frameExtFlags == aux::frameExtFlagSkyOnlyTrunc && s.sparseFloor == 785 && s.jitter.source == 2 &&
            s.sparseCount == copied.size() && receiver->copySparse(1, s, copied), "PS5 VGA5.8 floor, flag and map");
    unsigned solid = 0;
    for (const auto& cell : copied) solid += cell.depth != 0;
    require(solid == 4096, "PS5 VGA5.8 low rank non-sky entries");
    std::cout << "PASS exact PS5 encoder -> loopback PC decoder VGA5.8 bytes=" << wire.size()
              << " sparse=16384 solid=4096 floor=785 ext=1\n";
}

// VGA5.6: bit 7 of the section mask ends the sparse block with two bits for
// each cell, and the receiver keeps them above the cell's index.
void vga56Protocol() {
    static_assert(aux::sectionSparseHints == 0x80 && aux::sparseHintShift == 30 && aux::sparseHintBytes(5) == 2 &&
                  aux::sparseIndexMask == 0x3fffffffu && sizeof(aux::SparseBgCell) == 12 && sizeof(aux::Entry) == 64);
    auto receiver = listen();
    Sender sender(receiver->port());
    constexpr uint16_t w = 16, h = 4;
    constexpr uint8_t base = aux::FLAG_SPARSE_MASK16 | aux::FLAG_HAS_SPARSE_BG;
    const Bytes cells(w*h*6, 7);
    // Every hint, and a last byte that holds one cell.
    const auto at = [](uint32_t index, uint32_t hint) { return index | (hint << aux::sparseHintShift); };
    const std::array<aux::SparseBgCell,5> sparse{{{at(0,3),-7,9,1234,0x8001},{at(9,2),1,-2,77,0x0001},
        {at(17,1),-3,4,88,0x7ffe},{at(30,0),5,-6,99,0x0000},{at(w*h-1,3),9,-7,4321,0x0070}}};
    auto bare = sparse;
    for (auto& cell : bare) cell.index &= aux::sparseIndexMask;
    uint32_t frame = 1;
    uint64_t completed = 0;
    const auto accept = [&](const Bytes& wire, uint8_t bits, std::span<const aux::SparseBgCell> expected) {
        sender.send(makePackets(wire, frame, w, h, 5, 11, bits));
        verifyLayers(*receiver, frame, cells, nullptr, expected);
        const auto s = received(*receiver, frame);
        require(s.entry.flags == (bits & ~aux::FLAG_HAS_FRAME_EXT) && !s.entry.reserved, "VGA5.6 entry flags");
        ++completed;
        frame += aux::slots;
        return s;
    };
    for (const bool compress : {false, true}) {
        const auto wire = makeLayers(cells, w, h, nullptr, sparse, compress, 5, true);
        require(wire[1] == 0x95 && wire[0] == 0, "VGA5.6 section mask");
        accept(wire, base, sparse);
    }
    // Every frame lands in the same slot: a frame without the plane has no hints.
    accept(makeLayers(cells, w, h, nullptr, sparse, false, 5), base, bare);
    // A plane of zeros states nothing.
    accept(makeLayers(cells, w, h, nullptr, bare, false, 5, true), base, bare);
    // A truncated map with the VGA5.5 block, and the same behind a UI mask.
    constexpr uint8_t cut = base | aux::FLAG_SPARSE_TRUNCATED | aux::FLAG_HAS_FRAME_EXT;
    auto truncated = makeLayers(cells, w, h, nullptr, sparse, true, 5, true);
    truncated[1] |= 0x20;
    auto withUi = truncated;
    appendFrameExt(truncated, 1234, -4321, 2, aux::frameExt55Bytes, 2);
    putBe(truncated, truncated.size() - aux::frameExt55Bytes + 6, uint16_t(37));
    auto s = accept(truncated, cut, sparse);
    require(truncated[1] == 0xf5 && s.sparseFloor == 37 && s.jitter.source == 2 && s.jitter.x == 1234.f/16384.f &&
            s.jitter.y == -4321.f/16384.f, "VGA5.6 floor and jitter behind the hints");
    Bytes mask(aux::uiRawBytes);
    for (size_t i = 0; i < mask.size(); ++i) mask[i] = uint8_t(i * 29 + 3);
    appendUiMask(withUi, mask, true);
    appendFrameExt(withUi, -1, 1, 1, aux::frameExt55Bytes, 2);
    putBe(withUi, withUi.size() - aux::frameExt55Bytes + 6, uint16_t(aux::sparseFloorUnbounded));
    s = accept(withUi, uint8_t(cut | aux::FLAG_HAS_UI_MASK), sparse);
    require(s.hasUiMask && s.sparseFloor == aux::sparseFloorUnbounded && s.jitter.source == 1, "VGA5.6 hints before a UI mask");
    verifyUiMask(*receiver, s, mask);

    const auto reject = [&](const Bytes& wire, unsigned version, uint8_t bits, const char* reason) {
        const auto packets = makePackets(wire, frame, w, h, version, 11, bits);
        frame += aux::slots;
        require(packets.size() == 1, "single-packet rejection fixture");
        const auto before = receiver->stats();
        sender.send(packets.front());
        require(await([&] {
            const auto after = receiver->stats();
            return after.decodeErrors > before.decodeErrors || after.droppedFragments > before.droppedFragments;
        }) && receiver->stats().completedFrames == completed, reason);
    };
    const auto hinted = makeLayers(cells, w, h, nullptr, sparse, false, 5, true);
    auto wire = makeLayers(cells, w, h, nullptr, sparse, false, 5);
    wire[1] |= 0x80;
    reject(wire, 5, base, "VGA5.6 section bit without the plane");
    wire = hinted;
    wire[1] &= uint8_t(~0x80);
    reject(wire, 5, base, "VGA5.6 plane without the section bit");
    wire = hinted;
    wire.back() |= 0x04;
    reject(wire, 5, base, "VGA5.6 bits after the last cell");
    wire = hinted;
    wire.push_back(0);
    putBe(wire, wire.size() - 58 - 8, uint32_t(58));
    reject(wire, 5, base, "VGA5.6 plane one byte long");
    wire = makeLayers(cells, w, h, nullptr, {}, false, 5);
    wire[1] |= 0x80;
    reject(wire, 5, uint8_t(aux::FLAG_SPARSE_MASK16), "VGA5.6 hints without a sparse block");
    const std::array<aux::SparseBgCell,2> legacy{{{0,-7,9,1234,5},{w*h-1,9,-7,4321,10}}};
    for (const unsigned version : {4u, 3u}) {
        wire = makeLayers(cells, w, h, nullptr, legacy, false, version);
        wire[1] |= 0x80;
        reject(wire, version, uint8_t(aux::FLAG_HAS_SPARSE_BG), "hints on a legacy version");
    }
    require(receiver->stats().completedFrames == completed && !receiver->stats().badCrc, "VGA5.6 counters");
    std::cout << "PASS VGA5.6 sparse hints accepted=" << completed << " rejected=7 hints=3,2,1,0,3 floor=37\n";
}

// The PS5 encoder's VGA5.6 frame: 16384 of 48320 mixed cells, the floor of
// the rest, the block's jitter, and each cell's hint above its index.
void ps5Vga56Fixture(const std::filesystem::path& dir) {
    auto receiver = listen();
    Sender sender(receiver->port());
    const auto wire = loadFixture(dir / "vga56-payload.bin");
    const auto sparseBytes = loadFixture(dir / "vga56-sparse.bin");
    constexpr unsigned count = 16384;
    require(sparseBytes.size() == count * sizeof(aux::SparseBgCell) && wire[1] == 0xf7, "PS5 VGA5.6 fixture extents");
    std::vector<aux::SparseBgCell> sparse(count), copied(count);
    std::memcpy(sparse.data(), sparseBytes.data(), sparseBytes.size());
    constexpr uint8_t flags = aux::FLAG_HAS_LUMA_FP | aux::FLAG_HAS_SPARSE_BG | aux::FLAG_SPARSE_MASK16 |
                              aux::FLAG_SPARSE_TRUNCATED;
    sender.send(makePackets(wire, 1, 480, 270, 5, 11, uint8_t(flags | aux::FLAG_HAS_FRAME_EXT)));
    const auto s = received(*receiver, 1);
    require(s.entry.flags == flags && s.sparseCount == count && s.sparseFloor == 37 && s.jitter.source == 2 &&
            s.jitter.x == -2222.f/16384.f && s.jitter.y == 3333.f/16384.f, "PS5 VGA5.6 floor and jitter");
    require(receiver->copySparse(1, s, copied) && !std::memcmp(copied.data(), sparse.data(), sparseBytes.size()),
            "PS5 VGA5.6 ranked cells and their hints");
    std::array<unsigned,4> hints{};
    bool ordered = true;
    for (unsigned i = 0; i < count; ++i) {
        ++hints[copied[i].index >> aux::sparseHintShift];
        ordered = ordered && (!i || (copied[i].index & aux::sparseIndexMask) > (copied[i-1].index & aux::sparseIndexMask));
    }
    require(ordered && hints[0] && hints[1] && hints[2] && hints[3], "PS5 VGA5.6 every hint in wire order");
    std::cout << "PASS exact PS5 encoder -> loopback PC decoder VGA5.6 bytes=" << wire.size() << " sparse=" << count
              << " floor=" << s.sparseFloor << " hints=" << hints[0] << '/' << hints[1] << '/' << hints[2] << '/'
              << hints[3] << '\n';
}

// The PS5 encoder's ranked map: 480x270, more mixed cells than the limit, and
// a ten-byte block that states the floor.
void ps5Vga55Fixture(const std::filesystem::path& dir) {
    auto receiver = listen();
    Sender sender(receiver->port());
    const auto wire = loadFixture(dir / "vga55-payload.bin");
    const auto sparseBytes = loadFixture(dir / "vga55-sparse.bin");
    require(sparseBytes.size() == aux::maxSparse * sizeof(aux::SparseBgCell) && (wire[1] & 0x60) == 0x60,
            "PS5 VGA5.5 fixture extents");
    std::vector<aux::SparseBgCell> sparse(aux::maxSparse), copied(aux::maxSparse);
    std::memcpy(sparse.data(), sparseBytes.data(), sparseBytes.size());
    constexpr uint8_t flags = aux::FLAG_HAS_LUMA_FP | aux::FLAG_HAS_SPARSE_BG | aux::FLAG_SPARSE_MASK16 |
                              aux::FLAG_SPARSE_TRUNCATED;
    sender.send(makePackets(wire, 1, 480, 270, 5, 11, uint8_t(flags | aux::FLAG_HAS_FRAME_EXT)));
    const auto s = received(*receiver, 1);
    require(s.entry.flags == flags && s.sparseCount == aux::maxSparse && s.sparseFloor == 17 &&
            s.jitter.source == 1 && s.jitter.x == 1234.f/16384.f && s.jitter.y == -4321.f/16384.f,
            "PS5 VGA5.5 floor and jitter");
    require(receiver->copySparse(1, s, copied) && !std::memcmp(copied.data(), sparse.data(), sparseBytes.size()),
            "PS5 VGA5.5 ranked cells");
    std::cout << "PASS exact PS5 encoder -> loopback PC decoder VGA5.5 bytes=" << wire.size()
              << " sparse=" << sparse.size() << " floor=" << s.sparseFloor << '\n';
}

void ps5Fixture(const std::filesystem::path& dir, unsigned version) {
    auto receiver = listen();
    Sender sender(receiver->port());
    const bool v5 = version == 5;
    const auto name = "vga" + std::to_string(version);
    const std::string layers = v5 ? "vga5" : "vga3";
    const auto wire = loadFixture(dir / (name + "-payload.bin"));
    const auto primary = loadFixture(dir / (layers + "-primary.bin"));
    const auto fpBytes = loadFixture(dir / (layers + "-fingerprint.bin"));
    const auto sparseBytes = loadFixture(dir / (layers + "-sparse.bin"));
    aux::LumaFingerprint fp;
    require(wire.size() >= 8 && primary.size() == (v5 ? aux::maxPayload : aux::legacyMaxPayload) &&
            fpBytes.size() == fp.size() &&
            sparseBytes.size() % sizeof(aux::SparseBgCell) == 0, "PS5 fixture extents");
    std::copy(fpBytes.begin(), fpBytes.end(), fp.begin());
    std::vector<aux::SparseBgCell> sparse(sparseBytes.size() / sizeof(aux::SparseBgCell));
    std::memcpy(sparse.data(), sparseBytes.data(), sparseBytes.size());
    const auto flags = uint8_t(aux::FLAG_HAS_LUMA_FP | aux::FLAG_HAS_SPARSE_BG |
        (version >= 4 ? aux::FLAG_HAS_UI_MASK : 0) | (v5 ? aux::FLAG_SPARSE_MASK16 : 0) |
        (v5 && (wire[1] & 0x20) ? aux::FLAG_SPARSE_TRUNCATED : 0));
    sender.send(makePackets(wire, 1, uint16_t(v5 ? aux::maxGridW : aux::legacyMaxGridW),
                            uint16_t(v5 ? aux::maxGridH : aux::legacyMaxGridH), version, 11, flags));
    verifyLayers(*receiver, 1, primary, &fp, sparse);
    if (version >= 4) verifyUiMask(*receiver, received(*receiver, 1), loadFixture(dir / (name + "-ui.bin")));
    std::cout << "PASS exact PS5 encoder -> loopback PC decoder VGA" << version << " bytes=" << wire.size()
              << " sparse=" << sparse.size() << (version >= 4 ? " UI verified" : "") << '\n';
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
    const Bytes cells(aux::legacyMaxPayload, 0x13);
    const auto wire = packPrimary(cells, aux::legacyMaxGridW, aux::legacyMaxGridH, true);
    std::vector<Packets> packets;
    for (uint32_t i = 1; i <= count; ++i)
        packets.push_back(makePackets(wire, i, aux::legacyMaxGridW, aux::legacyMaxGridH, 2));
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
        if (argc == 3) {
            if (argv[1] == std::wstring_view(L"--ps5-vga58-fixture")) {
                ps5Vga58Fixture(argv[2]);
                return 0;
            }
            if (argv[1] == std::wstring_view(L"--ps5-vga55-fixture")) {
                ps5Vga55Fixture(argv[2]);
                return 0;
            }
            if (argv[1] == std::wstring_view(L"--ps5-vga56-fixture")) {
                ps5Vga56Fixture(argv[2]);
                return 0;
            }
            for (unsigned version : {3u,4u,5u}) {
                if (argv[1] == L"--ps5-vga" + std::to_wstring(version) + L"-fixture") {
                    ps5Fixture(argv[2], version);
                    return 0;
                }
            }
        }
        protocol();
        arrivalWait();
        vga3Protocol();
        vga4Protocol();
        vga5Protocol();
        vga5Rejections();
        vga54Protocol();
        vga55Protocol();
        vga56Protocol();
        vga58Protocol();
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
