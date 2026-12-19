#include "vga3_codec.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <vector>

namespace {

constexpr uint32_t width = vga3::legacy_width;
constexpr uint32_t height = vga3::legacy_height;
constexpr uint32_t cell_count = width * height;
using Cells = std::vector<vga3::Cell>;
using Bytes = std::vector<uint8_t>;
// Scratch for every encoder call. It is 352 KB: too much stack once the tests inline.
vga3::Workspace scratch;

void require(bool ok, const char* message)
{
    if (!ok)
        throw std::runtime_error(message);
}

uint16_t get_be16(const uint8_t* p)
{
    return uint16_t(uint16_t(p[0]) << 8 | p[1]);
}

uint32_t get_be32(const uint8_t* p)
{
    return uint32_t(get_be16(p)) << 16 | get_be16(p + 2);
}

uint32_t get_le32(const uint8_t* p)
{
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

uint16_t restore_delta(uint16_t encoded, uint16_t previous)
{
    const int magnitude = encoded / 2;
    const int signed_delta = (encoded & 1) ? -magnitude - 1 : magnitude;
    return uint16_t(previous + signed_delta);
}

void append16(Bytes& out, uint16_t value)
{
    out.push_back(uint8_t(value));
    out.push_back(uint8_t(value >> 8));
}

void test_zigzag()
{
    for (uint32_t d = 0; d <= 65535; ++d)
    {
        const int magnitude = d < 32768 ? int(d) : int(d) - 65536;
        const uint16_t expected = uint16_t(magnitude >= 0 ? 2 * magnitude : -2 * magnitude - 1);
        const uint16_t previous = uint16_t(d * 40503u + 47323u);
        const uint16_t current = uint16_t(previous + d);
        const uint16_t code = vga3::zigzag_delta(current, previous);
        require(code == expected && restore_delta(code, previous) == current &&
                restore_delta(vga3::zigzag_delta(uint16_t(d), 0), 0) == d,
                "ZigZag must be lossless over every signed delta and uint16 value");
    }
    require(vga3::zigzag_delta(0, 65535) == 2 && vga3::zigzag_delta(65535, 0) == 1,
            "ZigZag wraparound");
    std::puts("ZigZag exhaustive deltas=65536 unsignedValues=65536 failures=0");
}

Cells gradient_scene()
{
    Cells scene(cell_count);
    for (uint32_t y = 0; y < height; ++y)
        for (uint32_t x = 0; x < width; ++x)
        {
            auto& cell = scene[y * width + x];
            cell.w0 = uint16_t((int(x) - 160) * 9 + int(y)) +
                      (uint32_t(uint16_t((int(y) - 90) * 13 - int(x))) << 16);
            cell.w1 = (1100 + 97 * x + 31 * y) | ((2000 + 29 * x + 17 * y) << 16);
        }
    return scene;
}

struct MotionDepth {
    uint32_t mv;
    uint16_t depth;
};

MotionDepth project(uint32_t x, uint32_t y, double metres, bool foreground)
{
    constexpr double rw = 1920.0, rh = 1080.0;
    const double focal = 0.5 * rh / std::tan(1.05 / 2);
    const double px = (x + .5) * rw / width - rw / 2;
    const double py = (y + .5) * rh / height - rh / 2;
    const double cx = px / focal * metres;
    const double cy = py / focal * metres;
    const double yaw = 0.021, roll = -0.014;
    const double vx = std::cos(yaw) * cx + std::sin(yaw) * metres;
    const double vz = -std::sin(yaw) * cx + std::cos(yaw) * metres + 0.065;
    const double rx = std::cos(roll) * vx - std::sin(roll) * cy + (foreground ? 0.038 : -0.025);
    const double ry = std::sin(roll) * vx + std::cos(roll) * cy + 0.017;
    const uint16_t mx = uint16_t(int(std::lround((focal * rx / vz - px) * 16)));
    const uint16_t my = uint16_t(int(std::lround((focal * ry / vz - py) * 16)));
    return {uint32_t(mx) | (uint32_t(my) << 16), uint16_t(std::lround(.05 / metres * 65535))};
}

Cells projection_scene()
{
    Cells scene(cell_count);
    for (uint32_t y = 0; y < height; ++y)
        for (uint32_t x = 0; x < width; ++x)
        {
            const auto far = project(x, y, 5.0 + 0.015 * x + 0.04 * y, false);
            const auto near = project(x, y, 1.3 + 0.003 * x + 0.002 * y, true);
            const double ellipse = std::pow((double(x) - 159) / 55, 2) + std::pow((double(y) - 88) / 62, 2);
            const auto closest = ellipse < 1.0 ? near : far;
            const auto light = uint32_t((0.5 + 0.2 * std::sin(x / 17.0) + 0.21 * std::cos(y / 11.0)) * 16383);
            scene[y * width + x] = {closest.mv, uint32_t(closest.depth) | (light << 16), far.mv, far.depth};
        }
    return scene;
}

Cells read_mvex(const std::filesystem::path& path)
{
    std::ifstream file(path, std::ios::binary);
    std::array<uint8_t, 64> header{};
    require(bool(file.read(reinterpret_cast<char*>(header.data()), std::streamsize(header.size()))) &&
            std::memcmp(header.data(), "MVEX", 4) == 0 && get_le32(header.data() + 4) == 1 &&
            get_le32(header.data() + 24) == width && get_le32(header.data() + 28) == height,
            "expected a 320x180 MVEX v1 snapshot");
    Bytes raw(size_t(cell_count) * 8);
    require(bool(file.read(reinterpret_cast<char*>(raw.data()), std::streamsize(raw.size()))) &&
            file.peek() == std::ifstream::traits_type::eof(), "MVEX snapshot data size");
    Cells scene(cell_count);
    for (uint32_t i = 0; i < cell_count; ++i)
    {
        scene[i].w0 = get_le32(raw.data() + size_t(i) * 8);
        scene[i].w1 = get_le32(raw.data() + size_t(i) * 8 + 4);
    }
    return scene;
}

Bytes read_block(const uint8_t*& pos, const uint8_t* limit, size_t expected)
{
    require(limit - pos >= 8, "block header extent");
    const size_t raw = get_be32(pos);
    const size_t packed = get_be32(pos + 4);
    pos += 8;
    require(raw == expected && packed < raw && size_t(limit - pos) >= (packed ? packed : raw), "block size");
    Bytes bytes(raw);
    if (!packed)
        std::copy_n(pos, raw, bytes.begin());
    else
        require(LZ4_decompress_safe(reinterpret_cast<const char*>(pos), reinterpret_cast<char*>(bytes.data()),
                                    int(packed), int(raw)) == int(raw), "LZ4 block round trip");
    pos += packed ? packed : raw;
    return bytes;
}

Bytes decode_primary(const uint8_t* pos, const uint8_t* limit, bool zigzag,
                     uint32_t gw = width, uint32_t gh = height)
{
    Bytes output;
    output.reserve(gw * gh * 6);
    for (uint32_t y = 0; y < gh; y += vga3::strip_rows)
    {
        const uint32_t count = gw * std::min(vga3::strip_rows, gh - y);
        const Bytes planes = read_block(pos, limit, count * 6);
        std::array<uint16_t, 3> previous{};
        for (uint32_t i = 0; i < count; ++i)
        {
            if (i % gw == 0)
                previous.fill(0);
            for (uint32_t c = 0; c < previous.size(); ++c)
            {
                const uint16_t word = uint16_t(planes[2 * c * count + i] |
                    (uint16_t(planes[(2 * c + 1) * count + i]) << 8));
                const uint16_t value = zigzag ? restore_delta(word, previous[c]) : uint16_t(word ^ previous[c]);
                append16(output, value);
                previous[c] = value;
            }
        }
    }
    require(pos == limit, "primary block exact length");
    return output;
}

Bytes expected_primary(const Cells& cells)
{
    Bytes raw;
    raw.reserve(cells.size() * 6);
    for (const auto& cell : cells)
    {
        append16(raw, uint16_t(cell.w0));
        append16(raw, uint16_t(cell.w0 >> 16));
        append16(raw, uint16_t(cell.w1));
    }
    return raw;
}

void write_bytes(const std::filesystem::path& path, const uint8_t* data, size_t size)
{
    std::ofstream file(path, std::ios::binary);
    file.write(reinterpret_cast<const char*>(data), std::streamsize(size));
    require(bool(file), "write fixture");
}

using UiWords = std::vector<uint32_t>;

void test_ui(const Cells& cells, const Bytes& v3, vga3::Payload prefix, bool noisy,
             const std::filesystem::path* directory)
{
    vga3::Workspace& workspace = scratch;
    Bytes wire(vga3::max_payload + 1, 0x96u);
    const auto encode = [&](const uint32_t* mask, size_t capacity) {
        return vga3::encode_vga4_payload(cells.data(), width, height, wire.data(), capacity, workspace, mask);
    };
    const auto empty = encode(nullptr, vga3::max_payload);
    require(empty.bytes == prefix.bytes && empty.flags == prefix.flags &&
            !std::memcmp(wire.data(), v3.data(), prefix.bytes), "maskless VGA4 preserves VGA3 bytes");

    UiWords words(vga3::ui_raw_bytes / sizeof(uint32_t));
    uint32_t seed = 0x69412477u;
    for (unsigned y = 0; y < vga3::ui_height; ++y)
        for (unsigned x = 0; x < vga3::ui_width; x += 16)
        {
            // Text-like strips on the scoreboard and a translucent minimap.
            seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5;
            const bool text = x >= 672 && x < 928 && y >= 24 && y < 104 && (y % 12) < 8;
            const bool map = x >= 32 && x < 160 && y >= 390 && y < 510;
            words[(y * vga3::ui_width + x) / 16] = noisy || text ? seed : map ? 0x55555555u : 0u;
        }
    words.front() = 0xe41b72c9u;
    words.back() = 0xc0000000u;
    const auto result = encode(words.data(), vga3::max_payload);
    require(result.bytes > prefix.bytes + 16 && result.bytes <= vga3::max_payload && wire.back() == 0x96u &&
            result.flags == (prefix.flags | 0x10u) && get_be16(wire.data()) == (get_be16(v3.data()) | 8u) &&
            !std::memcmp(wire.data()+2, v3.data()+2, prefix.bytes-2), "VGA4 flags and VGA3 sections");
    const uint8_t* p = wire.data() + prefix.bytes;
    require(get_be16(p) == 960 && get_be16(p+2) == 540 && get_be16(p+4) == 2 && get_be16(p+6) == 0,
            "VGA4 UI header");
    p += 8;
    const auto compressed = get_be32(p+4);
    const auto* end = wire.data() + result.bytes;
    const auto raw = read_block(p, end, 129600);
    require(p == end && (noisy ? compressed == 0 : compressed > 0 && compressed < 10240),
            "VGA4 UI compression or raw fallback");
    for (size_t i = 0; i < words.size(); ++i)
        require(get_le32(raw.data()+4*i) == words[i], "VGA4 little-endian UI words");
    if (directory && !noisy)
    {
        write_bytes(*directory / "vga4-payload.bin", wire.data(), result.bytes);
        write_bytes(*directory / "vga4-ui.bin", raw.data(), raw.size());
    }
    std::printf("VGA4 sparse=%u uiRaw=%zu uiCompressed=%u payload=%zu capacity=%zu words=%zu exact\n",
                unsigned(get_be16(wire.data()+2)), raw.size(), compressed, result.bytes, vga3::max_payload, words.size());
    if (noisy)
    {
        // Materialize every block in raw mode at once. Real sparse index
        // deltas often compress even with incompressible motion and UI.
        const size_t start = 8 + vga3::fingerprint_bytes;
        Bytes full(wire.begin(), wire.begin() + start);
        const uint8_t* source = wire.data() + start;
        const auto append_raw = [&](size_t size) {
            const auto decoded = read_block(source, end, size);
            const auto offset = full.size();
            full.resize(offset + 8);
            vga3::store_be32(full.data() + offset, uint32_t(size));
            full.insert(full.end(), decoded.begin(), decoded.end());
        };
        for (unsigned y = 0; y < height; y += vga3::strip_rows)
            append_raw(width * std::min(vga3::strip_rows, height-y) * 6);
        vga3::store_be32(full.data()+4, uint32_t(full.size()-start));
        append_raw(vga3::legacy_sparse_limit * 9);
        require(source == wire.data()+prefix.bytes, "VGA4 exact sparse extent");
        full.insert(full.end(), source, end);
        require(full.size() == vga3::max_payload &&
                decode_primary(full.data()+start,full.data()+start+get_be32(full.data()+4),true) == expected_primary(cells),
                "VGA4 maximum raw payload and exact primary");
        std::printf("VGA4 all-raw payload=%zu datagrams=%zu\n",full.size(),(full.size()+1139)/1140);
        wire[result.bytes-1] = 0xee;
        require(!encode(words.data(), result.bytes-1).bytes && wire[result.bytes-1] == 0xee,
                "VGA4 undersized output rejected without overflow");
    }
}

void test_payload(Cells cells, uint32_t qualifying, const std::filesystem::path* directory)
{
    std::vector<uint32_t> eligible;
    for (uint32_t i = 0; i < qualifying; ++i)
    {
        const uint32_t idx = i * 7u;
        // Distinct far values, including signed Q4 motion and zero / infinite Z.
        cells[idx].w2 = uint32_t(uint16_t(61 - int(i % 352))) | (uint32_t(uint16_t(int(i % 250) - 130)) << 16);
        cells[idx].w3 = (cells[idx].w3 & 0xfff0ffffu) | ((i % 15u + 1u) << 16) | vga3::cell_has_sparse_bg;
        if (i % 3 == 0)
            cells[idx].w3 &= ~0xffffu;
        eligible.push_back(idx);
    }

    vga3::Workspace& workspace = scratch;
    Bytes wire(vga3::max_payload + 1, 0x96u);
    const auto payload = vga3::encode_vga3_payload(cells.data(), width, height, wire.data(),
                                                  wire.size() - 1, workspace);
    const uint16_t wanted_count = uint16_t(std::min(qualifying, vga3::legacy_sparse_limit));
    require(payload.bytes && wire.back() == 0x96u && payload.flags == (wanted_count ? 0x0c : 0x04),
            "VGA3 output size / flags / capacity");
    require(get_be16(wire.data()) == (wanted_count ? 7 : 3) &&
            get_be16(wire.data() + 2) == wanted_count, "VGA3 subheader");
    const auto* fp = wire.data() + 8;
    for (uint32_t y = 0; y < 9; ++y)
        for (uint32_t x = 0; x < 16; ++x)
        {
            double mean = 0;
            for (uint32_t fy = 0; fy < 20; ++fy)
                for (uint32_t fx = 0; fx < 20; ++fx)
                    mean += (cells[(20 * y + fy) * width + 20 * x + fx].w1 >> 16) & 16383u;
            require(fp[y * 16 + x] == uint8_t(std::lround(mean * 255.0 / (400.0 * 16383))),
                    "VGA3 fingerprint matches the rounded block mean");
        }

    const auto* primary = fp + vga3::fingerprint_bytes;
    const auto* sparse = primary + get_be32(wire.data() + 4);
    const auto* end = wire.data() + payload.bytes;
    require(sparse <= end, "primary length is bounded");
    const Bytes raw = expected_primary(cells);
    require(decode_primary(primary, sparse, true) == raw, "lossless VGA3 primary round trip");

    Bytes sparse_reference;
    if (wanted_count)
    {
        const auto planes = read_block(sparse, end, 9u * wanted_count);
        uint32_t index = 0;
        const auto plane16 = [&](uint32_t plane, uint32_t i) {
            return uint16_t(planes[plane * wanted_count + i] |
                            (uint16_t(planes[(plane + 1) * wanted_count + i]) << 8));
        };
        for (uint32_t i = 0; i < wanted_count; ++i)
        {
            index += plane16(0, i);
            const uint32_t selected = ((i + 1) * qualifying + wanted_count - 1) / wanted_count - 1;
            require(index == eligible[selected], "bounded sorted sparse sampling");
            const auto& cell = cells[index];
            require(plane16(2, i) == uint16_t(cell.w2) && plane16(4, i) == uint16_t(cell.w2 >> 16) &&
                    plane16(6, i) == uint16_t(cell.w3) && planes[8 * wanted_count + i] == ((cell.w3 >> 16) & 15),
                    "paired far motion, depth and quadrant round trip");
            append16(sparse_reference, uint16_t(index));
            append16(sparse_reference, uint16_t(index >> 16));
            append16(sparse_reference, uint16_t(cell.w2));
            append16(sparse_reference, uint16_t(cell.w2 >> 16));
            append16(sparse_reference, uint16_t(cell.w3));
            append16(sparse_reference, uint16_t((cell.w3 >> 16) & 15));
        }
    }
    require(sparse == end, "VGA3 payload exact length");
    std::printf("VGA3 grid=%ux%u sparseCandidates=%u sparseEmitted=%u payloadBytes=%zu\n",
                width, height, qualifying, wanted_count, payload.bytes);

    if (directory)
    {
        write_bytes(*directory / "vga3-payload.bin", wire.data(), payload.bytes);
        write_bytes(*directory / "vga3-primary.bin", raw.data(), raw.size());
        write_bytes(*directory / "vga3-fingerprint.bin", fp, vga3::fingerprint_bytes);
        write_bytes(*directory / "vga3-sparse.bin", sparse_reference.data(), sparse_reference.size());
    }
    test_ui(cells, wire, payload, false, directory);
    if (qualifying > vga3::legacy_sparse_limit)
        test_ui(cells, wire, payload, true, nullptr);
}

// Independent of vga3::sparse_rank: four times the squared motion difference
// of a mixed cell's layers in render pixels, capped at 16 bits.
uint32_t reference_rank(const vga3::Cell& cell)
{
    const double dx = (int16_t(cell.w0) - int16_t(cell.w2)) / 16.0;
    const double dy = (int16_t(cell.w0 >> 16) - int16_t(cell.w2 >> 16)) / 16.0;
    return uint32_t(std::min(std::floor(4.0 * (dx * dx + dy * dy)), 65535.0));
}

// The cells a VGA5 map sends: all of them, or the limit highest ranks with an
// even subset, in wire order, of the one rank that does not fit entirely.
std::vector<uint32_t> reference_sparse(const Cells& cells, uint32_t limit, uint32_t& floor)
{
    std::vector<uint32_t> mixed, ranks;
    for (uint32_t i = 0; i < cells.size(); ++i)
        if ((cells[i].w3 >> 16) != 0xffffu)
            mixed.push_back(i);
    floor = 0;
    if (mixed.size() <= limit)
        return mixed;
    for (const auto index : mixed)
        ranks.push_back(reference_rank(cells[index]));
    auto sorted = ranks;
    std::sort(sorted.begin(), sorted.end(), std::greater<>());
    const uint32_t tie = sorted[limit];
    const auto above = uint32_t(std::count_if(ranks.begin(), ranks.end(), [tie](uint32_t r) { return r > tie; }));
    const auto total = uint32_t(std::count(ranks.begin(), ranks.end(), tie));
    floor = std::min(tie + 1, 0xffffu);
    std::vector<uint32_t> kept;
    uint64_t accumulator = 0;
    for (size_t i = 0; i < mixed.size(); ++i)
    {
        if (ranks[i] < tie)
            continue;
        if (ranks[i] == tie)
        {
            accumulator += limit - above;
            if (accumulator < total)
                continue;
            accumulator -= total;
        }
        kept.push_back(mixed[i]);
    }
    require(kept.size() == limit, "reference keeps exactly the limit");
    return kept;
}

void test_vga5(uint32_t gw, uint32_t gh, uint32_t hits, bool ui, const std::filesystem::path* directory = nullptr,
               uint32_t limit = vga3::v5_sparse_limit)
{
    static_assert(vga3::max_width == 640 && vga3::max_height == 360 && vga3::v5_sparse_limit == 12288);
    static_assert(vga3::v55_sparse_limit == 32768 && vga3::max_vga55_payload == 1872730);
    static_assert(vga3::v5_width == 480 && vga3::v5_height == 270 && vga3::strip_rows == 32);
    Cells cells(gw * gh);
    for (uint32_t i = 0; i < cells.size(); ++i)
    {
        const uint32_t x = i % gw, y = i / gw;
        // Constant luma per fingerprint tile, including both w1 status bits.
        const uint32_t luma = 16383u - (y * 9 / gh * 16 + x * 16 / gw) * 113u;
        cells[i] = {uint16_t(x * 23 - y) | (uint32_t(uint16_t(y * 31 - x)) << 16),
                    uint16_t(i * 17) | (luma << 16) | ((i & 3u) << 30), 0, 0xffff0123u};
    }
    // A zero mask is valid. Only the full 0xffff high word means no entry.
    // Span the last partial strip at 480x270, keeping the 640x360 fixture stable.
    const uint32_t wide_delta = std::min(200000u, gw * gh - hits + 1);
    const auto index_of = [wide_delta](uint32_t ordinal) { return ordinal ? wide_delta + ordinal - 1 : 0u; };
    for (uint32_t i = 0; i < hits; ++i)
    {
        auto& cell = cells.at(index_of(i));
        const uint32_t mask = !i ? 0u : i <= 16 ? 1u << (i - 1) : 0xa55au;
        cell.w2 = uint16_t(71 - int(i)) | (uint32_t(uint16_t(int(i) - 320)) << 16);
        cell.w3 = uint16_t(i * 9) | (mask << 16);
    }

    vga3::Workspace& workspace = scratch;
    UiWords words(vga3::ui_raw_bytes / 4, 0x1be4e41bu);
    words.front() = 0x80000002u;
    words.back() = 0xc0000000u;
    const size_t capacity = limit == vga3::v5_sparse_limit ? vga3::max_vga5_payload :
                                                             vga3::max_vga55_payload - vga3::frame_ext55_bytes;
    Bytes wire(capacity + 1, 0x96);
    require(!vga3::encode_primary_strips<false>(cells.data(), gw, gh, wire.data(), wire.size(), workspace) &&
            !vga3::encode_vga3_payload(cells.data(), gw, gh, wire.data(), wire.size(), workspace).bytes &&
            !vga3::encode_vga4_payload(cells.data(), gw, gh, wire.data(), wire.size(), workspace, nullptr).bytes,
            "legacy encoders reject enlarged grid");
    const auto payload = vga3::encode_vga5_payload(cells.data(), gw, gh, wire.data(), wire.size()-1,
                                                   workspace, ui ? words.data() : nullptr, limit);
    const uint32_t count = std::min(hits, limit);
    const bool truncated = hits > limit;
    uint32_t floor = 0;
    const auto kept = reference_sparse(cells, limit, floor);
    require(payload.bytes && payload.bytes <= capacity && wire.back() == 0x96 &&
            payload.flags == (0x24u | (count ? 8u : 0u) | (ui ? 16u : 0u) | (truncated ? 64u : 0u)) &&
            get_be16(wire.data()) == (0x13u | (count ? 4u : 0u) | (ui ? 8u : 0u) | (truncated ? 32u : 0u)) &&
            get_be16(wire.data()+2) == count, "VGA5 sizes, sparse flags and truncation boundary");
    require(payload.sparse_hits == hits && payload.sparse_floor == floor && (floor != 0) == truncated &&
            kept.size() == count, "VGA5 mixed cell count and the floor of a truncated map");
    const uint8_t* fp = wire.data()+8;
    for (unsigned i = 0; i < 144; ++i)
        require(fp[i] == uint8_t(std::lround((16383u - i*113u) * 255.0 / 16383.0)), "VGA5 bright luma mean");
    const auto* primary = fp + 144;
    const auto* end = wire.data() + payload.bytes;
    require(get_be32(wire.data()+4) <= size_t(end-primary), "VGA5 primary length");
    const auto* pos = primary + get_be32(wire.data()+4);
    const auto raw = expected_primary(cells);
    require(decode_primary(primary, pos, true, gw, gh) == raw, "VGA5 lossless primary including partial last strip");
    Bytes reference;
    uint32_t max_delta = 0, seen_bits = 0, kept_delta = 0, kept_bits = 0;
    for (uint32_t i = 0; i < count; ++i)
    {
        kept_delta = std::max(kept_delta, kept[i] - (i ? kept[i-1] : 0u));
        kept_bits |= cells[kept[i]].w3 >> 16;
    }
    if (count)
    {
        const auto planes = read_block(pos, end, count * 11);
        uint32_t index = 0;
        for (uint32_t i = 0; i < count; ++i)
        {
            const auto word = [&](unsigned plane) {
                return uint32_t(planes[plane * count + i]) | (uint32_t(planes[(plane + 1) * count + i]) << 8);
            };
            const uint32_t delta = word(0) | (uint32_t(planes[2 * count + i]) << 16);
            max_delta = std::max(max_delta, delta);
            index += delta;
            require((!i || delta) && index == kept[i], "VGA5 24-bit sorted sparse index");
            const auto& cell = cells.at(index);
            require((word(3) | (word(5) << 16)) == cell.w2 && (word(7) | (word(9) << 16)) == cell.w3 &&
                    word(9) != 0xffffu, "VGA5 exact signed motion, depth and mask16");
            seen_bits |= word(9);
            for (const auto value : {index, cell.w2, cell.w3})
            {
                append16(reference, uint16_t(value));
                append16(reference, uint16_t(value >> 16));
            }
        }
        // A ranked map may drop the first cell or a single-bit mask.
        require(max_delta == kept_delta && seen_bits == kept_bits &&
                (truncated || (max_delta > 65535 && seen_bits == 0xffffu)), "VGA5 wide delta and all mask bits");
    }
    if (ui)
    {
        require(end-pos >= 16 && get_be16(pos) == 960 && get_be16(pos+2) == 540 && get_be16(pos+4) == 2 &&
                get_be16(pos+6) == 0, "VGA5 UI header");
        pos += 8;
        const auto unpacked = read_block(pos, end, 129600);
        require(!std::memcmp(unpacked.data(), words.data(), unpacked.size()), "VGA5 exact UI bytes");
        if (directory)
        {
            write_bytes(*directory / "vga5-payload.bin", wire.data(), payload.bytes);
            write_bytes(*directory / "vga5-primary.bin", raw.data(), raw.size());
            write_bytes(*directory / "vga5-fingerprint.bin", fp, 144);
            write_bytes(*directory / "vga5-sparse.bin", reference.data(), reference.size());
            write_bytes(*directory / "vga5-ui.bin", unpacked.data(), unpacked.size());
        }
    }
    require(pos == end, "VGA5 exact payload length");
    std::printf("VGA5 grid=%ux%u strips=%u lastRows=%u hits=%u limit=%u sparse=%u truncated=%d floor=%u maxDelta=%u "
                "bits=%04x ui=%d payload=%zu exact\n", gw, gh, (gh + 31) / 32, (gh - 1) % 32 + 1, hits, limit, count,
                truncated, floor, max_delta, seen_bits, ui, payload.bytes);
}

// Independent reference: remove the reserved entries from the contest,
// sort only sky, then merge the survivors in wire order.
std::vector<uint32_t> reference_sky_budget(Cells cells, uint32_t budget, uint32_t& floor)
{
    std::vector<uint32_t> kept;
    for (uint32_t i = 0; i < cells.size(); ++i)
        if ((cells[i].w3 >> 16) != 0xffffu && uint16_t(cells[i].w3))
        {
            kept.push_back(i);
            cells[i].w3 |= 0xffff0000u;
        }
    if (!budget)
        floor = 0xffffu;
    else
    {
        const auto sky = reference_sparse(cells, budget, floor);
        kept.insert(kept.end(), sky.begin(), sky.end());
        std::sort(kept.begin(), kept.end());
    }
    return kept;
}

void test_sky_budget(const std::filesystem::path* directory)
{
    constexpr uint32_t gw = 480, gh = 270, limit = vga3::v56_sparse_limit;
    static_assert(limit == 16384 && vga3::frame_ext55_bytes == 10 && vga3::frame_ext55_version == 2);
    Bytes wire(vga3::max_vga56_payload), baseline(wire.size());
    for (const auto [solid, sky] : {std::pair{4000u, 12000u}, {4096u, 12288u}, {4096u, 20000u},
                                   {0u, 22000u}, {limit - 1, 5000u}, {limit, 5000u}, {limit + 1, 5000u}})
    {
        Cells cells(gw * gh, vga3::Cell{0, 0x400u, 0, 0xffff0000u});
        const uint32_t hits = solid + sky, count = std::min(limit, hits);
        for (uint32_t i = 0; i < hits; ++i)
        {
            // Interleave low-rank solid cells with higher, often tied sky ranks.
            const uint32_t idx = (i * 37) % (gw * gh);
            cells[idx] = {i < solid ? 32u : 48u + (i % 31) * 16u, 0x400u | ((i % 4) << 30), 0,
                          0x0f0f0000u | uint32_t(i < solid)};
        }
        const bool cut = hits > limit, sky_only = cut && solid <= limit;
        uint32_t floor = 0;
        const auto ranked = reference_sparse(cells, limit, floor);
        auto legacy = vga3::encode_vga5_payload(cells.data(), gw, gh, baseline.data(), baseline.size(), scratch,
                                                nullptr, limit, true);
        legacy = vga3::append_frame_ext(legacy, baseline.data(), baseline.size(), {0,0,2,2});
        require(legacy.bytes && !legacy.ext_flags && !baseline[legacy.bytes-5] && legacy.sparse_floor == floor,
                "vga56 keeps the unified floor and reserved byte");
        if (cut)
        {
            // Reconstruct the VGA5.7 bytes without invoking ranked encoding:
            // keep only the independently sorted winners, then state truncation.
            Cells selected = cells;
            for (auto& c : selected) c.w3 |= 0xffff0000u;
            for (auto i : ranked) selected[i].w3 = cells[i].w3;
            auto old = vga3::encode_vga5_payload(selected.data(), gw, gh, wire.data(), wire.size(), scratch,
                                                 nullptr, limit, true);
            old.flags |= vga3::has_sparse_truncated;
            old.sparse_floor = uint16_t(floor);
            wire[1] |= 0x20u;
            old = vga3::append_frame_ext(old, wire.data(), wire.size(), {0,0,2,2});
            require(old.bytes == legacy.bytes && old.flags == legacy.flags &&
                    !std::memcmp(wire.data(), baseline.data(), legacy.bytes), "vga56 truncated VGA5.7 byte identity");
        }
        auto payload = vga3::encode_vga5_payload(cells.data(), gw, gh, wire.data(), wire.size(), scratch,
                                                 nullptr, limit, true, true);
        const auto expected = sky_only ? reference_sky_budget(cells, limit - solid, floor) : ranked;
        require(payload.bytes && payload.sparse_hits == hits && get_be16(wire.data() + 2) == count &&
                bool(payload.flags & vga3::has_sparse_truncated) == cut && payload.sparse_floor == floor &&
                payload.ext_flags == (sky_only ? vga3::frame_ext_flag_sky_only_trunc : 0), "VGA5.8 budget and flag");
        const auto* pos = wire.data() + 8 + vga3::fingerprint_bytes + get_be32(wire.data() + 4);
        const auto planes = read_block(pos, wire.data() + payload.bytes, count * 11 + vga3::sparse_hint_bytes(count));
        uint32_t index = 0, retained = 0;
        std::vector<bool> sent(cells.size());
        for (uint32_t i = 0; i < count; ++i)
        {
            index += planes[i] | (uint32_t(planes[count+i]) << 8) | (uint32_t(planes[2*count+i]) << 16);
            require(index == expected.at(i), "VGA5.8 ranked subset, ties and wire order");
            sent[index] = true;
            retained += !vga3::is_sky_backed(cells[index]);
            require(((planes[11*count+i/4] >> (2*(i%4))) & 3u) == (cells[index].w1 >> 30),
                    "VGA5.8 hint follows its selected cell");
        }
        require(!sky_only || retained == solid, "VGA5.8 retained all non-sky cells");
        for (uint32_t i = 0; i < cells.size(); ++i)
            if ((cells[i].w3 >> 16) != 0xffff && reference_rank(cells[i]) >= floor)
                require(sent[i], "VGA5.8 universal floor");
        const size_t offset = payload.bytes;
        const auto v1 = vga3::append_frame_ext(payload, wire.data(), wire.size(), {0,0,1,1});
        require(v1.bytes == offset + 8 && wire[offset+5] == 0, "VGA5.4 reserved byte stays zero");
        payload = vga3::append_frame_ext(payload, wire.data(), wire.size(), {0,0,2,2});
        require(payload.bytes == offset + 10 && wire[offset+5] == payload.ext_flags &&
                get_be16(wire.data()+offset+6) == floor && wire[offset+8] == 10 && wire[offset+9] == 2,
                "VGA5.8 FrameExt version 2");
        if (!sky_only)
            require(legacy.bytes == payload.bytes && !std::memcmp(wire.data(), baseline.data(), payload.bytes),
                    "VGA5.8 complete or combined map matches vga56 byte for byte");
        if (solid == 4096 && sky == 20000)
        {
            require(legacy.sparse_floor != payload.sparse_floor && retained == solid && payload.ext_flags == 1,
                    "only vga58 reserves the low-ranked foreground and signals sky-only truncation");
            if (directory)
            {
                write_bytes(*directory / "vga56-canopy.bin", baseline.data(), legacy.bytes);
                write_bytes(*directory / "vga58-payload.bin", wire.data(), payload.bytes);
            }
        }
        std::printf("PASS VGA5.8 solid=%u/%u sky=%u/%u floor=%u ext=%u\n", retained, solid, count-retained,
                    sky, floor, payload.ext_flags);
    }
}

// VGA5.5: foliage across the top of the frame cannot displace a limb below
// it. The limb's layers move 20 pixels apart, the foliage's 2 to 3.
void test_sparse_rank(const std::filesystem::path* directory)
{
    const uint32_t gw = vga3::v5_width, gh = vga3::v5_height, limit = vga3::v55_sparse_limit;
    Cells cells(gw * gh);
    const auto mixed = [](int near_q4, int far_q4) {
        return vga3::Cell{uint16_t(near_q4), 0x4b0u, uint16_t(far_q4), 0x0f0f0200u};
    };
    for (auto& cell : cells)
        cell = {0, 0x200u, 0, 0xffff0000u};
    // 100 rows of foliage, 48000 cells: 2 px in the left half and 3 px in the right.
    uint32_t slow = 0, fast = 0;
    for (uint32_t i = 0; i < 100 * gw; ++i)
    {
        const bool right = i % gw >= gw / 2;
        cells[i] = mixed(0, right ? 48 : 32);
        ++(right ? fast : slow);
    }
    // A limb in the last rows, after every foliage cell in wire order.
    std::vector<uint32_t> limb;
    for (uint32_t y = 220; y < 260; ++y)
        for (uint32_t x = 236; x < 244; ++x)
        {
            limb.push_back(y * gw + x);
            cells[limb.back()] = mixed(320, 0);
        }
    vga3::Workspace& workspace = scratch;
    Bytes wire(vga3::max_vga55_payload, 0x96);
    auto payload = vga3::encode_vga5_payload(cells.data(), gw, gh, wire.data(),
                                             wire.size() - vga3::frame_ext55_bytes, workspace, nullptr, limit);
    // 3 px is rank 36 and 2 px is rank 16: every 3 px cell fits, the 2 px cells do not.
    const uint32_t rest = limit - fast - uint32_t(limb.size());
    require(reference_rank(mixed(0, 48)) == 36 && reference_rank(mixed(0, 32)) == 16 &&
            vga3::sparse_rank(mixed(320, 0)) == 1600 && vga3::sparse_rank(mixed(-32767, 32767)) == 0xffffu,
            "sparse rank is four times the squared difference in pixels");
    require(payload.bytes && (payload.flags & vga3::has_sparse_truncated) && get_be16(wire.data() + 2) == limit &&
            payload.sparse_hits == slow + fast + limb.size() && payload.sparse_floor == 17,
            "a truncated map states the lowest rank it kept in full");
    uint32_t floor = 0, slow_kept = 0, fast_kept = 0, limb_kept = 0;
    const auto kept = reference_sparse(cells, limit, floor);
    for (const auto index : kept)
        ++(cells[index].w0 == 320u ? limb_kept : index % gw >= gw / 2 ? fast_kept : slow_kept);
    require(floor == 17 && limb_kept == limb.size() && fast_kept == fast && slow_kept == rest && rest < slow,
            "the highest ranks survive wherever they are in the frame");
    const uint8_t* pos = wire.data() + 8 + vga3::fingerprint_bytes + get_be32(wire.data() + 4);
    const auto planes = read_block(pos, wire.data() + payload.bytes, limit * 11);
    uint32_t index = 0, previous_slow = 0, widest = 0;
    for (uint32_t i = 0; i < limit; ++i)
    {
        index += uint32_t(planes[i]) | (uint32_t(planes[limit + i]) << 8) | (uint32_t(planes[2 * limit + i]) << 16);
        require(index == kept[i], "ranked cells keep wire order");
        if (index < 100 * gw && index % gw < gw / 2)
        {
            widest = std::max(widest, index - previous_slow);
            previous_slow = index;
        }
    }
    // 8448 of 24000 cells in 240-cell half rows: never more than three apart inside one.
    require(widest <= gw / 2 + 3, "the rank that does not fit is thinned evenly");

    const vga3::FrameExt ext{int16_t(1234), int16_t(-4321), 1, vga3::frame_ext55_version};
    const size_t before = payload.bytes;
    require(!vga3::append_frame_ext(payload, wire.data(), before + vga3::frame_ext55_bytes - 1, ext).bytes,
            "the VGA5.5 block needs ten bytes");
    payload = vga3::append_frame_ext(payload, wire.data(), wire.size(), ext);
    const uint8_t* block = wire.data() + before;
    require(payload.bytes == before + 10 && payload.bytes <= vga3::max_vga55_payload && (wire[1] & 0x40u) &&
            int16_t(get_be16(block)) == 1234 && int16_t(get_be16(block + 2)) == -4321 && block[4] == 1 &&
            block[5] == 0 && get_be16(block + 6) == 17 && block[8] == 10 && block[9] == 2,
            "VGA5.5 frame extension layout");
    if (directory)
    {
        Bytes reference;
        for (const auto cell : kept)
            for (const auto value : {cell, cells[cell].w2, cells[cell].w3})
            {
                append16(reference, uint16_t(value));
                append16(reference, uint16_t(value >> 16));
            }
        write_bytes(*directory / "vga55-payload.bin", wire.data(), payload.bytes);
        write_bytes(*directory / "vga55-sparse.bin", reference.data(), reference.size());
    }
    const vga3::FrameExt unknown{0, 0, 1, 3};
    payload.flags &= uint8_t(~vga3::has_frame_ext);
    require(!vga3::append_frame_ext(payload, wire.data(), wire.size(), unknown).bytes, "only versions 1 and 2 exist");

    // More cells at the cap than the limit holds: no rank is kept in full.
    for (uint32_t i = 0; i < 100 * gw; ++i)
        cells[i] = mixed(-32767, 32767);
    payload = vga3::encode_vga5_payload(cells.data(), gw, gh, wire.data(), wire.size(), workspace, nullptr, limit);
    require(payload.bytes && payload.sparse_floor == 0xffffu && get_be16(wire.data() + 2) == limit,
            "a map with no complete rank promises nothing");
    // The same frame within the VGA5.4 limit is ranked too, and a complete map states no floor.
    payload = vga3::encode_vga5_payload(cells.data(), gw, gh, wire.data(), wire.size(), workspace, nullptr);
    require(payload.bytes && payload.sparse_floor == 0xffffu && get_be16(wire.data() + 2) == vga3::v5_sparse_limit,
            "the VGA5.4 limit is the default");
    for (uint32_t i = limit; i < 100 * gw; ++i)
        cells[i].w3 = 0xffff0000u;
    payload = vga3::encode_vga5_payload(cells.data(), gw, gh, wire.data(), wire.size(), workspace, nullptr, limit + 1);
    require(!payload.bytes, "a limit above the VGA5.5 map is rejected");
    for (const auto index : limb)
        cells[index].w3 = 0xffff0000u;
    payload = vga3::encode_vga5_payload(cells.data(), gw, gh, wire.data(), wire.size(), workspace, nullptr, limit);
    require(payload.bytes && !(payload.flags & vga3::has_sparse_truncated) && payload.sparse_floor == 0 &&
            payload.sparse_hits == limit && get_be16(wire.data() + 2) == limit, "exactly the limit is a complete map");
    std::printf("VGA5.5 rank limit=%u foliage=%u+%u limb=%zu floor=17 thinned=%u/%u exact\n", limit, slow, fast,
                limb.size(), rest, slow);
}

// The rank is the motion difference alone. It knows neither depth nor place,
// so it does not prefer a character: 32768 cells of a background whose layers
// move 3 pixels apart fill the map, and the 320 cells of a character in front
// of it, whose layers move 2 pixels apart, are the ones left out. They are
// the cells that lose least without their far layer, and the floor says so.
void test_rank_is_motion_alone()
{
    const uint32_t gw = vga3::v5_width, gh = vga3::v5_height, limit = vga3::v55_sparse_limit;
    Cells cells(gw * gh);
    for (auto& cell : cells)
        cell = {0, 0x200u, 0, 0xffff0000u};
    // The character comes first in wire order and is the closest thing in the frame.
    std::vector<uint32_t> character;
    for (uint32_t y = 0; y < 40; ++y)
        for (uint32_t x = 236; x < 244; ++x)
        {
            character.push_back(y * gw + x);
            cells[character.back()] = {32, 0xf000u, 0, 0x0f0f0200u};
        }
    const uint32_t first = 100 * gw;
    for (uint32_t i = first; i < first + limit; ++i)
        cells[i] = {48, 0x4b0u, 0, 0x0f0f0200u};
    vga3::Workspace& workspace = scratch;
    Bytes wire(vga3::max_vga55_payload, 0x96);
    const auto payload = vga3::encode_vga5_payload(cells.data(), gw, gh, wire.data(),
                                                   wire.size() - vga3::frame_ext55_bytes, workspace, nullptr, limit);
    require(vga3::sparse_rank(cells[first]) == 36 && vga3::sparse_rank(cells[character[0]]) == 16 &&
            reference_rank(cells[first]) == 36 && reference_rank(cells[character[0]]) == 16,
            "3 px is rank 36 and 2 px is rank 16, whatever the depth");
    require(payload.bytes && (payload.flags & vga3::has_sparse_truncated) && get_be16(wire.data() + 2) == limit &&
            payload.sparse_hits == limit + character.size() && payload.sparse_floor == 17,
            "a background of rank 36 that fills the map states a floor of 17");
    uint32_t floor = 0;
    const auto kept = reference_sparse(cells, limit, floor);
    require(floor == 17 && kept.size() == limit && kept.front() == first && kept.back() == first + limit - 1,
            "the reference keeps the background and none of the character");
    const uint8_t* pos = wire.data() + 8 + vga3::fingerprint_bytes + get_be32(wire.data() + 4);
    const auto planes = read_block(pos, wire.data() + payload.bytes, limit * 11);
    uint32_t index = 0;
    for (uint32_t i = 0; i < limit; ++i)
    {
        index += uint32_t(planes[i]) | (uint32_t(planes[limit + i]) << 8) | (uint32_t(planes[2 * limit + i]) << 16);
        require(index == first + i, "every cell sent is a background cell, in wire order");
    }
    std::printf("VGA5.5 rank motion-only limit=%u background=%u@36 kept=%u character=%zu@16 kept=0 floor=17 exact\n",
                limit, limit, limit, character.size());
}

// The largest VGA5.5 payload: 640x360 noise with a full map. Only the index
// deltas of so dense a map still compress. VGA5.6 adds a plane of hints,
// which are noise too.
void test_vga55_bound(bool hints)
{
    const uint32_t gw = vga3::max_width, gh = vga3::max_height;
    Cells cells(gw * gh);
    uint32_t state = 0x9e3779b9u;
    const auto noise = [&state] {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        return state;
    };
    for (uint32_t i = 0; i < cells.size(); ++i)
    {
        cells[i] = {noise(), noise(), noise(), noise()};
        if (i % 7 || i / 7 >= vga3::v55_sparse_limit)
            cells[i].w3 |= 0xffff0000u;
        else if ((cells[i].w3 >> 16) == 0xffffu)
            cells[i].w3 ^= 0x10000u;
    }
    UiWords words(vga3::ui_raw_bytes / 4);
    for (auto& word : words)
        word = noise();
    vga3::Workspace& workspace = scratch;
    const size_t bound = hints ? vga3::max_vga56_payload : vga3::max_vga55_payload;
    Bytes wire(bound + 1, 0x96);
    auto payload = vga3::encode_vga5_payload(cells.data(), gw, gh, wire.data(), bound - vga3::frame_ext55_bytes,
                                             workspace, words.data(), vga3::v55_sparse_limit, hints);
    const uint32_t count = get_be16(wire.data() + 2);
    require(payload.bytes && count == vga3::v55_sparse_limit && payload.sparse_hits == count &&
            !(payload.flags & vga3::has_sparse_truncated) && payload.sparse_floor == 0 &&
            get_be16(wire.data()) == (hints ? 0x9fu : 0x1fu), "a full VGA5.5 map of noise encodes");
    const uint8_t* pos = wire.data() + 8 + vga3::fingerprint_bytes;
    const uint8_t* const end = wire.data() + payload.bytes;
    require(get_be32(wire.data() + 4) == vga3::max_primary_bytes, "incompressible strips are stored raw");
    pos += vga3::max_primary_bytes;
    const uint32_t sparse_packed = get_be32(pos + 4);
    const uint32_t sparse_raw = count * 11 + (hints ? vga3::sparse_hint_bytes(count) : 0u);
    const auto planes = read_block(pos, end, sparse_raw);
    // Deltas of seven fill three planes; the eight planes of motion, depth and mask are noise.
    require(sparse_packed > sparse_raw - count * 3 && sparse_packed < sparse_raw && planes[0] == 0 && planes[1] == 7,
            "only the index deltas of the sparse block compress");
    pos += 8;
    require(get_be32(pos + 4) == 0, "incompressible UI is stored raw");
    read_block(pos, end, uint32_t(vga3::ui_raw_bytes));
    const size_t raw = 8 + vga3::fingerprint_bytes + vga3::max_primary_bytes + 8 + sparse_raw + 16 + vga3::ui_raw_bytes;
    require(pos == end && payload.bytes == raw - (sparse_raw - sparse_packed), "VGA5.5 payload exact length");
    payload = vga3::append_frame_ext(payload, wire.data(), bound, {0, 0, 2, vga3::frame_ext55_version});
    require(payload.bytes && raw + vga3::frame_ext55_bytes == bound && wire.back() == 0x96 &&
            (bound + 1399) / 1400 <= 1344, "the payload bound and its 1400-byte fragments");
    std::printf("VGA5.%d bound sparse=%u payload=%zu allRaw=%zu fragments=%zu exact\n", hints ? 6 : 5, count,
                payload.bytes, bound, (bound + 1399) / 1400);
}

// VGA5.6: the hints of the cells a map sends close its sparse block, and all
// else is the VGA5.5 payload. The sender keeps 16384 cells of a larger map.
void test_hints(const std::filesystem::path* directory)
{
    static_assert(vga3::v56_sparse_limit == 16384 && vga3::sparse_hint_shift == 30 &&
                  vga3::section_sparse_hints == 0x80 && vga3::sparse_hint_bytes(5) == 2 &&
                  vga3::max_vga56_payload == vga3::max_vga55_payload + 8192);
    const uint32_t gw = vga3::v5_width, gh = vga3::v5_height, limit = vga3::v56_sparse_limit;
    const auto hint_of = [](uint32_t index) { return (index * 2654435761u) >> 30; };
    const auto mixed = [&](uint32_t index, int near_q4, int far_q4) {
        return vga3::Cell{uint16_t(near_q4), 0x4b0u | (0x1234u << 16) | (hint_of(index) << 30), uint16_t(far_q4),
                          0x0f0f0200u};
    };
    Cells cells(gw * gh);
    // Plain cells are sentinel, bad or neither: no hint is read from them.
    const auto clear = [&] {
        for (uint32_t i = 0; i < cells.size(); ++i)
            cells[i] = {0, 0x200u | ((i % 3u) << 30), 0, 0xffff0000u};
    };
    vga3::Workspace& workspace = scratch;
    Bytes plain(vga3::max_vga56_payload, 0x96), wire(vga3::max_vga56_payload, 0x69);
    const size_t capacity = wire.size() - vga3::frame_ext55_bytes;
    const auto encode = [&](Bytes& out, uint32_t sparse_limit, bool hints) {
        return vga3::encode_vga5_payload(cells.data(), gw, gh, out.data(), capacity, workspace, nullptr,
                                         sparse_limit, hints);
    };
    const auto hint_at = [](const Bytes& planes, uint32_t count, uint32_t i) {
        return uint32_t(planes[count * 11 + i / 4] >> (2 * (i % 4))) & 3u;
    };

    // No mixed cell: no block and no plane, whatever was asked for.
    clear();
    auto base = encode(plain, limit, false);
    auto payload = encode(wire, limit, true);
    require(base.bytes && payload.bytes == base.bytes && get_be16(wire.data()) == 0x13 &&
            !std::memcmp(plain.data(), wire.data(), base.bytes), "a map with no cell carries no hints");

    // Five cells, one of each hint and one more: the last byte holds one cell.
    for (uint32_t i = 0; i < 5; ++i)
        cells[1000 + 77 * i] = mixed(1000 + 77 * i, 320, 0);
    cells[1000].w1 = (cells[1000].w1 & 0x3fffffffu) | (3u << 30);
    cells[1000 + 77].w1 = (cells[1000 + 77].w1 & 0x3fffffffu) | (2u << 30);
    cells[1000 + 154].w1 = (cells[1000 + 154].w1 & 0x3fffffffu) | (1u << 30);
    cells[1000 + 231].w1 &= 0x3fffffffu;
    cells[1000 + 308].w1 |= 3u << 30;
    base = encode(plain, limit, false);
    payload = encode(wire, limit, true);
    size_t head = 8 + vga3::fingerprint_bytes + get_be32(wire.data() + 4);
    require(base.bytes && payload.bytes && get_be16(plain.data()) == 0x17 && get_be16(wire.data()) == 0x97 &&
            get_be16(wire.data() + 2) == 5 && payload.flags == base.flags && payload.flags == 0x2c &&
            !std::memcmp(plain.data() + 2, wire.data() + 2, head - 2),
            "hints are stated by the section mask alone, and leave the sections before them as they were");
    {
        const uint8_t* a = plain.data() + head;
        const uint8_t* b = wire.data() + head;
        const auto without = read_block(a, plain.data() + base.bytes, 55);
        const auto with = read_block(b, wire.data() + payload.bytes, 57);
        require(a == plain.data() + base.bytes && b == wire.data() + payload.bytes &&
                !std::memcmp(without.data(), with.data(), 55) && with[55] == 0x1b && with[56] == 0x03,
                "two bits a cell in wire order, four cells to a byte from bit 0, and zero after the last");
    }
    require(!vga3::encode_layers<false>(cells.data(), width, height, wire.data(), wire.size(), workspace,
                                        vga3::legacy_sparse_limit, true).bytes,
            "only VGA5 carries hints");

    // The frame of test_sparse_rank within the VGA5.6 limit: the limb's 320
    // cells of rank 1600, and 16064 of the 24000 foliage cells of rank 36.
    clear();
    uint32_t slow = 0, fast = 0;
    for (uint32_t i = 0; i < 100 * gw; ++i)
    {
        const bool right = i % gw >= gw / 2;
        cells[i] = mixed(i, 0, right ? 48 : 32);
        ++(right ? fast : slow);
    }
    std::vector<uint32_t> limb;
    for (uint32_t y = 220; y < 260; ++y)
        for (uint32_t x = 236; x < 244; ++x)
        {
            limb.push_back(y * gw + x);
            cells[limb.back()] = mixed(limb.back(), 320, 0);
        }
    base = encode(plain, limit, false);
    payload = encode(wire, limit, true);
    uint32_t floor = 0;
    const auto kept = reference_sparse(cells, limit, floor);
    require(base.bytes && payload.bytes && floor == 37 && base.sparse_floor == 37 && payload.sparse_floor == 37 &&
            payload.flags == base.flags && (payload.flags & vga3::has_sparse_truncated) &&
            payload.sparse_hits == slow + fast + limb.size() && get_be16(wire.data() + 2) == limit &&
            kept.size() == limit && get_be16(plain.data()) == 0x37 && get_be16(wire.data()) == 0xb7,
            "a VGA5.6 sender keeps 16384 cells and states the floor of the rest");
    head = 8 + vga3::fingerprint_bytes + get_be32(wire.data() + 4);
    require(payload.bytes > base.bytes && payload.bytes - base.bytes <= vga3::sparse_hint_bytes(limit) + 64 &&
            !std::memcmp(plain.data() + 2, wire.data() + 2, head - 2), "the plane costs at most a byte for four cells");
    uint32_t histogram[4] = {}, limb_kept = 0;
    {
        const uint8_t* a = plain.data() + head;
        const uint8_t* b = wire.data() + head;
        const auto without = read_block(a, plain.data() + base.bytes, limit * 11);
        const auto with = read_block(b, wire.data() + payload.bytes, limit * 11 + limit / 4);
        require(a == plain.data() + base.bytes && b == wire.data() + payload.bytes &&
                !std::memcmp(without.data(), with.data(), limit * 11), "the eleven planes are those of VGA5.5");
        for (uint32_t i = 0; i < limit; ++i)
        {
            require(hint_at(with, limit, i) == hint_of(kept[i]), "each cell sent keeps its own hint");
            ++histogram[hint_of(kept[i])];
            limb_kept += cells[kept[i]].w0 == 320u;
        }
    }
    require(limb_kept == limb.size() && histogram[0] && histogram[1] && histogram[2] && histogram[3],
            "every hint value crosses the wire");
    const size_t before = payload.bytes;
    payload = vga3::append_frame_ext(payload, wire.data(), wire.size(),
                                     {int16_t(-2222), int16_t(3333), 2, vga3::frame_ext55_version});
    require(payload.bytes == before + 10 && get_be16(wire.data()) == 0xf7 && get_be16(wire.data() + before + 6) == 37 &&
            wire[before + 8] == 10 && wire[before + 9] == 2, "the VGA5.5 block follows the hints");
    if (directory)
    {
        // What the receiver holds for each cell: the hint above its index.
        Bytes reference;
        for (const auto cell : kept)
            for (const auto value : {cell | (hint_of(cell) << 30), cells[cell].w2, cells[cell].w3})
            {
                append16(reference, uint16_t(value));
                append16(reference, uint16_t(value >> 16));
            }
        write_bytes(*directory / "vga56-payload.bin", wire.data(), payload.bytes);
        write_bytes(*directory / "vga56-sparse.bin", reference.data(), reference.size());
    }
    std::printf("VGA5.6 hints limit=%u mixed=%u sent=%u floor=%u limb=%u/%zu hints=%u/%u/%u/%u plane=%u "
                "payload=%zu vga55=%zu exact\n", limit, payload.sparse_hits, limit, floor, limb_kept, limb.size(),
                histogram[0], histogram[1], histogram[2], histogram[3], vga3::sparse_hint_bytes(limit),
                payload.bytes, base.bytes + 10);
}

// 800 Mbit/s on the wire, in the ticks of any TSC a console could have.
void test_pacing()
{
    static_assert(vga3::udp_pace_bytes_per_second * 8 == 800000000);
    static_assert(vga3::pace_ticks(0, 3000000000ull) == 0 &&
                  vga3::pace_ticks(vga3::udp_pace_bytes_per_second, 3000000000ull) == 3000000000ull);
    // The largest frame: 1400-byte fragments under a 60-byte header and 42 bytes of UDP, IP and Ethernet.
    constexpr uint64_t fragments = (vga3::max_vga56_payload + 1399) / 1400;
    constexpr uint64_t largest = vga3::max_vga56_payload + fragments * (60 + 42);
    static_assert(fragments == 1344 && largest == 2018010);
    for (const uint64_t hz : {1000000ull, 1596000000ull, 3500000000ull, 16000000000ull})
    {
        require(largest <= UINT64_MAX / hz, "one frame times the tick rate fits 64 bits");
        uint64_t previous = 0;
        for (uint64_t bytes = 0; bytes <= largest; bytes += 1502)
        {
            const uint64_t ticks = vga3::pace_ticks(bytes, hz);
            // Exact to the tick against 128-bit arithmetic, and never ahead of the rate.
            const auto exact = static_cast<unsigned __int128>(bytes) * hz / vga3::udp_pace_bytes_per_second;
            require(ticks == uint64_t(exact) && ticks >= previous, "pacing ticks are exact and monotonic");
            previous = ticks;
        }
    }
    // A 162 KB frame, the live VGA5.5 average: 1.99 ms at 650 Mbit/s and 1.62 ms now.
    const double hz = 1596000000.0;
    const double now_ms = double(vga3::pace_ticks(162000, uint64_t(hz))) * 1000.0 / hz;
    require(now_ms > 1.619 && now_ms < 1.621 && 162000.0 * 1000.0 / 81250000.0 > 1.99, "800 Mbit/s");
    std::printf("PACING rate=%lluB/s largestFrame=%lluB fragments=%llu frame162k=%.3fms largest=%.3fms exact\n",
                static_cast<unsigned long long>(vga3::udp_pace_bytes_per_second),
                static_cast<unsigned long long>(largest), static_cast<unsigned long long>(fragments), now_ms,
                double(largest) * 1000.0 / double(vga3::udp_pace_bytes_per_second));
}

// The VGA5.4 block is appended after every other section and leaves the rest
// of the payload as the VGA5.3 encoder wrote it.
void test_frame_ext(uint32_t hits, bool ui)
{
    static_assert(vga3::frame_ext_bytes == 8 && vga3::has_frame_ext == 0x80 &&
                  vga3::max_vga54_payload == vga3::max_vga5_payload + 8);
    const uint32_t gw = vga3::v5_width, gh = vga3::v5_height;
    Cells cells(gw * gh);
    for (uint32_t i = 0; i < cells.size(); ++i)
        cells[i] = {uint16_t(i * 7) | (uint32_t(uint16_t(i * 3)) << 16), uint16_t(i * 17), 0, 0xffff0000u};
    for (uint32_t i = 0; i < hits; ++i)
    {
        cells[i * 5].w2 = uint16_t(40 + i) | (uint32_t(uint16_t(0u - i)) << 16);
        cells[i * 5].w3 = uint16_t(i * 9) | (0x0ff0u << 16);
    }
    vga3::Workspace& workspace = scratch;
    UiWords words(vga3::ui_raw_bytes / 4, 0x1be4e41bu);
    Bytes legacy(vga3::max_vga54_payload, 0x96), wire(vga3::max_vga54_payload, 0x69);
    const auto base = vga3::encode_vga5_payload(cells.data(), gw, gh, legacy.data(), vga3::max_vga5_payload,
                                                workspace, ui ? words.data() : nullptr);
    auto payload = vga3::encode_vga5_payload(cells.data(), gw, gh, wire.data(), vga3::max_vga5_payload,
                                             workspace, ui ? words.data() : nullptr);
    require(base.bytes && payload.bytes == base.bytes && payload.flags == base.flags &&
            !(base.flags & vga3::has_frame_ext) && !(legacy[1] & 0x40u) &&
            !std::memcmp(legacy.data(), wire.data(), base.bytes), "VGA5 payload without the block is unchanged");

    // Extremes of the Q14 range and both signs.
    const vga3::FrameExt ext{int16_t(-8192), int16_t(16384), 2};
    require(!vga3::append_frame_ext(payload, wire.data(), payload.bytes + vga3::frame_ext_bytes - 1, ext).bytes &&
            !vga3::append_frame_ext(payload, wire.data(), payload.bytes - 1, ext).bytes,
            "frame extension rejects a short buffer");
    require(!std::memcmp(legacy.data(), wire.data(), base.bytes), "a rejected block leaves the payload intact");
    payload = vga3::append_frame_ext(payload, wire.data(), wire.size(), ext);
    require(payload.bytes == base.bytes + 8 && payload.flags == (base.flags | vga3::has_frame_ext),
            "frame extension size and header flag");
    require(wire[1] == (legacy[1] | 0x40u) && wire[0] == legacy[0], "frame extension section bit");
    require(get_be16(wire.data()) == (1u | (payload.flags >> 1)), "section mask mirrors the header flags");
    require(!std::memcmp(legacy.data() + 2, wire.data() + 2, base.bytes - 2), "sections before the block are unchanged");
    const uint8_t* block = wire.data() + base.bytes;
    require(int16_t(get_be16(block)) == -8192 && int16_t(get_be16(block + 2)) == 16384 && block[4] == 2 &&
            block[5] == 0 && block[6] == 8 && block[7] == 1, "frame extension layout");
    require(wire[payload.bytes] == 0x69, "frame extension stays inside its eight bytes");
    require(!vga3::append_frame_ext(payload, wire.data(), wire.size(), ext).bytes, "one block per frame");

    // Legacy layouts have no place for it.
    Cells legacy_cells(width * height);
    for (auto& cell : legacy_cells)
        cell = {};
    const auto vga4 = vga3::encode_vga4_payload(legacy_cells.data(), width, height, wire.data(), vga3::max_payload,
                                                workspace, nullptr);
    require(vga4.bytes && !vga3::append_frame_ext(vga4, wire.data(), wire.size(), ext).bytes,
            "frame extension is VGA5 only");
    std::printf("VGA5.4 frameExt hits=%u ui=%d legacy=%zu payload=%zu exact\n", hits, ui, base.bytes, payload.bytes);
}

void benchmark(const char* name, const Cells& cells)
{
    constexpr unsigned samples = 180;
    vga3::Workspace& workspace = scratch;
    Bytes xor_wire(vga3::max_primary_bytes), zz_wire(vga3::max_primary_bytes);
    const auto begin = std::chrono::steady_clock::now();
    size_t xor_bytes = 0;
    for (unsigned i = 0; i < samples; ++i)
        xor_bytes = vga3::encode_primary_strips<false>(cells.data(), width, height, xor_wire.data(),
                                                       xor_wire.size(), workspace);
    const auto mid = std::chrono::steady_clock::now();
    size_t zz_bytes = 0;
    for (unsigned i = 0; i < samples; ++i)
        zz_bytes = vga3::encode_primary_strips<true>(cells.data(), width, height, zz_wire.data(),
                                                     zz_wire.size(), workspace);
    const auto end = std::chrono::steady_clock::now();
    const Bytes raw = expected_primary(cells);
    require(xor_bytes && zz_bytes, "benchmark output");
    require(decode_primary(xor_wire.data(), xor_wire.data() + xor_bytes, false) == raw &&
            decode_primary(zz_wire.data(), zz_wire.data() + zz_bytes, true) == raw, "benchmark predictor parity");
    using Micros = std::chrono::duration<double, std::micro>;
    std::printf("BENCH scene=%s grid=%ux%u n=%u xorBytes=%zu zigzagBytes=%zu savingsPercent=%.2f "
                "xorUs=%.1f zigzagUs=%.1f\n", name, width, height, samples, xor_bytes, zz_bytes,
                100.0 * (1.0 - double(zz_bytes) / double(xor_bytes)), Micros(mid - begin).count() / samples,
                Micros(end - mid).count() / samples);
}

} // namespace

// VGA5.7. mvexport.comp's rule for one VGA5 cell, from the reversed-Z depths
// and the horizontal motions of the 4x4 texels that a 480x270 grid over
// 1920x1080 gives every cell. Returns the mask, 0xffff when the cell is not
// mixed. Until VGA5.7 the closest and the farthest texel decided alone.
uint32_t cell_mask(const float depth[16], const float motion[16], bool two_layers)
{
    float best = -1.0f, far_depth = 2.0f, best_motion = 0.0f, far_motion = 0.0f;
    for (int i = 0; i < 16; ++i)
    {
        if (depth[i] > best)
        {
            best = depth[i];
            best_motion = motion[i];
        }
        if (depth[i] < far_depth)
        {
            far_depth = depth[i];
            far_motion = motion[i];
        }
    }
    const float apart = std::max(best * 0.08f, 0.0005f), span = best_motion - far_motion;
    if (!(best - far_depth > apart && span * span > 2.25f))
        return 0xffffu;
    const float midpoint = 0.5f * (best + far_depth);
    float near_edge = best, far_edge = far_depth;
    uint32_t mask = 0;
    for (int i = 0; i < 16; ++i)
    {
        if (depth[i] >= midpoint)
        {
            mask |= 1u << i;
            near_edge = std::min(near_edge, depth[i]);
        }
        else
            far_edge = std::max(far_edge, depth[i]);
    }
    return two_layers && near_edge - far_edge <= apart ? 0xffffu : mask;
}

void test_two_layers()
{
    float depth[16], motion[16];
    const auto both = [&](const char* message, bool before, bool now) {
        require((cell_mask(depth, motion, false) != 0xffffu) == before, message);
        require((cell_mask(depth, motion, true) != 0xffffu) == now, message);
    };
    // A slope: the rows of the cell lie 5% of its closest depth apart, 15% in all.
    for (int i = 0; i < 16; ++i)
    {
        depth[i] = 0.01f * (1.0f - 0.05f * float(i / 4));
        motion[i] = 40.0f * depth[i] / 0.01f;
    }
    both("a slope was mixed and is not", true, false);
    // The same slope across the diagonal: seven depths, 2.5% apart.
    for (int i = 0; i < 16; ++i)
    {
        depth[i] = 0.01f * (1.0f - 0.025f * float(i / 4 + i % 4));
        motion[i] = 40.0f * depth[i] / 0.01f;
    }
    both("a diagonal slope was mixed and is not", true, false);
    // Growth at sixteen depths over a third of the closest.
    for (int i = 0; i < 16; ++i)
    {
        depth[i] = 0.02f * (1.0f - 0.022f * float((i * 7) % 16));
        motion[i] = 30.0f * depth[i] / 0.02f;
    }
    both("growth at many depths was mixed and is not", true, false);
    // A limb before a wall: each a little uneven, a wide gap between them.
    for (int i = 0; i < 16; ++i)
    {
        const bool limb = i % 4 < 2;
        depth[i] = limb ? 0.028f * (1.0f - 0.004f * float(i / 4)) : 0.004f * (1.0f + 0.03f * float(i / 4));
        motion[i] = limb ? 0.0f : 150.0f;
    }
    both("a limb before a wall stays mixed", true, true);
    require(cell_mask(depth, motion, true) == 0x3333u && cell_mask(depth, motion, false) == 0x3333u,
            "the limb's mask is unchanged");
    // Two flat layers 9% apart, and a pole one texel wide before the sky.
    for (int i = 0; i < 16; ++i)
    {
        depth[i] = i < 8 ? 0.0200f : 0.0182f;
        motion[i] = i < 8 ? 10.0f : 14.0f;
    }
    both("two flat layers 9% apart stay mixed", true, true);
    for (int i = 0; i < 16; ++i)
    {
        depth[i] = i % 4 == 1 ? 0.005f : 0.0f;
        motion[i] = i % 4 == 1 ? 120.0f : 181.0f;
    }
    both("a thin pole before the sky stays mixed", true, true);
    require(cell_mask(depth, motion, true) == 0x2222u, "the pole's mask");

    // An orbit at 181 render pixels a frame that skims a surface: the camera,
    // pitched 8 degrees down, turns about a subject 4 m ahead and passes 0.35 m
    // over a wall top or a roof that runs on to the horizon. A point at depth z
    // moves 181 * (1 - 4 / z). The subject is a post 116 texels wide. Near plane
    // 0.1 m, 50 degrees of vertical view. With the surface 1.2 m down no cell of
    // it was ever mixed: its rows lie under 0.0005 apart in depth.
    constexpr int h = 1080, gw = 480, gh = 270; // 1920 texels wide
    constexpr double height = 0.35, pitch = 8.0 * 3.14159265358979 / 180.0, pivot = 4.0, speed = 181.0;
    const double focal = 0.5 * h / std::tan(25.0 * 3.14159265358979 / 180.0);
    const auto texel = [&](int x, int y, float& d, float& mv) {
        if (x >= 902 && x < 1018 && y >= 302 && y < 478)
        {
            d = float(0.1 / pivot);
            mv = 0.0f;
            return true;
        }
        const double up = -(y + 0.5 - 0.5 * h) / focal;
        const double down = -(up * std::cos(pitch) - std::sin(pitch));
        if (down <= 1e-9)
        {
            d = 0.0f;
            mv = float(speed);
            return false;
        }
        const double z = height / down;
        d = float(0.1 / z);
        mv = float(speed * (1.0 - pivot / z));
        return false;
    };
    uint32_t before = 0, now = 0, rims = 0, rims_now = 0, foot = 0, horizon = 0;
    for (int gy = 0; gy < gh; ++gy)
    {
        for (int gx = 0; gx < gw; ++gx)
        {
            int subject = 0;
            float lowest = 1.0f;
            for (int i = 0; i < 16; ++i)
            {
                subject += texel(gx * 4 + i % 4, gy * 4 + i / 4, depth[i], motion[i]);
                lowest = std::min(lowest, depth[i]);
            }
            const uint32_t old_mask = cell_mask(depth, motion, false), mask = cell_mask(depth, motion, true);
            const bool rim = subject != 0 && subject != 16;
            before += old_mask != 0xffffu;
            now += mask != 0xffffu;
            rims += rim && old_mask != 0xffffu;
            rims_now += rim && mask == old_mask && mask != 0xffffu;
            // At the post's foot the surface runs up to the post's own depth:
            // one run of depths, not two layers.
            foot += rim && old_mask != 0xffffu && mask == 0xffffu && gy >= 478 / 4 - 2;
            // What stays mixed off the subject: ground against the sky.
            horizon += !rim && mask != 0xffffu && lowest == 0.0f;
        }
    }
    std::printf("VGA5.7 two layers: orbit that skims a surface mixed before=%u now=%u subjectRim=%u kept=%u foot=%u "
                "horizon=%u\n", before, now, rims, rims_now, foot, horizon);
    require(rims > 100 && foot <= 2 && rims_now + foot == rims, "every rim cell above the subject's foot keeps its mask");
    require(before > 10 * now && now == rims_now + horizon, "the surface floods no longer");
}

void test_layer_pair()
{
    // Closest layer at depth 6554 moving (40, 0) pixels; farthest at 5900 moving (43, 0).
    vga3::Cell cell{uint32_t(40 * 16), 6554u | (1000u << 16), uint32_t(43 * 16), 5900u | (0xffffu << 16)};
    require(vga3::layer_pair(cell), "8% apart and 3 pixels apart is a pair");
    cell.w3 = 6100u | (0xffffu << 16);
    require(!vga3::layer_pair(cell), "7% apart in depth is not");
    cell.w3 = 5900u | (0xffffu << 16);
    cell.w2 = uint32_t(41 * 16);
    require(!vga3::layer_pair(cell), "1 pixel apart in motion is not");
    cell.w2 = uint32_t(40 * 16) | (uint32_t(uint16_t(-2 * 16)) << 16);
    require(vga3::layer_pair(cell), "2 pixels apart down the screen is");
    cell.w1 |= 0x40000000u;
    require(!vga3::layer_pair(cell), "a sentinel cell is not");
    cell.w1 = 20u | (1000u << 16);
    cell.w3 = 0u | (0xffffu << 16);
    require(!vga3::layer_pair(cell), "20 steps of depth before the sky are under 0.0005");
    cell.w1 = 40u | (1000u << 16);
    require(vga3::layer_pair(cell), "40 steps are over it");
    cell.w1 = 6554u | (1u << 30);
    cell.w2 = cell.w0;
    cell.w3 = 6554u | (0x3333u << 16);
    require(vga3::layer_pair(cell), "a mixed cell is a pair whatever its hint");
}

void test_crc()
{
    // Bit by bit, as IEEE 802.3 defines it.
    const auto reference = [](uint32_t crc, const uint8_t* data, size_t size) {
        uint32_t c = ~crc;
        for (size_t i = 0; i < size; ++i)
        {
            c ^= data[i];
            for (int bit = 0; bit < 8; ++bit)
                c = (c & 1u) ? (0xedb88320u ^ (c >> 1)) : (c >> 1);
        }
        return ~c;
    };
    const uint8_t check[] = {'1', '2', '3', '4', '5', '6', '7', '8', '9'};
    require(vga3::crc32(0, check, 9) == 0xcbf43926u, "the CRC-32 check value");
    Bytes data(451 * 1024 + 13);
    uint32_t state = 0x2545f491u;
    for (auto& byte : data)
    {
        state = state * 1664525u + 1013904223u;
        byte = uint8_t(state >> 24);
    }
    for (size_t offset = 0; offset < 9; ++offset)
        for (size_t size = 0; size < 300; ++size)
            require(vga3::crc32(0, data.data() + offset, size) == reference(0, data.data() + offset, size),
                    "every length at every alignment");
    const uint32_t whole = vga3::crc32(0, data.data(), data.size());
    require(whole == reference(0, data.data(), data.size()), "a 451 KB frame");
    // The header first, the payload after it, as the sender sums them.
    require(vga3::crc32(vga3::crc32(0, data.data(), 52), data.data() + 52, data.size() - 52) == whole,
            "a sum continues");
    constexpr int rounds = 200;
    const auto start = std::chrono::steady_clock::now();
    uint32_t sink = 0;
    for (int round = 0; round < rounds; ++round)
        sink += vga3::crc32(uint32_t(round), data.data(), data.size());
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    std::printf("CRC-32 eight bytes a step: %zu bytes in %.0f us on this host (%.0f MB/s) sum=%08x\n", data.size(),
                1e6 * seconds / rounds, double(data.size()) * rounds / seconds / 1e6, sink);
}

int main(int argc, char** argv)
{
    try
    {
        test_zigzag();
        const auto projection = projection_scene();
        benchmark("gradient", gradient_scene());
        benchmark("perspective_rotation_and_translation", projection);
        for (uint32_t count : {0u, 1u, 512u, 4096u})
            test_payload(projection, count, nullptr);
        const std::filesystem::path directory = argc > 1 ? argv[1] : "";
        test_payload(projection, 7000, argc > 1 ? &directory : nullptr);
        test_vga5(640, 360, 0, false);
        test_vga5(640, 360, 17, true, argc > 1 ? &directory : nullptr);
        test_vga5(640, 360, 12288, false);
        test_vga5(640, 360, 12289, true);
        test_vga5(vga3::v5_width, vga3::v5_height, 17, true);
        test_vga5(vga3::v5_width, vga3::v5_height, 12289, true);
        test_vga5(vga3::v5_width, vga3::v5_height, 12289, false, nullptr, vga3::v55_sparse_limit);
        test_vga5(vga3::v5_width, vga3::v5_height, 32768, true, nullptr, vga3::v55_sparse_limit);
        test_vga5(vga3::v5_width, vga3::v5_height, 32769, true, nullptr, vga3::v55_sparse_limit);
        test_vga5(vga3::v5_width, vga3::v5_height, 60000, false, nullptr, vga3::v55_sparse_limit);
        // What a VGA5.5 or VGA5.6 sender keeps: 33113 is the largest map of the live VGA5.5 session.
        test_vga5(vga3::v5_width, vga3::v5_height, 16384, true, nullptr, vga3::v56_sparse_limit);
        test_vga5(vga3::v5_width, vga3::v5_height, 16385, true, nullptr, vga3::v56_sparse_limit);
        test_vga5(vga3::v5_width, vga3::v5_height, 33113, false, nullptr, vga3::v56_sparse_limit);
        test_sparse_rank(argc > 1 ? &directory : nullptr);
        test_rank_is_motion_alone();
        test_sky_budget(argc > 1 ? &directory : nullptr);
        test_vga55_bound(false);
        test_vga55_bound(true);
        test_hints(argc > 1 ? &directory : nullptr);
        test_pacing();
        test_crc();
        test_layer_pair();
        test_two_layers();
        test_frame_ext(0, false);
        test_frame_ext(64, false);
        test_frame_ext(64, true);
        for (int i = 2; i < argc; ++i)
        {
            const std::filesystem::path capture = argv[i];
            benchmark(capture.filename().string().c_str(), read_mvex(capture));
        }
        return 0;
    }
    catch (const std::exception& error)
    {
        std::fprintf(stderr, "FAIL: %s\n", error.what());
        return 1;
    }
}
