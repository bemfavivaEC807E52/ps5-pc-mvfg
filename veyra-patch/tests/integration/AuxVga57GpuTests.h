#pragma once

// VGA5.7: the camera circles a subject that holds its place on screen, and a
// post beside it does too. The ground streams past them, and every frame
// uncovers the same strip beside each: there the ground's motion points at
// where the subject stood, and at the screen's entering edge it points outside
// the picture. Neither says that a pixel is a HUD. A box that really stays put
// over the moving ground does, but the ground one step downstream of the box,
// whose motion points at the box, does not.
void testAuxVga57(gfx::D3D12DeviceContext& ctx) {
    constexpr unsigned w = 3840, h = 2160, rw = 1984, rh = 1116, gw = 480, gh = 270;
    constexpr unsigned windowW = 1024, windowH = 640;
    // Render pixels per frame, current to previous: the ground moves right.
    constexpr int groundMv = -48;
    constexpr AuxCell subject{0,0,24576}, ground{groundMv*16,0,8192};
    // Displayed pixels that the ground moves in a frame.
    constexpr float step = -float(groundMv)*float(w)/float(rw);
    testing::AuxFixtureEnv mode(L"VEYRA_AUX_MODE"), sparseSetting(L"VEYRA_AUX_SPARSE_BG");
    testing::AuxVga3Fixture wire;
    aux::Input input;
    const bool ready = wire && mode.set(L"hybrid") && sparseSetting.set(nullptr) && input.initialize(ctx.device(),w,h);
    check("aux-vga57: 4K orbit fixture initialized",ready);
    if (!ready) return;

    // The subject fills cells 20..29 of every row: displayed columns 159..239.
    // The post fills cells 42..53, columns 336..431: one step downstream of
    // the strip the subject uncovers, so what lay in that strip a frame ago is
    // behind the post now.
    std::vector<AuxCell> cells(gw*gh,ground);
    for (unsigned i = 0; i < cells.size(); ++i)
        if ((i%gw >= 20 && i%gw < 30) || (i%gw >= 42 && i%gw < 54)) cells[i] = subject;
    const unsigned subjectLeft = 20*rw/gw*w/rw+1, subjectRight = 240, postLeft = 336, postRight = 432;
    // A HUD box well clear of the strip, and a bright first column such as a
    // capture's border.
    constexpr unsigned boxLeft = 800, boxRight = 860, boxTop = 400, boxBottom = 460;
    std::vector<uint32_t> pixels(size_t(w)*h);
    for (unsigned y = 0; y < h; ++y) {
        for (unsigned x = 0; x < w; ++x) {
            const bool box = x >= boxLeft && x < boxRight && y >= boxTop && y < boxBottom;
            const bool still = (x >= subjectLeft && x < subjectRight) || (x >= postLeft && x < postRight);
            pixels[size_t(y)*w+x] = x < 4 ? 0xffc0c0c0u : box ? 0xfff0f0f0u : still ? 0xff80a0c8u : 0xff303030u;
        }
    }
    // The ground is one flat tone: the same picture is its own predecessor.
    const auto picture = sampledTexture(ctx,w,h,DXGI_FORMAT_R8G8B8A8_UNORM,pixels);
    std::vector<uint8_t> mv, z;
    constexpr unsigned stream = 757;
    const auto render = [&](unsigned frame) {
        if (frame == 1) (void)input.select({stream,1},rw,rh,true,1,nullptr,false);
        TestCommands commands;
        if (!picture || !wire.publishVga56(rw,rh,gw,gh,stream,frame+1,0,cells,{},0,0,0) ||
            !input.select({stream,frame+1},rw,rh,false,frame%2,nullptr,false).mvValid || !commands.begin(ctx) ||
            input.record(commands.list.Get(),frame%2,{picture.Get(),picture.Get(),nullptr}) != aux::Mode::Hybrid ||
            !commands.submit(ctx)) return false;
        input.submitted(frame%2,ctx.fence(),ctx.fenceCompletedValue());
        constexpr auto state = D3D12_RESOURCE_STATE_COMMON;
        return readbackFirstPixels(ctx,input.motion(),DXGI_FORMAT_R16G16_FLOAT,windowW,windowH,mv,state) &&
               readbackFirstPixels(ctx,input.depth(),DXGI_FORMAT_R32_FLOAT,windowW,windowH,z,state);
    };
    // Pixels of a rectangle that are written as a HUD: no motion, on the near plane.
    const auto latched = [&](unsigned x0, unsigned x1, unsigned y0, unsigned y1) {
        unsigned count = 0;
        for (unsigned y = y0; y < y1; ++y)
            for (unsigned x = x0; x < x1; ++x) {
                const unsigned i = y*windowW+x;
                count += halfMotion(mv,i) == 0.f && halfMotion(mv,i,1) == 0.f && depthPixel(z,i) == 0.f;
            }
        return count;
    };
    // The strip the subject uncovers, the strip that enters at the left edge,
    // ground that the previous picture shows as well, and the ground whose
    // motion points at the box.
    const unsigned stripLeft = subjectRight+8, stripRight = subjectRight+unsigned(step)-8;
    const unsigned enterLeft = 8, enterRight = unsigned(step)-8;
    const unsigned ghostLeft = boxLeft+unsigned(step)+4, ghostRight = boxRight+unsigned(step)-4;
    constexpr unsigned top = 64, bottom = 576;
    unsigned uncovered = 0, entering = 0, open = 0, box = 0, ghost = 0, frames = 0;
    bool moved = true;
    for (unsigned frame = 1; frame <= 9; ++frame) {
        if (!render(frame)) break;
        ++frames;
        uncovered = latched(stripLeft,stripRight,top,bottom);
        entering = latched(enterLeft,enterRight,top,bottom);
        open = latched(540,700,top,bottom-200);
        box = latched(boxLeft+4,boxRight-4,boxTop+4,boxBottom-4);
        ghost = latched(ghostLeft,ghostRight,boxTop+4,boxBottom-4);
        // Before the fifth pair nothing can have latched anywhere.
        if (frame < 5) moved = moved && uncovered+entering+open+box+ghost == 0;
        const unsigned i = 300*windowW+(stripLeft+stripRight)/2;
        std::printf("aux-vga57: frame %u uncovered=%u/%u entering=%u/%u open=%u box=%u/%u ghost=%u/%u strip mv=%.2f\n",
                    frame,uncovered,(stripRight-stripLeft)*(bottom-top),entering,(enterRight-enterLeft)*(bottom-top),open,
                    box,(boxRight-boxLeft-8)*(boxBottom-boxTop-8),ghost,(ghostRight-ghostLeft)*(boxBottom-boxTop-8),
                    halfMotion(mv,i));
    }
    check("aux-vga57: nine frames of a subject that holds its place",frames == 9 && moved);
    check("aux-vga57: the ground a still subject uncovers is not taken for a HUD",frames == 9 && uncovered == 0);
    check("aux-vga57: the ground that enters at the screen edge is not taken for a HUD",frames == 9 && entering == 0);
    check("aux-vga57: open ground keeps its motion",frames == 9 && open == 0);
    check("aux-vga57: a box that stays put over moving ground still latches as a HUD",
          frames == 9 && box == (boxRight-boxLeft-8)*(boxBottom-boxTop-8));
    check("aux-vga57: the ground one step downstream of the box is not taken for a HUD",frames == 9 && ghost == 0);
}
