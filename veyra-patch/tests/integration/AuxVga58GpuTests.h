#pragma once

// Actual 4K output with an 8x8 primary lattice and a 140 px/frame pan.
// Record both parities before submitting either, with different t3 colours.
void testAuxVga58Rim(gfx::D3D12DeviceContext& ctx) {
    constexpr unsigned w = 3840, h = 2160, rw = 1920, rh = 1080, gw = 480, gh = 270;
    constexpr unsigned edge = 256, width = 320, height = 128;
    constexpr AuxCell subject{0,0,24576}, ground{70*16,0,8192};
    testing::AuxFixtureEnv mode(L"VEYRA_AUX_MODE"), setting(L"VEYRA_AUX_RIM_DILATE"), ui(L"VEYRA_AUX_UI_MASK");
    testing::AuxVga3Fixture wire;
    std::vector<AuxCell> cells(gw*gh,ground);
    for (unsigned i = 0; i < cells.size(); ++i)
        if (i%gw < edge/8) cells[i] = subject;
    const auto rgb = [](unsigned r, unsigned g, unsigned b) { return 0xff000000u | r | g<<8 | b<<16; };
    const auto fg = rgb(75,61,50), bg = rgb(182,155,133);
    std::vector<uint32_t> pixels(size_t(w)*h,bg);
    for (unsigned y = 0; y < h; ++y) std::fill_n(pixels.begin()+size_t(y)*w,edge,fg);
    auto sharp = sampledTexture(ctx,w,h,DXGI_FORMAT_R8G8B8A8_UNORM,pixels);
    for (unsigned y = 0; y < height; ++y) {
        auto* row = pixels.data() + y*w + edge;
        if (y < 16) {
            // e_13 jacket edge, y=1800, x=1578..1585.
            row[-3] = rgb(67,57,46); row[-2] = rgb(68,58,47); row[-1] = rgb(81,69,56);
            row[0] = rgb(111,96,81); row[1] = rgb(158,141,120); row[2] = rgb(189,169,145);
            row[3] = rgb(202,181,155); row[4] = rgb(200,179,156);
        } else if (y < 48 || y >= 96) {
            // e_16, right trouser edge y=2000, x=1544..1548.
            row[-4] = rgb(79,65,53); row[-3] = rgb(85,70,58);
            row[-2] = rgb(98,81,67); row[-1] = rgb(116,98,82);
            row[0] = rgb(139,118,100); row[1] = rgb(162,138,117); row[2] = rgb(176,151,129);
        } else if (y < 64) row[0] = rgb(150,128,110);
        else if (y < 80) row[0] = rgb(85,170,155); // off the RGB segment
        else row[0] = rgb(178,152,131); // below 15%
    }
    auto blended = sampledTexture(ctx,w,h,DXGI_FORMAT_R8G8B8A8_UNORM,pixels);
    auto mask = std::make_unique<aux::UiMask>();
    (*mask)[26*60 + 4] = 3; // pixels 256..259, rows 104..107
    struct Read { std::vector<uint8_t> mv,z,nrMv,nrZ; };
    Read on,off,plain;
    const auto run = [&](bool enabled, Read& first) {
        if (!wire || !sharp || !blended || !mode.set(L"hybrid") || !ui.set(nullptr) ||
            !setting.set(enabled ? nullptr : L"0")) return false;
        aux::Input input;
        if (!input.initialize(ctx.device(),w,h,w,h)) return false;
        const unsigned stream = enabled ? 758 : 759;
        (void)input.select({stream,1},rw,rh,true,0,nullptr,false);
        TestCommands cmd[2];
        for (unsigned i = 0; i < 2; ++i) {
            auto* color = i ? sharp.Get() : blended.Get();
            const aux::FusionInputs colors{color,color,nullptr};
            if (!wire.publishVga56(rw,rh,gw,gh,stream,i+2,0,cells,{},0,0,0,mask.get()) ||
                !input.select({stream,i+2},rw,rh,false,i,nullptr,false).mvValid || !cmd[i].begin(ctx) ||
                input.recordNr(cmd[i].list.Get(),i,colors) != aux::Mode::Hybrid ||
                input.record(cmd[i].list.Get(),i,colors) != aux::Mode::Hybrid) return false;
        }
        constexpr auto state = D3D12_RESOURCE_STATE_COMMON;
        for (unsigned i = 0; i < 2; ++i) {
            auto& out = i ? plain : first;
            if (!cmd[i].submit(ctx)) return false;
            input.submitted(i,ctx.fence(),ctx.fenceCompletedValue());
            if (!readbackFirstPixels(ctx,input.motion(),DXGI_FORMAT_R16G16_FLOAT,width,height,out.mv,state) ||
                !readbackFirstPixels(ctx,input.depth(),DXGI_FORMAT_R32_FLOAT,width,height,out.z,state) ||
                !readbackFirstPixels(ctx,input.nrMotion(),DXGI_FORMAT_R16G16_FLOAT,width,height,out.nrMv,state) ||
                !readbackFirstPixels(ctx,input.nrDepth(),DXGI_FORMAT_R32_FLOAT,width,height,out.nrZ,state)) return false;
        }
        return true;
    };
    const bool ready = run(false,off) && run(true,on);
    check("aux-vga58: two 4K parities recorded before submission",ready);
    if (!ready) return;
    const auto pair = [&](const Read& r, unsigned y, unsigned x, AuxCell value) {
        const unsigned i = y*width + edge + x;
        return halfMotion(r.mv,i) == value.mx/8.f && halfMotion(r.mv,i,1) == 0.f &&
               std::abs(depthPixel(r.z,i) - (1000.f/999.9f)*(1.f-2.f*value.z/65535.f)) < 1e-6f;
    };
    for (const auto y : {24u,56u,72u,88u,105u})
        std::printf("aux-vga58: y=%u off=%.1f/%.1f on=%.1f/%.1f/%.1f sharp=%.1f\n",y,
            halfMotion(off.mv,y*width+edge),halfMotion(off.mv,y*width+edge+1),halfMotion(on.mv,y*width+edge),
            halfMotion(on.mv,y*width+edge+1),halfMotion(on.mv,y*width+edge+2),halfMotion(plain.mv,y*width+edge));
    check("aux-vga58: opt-out retains both fast background pairs",pair(off,24,0,ground) && pair(off,24,1,ground));
    check("aux-vga58: measured 4K two-pixel rim takes foreground MV and normal Z",
          pair(on,24,0,subject) && pair(on,24,1,subject) && pair(on,24,2,ground));
    check("aux-vga58: e_13 jacket transition stops before the pale tail",
          pair(on,8,0,subject) && pair(on,8,1,subject) && pair(on,8,2,ground));
    check("aux-vga58: one-pixel blend stops at pure background",pair(on,56,0,subject) && pair(on,56,1,ground));
    check("aux-vga58: sharp second parity does not expand",pair(plain,24,0,ground) && pair(plain,24,1,ground));
    check("aux-vga58: unrelated colour and sub-threshold bleed stay background",pair(on,72,0,ground) && pair(on,88,0,ground));
    const unsigned hud = 105*width + edge;
    check("aux-vga58: native HUD cannot borrow foreground",halfMotion(on.mv,hud) == 0 && depthPixel(on.z,hud) == 0);
    check("aux-vga58: aligned NR motion and depth byte identical",on.nrMv == off.nrMv && on.nrZ == off.nrZ);
}

// The majority stationary field fits an identity camera. The moving block
// has no sky sample anywhere in its 3x3 neighbourhood. Only the previous
// picture distinguishes the stationary gap from the moving leaves.
void testAuxVga58Sky(gfx::D3D12DeviceContext& ctx) {
    constexpr unsigned w = 640, h = 360, gw = 160, gh = 90;
    testing::AuxFixtureEnv mode(L"VEYRA_AUX_MODE"), camera(L"VEYRA_AUX_CAMERA_FUSE"),
        sparseSetting(L"VEYRA_AUX_SPARSE_BG"), rim(L"VEYRA_AUX_RIM_DILATE");
    testing::AuxVga3Fixture wire;
    const bool configured = wire && mode.set(L"hybrid") && camera.set(nullptr) &&
                            sparseSetting.set(nullptr) && rim.set(nullptr);
    aux::Input input;
    const bool ready = configured && input.initialize(ctx.device(),w,h);
    check("aux-vga58: dense canopy loopback initialized",ready);
    if (!ready) return;
    constexpr AuxCell still{0,0,4096}, leaf{12*16,0,16384};
    std::vector<AuxCell> cells(gw*gh,still);
    for (unsigned y = 12; y < 43; ++y) {
        for (unsigned x = 38; x < 74; ++x) cells[y*gw+x] = leaf;
        // A and B differ by 6 render pixels. A sky-backed A/B/sky cell
        // stores A as primary and sky as far, so B has no separate slot.
        for (unsigned x = 78; x < 84; ++x) cells[y*gw+x] = leaf;
        for (unsigned x = 84; x < 89; ++x) cells[y*gw+x] = {6*16,0,4096};
        // Wide ramp above the sky floor, then a shallow bilinear ramp
        // inside the ordinary VGA5.7 motion tolerance.
        for (unsigned x = 90; x < 110; ++x) cells[y*gw+x] = {int16_t((x-90+32)*16),0,8192};
        for (unsigned x = 115; x < 135; ++x) cells[y*gw+x] = {int16_t((x-115)*8),0,8192};
    }
    // Sky behind the four samples of the bilinear pixels at x=400 and
    // x=500. A needless nine-cell vote would snap both to a cell value.
    cells[23*gw+101] = cells[23*gw+126] = {0,0,0};
    std::array<aux::SparseBgCell,1> sparse{{{0,64,0,2048,0x3333}}};
    constexpr uint32_t dark = 0xff203020u, bright = 0xfff8f8f8u;
    std::vector<uint32_t> now(w*h,dark), before(w*h,dark);
    for (unsigned y = 88; y < 108; ++y) {
        for (unsigned x = 204; x < 214; ++x) now[y*w+x] = before[y*w+x] = bright;
        // At 244 both warps agree, while 268 has no temporal match.
        for (unsigned x = 240; x < 250; ++x) now[y*w+x] = before[y*w+x] = before[y*w+x+12] = bright;
        for (unsigned x = 264; x < 274; ++x) now[y*w+x] = bright;
        // Only the B warp at x=335 matches. The A and sky warps fail.
        for (unsigned x = 332; x < 339; ++x) now[y*w+x] = before[y*w+x+6] = bright;
    }
    // A high-contrast 1px foreground speck with AA-looking neighbours.
    const unsigned dot = 224*w + 320;
    for (int y = -3; y <= 3; ++y)
        for (int x = -5; x <= 5; ++x)
            now[dot+y*int(w)+x] = !x ? dark : std::abs(x) == 1 ? 0xffa0a0a0u : bright;
    // A two-pixel-wide moving line, a horizontal edge and a slow edge.
    for (unsigned y = 230; y < 310; ++y) {
        for (unsigned x = 40; x < 200; ++x) {
            now[y*w+x] = x < 80 ? (x == 60 || x == 61 ? dark : x == 59 || x == 62 ? 0xffa0a0a0u : bright) :
                         x < 140 ? (y < 265 ? dark : y == 265 ? 0xffa0a0a0u : bright) :
                         x < 170 ? dark : x == 170 ? 0xffa0a0a0u : bright;
        }
    }
    auto cur = sampledTexture(ctx,w,h,DXGI_FORMAT_R8G8B8A8_UNORM,now);
    auto prev = sampledTexture(ctx,w,h,DXGI_FORMAT_R8G8B8A8_UNORM,before);
    std::vector<uint8_t> mv,z;
    unsigned frame = 1;
    (void)input.select({758,frame},w,h,true,1);
    const auto render = [&](uint16_t floor, bool sky, bool estimate = true) {
        const unsigned parity = ++frame%2;
        TestCommands cmd;
        if (!cur || !prev ||
            !wire.publishVga56(w,h,gw,gh,758,frame,floor ? aux::FLAG_SPARSE_TRUNCATED : 0,cells,sparse,
                               0,0,floor,nullptr,sky ? aux::frameExtFlagSkyOnlyTrunc : 0) ||
            !input.select({758,frame},w,h,false,parity,nullptr,estimate).mvValid || !cmd.begin(ctx) ||
            input.record(cmd.list.Get(),parity,{cur.Get(),prev.Get(),nullptr}) != aux::Mode::Hybrid ||
            !cmd.submit(ctx)) return false;
        input.submitted(parity,ctx.fence(),ctx.fenceCompletedValue());
        constexpr auto state = D3D12_RESOURCE_STATE_COMMON;
        return input.cameraMotion().valid == estimate &&
               readbackFirstPixels(ctx,input.motion(),DXGI_FORMAT_R16G16_FLOAT,w,h,mv,state) &&
               readbackFirstPixels(ctx,input.depth(),DXGI_FORMAT_R32_FLOAT,w,h,z,state);
    };
    constexpr unsigned gap = 96*w+208, tied = 96*w+244, miss = 96*w+268, ramp = 96*w+400;
    const auto isLeaf = [&](unsigned i) {
        return halfMotion(mv,i) == 12.f && std::abs(depthPixel(z,i) - (1000.f/999.9f)*(1.f-2.f*leaf.z/65535.f)) < 1e-5f;
    };
    const auto isSky = [&] { return halfMotion(mv,gap) == 0.f && halfMotion(mv,gap,1) == 0.f && depthPixel(z,gap) == 1.f; };
    constexpr unsigned edgeAB = 96*w+335, shallow = 96*w+500;
    const auto isB = [&] {
        return halfMotion(mv,edgeAB) == 6.f &&
               std::abs(depthPixel(z,edgeAB) - (1000.f/999.9f)*(1.f-2.f*4096.f/65535.f)) < 1e-5f;
    };
    const bool complete = render(0,false);
    check("aux-vga58: complete non-sky map and interpolated ramp",complete && isLeaf(gap) && halfMotion(mv,ramp) == 41.625f &&
          halfMotion(mv,shallow) == 4.8125f && isLeaf(edgeAB));
    if (!complete) return;
    const auto fullMv = mv, fullZ = z;
    const bool high = render(785,true);
    check("aux-vga58: analytical sky wins inside nine positive-depth cells",high && isSky());
    check("aux-vga58: tied and failed sky warps stay on foliage",high && isLeaf(tied) && isLeaf(miss));
    check("aux-vga58: possible three-layer truncation lets the matching far frond win",high && isB());
    check("aux-vga58: guaranteed interior keeps its ramp despite an off-footprint sky neighbour",
          high && halfMotion(mv,ramp) == 41.625f);
    bool match = high;
    for (unsigned y = 70; match && y < 120; ++y)
        for (unsigned x = 360; x < 440; ++x) {
            const unsigned i = y*w+x;
            match = match && halfMotion(mv,i) == halfMotion(fullMv,i) && depthPixel(z,i) == depthPixel(fullZ,i);
        }
    check("aux-vga58: high sky floor keeps non-sky ramp and edges exact",match);
    // splitSq=100: only the 12px A/sky separation certifies the 6px A/B edge.
    check("aux-vga58: guaranteed sky-free A keeps the complete-map split threshold",
          render(144,true) && isLeaf(edgeAB));
    check("aux-vga58: finite sky floor certifies larger jumps",render(17,true) && isLeaf(gap));
    check("aux-vga58: zero sky budget admits a matched gap",render(65535,true) && isSky());
    check("aux-vga58: old truncated frame cannot inherit sky bit",render(785,false) && isLeaf(gap));
    // These are independent A/B pairs. Repeating the stationary bright
    // gap over 12px motion for five failed warps would latch HUD history.
    (void)input.select({758,frame},w,h,true,frame%2);
    const bool legacy = render(785,false,false);
    const auto legacyMv = mv, legacyZ = z;
    (void)input.select({758,frame},w,h,true,frame%2);
    const bool missing = render(785,true,false);
    check("aux-vga58: no camera cannot synthesize sky",missing && isLeaf(gap));
    check("aux-vga58: missing camera preserves VGA5.7 bilinear interpolation",
          legacy && missing && halfMotion(mv,shallow) == halfMotion(fullMv,shallow) &&
          depthPixel(z,shallow) == depthPixel(fullZ,shallow) && isB());
    check("aux-vga58: missing camera falls back to ranked VGA5.7 across the frame",
          legacy && missing && mv == legacyMv && z == legacyZ);

    // Fit a real yaw from the primary samples. At the right edge the
    // sky projects outside the previous image, but the ramp is visible.
    const double focal = 0.5*h/std::tan(0.5*1.15), cs = std::cos(.12), sn = std::sin(.12);
    for (unsigned y = 0; y < gh; ++y) {
        for (unsigned x = 0; x < gw; ++x) {
            const double rx = ((x+.5)*w/gw - .5*w)/focal, ry = ((y+.5)*h/gh - .5*h)/focal;
            const double scale = 1.0/(cs-sn*rx);
            cells[y*gw+x] = {int16_t(std::lround(16*focal*((cs*rx+sn)*scale-rx))),
                             int16_t(std::lround(16*focal*ry*(scale-1))),4096};
            if (x >= 148 && y >= 40 && y < 50) cells[y*gw+x] = {int16_t((x-148)*8),0,8192};
        }
    }
    (void)input.select({758,frame},w,h,true,frame%2);
    const bool clipped = render(785,true);
    const auto fit = input.cameraMotion();
    const auto project = [&](unsigned row) {
        return fit.rot[row][0]*(612.5f-.5f*w)/fit.scaleX +
               fit.rot[row][1]*(176.5f-.5f*h)/fit.scaleY + fit.rot[row][2];
    };
    check("aux-vga58: clipped sky projection keeps the bilinear ramp",
          clipped && project(2) > 0.f && fit.scaleX*project(0)/project(2) + .5f*w > w &&
          halfMotion(mv,176*w+612) == 2.3125f);

    // Exact per-pixel grid, so the raw isolated foreground pair exists
    // before cleanup. A removed speck cannot seed neighbouring pixels.
    std::vector<AuxCell> perPixel(w*h,still);
    perPixel[dot] = leaf;
    for (unsigned y = 230; y < 310; ++y) {
        perPixel[y*w+60] = perPixel[y*w+61] = leaf;
        if (y < 265) std::fill_n(perPixel.begin() + y*w + 80,60,leaf);
        std::fill_n(perPixel.begin() + y*w + 140,30,AuxCell{8,0,leaf.z});
    }
    TestCommands cmd;
    ++frame;
    const bool ran = wire.publishVga56(w,h,w,h,758,frame,0,perPixel,{},0,0,0) &&
        input.select({758,frame},w,h,false,frame%2,nullptr,false).mvValid && cmd.begin(ctx) &&
        input.record(cmd.list.Get(),frame%2,{cur.Get(),cur.Get(),nullptr}) == aux::Mode::Hybrid && cmd.submit(ctx);
    if (ran) input.submitted(frame%2,ctx.fence(),ctx.fenceCompletedValue());
    bool clean = ran && readbackFirstPixels(ctx,input.depth(),DXGI_FORMAT_R32_FLOAT,w,h,z,D3D12_RESOURCE_STATE_COMMON);
    for (int i = -2; clean && i <= 2; ++i) clean = depthPixel(z,dot+i) == depthPixel(z,dot+4);
    check("aux-vga58: a single foreground speck cannot grow into an AA blob",clean);
    const auto nearAt = [&](unsigned x, unsigned y) { return depthPixel(z,y*w+x) < 0.6f; };
    check("aux-vga58: a two-pixel moving line supports only its two blended neighbours",
          clean && nearAt(59,260) && nearAt(62,260) && !nearAt(58,260) && !nearAt(63,260));
    check("aux-vga58: vertical sampling follows the horizontal edge",
          clean && nearAt(100,265) && !nearAt(100,266));
    check("aux-vga58: a sub-threshold motion jump never expands",clean && !nearAt(170,260));
}
