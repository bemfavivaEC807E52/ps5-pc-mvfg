#include <winsock2.h>
#include <ws2tcpip.h>

#include "veyra/pipeline/AuxUdpReceiver.h"
#include "veyra/Log.h"
#include "aux_codec/Vga2Decoder.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <bitset>
#include <compare>
#include <condition_variable>
#include <cstring>
#include <format>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace veyra::pipeline::aux {
namespace {

constexpr unsigned metaBytes = 52, headerBytes = 60;
constexpr unsigned chunkBytesLegacy = 1140, chunkBytesV5 = 1400;
constexpr unsigned maxWireBytes = 1890000, maxFragments = 1350;
constexpr unsigned allLayers = FLAG_HAS_LUMA_FP | FLAG_HAS_SPARSE_BG | FLAG_HAS_UI_MASK;
static_assert(Vga2Decoder::maxVga5Bytes(maxGridW, maxGridH, allLayers | FLAG_SPARSE_MASK16 | FLAG_HAS_FRAME_EXT) <=
              maxWireBytes);
static_assert(maxFragments * chunkBytesV5 >= maxWireBytes);
static_assert(maxFragments * chunkBytesLegacy >=
              Vga2Decoder::maxVga4Bytes(legacyMaxGridW, legacyMaxGridH, allLayers));
constexpr uint64_t assemblyUs = 50'000, retiredUs = 250'000, statsUs = 10'000'000;
constexpr int receiveBufferBytes = 4 * 1024 * 1024;

uint16_t be16(const uint8_t* p) {
    return uint16_t((unsigned(p[0]) << 8) | p[1]);
}

uint32_t be32(const uint8_t* p) {
    return (uint32_t(be16(p)) << 16) | be16(p + 2);
}

constexpr auto crcTable = [] {
    std::array<uint32_t, 256> table{};
    for (unsigned i = 0; i < table.size(); ++i) {
        uint32_t crc = i;
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320u : 0u);
        table[i] = crc;
    }
    return table;
}();

uint32_t updateCrc(uint32_t crc, std::span<const uint8_t> bytes) {
    for (const auto b : bytes)
        crc = (crc >> 8) ^ crcTable[(crc ^ b) & 0xff];
    return crc;
}

struct Endpoint {
    uint32_t address, peer;
    uint16_t port;
    auto operator<=>(const Endpoint&) const = default;
};

std::optional<Endpoint> parseEndpoint(std::wstring_view bind, std::wstring_view peer) {
    const auto split = bind.find(L':');
    if (split == std::wstring_view::npos || split == 0 || split > 15 ||
        bind.size() <= split + 1 || bind.size() > split + 6 || peer.size() > 15)
        return {};
    Endpoint key{};
    IN_ADDR address{};
    if (InetPtonW(AF_INET, std::wstring(bind.substr(0, split)).c_str(), &address) != 1) return {};
    key.address = address.S_un.S_addr;
    if (!peer.empty() && peer != L"any") {
        if (InetPtonW(AF_INET, std::wstring(peer).c_str(), &address) != 1) return {};
        key.peer = address.S_un.S_addr;
    }
    unsigned port = 0;
    for (const auto digit : bind.substr(split + 1)) {
        if (digit < L'0' || digit > L'9') return {};
        port = port * 10 + unsigned(digit - L'0');
    }
    if (port > UINT16_MAX) return {};
    key.port = uint16_t(port);
    return key;
}

bool parseMeta(const uint8_t* p, Entry& e, unsigned& version, unsigned& wireBytes) {
    version = p[4];
    if (be16(p + 6) != headerBytes ||
        !((version == 1 && std::memcmp(p, "VGA1", 4) == 0) ||
          (version == 2 && std::memcmp(p, "VGA2", 4) == 0) ||
          (version == 3 && std::memcmp(p, "VGA3", 4) == 0) ||
          (version == 4 && std::memcmp(p, "VGA4", 4) == 0) ||
          (version == 5 && std::memcmp(p, "VGA5", 4) == 0))) return false;

    e = {{'V','G','M','2'}, be32(p + 8), be32(p + 12), be32(p + 16),
         (uint64_t(be32(p + 20)) << 32) | be32(p + 24),
         be16(p + 28), be16(p + 30), be16(p + 32), be16(p + 34),
         be16(p + 36), be16(p + 38),
         std::bit_cast<float>(be32(p + 40)), std::bit_cast<float>(be32(p + 44)),
         0, p[5], 0, 0};
    wireBytes = be32(p + 48);
    const unsigned allowedFlags = FLAG_CUT | FLAG_MV_INVALID |
        (version >= 3 ? FLAG_HAS_LUMA_FP | FLAG_HAS_SPARSE_BG : 0) |
        (version >= 4 ? FLAG_HAS_UI_MASK : 0) |
        (version == 5 ? FLAG_SPARSE_MASK16 | FLAG_SPARSE_TRUNCATED | FLAG_HAS_FRAME_EXT : 0);
    if (!e.stream || !e.frame || e.previous != e.frame - 1 || !e.sourceUs ||
        (e.flags & ~allowedFlags) || (version == 5 && !(e.flags & FLAG_SPARSE_MASK16)) ||
        !e.gridW || e.gridW > std::min<unsigned>(e.renderW, version == 5 ? maxGridW : legacyMaxGridW) ||
        !e.gridH || e.gridH > std::min<unsigned>(e.renderH, version == 5 ? maxGridH : legacyMaxGridH) ||
        std::max({e.renderW, e.renderH, e.displayW, e.displayH}) > 8192 ||
        e.displayW < 192 || e.displayH < 8 ||
        unsigned(e.renderW) * e.displayH != unsigned(e.renderH) * e.displayW ||
        !(e.nearM >= .001f && e.nearM <= 10 && e.fovY >= .1f && e.fovY <= 3.1f)) return false;
    e.bytes = unsigned(e.gridW) * e.gridH * 6;
    if (version == 1) return wireBytes == e.bytes;
    if (version == 2) return wireBytes && wireBytes <= Vga2Decoder::maxPrimaryBytes(e.gridW, e.gridH);
    const auto limit = version == 5 ? Vga2Decoder::maxVga5Bytes(e.gridW, e.gridH, e.flags) :
                       version == 4 ? Vga2Decoder::maxVga4Bytes(e.gridW, e.gridH, e.flags) :
                                     Vga2Decoder::maxVga3Bytes(e.gridW, e.gridH, e.flags);
    return wireBytes >= vga3HeaderBytes && wireBytes <= limit;
}

uint64_t frameKey(const Entry& e) {
    return (uint64_t(e.stream) << 32) | e.frame;
}

struct Assembly {
    uint64_t key = 0, started = 0, order = 0;
    uint32_t crc = 0;
    unsigned seenCount = 0;
    std::bitset<maxFragments> seen;
    std::array<uint8_t, metaBytes> meta;
    std::array<uint8_t, maxWireBytes> wire;
};

struct Retired {
    uint64_t key = 0, time = 0;
};

static_assert(std::atomic<uint64_t>::is_always_lock_free);
static_assert(std::endian::native == std::endian::little);
using EntryWords = std::array<uint64_t, sizeof(Entry) / sizeof(uint64_t)>;
using FingerprintWords = std::array<uint64_t, sizeof(LumaFingerprint) / sizeof(uint64_t)>;

struct RingSlot {
    // Atomic words make overlapped snapshots well-defined in C++. The release
    // and acquire fences tie a reader that saw new words to the odd sequence.
    std::atomic<uint64_t> sequence{0};
    std::array<std::atomic<uint64_t>, EntryWords{}.size()> header{};
    std::array<std::atomic<uint64_t>, maxPayload / sizeof(uint64_t)> cells{};
    std::array<std::atomic<uint64_t>, FingerprintWords{}.size()> fingerprint{};
    std::array<std::atomic<uint64_t>, maxSparse * sizeof(SparseBgCell) / sizeof(uint64_t)> sparse{};
    std::atomic<unsigned> sparseCount{0};
    std::array<std::atomic<uint64_t>, uiRawBytes / sizeof(uint64_t)> uiMask{};
    std::atomic<bool> hasUiMask{false};
    std::atomic<uint64_t> jitter{0}; // float bits, x low and y high
    std::atomic<uint8_t> jitterSource{0};
    std::atomic<uint8_t> frameExtFlags{0};
    std::atomic<uint16_t> sparseFloor{0};
    uint32_t stream = 0, frame = 0; // only the producer checks publish order

    bool unchanged(uint64_t before) const {
        std::atomic_thread_fence(std::memory_order_acquire);
        return sequence.load(std::memory_order_relaxed) == before;
    }
};

template<class Storage>
void storeWords(Storage& storage, std::span<const uint8_t> raw) {
    for (size_t offset = 0; offset < raw.size(); offset += sizeof(uint64_t)) {
        uint64_t word = 0;
        std::memcpy(&word, raw.data() + offset, std::min(sizeof(word), raw.size() - offset));
        storage[offset / sizeof(word)].store(word, std::memory_order_relaxed);
    }
}

template<bool ZigZag>
void storeStrips(RingSlot& slot, const Vga2Decoder& decoder) {
    size_t wordIndex = 0;
    uint64_t word = 0;
    unsigned used = 0;
    decoder.writeCells<ZigZag>([&](uint64_t cell) {
        word |= cell << used;
        used += 48;
        if (used >= 64) {
            slot.cells[wordIndex++].store(word, std::memory_order_relaxed);
            used -= 64;
            word = used ? cell >> (48 - used) : 0;
        }
    });
    if (used) slot.cells[wordIndex].store(word, std::memory_order_relaxed);
}

template<class Storage>
void loadWords(const Storage& storage, std::span<uint8_t> bytes) {
    for (size_t offset = 0; offset < bytes.size(); offset += sizeof(uint64_t)) {
        const auto word = storage[offset / sizeof(uint64_t)].load(std::memory_order_relaxed);
        std::memcpy(bytes.data() + offset, &word, std::min(sizeof(word), bytes.size() - offset));
    }
}

struct Registry {
    std::mutex mutex;
    std::condition_variable released;
    std::map<Endpoint, std::weak_ptr<AuxUdpReceiver>> receivers;
};

struct ReceiverLifetime {
    ReceiverLifetime(std::shared_ptr<Registry> owner, Endpoint key) : registry(std::move(owner)), endpoint(key) {}
    ~ReceiverLifetime() {
        receiver.reset(); // the socket must be closed before rebinding this endpoint
        if (!registered) return;
        {
            std::scoped_lock lock(registry->mutex);
            registry->receivers.erase(endpoint);
        }
        registry->released.notify_all();
    }

    std::shared_ptr<Registry> registry;
    Endpoint endpoint;
    std::unique_ptr<AuxUdpReceiver> receiver;
    bool registered = false;
};

} // namespace

struct AuxUdpReceiver::Impl {
    SOCKET socket = INVALID_SOCKET;
    bool winsock = false;
    uint16_t boundPort = 0;
    uint32_t peerAddress = 0;
    std::jthread worker;
    std::atomic<uint64_t> latestPublished{0};
    std::atomic<uint64_t> latestPublishedUs{0};
    HANDLE publishEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    std::array<RingSlot, slots> ring;
    std::array<Assembly, 4> pending;
    std::array<Retired, 64> retired;
    unsigned retiredCursor = 0;
    uint64_t assemblyOrder = 0, nextLog = 0;
    bool reportedFirstFrame = false;
    Vga2Decoder decoder;

    std::atomic<uint64_t> packets{0}, completed{0}, badCrc{0}, drops{0}, filtered{0}, decodeErrors{0};
    std::atomic<uint64_t> expired{0}, overflow{0}, frameExt{0};
    std::atomic<unsigned> active{0};

    ~Impl() {
        if (worker.joinable()) {
            worker.request_stop();
            worker.join();
        }
        if (publishEvent) CloseHandle(publishEvent);
        if (socket != INVALID_SOCKET) closesocket(socket);
        if (winsock) WSACleanup();
    }

    bool open(Endpoint key) {
        const auto fail = [key](const char* operation, int error) {
            log::warn("aux-udp", std::format("{} failed port={} wsa={}", operation, key.port, error));
            return false;
        };
        WSADATA data{};
        if (const int error = WSAStartup(MAKEWORD(2, 2), &data)) return fail("WSAStartup", error);
        winsock = true;
        socket = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (socket == INVALID_SOCKET) return fail("socket", WSAGetLastError());
        const BOOL exclusive = TRUE;
        if (setsockopt(socket, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                       reinterpret_cast<const char*>(&exclusive), sizeof(exclusive)) == SOCKET_ERROR ||
            setsockopt(socket, SOL_SOCKET, SO_RCVBUF,
                       reinterpret_cast<const char*>(&receiveBufferBytes), sizeof(receiveBufferBytes)) == SOCKET_ERROR)
            return fail("setsockopt", WSAGetLastError());
        u_long nonblocking = 1;
        if (ioctlsocket(socket, FIONBIO, &nonblocking) == SOCKET_ERROR) return fail("nonblocking", WSAGetLastError());
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(key.port);
        address.sin_addr.S_un.S_addr = key.address;
        if (::bind(socket, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == SOCKET_ERROR)
            return fail("bind", WSAGetLastError());
        int len = sizeof(address);
        if (getsockname(socket, reinterpret_cast<sockaddr*>(&address), &len) == SOCKET_ERROR)
            return fail("getsockname", WSAGetLastError());
        boundPort = ntohs(address.sin_port);
        peerAddress = key.peer;
        int buffer = 0;
        len = sizeof(buffer);
        if (getsockopt(socket, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<char*>(&buffer), &len) == SOCKET_ERROR)
            return fail("getsockopt", WSAGetLastError());
        worker = std::jthread([this](std::stop_token stop) { run(stop); });
        log::info("aux-udp", std::format("listening port={} peerFilter={} receiveBufferBytes={}",
                                        boundPort, peerAddress != 0, buffer));
        return true;
    }

    void retire(Assembly& item, uint64_t now) {
        retired[retiredCursor] = {item.key, now};
        retiredCursor = (retiredCursor + 1) % unsigned(retired.size());
        item.key = 0;
        active.fetch_sub(1, std::memory_order_relaxed);
    }

    void expire(uint64_t now) {
        for (auto& item : pending) {
            if (item.key && now - item.started > assemblyUs) {
                retire(item, now);
                expired.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }

    void publish(Entry entry, unsigned version, std::span<const uint8_t> wire) {
        auto& slot = ring[entry.frame % slots];
        if (slot.stream == entry.stream && entry.frame <= slot.frame) return;
        if ((version == 2 && !decoder.prepare(wire, entry.gridW, entry.gridH)) ||
            (version == 3 && !decoder.prepareVga3(wire, entry.gridW, entry.gridH, entry.flags)) ||
            (version >= 4 && !decoder.prepareVga4(wire, entry.gridW, entry.gridH, entry.flags, version))) {
            decodeErrors.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        const auto sequence = slot.sequence.load(std::memory_order_relaxed);
        slot.sequence.store(sequence + 1, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        if (version == 1) storeWords(slot.cells, wire);
        else if (version == 2) storeStrips<false>(slot, decoder);
        else {
            storeStrips<true>(slot, decoder);
            if (entry.flags & FLAG_HAS_LUMA_FP) storeWords(slot.fingerprint, decoder.fingerprint());
            if (entry.flags & FLAG_HAS_SPARSE_BG) {
                const auto sparse = decoder.sparse();
                storeWords(slot.sparse, {reinterpret_cast<const uint8_t*>(sparse.data()), sparse.size_bytes()});
                slot.sparseCount.store(unsigned(sparse.size()), std::memory_order_relaxed);
            }
        }
        // A reused slot may still hold an old mask. Publish availability on
        // every frame, including all legacy and mask-less packets.
        const bool hasUiMask = (entry.flags & FLAG_HAS_UI_MASK) != 0;
        if (hasUiMask) {
            storeWords(slot.uiMask, decoder.uiMask());
            entry.reserved = decoder.uiFlags();
        }
        slot.hasUiMask.store(hasUiMask, std::memory_order_relaxed);
        // The extension ends here. Entry keeps its pre-5.4 flag set, so the
        // mailbox validation and layout see no new bit.
        const bool hasFrameExt = (entry.flags & FLAG_HAS_FRAME_EXT) != 0;
        const TaaJitter jitter = hasFrameExt ? decoder.jitter() : TaaJitter{};
        slot.frameExtFlags.store(hasFrameExt ? decoder.frameExtFlags() : uint8_t{0}, std::memory_order_relaxed);
        slot.sparseFloor.store(hasFrameExt ? decoder.sparseFloor() : uint16_t{0}, std::memory_order_relaxed);
        entry.flags &= ~FLAG_HAS_FRAME_EXT;
        slot.jitter.store(uint64_t(std::bit_cast<uint32_t>(jitter.x)) |
                          (uint64_t(std::bit_cast<uint32_t>(jitter.y)) << 32), std::memory_order_relaxed);
        slot.jitterSource.store(jitter.source, std::memory_order_relaxed);
        if (jitter) frameExt.fetch_add(1, std::memory_order_relaxed);
        entry.receivedUs = qpcUs();
        const auto header = std::bit_cast<EntryWords>(entry);
        for (size_t i = 0; i < header.size(); ++i)
            slot.header[i].store(header[i], std::memory_order_relaxed);
        slot.stream = entry.stream;
        slot.frame = entry.frame;
        slot.sequence.store(sequence + 2, std::memory_order_release);
        // One publisher. An older assembly can finish after a more recent
        // frame in a different slot; never move this stream backwards.
        const auto last = latestPublished.load(std::memory_order_relaxed);
        if (uint32_t(last >> 32) != entry.stream || int32_t(entry.frame - uint32_t(last)) > 0) {
            latestPublishedUs.store(entry.receivedUs, std::memory_order_relaxed);
            latestPublished.store(frameKey(entry), std::memory_order_release);
        }
        if (publishEvent) SetEvent(publishEvent);
        completed.fetch_add(1, std::memory_order_release);
    }

    void ingest(std::span<const uint8_t> packet, uint64_t now) {
        Entry entry{};
        unsigned version = 0, wireBytes = 0;
        const auto drop = [this] { drops.fetch_add(1, std::memory_order_relaxed); };
        if (packet.size() <= headerBytes || packet.size() > headerBytes + chunkBytesV5 ||
            !parseMeta(packet.data(), entry, version, wireBytes)) {
            drop();
            return;
        }
        const uint64_t key = frameKey(entry);
        if (std::any_of(retired.begin(), retired.end(), [key, now](const Retired& r) {
            return r.key == key && now - r.time <= retiredUs;
        })) return;

        const auto* meta = packet.data();
        const uint32_t crc = be32(meta + metaBytes);
        const unsigned index = be16(meta + metaBytes + 4), count = be16(meta + metaBytes + 6);
        const unsigned chunkBytes = version == 5 ? chunkBytesV5 : chunkBytesLegacy;
        const unsigned offset = index * chunkBytes;
        const auto body = packet.subspan(headerBytes);
        if (count > maxFragments || count != (wireBytes + chunkBytes - 1) / chunkBytes || index >= count ||
            body.size() != std::min(chunkBytes, wireBytes - offset)) {
            drop();
            return;
        }

        Assembly* item = nullptr;
        Assembly* empty = nullptr;
        Assembly* oldest = &pending.front();
        for (auto& candidate : pending) {
            if (candidate.key == key) item = &candidate;
            if (!candidate.key && !empty) empty = &candidate;
            if (candidate.order < oldest->order) oldest = &candidate;
        }
        if (!item) {
            item = empty ? empty : oldest;
            if (!empty) {
                retire(*item, now);
                overflow.fetch_add(1, std::memory_order_relaxed);
            }
            item->key = key;
            item->started = now;
            item->order = ++assemblyOrder;
            item->crc = crc;
            item->seenCount = 0;
            item->seen.reset();
            std::memcpy(item->meta.data(), meta, metaBytes);
            active.fetch_add(1, std::memory_order_relaxed);
        }

        auto* dst = item->wire.data() + offset;
        const bool duplicate = item->seen[index];
        if (item->crc != crc || std::memcmp(item->meta.data(), meta, metaBytes) != 0 ||
            (duplicate && std::memcmp(dst, body.data(), body.size()) != 0)) {
            retire(*item, now);
            drop();
            return;
        }
        if (duplicate) return;
        std::memcpy(dst, body.data(), body.size());
        item->seen[index] = true;
        if (++item->seenCount != count) return;

        retire(*item, now);
        const std::span<const uint8_t> wire(item->wire.data(), wireBytes);
        const auto actual = updateCrc(updateCrc(0xffffffffu, item->meta), wire) ^ 0xffffffffu;
        if (actual != crc) {
            badCrc.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        publish(entry, version, wire);
    }

    Stats stats() const {
        return {packets.load(std::memory_order_relaxed), completed.load(std::memory_order_acquire),
                badCrc.load(std::memory_order_relaxed), drops.load(std::memory_order_relaxed),
                filtered.load(std::memory_order_relaxed), decodeErrors.load(std::memory_order_relaxed),
                expired.load(std::memory_order_relaxed), overflow.load(std::memory_order_relaxed),
                active.load(std::memory_order_relaxed), frameExt.load(std::memory_order_relaxed)};
    }

    void report(uint64_t now) {
        const auto s = stats();
        const bool firstFrame = !reportedFirstFrame && s.completedFrames != 0;
        if (!firstFrame && now < nextLog) return;
        reportedFirstFrame |= firstFrame;
        nextLog = now + statsUs;
        log::info("aux-udp", std::format("port={} packets={} completedFrames={} badCrc={} droppedFragments={} "
            "peerFiltered={} decodeErrors={} activeSlots={} expired={} overflow={} frameExt={}", boundPort, s.packets,
            s.completedFrames, s.badCrc, s.droppedFragments, s.peerFiltered, s.decodeErrors,
            s.activeSlots, s.expired, s.overflow, s.frameExt));
    }

    void run(std::stop_token stop) {
        std::array<uint8_t, 65535> packet;
        nextLog = qpcUs() + statsUs;
        while (!stop.stop_requested()) {
            fd_set ready;
            FD_ZERO(&ready);
            FD_SET(socket, &ready);
            timeval wait{0, 25'000};
            const int count = select(0, &ready, nullptr, nullptr, &wait);
            if (count == SOCKET_ERROR) {
                log::warn("aux-udp", std::format("select failed port={} wsa={}", boundPort, WSAGetLastError()));
                return;
            }
            if (count) {
                while (!stop.stop_requested()) {
                    sockaddr_in peer{};
                    int size = sizeof(peer);
                    const int received = recvfrom(socket, reinterpret_cast<char*>(packet.data()),
                        int(packet.size()), 0, reinterpret_cast<sockaddr*>(&peer), &size);
                    if (received == SOCKET_ERROR) {
                        const int error = WSAGetLastError();
                        if (error == WSAEWOULDBLOCK) break;
                        if (error == WSAECONNRESET) continue;
                        log::warn("aux-udp", std::format("recvfrom failed port={} wsa={}", boundPort, error));
                        return;
                    }
                    packets.fetch_add(1, std::memory_order_relaxed);
                    if (peerAddress && peer.sin_addr.S_un.S_addr != peerAddress) {
                        filtered.fetch_add(1, std::memory_order_relaxed);
                        continue;
                    }
                    const auto now = qpcUs();
                    expire(now);
                    ingest(std::span<const uint8_t>(packet.data(), size_t(received)), now);
                    if (now >= nextLog || (!reportedFirstFrame && completed.load(std::memory_order_relaxed)))
                        report(now);
                }
            }
            const auto now = qpcUs();
            expire(now);
            report(now);
        }
    }
};

AuxUdpReceiver::AuxUdpReceiver() : impl_(std::make_unique<Impl>()) {}
AuxUdpReceiver::~AuxUdpReceiver() = default;

std::unique_ptr<AuxUdpReceiver> AuxUdpReceiver::listen(std::wstring_view bind, std::wstring_view peer) {
    const auto endpoint = parseEndpoint(bind, peer);
    if (!endpoint) {
        log::warn("aux-udp", "invalid IPv4 bind or peer");
        return {};
    }
    auto receiver = std::unique_ptr<AuxUdpReceiver>(new AuxUdpReceiver);
    if (!receiver->impl_->open(*endpoint)) return {};
    return receiver;
}

std::shared_ptr<AuxUdpReceiver> AuxUdpReceiver::acquire(std::wstring_view bind, std::wstring_view peer) {
    const auto endpoint = parseEndpoint(bind, peer);
    if (!endpoint) {
        log::warn("aux-udp", "invalid IPv4 bind or peer");
        return {};
    }
    static const auto registry = std::make_shared<Registry>();
    std::unique_lock lock(registry->mutex);
    for (;;) {
        const auto it = registry->receivers.find(*endpoint);
        if (it == registry->receivers.end()) break;
        if (auto receiver = it->second.lock()) return receiver;
        // Last release is closing the old socket. Only graph initialization
        // can wait here, so a replacement never races bind() with shutdown.
        registry->released.wait(lock);
    }
    auto lifetime = std::make_shared<ReceiverLifetime>(registry, *endpoint);
    lifetime->receiver = std::unique_ptr<AuxUdpReceiver>(new AuxUdpReceiver);
    if (!lifetime->receiver->impl_->open(*endpoint)) return {};
    std::shared_ptr<AuxUdpReceiver> receiver(lifetime, lifetime->receiver.get());
    registry->receivers.emplace(*endpoint, receiver);
    lifetime->registered = true;
    return receiver;
}

uint16_t AuxUdpReceiver::port() const { return impl_->boundPort; }
AuxUdpReceiver::Stats AuxUdpReceiver::stats() const { return impl_->stats(); }

bool AuxUdpReceiver::hasReached(uint32_t stream, uint32_t frame) const {
    const auto last = impl_->latestPublished.load(std::memory_order_acquire);
    if (stream && uint32_t(last >> 32) == stream && int32_t(uint32_t(last) - frame) >= 0) return true;
    const auto s = snapshot(frame % slots);
    return s && s.entry.stream == stream && int32_t(s.entry.frame - frame) >= 0;
}

bool AuxUdpReceiver::streamChanged(uint32_t stream) const {
    const auto current = uint32_t(impl_->latestPublished.load(std::memory_order_acquire) >> 32);
    return current && current != stream;
}

uint32_t AuxUdpReceiver::latestFrame(uint32_t stream) const {
    const auto last = impl_->latestPublished.load(std::memory_order_acquire);
    return stream && uint32_t(last >> 32) == stream ? uint32_t(last) : 0;
}

bool AuxUdpReceiver::isRecent(uint32_t stream, uint64_t nowUs, uint64_t maxIdleUs) const {
    const auto last = impl_->latestPublished.load(std::memory_order_acquire);
    if (!stream || uint32_t(last >> 32) != stream) return false;
    const auto ts = impl_->latestPublishedUs.load(std::memory_order_relaxed);
    return ts && nowUs >= ts && nowUs - ts <= maxIdleUs;
}

bool AuxUdpReceiver::waitForFrame(uint32_t stream, uint32_t frame, unsigned timeoutUs) const {
    if (hasReached(stream,frame)) return true;
    if (!timeoutUs || !stream || streamChanged(stream)) return false;
    const uint64_t deadline = qpcUs() + timeoutUs;
    // A receiver can be shared during a graph swap. Each caller needs a
    // separate timer so arming one deadline cannot cancel another waiter.
    struct WaitTimer {
        HANDLE handle = CreateWaitableTimerExW(nullptr,nullptr,CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,TIMER_ALL_ACCESS);
        ~WaitTimer() { if (handle) CloseHandle(handle); }
    };
    thread_local WaitTimer timer;
    const HANDLE handles[]{impl_->publishEvent, timer.handle};
    bool canSleep = handles[0] && handles[1];
    // Windows can round even high-resolution timers up by a half-ms tick.
    // Leave 450 us of slack to avoid crossing into a second tick; like
    // DeadlineWait, use QPC only for the remainder after the kernel wake.
    constexpr uint64_t tailUs = 450;
    for (;;) {
        const auto now = qpcUs();
        if (now >= deadline) return hasReached(stream,frame);
        const auto remainingUs = deadline - now;
        if (canSleep && remainingUs > tailUs) {
            LARGE_INTEGER due{};
            due.QuadPart = -int64_t(remainingUs - tailUs) * 10;
            if (!SetWaitableTimer(timer.handle,&due,0,nullptr,nullptr,FALSE) ||
                WaitForMultipleObjects(2,handles,FALSE,INFINITE) == WAIT_FAILED)
                canSleep = false;
        } else {
            // Also covers systems without a high-resolution timer. Do not
            // introduce a coarse Win32 sleep or a global resolution change.
            YieldProcessor();
        }
        if (hasReached(stream,frame)) return true;
        if (streamChanged(stream)) return false;
    }
}

AuxUdpReceiver::Snapshot AuxUdpReceiver::snapshot(unsigned index) const {
    if (index >= slots) return {};
    const auto& slot = impl_->ring[index];
    const auto sequence = slot.sequence.load(std::memory_order_acquire);
    if (!sequence || (sequence & 1)) return {};
    EntryWords header;
    for (size_t i = 0; i < header.size(); ++i)
        header[i] = slot.header[i].load(std::memory_order_relaxed);
    Snapshot result{std::bit_cast<Entry>(header), sequence};
    if (result.entry.flags & FLAG_HAS_LUMA_FP) loadWords(slot.fingerprint, result.lumaFp);
    if (result.entry.flags & FLAG_HAS_SPARSE_BG)
        result.sparseCount = slot.sparseCount.load(std::memory_order_relaxed);
    result.hasUiMask = slot.hasUiMask.load(std::memory_order_relaxed);
    const auto jitter = slot.jitter.load(std::memory_order_relaxed);
    result.jitter = {std::bit_cast<float>(uint32_t(jitter)), std::bit_cast<float>(uint32_t(jitter >> 32)),
                     slot.jitterSource.load(std::memory_order_relaxed)};
    result.frameExtFlags = slot.frameExtFlags.load(std::memory_order_relaxed);
    result.sparseFloor = slot.sparseFloor.load(std::memory_order_relaxed);
    return slot.unchanged(sequence) ? result : Snapshot{};
}

bool AuxUdpReceiver::copy(unsigned index, const Snapshot& snapshot, std::span<uint8_t> cells) const {
    if (index >= slots || !snapshot || (snapshot.sequence & 1) ||
        snapshot.entry.bytes > maxPayload || cells.size() != snapshot.entry.bytes) return false;
    const auto& slot = impl_->ring[index];
    if (slot.sequence.load(std::memory_order_acquire) != snapshot.sequence) return false;
    loadWords(slot.cells, cells);
    return slot.unchanged(snapshot.sequence);
}

bool AuxUdpReceiver::copySparse(unsigned index, const Snapshot& snapshot, std::span<SparseBgCell> cells) const {
    if (index >= slots || !snapshot || (snapshot.sequence & 1) || !(snapshot.entry.flags & FLAG_HAS_SPARSE_BG) ||
        !snapshot.sparseCount || snapshot.sparseCount > maxSparse || cells.size() != snapshot.sparseCount) return false;
    const auto& slot = impl_->ring[index];
    if (slot.sequence.load(std::memory_order_acquire) != snapshot.sequence) return false;
    loadWords(slot.sparse, {reinterpret_cast<uint8_t*>(cells.data()), cells.size_bytes()});
    return slot.unchanged(snapshot.sequence);
}

bool AuxUdpReceiver::copyUiMask(unsigned index, const Snapshot& snapshot, std::span<uint32_t> words) const {
    if (index != snapshot.entry.frame % slots || !snapshot || (snapshot.sequence & 1) ||
        !snapshot.hasUiMask || !(snapshot.entry.flags & FLAG_HAS_UI_MASK) || words.size() != uiWords)
        return false;
    const auto& slot = impl_->ring[index];
    if (slot.sequence.load(std::memory_order_acquire) != snapshot.sequence) return false;
    loadWords(slot.uiMask, {reinterpret_cast<uint8_t*>(words.data()), words.size_bytes()});
    return slot.unchanged(snapshot.sequence);
}

} // namespace veyra::pipeline::aux
