// Guidance provider integration tests - real D3D12 device (RTX), diagnostic
// readback allowed in tests only (the normal path never reads back).
// Verifies ZeroGuidanceProvider: textures exist at the working extent, GPU
// contents are all zero, metadata (provenance/sequence/epoch/reset flag) is
// honest, and the reset boundary flag behaves.
#include "AuxVga3Fixture.h"
#include <cstdio>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "veyra/gfx/D3D12DeviceContext.h"
#include "veyra/guidance/ZeroGuidanceProvider.h"
#include "veyra/pipeline/AuxGuidance.h"
#include "AuxMailbox.h"
#include <d3d12sdklayers.h>

using namespace veyra;
using namespace veyra::guidance;

namespace {

int g_checks = 0;
int g_failures = 0;

void check(const char* name, bool ok) {
    ++g_checks;
    if (!ok) { ++g_failures; std::printf("  [FAIL] %s\n", name); }
    else { std::printf("  [PASS] %s\n", name); }
}

// Diagnostic readback of a texture's top-left region (test-only path).
bool readbackFirstPixels(gfx::D3D12DeviceContext& ctx, ID3D12Resource* tex,
    DXGI_FORMAT format, uint32_t w, uint32_t h, std::vector<uint8_t>& out,
    D3D12_RESOURCE_STATES initial = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)
{
    const unsigned bpp = (format == DXGI_FORMAT_R16G16_FLOAT) ? 4
        : (format == DXGI_FORMAT_R32_FLOAT) ? 4 : 1;
    const uint64_t rowBytes = static_cast<uint64_t>(w) * bpp;
    const uint64_t rowPitch = (rowBytes + 255) & ~255ull;

    D3D12_HEAP_PROPERTIES rp{};
    rp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = rowPitch * h;
    bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    gfx::ComPtr<ID3D12Resource> staging;
    if (FAILED(ctx.device()->CreateCommittedResource(&rp, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&staging)))) {
        return false;
    }
    gfx::ComPtr<ID3D12CommandAllocator> allocator;
    if (FAILED(ctx.device()->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
            IID_PPV_ARGS(&allocator)))) { return false; }
    gfx::ComPtr<ID3D12GraphicsCommandList> list;
    if (FAILED(ctx.device()->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
            allocator.Get(), nullptr, IID_PPV_ARGS(&list)))) { return false; }

    D3D12_RESOURCE_BARRIER toSrc{};
    toSrc.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    toSrc.Transition.pResource = tex;
    toSrc.Transition.StateBefore = initial;
    toSrc.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    toSrc.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    list->ResourceBarrier(1, &toSrc);

    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = tex;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = staging.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Footprint.Format = format;
    dst.PlacedFootprint.Footprint.Width = w;
    dst.PlacedFootprint.Footprint.Height = h;
    dst.PlacedFootprint.Footprint.Depth = 1;
    dst.PlacedFootprint.Footprint.RowPitch = static_cast<UINT>(rowPitch);
    // Copy only the first rows via a box: the staging buffer is sized for
    // this region, not the whole texture.
    D3D12_BOX box{0, 0, 0, w, h, 1};
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
    D3D12_RESOURCE_BARRIER back{};
    back.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    back.Transition.pResource = tex;
    back.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    back.Transition.StateAfter = initial;
    back.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    list->ResourceBarrier(1, &back);
    list->Close();
    ID3D12CommandList* lists[] = {list.Get()};
    ctx.directQueue()->ExecuteCommandLists(1, lists);
    const uint64_t v = ctx.fenceCompletedValue() + 1;
    ctx.directQueue()->Signal(ctx.fence(), v);
    if (!ctx.waitForFenceValue(v)) { return false; }

    out.resize(rowBytes*h);
    const D3D12_RANGE read{0, rowPitch*(h-1) + rowBytes};
    uint8_t* mapped = nullptr;
    if (FAILED(staging->Map(0, &read, reinterpret_cast<void**>(&mapped)))) { return false; }
    for (unsigned y = 0; y < h; ++y)
        std::memcpy(out.data() + y*rowBytes, mapped + y*rowPitch, rowBytes);
    const D3D12_RANGE noWrite{0,0};
    staging->Unmap(0, &noWrite);
    return true;
}

void testAuxSelection(gfx::D3D12DeviceContext& ctx) {
    namespace aux = pipeline::aux;
    constexpr unsigned width = 320, height = 180, gridW = 40, gridH = 25;
    constexpr uint16_t rawDepth = 16384;
    const auto channel = L"Local\\VeyraAuxV1.Test.Guidance." + std::to_wstring(GetCurrentProcessId());
    struct Mailbox {
        HANDLE lock = nullptr, mapping = nullptr;
        uint8_t* view = nullptr;
        ~Mailbox() {
            if (view) UnmapViewOfFile(view);
            if (mapping) CloseHandle(mapping);
            if (lock) CloseHandle(lock);
        }
    } box;
    constexpr DWORD mappingBytes = static_cast<DWORD>(aux::slots * aux::slotBytes);
    box.lock = CreateMutexW(nullptr, FALSE, (channel + L".Lock").c_str());
    box.mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, mappingBytes,
                                     (channel + L".Frames").c_str());
    if (box.mapping)
        box.view = static_cast<uint8_t*>(MapViewOfFile(box.mapping, FILE_MAP_WRITE, 0, 0, mappingBytes));
    aux::Input input(channel.c_str());
    const bool ready = box.lock && box.view && input.initialize(ctx.device(), width, height);
    check("aux:isolated VGM2 mailbox and GPU upload", ready);
    if (!ready) return;

    unsigned stream = 7, frame = 0;
    const auto publish = [&](uint32_t flags = 0, unsigned count = 0, int16_t mv = 0,
                             bool reset = false, uint32_t reserved = 0, char version = '2') {
        ++frame;
        const aux::Entry entry{{'V', 'G', 'M', version}, stream, frame, frame - 1, frame * 25000ull,
            width, height, width, height, gridW, gridH, .05f, 1.15f, veyra::pipeline::aux::qpcUs(),
            flags, gridW * gridH * 6, reserved};
        auto* slot = box.view + (frame % aux::slots) * aux::slotBytes;
        std::memcpy(slot, &entry, sizeof(entry));
        auto* payload = slot + sizeof(entry);
        for (unsigned i = 0; i < gridW * gridH; ++i) {
            const int16_t x = i < count ? mv : 16;
            const int16_t y = i < count ? int16_t(-mv) : -16;
            std::memcpy(payload + 6*i, &x, 2);
            std::memcpy(payload + 6*i + 2, &y, 2);
            std::memcpy(payload + 6*i + 4, &rawDepth, 2);
        }
        return input.select({stream, frame}, width, height, reset, frame % 2);
    };
    const auto clean = [](const aux::Selection& s) {
        return s.depthValid && s.mvValid && !s.mvFlaggedInvalid && !s.mvSanityRejected && !s.mvHoldActive;
    };
    const auto rejected = [](const aux::Selection& s) { return !s.depthValid && !s.mvValid; };
    const auto held = [&] {
        bool all = true;
        for (unsigned i = 0; i < 10; ++i) {
            const auto s = publish();
            all &= s.depthValid && !s.mvValid && s.mvHoldActive && !s.mvFlaggedInvalid && !s.mvSanityRejected;
        }
        return all;
    };
    check("aux:first picture seeds history", rejected(publish()));
    check("aux:clean pair selects both inputs", clean(publish()));
    for (unsigned i = 0; i < 124; ++i) {
        const auto s = publish(aux::FLAG_MV_INVALID, 600, 32767);
        if (!s.depthValid || s.mvValid || !s.mvFlaggedInvalid || s.mvSanityRejected || s.mvHoldActive) {
            check("aux:124 flagged pairs keep depth", false);
            return;
        }
    }
    check("aux:124 flagged pairs keep depth", true);

    gfx::ComPtr<ID3D12CommandAllocator> allocator;
    gfx::ComPtr<ID3D12GraphicsCommandList> list;
    bool depthRecorded = SUCCEEDED(ctx.device()->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                            IID_PPV_ARGS(&allocator))) &&
        SUCCEEDED(ctx.device()->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(),
                                                nullptr, IID_PPV_ARGS(&list)));
    if (depthRecorded) {
        input.record(list.Get(), frame % 2);
        depthRecorded = SUCCEEDED(list->Close());
        if (depthRecorded) {
            ID3D12CommandList* lists[] = {list.Get()};
            ctx.directQueue()->ExecuteCommandLists(1, lists);
            std::vector<uint8_t> pixels;
            depthRecorded = readbackFirstPixels(ctx, input.depth(), DXGI_FORMAT_R32_FLOAT, width, 1,
                                              pixels, D3D12_RESOURCE_STATE_COMMON);
            if (depthRecorded) {
                float z = 0;
                std::memcpy(&z, pixels.data(), sizeof(z));
                depthRecorded = std::abs(z - .5f) < .001f && std::abs(input.fovY() - 1.15f) < .001f;
            }
        }
    }
    check("aux:flagged depth GPU readback and FOV", depthRecorded);
    check("aux:flagged burst holds exactly ten clean pairs", held());
    check("aux:external motion recovers on pair eleven", clean(publish()));
    check("aux:seven clamps stay below threshold", clean(publish(0, 7, 32767)));
    auto s = publish(0, 8, 32767);
    check("aux:eight clamped cells reject only motion", s.depthValid && !s.mvValid && s.mvSanityRejected);
    check("aux:clamp rejection holds ten pairs", held());
    check("aux:recover after clamp hold", clean(publish()));
    check("aux:512-pixel vectors stay below huge threshold", clean(publish(0, 1000, 8192)));
    check("aux:nine huge cells stay below one percent", clean(publish(0, 9, 8193)));
    s = publish(0, 10, 8193);
    check("aux:one percent huge cells reject only motion", s.depthValid && !s.mvValid && s.mvSanityRejected);
    check("aux:huge-vector rejection holds ten pairs", held());
    check("aux:recover after huge-vector hold", clean(publish()));
    check("aux:cut rejects both inputs", rejected(publish(aux::FLAG_CUT)));
    check("aux:cut overrides MV invalid", rejected(publish(aux::FLAG_CUT | aux::FLAG_MV_INVALID)));
    check("aux:unknown flag rejects both inputs", rejected(publish(4)));
    check("aux:nonzero reserved rejects both inputs", rejected(publish(0, 0, 0, false, 1)));
    check("aux:VGM1 is rejected even with a fresh QPC timestamp", rejected(publish(0,0,0,false,0,'1')));
    (void)publish(aux::FLAG_MV_INVALID);
    check("aux:reset clears hold and seeds FG", rejected(publish(0, 0, 0, true)) && clean(publish()));
    (void)publish(aux::FLAG_MV_INVALID);
    ++stream;
    check("aux:stream change clears hold", rejected(publish()) && clean(publish()));

    static_assert(aux::slotBytes == 345664 && aux::legacyMaxPayload == 345600);
    std::memset(box.view,0,mappingBytes);
    // All headers are internally consistent. A larger UDP-capable allocation
    // must not allow either reader to cross a VGM2 slot boundary.
    const auto mailbox = [&](uint16_t gw, uint16_t gh, bool accept) {
        ++stream;
        (void)input.select({stream,1},width,height,true,1,nullptr,false);
        const aux::Entry e{{'V','G','M','2'},stream,2,1,50000,640,360,width,height,gw,gh,
                           .05f,1.15f,aux::qpcUs(),0,unsigned(gw)*gh*6,0};
        std::memcpy(box.view+2*aux::slotBytes,&e,sizeof(e));
        const auto marker = input.select({stream,2},width,height,false,0,nullptr,false);
        aux::LumaThumb thumb{};
        thumb.valid = true;
        thumb.captureUs = e.receivedUs + 25000;
        (void)input.select({},width,height,true,1,&thumb,false);
        return (accept ? clean(marker) : rejected(marker)) && (input.syncStats().match.stream == stream) == accept;
    };
    check("aux-mailbox: 345664 byte stride accepts full 320x180 on both readers",mailbox(320,180,true));
    check("aux-mailbox: reject oversized payload before marker and sync copies",mailbox(640,360,false));
    check("aux-mailbox: enforce each legacy dimension even below the byte cap",
          mailbox(321,90,false) && mailbox(160,181,false));
}

namespace aux = pipeline::aux;
using veyra::testing::AuxCell;
using veyra::testing::AuxMailbox;

void testLumaThumb() {
    const auto testExtent = [](int w, int h, bool time) {
        const int nvStride = w+32, pStride = 2*w+64;
        std::vector<uint8_t> nv12(nvStride*h,245), p010(pStride*h,245);
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const auto value = uint8_t(((x*35+y*83) ^ ((x+y)*(x^y))) >> 2);
                nv12[y*nvStride+x] = value;
                p010[y*pStride+2*x] = 192;
                p010[y*pStride+2*x+1] = value;
            }
        }
        aux::LumaThumb n{}, p{};
        aux::extractLumaThumb(nv12.data(),nvStride,w,h,false,n);
        aux::extractLumaThumb(p010.data(),pStride,w,h,true,p);
        bool exact = n.valid && p.valid && std::memcmp(n.y,p.y,sizeof(n.y)) == 0;
        for (unsigned y = 0; y < aux::kThumbH; ++y) {
            const unsigned top = y*h/aux::kThumbH, bottom = (y+1)*h/aux::kThumbH;
            for (unsigned x = 0; x < aux::kThumbW; ++x) {
                const unsigned left = x*w/aux::kThumbW, right = (x+1)*w/aux::kThumbW;
                unsigned total = 0;
                for (unsigned i = top; i < bottom; ++i)
                    for (unsigned j = left; j < right; ++j) total += nv12[i*nvStride+j];
                const unsigned count = (bottom-top)*(right-left);
                exact &= n.y[y*aux::kThumbW+x] == (total+count/2)/count;
            }
        }
        if (time) {
            aux::extractLumaThumb(p010.data()+(h-1)*pStride,-pStride,w,h,true,p);
            bool flipped = p.valid;
            for (unsigned y = 0; y < aux::kThumbH; ++y)
                flipped &= std::memcmp(p.y+y*aux::kThumbW,n.y+(aux::kThumbH-1-y)*aux::kThumbW,aux::kThumbW) == 0;
            check("aux-luma: bottom-up cached P010 agrees with displayed row order",flipped);
            std::array<double,60> ms;
            for (auto& elapsed : ms) {
                const auto start = std::chrono::steady_clock::now();
                aux::extractLumaThumb(p010.data(),pStride,w,h,true,p);
                elapsed = std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count();
            }
            std::sort(ms.begin(),ms.end());
            std::printf("aux-luma: 1440p cached P010 full box, n=%zu median=%.3f ms p95=%.3f ms target=0.250 ms\n",
                        ms.size(),ms[ms.size()/2],ms[56]);
        }
        return exact;
    };
    check("aux-luma: 1440p NV12 and P010 match every scalar box sum",testExtent(2560,1440,true));
    check("aux-luma: non-integral box extents match the scalar reference",testExtent(323,181,false));

    constexpr int w = 2560, h = 1440, nvStride = w+19, pStride = 2*w+31;
    std::vector<uint8_t> nv12(size_t(nvStride)*h), p010(size_t(pStride)*h);
    uint32_t noise = 0x82142ed9;
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            noise = noise*1664525u+1013904223u;
            const unsigned tile = unsigned(x/16+y/16)%4;
            const uint16_t value = tile==0 ? 0x0000 : tile==1 ? 0xff00 :
                                   tile==2 ? 0xffff : uint16_t(noise>>16);
            nv12[size_t(y)*nvStride+x] = uint8_t(value>>8);
            p010[size_t(y)*pStride+2*x] = uint8_t(value);
            p010[size_t(y)*pStride+2*x+1] = uint8_t(value>>8);
        }
    }
    for (const bool flipped : {false,true}) {
        aux::LumaThumb nvThumb{}, pThumb{};
        const int top = flipped ? h-1 : 0;
        const int direction = flipped ? -1 : 1;
        aux::extractLumaThumb(nv12.data()+size_t(top)*nvStride,direction*nvStride,w,h,false,nvThumb);
        aux::extractLumaThumb(p010.data()+size_t(top)*pStride,direction*pStride,w,h,true,pThumb);
        bool exact = nvThumb.valid && pThumb.valid;
        for (unsigned y = 0; y < aux::kThumbH; ++y) {
            for (unsigned x = 0; x < aux::kThumbW; ++x) {
                unsigned sum = 0;
                for (unsigned dy = 0; dy < 16; ++dy) {
                    const size_t row = size_t(top+direction*int(16*y+dy))*pStride;
                    for (unsigned dx = 0; dx < 16; ++dx) sum += p010[row+2*(16*x+dx)+1];
                }
                const auto expected = (sum+128)>>8;
                const auto pos = y*aux::kThumbW+x;
                exact &= nvThumb.y[pos] == expected && pThumb.y[pos] == expected;
            }
        }
        check(flipped ? "aux-luma: negative-stride NV12/P010 match edge and noise boxes" :
                        "aux-luma: positive-stride NV12/P010 match edge and noise boxes",exact);
    }
}

bool submitAuxDepth(gfx::D3D12DeviceContext& ctx, aux::Input& input, unsigned parity);

void testCleanSync(gfx::D3D12DeviceContext& ctx) {
    constexpr uint16_t w = 2560, h = 1440, rw = 1984, rh = 1116, gw = 320, gh = 180;
    AuxMailbox box(L"sync");
    aux::Input input(box.channel.c_str());
    const bool ready = box.view && input.initialize(ctx.device(), 320, 180);
    check("aux-sync: isolated mailbox and GPU input", ready);
    if (!ready) return;

    std::vector<uint8_t> unmarked(384*8,0);
    check("aux-sync: clean HDMI remains distinct from an optical marker", !aux::readMarker(unmarked.data(),384,384,8,false));

    const auto texture = [](unsigned x, unsigned y) {
        uint32_t n = x*374761393u + y*668265263u;
        n = (n ^ (n >> 13)) * 1274126177u;
        return uint8_t(n >> 24);
    };
    unsigned position = 0;
    uint32_t stream = 31, frame = 0;
    const uint64_t captureUs = veyra::pipeline::aux::qpcUs();
    std::vector<AuxCell> cells(gw*gh);
    const auto publish = [&](int delta, uint32_t flags, uint64_t received = 0) {
        ++frame;
        const auto q4 = int16_t(std::lround(double(delta)*16*rw/aux::kThumbW));
        std::fill(cells.begin(), cells.end(), AuxCell{q4, 0, 16384});
        box.publish(w,h,rw,rh,gw,gh,stream,frame,flags,cells,received ? received : captureUs-40'000);
    };
    const auto sample = [&](unsigned dx, aux::Marker marker = {}, bool reset = false, unsigned lumaBias = 0) {
        position += dx;
        aux::LumaThumb t{};
        t.valid = true;
        t.captureUs = captureUs;
        for (unsigned y = 0; y < aux::kThumbH; ++y)
            for (unsigned x = 0; x < aux::kThumbW; ++x)
                t.y[y*aux::kThumbW+x] = uint8_t(std::min(255u,unsigned(texture(x+position,y))+lumaBias));
        return input.select(marker,w,h,reset,frame%2,&t);
    };
    const auto moving = [&](int mv, unsigned dx, uint32_t flags = 0) {
        publish(mv,flags,captureUs-40'000);
        return sample(dx);
    };
    using enum aux::SyncState;
    (void)sample(0, {}, true);
    check("aux-sync: static SEARCH does not acquire", !moving(0,0).depthValid && input.syncStats().state == Search);
    check("aux-sync: negative warp fails for positive motion", !moving(-1,1).depthValid && input.syncStats().rhoBest > .75f);
    publish(1,0);
    bool ambiguous = true;
    for (unsigned i = 0; i < 4; ++i) {
        ambiguous &= !moving(1,1).depthValid && input.syncStats().state == Search && input.syncStats().rhoBest < .02f;
    }
    check("aux-sync: constant-rate pan with tied candidates stays in SEARCH",ambiguous);
    const auto lock0 = moving(2,2);
    const bool positiveSign = input.syncStats().rhoBest < .02f;
    const auto lock1 = moving(3,3);
    const auto lock2 = moving(4,4);
    check("aux-sync: positive warp locks on three moving matches", !lock0.depthValid && !lock1.depthValid &&
          positiveSign && lock2.mvValid && input.syncStats().state == Locked && input.syncStats().match.frame == frame);
    check("aux-sync: no thumbnail leaves the locked capture history intact",
          !input.select({},w,h,false,frame%2).depthValid && input.syncStats().state == Locked &&
          input.syncStats().match.frame == frame);
    const auto beforeRepeat = input.syncStats().match.frame;
    publish(9,0);
    const bool repeat0 = !sample(0).depthValid;
    const bool repeat1 = !sample(0).depthValid;
    check("aux-sync: exact repeats with moving sideband keep the same expectation",repeat0 && repeat1 &&
          input.syncStats().match.frame == beforeRepeat && input.syncStats().slips == 0 && sample(9).mvValid);
    check("aux-sync: static expected entry coasts", moving(0,0).mvValid && input.syncStats().state == Coast);
    publish(0,0,captureUs-65'000); // No distinct capture at the older timing.
    check("aux-sync: still capture re-anchors across a static gap to the closer lead", moving(0,0).mvValid &&
          input.syncStats().state == Coast && input.syncStats().match.frame == frame);
    const auto held = [](const aux::Selection& s) {
        return s.depthValid && !s.mvValid && s.reusePreviousDepth && !s.mvHoldActive;
    };
    check("aux-sync: GPU depth becomes holdable after submission",submitAuxDepth(ctx,input,frame%2) && input.fgDepthReady());
    check("aux-sync: stationary camera fit becomes active after FG recording",input.cameraMotion().valid);
    std::vector<uint8_t> depthBefore, depthAfter;
    const bool readBefore = readbackFirstPixels(ctx,input.depth(),DXGI_FORMAT_R32_FLOAT,320,1,depthBefore,D3D12_RESOURCE_STATE_COMMON);
    const auto beforeHitch = input.syncStats().match.frame;
    bool hitchHold = true;
    for (unsigned i = 0; i < 4; ++i)
        hitchHold &= held(sample(0)) && !input.cameraMotion().valid && input.syncStats().match.frame == beforeHitch;
    publish(17,0,captureUs-40'000);
    for (unsigned i = 0; i < 4; ++i) hitchHold &= held(sample(0)) && input.syncStats().match.frame == beforeHitch;
    check("aux-sync: identical hitch refreshes retain depth without consuming the expected frame",hitchHold &&
          input.syncStats().state == Coast && input.syncStats().slips == 0 && input.syncStats().depthHoldCount == 8 &&
          sample(17).mvValid && input.syncStats().match.frame == frame);

    const auto holdsBeforeLoss = input.syncStats().depthHoldCount;
    const auto beforeLoss = input.syncStats().match.frame;
    ++frame; // One capture pair whose sideband frame never arrived.
    const bool singleLoss = held(sample(6)) && input.syncStats().state == Locked &&
                            input.syncStats().match.frame == beforeLoss;
    check("aux-sync: single sideband loss recovers on the next frame",singleLoss && moving(7,7).mvValid &&
          input.syncStats().state == Locked && input.syncStats().match.frame == frame && input.syncStats().slips == 0);
    ++frame;
    const auto gap0 = sample(14);
    ++frame;
    const auto gap1 = sample(15);
    check("aux-sync: two misses reuse identical GPU depth and immediately restore MV", held(gap0) && held(gap1) &&
        readBefore && readbackFirstPixels(ctx,input.depth(),DXGI_FORMAT_R32_FLOAT,320,1,depthAfter,D3D12_RESOURCE_STATE_COMMON) &&
        depthBefore == depthAfter && moving(16,16).mvValid && input.syncStats().depthHoldCount == holdsBeforeLoss + 3);

    const auto absent = [&](unsigned count) {
        bool allHeld = true;
        for (unsigned i = 0; i < count; ++i) {
            ++frame;
            // Change luma by less than the motion floor on a still picture.
            // Each capture pair advances even though no sideband arrived.
            const auto s = sample(0,{},false,(i+1)%2);
            allHeld &= held(s) && input.syncStats().state == Locked &&
                       input.syncStats().r0 > 0.f && input.syncStats().r0 < .004f;
        }
        return allHeld;
    };
    const bool fiveAbsent = absent(5);
    check("aux-sync: five absent frames hold depth and restore MV on the sixth",fiveAbsent && moving(20,20).mvValid &&
          input.syncStats().state == Locked && input.syncStats().slips == 0 &&
          input.syncStats().depthHoldCount == holdsBeforeLoss + 8);

    const auto fallbackBeforeBurst = input.syncStats().mvFallback;
    bool burst = true;
    for (unsigned i = 0; i < 124; ++i) {
        const auto s = moving(-15,1,aux::FLAG_MV_INVALID);
        burst &= s.depthValid && !s.mvValid && s.mvFlaggedInvalid && !s.cut && input.syncStats().state == Locked;
    }
    check("aux-sync: 124 invalid-MV pairs preserve lock and geometric depth", burst &&
          input.syncStats().slips == 0 && input.syncStats().mvFallback == fallbackBeforeBurst + 124);
    std::fill(cells.begin(), cells.end(), AuxCell{32767, -32767, 16384});
    box.publish(w,h,rw,rh,gw,gh,stream,++frame,0,cells);
    const auto implausible = sample(2);
    check("aux-sync: unflagged corrupt expected motion preserves lock", implausible.depthValid &&
          !implausible.mvValid && implausible.mvSanityRejected && input.syncStats().state == Locked);
    bool hold = true;
    for (unsigned i = 0; i < 10; ++i) {
        const auto s = moving(2,2);
        hold &= s.depthValid && !s.mvValid && s.mvHoldActive;
    }
    check("aux-sync: ten-pair MV hold then recovery keeps depth", hold && moving(3,3).mvValid && input.syncStats().slips == 0);
    const auto freshDepthOnly = [](const aux::Selection& s) { return s.depthValid && !s.mvValid && !s.reusePreviousDepth; };
    const auto holdsBeforeContradiction = input.syncStats().depthHoldCount;
    const auto fail0 = moving(-9,9);
    const bool firstMiss = freshDepthOnly(fail0) && input.syncStats().rhoBest > .85f && input.syncStats().state == Coast;
    const auto fail1 = moving(-10,10);
    const auto fail2 = moving(-17,17);
    check("aux-sync: contradictions without a clear winner refresh depth and preserve lead",firstMiss && freshDepthOnly(fail1) &&
          freshDepthOnly(fail2) && input.syncStats().state == Coast && input.syncStats().slips == 0 &&
          input.syncStats().depthHoldCount == holdsBeforeContradiction && input.syncStats().hasLearnedLead &&
          std::abs(input.syncStats().learnedLeadMs-40) < .001);
    (void)sample(0,{},true);

    const auto distract = [&](int dx, uint32_t flags, uint32_t otherFrame, uint64_t received) {
        const auto q4 = int16_t(std::lround(double(dx)*16*rw/aux::kThumbW));
        std::fill(cells.begin(),cells.end(),AuxCell{q4,0,16384});
        box.publish(w,h,rw,rh,gw,gh,stream,otherFrame,flags,cells,received);
    };
    // Identical vectors outside the warm window would tie both residuals.
    distract(11,0,frame+9,captureUs-175'000);
    const uint32_t futureCut = frame+7;
    distract(0,aux::FLAG_CUT,futureCut,captureUs);
    const auto relock0 = moving(11,11);
    distract(12,0,frame+9,captureUs-175'000);
    const auto relock1 = moving(12,12);
    check("aux-sync: learned lead gates warm candidates and re-locks in two matches",!relock0.depthValid &&
          relock1.mvValid && input.syncStats().match.frame == frame && input.syncStats().slips == 0);
    check("aux-sync: early sideband cut does not interrupt warm SEARCH",!relock0.cut && !relock1.cut);
    // Remove the future-cut fixture before testing warm tied pan & exact expected CUT below.
    distract(0,0,futureCut,captureUs-175'000);
    // Warm tied constant-rate pan (adjacent frames share identical MV within the
    // warm window) must break the tie via the tight +-12ms prior in 2 matches
    // instead of stalling in SEARCH until the player stops moving.
    (void)sample(0, {}, true);
    distract(6, 0, frame + 8, captureUs - 65'000); // same MV inside +-65ms window, 25ms off learnedLeadMs=40ms
    const auto tieRelock0 = moving(6, 6);
    distract(6, 0, frame + 8, captureUs - 65'000);
    const auto tieRelock1 = moving(6, 6);
    check("aux-sync: warm tied constant-rate pan re-locks via tight prior in two matches",
          !tieRelock0.depthValid && tieRelock1.mvValid && input.syncStats().state == Locked &&
          input.syncStats().match.frame == frame);
    distract(0, 0, frame + 8, captureUs - 175'000);
    const auto cut = moving(0,0,aux::FLAG_CUT);
    check("aux-sync: expected cut rejects depth and resets tracking", cut.cut && !cut.depthValid && input.syncStats().state == Search);
    check("aux-sync: reacquires the first moving pair beyond the cut",moving(2,2).mvValid && moving(3,3).mvValid);
    const auto cutBeforeReset = moving(0,0,aux::FLAG_CUT);
    (void)sample(0,{},true);
    const auto firstAfterReset = moving(8,8);
    check("aux-sync: graph reset clears the post-cut acquisition shortcut", cutBeforeReset.cut &&
          !firstAfterReset.depthValid && input.syncStats().state == Search && moving(9,9).mvValid);

    const auto after400 = veyra::pipeline::aux::qpcUs();
    publish(2,0,after400-401'000);
    check("aux-sync: stale entry cannot be selected", !sample(2).depthValid);
    const bool outageReady = moving(6,6).mvValid && submitAuxDepth(ctx,input,frame%2);
    const auto holdsBeforeOutage = input.syncStats().depthHoldCount;
    const auto slipsBeforeOutage = input.syncStats().slips;
    // Remove future candidate fixtures so the simulated outage has no packets.
    std::memset(box.view,0,aux::slots*aux::slotBytes);
    const bool eightAbsent = absent(8);
    ++frame;
    const auto ninth = sample(0,{},false,1);
    check("aux-sync: ninth absent frame drops depth and re-enters SEARCH",outageReady && eightAbsent &&
          !ninth.depthValid && input.syncStats().state == Search && input.syncStats().slips == slipsBeforeOutage+1 &&
          input.syncStats().depthHoldCount == holdsBeforeOutage+8);

    ++stream;
    publish(1,0);
    check("aux-sync: optical marker still seeds before pairing", !sample(1,{stream,frame}).depthValid);
    publish(1,0,veyra::pipeline::aux::qpcUs()-375'000);
    check("aux-sync: optical identity takes precedence and accepts 375 ms", sample(1,{stream,frame}).mvValid);
    publish(1,0,veyra::pipeline::aux::qpcUs()-401'000);
    check("aux-sync: optical identity rejects after 400 ms", !sample(1,{stream,frame}).depthValid);
}

void testNoiseAwareSync(gfx::D3D12DeviceContext& ctx) {
    AuxMailbox box(L"low-motion");
    aux::Input input(box.channel.c_str());
    const bool ready = box.view && input.initialize(ctx.device(),320,180);
    check("aux-sync: low-motion fixture initializes",ready);
    if (!ready) return;
    const uint64_t now = veyra::pipeline::aux::qpcUs();
    int shift = 0;
    unsigned frame = 0, stream = 1, lead = 40'000;
    const auto picture = [&](int step, bool reset = false, unsigned flicker = 0) {
        shift += step;
        aux::LumaThumb t{};
        t.valid = true;
        t.captureUs = now;
        for (unsigned y = 0; y < aux::kThumbH; ++y)
            for (unsigned x = 0; x < aux::kThumbW; ++x) t.y[y*aux::kThumbW+x] = uint8_t(x+shift+flicker*(y%2));
        return input.select({},320,180,reset,frame%2,&t);
    };
    const auto publish = [&](unsigned sequence, int16_t q4) {
        box.publish(320,180,320,180,8,4,stream,sequence,0,std::vector<AuxCell>(32,AuxCell{q4,0,16384}),now-lead);
    };
    const auto pair = [&](int step, int16_t q4, unsigned flicker = 0) {
        publish(++frame,q4);
        return picture(step,false,flicker);
    };
    (void)picture(0);
    (void)pair(6,192);
    (void)pair(9,288);
    const auto lock = pair(12,384);
    const auto& stats = input.syncStats();
    lead = 60'400;
    const auto shimmer = pair(1,-7,1); // R0 = 1.5/255, rho = (1.5 + 7/32)/1.5.
    std::printf("aux-sync: low-motion shimmer R0=%.5f rhoE=%.3f rhoBest=%.3f lead=%.1f ms\n",
                stats.r0,stats.rhoExpected,stats.rhoBest,stats.leadMs);
    check("aux-sync: best expected frame stays locked through low-motion shimmer",lock.mvValid && shimmer.mvValid &&
          std::abs(stats.r0-.006f) < .0002f && std::abs(stats.rhoExpected-1.15f) < .01f &&
          stats.rhoExpected == stats.rhoBest && stats.state == aux::SyncState::Locked &&
          std::abs(stats.leadMs-60.4) < .001 && std::abs(stats.leadJitterMs-20.4) < .001 && stats.learnedLeadMs == 40.0 && stats.slips == 0);
    lead = 40'000;
    const auto low = pair(2,8,1); // Two 8-bit codes R0, one quarter thumbnail pixel of warp.
    std::printf("aux-sync: adaptive low motion R0=%.5f rhoE=%.3f learnedLead=%.1f ms\n",
                stats.r0,stats.rhoExpected,stats.learnedLeadMs);
    check("aux-sync: R0 about 0.008 with rho about 0.88 remains locked",lock.mvValid && low.mvValid &&
          std::abs(stats.r0-.008f) < .0003f && std::abs(stats.rhoExpected-.88f) < .01f && stats.slips == 0);

    // Simulate a renewed mailbox with the same sender and a later capture lead.
    std::memset(box.view,0,aux::slots*aux::slotBytes);
    const auto reset = picture(0,true);
    check("aux-sync: graph history reset retains the current stream's lead",!reset.depthValid &&
          stats.state == aux::SyncState::Search && stats.hasLearnedLead && stats.learnedLeadMs == 40.0);
    lead = 150'000;
    const auto first = pair(7,224);
    const auto second = pair(10,320);
    check("aux-sync: full-mailbox warm lock immediately rebases the lead",!first.depthValid && second.mvValid &&
          stats.state == aux::SyncState::Locked && stats.learnedLeadMs == 150.0);
    const bool contradictionReady = second.mvValid && submitAuxDepth(ctx,input,frame%2);
    bool contradiction = contradictionReady;
    // A future match beats the first two expected entries. On the third pair,
    // the picture reverses direction and the same entry becomes the contradiction.
    publish(frame+3,48);
    for (unsigned i = 0; i < 3; ++i) {
        if (i < 2) publish(frame+1,-48);
        ++frame;
        const auto s = picture(i == 0 ? 1 : i == 1 ? 2 : -2,false,(i+1)%2);
        contradiction &= stats.r0 > .004f && stats.r0 < .015f && stats.rhoExpected-stats.rhoBest >= .15f &&
            !s.mvValid && s.depthValid && !s.reusePreviousDepth && stats.state == aux::SyncState::Coast;
    }
    std::printf("aux-sync: low-motion contradiction R0=%.5f rhoE=%.3f rhoBest=%.3f slips=%llu\n",
                stats.r0,stats.rhoExpected,stats.rhoBest,static_cast<unsigned long long>(stats.slips));
    check("aux-sync: low-motion contradictions cannot change phase",contradiction && stats.slips == 0 && stats.clear == 0);
    ++stream;
    lead = 40'000;
    check("aux-sync: only a new stream clears learned timing",!pair(9,288).depthValid &&
          stats.state == aux::SyncState::Search && !stats.hasLearnedLead && stats.learnedLeadMs == 0.0);
}

struct TimedSyncFixture {
    AuxMailbox box;
    aux::Input input;
    uint64_t baseUs = 0;
    unsigned position = 0;
    uint32_t stream = 61;
    bool paced = false;
    static constexpr uint64_t leadUs = 31'400, periodUs = 25'000;

    explicit TimedSyncFixture(const wchar_t* name) : box(name), input(box.channel.c_str()) {}

    bool initialize(gfx::D3D12DeviceContext& ctx) {
        const bool ok = box.view && input.initialize(ctx.device(),320,180);
        baseUs = aux::qpcUs() - (paced ? 100'000 : 320'000);
        return ok;
    }

    void publish(unsigned frame, int16_t q4, uint32_t flags = 0, uint64_t timingUs = leadUs) {
        box.publish(320,180,320,180,16,8,stream,frame,flags,std::vector<AuxCell>(128,AuxCell{q4,0,16384}),
                    baseUs+frame*periodUs-timingUs);
    }

    aux::Selection capture(unsigned frame, unsigned dx) {
        // The dump worker consumes at capture cadence. A zero-interval burst
        // deliberately reaches its queue cap before the writer is scheduled.
        if (paced) Sleep(DWORD(periodUs/1000));
        position += dx;
        aux::LumaThumb thumb{};
        thumb.valid = true;
        thumb.captureUs = baseUs + frame*periodUs;
        for (unsigned y = 0; y < aux::kThumbH; ++y) {
            for (unsigned x = 0; x < aux::kThumbW; ++x) {
                uint32_t n = (x+position)*374761393u + y*668265263u;
                n = (n ^ (n >> 13)) * 1274126177u;
                thumb.y[y*aux::kThumbW+x] = uint8_t(n >> 24);
            }
        }
        return input.select({},320,180,false,frame%2,&thumb);
    }

    static unsigned motion(unsigned frame) { return frame + 2; }

    bool lock() {
        (void)capture(0,0);
        aux::Selection last;
        for (unsigned frame = 1; frame <= 4; ++frame) {
            publish(frame,int16_t(motion(frame)*32));
            last = capture(frame,motion(frame));
        }
        return last.mvValid && input.syncStats().state == aux::SyncState::Locked;
    }
};

void testLagHysteresis(gfx::D3D12DeviceContext& ctx) {
    using enum aux::SyncState;
    for (const int offset : {-2,-1,1,2}) {
        const auto label = L"lag-" + std::to_wstring(offset);
        TimedSyncFixture f(label.c_str());
        const bool ready = f.initialize(ctx) && f.lock() && submitAuxDepth(ctx,f.input,0);
        check("aux-lag: active fixture locks and uploads depth",ready);
        if (!ready) continue;
        const auto& stats = f.input.syncStats();
        const auto checkedBefore = stats.checked;
        const bool hadCameraFit = f.input.cameraMotion().valid;
        bool correct = true;
        unsigned published = 4;
        for (unsigned sequence = 5; sequence <= 7; ++sequence) {
            const auto target = unsigned(int(sequence) + offset);
            while (published < std::max(sequence,target)) {
                ++published;
                f.publish(published,int16_t(f.motion(published)*32));
            }
            const auto s = f.capture(sequence,f.motion(target));
            correct &= stats.r0 >= .015f && stats.rhoExpected-stats.rhoBest >= .15f && s.depthValid && !s.cut;
            if (sequence < 7) correct &= !s.mvValid && s.reusePreviousDepth && stats.slips == 0 && stats.match.frame == 4;
            else correct &= s.mvValid && stats.state == Locked && stats.slips == 1 && stats.match.frame == target;
        }
        const auto votes = offset == -2 ? stats.minus2 : offset == -1 ? stats.minus1 : offset == 1 ? stats.plus1 : stats.plus2;
        std::printf("aux-lag: offset=%+d checked=%llu clear=%llu own=%llu votes=%llu slips=%llu\n",offset,
                    static_cast<unsigned long long>(stats.checked),static_cast<unsigned long long>(stats.clear),
                    static_cast<unsigned long long>(stats.own),static_cast<unsigned long long>(votes),
                    static_cast<unsigned long long>(stats.slips));
        check("aux-lag: three same-direction wins are required to shift phase",correct && votes == 3 &&
              stats.checked == checkedBefore+3 && stats.clear == 3 && stats.own == 1);
        check("aux-lag: phase-change pair records depth without a camera fit",
              hadCameraFit && submitAuxDepth(ctx,f.input,1) && !f.input.cameraMotion().valid);
    }

    TimedSyncFixture f(L"lag-switch");
    const bool ready = f.initialize(ctx) && f.lock() && submitAuxDepth(ctx,f.input,0);
    bool alternating = ready;
    if (ready) {
        for (unsigned sequence = 5; sequence <= 8; ++sequence) f.publish(sequence,int16_t(f.motion(sequence)*32));
        const auto ahead = f.capture(5,f.motion(6));
        const auto behind = f.capture(6,f.motion(5));
        const auto again = f.capture(7,f.motion(8));
        const auto& stats = f.input.syncStats();
        alternating = ahead.reusePreviousDepth && behind.reusePreviousDepth && again.reusePreviousDepth &&
                      stats.clear == 3 && stats.plus1 == 2 && stats.minus1 == 1 && stats.slips == 0;
    }
    check("aux-lag: a direction change breaks the phase streak",alternating);

    TimedSyncFixture gap(L"lag-prior-gap");
    bool reanchored = gap.initialize(ctx) && gap.lock();
    if (reanchored) {
        gap.publish(6,256);
        const auto depth = gap.capture(5,8);
        const auto& stats = gap.input.syncStats();
        reanchored = depth.depthValid && !depth.mvValid && !depth.reusePreviousDepth &&
                     stats.state == Coast && stats.match.frame == 4 && stats.slips == 0;
        reanchored = reanchored && gap.capture(6,8).mvValid && stats.state == Locked && stats.match.frame == 6;
    }
    check("aux-lag: missing expected entry re-anchors depth without an unverified phase shift",reanchored);
}

void testLeadPriorAndReplay(gfx::D3D12DeviceContext& ctx) {
    using enum aux::SyncState;
    LARGE_INTEGER frequency{}, before{}, after{};
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&before);
    const auto nowUs = aux::qpcUs();
    QueryPerformanceCounter(&after);
    const auto toUs = [&](LARGE_INTEGER tick) { return uint64_t(double(tick.QuadPart)*1'000'000/frequency.QuadPart); };
    check("aux-clock: microseconds are on the shared Windows QPC timeline",frequency.QuadPart >= 1'000'000 &&
          nowUs+1 >= toUs(before) && nowUs <= toUs(after)+1);

    auto path = std::filesystem::temp_directory_path() / (L"veyra-aux-phase3-" +
        std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(nowUs) + L".vaux");
    aux::SyncStats live;
    {
        SetEnvironmentVariableW(L"VEYRA_AUX_DUMP",path.c_str());
        TimedSyncFixture f(L"lead-prior");
        SetEnvironmentVariableW(L"VEYRA_AUX_DUMP",nullptr);
        f.paced = true;
        const bool ready = f.initialize(ctx) && f.lock();
        check("aux-dump: fixture locks with fractional lead",ready && std::abs(f.input.syncStats().learnedLeadMs-31.4) < .001);
        if (!ready) return;
        f.publish(5,0,aux::FLAG_CUT);
        const auto firstCut = f.capture(5,0);
        f.publish(6,32);
        const auto menu = f.capture(6,0);
        check("aux-sync: a still post-cut picture rejects median MV at two pixels",firstCut.cut && !firstCut.depthValid &&
              !menu.depthValid && f.input.syncStats().state == Search);
        f.publish(7,31,0,51'400);
        const auto still = f.capture(7,0);
        check("aux-sync: still post-cut recovery uses the learned QPC lead",still.mvValid && f.input.syncStats().state == Coast &&
              f.input.syncStats().match.frame == 7 && std::abs(f.input.syncStats().learnedLeadMs-31.4) < .001);
        check("aux-sync: static timing deviation is excluded from live jitter",still.mvValid &&
              std::abs(f.input.syncStats().leadMs-51.4) < .001 && f.input.syncStats().leadJitterMs < .001);
        f.publish(8,0,aux::FLAG_CUT);
        const auto secondCut = f.capture(8,0);
        f.publish(9,224);
        const auto moving = f.capture(9,7);
        check("aux-sync: moving post-cut scene recovers on the first valid pair",secondCut.cut && !secondCut.depthValid &&
              moving.mvValid && f.input.syncStats().state == Locked);
        f.publish(10,0,aux::FLAG_CUT);
        (void)f.capture(10,0);
        ++f.stream;
        for (unsigned n = 11; n <= 14; ++n) {
            const auto dx = n-8;
            f.publish(n,int16_t(dx*32));
            (void)f.capture(n,dx);
        }
        live = f.input.syncStats();
    }
    aux::SyncReplayStats replay;
    const bool read = aux::replaySyncDump(path.c_str(),replay);
    check("aux-dump: offline matcher reproduces live state, cuts, lead and counters",read &&
          replay.locked == 4 && replay.coast == 1 && replay.search == 10 && replay.cuts == 3 &&
          replay.recoveredCuts == 2 && replay.unresolvedCuts == 1 && replay.maxRecoveryFrames == 2 &&
          replay.sync.match.stream == live.match.stream && replay.sync.match.frame == live.match.frame &&
          replay.sync.matched == live.matched && replay.sync.checked == live.checked && replay.sync.own == live.own &&
          replay.sync.clear == live.clear && std::abs(replay.leadP50Ms-31.4) < .001 && replay.jitterP99Ms < .001);
    if (read) std::printf("aux-dump: round-trip file=%ls\n",path.c_str());
    if (read) {
        auto truncated = path;
        truncated += L".truncated";
        std::filesystem::copy_file(path,truncated);
        std::filesystem::resize_file(truncated,std::filesystem::file_size(truncated)-1);
        check("aux-dump: truncated records are rejected",!aux::replaySyncDump(truncated.c_str(),replay));
    }
}

struct TestCommands {
    gfx::ComPtr<ID3D12CommandAllocator> allocator;
    gfx::ComPtr<ID3D12GraphicsCommandList> list;

    bool begin(gfx::D3D12DeviceContext& ctx) {
        return SUCCEEDED(ctx.device()->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) &&
               SUCCEEDED(ctx.device()->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,allocator.Get(),nullptr,IID_PPV_ARGS(&list)));
    }

    bool submit(gfx::D3D12DeviceContext& ctx) {
        if (FAILED(list->Close())) return false;
        ID3D12CommandList* lists[] = {list.Get()};
        ctx.directQueue()->ExecuteCommandLists(1, lists);
        const auto fence = ctx.fenceCompletedValue() + 1;
        return SUCCEEDED(ctx.directQueue()->Signal(ctx.fence(), fence)) && ctx.waitForFenceValue(fence);
    }
};

bool submitAuxDepth(gfx::D3D12DeviceContext& ctx, aux::Input& input, unsigned parity) {
    TestCommands commands;
    if (!commands.begin(ctx)) return false;
    input.record(commands.list.Get(),parity);
    if (!commands.submit(ctx)) return false;
    input.submitted(parity,ctx.fence(),ctx.fenceCompletedValue());
    return true;
}

gfx::ComPtr<ID3D12Resource> sampledTexture(gfx::D3D12DeviceContext& ctx, unsigned w, unsigned h,
                                         DXGI_FORMAT format, const std::vector<uint32_t>& pixels) {
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = w; desc.Height = h; desc.Format = format;
    desc.MipLevels = desc.DepthOrArraySize = 1;
    desc.SampleDesc.Count = 1;
    gfx::ComPtr<ID3D12Resource> texture, upload;
    if (FAILED(ctx.device()->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,
        D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&texture)))) return {};

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    uint64_t bytes = 0;
    ctx.device()->GetCopyableFootprints(&desc,0,1,0,&footprint,nullptr,nullptr,&bytes);
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes; desc.Height = 1;
    desc.MipLevels = desc.DepthOrArraySize = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(ctx.device()->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,
        D3D12_RESOURCE_STATE_GENERIC_READ,nullptr,IID_PPV_ARGS(&upload)))) return {};
    uint8_t* mapped = nullptr;
    const D3D12_RANGE noRead{0,0};
    if (FAILED(upload->Map(0,&noRead,reinterpret_cast<void**>(&mapped)))) return {};
    for (unsigned y = 0; y < h; ++y)
        std::memcpy(mapped + y*footprint.Footprint.RowPitch, pixels.data()+y*w, w*sizeof(uint32_t));
    upload->Unmap(0,nullptr);

    TestCommands commands;
    if (!commands.begin(ctx)) return {};
    D3D12_TEXTURE_COPY_LOCATION source{}, target{};
    source.pResource = upload.Get(); source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    source.PlacedFootprint = footprint;
    target.pResource = texture.Get(); target.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    commands.list->CopyTextureRegion(&target,0,0,0,&source,nullptr);
    D3D12_RESOURCE_BARRIER ready{};
    ready.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    ready.Transition = {texture.Get(),D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
        D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    commands.list->ResourceBarrier(1,&ready);
    return commands.submit(ctx) ? texture : nullptr;
}

float halfMotion(const std::vector<uint8_t>& pixels, unsigned x, unsigned component = 0) {
    uint16_t bits;
    std::memcpy(&bits,pixels.data()+4*x+2*component,2);
    const int exp = (bits >> 10) & 31;
    const float value = std::ldexp(float(bits & 1023) + (exp ? 1024.f : 0.f), (exp ? exp : 1) - 25);
    return (bits & 32768) ? -value : value;
}

float depthPixel(const std::vector<uint8_t>& pixels, unsigned x) {
    float result;
    std::memcpy(&result,pixels.data()+4*x,4);
    return result;
}

void testAuxNrExtentsAndFence(gfx::D3D12DeviceContext& ctx) {
    constexpr unsigned workW=3840, workH=2160, nrW=2560, nrH=1440, renderW=1280, renderH=720;
    AuxMailbox box(L"nr-extents");
    aux::Input input(box.channel.c_str());
    const bool ready = box.view && input.initialize(ctx.device(),workW,workH,nrW,nrH);
    check("aux-nr: separate NR and FG textures initialize",ready && input.nrDepth() && input.nrDepth() != input.depth());
    if (!ready) return;
    const std::vector<AuxCell> cells{{32,0,65535},{32,0,0}};
    const auto select = [&](unsigned frame, bool reset=false) {
        box.publish(workW,workH,renderW,renderH,2,1,1,frame,0,cells);
        return input.select({1,frame},workW,workH,reset,0);
    };
    (void)select(1,true);
    TestCommands nr;
    if (!select(2).mvValid || !nr.begin(ctx)) { check("aux-nr: records first NR pass",false); return; }
    input.recordNr(nr.list.Get(),0,{},false);
    if (!nr.submit(ctx)) { check("aux-nr: records first NR pass",false); return; }
    input.submitted(0,ctx.fence(),ctx.fenceCompletedValue());
    check("aux-nr: NR-only submission establishes NR depth independently",input.nrDepthReady() && !input.fgDepthReady());

    TestCommands fg;
    gfx::ComPtr<ID3D12Fence> gpuGate;
    if (!fg.begin(ctx) || FAILED(ctx.device()->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&gpuGate)))) {
        check("aux-nr: second submission keeps the upload busy",false);
        return;
    }
    input.record(fg.list.Get(),0);
    if (FAILED(fg.list->Close()) || FAILED(ctx.directQueue()->Wait(gpuGate.Get(),1))) {
        check("aux-nr: second submission keeps the upload busy",false);
        return;
    }
    ID3D12CommandList* lists[] = {fg.list.Get()};
    ctx.directQueue()->ExecuteCommandLists(1,lists);
    const auto fgValue = ctx.fenceCompletedValue()+1;
    const bool signaled = SUCCEEDED(ctx.directQueue()->Signal(ctx.fence(),fgValue));
    if (signaled) input.submitted(0,ctx.fence(),fgValue);
    const bool blocked = signaled && !select(3).depthValid;
    const bool released = SUCCEEDED(gpuGate->Signal(1)) && signaled && ctx.waitForFenceValue(fgValue);
    check("aux-nr: latest FG fence protects upload after NR has retired",blocked && released && select(4).mvValid);
    if (!released) return;

    std::vector<uint8_t> nrMotion,nrDepth,fgMotion,fgDepth;
    const bool read = readbackFirstPixels(ctx,input.nrMotion(),DXGI_FORMAT_R16G16_FLOAT,nrW,1,nrMotion,D3D12_RESOURCE_STATE_COMMON) &&
        readbackFirstPixels(ctx,input.nrDepth(),DXGI_FORMAT_R32_FLOAT,nrW,1,nrDepth,D3D12_RESOURCE_STATE_COMMON) &&
        readbackFirstPixels(ctx,input.motion(),DXGI_FORMAT_R16G16_FLOAT,workW,1,fgMotion,D3D12_RESOURCE_STATE_COMMON) &&
        readbackFirstPixels(ctx,input.depth(),DXGI_FORMAT_R32_FLOAT,workW,1,fgDepth,D3D12_RESOURCE_STATE_COMMON);
    check("aux-nr: reversed-Z near=1 and far=0 alongside FG normal-Z near=0 and far=1",read &&
        depthPixel(nrDepth,0) == 1.f && depthPixel(nrDepth,nrW-1) == 0.f &&
        depthPixel(fgDepth,0) == 0.f && depthPixel(fgDepth,workW-1) == 1.f);
    check("aux-nr: same Q4 cells scale to 2560x1440 NR and 3840x2160 FG pixels",read &&
        halfMotion(nrMotion,nrW/2) == 4.f && halfMotion(fgMotion,workW/2) == 6.f);
}

void testAuxCameraLifecycle(gfx::D3D12DeviceContext& ctx) {
    constexpr uint16_t w = 320, h = 180, gw = 16, gh = 8;
    AuxMailbox box(L"camera");
    aux::Input input(box.channel.c_str());
    const bool ready = box.view && input.initialize(ctx.device(),w,h);
    check("aux-camera: isolated mailbox and GPU upload",ready);
    if (!ready) return;

    const std::vector<AuxCell> cells(gw*gh);
    const auto select = [&](unsigned stream, unsigned frame, unsigned parity, uint32_t flags = 0, bool reset = false) {
        box.publish(w,h,w,h,gw,gh,stream,frame,flags,cells);
        return input.select({stream,frame},w,h,reset,parity);
    };
    (void)select(1,1,1,0,true);
    check("aux-camera: fresh selection stays staged until FG record",
          select(1,2,0).mvValid && !input.cameraMotion().valid &&
          submitAuxDepth(ctx,input,0) && input.cameraMotion().valid);
    check("aux-camera: recording the other parity cannot expose a stale camera fit",
          select(1,3,1).mvValid && submitAuxDepth(ctx,input,0) && !input.cameraMotion().valid &&
          submitAuxDepth(ctx,input,1) && input.cameraMotion().valid);

    gfx::ComPtr<ID3D12Fence> gate;
    if (SUCCEEDED(ctx.device()->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&gate)))) {
        input.submitted(1,gate.Get(),1);
        check("aux-camera: busy upload clears the preceding fit",
              !select(1,4,1).depthValid && !input.cameraMotion().valid);
        gate->Signal(1);
    } else {
        check("aux-camera: busy upload clears the preceding fit",false);
        (void)select(1,4,1);
    }

    const auto flagged = select(1,5,0,aux::FLAG_MV_INVALID);
    check("aux-camera: invalid motion keeps depth and records no fit",
          flagged.depthValid && !flagged.mvValid && submitAuxDepth(ctx,input,0) && !input.cameraMotion().valid);
    const auto cut = select(1,6,1,aux::FLAG_CUT);
    check("aux-camera: marked cut invalidates the active fit and held depth",
          cut.cut && !cut.depthValid && !input.fgDepthReady() && !input.cameraMotion().valid);
    check("aux-camera: new fit after cut is confined to the new pair",
          select(1,7,1).mvValid && submitAuxDepth(ctx,input,1) && input.cameraMotion().valid);
    check("aux-camera: reset clears camera and depth readiness",
          !select(1,8,0,0,true).depthValid && !input.fgDepthReady() && !input.cameraMotion().valid);
    check("aux-camera: stream change waits for its own pair",
          !select(2,1,1).mvValid && !input.cameraMotion().valid && select(2,2,0).mvValid &&
          submitAuxDepth(ctx,input,0) && input.cameraMotion().valid);
}

void testAuxNrHud(gfx::D3D12DeviceContext& ctx) {
    constexpr unsigned w=64,h=32;
    AuxMailbox box(L"nr-hud");
    aux::Input input(box.channel.c_str());
    const bool ready = box.view && input.initialize(ctx.device(),2*w,2*h,w,h);
    check("aux-nr: fused NR pipeline initializes",ready);
    if (!ready) return;
    std::vector<uint32_t> stripe(w*h);
    for (unsigned y = 0; y < h; ++y)
        for (unsigned x = 0; x < w; ++x) stripe[y*w+x] = (x/4)%2 ? 0xffffffffu : 0xc0000000u;
    auto color = sampledTexture(ctx,w,h,DXGI_FORMAT_R10G10B10A2_UNORM,stripe);
    std::vector<AuxCell> cells(32,AuxCell{64,0,16384});
    const auto select = [&](unsigned frame, bool reset=false, uint32_t flags=0) {
        box.publish(2*w,2*h,w,h,8,4,1,frame,flags,cells);
        return input.select({1,frame},2*w,2*h,reset,frame%2);
    };
    const auto dispatch = [&](unsigned frame, const aux::FusionInputs& inputs, bool mvInvalid = false) {
        TestCommands commands;
        const auto s = select(frame,false,mvInvalid ? aux::FLAG_MV_INVALID : 0);
        if (!s.depthValid || s.mvValid == mvInvalid || !commands.begin(ctx)) return false;
        if (input.recordNr(commands.list.Get(),frame%2,inputs) != aux::Mode::Hybrid || !commands.submit(ctx)) return false;
        input.submitted(frame%2,ctx.fence(),ctx.fenceCompletedValue());
        return true;
    };
    std::vector<uint8_t> mv,z;
    const auto read = [&] {
        return readbackFirstPixels(ctx,input.nrMotion(),DXGI_FORMAT_R16G16_FLOAT,w,1,mv,D3D12_RESOURCE_STATE_COMMON) &&
            readbackFirstPixels(ctx,input.nrDepth(),DXGI_FORMAT_R32_FLOAT,w,1,z,D3D12_RESOURCE_STATE_COMMON);
    };
    (void)select(1,true);
    check("aux-nr: colorless fusion preserves scaled native motion and continuous reversed depth",dispatch(2,{}) &&
        read() && halfMotion(mv,20) == 4.f && std::abs(depthPixel(z,20)-16384.f/65535.f) < .0001f);
    // Both NVOF components are zero. Native MV is 4px even inside a smooth cell region.
    auto stationaryFlow = sampledTexture(ctx,w,h,DXGI_FORMAT_R16G16_FLOAT,std::vector<uint32_t>(w*h,0));
    const std::array<uint8_t,4> zeroMotion{};
    check("aux-nr: colorless NVOF contradiction writes static HUD motion and nearest reversed depth",
          stationaryFlow && dispatch(3,{nullptr,nullptr,stationaryFlow.Get()}) && read() &&
          std::memcmp(mv.data()+4*20,zeroMotion.data(),zeroMotion.size()) == 0 && depthPixel(z,20) == 1.f);
    bool fused = bool(color);
    for (unsigned frame = 4; frame <= 8 && fused; ++frame)
        fused = dispatch(frame,{color.Get(),color.Get(),nullptr});
    check("aux-nr: HUD contradiction latches zero MV and nearest reversed-Z depth",fused && read() &&
        halfMotion(mv,20) == 0.f && depthPixel(z,20) == 1.f);

    for (unsigned i = 0; i < cells.size(); ++i)
        cells[i] = i%2 == 0 ? AuxCell{32767,0,16384} : AuxCell{-32767,0,16512};
    check("aux-nr: unusable motion does not break smooth depth interpolation",dispatch(9,{},true) &&
          read() && std::abs(depthPixel(z,7)-16440.f/65535.f) < .000001f);
}

void testAuxFuseCamera(gfx::D3D12DeviceContext& ctx) {
    constexpr uint16_t w = 320, h = 180, gw = 20, gh = 12;
    constexpr float fov = 1.1f, sourceNear = .05f;
    const double sx = 0.5*w/(std::tan(double(fov)*0.5)*w/h);
    const double sy = -0.5*h/std::tan(double(fov)*0.5);
    const double cy = std::cos(.36), syaw = std::sin(.36), cp = std::cos(-.08), sp = std::sin(-.08);
    const std::array<std::array<double,3>,3> rot{{
        {cy,syaw*sp,syaw*cp}, {0,cp,-sp}, {-syaw,cy*sp,cy*cp}}};
    const std::array<double,3> trans{.08,-.04,-.02};
    const auto project = [&](double x, double y, uint16_t z) {
        const double rx = (x + .5 - .5*w)/sx, ry = (y + .5 - .5*h)/sy;
        const double iz = z/(65535.0*sourceNear);
        std::array<double,3> q{};
        for (unsigned r = 0; r < 3; ++r) q[r] = rot[r][0]*rx + rot[r][1]*ry + rot[r][2] + iz*trans[r];
        return std::array<double,2>{sx*q[0]/q[2] + .5*w - .5, sy*q[1]/q[2] + .5*h - .5};
    };
    const uint16_t nearZ = 26214, farZ = 384;
    const auto backgroundDepth = [&](unsigned y, unsigned x) -> uint16_t {
        if (y < 4) return 0;
        if (y < 9) return farZ;
        return uint16_t(2800 + 35*x);
    };
    std::vector<AuxCell> cells(gw*gh);
    for (unsigned y = 0; y < gh; ++y) {
        for (unsigned x = 0; x < gw; ++x) {
            auto& cell = cells[y*gw+x];
            // The packed silhouette extends past the visible foreground.
            if (x >= 6 && x < 10) {
                cell = {4*16,0,nearZ};
                continue;
            }
            cell.z = backgroundDepth(y,x);
            const double px = (x + .5)*w/gw - .5, py = (y + .5)*h/gh - .5;
            const auto dst = project(px,py,cell.z);
            cell.mx = int16_t(std::lround(16*(dst[0] - px)));
            cell.my = int16_t(std::lround(16*(dst[1] - py)));
        }
    }
    const auto gray10 = [](unsigned value) { return 0xc0000000u | value | (value << 10) | (value << 20); };
    const uint32_t foreground = 0xc0000000u | 975u | (120u << 10) | (810u << 20);
    std::vector<uint32_t> previous(w*h), current(w*h);
    for (unsigned y = 0; y < h; ++y)
        for (unsigned x = 0; x < w; ++x)
            previous[y*w+x] = x >= 100 && x < 152 ? foreground :
                gray10(unsigned(std::lround(430 + 240*std::sin(.29*x + .04*y) + 130*std::cos(.17*y - .09*x))));
    for (unsigned y = 0; y < h; ++y) {
        for (unsigned x = 0; x < w; ++x) {
            if (x >= 96 && x < 148) {
                current[y*w+x] = foreground;
                continue;
            }
            const auto dst = project(x,y,backgroundDepth(y*gh/h,x*gw/w));
            const double u = std::clamp(dst[0],0.0,double(w-1)), v = std::clamp(dst[1],0.0,double(h-1));
            const unsigned u0 = unsigned(u), v0 = unsigned(v), u1 = std::min(u0+1,unsigned(w-1)), v1 = std::min(v0+1,unsigned(h-1));
            const auto channel = [&](unsigned shift) {
                const auto sample = [&](unsigned px, unsigned py) { return double((previous[py*w+px] >> shift) & 1023); };
                return uint32_t(std::lround(std::lerp(std::lerp(sample(u0,v0),sample(u1,v0),u-u0),
                                                       std::lerp(sample(u0,v1),sample(u1,v1),u-u0),v-v0))) << shift;
            };
            current[y*w+x] = 0xc0000000u | channel(0) | channel(10) | channel(20);
        }
    }
    auto prior = sampledTexture(ctx,w,h,DXGI_FORMAT_R10G10B10A2_UNORM,previous);
    auto next = sampledTexture(ctx,w,h,DXGI_FORMAT_R10G10B10A2_UNORM,current);
    const aux::FusionInputs colors{next.Get(),prior.Get(),nullptr};
    SetEnvironmentVariableW(L"VEYRA_AUX_MODE",L"hybrid");
    struct Readback { std::vector<uint8_t> mv, z; aux::CameraMotion fit; bool ready = false, cutCleared = false; };
    const auto run = [&](const wchar_t* name, bool enabled, bool estimate) {
        SetEnvironmentVariableW(L"VEYRA_AUX_CAMERA_FUSE",enabled ? nullptr : L"0");
        AuxMailbox box(name);
        aux::Input input(box.channel.c_str());
        Readback result;
        if (!prior || !next || !box.view || !input.initialize(ctx.device(),w,h) || input.cameraFuseEnabled() != enabled)
            return result;
        const auto select = [&](uint32_t frame, uint32_t flags, bool reset) {
            box.publish(w,h,w,h,gw,gh,1,frame,flags,cells);
            return input.select({1,frame},w,h,reset,frame%2,nullptr,estimate);
        };
        (void)select(1,0,true);
        TestCommands commands;
        result.ready = select(2,0,false).mvValid && commands.begin(ctx) &&
            input.record(commands.list.Get(),0,colors) == aux::Mode::Hybrid && commands.submit(ctx);
        if (!result.ready) return result;
        input.submitted(0,ctx.fence(),ctx.fenceCompletedValue());
        result.fit = input.cameraMotion();
        result.cutCleared = select(3,aux::FLAG_CUT,false).cut && !input.cameraMotion().valid;
        result.ready = readbackFirstPixels(ctx,input.motion(),DXGI_FORMAT_R16G16_FLOAT,w,h,result.mv,D3D12_RESOURCE_STATE_COMMON) &&
            readbackFirstPixels(ctx,input.depth(),DXGI_FORMAT_R32_FLOAT,w,h,result.z,D3D12_RESOURCE_STATE_COMMON);
        return result;
    };
    const auto enabled = run(L"camera-fuse-on",true,true);
    const auto disabled = run(L"camera-fuse-off",false,true);
    const auto invalid = run(L"camera-fuse-invalid",true,false);
    SetEnvironmentVariableW(L"VEYRA_AUX_CAMERA_FUSE",nullptr);
    check("aux-camera-fuse: fitted pair, A/B override and invalid-fit baseline use the same color branch",
          enabled.ready && disabled.ready && invalid.ready && enabled.fit.valid && disabled.fit.valid && !invalid.fit.valid);
    if (!enabled.ready || !disabled.ready || !invalid.ready) return;
    check("aux-camera-fuse: disabled and invalid fit produce byte-identical motion and depth",
          disabled.mv == invalid.mv && disabled.z == invalid.z);
    check("aux-camera-fuse: a cut clears the fit before the next FG record",enabled.cutCleared);
    const unsigned inside = 75*w + 121;
    check("aux-camera-fuse: foreground interior preserves motion and foreground depth exactly",
          halfMotion(enabled.mv,inside) == 4.f && halfMotion(enabled.mv,inside,1) == 0.f &&
          depthPixel(enabled.z,inside) == depthPixel(disabled.z,inside) && depthPixel(enabled.z,inside) < .21f);

    const auto checkRim = [&](unsigned fromY, unsigned toY, uint16_t z, const char* label) {
        unsigned selected = 0;
        double maxSelectedError = 0;
        const float expectedDepth = std::clamp((1000.f/999.9f)*(1.f - .1f*(z/65535.f)/sourceNear),0.f,1.f);
        for (unsigned y = fromY; y < toY; ++y) {
            for (unsigned x = 151; x < 158; ++x) {
                const unsigned index = y*w+x;
                const auto dst = project(x,y,z);
                const auto error = [&](const auto& readback) {
                    return std::hypot(halfMotion(readback.mv,index) - (dst[0]-x),
                                      halfMotion(readback.mv,index,1) - (dst[1]-y));
                };
                const double e = error(enabled);
                if (e < .25 && error(disabled) >= .25 && std::abs(depthPixel(enabled.z,index)-expectedDepth) < 1e-6f) {
                    ++selected;
                    maxSelectedError = std::max(maxSelectedError,e);
                }
            }
        }
        std::printf("aux-camera-fuse: %s selected=%u maxErrorPx=%.6f\n",label,selected,maxSelectedError);
        check(label, selected >= 10);
    };
    checkRim(30,46,0,"sky rim uses sub-pixel rotation with infinite background depth");
    checkRim(76,105,farZ,"finite rim uses sub-pixel rigid motion with the supplying background depth");
}

#include "AuxSparseGpuTests.h"
#include "AuxVga5GpuTests.h"
#include "AuxVga55GpuTests.h"
#include "AuxVga57GpuTests.h"
#include "AuxVga58GpuTests.h"

void testAuxSilhouette(gfx::D3D12DeviceContext& ctx) {
    constexpr uint16_t w = 240, h = 144, gw = 20, gh = 12;
    constexpr AuxCell person{0,0,24576}, background{24*16,0,8192};
    testing::AuxFixtureEnv mode(L"VEYRA_AUX_MODE");
    if (!mode.set(L"hybrid")) { check("aux-rim: set hybrid mode",false); return; }
    AuxMailbox box(L"silhouette");
    aux::Input input(box.channel.c_str());
    const bool ready = box.view && input.initialize(ctx.device(),w,h);
    check("aux-rim: isolated FG pipeline",ready);
    if (!ready) return;
    std::vector<AuxCell> cells(gw*gh);
    for (unsigned i = 0; i < cells.size(); ++i) cells[i] = i%gw < 8 ? person : background;
    std::vector<uint8_t> mv,z;
    uint32_t frame = 0;
    const auto render = [&](ID3D12Resource* now, ID3D12Resource* prior, bool reset, bool perPixel = false) {
        if (!now || !prior) return false;
        if (reset) {
            ++frame;
            (void)input.select({1,frame},w,h,true,frame%2,nullptr,false);
        }
        ++frame;
        box.publish(w,h,w,h,perPixel ? w : gw,perPixel ? h : gh,1,frame,0,cells);
        TestCommands cmd;
        if (!input.select({1,frame},w,h,false,frame%2,nullptr,false).mvValid || !cmd.begin(ctx) ||
            input.record(cmd.list.Get(),frame%2,{now,prior,nullptr}) != aux::Mode::Hybrid || !cmd.submit(ctx)) return false;
        input.submitted(frame%2,ctx.fence(),ctx.fenceCompletedValue());
        return readbackFirstPixels(ctx,input.motion(),DXGI_FORMAT_R16G16_FLOAT,w,h,mv,D3D12_RESOURCE_STATE_COMMON) &&
               readbackFirstPixels(ctx,input.depth(),DXGI_FORMAT_R32_FLOAT,w,h,z,D3D12_RESOURCE_STATE_COMMON);
    };
    const auto pair = [&](unsigned i, AuxCell expected) {
        const float depth = (1000.f/999.9f)*(1.f - 2.f*expected.z/65535.f);
        return halfMotion(mv,i) == expected.mx/16.f && halfMotion(mv,i,1) == expected.my/16.f &&
               std::abs(depthPixel(z,i) - depth) < 1e-6f;
    };

    // The actual silhouette ends four pixels beyond the coarse edge at 96.
    // A stationary white overlay at 144..151 has no stationary surface below it.
    std::vector<uint32_t> pixels(w*h);
    gfx::ComPtr<ID3D12Resource> phases[2];
    for (unsigned phase = 0; phase < 2; ++phase) {
        for (unsigned i = 0; i < pixels.size(); ++i) {
            const unsigned x = i%w;
            pixels[i] = x < 100 ? 0xff2040e0u : x >= 144 && x < 152 ? 0xffffffffu :
                        ((x/24 + phase)%2 ? 0xff181818u : 0xff565656u);
        }
        phases[phase] = sampledTexture(ctx,w,h,DXGI_FORMAT_R8G8B8A8_UNORM,pixels);
    }
    unsigned rim = 0, hud = 0;
    for (unsigned n = 0; n < 10; ++n) {
        if (!render(phases[n%2].Get(),phases[1-n%2].Get(),n == 0)) break;
        for (unsigned x = 96; x < 100; ++x) rim += pair(72*w+x,person);
        const unsigned i = 72*w+147;
        hud += n < 4 ? pair(i,background) :
            halfMotion(mv,i) == 0.f && halfMotion(mv,i,1) == 0.f && depthPixel(z,i) == 0.f;
    }
    std::printf("aux-rim: stationary foreground=%u/40 HUD frames=%u/10\n",rim,hud);
    check("aux-rim: selected stationary foreground never latches HUD over ten frames",rim == 40);
    check("aux-rim: stationary overlay over +24 px motion latches on frame five",hud == 10);

    // x=93..95 and all nine local taps stay still inside the arm cell. The
    // near references at x=78,90 flicker. The +24 warp differs by 4/255, enough
    // to contradict static luma but still inside the temporal voting band.
    for (unsigned phase = 0; phase < 2; ++phase) {
        for (unsigned i = 0; i < pixels.size(); ++i) {
            const unsigned x = i%w;
            pixels[i] = x <= 90 && phase ? 0xff909090u : x >= 115 ? 0xff747474u : 0xff707070u;
        }
        phases[phase] = sampledTexture(ctx,w,h,DXGI_FORMAT_R8G8B8A8_UNORM,pixels);
    }
    unsigned moving = 0, stationary = 0, latched = 0;
    for (unsigned n = 0; n < 10; ++n) {
        const unsigned flicker = 1 - n%2;
        if (!render(phases[flicker].Get(),phases[1-flicker].Get(),n == 0)) break;
        for (unsigned x = 93; x < 96; ++x) {
            const unsigned i = 72*w+x;
            if (flicker) moving += pair(i,background);
            else stationary += pair(i,person);
            latched += depthPixel(z,i) == 0.f;
        }
    }
    std::printf("aux-rim: intermittent +24=%u/15 stationary=%u/15 false HUD=%u/30\n",moving,stationary,latched);
    check("aux-rim: five alternating background selections cannot latch the stationary arm",
          moving == 15 && stationary == 15 && latched == 0);

    // Both vectors are fast, but the +8 geometric warp still matches the arm.
    for (unsigned i = 7; i < cells.size(); i += gw) cells[i].mx = 8*16;
    unsigned matched = 0;
    for (unsigned n = 0; n < 5; ++n) {
        if (!render(phases[1].Get(),phases[1].Get(),n == 0)) break;
        for (unsigned x = 93; x < 96; ++x) matched += pair(72*w+x,background);
    }
    check("aux-rim: matching geometric warp vetoes HUD even when both vectors are fast",matched == 15);
    for (unsigned i = 7; i < cells.size(); i += gw) cells[i] = person;

    // Both warps fail, including the foreground-dilated cell's own centre.
    // The entire low-contrast wake should take the far pair in this case.
    auto prior = sampledTexture(ctx,w,h,DXGI_FORMAT_R8G8B8A8_UNORM,std::vector<uint32_t>(w*h,0xff000000u));
    for (unsigned i = 0; i < pixels.size(); ++i)
        pixels[i] = i%w < 93 || (i%w == 94 && i/w%3 == 0) ? 0xff707070u : 0xff6b6b6bu;
    auto reveal = sampledTexture(ctx,w,h,DXGI_FORMAT_R8G8B8A8_UNORM,pixels);
    unsigned wake = 0;
    if (render(reveal.Get(),prior.Get(),true)) {
        for (unsigned y = 12; y < 132; ++y)
            for (unsigned x = 92; x < 96; ++x) wake += pair(y*w+x,background);
    }
    std::printf("aux-rim: fully disoccluded wake=%u/480\n",wake);
    check("aux-rim: a contaminated near centre cannot win the newly exposed strip",wake == 480);

    // Restore the actual foreground history through the +2 tap of x=92.
    // The same noisy edge must preserve that visible foreground pixel.
    for (unsigned i = 0; i < pixels.size(); ++i) pixels[i] = i%w < 95 ? 0xff707070u : 0xff000000u;
    auto edgePrior = sampledTexture(ctx,w,h,DXGI_FORMAT_R8G8B8A8_UNORM,pixels);
    unsigned recovered = 0;
    if (render(reveal.Get(),edgePrior.Get(),true)) {
        for (unsigned y = 12; y < 132; ++y)
            for (unsigned x = 92; x < 96; ++x) recovered += pair(y*w+x,x < 93 ? person : background);
    }
    std::printf("aux-rim: low-contrast disocclusion=%u/480\n",recovered);
    check("aux-rim: disocclusion follows the noisy colour edge inside a near cell",recovered == 480);

    // One cell per pixel, constant colour and equal temporal costs make the
    // centre win before cleanup. Check both directions and every output pair.
    constexpr AuxCell nearPair{-48,16,24576}, farPair{128,-32,8192};
    const auto block = [](unsigned x, unsigned y) { return x >= 60 && x < 120 && y >= 36 && y < 108; };
    cells.resize(w*h);
    for (unsigned i = 0; i < cells.size(); ++i) cells[i] = block(i%w,i/w) ? nearPair : farPair;
    cells[48*w+116] = cells[60*w+116] = cells[61*w+116] = cells[84*w+119] = farPair;
    cells[48*w+123] = cells[60*w+123] = cells[60*w+124] = cells[72*w+120] = nearPair;
    unsigned wrong = 0;
    const bool cleaned = render(prior.Get(),prior.Get(),true,true);
    if (cleaned) {
        for (unsigned i = 0; i < cells.size(); ++i) wrong += !pair(i,block(i%w,i/w) ? nearPair : farPair);
    }
    std::printf("aux-rim: discrete-pair mismatches=%u/%u\n",wrong,unsigned(cells.size()));
    check("aux-rim: dots, two-pixel specks and edge teeth removed with exact corners",cleaned && wrong == 0);

    // With one grid sample per pixel and equal RGB, the first pass returns
    // the centre exactly. Compare against the two GPU-encoded reference pairs.
    std::fill(cells.begin(),cells.end(),farPair);
    const auto rect = [&](unsigned x, unsigned y, unsigned dx, unsigned dy) {
        for (unsigned j = y; j < y+dy; ++j)
            std::fill_n(cells.begin()+j*w+x,dx,nearPair);
    };
    rect(20,20,2,2);
    rect(40,20,2,3);
    rect(60,20,3,2);
    rect(80,20,3,3);
    rect(100,20,6,6);
    for (unsigned width : {1u,2u}) {
        const unsigned base = width*48;
        rect(20,base,24,width);
        rect(60,base,width,24);
        for (unsigned k = 0; k < 24; ++k) rect(92+k,base+k,width,1);
    }
    if (!render(prior.Get(),prior.Get(),true,true) || !pair(0,farPair) || !pair(102+22*w,nearPair)) {
        check("aux-ring: exact GPU reference pairs",false);
        return;
    }
    const auto exact = [&](unsigned i, bool nearLayer) {
        const unsigned ref = nearLayer ? 102+22*w : 0;
        return !std::memcmp(mv.data()+4*i,mv.data()+4*ref,4) && !std::memcmp(z.data()+4*i,z.data()+4*ref,4);
    };
    unsigned dots = 0, shortBlocks = 0, corners = 0, lines = 0;
    for (unsigned y = 16; y < 128; ++y) {
        for (unsigned x = 16; x < 120; ++x) {
            const unsigned i = y*w+x;
            const bool present = cells[i].z == nearPair.z;
            if (y < 40) {
                if (x < 32) dots += !exact(i,false);
                else if (x < 72) shortBlocks += !exact(i,present && (x < 52 ? y == 21 : x == 61));
                else corners += !exact(i,present);
            } else {
                // rc.1 removes a one-pixel diagonal and unsupported endpoints.
                // All these narrow strokes have at most four same-layer neighbours.
                const unsigned support = (cells[i-1].z == nearPair.z) + (cells[i+1].z == nearPair.z) +
                                         (cells[i-w].z == nearPair.z) + (cells[i+w].z == nearPair.z);
                lines += !exact(i,present && support >= 2);
            }
        }
    }
    std::printf("aux-ring: mismatches 2x2=%u 2x3/3x2=%u corners=%u lines=%u\n",dots,shortBlocks,corners,lines);
    check("aux-ring: isolated 2x2 fully removed",dots == 0);
    check("aux-ring: 2x3 and 3x2 each shrink to two centre pixels",shortBlocks == 0);
    check("aux-ring: 3x3 and 6x6 corners are bit-exact",corners == 0);
    check("aux-ring: 1px/2px horizontal, vertical and diagonal outputs match rc.1",lines == 0);
}

void testAuxFuse(gfx::D3D12DeviceContext& ctx, const wchar_t* name, aux::Mode expected) {
    constexpr uint16_t w = 64, h = 32, gw = 8, gh = 4;
    SetEnvironmentVariableW(L"VEYRA_AUX_MODE",name);
    AuxMailbox box(name);
    aux::Input input(box.channel.c_str());
    const auto label = [&](const char* what) { return std::string("aux-fuse:") + aux::modeName(expected) + " " + what; };
    const auto test = [&](const char* what, bool ok) { check(label(what).c_str(),ok); };
    const bool ready = box.view && input.initialize(ctx.device(),w,h);
    test("pipeline and mode", ready && input.configuredMode() == expected);
    if (!ready) return;

    const auto color = [](unsigned x, unsigned y) {
        uint32_t n = x*374761393u + y*668265263u;
        n = (n ^ (n >> 13)) * 1274126177u;
        n >>= 22;
        return 0xc0000000u | n | (n << 10) | (n << 20);
    };
    std::vector<uint32_t> prev(w*h), next(w*h);
    for (unsigned y = 0; y < h; ++y)
        for (unsigned x = 0; x < w; ++x) prev[y*w+x] = color(x,y);
    auto previous = sampledTexture(ctx,w,h,DXGI_FORMAT_R10G10B10A2_UNORM,prev);
    auto flow = sampledTexture(ctx,w,h,DXGI_FORMAT_R16G16_FLOAT,std::vector<uint32_t>(w*h,0x4800)); // +8 px
    aux::FusionInputs fusion{previous.Get(),previous.Get(),flow.Get()};
    test("RGB10 and NVOF textures", previous && flow);
    if (!previous || !flow) return;

    std::vector<AuxCell> cells(gw*gh);
    std::vector<uint8_t> mv,z;
    constexpr uint32_t stream = 1;
    uint32_t frame = 0;
    const auto select = [&](bool reset) {
        ++frame;
        box.publish(w,h,w,h,gw,gh,stream,frame,0,cells);
        return input.select({stream,frame},w,h,reset,frame%2);
    };
    const auto dispatch = [&](const aux::FusionInputs& inputs, aux::Mode active, bool readback = true) {
        if (!select(false).mvValid) return false;
        TestCommands command;
        if (!command.begin(ctx) || input.record(command.list.Get(),frame%2,inputs) != active || !command.submit(ctx)) return false;
        input.submitted(frame%2,ctx.fence(),ctx.fenceCompletedValue());
        return !readback ||
            (readbackFirstPixels(ctx,input.motion(),DXGI_FORMAT_R16G16_FLOAT,w,1,mv,D3D12_RESOURCE_STATE_COMMON) &&
             readbackFirstPixels(ctx,input.depth(),DXGI_FORMAT_R32_FLOAT,w,1,z,D3D12_RESOURCE_STATE_COMMON));
    };
    (void)select(true);
    for (unsigned i = 0; i < cells.size(); ++i) cells[i] = {int16_t(8*(i%gw)),0,uint16_t(16000+75*(i%gw))};
    test("default resources select the legacy raw unpack", dispatch({},aux::Mode::Raw) && std::abs(halfMotion(mv,19)-1.f) < .001f);
    const float interiorMv = expected == aux::Mode::Raw ? 1.f : .96875f;
    test("interior interpolation matches mode", dispatch(fusion,expected) && std::abs(halfMotion(mv,19)-interiorMv) < .002f);

    for (unsigned i = 0; i < cells.size(); ++i) cells[i] = i%gw < 4 ? AuxCell{64,0,26214} : AuxCell{-64,0,3277};
    for (unsigned y = 0; y < h; ++y) {
        for (unsigned x = 0; x < w; ++x) {
            const int prevX = int(x) + (x < w/2 ? 4 : -4);
            next[y*w+x] = prev[y*w+unsigned(prevX)];
        }
    }
    auto current = sampledTexture(ctx,w,h,DXGI_FORMAT_R10G10B10A2_UNORM,next);
    fusion.current = current.Get();
    // At x=30, two diagonal taps cross the edge. On this noise pattern
    // their mean error is 0.057565, outside the 0.05 visibility band.
    const bool noisyEdge = current && dispatch(fusion,expected);
    if (noisyEdge) {
        std::printf("aux-fuse:%s noisy edge x29..33=%g,%g,%g,%g,%g\n",aux::modeName(expected),
                    halfMotion(mv,29),halfMotion(mv,30),halfMotion(mv,31),halfMotion(mv,32),halfMotion(mv,33));
    }
    test("noisy disocclusion retains visible pairs and resolves the weak tie",
         noisyEdge && halfMotion(mv,29) == 4.f && halfMotion(mv,33) == -4.f &&
         depthPixel(z,29) < .21f && depthPixel(z,33) > .89f &&
         (expected == aux::Mode::Raw ? halfMotion(mv,30) == 4.f && depthPixel(z,30) < .21f :
                                      halfMotion(mv,30) == -4.f && depthPixel(z,30) > .89f));
    // Make the +4 warp at x=30 genuinely visible, including both +2 taps.
    for (unsigned y : {0u,2u}) prev[y*w+36] = prev[y*w+28];
    previous = sampledTexture(ctx,w,h,DXGI_FORMAT_R10G10B10A2_UNORM,prev);
    fusion.previous = previous.Get();
    test("silhouette keeps separated MV and normal-Z depth", current && previous && dispatch(fusion,expected) &&
         halfMotion(mv,30) == 4.f && halfMotion(mv,33) == -4.f && depthPixel(z,30) < .21f && depthPixel(z,33) > .89f);

    for (unsigned y = 0; y < h; ++y)
        for (unsigned x = 0; x < w; ++x) next[y*w+x] = prev[y*w+std::min(x+8,unsigned(w-1))];
    current = sampledTexture(ctx,w,h,DXGI_FORMAT_R10G10B10A2_UNORM,next);
    fusion.current = current.Get();
    test("only hybrid can win with the NVOF silhouette candidate", current && dispatch(fusion,expected) &&
         ((halfMotion(mv,30) == 8.f) == (expected == aux::Mode::Hybrid)));

    if (expected != aux::Mode::Raw) {
        const auto rgb10 = [](float r, float g, float b) {
            return 0xc0000000u | uint32_t(std::lround(r*1023)) |
                (uint32_t(std::lround(g*1023)) << 10) | (uint32_t(std::lround(b*1023)) << 20);
        };
        const auto setPair = [&](const auto& curr, const auto& prior) {
            for (unsigned y = 0; y < h; ++y) {
                for (unsigned x = 0; x < w; ++x) {
                    next[y*w+x] = curr(x);
                    prev[y*w+x] = prior(x);
                }
            }
            current = sampledTexture(ctx,w,h,DXGI_FORMAT_R10G10B10A2_UNORM,next);
            previous = sampledTexture(ctx,w,h,DXGI_FORMAT_R10G10B10A2_UNORM,prev);
            fusion.current = current.Get();
            fusion.previous = previous.Get();
            (void)select(true);
            return current && previous && dispatch(fusion,expected);
        };
        constexpr uint16_t nearDepth = 26214, farDepth = 3277;
        const auto setLayers = [&](int16_t foregroundMv, int16_t backgroundMv) {
            for (unsigned i = 0; i < cells.size(); ++i)
                cells[i] = i%gw < 4 ? AuxCell{foregroundMv,0,nearDepth} : AuxCell{backgroundMv,0,farDepth};
        };
        const auto pairAt = [&](unsigned x, float motion, bool expectFar) {
            const float depth = depthPixel(z,x);
            return halfMotion(mv,x) == motion && (expectFar ? depth > .89f : depth < .21f);
        };

        const uint32_t white = rgb10(.9f,.9f,.9f), cloud = rgb10(.50f,.57f,.65f);
        const uint32_t shiftedCloud = rgb10(.51f,.58f,.66f);
        setLayers(0,16*16);
        // A nearly flat background gives the static warp a slightly lower
        // error despite a valid +16 px background vector in the silhouette rim.
        test("smooth moving rim keeps +16 px and far depth",
             setPair([&](unsigned x) { return x < 32 ? white : cloud; },
                     [&](unsigned x) { return x < 32 ? white : x < 44 ? cloud : shiftedCloud; }) &&
             pairAt(34,16.f,true) && pairAt(35,16.f,true));

        const uint32_t background = rgb10(.2f,.3f,.4f), priorSurface = rgb10(.53f,.59f,.65f);
        setLayers(0,-16*16);
        // At x=31 the native centre cell is foreground. The true background
        // warp reaches the previous white occluder and both temporal costs fail.
        test("disoccluded rim keeps background -16 px paired with far depth",
             setPair([&](unsigned x) { return x < 29 ? white : background; },
                     [&](unsigned x) { return x < 25 ? white : priorSurface; }) &&
             pairAt(31,-16.f,true));

        const uint32_t foreground = rgb10(.68f,.74f,.79f);
        const uint32_t shiftedForeground = rgb10(.69f,.75f,.80f);
        setLayers(4*16,-4*16);
        // Flow (+8) matches better by a few RGB levels at x=30. Native (+4)
        // still explains the foreground cleanly and must keep its depth pair.
        test("small NVOF cost advantage preserves valid native +4 px and near depth",
             setPair([&](unsigned x) { return x < 33 ? foreground : background; },
                     [&](unsigned x) { return x < 32 ? background : x < 36 ? shiftedForeground : foreground; }) &&
             pairAt(30,4.f,false));
    }

    for (unsigned y = 0; y < h; ++y)
        for (unsigned x = 0; x < w; ++x) prev[y*w+x] = ((x/4)%2) ? 0xffffffffu : 0xc0000000u;
    previous = sampledTexture(ctx,w,h,DXGI_FORMAT_R10G10B10A2_UNORM,prev);
    fusion.current = fusion.previous = previous.Get();
    std::fill(cells.begin(),cells.end(),AuxCell{64,0,16384});
    (void)select(true);
    bool history = previous && dispatch(fusion,expected) && halfMotion(mv,20) == 4.f && depthPixel(z,20) > .49f;
    for (unsigned i = 0; i < 3 && history; ++i) history = dispatch(fusion,expected,false);
    history = history && dispatch(fusion,expected);
    test("HUD history latches zero MV and nearest depth in fused modes", history &&
        (expected == aux::Mode::Raw ? halfMotion(mv,20) == 4.f && depthPixel(z,20) > .49f :
                                     halfMotion(mv,20) == 0.f && depthPixel(z,20) == 0.f));
    std::fill(cells.begin(),cells.end(),AuxCell{0,0,16384});
    bool still = true;
    for (unsigned i = 0; i < 12 && still; ++i) still = dispatch(fusion,expected,i == 11);
    test("stationary frames preserve the fused HUD latch", still && halfMotion(mv,20) == 0.f &&
        (expected == aux::Mode::Raw ? depthPixel(z,20) > .49f : depthPixel(z,20) == 0.f));
    std::fill(cells.begin(),cells.end(),AuxCell{64,0,16384});
    (void)select(true);
    test("reset clears the HUD latch", previous && dispatch(fusion,expected) &&
         halfMotion(mv,20) == 4.f && depthPixel(z,20) > .49f);
}

#include "AuxLumaSyncTests.h"
#include "AuxUiMaskGpuTests.h"

} // namespace

int wmain(int argc, wchar_t** argv) {
    const std::wstring_view option = argc == 2 ? argv[1] : L"";
    static constexpr std::pair<std::wstring_view,Orbit> orbits[] = {
        {L"--aux-orbit",Orbit::Vga4}, {L"--aux-orbit-vga5",Orbit::Vga5}, {L"--aux-orbit-vga54",Orbit::Vga54},
        {L"--aux-orbit-live",Orbit::Live}, {L"--aux-orbit-live54",Orbit::Live54},
        {L"--aux-orbit-live55",Orbit::Live55}, {L"--aux-orbit-cut54",Orbit::Cut54}, {L"--aux-orbit-cut55",Orbit::Cut55},
        {L"--aux-orbit-dense54",Orbit::Dense54}, {L"--aux-orbit-dense55",Orbit::Dense55},
        {L"--aux-orbit-over55",Orbit::Over55}, {L"--aux-orbit-live56",Orbit::Live56},
        {L"--aux-orbit-cut56",Orbit::Cut56}, {L"--aux-orbit-over56",Orbit::Over56},
        {L"--aux-orbit-dense56",Orbit::Dense56}};
    const auto orbit = std::ranges::find(orbits,option,&std::pair<std::wstring_view,Orbit>::first);
    if (argc != 1 && orbit == std::end(orbits)) {
        aux::SyncReplayStats replay;
        if (argc != 3 || std::wstring_view(argv[1]) != L"--replay" || !aux::replaySyncDump(argv[2],replay)) {
            std::fputs("Expected --replay <valid paired dump> or --aux-orbit[-vga5|-vga54|-live|-live54|-live55|-cut54|-cut55|-dense54|-dense55|-over55|-live56|-cut56|-over56|-dense56]\n",stderr);
            return 2;
        }
        const auto& s = replay.sync;
        const auto frames = replay.locked + replay.coast + replay.search;
        std::puts(std::format("frames={} LOCKED={} COAST={} SEARCH={} coverage={:.1f}%",
            frames,replay.locked,replay.coast,replay.search,100.0*(replay.locked+replay.coast)/frames).c_str());
        std::puts(std::format("cuts={} recovered={} unresolved={} maxRecoveryFrames={} leadP50Ms={:.3f} leadP99Ms={:.3f} jitterP50Ms={:.3f} jitterP99Ms={:.3f}",
            replay.cuts,replay.recoveredCuts,replay.unresolvedCuts,replay.maxRecoveryFrames,
            replay.leadP50Ms,replay.leadP99Ms,replay.jitterP50Ms,replay.jitterP99Ms).c_str());
        std::puts(std::format("checked={} clear={} own={} minus2={} minus1={} plus1={} plus2={} slips={}",
            s.checked,s.clear,s.own,s.minus2,s.minus1,s.plus1,s.plus2,s.slips).c_str());
        return 0;
    }
    std::printf("guidance-provider: device bootstrap\n");
    gfx::D3D12DeviceContext ctx;
    gfx::DeviceContextDesc desc;
    desc.enableDebugLayer = true;
    if (GetEnvironmentVariableW(L"VEYRA_AUX_GPU_VALIDATION",nullptr,0)) {
        gfx::ComPtr<ID3D12Debug1> debug;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) debug->SetEnableGPUBasedValidation(TRUE);
    }
    Status status;
    if (!ctx.initialize(desc, status)) {
        std::printf("guidance-provider: device init FAILED (no GPU run)\n");
        return 1;
    }

    if (orbit != std::end(orbits)) {
        const bool ok = benchmarkAuxOrbit(ctx,orbit->second);
        ctx.shutdown();
        return ok ? 0 : 1;
    }

    std::printf("guidance-provider: zero provider initialize\n");
    GuidanceConfig cfg;
    cfg.workingWidth = 1920;
    cfg.workingHeight = 1080;
    ZeroGuidanceProvider zero(ctx);
    check("zero:initialize", zero.initialize(cfg));
    check("zero:extent", zero.workingWidth() == 1920 && zero.workingHeight() == 1080);

    std::printf("guidance-provider: produce + metadata\n");
    pipeline::FramePacket cur;
    cur.sequence = 5;
    cur.pts = pipeline::Rational{5005, 60000};
    cur.sourceKind = pipeline::SourceKind::TestPattern;
    cur.sourceEpoch = 3;
    cur.color.resource = reinterpret_cast<ID3D12Resource*>(0x1);
    cur.color.width = 1920; cur.color.height = 1080;
    cur.color.format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    pipeline::FrameWindow window;
    window.current = &cur;

    pipeline::GuidanceFrame g;
    check("zero:produce", zero.produce(window, g));
    check("zero:provenance-honest", g.provenance == pipeline::GuidanceProvenance::Zero);
    check("zero:metadata", g.sourceSequence == 5 && g.sourceEpoch == 3);
    check("zero:extents-match", g.extentsMatch(1920, 1080));
    check("zero:valid", g.valid());

    std::printf("guidance-provider: reset boundary flag\n");
    pipeline::FramePacket cur2 = cur;
    cur2.sequence = 6;
    cur2.sourceEpoch = 4; // epoch advanced between frames
    pipeline::FrameWindow window2;
    window2.current = &cur2;
    pipeline::GuidanceFrame g2;
    check("zero:produce-after-epoch-change", zero.produce(window2, g2));
    check("zero:requires-reset-flag", g2.requiresReset);
    pipeline::GuidanceFrame g3;
    check("zero:produce-same-epoch-no-reset", zero.produce(window2, g3) && !g3.requiresReset);

    std::printf("guidance-provider: gpu zero verification (diagnostic readback)\n");
    std::vector<uint8_t> bytes;
    bool allZero = true;
    if (readbackFirstPixels(ctx, g.motion.resource, DXGI_FORMAT_R16G16_FLOAT, 1920, 8, bytes)) {
        for (uint8_t b : bytes) { if (b != 0) { allZero = false; break; } }
        check("zero:motion-gpu-all-zero", allZero);
    } else {
        check("zero:motion-gpu-all-zero", false);
    }
    allZero = true;
    if (readbackFirstPixels(ctx, g.depth.resource, DXGI_FORMAT_R32_FLOAT, 1920, 8, bytes)) {
        for (uint8_t b : bytes) { if (b != 0) { allZero = false; break; } }
        check("zero:depth-gpu-all-zero", allZero);
    } else {
        check("zero:depth-gpu-all-zero", false);
    }
    allZero = true;
    if (readbackFirstPixels(ctx, g.confidence.resource, DXGI_FORMAT_R8_UNORM, 1920, 8, bytes)) {
        for (uint8_t b : bytes) { if (b != 0) { allZero = false; break; } }
        check("zero:confidence-gpu-all-zero", allZero);
    } else {
        check("zero:confidence-gpu-all-zero", false);
    }

    testAuxSelection(ctx);
    gfx::ComPtr<ID3D12InfoQueue> info;
    if (SUCCEEDED(ctx.device()->QueryInterface(IID_PPV_ARGS(&info)))) info->ClearStoredMessages();
    testLumaThumb();
    testCleanSync(ctx);
    testNoiseAwareSync(ctx);
    testLagHysteresis(ctx);
    testLeadPriorAndReplay(ctx);
    testLumaFingerprintSync(ctx);
    testAuxNrExtentsAndFence(ctx);
    testAuxCameraLifecycle(ctx);
    testAuxFuseCamera(ctx);
    testAuxSparseBackground(ctx);
    testAuxDisocclusion(ctx);
    testAuxVga5(ctx);
    testAuxVga55(ctx);
    testAuxVga57(ctx);
    testAuxVga58Rim(ctx);
    testAuxVga58Sky(ctx);
    testAuxUiMask(ctx);
    testAuxSilhouette(ctx);
    testAuxNrHud(ctx);
    testAuxFuse(ctx,L"hybrid",aux::Mode::Hybrid);
    testAuxFuse(ctx,L"native",aux::Mode::Native);
    testAuxFuse(ctx,L"raw",aux::Mode::Raw);
    if (info) {
        unsigned errors = 0, warnings = 0;
        for (uint64_t i = 0; i < info->GetNumStoredMessages(); ++i) {
            size_t size = 0;
            if (FAILED(info->GetMessage(i,nullptr,&size))) continue;
            std::vector<uint8_t> messageBytes(size);
            auto* msg = reinterpret_cast<D3D12_MESSAGE*>(messageBytes.data());
            if (FAILED(info->GetMessage(i,msg,&size))) continue;
            if (msg->Severity > D3D12_MESSAGE_SEVERITY_WARNING) continue;
            std::printf("  D3D12 message %u: %s\n",unsigned(msg->ID),msg->pDescription);
            if (msg->Severity == D3D12_MESSAGE_SEVERITY_WARNING) ++warnings;
            else ++errors;
        }
        std::printf("aux-fuse: D3D12 validation errors=%u warnings=%u\n",errors,warnings);
        check("aux-fuse: no D3D12 validation errors",errors == 0);
        info.Reset();
    } else std::printf("aux-fuse: D3D12 debug InfoQueue unavailable\n");
    ctx.shutdown();
    std::printf("guidance-provider: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
