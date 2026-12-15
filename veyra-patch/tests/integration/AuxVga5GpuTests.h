#pragma once

constexpr uint32_t v5Skin = 0xff486accu, v5Concrete = 0xffabababu, v5Shadow = 0xff151515u;

void testAuxVga5At4K(gfx::D3D12DeviceContext& ctx) {
    // A stationary foreground ends at x=164, halfway through cell 20.
    // Each mask column covers two HDMI pixels. The wall moves +32 px.
    constexpr unsigned w = 3840, h = 2160, gw = 480, gh = 270;
    constexpr unsigned edge = 164, stride = 176, rows = 128;
    constexpr AuxCell nearCell{0,0,24576}, wall{16*16,0,8192}, sky{16*16,0,0};
    testing::AuxFixtureEnv mode(L"VEYRA_AUX_MODE"), sparseSetting(L"VEYRA_AUX_SPARSE_BG");
    testing::AuxVga3Fixture wire;
    aux::Input input;
    const bool ready = wire && mode.set(L"hybrid") && sparseSetting.set(nullptr) &&
                       input.initialize(ctx.device(),w,h);
    check("aux-vga5: 4K jitter fixture initialized",ready);
    if (!ready) return;

    std::vector<uint32_t> pixels(w*h,v5Concrete);
    for (unsigned y = 0; y < h; ++y) std::fill_n(pixels.begin()+y*w,edge,v5Skin);
    auto current = sampledTexture(ctx,w,h,DXGI_FORMAT_R8G8B8A8_UNORM,pixels);
    // The previous wall contains a dark stripe and a skin-coloured lip.
    // At the rim the correct 9-tap warp matches exactly on each side.
    // The wrong warp always hits the stripe, even at x=163 and x=164.
    for (unsigned y = 0; y < h; ++y) {
        std::fill_n(pixels.begin()+y*w+edge+2,28,v5Shadow);
        std::fill_n(pixels.begin()+y*w+edge+30,2,v5Skin);
    }
    auto previous = sampledTexture(ctx,w,h,DXGI_FORMAT_R8G8B8A8_UNORM,pixels);
    std::vector<AuxCell> cells(gw*gh);
    std::vector<aux::SparseBgCell> sparse;
    std::vector<uint8_t> mv, z;
    unsigned stream = 200;
    // VGA5.4 sends the same cells with a zero jitter. The scenes it reruns
    // below state what the aligned shader does with them.
    bool aligned = false;
    const auto render = [&](unsigned width, unsigned height) {
        ++stream;
        (void)input.select({stream,1},w/2,h/2,true,1,nullptr,false);
        TestCommands commands;
        if (!current || !previous ||
            !(aligned ? wire.publishVga54(w/2,h/2,gw,gh,stream,2,0,cells,sparse,0,0)
                      : wire.publishVga5(w/2,h/2,gw,gh,stream,2,0,cells,nullptr,sparse,nullptr)) ||
            !input.select({stream,2},w/2,h/2,false,0,nullptr,false).mvValid || !commands.begin(ctx) ||
            input.record(commands.list.Get(),0,{current.Get(),previous.Get(),nullptr}) != aux::Mode::Hybrid ||
            !commands.submit(ctx)) return false;
        input.submitted(0,ctx.fence(),ctx.fenceCompletedValue());
        constexpr auto state = D3D12_RESOURCE_STATE_COMMON;
        return readbackFirstPixels(ctx,input.motion(),DXGI_FORMAT_R16G16_FLOAT,width,height,mv,state) &&
               readbackFirstPixels(ctx,input.depth(),DXGI_FORMAT_R32_FLOAT,width,height,z,state);
    };
    const auto depthFor = [](float raw) { return std::min(1.f,(1000.f/999.9f)*(1.f-2.f*raw/65535.f)); };
    const auto paired = [&](unsigned i, AuxCell layer) {
        return halfMotion(mv,i) == layer.mx/8.f && halfMotion(mv,i,1) == layer.my/8.f &&
               std::abs(depthPixel(z,i)-depthFor(layer.z)) < 1e-6f;
    };
    const auto verify = [&](int shift, AuxCell farCell, bool mixed) {
        sparse.clear();
        const auto mask = uint16_t(0x1111u * ((1u << (2+shift/2))-1u));
        for (unsigned y = 0; y < gh; ++y) {
            std::fill_n(cells.begin()+y*gw,21,nearCell);
            std::fill_n(cells.begin()+y*gw+21,gw-21,farCell);
            if (mixed) sparse.push_back({y*gw+20,farCell.mx,farCell.my,farCell.z,mask});
        }
        if (!render(stride,rows)) return false;
        unsigned wrongFg = 0, wrongBg = 0;
        for (unsigned y = 0; y < rows; ++y) {
            for (unsigned x = edge-8; x < edge+8; ++x) {
                const unsigned i = y*stride+x;
                const auto layer = x < edge ? nearCell : farCell;
                if (!paired(i,layer)) ++(x < edge ? wrongFg : wrongBg);
            }
        }
        std::printf("aux-vga5: 4K %s shift=%+d px mask=%04x wrongFg=%u wrongBg=%u total=%u\n",
                    mixed ? "jitter" : "sky",shift,mixed ? mask : 0,wrongFg,wrongBg,16*rows);
        return !wrongFg && !wrongBg;
    };
    check("aux-vga5: -2 px mask jitter cannot assign moving background to visible skin",verify(-2,wall,true));
    check("aux-vga5: +2 px mask jitter cannot assign stationary skin to visible wall",verify(2,wall,true));
    check("aux-vga5: sky without a sparse entry refines the dilated 8px silhouette",verify(0,sky,false));
    // The exporter never splits a sky cell, so a known lattice certifies nothing here.
    aligned = true;
    check("aux-vga54: sky silhouette is still refined by colour on an aligned stream",verify(0,sky,false));
    aligned = false;

    // The previous appearance differs by >0.06 on both layers. A tan
    // rotating heel and the ground differ by only 14/255 in weighted RGB.
    // Keep both warps in bounds and separate the layers by 145 working px.
    constexpr AuxCell foot{0,70*8,24576}, ground{0,-75*8,8192}, orbit{32*8,0,8192};
    constexpr uint32_t tan = 0xff8196a8u, pavement = 0xff8f8f91u;
    constexpr unsigned runStride = 448, firstY = 96, lastY = 192;
    std::fill(cells.begin(),cells.end(),ground);
    std::fill(pixels.begin(),pixels.end(),pavement);
    for (unsigned y = 0; y < gh; ++y) {
        const unsigned row = y*gw;
        cells[row+12] = foot;
        for (unsigned gx : {20u,28u,36u}) {
            cells[row+gx] = foot;
            sparse.push_back({row+gx,ground.mx,ground.my,ground.z,0x1111});
        }
        // A stationary pole and newly revealed wall. The primary samples
        // around the pole cannot supply the +32 px background pair.
        for (unsigned gx : {44u,52u}) {
            cells[row+gx] = nearCell;
            sparse.push_back({row+gx,orbit.mx,orbit.my,orbit.z,0x1111});
        }
    }
    for (unsigned y = 0; y < h; ++y) {
        const auto row = pixels.begin()+y*w;
        std::fill_n(row+96,8,tan);   // pure cell
        std::fill_n(row+160,2,tan);  // foreground bit, cell centre on ground
        std::fill_n(row+224,4,tan);  // mask is two pixels short
        std::fill_n(row+288,3,tan);  // mask is one pixel short
        std::fill_n(row+352,2,0xffd2d2d2u);
        std::fill_n(row+354,6,0xff707070u);
        // The far side of this textured wall repeats the pole's colour.
        std::fill_n(row+416,8,0xff808080u);
        std::fill_n(row+418,2,0xff707070u);
    }
    current = sampledTexture(ctx,w,h,DXGI_FORMAT_R8G8B8A8_UNORM,pixels);
    std::fill(pixels.begin(),pixels.end(),0xff626262u);
    previous = sampledTexture(ctx,w,h,DXGI_FORMAT_R8G8B8A8_UNORM,pixels);
    bool ran = render(runStride,lastY);
    const auto band = [&](unsigned x0, unsigned width, AuxCell layer) {
        if (!ran) return false;
        unsigned wrong = 0;
        for (unsigned y = firstY; y < lastY; ++y)
            for (unsigned x = x0; x < x0+width; ++x) wrong += !paired(y*runStride+x,layer);
        std::printf("aux-run: x=%u expected=(%d,%d) wrongPairs=%u/%u\n",
                    x0,layer.mx/8,layer.my/8,wrong,width*(lastY-firstY));
        return wrong == 0;
    };
    check("aux-run: pure tan foot retains +70 px through a failed self warp",band(96,8,foot));
    check("aux-run: mixed cell foreground keeps the heel while its centre sees pavement",band(160,2,foot));
    check("aux-run: 2px jittered zero bit cannot self-match to steal the heel",band(224,4,foot));
    check("aux-run: 1px jittered zero bit cannot self-match to steal the heel",band(288,3,foot));
    check("aux-run: no foreground bleed onto exposed pavement",
          band(162,6,ground) && band(228,4,ground) && band(291,5,ground));
    check("aux-run: fast-orbit disocclusion restores the exact sparse-only wall pair",band(354,6,orbit));
    check("aux-run: repeating wall texture cannot extend a stationary pole",band(418,6,orbit));
    // The same frame as VGA5.4 with zero jitter. A mask half a texel short of
    // the colour edge is inside the texel between two samples, where the
    // nearer sample names the layer. A mask a full texel short contradicts
    // the stated lattice. The previous picture finds neither layer and both
    // samples show the foot's colour, so that texel follows the hardware.
    aligned = true;
    ran = render(runStride,lastY);
    check("aux-vga54: aligned stream keeps the foot, the heel and a mask half a texel short",
          band(96,8,foot) && band(160,2,foot) && band(288,3,foot) && band(224,2,foot));
    check("aux-vga55: a mask one texel short is followed when neither picture tells its layers apart",
          band(226,2,ground));
    check("aux-vga54: aligned stream leaves exposed pavement on the ground",
          band(162,6,ground) && band(228,4,ground) && band(291,5,ground));
    check("aux-vga54: aligned stream restores the disoccluded wall and stops at the pole",
          band(354,6,orbit) && band(418,6,orbit));
    aligned = false;

    // A moving diagonal shadow crosses a perspective ramp. At the bottom,
    // the vertical warp reaches row 2084 and the horizontal ramp continues.
    sparse.clear();
    for (unsigned gy = 0; gy < gh; ++gy) {
        const int t = std::clamp(int(gy)-259,0,10);
        for (unsigned gx = 0; gx < gw; ++gx) {
            const int dx = std::clamp(240-int(gx),-8,8);
            auto& cell = cells[gy*gw+gx];
            cell = {int16_t(12*dx),int16_t(-480-12*t),uint16_t(8192+32*t)};
            // Slow ramps and true motion/depth steps must remain discrete.
            if (gy >= 96 && gy < 104) cell = {0,int16_t(gx < 240 ? 96 : 108),8192};
            if (gy >= 120 && gy < 128) cell = {0,int16_t(gx < 240 ? -600 : -568),8192};
            if (gy >= 144 && gy < 152) cell = gx < 240 ? ground : AuxCell{0,-588,24576};
        }
    }
    const auto shadow = [&](unsigned offset) {
        std::fill(pixels.begin(),pixels.end(),pavement);
        for (unsigned y = 1900; y < h; ++y)
            std::fill_n(pixels.begin()+y*w+1800+(y-1900)/2+offset,80,0xff47423du);
        return sampledTexture(ctx,w,h,DXGI_FORMAT_R8G8B8A8_UNORM,pixels);
    };
    current = shadow(0);
    previous = shadow(160);
    const bool ramp = render(w,h);
    unsigned hops = 0, bottom = 0;
    if (ramp) {
        for (unsigned y = h-50; y < h; ++y) {
            const float t = std::clamp((y+.5f)/8.f-.5f-259.f,0.f,10.f);
            for (unsigned x = 0; x < w; ++x) {
                const float dx = std::clamp(240.f-((x+.5f)/8.f-.5f),-8.f,8.f);
                const unsigned i = y*w+x;
                // Half a binary16 ULP at 75 px is 0.03125 px.
                const bool match = std::abs(halfMotion(mv,i)-1.5f*dx) < .004f &&
                    std::abs(halfMotion(mv,i,1)+60.f+1.5f*t) <= .03125f &&
                    std::abs(depthPixel(z,i)-depthFor(8192.f+32.f*t)) < 1e-6f;
                hops += !match;
                bottom += !match && y == h-1;
            }
        }
        std::printf("aux-run: ground y=2110..2159 wrongPairs=%u/%u lastRow=%u/%u\n",hops,50*w,bottom,w);
    }
    check("aux-run: smooth perspective under moving shadow through the last row",ramp && hops == 0);
    const auto discrete = [&](unsigned gy) {
        if (!ramp) return false;
        for (unsigned x = 1916; x < 1924; ++x)
            if (!paired(gy*8*w+x,cells[gy*gw+x/8])) return false;
        return true;
    };
    check("aux-run: slow motion retains the original 0.75 px tolerance",discrete(100));
    check("aux-run: fast same-depth 4px step stays sharp",discrete(124));
    check("aux-run: fast 1.5px step never blends across depth",discrete(148));
}

// VGA5.4: the stream states the sub-pixel offset of its render texels. The
// cells below are what the exporter sends for a known silhouette and jitter.
void testAuxVga54At4K(gfx::D3D12DeviceContext& ctx) {
    constexpr unsigned w = 3840, h = 2160, gw = 480, gh = 270, stride = 256, rows = 160;
    constexpr AuxCell nearLayer{0,0,24576}, farLayer{16*16,0,8192};
    testing::AuxFixtureEnv mode(L"VEYRA_AUX_MODE"), sparseSetting(L"VEYRA_AUX_SPARSE_BG");
    testing::AuxVga3Fixture wire;
    aux::Input input;
    const bool ready = wire && mode.set(L"hybrid") && sparseSetting.set(nullptr) &&
                       input.initialize(ctx.device(),w,h);
    check("aux-vga54: 4K alignment fixture initialized",ready);
    if (!ready) return;

    std::vector<uint32_t> pixels(w*h,v5Concrete);
    auto current = sampledTexture(ctx,w,h,DXGI_FORMAT_R8G8B8A8_UNORM,pixels);
    auto previous = sampledTexture(ctx,w,h,DXGI_FORMAT_R8G8B8A8_UNORM,pixels);
    std::vector<AuxCell> cells(gw*gh);
    std::vector<aux::SparseBgCell> sparse;
    std::vector<uint8_t> mv, z;
    unsigned stream = 400;
    // jitter is the Q14 pair of a VGA5.4 frame, or null for a VGA5.3 frame.
    const auto render = [&](unsigned renderW, unsigned renderH, const int16_t* jitter, uint32_t flags = 0) {
        ++stream;
        (void)input.select({stream,1},renderW,renderH,true,1,nullptr,false);
        TestCommands commands;
        const auto rw = uint16_t(renderW), rh = uint16_t(renderH);
        if (!current || !previous ||
            !(jitter ? wire.publishVga54(rw,rh,gw,gh,stream,2,flags,cells,sparse,jitter[0],jitter[1])
                     : wire.publishVga5(rw,rh,gw,gh,stream,2,flags,cells,nullptr,sparse,nullptr)) ||
            !input.select({stream,2},renderW,renderH,false,0,nullptr,false).mvValid || !commands.begin(ctx) ||
            input.record(commands.list.Get(),0,{current.Get(),previous.Get(),nullptr}) != aux::Mode::Hybrid ||
            !commands.submit(ctx)) return false;
        input.submitted(0,ctx.fence(),ctx.fenceCompletedValue());
        constexpr auto state = D3D12_RESOURCE_STATE_COMMON;
        return readbackFirstPixels(ctx,input.motion(),DXGI_FORMAT_R16G16_FLOAT,stride,rows,mv,state) &&
               readbackFirstPixels(ctx,input.depth(),DXGI_FORMAT_R32_FLOAT,stride,rows,z,state);
    };
    const auto depthFor = [](float raw) { return std::min(1.f,(1000.f/999.9f)*(1.f-2.f*raw/65535.f)); };
    const auto paired = [&](unsigned i, AuxCell layer, unsigned renderW) {
        const float scale = float(w)/(16.f*float(renderW));
        return std::abs(halfMotion(mv,i)-layer.mx*scale) < .02f && std::abs(halfMotion(mv,i,1)-layer.my*scale) < .02f &&
               std::abs(depthPixel(z,i)-depthFor(layer.z)) < 1e-6f;
    };

    // The exporter's cells for a vertical silhouette at render coordinate
    // edge: the near layer lies left of it and texel t samples t + 0.5 + shift.
    const auto silhouette = [&](unsigned renderW, float edge, float shift) {
        const auto isNear = [&](unsigned texel) { return float(texel)+.5f+shift < edge; };
        std::vector<uint16_t> bits(gw);
        std::vector<uint8_t> layers(gw);
        for (unsigned gx = 0; gx < gw; ++gx) {
            const unsigned x0 = gx*renderW/gw, x1 = std::max(x0+1,(gx+1)*renderW/gw);
            for (unsigned texel = x0; texel < x1; ++texel) layers[gx] |= isNear(texel) ? 1u : 2u;
            // Mask sample k reads texel floor((k + 0.5) * render / (4 * grid)).
            for (unsigned bx = 0; bx < 4; ++bx)
                if (isNear((2*(4*gx+bx)+1)*renderW/(8*gw))) bits[gx] |= uint16_t(0x1111u << bx);
        }
        sparse.clear();
        for (unsigned gy = 0; gy < gh; ++gy) {
            for (unsigned gx = 0; gx < gw; ++gx) {
                cells[gy*gw+gx] = (layers[gx] & 1u) ? nearLayer : farLayer;
                if (layers[gx] == 3u) sparse.push_back({gy*gw+gx,farLayer.mx,farLayer.my,farLayer.z,bits[gx]});
            }
        }
    };
    // Count the pixels of x0..x1 whose pair is not the layer their centre lies on.
    const auto wrongPixels = [&](unsigned renderW, float edge, unsigned x0, unsigned x1, unsigned* column = nullptr) {
        unsigned wrong = 0;
        for (unsigned y = 0; y < rows; ++y) {
            for (unsigned x = x0; x < x1; ++x) {
                const bool nearPixel = (float(x)+.5f)*float(renderW)/float(w) < edge;
                if (!paired(y*stride+x,nearPixel ? nearLayer : farLayer,renderW)) {
                    ++wrong;
                    if (column) *column = x;
                }
            }
        }
        return wrong;
    };

    // Uniform colour leaves the decision to the hardware layers alone. The
    // silhouette sits at texel centre 82.5, working x = 165.
    bool alignedExact = true, legacyOff = true, signMatters = true;
    unsigned legacyColumn[2]{};
    for (unsigned pass = 0; pass < 2; ++pass) {
        const int16_t jitter[2] = {int16_t(pass ? -4915 : 4915), int16_t(pass ? 3277 : -3277)};
        const int16_t negated[2] = {int16_t(-jitter[0]), int16_t(-jitter[1])};
        silhouette(w/2,82.5f,float(jitter[0])/16384.f);
        const bool ranAligned = render(w/2,h/2,jitter);
        const unsigned alignedWrong = ranAligned ? wrongPixels(w/2,82.5f,128,200) : ~0u;
        const bool ranLegacy = render(w/2,h/2,nullptr);
        const unsigned legacyWrong = ranLegacy ? wrongPixels(w/2,82.5f,128,200,&legacyColumn[pass]) : ~0u;
        const bool ranNegated = render(w/2,h/2,negated);
        const unsigned negatedWrong = ranNegated ? wrongPixels(w/2,82.5f,128,200) : 0u;
        std::printf("aux-vga54: jitterX=%+.4f mask=%04x alignedWrong=%u legacyWrong=%u legacyColumn=%u negatedWrong=%u\n",
                    jitter[0]/16384.,sparse.empty() ? 0 : sparse.front().mask,alignedWrong,legacyWrong,
                    legacyColumn[pass],negatedWrong);
        alignedExact = alignedExact && alignedWrong == 0;
        legacyOff = legacyOff && legacyWrong == rows;
        signMatters = signMatters && negatedWrong >= rows;
    }
    check("aux-vga54: matching jitter places every pixel on its hardware layer",alignedExact);
    check("aux-vga54: without the jitter one column is wrong and it moves with the jitter sign",
          legacyOff && legacyColumn[0] == 164 && legacyColumn[1] == 165);
    check("aux-vga54: a negated jitter is worse than none",signMatters);

    // At 1984 wide the exporter's mask samples skip one texel in 31. The
    // silhouette at 76.0 lies between samples 75.5 and 76.5, working x = 147.1.
    constexpr int16_t still[2] = {0,0};
    silhouette(1984,76.f,0.f);
    const bool lattice = render(1984,1116,still) && wrongPixels(1984,76.f,112,184) == 0;
    unsigned nominalColumn = 0;
    const bool nominal = render(1984,1116,nullptr) && wrongPixels(1984,76.f,112,184,&nominalColumn) == rows;
    std::printf("aux-vga54: 1984 lattice aligned=%d nominalColumn=%u\n",lattice,nominalColumn);
    check("aux-vga54: 1984x1116 uses the exporter's own sample lattice",lattice);
    check("aux-vga54: the nominal quarter-cell grid is one column off at 1984x1116",nominal && nominalColumn == 147);

    // Cell 3 scans texels 12 to 15, yet its last mask sample reads texel 16,
    // the first of cell 4. A silhouette on that border leaves both cells
    // plain, and working x = 31 belongs to cell 4.
    silhouette(1984,16.f,0.f);
    unsigned borderColumn = 0;
    const unsigned borderWrong = sparse.empty() && render(1984,1116,still) ? wrongPixels(1984,16.f,8,56,&borderColumn) : ~0u;
    std::printf("aux-vga55: 1984 cell border wrong=%u column=%u\n",borderWrong,borderColumn);
    check("aux-vga55: a plain cell's mask sample belongs to the cell that scanned its texel",borderWrong == 0);

    // A truncated map can hide a mixed cell: nothing is certified and a zero
    // jitter leaves every pixel as VGA5.3 computes it.
    silhouette(w/2,82.5f,0.f);
    std::vector<uint8_t> mvLegacy, zLegacy;
    bool truncatedSame = render(w/2,h/2,nullptr,aux::FLAG_SPARSE_TRUNCATED);
    mvLegacy = mv;
    zLegacy = z;
    truncatedSame = truncatedSame && render(w/2,h/2,still,aux::FLAG_SPARSE_TRUNCATED) && mv == mvLegacy && z == zLegacy;
    check("aux-vga54: truncated map with zero jitter equals VGA5.3 bit for bit",truncatedSame);

    // A limb over ground of almost the same colour. Its own +70 px warp lands
    // on a dark band; the ground's -75 px warp lands on ground and passes the
    // visibility test, which removed the limb from the vote in VGA5.3.
    constexpr AuxCell limb{0,70*8,24576}, ground{0,-75*8,8192}, contact{0,-75*8,24576};
    // Rows where both the +70 px and the -75 px warp stay inside the frame.
    constexpr unsigned firstY = 96, lastY = 160;
    const auto limbScene = [&](uint32_t limbColor, AuxCell floor) {
        constexpr uint32_t pavement = 0xff8f8f91u;
        sparse.clear();
        std::fill(cells.begin(),cells.end(),floor);
        for (unsigned gy = 0; gy < gh; ++gy) cells[gy*gw+12] = limb;
        std::fill(pixels.begin(),pixels.end(),pavement);
        for (unsigned y = 0; y < h; ++y) std::fill_n(pixels.begin()+y*w+96,8,limbColor);
        current = sampledTexture(ctx,w,h,DXGI_FORMAT_R8G8B8A8_UNORM,pixels);
        std::fill(pixels.begin(),pixels.end(),pavement);
        for (unsigned y = firstY+60; y < lastY+80; ++y) std::fill_n(pixels.begin()+y*w,w,v5Shadow);
        previous = sampledTexture(ctx,w,h,DXGI_FORMAT_R8G8B8A8_UNORM,pixels);
    };
    const auto limbPixels = [&](unsigned x0, unsigned x1) {
        unsigned kept = 0;
        for (unsigned y = firstY; y < lastY; ++y)
            for (unsigned x = x0; x < x1; ++x) kept += paired(y*stride+x,limb,w/2);
        return kept;
    };
    constexpr unsigned interior = 6*(lastY-firstY);
    bool certifiedLimb = true, legacyLost = true;
    // 9 and 12 of 255 on every channel: weighted RGB distance 0.035 and 0.047.
    for (const uint32_t limbColor : {0xff98989au,0xff9b9b9du}) {
        limbScene(limbColor,ground);
        const unsigned alignedKept = render(w/2,h/2,still) ? limbPixels(97,103) : 0u;
        const unsigned legacyKept = render(w/2,h/2,nullptr) ? limbPixels(97,103) : interior;
        std::printf("aux-vga54: limb colour=%06x alignedKept=%u/%u legacyKept=%u/%u\n",
                    limbColor & 0xffffffu,alignedKept,interior,legacyKept,interior);
        certifiedLimb = certifiedLimb && alignedKept == interior;
        legacyLost = legacyLost && legacyKept == 0;
    }
    check("aux-vga54: limb interior keeps its hardware vector at 0.035 and 0.047 from the ground",certifiedLimb);
    check("aux-vga54: the same frames without jitter give the limb interior to the ground",legacyLost);

    // Ground at the limb's own depth: the exporter cannot split such a cell,
    // so a plain cell may be mixed and the decision stays with the vote.
    limbScene(0xff98989au,contact);
    bool contactSame = render(w/2,h/2,nullptr);
    mvLegacy = mv;
    zLegacy = z;
    contactSame = contactSame && render(w/2,h/2,still) && mv == mvLegacy && z == zLegacy;
    check("aux-vga54: a contact neighbourhood is not certified and equals VGA5.3 bit for bit",contactSame);
}

void testAuxVga5(gfx::D3D12DeviceContext& ctx) {
    testAuxVga5At4K(ctx);
    testAuxVga54At4K(ctx);
    // At this work extent each 640x360 mask bit covers one pixel. The
    // 480x270 grid also exercises fractional sub-cell coordinates.
    // Multiples of 31 in render Q4 give exactly representable half motion.
    constexpr uint16_t rw = 1984, rh = 1116, gw = 640, gh = 360, w = 2560, h = 1440;
    constexpr uint16_t liveW = 480, liveH = 270;
    constexpr unsigned stride = 352, rows = 128;
    // Positive Y keeps both warps in view along the top of the readback.
    constexpr AuxCell person{0,0,24576}, wall{124,62,8192}, car{-62,31,16384}, road{0,0,4096};
    testing::AuxFixtureEnv mode(L"VEYRA_AUX_MODE"), sparseSetting(L"VEYRA_AUX_SPARSE_BG"),
                           uiSetting(L"VEYRA_AUX_UI_MASK");
    testing::AuxVga3Fixture wire;
    const bool configured = wire && mode.set(L"hybrid") && sparseSetting.set(nullptr) && uiSetting.set(nullptr);
    aux::Input input;
    const bool ready = configured && input.initialize(ctx.device(),w,h,w/2,h/2);
    check("aux-vga5: 1984x1116 loopback with 2560x1440 FG and half-size NR",ready);
    if (!ready) return;

    std::vector<AuxCell> cells(gw*gh,wall);
    std::vector<aux::SparseBgCell> sparse;
    std::vector<uint8_t> mv, z, nrMv, nrZ;
    auto ui = std::make_unique<aux::UiMask>();
    (*ui)[9*60+69/16] = 2u << (2*(69%16));
    auto flow = sampledTexture(ctx,w/2,h/2,DXGI_FORMAT_R16G16_FLOAT,std::vector<uint32_t>(w*h/4,0));
    std::vector<uint32_t> pixels(w*h,0xff707070u);
    auto current = sampledTexture(ctx,w,h,DXGI_FORMAT_R8G8B8A8_UNORM,pixels);
    auto previous = current;
    unsigned stream = 100;
    const auto selectFrame = [&](aux::Input& source, uint16_t columns, unsigned flags, bool withNr) {
        ++stream;
        (void)source.select({stream,1},rw,rh,true,1,nullptr,false);
        const auto height = uint16_t(columns*9/16);
        const auto sent = columns == 320 ? wire.publishVga4(rw,rh,columns,height,stream,2,flags,cells,nullptr,sparse,nullptr) :
            wire.publishVga5(rw,rh,columns,height,stream,2,flags,cells,nullptr,sparse,withNr ? ui.get() : nullptr);
        return sent ? source.select({stream,2},rw,rh,false,0,nullptr,false) : aux::Selection{};
    };
    const auto render = [&](aux::Input& source, uint16_t columns, unsigned flags, bool withNr = false) {
        TestCommands commands;
        if (!current || !previous || !selectFrame(source,columns,flags,withNr).mvValid ||
            !commands.begin(ctx)) return false;
        if (withNr && (!flow || source.recordNr(commands.list.Get(),0,{nullptr,nullptr,flow.Get()}) != aux::Mode::Hybrid))
            return false;
        if (source.record(commands.list.Get(),0,{current.Get(),previous.Get(),nullptr}) != aux::Mode::Hybrid ||
            !commands.submit(ctx)) return false;
        source.submitted(0,ctx.fence(),ctx.fenceCompletedValue());
        constexpr auto state = D3D12_RESOURCE_STATE_COMMON;
        return readbackFirstPixels(ctx,source.motion(),DXGI_FORMAT_R16G16_FLOAT,stride,rows,mv,state) &&
               readbackFirstPixels(ctx,source.depth(),DXGI_FORMAT_R32_FLOAT,stride,rows,z,state) &&
               (!withNr || (readbackFirstPixels(ctx,source.nrMotion(),DXGI_FORMAT_R16G16_FLOAT,stride/2,rows/2,nrMv,state) &&
                            readbackFirstPixels(ctx,source.nrDepth(),DXGI_FORMAT_R32_FLOAT,stride/2,rows/2,nrZ,state)));
    };
    const auto paired = [&](unsigned x, unsigned y, AuxCell expected, float yTolerance = 0.f) {
        const unsigned i = y*stride+x;
        return halfMotion(mv,i) == expected.mx*2.5f/31.f &&
               std::abs(halfMotion(mv,i,1)-expected.my*2.5f/31.f) <= yTolerance &&
               std::abs(depthPixel(z,i)-(1000.f/999.9f)*(1.f-2.f*expected.z/65535.f)) < 1e-6f;
    };

    // Sample a stepped silhouette in integer render coordinates. Both rims
    // alternate between one and three near columns, including bit 15.
    const auto onPerson = [](unsigned x, unsigned y) {
        const unsigned rx = (2*x+1)*rw/(2*w), ry = (2*y+1)*rh/(2*h);
        const unsigned offset = (ry/6)%2;
        return rx >= 125+offset && rx < 156+offset;
    };
    for (unsigned gy = 0; gy < gh; ++gy) {
        const unsigned row = gy*gw;
        std::fill_n(cells.begin()+row+40,11,person);
        for (unsigned gx : {40u,45u,50u}) {
            if (gx == 45) {
                // A narrow gap surrounded by near cells. Only the sparse
                // layer can supply the wall vector and depth in this column.
                sparse.push_back({row+gx,wall.mx,wall.my,wall.z,0x3333});
                continue;
            }
            unsigned mask = 0;
            for (unsigned bit = 0; bit < 16; ++bit)
                if (onPerson(4*gx+bit%4,4*gy+bit/4)) mask |= 1u << bit;
            sparse.push_back({row+gx,wall.mx,wall.my,wall.z,uint16_t(mask)});
        }
        if (gy == 16) {
            cells[row+60] = cells[row+62] = person;
            sparse.push_back({row+60,wall.mx,wall.my,wall.z,0x0660}); // 2x2
            sparse.push_back({row+62,wall.mx,wall.my,wall.z,0x0020}); // isolated dot
        }
        cells[row+64] = person;
        cells[row+65] = car;
        cells[row+66] = road;
        cells[row+68] = person;
        sparse.push_back({row+68,wall.mx,wall.my,wall.z,0x2222}); // continuous 1px line
        cells[row+74] = road;
        cells[row+75] = {5,0,road.z};
    }
    const auto silhouette = [&] {
        unsigned correct = 0;
        for (unsigned y = 0; y < rows; ++y)
            for (unsigned x0 : {160u,200u})
                for (unsigned x = x0; x < x0+4; ++x) correct += paired(x,y,onPerson(x,y) ? person : wall);
        return correct;
    };
    const auto sparseGap = [&] {
        for (unsigned y = 0; y < rows; ++y)
            for (unsigned x = 180; x < 184; ++x)
                if (!paired(x,y,x < 182 ? person : wall)) return false;
        return true;
    };
    const bool first = render(input,gw,0,true);
    const unsigned sameColor = first ? silhouette() : 0;
    check("aux-vga5: identical RGB preserves both 4x4 hardware silhouettes",sameColor == 8*rows);
    check("aux-vga5: visible same-colour tie selects the sparse-only gap",first && sparseGap());
    constexpr unsigned fgUi = 24*stride+185, nrUi = 12*(stride/2)+92;
    check("aux-vga5: native UI locks foreground and reversed-depth NR",
          first && depthPixel(z,fgUi) == 0.f && depthPixel(nrZ,nrUi) == 1.f && paired(188,24,person));
    // At x=299 the bilinear footprint is 3/8 of a cell past the centre of cell 74.
    check("aux-vga5: smooth interiors retain subpixel interpolation",
          first && std::abs(halfMotion(mv,24*stride+299)-0.375f*5.f*2.5f/31.f) < 0.0005f);
    // NR sees the primary at the mixed rim and still honors zero optical flow
    // over a moving car. FG takes the far bit and the actual car vector.
    constexpr unsigned rim = 4*(stride/2)+80, moving = 4*(stride/2)+130;
    check("aux-vga5: colourless NR retains primary depth and stationary flow override",
          first && paired(161,9,wall) && std::abs(depthPixel(nrZ,rim)-person.z/65535.f) < 1e-6f &&
          paired(261,9,car) && depthPixel(nrZ,moving) == 1.f &&
          halfMotion(nrMv,moving) == 0.f && halfMotion(nrMv,moving,1) == 0.f);
    bool clean = first;
    for (unsigned y = 0; y < 4 && clean; ++y)
        for (unsigned x = 0; x < 4; ++x)
            clean &= paired(240+x,64+y,wall) && paired(248+x,64+y,wall);
    check("aux-vga5: cleanRing erases the complete 2x2 speck and cleanPair erases the dot",clean);
    bool line = first;
    for (unsigned y = 0; y < rows && line; ++y)
        line &= paired(272,y,wall) && paired(273,y,person) && paired(274,y,wall);
    check("aux-vga5: cleanup preserves the 1px line and native HUD",line && depthPixel(z,fgUi) == 0.f &&
          halfMotion(mv,fgUi) == 0.f && halfMotion(mv,fgUi,1) == 0.f);

    // All temporal warps fail. Give the revealed layers distinct current
    // colours so the spatial vote sees the actual rim and the car's extent.
    const auto sameRgb = current;
    std::fill(pixels.begin(),pixels.end(),v5Concrete);
    for (unsigned y = 0; y < h; ++y) {
        for (unsigned x = 160; x < 204; ++x)
            if (onPerson(x,y)) pixels[y*w+x] = v5Skin;
        std::fill_n(pixels.begin()+y*w+256,4,v5Skin);
        std::fill_n(pixels.begin()+y*w+260,4,v5Shadow);
    }
    current = sampledTexture(ctx,w,h,DXGI_FORMAT_R8G8B8A8_UNORM,pixels);
    std::fill(pixels.begin(),pixels.end(),0xff000000u);
    previous = sampledTexture(ctx,w,h,DXGI_FORMAT_R8G8B8A8_UNORM,pixels);
    const bool reveal = render(input,gw,0);
    const unsigned disoccluded = reveal ? silhouette() : 0;
    unsigned layers = 0;
    if (reveal)
        for (unsigned y = 0; y < rows; ++y)
            for (unsigned x = 256; x < 268; ++x)
                layers += paired(x,y,x < 260 ? person : x < 264 ? car : road);
    std::printf("aux-vga5: same RGB=%u/%u disoccluded=%u/%u three layers=%u/%u\n",
                sameColor,8*rows,disoccluded,8*rows,layers,12*rows);
    check("aux-vga5: both warps fail but zero bits retain the exact far pair",disoccluded == 8*rows);
    check("aux-vga5: disoccluded sparse-only gap selects the wall on zero bits",reveal && sparseGap());
    check("aux-vga5: adjacent character, moving car and static road remain discrete",layers == 12*rows);
    current = previous = sameRgb;

    sparse.clear();
    const auto clampBoundary = [&](uint16_t columns, unsigned limit) {
        cells.assign(unsigned(columns)*columns*9/16,wall);
        constexpr AuxCell clamped{32767,0,8192};
        std::fill_n(cells.begin(),limit-1,clamped);
        const auto below = selectFrame(input,columns,0,false);
        cells[limit-1] = clamped;
        const auto at = selectFrame(input,columns,0,false);
        return below.mvValid && !below.mvSanityRejected && at.depthValid && !at.mvValid &&
               at.mvSanityRejected && !at.mvFlaggedInvalid;
    };
    check("aux-vga5: 640x360 accepts 31 clamped cells and rejects 32",clampBoundary(gw,32));
    check("aux-vga5: 480x270 accepts 17 clamped cells and rejects 18",clampBoundary(liveW,18));

    // Continue the checkerboard past the readback edges so the radius-2
    // cleanup sees its diagonal support even at the outermost test pixels.
    cells.assign(liveW*liveH,wall);
    for (unsigned y = 0; y < 25; ++y) {
        for (unsigned x = 23; x < 40; ++x) {
            const unsigned i = y*liveW+x;
            cells[i] = person;
            sparse.push_back({i,wall.mx,wall.my,wall.z,0xcc33});
        }
    }
    unsigned livePairs = 0;
    if (render(input,liveW,0)) {
        for (unsigned y = 0; y < rows; ++y) {
            for (unsigned x = 128; x < 208; ++x) {
                const unsigned sx = (2*x+1)*1920/(2*w), sy = (2*y+1)*1080/(2*h);
                livePairs += paired(x,y,((sx/2+sy/2)&1) ? wall : person);
            }
        }
    }
    std::printf("aux-vga5: 480x270 fractional mask pairs=%u/%u\n",livePairs,80*rows);
    check("aux-vga5: 480x270 4x4 mask selects exact motion/depth at fractional scale",livePairs == 80*rows);

    // The true boundary is one pixel left of the coarse edge at 320. A
    // repeated strip makes both temporal warps agree around x=319, so the
    // spatial vote specifically has to overrule the nearest centre there.
    constexpr uint32_t red = 0xff1414efu, blue = 0xffef1414u;
    for (unsigned i = 0; i < pixels.size(); ++i) pixels[i] = i%w < 319 ? red : blue;
    current = sampledTexture(ctx,w,h,DXGI_FORMAT_R8G8B8A8_UNORM,pixels);
    previous = current;
    sparse.clear();
    // Both vertical warps match exactly. Missing sparse data must not
    // suppress refinement on either side of the old export thresholds.
    const auto liveEdge = [&](uint16_t nearZ, uint16_t farZ, int16_t q4, unsigned boundary) {
        const AuxCell left{0,0,nearZ}, right{0,q4,farZ};
        cells.assign(liveW*liveH,right);
        for (unsigned y = 0; y < liveH; ++y) std::fill_n(cells.begin()+y*liveW,60,left);
        if (!render(input,liveW,0)) return false;
        for (unsigned y = 16; y < rows-16; ++y)
            for (unsigned x = 316; x < 324; ++x)
                if (!paired(x,y,x < boundary ? left : right,.001f)) return false;
        return true;
    };
    check("aux-vga5: 32/65535 and 33/65535 depth jumps both use colour",
          liveEdge(40,8,124,319) && liveEdge(41,8,124,319));
    // 23/16 render px already exceeds 1.5 working px after scaling.
    check("aux-vga5: motion below, at and above 1.5 render px refines the edge",
          liveEdge(person.z,wall.z,23,319) && liveEdge(person.z,wall.z,24,319) &&
          liveEdge(person.z,wall.z,25,319));

    for (unsigned y = 0; y < h; ++y) std::fill_n(pixels.begin()+y*w+324,5,red);
    previous = sampledTexture(ctx,w,h,DXGI_FORMAT_R8G8B8A8_UNORM,pixels);
    const auto edge = [&](unsigned scale, AuxCell left) {
        cells.assign((gw/scale)*(gh/scale),wall);
        for (unsigned y = 0; y < gh/scale; ++y) std::fill_n(cells.begin()+y*(gw/scale),80/scale,left);
    };
    const auto matches = [&](unsigned boundary, AuxCell left) {
        for (unsigned y = 16; y < rows-16; ++y)
            for (unsigned x = 316; x < 324; ++x)
                if (!paired(x,y,x < boundary ? left : wall)) return false;
        return true;
    };
    constexpr AuxCell flat{0,0,wall.z};
    edge(2,flat);
    const bool v4 = render(input,gw/2,0) && matches(319,flat);
    edge(1,flat);
    check("aux-vga5: same-depth moving edge matches VGA4 pixel refinement",
          render(input,gw,0) && matches(319,flat) && v4);
    edge(1,person);
    check("aux-vga5: depth edges without sparse entries use colour refinement",
          render(input,gw,0) && matches(319,person));

    // Keep one actual entry in the readback window. The rest of a full map
    // lies outside it. A truncated map must still honor its hits.
    sparse.push_back({20*gw+35,wall.mx,wall.my,wall.z,0x3333});
    for (unsigned i = 0; i < aux::maxSparse-1; ++i) {
        cells[190000+i] = person;
        sparse.push_back({190000+i,wall.mx,wall.my,wall.z,0x3333});
    }
    check("aux-vga5: truncated map votes on missing cells while retaining hardware hits",
          render(input,gw,aux::FLAG_SPARSE_TRUNCATED) && matches(319,person) && paired(142,81,wall));
    sparse.resize(1);
    aux::Input disabled;
    check("aux-vga5: skipping sparse upload restores colour refinement without the truncation flag",
          sparseSetting.set(L"0") && disabled.initialize(ctx.device(),w,h) &&
          render(disabled,gw,0) && matches(319,person) && paired(142,81,person));
}
