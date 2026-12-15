#pragma once

void testAuxSparseBackground(gfx::D3D12DeviceContext& ctx) {
    using testing::AuxFixtureEnv;
    using testing::AuxVga3Fixture;
    constexpr uint16_t w = 240, h = 144, gw = 20, gh = 12;
    constexpr int x0 = 8 * 12, y0 = 4 * 12;
    constexpr AuxCell nearCell{16,0,24576};
    constexpr aux::SparseBgCell farCell{4 * gw + 8,128,-32,8192,1};
    const std::vector<AuxCell> cells(gw * gh, nearCell);

    // The near object covers only the nearest cell's top-left quadrant. All
    // primary samples report its motion, so the far pair cannot come from a
    // neighboring primary cell. The far surface shows the alternating stripes.
    constexpr auto stripe = [](int x) {
        return (x & 8) ? 0xffccccccu : 0xff333333u;
    };
    constexpr auto foreground = [](int x, int y) {
        return x >= x0 && x < x0 + 6 && y >= y0 && y < y0 + 6;
    };
    std::vector<uint32_t> currentPixels(w * h), previousPixels(w * h);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const unsigned i = unsigned(y) * w + unsigned(x);
            currentPixels[i] = foreground(x,y) ? 0xff2020ddu : stripe(x);
            previousPixels[i] = foreground(x - 1,y) ? 0xff2020ddu : stripe(x - 8);
        }
    }
    auto current = sampledTexture(ctx,w,h,DXGI_FORMAT_R8G8B8A8_UNORM,currentPixels);
    auto previous = sampledTexture(ctx,w,h,DXGI_FORMAT_R8G8B8A8_UNORM,previousPixels);
    AuxFixtureEnv mode(L"VEYRA_AUX_MODE"), sparseSetting(L"VEYRA_AUX_SPARSE_BG");
    AuxVga3Fixture fixture;
    const bool ready = current && previous && fixture && mode.set(L"hybrid");
    check("aux-sparse-gpu: isolated VGA3 loopback and color uploads",ready);
    if (!ready) return;

    struct Readback {
        std::vector<uint8_t> motion, depth;
        bool ready = false;
    };
    const auto run = [&](uint32_t stream, bool enabled, bool includeSparse, Readback* cleared = nullptr) {
        Readback result;
        const aux::FusionInputs colors{current.Get(),previous.Get(),nullptr};
        if (!sparseSetting.set(enabled ? nullptr : L"0")) return result;
        aux::Input input;
        if (!input.initialize(ctx.device(),w,h) || !fixture.publish(w,h,gw,gh,stream,1,0,cells)) return result;
        (void)input.select({stream,1},w,h,true,0,nullptr,false);
        const auto render = [&](uint32_t frame, std::span<const aux::SparseBgCell> entries) {
            Readback output;
            if (!fixture.publish(w,h,gw,gh,stream,frame,0,cells,nullptr,entries) ||
                !input.select({stream,frame},w,h,false,0,nullptr,false).mvValid) return output;
            TestCommands commands;
            if (!commands.begin(ctx) || input.record(commands.list.Get(),0,colors) != aux::Mode::Hybrid ||
                !commands.submit(ctx)) return output;
            input.submitted(0,ctx.fence(),ctx.fenceCompletedValue());
            output.ready =
                readbackFirstPixels(ctx,input.motion(),DXGI_FORMAT_R16G16_FLOAT,w,h,output.motion,D3D12_RESOURCE_STATE_COMMON) &&
                readbackFirstPixels(ctx,input.depth(),DXGI_FORMAT_R32_FLOAT,w,h,output.depth,D3D12_RESOURCE_STATE_COMMON);
            return output;
        };
        result = render(2,includeSparse ? std::span<const aux::SparseBgCell>(&farCell,1) :
                                       std::span<const aux::SparseBgCell>{});
        if (result.ready && cleared) *cleared = render(3,{});
        return result;
    };
    Readback cleared;
    const auto active = run(61,true,true,&cleared);
    const auto bypass = run(62,false,true);
    const auto empty = run(63,true,false);
    check("aux-sparse-gpu: VGA3 A/B frames and same-parity reuse recorded",active.ready && bypass.ready && empty.ready && cleared.ready);
    if (!active.ready || !bypass.ready || !empty.ready || !cleared.ready) return;
    check("aux-sparse-gpu: disabled and empty paths are byte-identical",
          bypass.motion == empty.motion && bypass.depth == empty.depth);
    check("aux-sparse-gpu: next sparse-less frame clears the reused upload parity",
          cleared.motion == empty.motion && cleared.depth == empty.depth);

    const auto pixel = [](unsigned x, unsigned y) { return y * w + x; };
    const auto depthFor = [](uint16_t depth) {
        return (1000.f / 999.9f) * (1.f - 0.1f * (depth / 65535.f) / 0.05f);
    };
    unsigned nearPreserved = 0;
    for (unsigned y = y0; y < unsigned(y0 + 6); ++y) {
        for (unsigned x = x0; x < unsigned(x0 + 6); ++x) {
            const auto i = pixel(x,y);
            if (halfMotion(active.motion,i) == 1.f && halfMotion(active.motion,i,1) == 0.f &&
                depthPixel(active.depth,i) == depthPixel(empty.depth,i) &&
                std::abs(depthPixel(active.depth,i) - depthFor(nearCell.z)) < 0.00001f) ++nearPreserved;
        }
    }
    check("aux-sparse-gpu: near quadrant keeps the exact primary MV/depth",
          nearPreserved == 36);
    unsigned recovered = 0, smeared = 0;
    for (const auto i : {pixel(x0 + 9,y0 + 3),pixel(x0 + 3,y0 + 9),pixel(x0 + 9,y0 + 9)}) {
        if (halfMotion(active.motion,i) == 8.f && halfMotion(active.motion,i,1) == -2.f &&
            std::abs(depthPixel(active.depth,i) - depthFor(farCell.depth)) < 0.00001f) ++recovered;
        if (halfMotion(empty.motion,i) == 1.f && halfMotion(empty.motion,i,1) == 0.f &&
            std::abs(depthPixel(empty.depth,i) - depthFor(nearCell.z)) < 0.00001f) ++smeared;
    }
    std::printf("aux-sparse-gpu: foreground pixels=%u/36 background quadrants=%u/3 baseline foreground smears=%u/3\n",
        nearPreserved,recovered,smeared);
    check("aux-sparse-gpu: three far quadrants recover paired far MV/depth",recovered == 3 && smeared == 3);

    // Disocclusion with no useful temporal match. Corrupt the single reference
    // texel that used to misclassify an entire far patch, not just the texel.
    std::fill(currentPixels.begin(),currentPixels.end(),0xff707070u);
    for (unsigned y = y0 + 7; y < y0 + 12; ++y)
        for (unsigned x = x0 + 7; x < x0 + 12; ++x) currentPixels[pixel(x,y)] = 0xff686868u;
    currentPixels[pixel(x0 + 9,y0 + 9)] = 0xff7c7c7cu;
    current = sampledTexture(ctx,w,h,DXGI_FORMAT_R8G8B8A8_UNORM,currentPixels);
    previous = sampledTexture(ctx,w,h,DXGI_FORMAT_R8G8B8A8_UNORM,std::vector<uint32_t>(w*h,0xff000000u));
    const auto noisy = current && previous ? run(64,true,true) : Readback{};
    unsigned paired = 0;
    if (noisy.ready) {
        for (unsigned y = y0 + 7; y < y0 + 12; ++y) {
            for (unsigned x = x0 + 7; x < x0 + 12; ++x) {
                const auto i = pixel(x,y);
                paired += halfMotion(noisy.motion,i) == 8.f && halfMotion(noisy.motion,i,1) == -2.f &&
                          std::abs(depthPixel(noisy.depth,i) - depthFor(farCell.depth)) < 0.00001f;
            }
        }
    }
    std::printf("aux-sparse-gpu: noisy reference paired far pixels=%u/25\n",paired);
    check("aux-sparse-gpu: noisy quadrant centre preserves the disoccluded far pair",paired == 25);
}

void testAuxDisocclusion(gfx::D3D12DeviceContext& ctx) {
    constexpr unsigned w = 240, h = 144, gw = 20, gh = 12, x0 = 96, y0 = 48;
    constexpr AuxCell pole{0,0,24576}, wall{12*16,0,8192};
    constexpr unsigned mixed = (y0/12)*gw+x0/12;
    const aux::SparseBgCell background{mixed,wall.mx,wall.my,wall.z,7};
    testing::AuxFixtureEnv mode(L"VEYRA_AUX_MODE"), sparse(L"VEYRA_AUX_SPARSE_BG");
    testing::AuxVga3Fixture wire;
    aux::Input input;
    const bool ready = wire && mode.set(L"hybrid") && sparse.set(nullptr) && input.initialize(ctx.device(),w,h);
    check("aux-wake: hybrid loopback",ready);
    if (!ready) return;
    std::vector<AuxCell> cells(gw*gh,wall);
    cells[mixed] = pole;
    std::vector<uint32_t> now(w*h), prior(w*h);
    std::vector<uint8_t> mv, z;
    unsigned stream = 80;
    const auto render = [&](bool marked) {
        auto a = sampledTexture(ctx,w,h,DXGI_FORMAT_R8G8B8A8_UNORM,now);
        auto b = sampledTexture(ctx,w,h,DXGI_FORMAT_R8G8B8A8_UNORM,prior);
        ++stream;
        (void)input.select({stream,1},w,h,true,1,nullptr,false);
        TestCommands cmd;
        if (!a || !b || !wire.publish(w,h,gw,gh,stream,2,0,cells,nullptr,{&background,marked ? 1u : 0u}) ||
            !input.select({stream,2},w,h,false,0,nullptr,false).mvValid || !cmd.begin(ctx) ||
            input.record(cmd.list.Get(),0,{a.Get(),b.Get(),nullptr}) != aux::Mode::Hybrid ||
            !cmd.submit(ctx)) return false;
        input.submitted(0,ctx.fence(),ctx.fenceCompletedValue());
        return readbackFirstPixels(ctx,input.motion(),DXGI_FORMAT_R16G16_FLOAT,w,h,mv,D3D12_RESOURCE_STATE_COMMON) &&
               readbackFirstPixels(ctx,input.depth(),DXGI_FORMAT_R32_FLOAT,w,h,z,D3D12_RESOURCE_STATE_COMMON);
    };
    const auto pair = [&](unsigned i, AuxCell cell) {
        return halfMotion(mv,i) == cell.mx/16.f && halfMotion(mv,i,1) == 0.f &&
               std::abs(depthPixel(z,i)-(1000.f/999.9f)*(1.f-2.f*cell.z/65535.f)) < 1e-6f;
    };
    const auto gray = [](unsigned v) { return 0xff000000u | (v*0x010101u); };
    // 14/255 lies between the visibility and self-warp thresholds. In the
    // marked case only the sparse index can identify the mixed near cell.
    const auto patch = [&](bool marked, unsigned previous, unsigned outside, AuxCell expected) {
        std::fill(prior.begin(),prior.end(),gray(previous));
        std::fill(now.begin(),now.end(),gray(outside));
        // Include the one-pixel colour footprint of the 12x12 test region.
        for (unsigned y = y0-1; y < y0+13; ++y)
            std::fill_n(now.begin()+y*w+x0-1,14,gray(112));
        unsigned correct = 0;
        if (render(marked))
            for (unsigned y = y0; y < y0+12; ++y)
                for (unsigned x = x0; x < x0+12; ++x) correct += pair(y*w+x,expected);
        std::printf("aux-wake: marked=%d prior=%u outside=%u expectedMV=%d paired=%u/144\n",
                    marked,previous,outside,expected.mx/16,correct);
        return correct;
    };
    check("aux-wake: 12x12 sparse mixed cell clears",patch(true,98,132,wall) == 144);
    check("aux-wake: 12x12 fallback self-warp clears",patch(false,0,132,wall) == 144);
    check("aux-wake: weak uncontaminated tie favours fast background",patch(false,98,120,wall) == 144);
    // 0.12 < 38/255 < 0.12 + 0.045. Stacking both penalties loses the interior.
    check("aux-wake: contaminated floor never stacks with near prior",patch(false,0,150,pole) == 144);
    // The candidate centre itself is in view at x=0, but its left tap is not.
    // The weak prior alone cannot overturn a 20/255 spatial advantage.
    cells[mixed].mx = -int16_t((x0+6)*16);
    check("aux-wake: partial self-warp footprint remains unknown",patch(false,0,132,cells[mixed]) == 144);

    // The marked centre has a floor, but its unmarked left neighbour can
    // still supply a genuine near pair. Its 8/255 advantage loses if the
    // background prior is incorrectly applied to a marked foreground quadrant.
    cells[mixed-1] = cells[mixed] = pole;
    std::fill(prior.begin(),prior.end(),gray(98));
    std::fill(now.begin(),now.end(),gray(120));
    for (unsigned y = y0-1; y < y0+13; ++y)
        std::fill_n(now.begin()+y*w+x0-12,25,gray(112));
    unsigned protectedPairs = 0;
    if (render(true))
        for (unsigned y = y0; y < y0+6; ++y)
            for (unsigned x = x0; x < x0+6; ++x) protectedPairs += pair(y*w+x,pole);
    check("aux-wake: foreground quadrant vetoes the prior for a clean neighbour",protectedPairs == 36);
    cells[mixed-1] = wall;

    for (unsigned y = 0; y < gh; ++y) cells[y*gw+x0/12] = pole;
    for (unsigned width : {2u,4u}) {
        // A static pole, with a low-contrast texture translating 12 px/frame.
        const unsigned left = x0+6-width/2;
        for (unsigned i = 0; i < w*h; ++i) {
            const unsigned x = i%w, y = i/w;
            const bool onPole = x >= left && x < left+width;
            const auto texture = [&](unsigned u) { return gray(40 + (u*7+y*3)%11); };
            now[i] = onPole ? gray(210) : texture(x);
            prior[i] = onPole ? gray(210) : texture(x+w*11-12);
        }
        unsigned kept = 0;
        if (render(false))
            for (unsigned y = 0; y < h; ++y)
                for (unsigned x = left; x < left+width; ++x) kept += pair(y*w+x,pole);
        std::printf("aux-wake: pole=%u px near=%u/%u\n",width,kept,width*h);
        check("aux-wake: static pole keeps the rc.1 near pairs",kept == width*h);
    }

    // Both layers warp exactly in this periodic scene. Compare every output
    // byte against the corresponding uniform-layer reference on this GPU.
    for (unsigned i = 0; i < w*h; ++i) now[i] = prior[i] = gray(32 + (i%12)*9 + i/w%16);
    const auto layout = cells;
    const bool rendered = render(false);
    const auto actualMv = mv, actualZ = z;
    unsigned same = 0;
    for (const auto layer : {pole,wall}) {
        std::fill(cells.begin(),cells.end(),layer);
        if (!rendered || !render(false)) break;
        for (unsigned i = 0; i < w*h; ++i) {
            if (layout[(i/w/12)*gw+(i%w/12)].z != layer.z) continue;
            same += !std::memcmp(actualMv.data()+4*i,mv.data()+4*i,4) &&
                    !std::memcmp(actualZ.data()+4*i,z.data()+4*i,4);
        }
    }
    std::printf("aux-wake: visible bit-exact pairs=%u/%u\n",same,w*h);
    check("aux-wake: visible band bit-exact parity",same == w*h);
}

// Fixed pair from a synthetic fast orbit. The camera tracks the foreground
// slats while a textured wall moves 32 px/frame. Every leading edge exposes
// a strip where both the static and moving warps fail. Time the GPU dispatches
// and their barriers only, excluding UDP, CPU selection, uploads and readback.
// Live and what follows it use the console's own 1984x1116 render size and
// 480x270 grid. An aligned frame's jitter is zero because the picture is not
// jittered: the lattice arithmetic costs the same for any value, and a jitter
// the picture does not have would add failed warps to the vote.
// Live54 sends 12288 of the 17280 mixed cells as a complete map and Live55
// sends them all. Cut54 sends the 12288 as a truncated map, which gives every
// edge pixel to the vote. Cut55 adds the floor of a VGA5.5 map. Every mixed
// cell of the scene has rank 4096, so the floor is 4097: its own cells stay
// certified and every other edge pixel is tried and then voted on.
// Dense has slats at a 64 px pitch for 32400 mixed cells. Dense55 sends them
// all, and Dense54 sends 12288 as a truncated map without a floor.
// Over55 has slats at a 48 px pitch for 43200 mixed cells, more than any map
// holds. It sends 32768 of them with the same floor of 4097: a map as the
// VGA5.5 exporter truncates one, with a floor that certifies only its own cells.
// Live56, Cut56 and Over56 are VGA5.6 frames, whose cells state that the slats
// are the brighter layer. Live56 is Live55 with that. A VGA5.6 exporter keeps
// 16384 cells: Cut56 sends that many of the 17280, Dense56 that many of the
// 32400 and Over56 that many of the 43200, all with the floor of 4097.
// The live cells lie on the 8 px display grid. At 1984 wide the exporter's
// cells are whole texels, up to one texel from that grid, and the vote
// resolves the difference: a truncated live frame costs more than a map the
// exporter would send. The 120 px pitch is 15 cells and exactly 62 texels, so
// every slat meets the texel lattice in the same phase. 64 px is not such a pitch.
enum class Orbit { Vga4, Vga5, Vga54, Live, Live54, Live55, Cut54, Cut55, Dense54, Dense55, Over55,
                   Live56, Cut56, Over56, Dense56 };

bool benchmarkAuxOrbit(gfx::D3D12DeviceContext& ctx, Orbit kind) {
    const bool v5 = kind != Orbit::Vga4, live = kind >= Orbit::Live;
    const bool over = kind == Orbit::Over55 || kind == Orbit::Over56;
    const bool v56 = kind >= Orbit::Live56;
    const bool v55 = kind == Orbit::Live55 || kind == Orbit::Cut55 || kind == Orbit::Dense55 || kind == Orbit::Over55;
    const bool dense = kind == Orbit::Dense54 || kind == Orbit::Dense55 || kind == Orbit::Dense56;
    const bool cut = kind == Orbit::Cut54 || kind == Orbit::Cut55 || kind == Orbit::Dense54 || over ||
                     kind == Orbit::Cut56 || kind == Orbit::Dense56;
    const unsigned pitch = over ? 48 : dense ? 64 : 120;
    const bool aligned = v55 || v56 || cut || kind == Orbit::Vga54 || kind == Orbit::Live54;
    constexpr unsigned w = 3840, h = 2160;
    const uint16_t gw = live ? 480 : v5 ? 640 : 320, gh = live ? 270 : v5 ? 360 : 180;
    const auto rw = uint16_t(live ? 1984 : w), rh = uint16_t(live ? 1116 : h);
    constexpr AuxCell slat{0,0,24576}, wall{32*16,0,8192};
    std::vector<AuxCell> cells(gw*gh,wall);
    std::vector<aux::SparseBgCell> entries;
    // Same physical slats for both grids. At 6 px/cell the trailing edge
    // aligns exactly. At 12 px/cell both edges have mixed quadrants.
    const auto foreground = [pitch](unsigned x) {
        x %= pitch;
        return pitch == 48 ? x >= 10 && x < 29 : pitch == 64 ? x >= 13 && x < 38 : x >= 21 && x < 54;
    };
    const unsigned step = w/gw;
    const unsigned hits = (w/pitch)*gh*(v5 && !live ? 1u : 2u);
    const unsigned limit = std::min(hits,!v5 ? aux::legacyMaxSparse : v56 && cut ? 16384u :
                                         over || ((v55 || v56) && !cut) ? aux::maxSparse : 12288u);
    // The slats are 0xe0 and the wall is 104 at its brightest.
    const uint32_t hint = v56 ? 2u << aux::sparseHintShift : 0u;
    unsigned accumulator = 0;
    for (unsigned i = 0; i < cells.size(); ++i) {
        const unsigned x = (i%gw)*step;
        const bool left = foreground(x), right = foreground(x+step-1);
        if (left || right) cells[i] = slat;
        if (left == right) continue;
        accumulator += limit;
        if (accumulator < hits) continue;
        accumulator -= hits;
        entries.push_back({i | hint,wall.mx,wall.my,wall.z,uint16_t(!v5 ? (left ? 5 : 10) : left ? 0x7777 : 0xcccc)});
    }
    if (entries.size() != limit) return false;
    std::vector<uint32_t> now(w*h), previous(w*h);
    const auto texture = [](unsigned x, unsigned y) {
        return 0xff000000u | (40 + ((x/32)%2)*48 + (x*7+y*13)%17)*0x010101u;
    };
    unsigned exposed = 0;
    for (unsigned i = 0; i < now.size(); ++i) {
        const unsigned x = i%w, y = i/w;
        now[i] = foreground(x) ? 0xffe0e0e0u : texture(x,y);
        previous[i] = foreground(x) ? 0xffe0e0e0u : texture(x+w-32,y);
        exposed += x+32 < w && !foreground(x) && foreground(x+32);
    }
    auto current = sampledTexture(ctx,w,h,DXGI_FORMAT_R8G8B8A8_UNORM,now);
    auto prior = sampledTexture(ctx,w,h,DXGI_FORMAT_R8G8B8A8_UNORM,previous);
    testing::AuxFixtureEnv mode(L"VEYRA_AUX_MODE"), sparse(L"VEYRA_AUX_SPARSE_BG"), ui(L"VEYRA_AUX_UI_MASK");
    testing::AuxVga3Fixture wire;
    aux::Input input;
    if (!current || !prior || !wire || !mode.set(L"hybrid") || !sparse.set(nullptr) || !ui.set(nullptr) ||
        !input.initialize(ctx.device(),w,h)) return false;
    auto mask = std::make_unique<aux::UiMask>();
    std::fill_n(mask->begin()+60*20,60,0xaaaaaaaau);
    (void)input.select({90,1},rw,rh,true,1,nullptr,false);
    const uint32_t flags = cut ? aux::FLAG_SPARSE_TRUNCATED : 0u;
    const auto sent = v55 ? wire.publishVga55(rw,rh,gw,gh,90,2,flags,cells,entries,0,0,cut ? 4097 : 0,mask.get()) :
                      v56 ? wire.publishVga56(rw,rh,gw,gh,90,2,flags,cells,entries,0,0,cut ? 4097 : 0,mask.get()) :
                      aligned ? wire.publishVga54(rw,rh,gw,gh,90,2,flags,cells,entries,0,0,mask.get()) :
                      v5 ? wire.publishVga5(rw,rh,gw,gh,90,2,0,cells,nullptr,entries,mask.get()) :
                           wire.publishVga4(rw,rh,gw,gh,90,2,0,cells,nullptr,entries,mask.get());
    if (!sent || !input.select({90,2},rw,rh,false,0,nullptr,false).mvValid) return false;
    gfx::ComPtr<ID3D12QueryHeap> queries;
    gfx::ComPtr<ID3D12Resource> readback;
    const D3D12_QUERY_HEAP_DESC queryDesc{D3D12_QUERY_HEAP_TYPE_TIMESTAMP,2,0};
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = 2*sizeof(uint64_t);
    desc.Height = desc.SampleDesc.Count = 1;
    desc.DepthOrArraySize = desc.MipLevels = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    uint64_t hz = 0;
    if (FAILED(ctx.directQueue()->GetTimestampFrequency(&hz)) || !hz ||
        FAILED(ctx.device()->CreateQueryHeap(&queryDesc,IID_PPV_ARGS(&queries))) ||
        FAILED(ctx.device()->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,
            D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&readback)))) return false;
    std::array<double,120> ms{};
    for (int i = -30; i < int(ms.size()); ++i) {
        TestCommands cmd;
        if (!cmd.begin(ctx)) return false;
        cmd.list->EndQuery(queries.Get(),D3D12_QUERY_TYPE_TIMESTAMP,0);
        if (input.record(cmd.list.Get(),0,{current.Get(),prior.Get(),nullptr}) != aux::Mode::Hybrid) return false;
        cmd.list->EndQuery(queries.Get(),D3D12_QUERY_TYPE_TIMESTAMP,1);
        cmd.list->ResolveQueryData(queries.Get(),D3D12_QUERY_TYPE_TIMESTAMP,0,2,readback.Get(),0);
        if (!cmd.submit(ctx)) return false;
        input.submitted(0,ctx.fence(),ctx.fenceCompletedValue());
        if (i < 0) continue;
        uint64_t ticks[2];
        void* data = nullptr;
        if (FAILED(readback->Map(0,nullptr,&data))) return false;
        std::memcpy(ticks,data,sizeof(ticks));
        const D3D12_RANGE noWrite{};
        readback->Unmap(0,&noWrite);
        if (ticks[1] <= ticks[0]) return false;
        ms[i] = 1000.0*double(ticks[1]-ticks[0])/double(hz);
    }
    std::sort(ms.begin(),ms.end());
    std::printf("aux-orbit: AuxFuse+AuxClean 3840x2160 mv=32 exposed=%u sparse=%zu/%u%s VGA%s render=%ux%u "
                "grid=%ux%u warmup=30 n=%zu median=%.6f ms p95=%.6f ms\n",exposed,entries.size(),hits,
                cut ? " truncated" : "",v56 ? "5.6" : v55 ? "5.5" : aligned ? "5.4" : v5 ? "5" : "4",unsigned(rw),unsigned(rh),
                unsigned(gw),unsigned(gh),ms.size(),(ms[59]+ms[60])*0.5,ms[113]);
    return true;
}
