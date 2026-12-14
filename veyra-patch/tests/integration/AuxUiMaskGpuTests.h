#pragma once

void testAuxUiMask(gfx::D3D12DeviceContext& ctx) {
    constexpr uint16_t w = 960, h = 540, gw = 20, gh = 12;
    constexpr unsigned row = 31;
    testing::AuxFixtureEnv mode(L"VEYRA_AUX_MODE"), setting(L"VEYRA_AUX_UI_MASK");
    testing::AuxVga3Fixture wire;
    const std::vector<AuxCell> cells(gw*gh,AuxCell{64,0,16384});
    auto mask = std::make_unique<aux::UiMask>();
    // Isolated glyphs either side of a word boundary, including bit 30.
    // Odd coordinates are also the centre samples of the half-size NR image.
    (*mask)[row*60] = (1u << 26) | (2u << 30);
    (*mask)[row*60+1] = 3u << 2;
    (*mask)[row*60+9] = 0x55555555u;
    mask->back() = 3u << 30;
    std::vector<uint32_t> pixels(w*h,0xff505050u);
    for (unsigned i = 0; i < pixels.size(); ++i) {
        const auto x = i%w;
        if (x >= 128 && x < 176) pixels[i] = x%8 < 4 ? 0xff101010u : 0xffeeeeeeu;
    }
    pixels[row*w+201] = 0xffffffffu; // isolated stationary contrast under a +4 px warp
    auto color = sampledTexture(ctx,w,h,DXGI_FORMAT_R8G8B8A8_UNORM,pixels);
    const aux::FusionInputs rgb{color.Get(),color.Get(),nullptr};
    const bool ready = wire && color && mode.set(L"hybrid") && setting.set(nullptr);
    check("aux-ui: VGA4 loopback and FG colour inputs",ready);
    if (!ready) return;

    struct Output {
        std::vector<uint8_t> mv, z, nrMv, nrZ;
        bool operator==(const Output&) const = default;
    } out;
    const auto render = [&](aux::Input& input, unsigned parity, bool hasColor) {
        TestCommands cmd;
        if (!cmd.begin(ctx)) return false;
        input.recordNr(cmd.list.Get(),parity);
        input.record(cmd.list.Get(),parity,hasColor ? rgb : aux::FusionInputs{});
        if (!cmd.submit(ctx)) return false;
        input.submitted(parity,ctx.fence(),ctx.fenceCompletedValue());
        constexpr auto common = D3D12_RESOURCE_STATE_COMMON;
        return readbackFirstPixels(ctx,input.motion(),DXGI_FORMAT_R16G16_FLOAT,w,h,out.mv,common) &&
               readbackFirstPixels(ctx,input.depth(),DXGI_FORMAT_R32_FLOAT,w,h,out.z,common) &&
               readbackFirstPixels(ctx,input.nrMotion(),DXGI_FORMAT_R16G16_FLOAT,w/2,h/2,out.nrMv,common) &&
               readbackFirstPixels(ctx,input.nrDepth(),DXGI_FORMAT_R32_FLOAT,w/2,h/2,out.nrZ,common);
    };
    const auto sample = [&](unsigned x, unsigned y, bool nr, bool locked) {
        const auto i = nr ? y/2*(w/2) + x/2 : y*w+x;
        const auto& motion = nr ? out.nrMv : out.mv;
        const float depth = depthPixel(nr ? out.nrZ : out.z,i);
        const float expectedZ = nr ? 16384.f/65535.f : (1000.f/999.9f)*(1.f-32768.f/65535.f);
        return halfMotion(motion,i,1) == 0.f &&
            (locked ? halfMotion(motion,i) == 0.f && depth == (nr ? 1.f : 0.f) :
             halfMotion(motion,i) == (nr ? 2.f : 4.f) && std::abs(depth-expectedZ) < 1e-6f);
    };
    const auto pair = [&](unsigned x, bool locked, unsigned y = 31) {
        return sample(x,y,false,locked) && sample(x,y,true,locked);
    };
    const auto start = [&](aux::Input& input, unsigned stream) {
        if (!input.initialize(ctx.device(),w,h,w/2,h/2)) return false;
        (void)input.select({stream,1},w,h,true,1,nullptr,false);
        return true;
    };
    const auto frame = [&](aux::Input& input, unsigned stream, unsigned n, const aux::UiMask* ui,
                           bool hasColor, bool legacy = false, bool invalid = false) {
        const auto timestamp = legacy ? wire.publish(w,h,gw,gh,stream,n,0,cells) :
            wire.publishVga4(w,h,gw,gh,stream,n,invalid ? aux::FLAG_MV_INVALID : 0,cells,nullptr,{},ui);
        const auto sel = input.select({stream,n},w,h,false,n%2,nullptr,false);
        return timestamp && sel.depthValid && sel.mvValid != invalid && render(input,n%2,hasColor);
    };

    aux::Input active;
    const bool first = start(active,71) && frame(active,71,2,mask.get(),true);
    check("aux-ui: classes 2/3 lock FG and colourless reversed-Z NR on first frame",
          first && pair(15,true) && pair(17,true) && pair(w-1,true,h-1));
    check("aux-ui: empty and translucent classes retain motion and both depth conventions",
          first && pair(11,false) && pair(13,false) && pair(147,false));
    unsigned held = 0, clearedGlyphs = 0;
    bool overlay = first;
    auto light = std::make_unique<aux::UiMask>();
    (*light)[row*60+9] = 0x55555555u;
    for (unsigned n = 3; n <= 10 && overlay; ++n) {
        // Drop one mask, then send only translucent UI through the latch
        // threshold, and finish with legacy VGA3 on the same upload slots.
        overlay = frame(active,71,n,n == 3 ? nullptr : light.get(),true,n > 6);
        if (overlay) {
            // A valid mask explicitly excludes these two glyphs on frames
            // 4..6. Only the colour FG clean pass should remove them.
            const bool excluded = n >= 4 && n <= 6;
            held += sample(15,row,true,true) && sample(17,row,true,true) &&
                    sample(15,row,false,!excluded) && sample(17,row,false,!excluded);
            if (excluded) clearedGlyphs += sample(15,row,false,false) && sample(17,row,false,false);
            overlay = sample(135,row,false,n >= 6) && sample(147,row,false,n >= 6);
        }
    }
    std::printf("aux-ui: history matches=%u/7 moving frames, eighth clear=%d\n",held,
                int(overlay && pair(15,false) && pair(17,false)));
    check("aux-ui: 0.625 latch bridges one dropout and expires on eighth moving frame",
          overlay && held == 7 && pair(15,false) && pair(17,false));
    check("aux-ui: explicit translucent mask clears isolated FG pairs without clearing NR",clearedGlyphs == 3);
    check("aux-ui: dual-warp overlay still latches on fifth frame",overlay);
    // x=15 is native, x=135 is FG-colour-only, x=21 first appears on the invalid frame.
    const bool seeded = frame(active,71,11,mask.get(),true) && pair(15,true) && pair(21,false) &&
                        sample(135,row,false,true) && sample(135,row,true,false);
    auto fallbackMask = std::make_unique<aux::UiMask>();
    (*fallbackMask)[row*60+1] = 3u << 10;
    const bool fallback = seeded && frame(active,71,12,fallbackMask.get(),false,false,true);
    check("aux-ui: invalid MV preserves native FG and NR history",fallback && pair(15,true));
    check("aux-ui: invalid MV preserves FG colour history",fallback && sample(135,row,false,true));
    check("aux-ui: invalid MV cannot introduce a new native lock",fallback && pair(21,false));
    const auto sent = wire.publishVga4(w,h,gw,gh,71,13,0,cells,nullptr,{},fallbackMask.get());
    const auto hold = active.select({71,13},w,h,false,1,nullptr,false);
    check("aux-ui: MV hold keeps both histories but suppresses its own mask",
          sent && hold.mvHoldActive && !hold.mvValid && render(active,1,true) &&
          pair(15,true) && sample(135,row,false,true) && pair(21,false));

    // A stationary high-contrast texel continues to accumulate colour evidence
    // even after the native glyph drops out. Only the short bridge may protect
    // it from the normal 3x3 despeckle. NR dispatches must not age FG twice.
    aux::Input recency;
    auto glyph = std::make_unique<aux::UiMask>();
    (*glyph)[row*60+201/16] = 2u << (2*(201%16));
    const bool native = start(recency,77) && frame(recency,77,2,glyph.get(),true) && pair(201,true);
    unsigned bridge = 0;
    bool ran = native;
    for (unsigned n = 3; n <= 10 && ran; ++n) {
        ran = frame(recency,77,n,nullptr,true);
        bridge += ran && sample(201,row,false,true);
    }
    const bool ninth = ran && frame(recency,77,11,nullptr,true) && sample(201,row,false,false);
    const bool fresh = ran && frame(recency,77,12,mask.get(),true) && pair(15,true) && sample(201,row,false,false);
    const bool renewed = ran && frame(recency,77,13,nullptr,true) && sample(201,row,false,true);
    std::printf("aux-ui: recency native=%d bridge=%u/8 ninth-clean=%d mask-veto=%d renewed=%d\n",
                native,bridge,ninth,fresh,renewed);
    check("aux-ui: native isolated pair and eight-frame dropout bridge",native && bridge == 8);
    check("aux-ui: stale isolated colour latch is cleaned after eight maskless frames",ninth);
    check("aux-ui: current mask protects only native glyphs and renews recency",fresh && renewed);

    aux::Input noColor;
    check("aux-ui: colourless FG unpack and NR lock both strong classes without RGB",
          start(noColor,72) && frame(noColor,72,2,mask.get(),false) && pair(15,true) && pair(17,true) &&
          pair(13,false) && frame(noColor,72,3,nullptr,false) && pair(15,true));
    aux::Input bare;
    bool same = start(bare,73) && frame(bare,73,2,nullptr,true,true);
    const auto reference = out;
    same = same && frame(bare,73,3,nullptr,true) && out == reference && setting.set(L"0");
    aux::Input bypass;
    check("aux-ui: maskless VGA4 and forced bypass are byte-identical to VGA3 FG and NR",
          same && start(bypass,74) && frame(bypass,74,2,mask.get(),true) && out == reference);
    const bool raw = setting.set(nullptr) && mode.set(L"raw");
    aux::Input rawInput;
    check("aux-ui: explicit raw mode keeps exact native UI and leaves scene pixels alone",
          raw && start(rawInput,75) && frame(rawInput,75,2,mask.get(),false) && pair(15,true) && pair(13,false));

    // With no optical marker, the older of two live frames wins by luma.
    // The first capture has no MV history and must use depth alone.
    testing::AuxFixtureEnv luma(L"VEYRA_AUX_LUMA_SYNC");
    testing::AuxVga3Fixture ranked;
    const bool syncReady = mode.set(L"hybrid") && luma.set(nullptr) && ranked;
    aux::Input synced;
    auto thumb = luma_sync_test::captureThumb(0,luma_sync_test::Curve::Pq);
    const auto target = luma_sync_test::ps5Fingerprint(0), other = luma_sync_test::ps5Fingerprint(1);
    const auto publishPair = [&](unsigned n) {
        const auto a = ranked.publishVga4(w,h,gw,gh,76,n,0,cells,&target,{},mask.get());
        const auto b = ranked.publishVga4(w,h,gw,gh,76,n+1,0,cells,&other,{},light.get());
        thumb.captureUs = b + 24000;
        return a && b;
    };
    const bool initialized = syncReady && synced.initialize(ctx.device(),w,h,w/2,h/2) && publishPair(30);
    const auto seed = initialized ? synced.select({},w,h,true,0,&thumb,false) : aux::Selection{};
    check("aux-ui: first depth-only luma acquisition suppresses the mask",
          seed.depthValid && !seed.mvValid && render(synced,0,false) && pair(15,false));
    // The next expected frame has only the light mask. A later strong mask
    // must not leak forward or backward when several slots are available.
    thumb = luma_sync_test::captureThumb(1,luma_sync_test::Curve::Pq);
    const bool next = initialized && publishPair(32);
    const auto selected = next ? synced.select({},w,h,false,1,&thumb,false) : aux::Selection{};
    check("aux-ui: luma sync does not borrow a later mask",selected.mvValid &&
          synced.syncStats().match.frame == 31 && render(synced,1,true) && pair(15,false));
    const auto capture = thumb.captureUs;
    thumb = luma_sync_test::captureThumb(0,luma_sync_test::Curve::Pq);
    thumb.captureUs = capture + 25000;
    const auto match = next ? synced.select({},w,h,false,0,&thumb,false) : aux::Selection{};
    check("aux-ui: exact luma-selected slot wins over newer mask-less geometry",
          match.mvValid && synced.syncStats().match.frame == 32 && render(synced,0,true) && pair(15,true));
}
