#include "veyra/pipeline/AuxGuidance.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <limits>
#include <numbers>
#include <random>
#include <vector>

namespace {

namespace aux = veyra::pipeline::aux;
using Vec3 = std::array<double, 3>;
using Mat3 = std::array<Vec3, 3>;

constexpr unsigned width = 3840, height = 2160, gridW = 320, gridH = 180;
constexpr float fgNear = 0.1f, fgFar = 1000.0f;

int checks = 0, failures = 0;

void check(const char* name, bool result) {
    ++checks;
    failures += !result;
    std::printf("  [%s] %s\n",result ? "PASS" : "FAIL",name);
}

struct Cell {
    int16_t x, y;
    uint16_t z;
};
static_assert(sizeof(Cell) == 6);

struct Motion {
    Mat3 rotation;
    Vec3 translation;
};

// Ground truth uses independent Euler rotations (Rz * Ry * Rx).
Motion pose(double yaw, double pitch, double roll, Vec3 translation = {}) {
    const double cy = std::cos(yaw), sy = std::sin(yaw);
    const double cp = std::cos(pitch), sp = std::sin(pitch);
    const double cr = std::cos(roll), sr = std::sin(roll);
    const Mat3 rotation{{
        {cr*cy, cr*sy*sp - sr*cp, cr*sy*cp + sr*sp},
        {sr*cy, sr*sy*sp + cr*cp, sr*sy*cp - cr*sp},
        {-sy, cy*sp, cy*cp}}};
    return {rotation, translation};
}

struct Fixture {
    aux::Entry entry{{'V','G','M','2'}, 1, 2, 1, 1000, 1984, 1116, width, height,
                     gridW, gridH, 0.05f, 0.8858f, 1000, 0, gridW*gridH*6, 0};
    double projY = 1.0/std::tan(double(entry.fovY)*0.5);
    double projX = projY*height/width;
    std::vector<Cell> cells = std::vector<Cell>(gridW*gridH);

    static double ndcX(unsigned x) { return 2.0*(x + 0.5)/gridW - 1.0; }
    static double ndcY(unsigned y) { return 1.0 - 2.0*(y + 0.5)/gridH; }

    std::array<double, 2> projectMv(const Motion& motion, double x, double y, double invZ,
                                    unsigned pixelW, unsigned pixelH) const {
        const Vec3 direction{x/projX, y/projY, 1};
        Vec3 transformed{};
        for (unsigned r = 0; r < 3; ++r) {
            transformed[r] = invZ*motion.translation[r];
            for (unsigned c = 0; c < 3; ++c) transformed[r] += motion.rotation[r][c]*direction[c];
        }
        return {(projX*transformed[0]/transformed[2] - x)*0.5*pixelW,
                (y - projY*transformed[1]/transformed[2])*0.5*pixelH};
    }

    static bool gun(unsigned x, unsigned y) {
        return y >= 78 && y < 82 && x >= 210 && x < 260;
    }
    static bool character(unsigned x, unsigned y) {
        return x >= 86 && x < 234 && y >= 46 && y < 144;
    }
    static bool hud(unsigned x, unsigned y) {
        return y < 23 && (x < 42 || x >= 278);
    }
    static bool wall(unsigned x, unsigned y, unsigned wallWidth) {
        return x < wallWidth && y >= 18;
    }

    void fill(const Motion& motion, bool mixedDepth, bool outliers = false, bool skyOnly = false,
              double noise = 0.0, unsigned wallWidth = 0) {
        std::mt19937 random(643179);
        std::uniform_real_distribution<double> jitter(-noise,noise);
        for (unsigned y = 0; y < gridH; ++y) {
            for (unsigned x = 0; x < gridW; ++x) {
                double invZ = 1.0/(4.0 + (x + y)%11);
                if (mixedDepth) {
                    if (y < 36) invZ = 0.0;
                    else if (y > 130) invZ = 1.0/(1.2 + double(x%23)/30);
                    else if (x > 230) invZ = 1.0/(40.0 + x%23);
                }
                if (skyOnly) invZ = 0;
                const auto mv = projectMv(motion,ndcX(x),ndcY(y),invZ,entry.renderW,entry.renderH);
                const auto q4 = [&](double component) {
                    // Encode the same reserved/saturated values as the Aux producer.
                    return static_cast<int16_t>(std::clamp(std::lround(16*component),-32768L,32767L));
                };
                auto& cell = cells[y*gridW + x];
                cell = {q4(mv[0] + (noise ? jitter(random) : 0.0)),
                        q4(mv[1] + (noise ? jitter(random) : 0.0)),
                        static_cast<uint16_t>(std::lround(invZ*entry.nearM*65535.0))};
                if (wall(x,y,wallWidth)) {
                    const double meters = 0.8 + 0.4*double((x + y)%29)/28.0;
                    cell = {0, 0, static_cast<uint16_t>(std::lround(entry.nearM*65535.0/meters))};
                }
                if (outliers && (character(x,y) || gun(x,y))) {
                    const double meters = 0.6 + 1.4*double((x + y)%23)/22.0;
                    cell = {-7*16, -6*16, static_cast<uint16_t>(std::lround(entry.nearM*65535.0/meters))};
                }
                if (outliers && hud(x,y)) cell = {0, 0, y < 12 ? uint16_t(65535) : uint16_t(0)};
            }
        }
    }

    aux::CameraMotion solve() const {
        return aux::estimateCameraMotion(entry,reinterpret_cast<const uint8_t*>(cells.data()),width,height);
    }
};

struct ClipMatrices {
    float toPrev[4][4], fromPrev[4][4];
};

ClipMatrices matrices(const Fixture& sample, const aux::CameraMotion& motion, bool badProjection = false) {
    const float py = 1.f/std::tan(sample.entry.fovY*0.5f);
    const float px = py/(float(width)/height);
    const float z = fgFar/(fgFar - fgNear);
    const float w = -fgNear*z;
    const float toView[4][4] = {{1/px, 0, 0, 0}, {0, 1/py, 0, 0}, {0, 0, 0, 1/w}, {0, 0, 1, -z/w}};
    const float toClip[4][4] = {{badProjection ? std::numeric_limits<float>::infinity() : px, 0, 0, 0},
                              {0, py, 0, 0}, {0, 0, z, 1}, {0, 0, w, 0}};
    ClipMatrices result;
    aux::composeClipCameraMatrices(toClip,toView,motion,result.toPrev,result.fromPrev);
    return result;
}

std::array<float, 2> ptxCameraMv(float x, float y, float d, const float matrix[4][4]) {
    // EstimatePrev2CurrScatter uses columns 0, 1 and 3 of the row-major
    // matrix. PTX adds the translation row after the multiply and two FMAs.
    const auto transform = [&](unsigned col) {
        return matrix[3][col] + std::fma(d,matrix[2][col],std::fma(y,matrix[1][col],x*matrix[0][col]));
    };
    const float w = transform(3);
    if (!(w > 0)) return {INFINITY, INFINITY};
    return {(x - transform(0)/w)*(-0.5f*width), (y - transform(1)/w)*(0.5f*height)};
}

double inverseError(const float a[4][4], const float b[4][4]) {
    double maxError = 0;
    for (unsigned r = 0; r < 4; ++r) {
        for (unsigned c = 0; c < 4; ++c) {
            double value = 0;
            for (unsigned k = 0; k < 4; ++k) value += double(a[r][k])*b[k][c];
            maxError = std::max(maxError,std::abs(value - (r == c ? 1 : 0)));
        }
    }
    return maxError;
}

bool isIdentity(const float a[4][4]) {
    for (unsigned r = 0; r < 4; ++r)
        for (unsigned c = 0; c < 4; ++c)
            if (a[r][c] != (r == c ? 1.f : 0.f)) return false;
    return true;
}

bool isIdentity(const ClipMatrices& pair) {
    return isIdentity(pair.toPrev) && isIdentity(pair.fromPrev);
}

Motion solvedPose(const aux::CameraMotion& camera) {
    Motion result{};
    for (unsigned r = 0; r < 3; ++r) {
        result.translation[r] = camera.trans[r];
        for (unsigned c = 0; c < 3; ++c) result.rotation[r][c] = camera.rot[r][c];
    }
    return result;
}

struct Reprojection {
    double poseError = 0, ptxError = 0;
    double minGunSeparation = std::numeric_limits<double>::infinity();
};

Reprojection reprojection(const Fixture& sample, const Motion& truth, const aux::CameraMotion& camera,
                          bool outliers = false, unsigned wallWidth = 0,
                          std::vector<double>* poseErrors = nullptr) {
    const auto transform = matrices(sample,camera);
    const auto solved = solvedPose(camera);
    Reprojection result;
    for (unsigned y = 0; y < gridH; ++y) {
        for (unsigned x = 0; x < gridW; ++x) {
            const auto& cell = sample.cells[y*gridW + x];
            const double nx = sample.ndcX(x), ny = sample.ndcY(y);
            const double invZ = cell.z/(65535.0*sample.entry.nearM);
            const double d = std::clamp((fgFar/(double(fgFar) - fgNear))*(1.0 - fgNear*invZ),0.0,1.0);
            const auto ptx = ptxCameraMv(float(nx),float(ny),float(d),transform.toPrev);
            if (outliers && sample.gun(x,y)) {
                const double rawX = cell.x*double(width)/(16*sample.entry.renderW);
                const double rawY = cell.y*double(height)/(16*sample.entry.renderH);
                result.minGunSeparation = std::min(result.minGunSeparation,std::hypot(ptx[0] - rawX,ptx[1] - rawY));
            }
            if ((outliers && (sample.character(x,y) || sample.gun(x,y) || sample.hud(x,y))) ||
                sample.wall(x,y,wallWidth)) continue;
            const auto expected = sample.projectMv(truth,nx,ny,invZ,width,height);
            const auto actual = sample.projectMv(solved,nx,ny,invZ,width,height);
            const double error = std::hypot(actual[0] - expected[0],actual[1] - expected[1]);
            result.poseError = std::max(result.poseError,error);
            if (poseErrors) poseErrors->push_back(error);
            result.ptxError = std::max(result.ptxError,std::hypot(ptx[0] - expected[0],ptx[1] - expected[1]));
        }
    }
    return result;
}

constexpr Vec3 stressTranslation{0.070,-0.035,0.10};

void testConsensusStress(Fixture& sample) {
    unsigned cases = 0, accepted = 0, required = 0, converged = 0, wrong = 0;
    unsigned acceptedCover = 0;
    std::vector<double> poseErrors;
    poseErrors.reserve(gridW*gridH);
    for (unsigned wallWidth : {0u,72u,100u}) {
        const char* scene = wallWidth == 0 ? "mixed" : wallWidth == 72 ? "cover" : "cover-heavy";
        for (int degrees : {1,2,3,4,5,6,8,10,12,15,20,25}) {
            const double yaw = degrees*std::numbers::pi/180.0;
            const double panPx = sample.projX*width*0.5*std::tan(yaw);
            for (bool translation : {false,true}) {
                const auto truth = pose(yaw,-0.006,0.012,translation ? stressTranslation : Vec3{});
                for (double noise : {0.0,0.25,0.50}) {
                    sample.fill(truth,true,true,false,noise,wallWidth);
                    const auto fit = sample.solve();
                    poseErrors.clear();
                    const auto errors = reprojection(sample,truth,fit,true,wallWidth,&poseErrors);
                    const auto middle = poseErrors.begin() + poseErrors.size()/2;
                    std::nth_element(poseErrors.begin(),middle,poseErrors.end());
                    const double median = *middle;
                    const bool mustConverge = wallWidth == 0 && panPx <= 250;
                    const bool safe = !fit.valid || errors.poseError < 2.0;
                    const bool accurate = fit.valid && median < 1.5 && errors.poseError < 1.5 &&
                        errors.minGunSeparation > 20.0;
                    ++cases;
                    accepted += fit.valid;
                    acceptedCover += wallWidth == 72 && fit.valid;
                    wrong += !safe;
                    required += mustConverge;
                    converged += mustConverge && accurate;
                    std::printf("stress scene=%s yaw=%2d center=%7.2f motion=%s noise=%.2f valid=%d support=%.3f bgMedian=%7.3f bgMax=%7.3f gunMin=%7.3f [%s]\n",
                                scene,degrees,panPx,translation ? "6dof" : "spin",noise,
                                fit.valid,fit.inlierRatio,median,errors.poseError,errors.minGunSeparation,
                                safe && (!mustConverge || accurate) ? "PASS" : "FAIL");
                    check("consensus fail-safe on every accepted fit",safe);
                    if (mustConverge) check("mixed-depth foreground spin recovers rigid background and separates gun",accurate);
                }
            }
        }
    }
    check("cover-wall scene can retain a valid background majority",acceptedCover > 0);
    std::printf("stress summary: cases=%u accepted=%u wrongValid=%u required=%u converged=%u\n",
                cases,accepted,wrong,required,converged);
}

void testGeometry(Fixture& sample, const Motion& spin) {
    sample.fill(spin,false);
    const auto camera = sample.solve();
    const auto pure = reprojection(sample,spin,camera);
    const auto centerMv = sample.projectMv(spin,0,0,0,width,height);
    std::printf("spin: centerX=%.3f px poseMax=%.4f px ptxMax=%.4f px\n",centerMv[0],pure.poseError,pure.ptxError);
    check("4K pure rotation at 187 px/frame, including pitch and roll",
          camera.valid && std::abs(centerMv[0] - 187) < 0.5 && pure.poseError < 0.5);
    check("PTX current-to-previous displacement sign and magnitude",camera.valid && pure.ptxError < 0.5);

    const auto sixDof = pose(0.061,-0.029,0.016,{0.075,-0.036,0.11});
    sample.fill(sixDof,true);
    const auto combined = sample.solve();
    const auto result = reprojection(sample,sixDof,combined);
    const double deltaT = std::hypot(combined.trans[0] - sixDof.translation[0],
                                    combined.trans[1] - sixDof.translation[1],
                                    combined.trans[2] - sixDof.translation[2]);
    const auto transform = matrices(sample,combined);
    const double matrixError = std::max(inverseError(transform.toPrev,transform.fromPrev),
                                        inverseError(transform.fromPrev,transform.toPrev));
    std::printf("6-DOF: poseMax=%.4f px ptxMax=%.4f px translationError=%.7f m inverseMax=%.8f\n",
                result.poseError,result.ptxError,deltaT,matrixError);
    check("6-DOF recovery with mixed finite depth and sky",combined.valid && result.poseError < 1.0 && deltaT < 0.002);
    check("PTX projection with translation and normal-Z depth",combined.valid && result.ptxError < 0.5);
    check("ClipToPrevClip and PrevClipToClip are mutual inverses",combined.valid && matrixError < 1e-4);

    const auto translation = pose(0,0,0,{0.045,-0.022,0.08});
    sample.fill(translation,true);
    const auto translationFit = sample.solve();
    check("pure translation recovers across sky and finite depth",
          translationFit.valid && reprojection(sample,translation,translationFit).poseError < 0.5);

    sample.fill(spin,false,true);
    const auto robust = sample.solve();
    const auto outliers = reprojection(sample,spin,robust,true);
    std::printf("foreground: poseMax=%.4f px ptxMax=%.4f px gunMin=%.3f px inliers=%.3f\n",
                outliers.poseError,outliers.ptxError,outliers.minGunSeparation,robust.inlierRatio);
    check("near character and static HUD do not steer the rigid background fit",
          robust.valid && outliers.poseError < 0.5 && robust.inlierRatio > 0.65f && robust.inlierRatio < 0.8f);
    check("PTX prediction preserves the thin gun as non-rigid motion",
          robust.valid && outliers.ptxError < 0.5 && outliers.minGunSeparation > 150.0);
}

void testFallbacks(Fixture& sample, const Motion& spin) {
    sample.fill(pose(0,0,0),false);
    const auto still = sample.solve();
    const auto stationary = solvedPose(still);
    check("stationary input is valid identity with full support",
          still.valid && still.inlierRatio == 1.0f && still.medianErrorPx == 0.0f &&
          stationary.rotation == pose(0,0,0).rotation && stationary.translation == Vec3{});

    sample.fill(spin,false,false,true);
    const auto sky = sample.solve();
    const double skyTranslation = std::hypot(sky.trans[0],sky.trans[1],sky.trans[2]);
    check("pure sky recovers rotation with unobservable translation held at zero",
          sky.valid && skyTranslation < 1e-6 && reprojection(sample,spin,sky).poseError < 0.5);
    auto corruptMotion = sky;
    corruptMotion.trans[2] = std::numeric_limits<float>::quiet_NaN();
    check("non-finite motion or projection produces two exact identities",
          isIdentity(matrices(sample,corruptMotion)) && isIdentity(matrices(sample,sky,true)));

    const auto invalidIdentity = [&] {
        const auto fit = sample.solve();
        return !fit.valid && isIdentity(matrices(sample,fit));
    };
    sample.entry.flags = aux::FLAG_CUT;
    check("explicit cut selects identity even when the underlying flow is coherent",invalidIdentity());
    sample.entry.flags = aux::FLAG_MV_INVALID;
    check("invalid motion flag selects identity",invalidIdentity());
    sample.entry.flags = 0;
    sample.entry.fovY = std::numeric_limits<float>::quiet_NaN();
    const bool badFov = invalidIdentity();
    sample.entry.fovY = 0.8858f;
    sample.entry.nearM = 0;
    check("invalid FOV and near plane select identity",badFov && invalidIdentity());
    sample.entry.nearM = 0.05f;

    std::mt19937 random(1657);
    std::uniform_int_distribution<int> mv(-7800,7800), depth(256,8192);
    for (auto& cell : sample.cells)
        cell = {static_cast<int16_t>(mv(random)),static_cast<int16_t>(mv(random)),static_cast<uint16_t>(depth(random))};
    check("incoherent scene-cut vectors select identity",invalidIdentity());
    std::fill(sample.cells.begin(),sample.cells.end(),Cell{0,0,65535});
    check("HUD-only zeros lack valid geometry and select identity",invalidIdentity());
    std::fill(sample.cells.begin(),sample.cells.end(),Cell{-32768,32767,200});
    check("saturated Q4 vectors select identity",invalidIdentity());
    std::fill(sample.cells.begin(),sample.cells.end(),Cell{0,15000,250});
    const auto originalRenderH = sample.entry.renderH;
    sample.entry.renderH = 16;
    check("out-of-bounds reprojections select identity",invalidIdentity());
    sample.entry.renderH = originalRenderH;
}

void benchmark(Fixture& sample, const Motion& spin) {
    sample.fill({spin.rotation,stressTranslation},true,true,false,0.50);
    using Clock = std::chrono::steady_clock;
    std::array<double, 101> times{};
    bool valid = sample.solve().valid; // Warm the solver before timing individual frames.
    for (auto& elapsed : times) {
        const auto start = Clock::now();
        const auto camera = sample.solve();
        elapsed = std::chrono::duration<double,std::micro>(Clock::now() - start).count();
        valid &= camera.valid;
    }
    std::sort(times.begin(),times.end());
    std::printf("6-DOF 320x180 solve (%zu runs): median=%.1f us p95=%.1f us max=%.1f us\n",
                times.size(),times[50],times[95],times.back());
#ifdef NDEBUG
    check("Release mixed-depth solve p95 below 250 us",valid && times[95] < 250.0);
#else
    check("Debug benchmark solves every frame",valid);
#endif
}

} // namespace

int main() {
    Fixture sample;
    const auto spin = pose(std::atan(187.0/(sample.projX*width*0.5)), -0.012, 0.016);
    testGeometry(sample,spin);
    testConsensusStress(sample);
    testFallbacks(sample,spin);
    benchmark(sample,spin);
    std::printf("dlssg-camera: %d checks, %d failures\n",checks,failures);
    return failures == 0 ? 0 : 1;
}
