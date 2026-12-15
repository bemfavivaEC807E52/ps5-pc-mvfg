#pragma once

// VGA5.5: a forearm swinging about its elbow over textured ground that moves
// under the camera, and leaves that drift across the ground in one corner.
// The cells are what the exporter derives from this scene.
namespace limb55 {

constexpr unsigned w = 3840, h = 2160, rw = 1984, rh = 1116, gw = 480, gh = 270;
constexpr float workPerRender = float(w)/float(rw);
constexpr float limbZ = 1195.f, torsoZ = 1225.f, bushZ = 900.f;

struct Vec { float x, y; };
constexpr Vec operator+(Vec a, Vec b) { return {a.x+b.x,a.y+b.y}; }
constexpr Vec operator-(Vec a, Vec b) { return {a.x-b.x,a.y-b.y}; }
constexpr Vec operator*(Vec a, float s) { return {a.x*s,a.y*s}; }
inline float dot(Vec a, Vec b) { return a.x*b.x+a.y*b.y; }

struct Scene {
    Vec elbow{250.f,120.f}, wrist{165.f,175.f};
    float radiusElbow = 9.5f, radiusWrist = 6.f;
    // Current-to-previous: the elbow's displacement and the forearm's rotation.
    Vec elbowMv{2.f,-6.f};
    float swing = 0.25f;
    // Ground motion is affine: mv = groundMv + groundGrad * (p - groundOrigin).
    Vec groundMv{0.f,-9.5f}, groundGrad{0.01f,-0.035f}, groundOrigin{200.f,150.f};
    // A torso to the left of this render column, or none when negative.
    float torsoEdge = -1.f;
    Vec torsoMv{0.5f,-0.3f};
    // Leaves nearer than the ground inside this render rectangle, drifting
    // across the ground by bushDrift. None when the corners are equal.
    Vec bushMin{0.f,0.f}, bushMax{0.f,0.f}, bushDrift{1.9f,0.f};
    Vec jitter{0.f,0.f};
    // Half the width, in displayed pixels, of the ramp motion blur leaves at
    // the forearm's edge. The depth silhouette stays in the middle of it.
    float blur = 0.f;
    // The forearm's brightness in the previous picture.
    float priorShade = 1.f;
    // A net sleeve: dark mesh over skin, as contrasty as the ground is not.
    bool netted = false;
    // The ground's 8-bit level and its grain from one displayed pixel to the
    // next, and the forearm's colour.
    float tone = 171.f, grain = 12.f;
    float skinTone[3]{76.f,60.f,52.f};
    // A sleeve of the ground's own texture: only depth tells the two apart.
    bool camouflage = false;

    enum Layer : int { Ground, Torso, Limb, Bush };
    struct Sample {
        Layer layer;
        Vec mv;       // render pixels, current-to-previous
        float z;      // 16-bit reversed depth
        float rgb[3];
        float edge;   // render pixels inside the forearm, negative outside
    };

    static float hash(int x, int y, unsigned seed) {
        uint32_t v = uint32_t(x)*0x9e3779b1u ^ (uint32_t(y)*0x85ebca6bu + seed*0xc2b2ae35u);
        v ^= v >> 15; v *= 0x2c1b3c6du; v ^= v >> 12; v *= 0x297a2d39u; v ^= v >> 15;
        return float(v & 0xffffffu)/float(0x1000000);
    }
    static float valueNoise(Vec p, float scale, unsigned seed) {
        const float x = p.x/scale, y = p.y/scale;
        const int ix = int(std::floor(x)), iy = int(std::floor(y));
        const float fx = x-float(ix), fy = y-float(iy);
        const float a = hash(ix,iy,seed), b = hash(ix+1,iy,seed), c = hash(ix,iy+1,seed), d = hash(ix+1,iy+1,seed);
        return (a+(b-a)*fx)*(1.f-fy) + (c+(d-c)*fx)*fy;
    }
    // Concrete: 8-bit grey with grain down to one displayed pixel.
    void ground(Vec p, float rgb[3]) const {
        const float fine = hash(int(std::floor(p.x*workPerRender)),int(std::floor(p.y*workPerRender)),1u);
        const float v = tone + grain*(fine-.5f) + 22.f*(valueNoise(p,3.f,2u)-.5f) + 26.f*(valueNoise(p,12.f,3u)-.5f);
        rgb[0] = v+4.f; rgb[1] = v; rgb[2] = v-8.f;
    }
    // l is relative to the elbow in the current pose.
    void skin(Vec l, float across, float rgb[3]) const {
        if (netted) return fishnet(l,rgb);
        if (camouflage) return ground(l+Vec{37.f,-19.f},rgb);
        const float shade = 1.f + 0.22f*std::clamp(across,-1.f,1.f) + 6.f*(hash(int(std::floor(l.x*2.f)),int(std::floor(l.y*2.f)),4u)-.5f)/64.f;
        rgb[0] = skinTone[0]*shade; rgb[1] = skinTone[1]*shade; rgb[2] = skinTone[2]*shade;
    }
    static void fishnet(Vec p, float rgb[3]) {
        const float fx = p.x/6.f-std::floor(p.x/6.f)-.5f, fy = p.y/6.f-std::floor(p.y/6.f)-.5f;
        const bool hole = fx*fx+fy*fy < .09f;
        rgb[0] = hole ? 150.f : 34.f; rgb[1] = hole ? 100.f : 20.f; rgb[2] = hole ? 96.f : 22.f;
    }
    static void foliage(Vec p, float rgb[3]) {
        const float shade = .75f + .5f*valueNoise(p,2.f,5u);
        rgb[0] = 44.f*shade; rgb[1] = 86.f*shade; rgb[2] = 38.f*shade;
    }
    Vec rotate(Vec l, float angle) const {
        const float c = std::cos(angle), s = std::sin(angle);
        return {l.x*c-l.y*s,l.x*s+l.y*c};
    }
    // Signed distance into the tapered capsule from a point relative to the elbow.
    float inside(Vec l, float* across = nullptr) const {
        const Vec axis = wrist-elbow;
        const float t = std::clamp(dot(l,axis)/dot(axis,axis),0.f,1.f);
        const Vec offset = l-axis*t;
        const float radius = radiusElbow+(radiusWrist-radiusElbow)*t;
        if (across) *across = (offset.x*axis.y-offset.y*axis.x)/(std::sqrt(dot(axis,axis))*radius);
        return radius-std::sqrt(dot(offset,offset));
    }
    bool bushy(Vec p, float margin = 0.f) const {
        return p.x >= bushMin.x-margin && p.x < bushMax.x+margin && p.y >= bushMin.y-margin && p.y < bushMax.y+margin;
    }
    // Signed distance into a leaf: discs of 3.2 render pixels on a 10 pixel pitch.
    float leaf(Vec p) const {
        if (!bushy(p)) return -10.f;
        const float fx = p.x/10.f-std::floor(p.x/10.f)-.5f, fy = p.y/10.f-std::floor(p.y/10.f)-.5f;
        return 10.f*(std::sqrt(.1f)-std::sqrt(fx*fx+fy*fy));
    }
    Vec groundMotion(Vec p) const {
        return {groundMv.x+groundGrad.x*(p.x-groundOrigin.x),groundMv.y+groundGrad.y*(p.y-groundOrigin.y)};
    }
    // The ground point the previous picture shows at q: q = p + groundMotion(p).
    Vec groundSource(Vec q) const {
        return {(q.x-groundMv.x+groundGrad.x*groundOrigin.x)/(1.f+groundGrad.x),
                (q.y-groundMv.y+groundGrad.y*groundOrigin.y)/(1.f+groundGrad.y)};
    }
    Vec bushMotion(Vec p) const { return groundMotion(p)+bushDrift; }
    Vec limbMotion(Vec p) const { return elbowMv+rotate(p-elbow,swing)-(p-elbow); }
    float groundDepth(Vec p) const { return 520.f+0.5f*(p.y-150.f); }

    // The share of forearm colour at a signed distance into it.
    float cover(float edge) const {
        return blur > 0.f ? std::clamp(.5f+.5f*edge*workPerRender/blur,0.f,1.f) : float(edge > 0.f);
    }
    Sample current(Vec p) const {
        Sample s{};
        float across = 0;
        s.edge = inside(p-elbow,&across);
        if (torsoEdge >= 0.f && p.x < torsoEdge) {
            s.layer = Torso;
            s.mv = torsoMv;
            s.z = torsoZ;
            fishnet(p,s.rgb);
        } else if (leaf(p) > 0.f) {
            s.layer = Bush;
            s.mv = bushMotion(p);
            s.z = bushZ;
            foliage(p,s.rgb);
        } else {
            s.layer = Ground;
            s.mv = groundMotion(p);
            s.z = groundDepth(p);
            ground(p,s.rgb);
        }
        if (s.edge > 0.f) {
            s.layer = Limb;
            s.mv = limbMotion(p);
            // Round like an arm: the closest texel of a cell is towards its axis.
            s.z = limbZ + 14.f*(1.f-across*across);
        }
        const float alpha = cover(s.edge);
        if (alpha > 0.f) {
            float limb[3];
            skin(p-elbow,across,limb);
            for (unsigned c = 0; c < 3; ++c) s.rgb[c] += (limb[c]-s.rgb[c])*alpha;
        }
        return s;
    }
    // The colour the previous picture shows at q.
    void previous(Vec q, float rgb[3]) const {
        if (torsoEdge >= 0.f && q.x-torsoMv.x < torsoEdge) fishnet(q-torsoMv,rgb);
        else {
            ground(groundSource(q),rgb);
            const Vec onBush = groundSource(q-bushDrift);
            if (leaf(onBush) > 0.f) foliage(onBush,rgb);
        }
        const Vec l = rotate(q-(elbow+elbowMv),-swing);
        float across = 0;
        const float alpha = cover(inside(l,&across));
        if (alpha > 0.f) {
            float limb[3];
            skin(l,across,limb);
            for (unsigned c = 0; c < 3; ++c) rgb[c] += (limb[c]*priorShade-rgb[c])*alpha;
        }
    }
};

inline uint32_t pack(const float rgb[3]) {
    const auto channel = [](float v) { return uint32_t(std::clamp(v+.5f,0.f,255.f)); };
    return 0xff000000u | (channel(rgb[2]) << 16) | (channel(rgb[1]) << 8) | channel(rgb[0]);
}

// Both pictures inside the window, 3x3 supersampled. Outside it is flat ground.
inline void paint(const Scene& scene, unsigned windowW, unsigned windowH, std::vector<uint32_t>& now,
                  std::vector<uint32_t>& prior) {
    constexpr float flat[3] = {175.f,171.f,163.f};
    now.assign(w*h,pack(flat));
    prior = now;
    for (unsigned y = 0; y < windowH; ++y) {
        for (unsigned x = 0; x < windowW; ++x) {
            float a[3]{}, b[3]{};
            for (unsigned sy = 0; sy < 3; ++sy) {
                for (unsigned sx = 0; sx < 3; ++sx) {
                    const Vec p{(float(x)+(float(sx)+.5f)/3.f)/workPerRender,(float(y)+(float(sy)+.5f)/3.f)/workPerRender};
                    const auto s = scene.current(p);
                    float rgb[3];
                    scene.previous(p,rgb);
                    for (unsigned c = 0; c < 3; ++c) { a[c] += s.rgb[c]/9.f; b[c] += rgb[c]/9.f; }
                }
            }
            now[y*w+x] = pack(a);
            prior[y*w+x] = pack(b);
        }
    }
}

// The VGA5.6 hint of mvexport.comp from the linear colours on the two sides of
// a mask: lo and hi hold R, G, B and luma, [0] for the near side.
inline unsigned colourHint(const float lo[2][4], const float hi[2][4]) {
    constexpr float offset = 1.f/256.f, halfStop = 1.41421356f, eighthStop = 1.09050773f;
    if (lo[1][3]+offset >= halfStop*(hi[0][3]+offset)) return 1;
    if (lo[0][3]+offset >= halfStop*(hi[1][3]+offset)) return 2;
    for (unsigned c = 0; c < 4; ++c)
        if (lo[1][c]+offset >= eighthStop*(hi[0][c]+offset) || lo[0][c]+offset >= eighthStop*(hi[1][c]+offset)) return 0;
    return 3;
}

// mvexport.comp for a 480x270 grid over 1984x1116: every texel of the cell,
// the closest and the farthest sample, and the 4x4 mask from their midpoint.
// Since VGA5.7 the mask's two sides must leave 8% of depth empty between them.
// hints receives each mixed cell's colour hint by cell index. The exporter
// reads it from the picture before motion blur and upscaling, here the 8-bit
// scene without blur under a 2.2 gamma.
inline void exportCells(const Scene& scene, std::vector<AuxCell>& cells, std::vector<aux::SparseBgCell>& sparse,
                        std::vector<uint8_t>* hints = nullptr) {
    cells.resize(gw*gh);
    sparse.clear();
    if (hints) hints->assign(gw*gh,uint8_t{0});
    Scene crisp = scene;
    crisp.blur = 0.f;
    const auto at = [&](unsigned tx, unsigned ty) {
        return scene.current({float(tx)+.5f+scene.jitter.x,float(ty)+.5f+scene.jitter.y});
    };
    const auto q4 = [](float v) { return int16_t(std::clamp(int(std::lround(v*16.f)),-32767,32767)); };
    for (unsigned gy = 0; gy < gh; ++gy) {
        for (unsigned gx = 0; gx < gw; ++gx) {
            const unsigned x0 = gx*rw/gw, x1 = std::max(x0+1,(gx+1)*rw/gw);
            const unsigned y0 = gy*rh/gh, y1 = std::max(y0+1,(gy+1)*rh/gh);
            Scene::Sample best{}, back{};
            best.z = -1.f;
            back.z = 1e9f;
            for (unsigned ty = y0; ty < y1; ++ty) {
                for (unsigned tx = x0; tx < x1; ++tx) {
                    const auto s = at(tx,ty);
                    if (s.z > best.z) best = s;
                    if (s.z < back.z) back = s;
                }
            }
            const float bestD = std::round(best.z)/65535.f, farD = std::round(back.z)/65535.f;
            cells[gy*gw+gx] = {q4(best.mv.x),q4(best.mv.y),uint16_t(std::lround(best.z))};
            const Vec span = best.mv-back.mv;
            if (!(bestD-farD > std::max(bestD*.08f,.0005f) && dot(span,span) > 2.25f)) continue;
            const float midpoint = .5f*(bestD+farD);
            unsigned mask = 0;
            float nearEdge = bestD, farEdge = farD;
            float lo[2][4], hi[2][4];
            for (unsigned side = 0; side < 2; ++side)
                for (unsigned c = 0; c < 4; ++c) { lo[side][c] = 3e38f; hi[side][c] = 0.f; }
            for (unsigned by = 0; by < 4; ++by) {
                for (unsigned bx = 0; bx < 4; ++bx) {
                    const unsigned tx = std::min(unsigned((float(gx)+(float(bx)+.5f)*.25f)*float(rw)/float(gw)),rw-1);
                    const unsigned ty = std::min(unsigned((float(gy)+(float(by)+.5f)*.25f)*float(rh)/float(gh)),rh-1);
                    const float d = std::round(at(tx,ty).z)/65535.f;
                    const bool front = d >= midpoint;
                    if (front) mask |= 1u << (by*4+bx);
                    if (front) nearEdge = std::min(nearEdge,d);
                    else farEdge = std::max(farEdge,d);
                    const auto colour = crisp.current({float(tx)+.5f+scene.jitter.x,float(ty)+.5f+scene.jitter.y});
                    float linear[4];
                    for (unsigned c = 0; c < 3; ++c) linear[c] = std::pow(std::clamp(colour.rgb[c],0.f,255.f)/255.f,2.2f);
                    linear[3] = .2126f*linear[0]+.7152f*linear[1]+.0722f*linear[2];
                    for (unsigned c = 0; c < 4; ++c) {
                        lo[!front][c] = std::min(lo[!front][c],linear[c]);
                        hi[!front][c] = std::max(hi[!front][c],linear[c]);
                    }
                }
            }
            if (mask == 0xffffu || nearEdge-farEdge <= std::max(bestD*.08f,.0005f)) continue;
            if (hints && mask) (*hints)[gy*gw+gx] = uint8_t(colourHint(lo,hi));
            sparse.push_back({gy*gw+gx,q4(back.mv.x),q4(back.mv.y),uint16_t(std::lround(back.z)),uint16_t(mask)});
        }
    }
}

// vga3::sparse_rank of the exporter: four times the squared difference of a
// mixed cell's two motions in render pixels.
inline unsigned sparseRank(const AuxCell& primary, const aux::SparseBgCell& back) {
    const int dx = int(primary.mx)-int(back.x), dy = int(primary.my)-int(back.y);
    return std::min(unsigned(dx*dx+dy*dy) >> 6,0xffffu);
}

struct Tally {
    // Pixels at least 2.5 px from the silhouette, by the layer their centre is on.
    unsigned limb = 0, limbWrong = 0, limbLoose = 0;
    unsigned ground = 0, groundWrong = 0, groundLoose = 0;
    unsigned torso = 0, torsoWrong = 0;
    // The 5 px band the mask and the antialiased edge cannot resolve.
    unsigned band = 0, bandWrong = 0;
    // Neighbouring forearm pixels whose motion differs by more than a displayed pixel.
    unsigned steps = 0;
    // Leaves and the ground between them, 2.5 px from every leaf's rim, and
    // the furthest any of their motions is from its own, in render pixels.
    unsigned bush = 0, bushWrong = 0;
    float bushOff = 0.f;
    // Ground and forearm where the two move less than 2.5 render pixels apart.
    // The exporter splits no cell there, and both layers carry one motion.
    unsigned joined = 0, joinedWrong = 0;
    // Mixed cells sent, those a truncated map left out, and the cells of the
    // leaves it kept.
    unsigned sparse = 0, dropped = 0, kept = 0;
    // The cells of a VGA5.6 map by their colour hint.
    unsigned hints[4]{};
    // Forearm and ground pixels against the layer of the texel that holds
    // them: those the fusion moved off a right label, and those it moved off
    // a wrong one.
    unsigned made = 0, saved = 0;
    bool operator==(const Tally&) const = default;
};

} // namespace limb55

void testAuxVga55(gfx::D3D12DeviceContext& ctx) {
    using namespace limb55;
    // The scene is painted in a window. The box that is read back also holds
    // the eight rows of cells below it.
    constexpr unsigned windowW = 768, windowH = 640, boxH = 704;
    testing::AuxFixtureEnv mode(L"VEYRA_AUX_MODE"), sparseSetting(L"VEYRA_AUX_SPARSE_BG");
    testing::AuxVga3Fixture wire;
    aux::Input input;
    const bool ready = wire && mode.set(L"hybrid") && sparseSetting.set(nullptr) && input.initialize(ctx.device(),w,h);
    check("aux-vga55: 4K limb fixture initialized",ready);
    if (!ready) return;
    std::vector<uint32_t> now, prior;
    std::vector<AuxCell> cells;
    std::vector<aux::SparseBgCell> sparse;
    std::vector<uint8_t> mv, z, hints;
    // A VGA5.6 frame that states nothing: every hint is zero.
    bool mute = false;
    unsigned stream = 700;
    enum class Wire { Vga53, Vga54, Vga55, Vga56 };
    const auto depthFor = [](float raw) { return std::min(1.f,(1000.f/999.9f)*(1.f-2.f*raw/65535.f)); };
    // A mixed cell of rank 64: half of it lies 4 render pixels behind.
    const auto pad = [&](unsigned index) {
        cells[index] = {0,0,24576};
        sparse.push_back({index,64,0,8192,0x3333});
    };
    // The frame in now, prior, cells and sparse through fuse and clean, and
    // the box of its output in mv and z.
    const auto fuse = [&](Wire kind, uint32_t flags, uint16_t floor, Vec jitter) {
        auto current = sampledTexture(ctx,w,h,DXGI_FORMAT_R8G8B8A8_UNORM,now);
        auto previous = sampledTexture(ctx,w,h,DXGI_FORMAT_R8G8B8A8_UNORM,prior);
        ++stream;
        (void)input.select({stream,1},rw,rh,true,1,nullptr,false);
        TestCommands commands;
        const auto jx = int16_t(std::lround(jitter.x*16384.f)), jy = int16_t(std::lround(jitter.y*16384.f));
        const bool sent = kind == Wire::Vga56 ? wire.publishVga56(rw,rh,gw,gh,stream,2,flags,cells,sparse,jx,jy,floor) :
                          kind == Wire::Vga55 ? wire.publishVga55(rw,rh,gw,gh,stream,2,flags,cells,sparse,jx,jy,floor) :
                          kind == Wire::Vga54 ? wire.publishVga54(rw,rh,gw,gh,stream,2,flags,cells,sparse,jx,jy) :
                                                wire.publishVga5(rw,rh,gw,gh,stream,2,flags,cells,nullptr,sparse,nullptr);
        if (!current || !previous || !sent ||
            !input.select({stream,2},rw,rh,false,0,nullptr,false).mvValid || !commands.begin(ctx) ||
            input.record(commands.list.Get(),0,{current.Get(),previous.Get(),nullptr}) != aux::Mode::Hybrid ||
            !commands.submit(ctx)) return false;
        input.submitted(0,ctx.fence(),ctx.fenceCompletedValue());
        constexpr auto state = D3D12_RESOURCE_STATE_COMMON;
        return readbackFirstPixels(ctx,input.motion(),DXGI_FORMAT_R16G16_FLOAT,windowW,boxH,mv,state) &&
               readbackFirstPixels(ctx,input.depth(),DXGI_FORMAT_R32_FLOAT,windowW,boxH,z,state);
    };
    // The output of one frame, to compare with another bit for bit.
    struct Output {
        std::vector<uint8_t> mv, z;
        bool same(const Output& other, unsigned x0, unsigned y0, unsigned x1, unsigned y1) const {
            if (mv.size() != size_t(windowW)*boxH*4 || z.size() != mv.size() || other.mv.size() != mv.size() ||
                other.z.size() != mv.size()) return false;
            for (unsigned y = y0; y < y1; ++y) {
                const size_t at = (size_t(y)*windowW+x0)*4, bytes = size_t(x1-x0)*4;
                if (std::memcmp(mv.data()+at,other.mv.data()+at,bytes) ||
                    std::memcmp(z.data()+at,other.z.data()+at,bytes)) return false;
            }
            return true;
        }
        bool same(const Output& other) const { return same(other,0,0,windowW,boxH); }
    };
    // A map without the cells ranked below drop is truncated, and floor is
    // what a VGA5.5 stream says about it. fill pads a map to that many cells:
    // mixed cells to the right of the window from the top row down, and the
    // last sixteen in a row of their own inside the box, below the scene.
    const auto run = [&](const char* name, const Scene& scene, Wire kind, unsigned drop = 0, uint16_t floor = 0,
                         unsigned fill = 0) -> std::optional<Tally> {
        paint(scene,windowW,windowH,now,prior);
        exportCells(scene,cells,sparse,&hints);
        Tally tally;
        std::erase_if(sparse,[&](const aux::SparseBgCell& cell) {
            const bool gone = sparseRank(cells[cell.index],cell) < drop;
            const Vec centre{(float(cell.index%gw)+.5f)*float(rw)/float(gw),(float(cell.index/gw)+.5f)*float(rh)/float(gh)};
            tally.kept += drop && !gone && scene.bushy(centre,3.f);
            tally.dropped += gone;
            return gone;
        });
        constexpr unsigned tail = 16, beside = gw-windowW/8, tailRow = boxH/8-2;
        if (fill >= sparse.size()+tail) {
            const unsigned count = fill-unsigned(sparse.size())-tail;
            if ((count+beside-1)/beside > tailRow) return std::nullopt;
            for (unsigned i = 0; i < count; ++i) pad(i/beside*gw+windowW/8+i%beside);
            for (unsigned i = 0; i < tail; ++i) pad(tailRow*gw+8+i);
            std::sort(sparse.begin(),sparse.end(),[](const aux::SparseBgCell& a, const aux::SparseBgCell& b) {
                return a.index < b.index;
            });
        }
        tally.sparse = unsigned(sparse.size());
        // Only a VGA5.6 frame sends the hints. A padding cell has none.
        if (kind == Wire::Vga56 && !mute) {
            for (auto& cell : sparse) {
                const unsigned hint = hints[cell.index];
                ++tally.hints[hint];
                cell.index |= hint << aux::sparseHintShift;
            }
        }
        const uint32_t flags = drop ? aux::FLAG_SPARSE_TRUNCATED : 0u;
        if (!fuse(kind,flags,floor,scene.jitter)) return std::nullopt;
        for (unsigned y = 64; y < windowH-64; ++y) {
            for (unsigned x = 64; x < windowW-64; ++x) {
                const unsigned i = y*windowW+x;
                const Vec p{(float(x)+.5f)/workPerRender,(float(y)+.5f)/workPerRender};
                const auto truth = scene.current(p);
                const Vec out{halfMotion(mv,i)/workPerRender,halfMotion(mv,i,1)/workPerRender};
                const float depth = depthPixel(z,i);
                // Distance in render pixels to each layer's own pair at this pixel.
                const auto miss = [&](Vec layerMv, float layerZ) {
                    const Vec d = out-layerMv;
                    return std::sqrt(dot(d,d)) + 4000.f*std::abs(depth-depthFor(layerZ));
                };
                const float own = miss(truth.mv,truth.z);
                const bool leaves = scene.bushy(p,4.f);
                float other = 1e9f;
                if (truth.layer != Scene::Limb) other = std::min(other,miss(scene.limbMotion(p),limbZ));
                if (truth.layer != Scene::Ground) other = std::min(other,miss(scene.groundMotion(p),scene.groundDepth(p)));
                if (truth.layer != Scene::Torso && scene.torsoEdge >= 0.f) other = std::min(other,miss(scene.torsoMv,torsoZ));
                if (truth.layer != Scene::Bush && leaves) other = std::min(other,miss(scene.bushMotion(p),bushZ));
                const bool wrong = own > 1.f && other < own;
                const bool loose = !wrong && own > 2.f;
                const float edge = std::abs(truth.edge)*workPerRender;
                const bool torsoRim = scene.torsoEdge >= 0.f && std::abs(p.x-scene.torsoEdge)*workPerRender < 2.5f;
                const Vec apart = scene.limbMotion(p)-scene.groundMotion(p);
                if (!leaves && scene.torsoEdge < 0.f && dot(apart,apart) >= 6.25f) {
                    const Vec texel{std::floor(p.x-scene.jitter.x)+.5f+scene.jitter.x,
                                    std::floor(p.y-scene.jitter.y)+.5f+scene.jitter.y};
                    const bool limb = truth.layer == Scene::Limb;
                    const bool labelled = (scene.current(texel).layer == Scene::Limb) == limb;
                    const bool right = (miss(scene.limbMotion(p),limbZ) < miss(scene.groundMotion(p),scene.groundDepth(p))) == limb;
                    tally.made += labelled && !right;
                    tally.saved += right && !labelled;
                }
                if (truth.layer == Scene::Limb && edge >= 2.5f && x+1 < windowW-64) {
                    const Vec next{halfMotion(mv,i+1)-halfMotion(mv,i),halfMotion(mv,i+1,1)-halfMotion(mv,i,1)};
                    const Vec below{halfMotion(mv,i+windowW)-halfMotion(mv,i),halfMotion(mv,i+windowW,1)-halfMotion(mv,i,1)};
                    tally.steps += dot(next,next) > 1.f || dot(below,below) > 1.f;
                }
                if (leaves) {
                    if (std::abs(scene.leaf(p))*workPerRender >= 2.5f) {
                        ++tally.bush;
                        tally.bushWrong += wrong;
                        const Vec off = out-truth.mv;
                        tally.bushOff = std::max(tally.bushOff,std::sqrt(dot(off,off)));
                    }
                } else if (truth.layer != Scene::Torso && edge < 24.f && dot(apart,apart) < 6.25f) {
                    ++tally.joined;
                    tally.joinedWrong += wrong;
                } else if (edge < 2.5f || torsoRim) {
                    ++tally.band;
                    tally.bandWrong += wrong;
                } else if (truth.layer == Scene::Limb) {
                    ++tally.limb;
                    tally.limbWrong += wrong;
                    tally.limbLoose += loose;
                } else if (truth.layer == Scene::Ground) {
                    // Only the ground a cell or two from the forearm is of interest.
                    if (edge < 24.f) {
                        ++tally.ground;
                        tally.groundWrong += wrong;
                        tally.groundLoose += loose;
                    }
                } else {
                    ++tally.torso;
                    tally.torsoWrong += wrong;
                }
            }
        }
        std::printf("aux-vga55: %-18s %s sparse=%u dropped=%u floor=%u limb wrong=%u loose=%u steps=%u/%u "
                    "ground wrong=%u loose=%u/%u band wrong=%u/%u joined wrong=%u/%u torso wrong=%u/%u "
                    "leaves wrong=%u/%u off=%.3f",
                    name,kind == Wire::Vga56 ? "VGA5.6" : kind == Wire::Vga55 ? "VGA5.5" :
                         kind == Wire::Vga54 ? "VGA5.4" : "VGA5.3",tally.sparse,
                    tally.dropped,unsigned(floor),tally.limbWrong,tally.limbLoose,tally.steps,tally.limb,
                    tally.groundWrong,tally.groundLoose,tally.ground,tally.bandWrong,tally.band,tally.joinedWrong,
                    tally.joined,tally.torsoWrong,tally.torso,tally.bushWrong,tally.bush,tally.bushOff);
        if (kind == Wire::Vga56)
            std::printf(" hints=%u/%u/%u/%u",tally.hints[0],tally.hints[1],tally.hints[2],tally.hints[3]);
        // FNV-1a of the box, to compare one build's output with another's.
        uint64_t digest = 1469598103934665603ull;
        for (const auto* bytes : {&mv,&z})
            for (const uint8_t byte : *bytes) digest = (digest^byte)*1099511628211ull;
        std::printf(" made=%u saved=%u out=%016llx\n",tally.made,tally.saved,static_cast<unsigned long long>(digest));
        return tally;
    };
    // a of b is at most percent.
    const auto within = [](unsigned a, unsigned b, unsigned percent) { return a*100u <= b*percent; };

    // A sharp silhouette. Along the forearm the motion grows by a steady step
    // from cell to cell, 2 to 7 displayed pixels here.
    Scene scene;
    scene.jitter = {0.3f,-0.2f};
    const auto sharp = run("swing",scene,Wire::Vga54);
    const Output sharpOutput{mv,z};
    const auto unaligned = run("swing",scene,Wire::Vga53);
    check("aux-vga55: a swinging forearm keeps its own motion as a ramp",
          sharp && unaligned && sharp->limbWrong == 0 && within(sharp->limbLoose,sharp->limb,2) &&
          within(sharp->steps,sharp->limb,1) && !within(unaligned->steps,unaligned->limb,10));
    check("aux-vga55: the ground beside a swinging forearm stays on the ground",
          sharp && unaligned && within(sharp->groundWrong,sharp->ground,1) && within(sharp->bandWrong,sharp->band,10) &&
          !within(unaligned->groundWrong,unaligned->ground,4) && !within(unaligned->bandWrong,unaligned->band,20));

    // Motion blur spreads the forearm's colour 6 px to each side of its depth
    // silhouette, and the previous picture may show it under another light.
    scene.blur = 6.f;
    const auto blurred = run("swing-blur",scene,Wire::Vga54);
    scene.priorShade = .6f;
    const auto shaded = run("swing-blur-shade",scene,Wire::Vga54);
    scene.priorShade = 1.f;
    check("aux-vga55: a blurred rim over textured ground moves neither layer",
          blurred && shaded && blurred->limbWrong == 0 && shaded->limbWrong == 0 &&
          within(blurred->groundWrong,blurred->ground,2) && within(shaded->groundWrong,shaded->ground,2) &&
          within(blurred->bandWrong,blurred->band,20) && within(shaded->bandWrong,shaded->band,20));

    // Twice the swing, and none: a limb that only translates has no ramp.
    scene.swing = .5f;
    const auto fast = run("swing-fast-blur",scene,Wire::Vga54);
    scene.swing = 0.f;
    scene.blur = 0.f;
    const auto carried = run("translate",scene,Wire::Vga54);
    check("aux-vga55: a faster swing and a pure translation stay on their layers",
          fast && carried && fast->limbWrong == 0 && carried->limbWrong == 0 &&
          within(fast->groundWrong,fast->ground,2) && within(carried->groundWrong,carried->ground,1) &&
          within(fast->bandWrong,fast->band,20) && within(carried->bandWrong,carried->band,10));

    // A finger: 6 displayed pixels wide at the knuckle and 4 at the tip.
    scene.swing = .25f;
    scene.radiusElbow = 3.f;
    scene.radiusWrist = 2.f;
    const auto finger = run("finger",scene,Wire::Vga54);
    scene.blur = 3.f;
    const auto fingerBlur = run("finger-blur",scene,Wire::Vga54);
    scene.blur = 0.f;
    scene.radiusElbow = 9.5f;
    scene.radiusWrist = 6.f;
    check("aux-vga55: a swinging finger is neither lost nor widened",
          finger && fingerBlur && finger->limb != 0 && finger->limbWrong == 0 && fingerBlur->limbWrong == 0 &&
          within(finger->groundWrong,finger->ground,1) && within(fingerBlur->groundWrong,fingerBlur->ground,2) &&
          within(finger->bandWrong,finger->band,10) && within(fingerBlur->bandWrong,fingerBlur->band,20));

    // A net sleeve is as contrasty inside as its silhouette is against the
    // ground. Where the forearm is three cells across no line explains its
    // cells, and the colour vote may give a hole in the net to the ground.
    scene.netted = true;
    const auto net = run("net",scene,Wire::Vga54);
    scene.blur = 6.f;
    const auto netBlur = run("net-blur",scene,Wire::Vga54);
    scene.blur = 0.f;
    scene.netted = false;
    check("aux-vga55: a patterned sleeve keeps its silhouette",
          net && netBlur && net->limbWrong*2000u <= net->limb && netBlur->limbWrong*2000u <= netBlur->limb &&
          within(net->groundWrong,net->ground,1) && within(netBlur->groundWrong,netBlur->ground,2) &&
          within(net->bandWrong,net->band,10) && within(netBlur->bandWrong,netBlur->band,20));

    // The forearm in front of a patterned torso that is almost at its depth.
    scene.torsoEdge = 152.f;
    const auto torso = run("torso",scene,Wire::Vga54);
    scene.torsoEdge = -1.f;
    check("aux-vga55: a forearm crossing a patterned torso keeps both",
          torso && torso->limbWrong == 0 && within(torso->torsoWrong,torso->torso,1) &&
          within(torso->groundWrong,torso->ground,1) && within(torso->bandWrong,torso->band,10));

    // A fast orbit: the character holds still on screen and the ground passes
    // behind at 24 render pixels a frame.
    Scene orbit;
    orbit.jitter = {-0.45f,0.4f};
    orbit.elbowMv = {0.f,0.f};
    orbit.swing = 0.f;
    orbit.groundMv = {24.f,0.f};
    orbit.groundGrad = {0.f,0.f};
    const auto spin = run("spin24",orbit,Wire::Vga54), spinUnaligned = run("spin24",orbit,Wire::Vga53);
    check("aux-vga55: a still silhouette in a 24 px orbit keeps its hardware layers",
          spin && spinUnaligned && spin->limbWrong == 0 && spin->limbLoose == 0 && within(spin->steps,spin->limb,1) &&
          within(spin->groundWrong,spin->ground,1) && within(spin->bandWrong,spin->band,10) &&
          !within(spinUnaligned->bandWrong,spinUnaligned->band,30));

    // Leaves whose two layers move 1.9 px apart rank below 17, as do the two
    // cells of the forearm beside the point where it moves with the ground.
    // A map without them that states this floor keeps the forearm's
    // certified layers, each cell with its own motion: a truncated map takes
    // no value from a ramp. Without the statement the whole frame falls back
    // to the colour vote.
    scene.bushMin = {40.f,40.f};
    scene.bushMax = {110.f,100.f};
    const auto complete = run("leaves",scene,Wire::Vga55);
    const auto bounded = run("leaves-floor",scene,Wire::Vga55,17,17);
    const auto silent = run("leaves-no-floor",scene,Wire::Vga55,17,aux::sparseFloorUnbounded);
    const Output silentOutput{mv,z};
    const auto earlier = run("leaves-vga54",scene,Wire::Vga54,17);
    const Output earlierOutput{mv,z};
    check("aux-vga55: a floor of 17 drops every cell of the leaves and keeps the forearm's",
          sharp && complete && bounded && complete->dropped == 0 && bounded->kept == 0 &&
          complete->sparse == bounded->sparse + bounded->dropped && bounded->dropped > 3*bounded->sparse &&
          within(sharp->sparse-bounded->sparse,sharp->sparse,10));
    check("aux-vga55: a truncated map that states its floor keeps the forearm's layers",
          bounded && bounded->limbWrong == 0 && within(bounded->limbLoose,bounded->limb,2) &&
          within(bounded->groundWrong,bounded->ground,2) && within(bounded->bandWrong,bounded->band,10));
    check("aux-vga55: a truncated map takes no value from the forearm's ramp",
          complete && bounded && within(complete->steps,complete->limb,1) && !within(bounded->steps,bounded->limb,10));
    check("aux-vga55: a truncated map without a floor gives the whole frame to the vote",
          bounded && silent && earlier && *silent == *earlier && silentOutput.same(earlierOutput) &&
          silent->groundWrong > 4*bounded->groundWrong && silent->bandWrong > 3*bounded->bandWrong);
    // A dropped cell carries its far texels with its near layer. The two move
    // less than sqrt(floor)/2 render pixels apart: 1.9 px for these leaves. A
    // truncated map adds no ramp to that, only the blend of cells that agree
    // within the interior tolerance, which is 0.08 px here.
    check("aux-vga55: what a truncated map drops moves less than its floor allows",
          complete && bounded && silent && within(complete->bushWrong,complete->bush,6) &&
          bounded->bushWrong <= silent->bushWrong && bounded->bushOff < std::sqrt(17.f)/2.f);

    // A complete map of 32768 cells is no different from the same map without
    // its padding, and its last slot is read like any other.
    scene.bushMin = scene.bushMax = {0.f,0.f};
    const auto plain = run("swing-vga55",scene,Wire::Vga55);
    const Output plainOutput{mv,z};
    auto full = run("swing-full-map",scene,Wire::Vga55,0,0,aux::maxSparse);
    const Output fullOutput{mv,z};
    const bool filled = full && full->sparse == aux::maxSparse;
    if (full && plain) full->sparse = plain->sparse;
    check("aux-vga55: a complete map of 32768 cells certifies as before",
          sharp && plain && filled && *plain == *sharp && plainOutput.same(sharpOutput) && *full == *plain &&
          fullOutput.same(plainOutput,64,64,windowW-64,windowH-64));
    // Slot 32768 is the last cell in wire order. A pixel whose texel one of
    // the cell's mask samples read carries that sample's layer.
    unsigned front = 0, behind = 0;
    bool exact = filled;
    if (filled) {
        const auto& last = sparse.back();
        const unsigned gx = last.index%gw, gy = last.index/gw;
        const unsigned x0 = gx*rw/gw, x1 = (gx+1)*rw/gw, y0 = gy*rh/gh, y1 = (gy+1)*rh/gh;
        for (unsigned y = gy*8-2; y < gy*8+10 && y < boxH; ++y) {
            for (unsigned x = gx*8-2; x < gx*8+10; ++x) {
                const float tx = (float(x)+.5f)/workPerRender-scene.jitter.x, ty = (float(y)+.5f)/workPerRender-scene.jitter.y;
                // Leave out the pixels that rounding could place in either of two texels.
                if (std::abs(tx-std::round(tx)) < .02f || std::abs(ty-std::round(ty)) < .02f) continue;
                const unsigned texelX = unsigned(tx), texelY = unsigned(ty);
                if (texelX < x0 || texelX >= x1 || texelY < y0 || texelY >= y1) continue;
                int bit = -1;
                for (unsigned by = 0; by < 4; ++by) {
                    for (unsigned bx = 0; bx < 4; ++bx) {
                        if (unsigned((float(gx)+(float(bx)+.5f)*.25f)*float(rw)/float(gw)) == texelX &&
                            unsigned((float(gy)+(float(by)+.5f)*.25f)*float(rh)/float(gh)) == texelY) bit = int(by*4+bx);
                    }
                }
                if (bit < 0) continue;
                const bool primary = (last.mask >> bit) & 1u;
                const unsigned i = y*windowW+x;
                const float mx = float(primary ? cells[last.index].mx : last.x)/16.f*workPerRender;
                const float my = float(primary ? cells[last.index].my : last.y)/16.f*workPerRender;
                exact = exact && std::abs(halfMotion(mv,i)-mx) < .01f && std::abs(halfMotion(mv,i,1)-my) < .01f &&
                        std::abs(depthPixel(z,i)-depthFor(float(primary ? cells[last.index].z : last.depth))) < 1e-6f;
                ++(primary ? front : behind);
            }
        }
        std::printf("aux-vga55: slot %zu at cell %u,%u near=%u far=%u exact=%d\n",sparse.size(),gx,gy,front,behind,int(exact));
    }
    check("aux-vga55: slot 32768 of a full map is read inside the box",exact && front >= 12 && behind >= 12);

    static constexpr float tone[2][3] = {{175.f,171.f,163.f},{58.f,96.f,150.f}};
    const float step = 2.f*workPerRender;

    // Two surfaces in contact, 6.4% apart in depth, meet at working column
    // 240. The left one carries a ramp down its rows, -2, 0 and 2 render
    // pixels in rows 14 to 16, and the right one moves 3 pixels. The ramp runs
    // along the boundary and says nothing about the step across it.
    // In the second form the ramp runs along the rows instead, a pixel a cell
    // up to the boundary, where the right surface moves 4 pixels: four of
    // the ramp's steps, and no step of it.
    struct Contact {
        unsigned blended = 0, crossed = 0;
        // How far a motion lies outside what its own side holds, the motion
        // of the pixel left of the boundary in row 15, and the furthest the
        // left surface is from its ramp and from its cells' own motion.
        float outside = 0.f, edge = 0.f, offRamp = 0.f, offCell = 0.f;
    };
    const auto contact = [&](const char* name, bool cut, bool towards = false) -> std::optional<Contact> {
        now.assign(w*h,pack(tone[0]));
        for (unsigned y = 0; y < boxH; ++y)
            for (unsigned x = 240; x < windowW; ++x) now[y*w+x] = pack(tone[1]);
        prior = now;
        cells.assign(gw*gh,AuxCell{0,0,24576});
        sparse.clear();
        for (unsigned gy = 0; gy < gh; ++gy) {
            for (unsigned gx = 0; gx < gw; ++gx) {
                if (gx >= 30) cells[gy*gw+gx] = {0,int16_t(towards ? 64 : 48),23000};
                else if (towards) cells[gy*gw+gx] = {0,int16_t(16*(int(gx)-29)),24576};
                else if (gy == 14 || gy == 16) cells[gy*gw+gx] = {0,int16_t(gy == 14 ? -32 : 32),24576};
            }
        }
        for (unsigned i = 0; i < (cut ? 64u : 1u); ++i) pad(200*gw+i);
        if (!fuse(Wire::Vga55,cut ? aux::FLAG_SPARSE_TRUNCATED : 0u,uint16_t(cut ? 17 : 0),{0.f,0.f})) return std::nullopt;
        Contact result;
        for (unsigned y = 102; y < 146; ++y) {
            for (unsigned x = 236; x < 244; ++x) {
                const unsigned i = y*windowW+x;
                const bool left = x < 240;
                const float depth = depthPixel(z,i), my = halfMotion(mv,i,1);
                if (std::abs(depth-depthFor(left ? 24576.f : 23000.f)) > 1e-6f)
                    ++(std::abs(depth-depthFor(left ? 23000.f : 24576.f)) > 1e-6f ? result.blended : result.crossed);
                result.outside = std::max(result.outside,left ? std::abs(my)-step :
                                                                std::abs(my-(towards ? 2.f : 1.5f)*step));
            }
        }
        result.edge = halfMotion(mv,124*windowW+239,1);
        for (unsigned i = 116; i < 132; ++i) {
            // Down the rows at column 200, or along row 124 between the centres of cells 24 and 26.
            const float my = halfMotion(mv,towards ? 124*windowW+i+80 : i*windowW+200,1);
            const float line = towards ? .5f*step*((float(i+80)+.5f)/8.f-29.5f) : step*((float(i)+.5f)/8.f-15.5f);
            const float own = towards ? .5f*step*(float((i+80)/8)-29.f) : step*(float(i/8)-15.f);
            result.offRamp = std::max(result.offRamp,std::abs(my-line));
            result.offCell = std::max(result.offCell,std::abs(my-own));
        }
        std::printf("aux-vga55: %-18s VGA5.5 blended=%u crossed=%u outside=%.3f edge=%.3f off ramp=%.3f cell=%.3f\n",
                    name,result.blended,result.crossed,result.outside,result.edge,result.offRamp,result.offCell);
        return result;
    };
    const auto touching = contact("contact",false), touchingCut = contact("contact-floor",true);
    const auto running = contact("contact-towards",false,true);
    check("aux-vga55: a ramp along a contact edge blends nothing across it",
          touching && touching->blended == 0 && touching->crossed == 0 && touching->outside < .01f &&
          std::abs(touching->edge) < .01f);
    check("aux-vga55: the ramp beside a contact edge is still interpolated",touching && touching->offRamp < .05f);
    check("aux-vga55: a truncated map blends nothing across a contact edge and no ramp",
          touchingCut && touchingCut->blended == 0 && touchingCut->crossed == 0 && touchingCut->outside < .01f &&
          std::abs(touchingCut->edge) < .01f && touchingCut->offCell < .01f);
    check("aux-vga55: a ramp running up to a contact edge does not carry over four of its steps",
          running && running->blended == 0 && running->crossed == 0 && running->outside < .01f &&
          std::abs(running->edge) < .01f && running->offRamp < .05f);

    // The same ramp on one surface, and four cells of row 15 whose lower
    // three quarters lie 2 render pixels behind: rank 16. A map of 32768
    // cells of rank 64 leaves them out and states a floor of 17. Their far
    // texels then move with their own cell, 2 pixels from where they belong,
    // and not with the ramp through it.
    // across is the far layer's motion to the side, in sixteenths of a pixel.
    const auto behindRamp = [&](const char* name, bool cut, int16_t rise = 32, int16_t across = 0) -> std::optional<float> {
        now.assign(w*h,pack(tone[0]));
        prior = now;
        cells.assign(gw*gh,AuxCell{0,0,24576});
        sparse.clear();
        for (unsigned gx = 0; gx < gw; ++gx) {
            cells[14*gw+gx] = {0,int16_t(-rise),24576};
            cells[16*gw+gx] = {0,rise,24576};
        }
        if (cut) for (unsigned i = 0; i < aux::maxSparse; ++i) pad(100*gw+i);
        else for (unsigned gx = 24; gx < 28; ++gx) sparse.push_back({15*gw+gx,across,-32,8192,0x000f});
        if (!fuse(Wire::Vga55,cut ? aux::FLAG_SPARSE_TRUNCATED : 0u,uint16_t(cut ? 17 : 0),{0.f,0.f})) return std::nullopt;
        // Render pixels from the far layer's motion, over its texels.
        const auto off = [&](unsigned i) {
            return std::hypot(halfMotion(mv,i)/workPerRender-float(across)/16.f,halfMotion(mv,i,1)/workPerRender+2.f);
        };
        float worst = 0.f;
        for (unsigned y = 122; y < 128; ++y)
            for (unsigned x = 194; x < 220; ++x) worst = std::max(worst,off(y*windowW+x));
        std::printf("aux-vga55: %-18s VGA5.5 sparse=%zu far texels off=%.3f at 202,127=%.3f\n",name,sparse.size(),worst,
                    off(127*windowW+202));
        return worst;
    };
    const auto labelled = behindRamp("ramp-far",false), left = behindRamp("ramp-far-floor",true);
    check("aux-vga55: a far layer under a ramp is exact on a complete map",labelled && *labelled < .01f);
    check("aux-vga55: a dropped far layer under a ramp moves no further than its rank",
          left && *left <= 2.f+.001f && *left < std::sqrt(17.f)/2.f);
    // The same far layer 7/16 of a pixel to the side as well. 4 * (2^2 +
    // (7/16)^2) is 16.8: rank 16 still, and 2.047 pixels from the cell's own
    // motion. A floor of 17 bounds a dropped cell by sqrt(64 * 17 - 1) / 16.
    const auto slanted = behindRamp("ramp-far-q4",false,32,7), slantedLeft = behindRamp("ramp-far-q4-floor",true,32,7);
    check("aux-vga55: a dropped far layer a fraction of a pixel aside stays inside the exact bound of its rank",
          slanted && *slanted < .01f && slantedLeft && *slantedLeft > 2.04f &&
          *slantedLeft <= std::sqrt(64.f*17.f-1.f)/16.f && std::sqrt(64.f*17.f-1.f)/16.f < std::sqrt(17.f)/2.f);
    // Rows a quarter of a render pixel apart are no ramp. They agree within
    // the interior tolerance and are blended on every map, as in VGA5.4, and
    // the dropped texels follow the blend. That is the one thing a truncated
    // map adds to the rank: the spread of four cells that agree.
    const auto level = behindRamp("level-far-floor",true,4);
    check("aux-vga55: a dropped far layer between cells that agree moves no further than rank and spread",
          level && *level <= 2.f+.25f+.001f);

    // The first column and the first row. Jitter of 0.4 puts their pixel
    // centres before the centre of texel 0, which is then the only texel
    // around them. The picture there has the colour of the far layer.
    now.assign(w*h,pack(tone[1]));
    for (unsigned i = 160; i < 320; ++i)
        for (unsigned j = 1; j < 3; ++j) now[i*w+j] = now[j*w+i] = pack(tone[0]);
    prior = now;
    cells.assign(gw*gh,AuxCell{64,0,8192});
    sparse.clear();
    for (unsigned g = 20; g < 40; ++g) {
        cells[g] = {0,0,24000};
        sparse.push_back({g,64,0,8192,0x000f});
    }
    for (unsigned g = 20; g < 40; ++g) {
        cells[g*gw] = {0,0,24000};
        sparse.push_back({g*gw,64,0,8192,0x1111});
    }
    unsigned borderWrong = 0, borderNear = 0, borderFar = 0;
    const bool bordered = fuse(Wire::Vga55,0u,0,{.4f,.4f});
    if (bordered) {
        const auto layer = [&](unsigned x, unsigned y, bool primary) {
            const unsigned i = y*windowW+x;
            return std::abs(halfMotion(mv,i)-(primary ? 0.f : 2.f*step)) < .01f && std::abs(halfMotion(mv,i,1)) < .01f &&
                   std::abs(depthPixel(z,i)-depthFor(primary ? 24000.f : 8192.f)) < 1e-6f;
        };
        for (unsigned i = 168; i < 312; ++i) {
            borderWrong += !layer(0,i,true) + !layer(i,0,true);
            borderNear += layer(1,i,true) + layer(i,1,true);
            borderFar += layer(4,i,false) + layer(i,4,false);
        }
        std::printf("aux-vga55: border             VGA5.5 first column and row wrong=%u/288 near=%u far=%u\n",
                    borderWrong,borderNear,borderFar);
    }
    check("aux-vga55: the first column and row keep the layer of texel 0",
          bordered && borderWrong == 0 && borderNear == 288 && borderFar == 288);

    // VGA5.6. The exporter states for each mixed cell how the linear colours of
    // its two layers lie, before blur and the upscaler. Each frame is sent as
    // VGA5.5, which states nothing, and as VGA5.6.
    const auto both = [&](const char* name, const Scene& view, unsigned drop = 0, uint16_t floor = 0) {
        const auto before = run(name,view,Wire::Vga55,drop,floor);
        return std::pair{before,run(name,view,Wire::Vga56,drop,floor)};
    };
    // after is at least percent less than before.
    const auto fewer = [](unsigned after, unsigned before, unsigned percent) {
        return after*100u <= before*(100u-percent);
    };
    // Nine cells in ten carry this hint.
    const auto mostly = [](const Tally& tally, unsigned hint) { return tally.hints[hint]*10u >= tally.sparse*9u; };
    Scene view;
    view.jitter = {0.3f,-0.2f};

    // A frame whose hints are all zero is the VGA5.5 frame, bit for bit.
    const auto stated = both("hint-concrete",view);
    const Output statedOutput{mv,z};
    mute = true;
    const auto unstated = run("hint-none",view,Wire::Vga56);
    mute = false;
    check("aux-vga56: a frame that states nothing is fused as VGA5.5",
          unstated && plain && unstated->hints[0] == 0 && unstated->bandWrong == plain->bandWrong &&
          Output{mv,z}.same(plainOutput) && !statedOutput.same(plainOutput));
    // Skin over concrete: the forearm is the darker layer by more than a stop.
    check("aux-vga56: a darker forearm over plain concrete loses no layer to its hints",
          stated.first && stated.second && mostly(*stated.second,1) && stated.second->limbWrong == 0 &&
          stated.second->groundWrong <= stated.first->groundWrong && stated.second->bandWrong <= stated.first->bandWrong &&
          stated.second->saved*100u >= stated.first->saved*95u);
    view.blur = 6.f;
    const auto statedBlur = both("hint-concrete-blur",view);
    view.blur = 0.f;
    check("aux-vga56: nor under motion blur",
          statedBlur.first && statedBlur.second && statedBlur.second->limbWrong == 0 &&
          statedBlur.second->groundWrong <= statedBlur.first->groundWrong &&
          statedBlur.second->bandWrong <= statedBlur.first->bandWrong);

    // Asphalt: grain of 110 levels from one displayed pixel to the next under
    // a dark sleeve. A dark grain beside the sleeve is nearer in colour to
    // the sleeve's texel than to a bright grain at its own texel's centre,
    // and VGA5.5 gives it to the sleeve. The cell states that the sleeve is
    // darker than all of the ground, and the ground's own texels in the cell
    // show how dark the ground gets.
    view.grain = 110.f;
    view.skinTone[0] = 50.f; view.skinTone[1] = 40.f; view.skinTone[2] = 35.f;
    const auto asphalt = both("hint-asphalt",view);
    view.blur = 6.f;
    const auto asphaltBlur = both("hint-asphalt-blur",view);
    view.blur = 0.f;
    view.radiusElbow = 3.f; view.radiusWrist = 2.f;
    const auto asphaltFinger = both("hint-asphalt-finger",view);
    view.radiusElbow = 9.5f; view.radiusWrist = 6.f;
    check("aux-vga56: a darker sleeve over asphalt takes fewer of the ground's dark grains",
          asphalt.first && asphalt.second && mostly(*asphalt.second,1) && asphalt.second->limbWrong == 0 &&
          asphalt.second->groundWrong <= asphalt.first->groundWrong &&
          fewer(asphalt.second->made,asphalt.first->made,25) && fewer(asphalt.second->bandWrong,asphalt.first->bandWrong,12) &&
          asphalt.second->saved*100u >= asphalt.first->saved*90u);
    check("aux-vga56: nor a blurred sleeve, nor a finger",
          asphaltBlur.first && asphaltBlur.second && asphaltFinger.first && asphaltFinger.second &&
          asphaltBlur.second->limbWrong == 0 && asphaltFinger.second->limbWrong == 0 &&
          asphaltBlur.second->groundWrong <= asphaltBlur.first->groundWrong &&
          fewer(asphaltBlur.second->bandWrong,asphaltBlur.first->bandWrong,8) &&
          fewer(asphaltFinger.second->made,asphaltFinger.first->made,25) &&
          fewer(asphaltFinger.second->bandWrong,asphaltFinger.first->bandWrong,12));
    // A pale sleeve over dark asphalt: the forearm is the brighter layer.
    view.tone = 80.f; view.grain = 70.f;
    view.skinTone[0] = 235.f; view.skinTone[1] = 225.f; view.skinTone[2] = 215.f;
    const auto pale = both("hint-pale",view);
    check("aux-vga56: a brighter sleeve over dark asphalt takes fewer of its bright grains",
          pale.first && pale.second && mostly(*pale.second,2) && pale.second->limbWrong == 0 &&
          pale.second->groundWrong <= pale.first->groundWrong && fewer(pale.second->made,pale.first->made,15) &&
          fewer(pale.second->bandWrong,pale.first->bandWrong,8));

    // A sleeve of the ground's own texture. Colour does not tell the layers
    // apart, and the cells say so. With a grain of 60 levels a pixel is often
    // nearer to the other layer's texel by chance. With the plain grain of
    // 12 the texture's continuity is evidence, and it is kept.
    view = Scene{};
    view.jitter = {0.3f,-0.2f};
    view.camouflage = true;
    const auto camouflaged = both("hint-camouflage",view);
    view.grain = 60.f;
    const auto grained = both("hint-camo-grain",view);
    view.grain = 12.f;
    check("aux-vga56: a grained sleeve of the ground's texture loses fewer pixels to chance",
          grained.first && grained.second && grained.second->hints[3]*10u >= grained.second->sparse*8u &&
          grained.second->limbWrong <= grained.first->limbWrong && grained.second->groundWrong <= grained.first->groundWrong &&
          fewer(grained.second->made,grained.first->made,8) && fewer(grained.second->bandWrong,grained.first->bandWrong,5));
    check("aux-vga56: and a smooth one keeps what its texture tells",
          camouflaged.first && camouflaged.second && camouflaged.second->hints[3]*10u >= camouflaged.second->sparse*8u &&
          camouflaged.second->bandWrong*100u <= camouflaged.first->bandWrong*102u &&
          camouflaged.second->saved*100u >= camouflaged.first->saved*90u);
    // The previous picture shows that sleeve under another light, so no warp
    // matches on it, and a truncated map without a floor leaves the whole
    // frame to the vote. There the mask alone tells the cell's layers apart.
    view.priorShade = .6f;
    const auto voted = both("hint-camo-vote",view,1,aux::sparseFloorUnbounded);
    view.priorShade = 1.f;
    view.camouflage = false;
    check("aux-vga56: a vote with no warp keeps the mask's layer where colour tells nothing",
          voted.first && voted.second && voted.second->limbWrong <= voted.first->limbWrong &&
          voted.second->groundWrong <= voted.first->groundWrong && voted.second->bandWrong <= voted.first->bandWrong &&
          voted.second->limbWrong+voted.second->bandWrong < voted.first->limbWrong+voted.first->bandWrong);
    // A net sleeve is darker than the ground even in its holes, and as
    // contrasty inside as against it. Its cells have no texel of the sleeve
    // that is not beside the ground, and the hint must not cost it its rim.
    view.netted = true;
    const auto netted = both("hint-net",view);
    view.netted = false;
    check("aux-vga56: a patterned sleeve keeps its silhouette with hints",
          netted.first && netted.second && netted.second->limbWrong <= netted.first->limbWrong &&
          netted.second->groundWrong <= netted.first->groundWrong &&
          netted.second->bandWrong*100u <= netted.first->bandWrong*105u);

    // A map of 32768 cells with hints is as large as a frame gets, and the
    // scene's own cells are fused as without the padding.
    const auto statedFull = run("hint-full-map",view,Wire::Vga56,0,0,aux::maxSparse);
    check("aux-vga56: a complete map of 32768 cells carries its hints",
          statedFull && stated.second && statedFull->sparse == aux::maxSparse &&
          statedFull->bandWrong == stated.second->bandWrong && statedFull->made == stated.second->made &&
          Output{mv,z}.same(statedOutput,64,64,windowW-64,windowH-64));
    // What a VGA5.6 exporter sends of a larger map: 16384 cells, the floor of
    // the rest, and the hints of those it kept.
    view.bushMin = {40.f,40.f};
    view.bushMax = {110.f,100.f};
    const auto kept = run("hint-leaves-16384",view,Wire::Vga56,17,17,16384);
    check("aux-vga56: a truncated map of 16384 cells keeps the forearm's layers and its hints",
          kept && bounded && kept->sparse == 16384 && kept->dropped == bounded->dropped && kept->kept == 0 &&
          kept->limbWrong == 0 && kept->groundWrong <= bounded->groundWrong && kept->bandWrong <= bounded->bandWrong &&
          kept->made <= bounded->made && kept->saved*100u >= bounded->saved*95u &&
          !within(kept->steps,kept->limb,10) && kept->bushOff < std::sqrt(17.f)/2.f);
}
