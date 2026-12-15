// SPDX-License-Identifier: GPL-3.0-or-later
// Included by RepairFgTests.cpp. VGA5.7: a fast camera orbit as the exporter
// and DLSS-G see it. A limb that stays on screen, a beam in front of a far
// wall with a window grid, and every layer translating at its own speed. The
// cells are what mvexport.comp derives from the scene, so the fused pair that
// DLSS-G receives can be compared with the scene, and each generated picture
// with the two real pictures moved to its instant. A probe, not a test: it
// needs the NGX runtime, prints what it measures and asserts nothing.
//   veyra_repair_fg_tests aux-spin-v51-beam150-limb6 <picture folder> <runtime folder>

namespace spin57 {
constexpr int W = 1920, H = 1080;          // source, and the exporter's render size
constexpr unsigned GW = 480, GH = 270;     // 4 x 4 render texels to a cell
enum Layer : int { Back, Beam, Limb };
constexpr uint16_t depthOf[3] = {100, 1000, 1835};

struct Scene {
    // Source pixels per frame to the right. Multiples of 3 keep every third of
    // a frame on a whole displayed pixel.
    int speed[3] = {48, 96, 0};
    bool limb = true, beam = true;

    static double lattice(int x, int y, unsigned seed) {
        uint32_t v = uint32_t(x)*0x9e3779b9u + uint32_t(y)*0x85ebca6bu + seed*0xc2b2ae35u;
        v ^= v >> 16; v *= 0x7feb352du; v ^= v >> 15;
        return double(v % 1024u)/1023.0;
    }
    static double noise(double x, double y, double scale, unsigned seed) {
        const double fx = std::floor(x/scale), fy = std::floor(y/scale);
        const double tx = x/scale-fx, ty = y/scale-fy;
        const int ix = int(fx), iy = int(fy);
        const double a = lattice(ix,iy,seed)*(1-tx)+lattice(ix+1,iy,seed)*tx;
        const double b = lattice(ix,iy+1,seed)*(1-tx)+lattice(ix+1,iy+1,seed)*tx;
        return a*(1-ty)+b*ty;
    }
    // The layer over source point (x, y) when every layer has moved by its
    // speed times time.
    Layer at(double x, double y, double time) const {
        if (limb) {
            const double lx = x-speed[Limb]*time;
            if (y >= 400.0 && std::abs(lx-(930.0+0.15*(y-700.0))) < 30.0) return Limb;
        }
        if (beam) {
            const double bx = x-speed[Beam]*time;
            if (std::abs(y-(330.0+90.0*std::sin(bx*0.004))) < 12.0) return Beam;
        }
        return Back;
    }
    void colour(Layer layer, double x, double y, double time, double rgb[3]) const {
        const double lx = x-speed[layer]*time;
        if (layer == Limb) {
            const double shade = 0.86+0.14*std::sin((lx-900.0)*0.05)+0.03*(noise(lx,y,3.0,11u)-0.5);
            rgb[0] = 214*shade; rgb[1] = 170*shade; rgb[2] = 140*shade;
        } else if (layer == Beam) {
            const double v = 150+24*(noise(lx,y,5.0,12u)-0.5);
            rgb[0] = v; rgb[1] = v-4; rgb[2] = v-12;
        } else if (y < 520.0) {
            // Dark panes behind white mullions.
            const double u = lx-std::floor(lx/44.0)*44.0, w = y-std::floor(y/34.0)*34.0;
            const bool mullion = u < 3.0 || w < 3.0;
            const double v = mullion ? 228.0 : 34.0+16.0*noise(lx,y,9.0,13u);
            rgb[0] = v; rgb[1] = v; rgb[2] = mullion ? v-8 : v+6;
        } else {
            const double v = 70+60*noise(lx,y,7.0,14u)+30*(noise(lx,y,2.0,15u)-0.5);
            rgb[0] = v+40; rgb[1] = v+6; rgb[2] = v-18;
        }
    }
};

inline unsigned hint(const double lo[2][4], const double hi[2][4]) {
    constexpr double offset = 1.0/256.0, halfStop = 1.41421356, eighthStop = 1.09050773;
    if (lo[1][3]+offset >= halfStop*(hi[0][3]+offset)) return 1;
    if (lo[0][3]+offset >= halfStop*(hi[1][3]+offset)) return 2;
    for (unsigned c = 0; c < 4; ++c)
        if (lo[1][c]+offset >= eighthStop*(hi[0][c]+offset) || lo[0][c]+offset >= eighthStop*(hi[1][c]+offset)) return 0;
    return 3;
}

// mvexport.comp over the scene at a time: the closest and the farthest texel
// of each cell and the mask from their midpoint. A cell is mixed by the rule
// the caller gives and, since VGA5.7, when the mask's two sides leave 8% of
// depth empty between them.
template<class Mixed>
inline void exportCells(const Scene& scene, double time, std::vector<veyra::testing::AuxCell>& cells,
                        std::vector<veyra::pipeline::aux::SparseBgCell>& sparse, const Mixed& mixed) {
    cells.resize(GW*GH);
    sparse.clear();
    for (unsigned gy = 0; gy < GH; ++gy) {
        for (unsigned gx = 0; gx < GW; ++gx) {
            Layer layers[16];
            Layer best = Back, back = Limb;
            for (unsigned b = 0; b < 16; ++b) {
                layers[b] = scene.at(gx*4+b%4+0.5,gy*4+b/4+0.5,time);
                best = std::max(best,layers[b]);
                back = std::min(back,layers[b]);
            }
            const unsigned index = gy*GW+gx;
            cells[index] = {int16_t(-16*scene.speed[best]),0,depthOf[best]};
            if (best == back) continue;
            const double bestD = depthOf[best]/65535.0, farD = depthOf[back]/65535.0;
            const double span = scene.speed[best]-scene.speed[back];
            if (!mixed(bestD,farD,span*span)) continue;
            const double midpoint = 0.5*(bestD+farD);
            unsigned mask = 0;
            double nearEdge = bestD, farEdge = farD;
            double lo[2][4], hi[2][4];
            for (unsigned side = 0; side < 2; ++side)
                for (unsigned c = 0; c < 4; ++c) { lo[side][c] = 3e38; hi[side][c] = 0; }
            for (unsigned b = 0; b < 16; ++b) {
                const double d = depthOf[layers[b]]/65535.0;
                const bool front = d >= midpoint;
                if (front) mask |= 1u << b;
                if (front) nearEdge = std::min(nearEdge,d);
                else farEdge = std::max(farEdge,d);
                double rgb[3], linear[4];
                scene.colour(layers[b],gx*4+b%4+0.5,gy*4+b/4+0.5,time,rgb);
                for (unsigned c = 0; c < 3; ++c) linear[c] = std::pow(std::clamp(rgb[c],0.0,255.0)/255.0,2.2);
                linear[3] = 0.2126*linear[0]+0.7152*linear[1]+0.0722*linear[2];
                for (unsigned c = 0; c < 4; ++c) {
                    lo[!front][c] = std::min(lo[!front][c],linear[c]);
                    hi[!front][c] = std::max(hi[!front][c],linear[c]);
                }
            }
            if (mask == 0xffffu || nearEdge-farEdge <= std::max(bestD*0.08,0.0005)) continue;
            sparse.push_back({index | (hint(lo,hi) << veyra::pipeline::aux::sparseHintShift),
                              int16_t(-16*scene.speed[back]),0,depthOf[back],uint16_t(mask)});
        }
    }
}

inline float halfToFloat(uint16_t h) {
    const uint32_t sign = uint32_t(h & 0x8000u) << 16, exponent = (h >> 10) & 31u, mantissa = h & 1023u;
    uint32_t bits;
    if (exponent == 0) {
        if (!mantissa) bits = sign;
        else {
            int e = -1;
            uint32_t m = mantissa;
            do { ++e; m <<= 1; } while (!(m & 1024u));
            bits = sign | uint32_t(127-15-e) << 23 | (m & 1023u) << 13;
        }
    } else if (exponent == 31) bits = sign | 0x7f800000u | mantissa << 13;
    else bits = sign | (exponent+112u) << 23 | mantissa << 13;
    float value;
    std::memcpy(&value,&bits,4);
    return value;
}
} // namespace spin57

// aux-spin[-v<back>][-beam<speed>][-limb<speed>][-floor<rank>][-phase<frames>][-nolimb][-nobeam][-nosky]
static int auxSpinCases(int argc, wchar_t** argv) {
    using namespace veyra;
    using namespace spin57;
    const std::wstring modeWide = argc > 1 ? argv[1] : L"aux-spin";
    const std::string mode(modeWide.begin(),modeWide.end());
    const auto number = [&](const char* key, int fallback) {
        const auto at = mode.find(key);
        return at == std::string::npos ? fallback : std::atoi(mode.c_str()+at+std::strlen(key));
    };
    Scene scene;
    scene.speed[Back] = number("-v",48);
    scene.speed[Beam] = number("-beam",scene.speed[Back]*2);
    scene.speed[Limb] = number("-limb",0);
    scene.limb = mode.find("-nolimb") == std::string::npos;
    scene.beam = mode.find("-nobeam") == std::string::npos;
    const unsigned floorRank = unsigned(number("-floor",0));
    const int phase = number("-phase",0);
    const std::filesystem::path artifacts = argc > 2 ? std::filesystem::path(argv[2]) : std::filesystem::path{};
    if (!artifacts.empty()) std::filesystem::create_directories(artifacts);
    // sink::saveImage leaves a picture of an earlier run in place.
    const auto save = [&](const std::string& name, const sink::RgbaImage& image) {
        std::error_code ignored;
        std::filesystem::remove(artifacts/name,ignored);
        sink::saveImage((artifacts/name).wstring(),image);
    };

    CoInitializeEx(nullptr,COINIT_MULTITHREADED);
    gfx::D3D12DeviceContext ctx;
    gfx::CommandSlotRing ring;
    pipeline::EnhanceGraph graph(ctx,ring);
    Status st = Status::Ok;
    gfx::DeviceContextDesc dd;
    dd.commandSlotCount = 6;
    bool ok = ctx.initialize(dd,st) && ring.initialize(ctx.device(),ctx.directQueue(),ctx.fence(),ctx.fenceEvent(),6,st);
    pipeline::EnhanceGraphDesc gd;
    gd.sourceWidth = W; gd.sourceHeight = H;
    gd.workWidth = 2*W; gd.workHeight = 2*H;
    gd.nrWidth = W; gd.nrHeight = H;
    gd.enableNr = gd.enableNvofStandalone = gd.enableSr = gd.enableFg = true;
    gd.fgMultiplier = 3;
    gd.fgBorderGuard = true;
    gd.srMotion = engine::MotionSource::Zero;
    gd.fgMotion = gd.nrMotion = engine::MotionSource::OpticalFlow;
    gd.runtimeAbsPath = argc > 3 ? std::filesystem::path(argv[3]).wstring() :
        (std::filesystem::path(VEYRA_PROJECT_ROOT)/"runtime_local/nvidia").wstring();
    testing::AuxVga3Fixture wire;
    ok = ok && bool(wire) && SetEnvironmentVariableW(L"VEYRA_AUX_UI_MASK",L"1") &&
         SetEnvironmentVariableW(L"VEYRA_AUX_GUIDANCE",L"1") && SetEnvironmentVariableW(L"VEYRA_AUX_NR",L"1") &&
         SetEnvironmentVariableW(L"VEYRA_AUX_MODE",L"hybrid");
    ok = ok && graph.initialize(gd) && graph.createViews() && graph.acceptsAuxGuidance();
    AVFrame* f = av_frame_alloc();
    f->format = AV_PIX_FMT_RGBA; f->width = W; f->height = H; f->color_range = AVCOL_RANGE_JPEG;
    ok = ok && av_frame_get_buffer(f,32) >= 0;
    if (!ok) { std::cout << "SPIN init failed" << std::endl; return 2; }

    constexpr unsigned stream = 57, frames = 10;
    const auto ui = std::make_unique<pipeline::aux::UiMask>();
    std::vector<testing::AuxCell> cells;
    std::vector<pipeline::aux::SparseBgCell> sparse;
    sink::RgbaImage previous;
    // Displayed pixels: a bad one is further than this from the scene, summed over RGB.
    constexpr int tolerance = 72;
    struct Zone { uint64_t pixels = 0, bad = 0; };
    enum { LimbIn, LimbRim, BackBoth, BackOne, BeamIn, Enter, Exit, Grid, Zones };
    const char* const zoneNames[Zones] = {"limb", "limbRim", "back", "backOneSided", "beam", "enter", "exit",
                                          "gridOneSided"};
    // The bands at the screen edges where the back layer enters and leaves.
    const int edgeBand = 2*std::abs(scene.speed[Back])+16;
    const bool entersLeft = scene.speed[Back] > 0;
    Zone total[Zones]{}, fieldTotal[Zones]{};
    uint64_t fieldZero = 0;
    for (unsigned i = 0; ok && i < frames; ++i) {
        for (int y = 0; y < H; ++y) {
            for (int x = 0; x < W; ++x) {
                double sum[3]{};
                for (unsigned s = 0; s < 4; ++s) {
                    const double sx = x+0.25+0.5*(s%2), sy = y+0.25+0.5*(s/2);
                    double rgb[3];
                    scene.colour(scene.at(sx,sy,i),sx,sy,i,rgb);
                    for (unsigned c = 0; c < 3; ++c) sum[c] += rgb[c]*0.25;
                }
                auto* p = f->data[0]+size_t(y)*f->linesize[0]+x*4;
                for (unsigned c = 0; c < 3; ++c) p[c] = uint8_t(std::clamp(std::lround(sum[c]),0l,255l));
                p[3] = 255;
            }
        }
        // The exporter's first test: 8% apart in depth and 1.5 render pixels in motion.
        exportCells(scene,double(int(i)+phase),cells,sparse,[](double bestD, double farD, double spanSq) {
            return bestD-farD > std::max(bestD*0.08,0.0005) && spanSq > 2.25;
        });
        const unsigned raw = unsigned(sparse.size());
        uint32_t flags = 0;
        if (floorRank) {
            std::erase_if(sparse,[&](const pipeline::aux::SparseBgCell& cell) {
                const auto& front = cells[cell.index & pipeline::aux::sparseIndexMask];
                const int dx = int(front.mx)-int(cell.x), dy = int(front.my)-int(cell.y);
                return unsigned(dx*dx+dy*dy) >> 6 < floorRank;
            });
            flags = pipeline::aux::FLAG_SPARSE_TRUNCATED;
        }
        if (!wire.publishVga56(W,H,GW,GH,stream,i+1,flags,cells,sparse,0,0,uint16_t(floorRank),ui.get())) { ok = false; break; }
        pipeline::EnhanceGraph::FrameOutputs out;
        ok = graph.process(f,i*25.0,i == 0,out,i+1,nullptr,nullptr,false,{},0,false,{},nullptr,nullptr,true,{stream,i+1});
        if (!ok) break;
        sink::RgbaImage real, g;
        if (!readImage(ctx,ring,graph.videoFrameResource(out.videoSlot),real)) { ok = false; break; }
        if (!ring.waitIdle() || !graph.resolveGeneration(out)) { ok = false; break; }
        const int w = int(real.width), h = int(real.height);
        // The layer over displayed pixel (x, y) at a time.
        const auto layerAt = [&](int x, int y, double time) { return scene.at((x+0.5)*0.5,(y+0.5)*0.5,time); };
        const auto inside = [&](int x, int y, double time, Layer layer, int margin) {
            return layerAt(x-margin,y,time) == layer && layerAt(x+margin,y,time) == layer &&
                   layerAt(x,y-margin,time) == layer && layerAt(x,y+margin,time) == layer;
        };

        // The pair DLSS-G received for this frame against the scene.
        if (i >= 2) {
            std::vector<uint8_t> mv, z;
            auto* motion = graph.auxMotionResource();
            auto* depth = graph.auxDepthResource();
            if (!motion || !depth || !readTexture(ctx,ring,motion,graph.diagnosticResourceState(motion),4,mv) ||
                !readTexture(ctx,ring,depth,graph.diagnosticResourceState(depth),4,z)) { ok = false; break; }
            Zone field[Zones]{};
            uint64_t zero = 0;
            sink::RgbaImage map;
            map.width = real.width; map.height = real.height;
            map.pixels.assign(size_t(w)*h*4,255);
            for (int y = 8; y < h-8; ++y) {
                for (int x = 4; x < w-4; ++x) {
                    const size_t at = size_t(y)*w+x;
                    uint16_t half[2];
                    std::memcpy(half,mv.data()+at*4,4);
                    float zf;
                    std::memcpy(&zf,z.data()+at*4,4);
                    const float mx = halfToFloat(half[0]), my = halfToFloat(half[1]);
                    const Layer truth = layerAt(x,y,double(int(i)+phase));
                    // Displayed pixels, current to previous.
                    const float own = std::abs(mx+2.f*scene.speed[truth])+std::abs(my);
                    float other = 1e9f;
                    for (int layer = Back; layer <= Limb; ++layer)
                        if (layer != truth && scene.speed[layer] != scene.speed[truth])
                            other = std::min(other,std::abs(mx+2.f*scene.speed[layer])+std::abs(my));
                    const bool wrong = own > 3.f && other < own;
                    const bool still = mx == 0.f && my == 0.f && scene.speed[truth] != 0;
                    zero += still;
                    const bool deep = inside(x,y,double(int(i)+phase),truth,6);
                    const bool left = x < edgeBand, right = x >= w-edgeBand;
                    const int zone = left || right ? (left == entersLeft ? Enter : Exit) :
                                     truth == Limb ? (deep ? LimbIn : LimbRim) : truth == Beam ? BeamIn :
                                     deep ? BackBoth : BackOne;
                    ++field[zone].pixels;
                    field[zone].bad += wrong || still;
                    auto* p = map.pixels.data()+at*4;
                    p[0] = uint8_t(std::clamp(128.f+mx*0.5f,0.f,255.f));
                    p[1] = wrong ? 255 : still ? 128 : 0;
                    p[2] = uint8_t(std::clamp(zf*255.f,0.f,255.f));
                }
            }
            std::cout << "SPIN_FIELD frame=" << i << " sparse=" << sparse.size() << "/" << raw << " stillPixels=" << zero;
            for (int zone = 0; zone < Grid; ++zone) {
                std::cout << " " << zoneNames[zone] << "=" << field[zone].bad << "/" << field[zone].pixels;
                fieldTotal[zone].pixels += field[zone].pixels;
                fieldTotal[zone].bad += field[zone].bad;
            }
            std::cout << std::endl;
            fieldZero += zero;
            if (i == 8 && !artifacts.empty()) save("field.png",map);
        }

        for (uint32_t j = 0; j < out.batch.count; ++j) {
            const auto& item = out.batch.frames[j];
            if (item.kind != pipeline::FrameKind::Generated) continue;
            if (!readImage(ctx,ring,graph.generatedFrameResource(item.lease->slot),g)) { ok = false; break; }
            const double t = double(item.subframe)/gd.fgMultiplier, time = double(i)-1.0+t;
            Zone zones[Zones]{};
            sink::RgbaImage error;
            if (i == 8 && !artifacts.empty()) {
                error.width = g.width; error.height = g.height;
                error.pixels.assign(g.pixels.size(),255);
            }
            for (int y = 8; y < h-8; ++y) {
                for (int x = 4; x < w-4; ++x) {
                    const Layer layer = layerAt(x,y,time);
                    const int v = 2*scene.speed[layer];
                    const int xc = x+int(std::lround((1.0-t)*v)), xp = x-int(std::lround(t*v));
                    const bool inCurrent = xc >= 0 && xc < w && layerAt(xc,y,double(i)) == layer;
                    const bool inPrevious = xp >= 0 && xp < w && layerAt(xp,y,double(i)-1.0) == layer;
                    if (!inCurrent && !inPrevious) continue;
                    const auto* expected = inCurrent ? real.pixels.data()+(size_t(y)*w+xc)*4 :
                                                       previous.pixels.data()+(size_t(y)*w+xp)*4;
                    const auto* actual = g.pixels.data()+(size_t(y)*w+x)*4;
                    const int delta = std::abs(int(actual[0])-expected[0])+std::abs(int(actual[1])-expected[1])+
                                      std::abs(int(actual[2])-expected[2]);
                    const bool bad = delta > tolerance;
                    const bool deep = inside(x,y,time,layer,6);
                    const bool both = inCurrent && inPrevious;
                    const bool left = x < edgeBand, right = x >= w-edgeBand;
                    const int zone = left || right ? (left == entersLeft ? Enter : Exit) :
                                     layer == Limb ? (deep ? LimbIn : LimbRim) : layer == Beam ? BeamIn :
                                     both && deep ? BackBoth : y < 2*520 ? Grid : BackOne;
                    ++zones[zone].pixels;
                    zones[zone].bad += bad;
                    if (!error.pixels.empty()) {
                        auto* p = error.pixels.data()+(size_t(y)*w+x)*4;
                        p[0] = uint8_t(std::min(delta,255));
                        p[1] = bad ? 255 : 0;
                        p[2] = uint8_t(60*zone);
                    }
                }
            }
            std::cout << "SPIN_PICTURE frame=" << i << " t=" << item.subframe << "/" << gd.fgMultiplier
                      << " valid=" << (item.validity == pipeline::GenerationValidity::Valid);
            for (int zone = 0; zone < Zones; ++zone) {
                std::cout << " " << zoneNames[zone] << "=" << zones[zone].bad << "/" << zones[zone].pixels;
                if (i >= 3) { total[zone].pixels += zones[zone].pixels; total[zone].bad += zones[zone].bad; }
            }
            std::cout << std::endl;
            if (i == 8 && !artifacts.empty()) {
                const auto name = std::to_string(item.subframe);
                save("generated-"+name+".png",g);
                save("error-"+name+".png",error);
                save("previous.png",previous);
                save("current.png",real);
            }
        }
        previous = std::move(real);
    }
    const auto metrics = graph.metrics();
    std::cout << "SPIN_RESULT mode=" << mode << " ok=" << ok << " back=" << scene.speed[Back] << " beam=" << scene.speed[Beam]
              << " limb=" << scene.speed[Limb] << " floor=" << floorRank << " phase=" << phase
              << " auxPairs=" << metrics.nvofSkippedAux << " nvofPairs=" << metrics.nvofExecuteCount;
    std::cout << " | picture per mille";
    for (int zone = 0; zone < Zones; ++zone)
        std::cout << " " << zoneNames[zone] << "=" << (total[zone].pixels ? 1000.0*total[zone].bad/total[zone].pixels : -1.0);
    std::cout << " | field per mille";
    for (int zone = 0; zone < Grid; ++zone)
        std::cout << " " << zoneNames[zone] << "=" << (fieldTotal[zone].pixels ? 1000.0*fieldTotal[zone].bad/fieldTotal[zone].pixels : -1.0);
    std::cout << " still=" << fieldZero << std::endl;
    ring.drainQueue();
    graph.shutdown();
    av_frame_free(&f);
    ring.shutdown();
    ctx.shutdown();
    CoUninitialize();
    return ok ? 0 : 1;
}
