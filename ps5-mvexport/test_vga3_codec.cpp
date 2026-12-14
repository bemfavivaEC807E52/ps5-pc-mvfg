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
    vga3::Workspace workspace{};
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

    vga3::Workspace workspace{};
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

void test_vga5(uint32_t gw, uint32_t gh, uint32_t hits, bool ui, const std::filesystem::path* directory = nullptr)
{
    static_assert(vga3::max_width == 640 && vga3::max_height == 360 && vga3::v5_sparse_limit == 12288);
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

    vga3::Workspace workspace{};
    UiWords words(vga3::ui_raw_bytes / 4, 0x1be4e41bu);
    words.front() = 0x80000002u;
    words.back() = 0xc0000000u;
    Bytes wire(vga3::max_vga5_payload + 1, 0x96);
    require(!vga3::encode_primary_strips<false>(cells.data(), gw, gh, wire.data(), wire.size(), workspace) &&
            !vga3::encode_vga3_payload(cells.data(), gw, gh, wire.data(), wire.size(), workspace).bytes &&
            !vga3::encode_vga4_payload(cells.data(), gw, gh, wire.data(), wire.size(), workspace, nullptr).bytes,
            "legacy encoders reject enlarged grid");
    const auto payload = vga3::encode_vga5_payload(cells.data(), gw, gh, wire.data(), wire.size()-1,
                                                   workspace, ui ? words.data() : nullptr);
    const uint32_t count = std::min(hits, 12288u);
    const bool truncated = hits > 12288;
    require(payload.bytes && payload.bytes <= vga3::max_vga5_payload && wire.back() == 0x96 &&
            payload.flags == (0x24u | (count ? 8u : 0u) | (ui ? 16u : 0u) | (truncated ? 64u : 0u)) &&
            get_be16(wire.data()) == (0x13u | (count ? 4u : 0u) | (ui ? 8u : 0u) | (truncated ? 32u : 0u)) &&
            get_be16(wire.data()+2) == count, "VGA5 sizes, sparse flags and truncation boundary");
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
    uint32_t max_delta = 0, seen_bits = 0;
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
            const uint32_t selected = ((i+1) * hits + count-1) / count - 1;
            require((!i || delta) && index == index_of(selected), "VGA5 24-bit sorted sparse index");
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
        require(max_delta == wide_delta && max_delta > 65535 && seen_bits == 0xffffu, "VGA5 wide delta and all mask bits");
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
    std::printf("VGA5 grid=%ux%u strips=%u lastRows=%u hits=%u sparse=%u truncated=%d maxDelta=%u bits=%04x ui=%d payload=%zu exact\n",
                gw, gh, (gh + 31) / 32, (gh - 1) % 32 + 1, hits, count, truncated, max_delta, seen_bits, ui, payload.bytes);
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
    vga3::Workspace workspace{};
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
    vga3::Workspace workspace{};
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
