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
