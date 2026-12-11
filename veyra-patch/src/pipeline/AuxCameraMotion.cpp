#include "veyra/pipeline/AuxGuidance.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>

namespace veyra::pipeline::aux {
namespace {

constexpr unsigned minSamples = 64;
constexpr unsigned maxSamples = 1200;

using Vector3 = std::array<double, 3>;
using Matrix3 = std::array<Vector3, 3>;

struct Sample {
    double rayX, rayY, invZ;
    double prevX, prevY;
    bool stationary;
};

struct Fit {
    Matrix3 rot{{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}};
    Vector3 trans{0, 0, 0};
};

struct Projection {
    double scaleX, scaleY;

    bool residual(const Sample& sample, const Fit& fit, Vector3& ray, Vector3& projected,
                  double& rx, double& ry) const {
        for (unsigned i = 0; i < 3; ++i) {
            ray[i] = fit.rot[i][0]*sample.rayX + fit.rot[i][1]*sample.rayY + fit.rot[i][2];
            projected[i] = ray[i] + sample.invZ*fit.trans[i];
        }
        if (!(projected[2] > 1e-3)) return false;
        const double invW = 1.0 / projected[2];
        rx = scaleX*projected[0]*invW - sample.prevX;
        ry = scaleY*projected[1]*invW - sample.prevY;
        return true;
    }
};

// The damped normal matrix is symmetric positive definite. Factor its lower
// triangle in place as LDL^T, then solve for the six parameter increments.
bool solveNormal(double normal[6][6], double step[6]) {
    for (unsigned i = 0; i < 6; ++i) {
        normal[i][i] += i < 3 ? 1e-6 : 1e-3;
        for (unsigned j = 0; j < i; ++j) {
            double value = normal[i][j];
            for (unsigned k = 0; k < j; ++k)
                value -= normal[i][k]*normal[j][k]*normal[k][k];
            normal[i][j] = value / normal[j][j];
            normal[i][i] -= normal[i][j]*value;
            step[i] -= normal[i][j]*step[j];
        }
        if (!(normal[i][i] > 0) || !std::isfinite(normal[i][i])) return false;
    }
    for (unsigned i = 0; i < 6; ++i) step[i] /= normal[i][i];
    for (int i = 5; i >= 0; --i) {
        for (int j = i + 1; j < 6; ++j) step[i] -= normal[j][i]*step[j];
        if (!std::isfinite(step[i])) return false;
    }
    return true;
}

void applyStep(Fit& fit, const double step[6]) {
    const double x = step[0], y = step[1], z = step[2];
    const double angle = std::sqrt(x*x + y*y + z*z);
    const double sinc = angle > 1e-6 ? std::sin(angle)/angle : 1.0;
    const double halfSinc = angle > 1e-6 ? std::sin(angle*0.5)/(angle*0.5) : 1.0;
    const double cosc = 0.5*halfSinc*halfSinc;
    const Vector3 axis{x, y, z};
    const Matrix3 skew{{{0, -z, y}, {z, 0, -x}, {-y, x, 0}}};
    Matrix3 updated{};
    for (unsigned r = 0; r < 3; ++r) {
        for (unsigned k = 0; k < 3; ++k) {
            // exp([dw]x) = I + sinc(angle)*[dw]x + cosc(angle)*[dw]x^2.
            const double delta = (r == k ? 1.0 - cosc*angle*angle : 0.0)
                + sinc*skew[r][k] + cosc*axis[r]*axis[k];
            for (unsigned c = 0; c < 3; ++c) updated[r][c] += delta*fit.rot[k][c];
        }
        fit.trans[r] += step[r + 3];
    }
    fit.rot = updated;
}

enum class Weights { Uniform, Huber, Tukey };

struct FitPass {
    Weights weights;
    double gate;
    double huberDelta = 0;
    double farInvZ = std::numeric_limits<double>::infinity();
    unsigned stride = 1;
    bool skipStationary = false;
};

bool fitStep(const Sample* samples, unsigned count, const Projection& projection,
             FitPass pass, const Fit& fit, double step[6]) {
    double normal[6][6]{};
    unsigned support = 0;
    const double gateSquared = pass.gate*pass.gate;
    const double deltaSquared = pass.huberDelta*pass.huberDelta;
    const double invGateSquared = 1.0/gateSquared;
    for (unsigned i = 0; i < count; i += pass.stride) {
        const auto& sample = samples[i];
        if (sample.invZ > pass.farInvZ || (pass.skipStationary && sample.stationary)) continue;
        Vector3 ray, projected;
        double rx, ry;
        if (!projection.residual(sample, fit, ray, projected, rx, ry)) continue;
        const double errorSquared = rx*rx + ry*ry;
        if (errorSquared >= gateSquared) continue;
        double weight = 1.0;
        if (pass.weights == Weights::Huber && errorSquared > deltaSquared)
            weight = pass.huberDelta/std::sqrt(errorSquared);
        if (pass.weights == Weights::Tukey) {
            const double taper = 1.0 - errorSquared*invGateSquared;
            weight = taper*taper;
        }
        ++support;

        const double invW = 1.0/projected[2];
        const double dx = projection.scaleX*invW, dy = projection.scaleY*invW;
        const double dxz = -dx*projected[0]*invW, dyz = -dy*projected[1]*invW;
        const auto [x, y, z] = ray; // Left rotation perturbation acts on R*d, not t.
        const double jx[6]{dxz*y, dx*z - dxz*x, -dx*y, dx*sample.invZ, 0, dxz*sample.invZ};
        const double jy[6]{dyz*y - dy*z, -dyz*x, dy*x, 0, dy*sample.invZ, dyz*sample.invZ};
        for (unsigned r = 0; r < 6; ++r) {
            const double wx = weight*jx[r], wy = weight*jy[r];
            step[r] -= wx*rx + wy*ry;
            for (unsigned c = 0; c <= r; ++c) normal[r][c] += wx*jx[c] + wy*jy[c];
        }
    }
    return support >= 6 && solveNormal(normal, step);
}

double dot(const Vector3& a, const Vector3& b) {
    return a[0]*b[0] + a[1]*b[1] + a[2]*b[2];
}

Vector3 cross(const Vector3& a, const Vector3& b) {
    return {a[1]*b[2] - a[2]*b[1], a[2]*b[0] - a[0]*b[2], a[0]*b[1] - a[1]*b[0]};
}

bool rayBasis(Vector3 a, Vector3 b, Matrix3& basis) {
    const double invLengthA = 1.0/std::sqrt(dot(a,a));
    for (double& component : a) component *= invLengthA;
    const double alongA = dot(a,b);
    for (unsigned i = 0; i < 3; ++i) b[i] -= alongA*a[i];
    const double lengthBSquared = dot(b,b);
    if (lengthBSquared < 0.01) return false;
    const double invLengthB = 1.0/std::sqrt(lengthBSquared);
    for (double& component : b) component *= invLengthB;
    basis = {a,b,cross(a,b)};
    return true;
}

bool twoRayRotation(const Sample& a, const Sample& b, const Projection& p, Fit& fit) {
    Matrix3 current, previous;
    if (!rayBasis({a.rayX,a.rayY,1},{b.rayX,b.rayY,1},current) ||
        !rayBasis({a.prevX/p.scaleX,a.prevY/p.scaleY,1},{b.prevX/p.scaleX,b.prevY/p.scaleY,1},previous))
        return false;
    for (unsigned r = 0; r < 3; ++r)
        for (unsigned c = 0; c < 3; ++c)
            fit.rot[r][c] = previous[0][r]*current[0][c] + previous[1][r]*current[1][c] +
                            previous[2][r]*current[2][c];
    return true;
}

Fit consensusSeed(const Sample* samples, unsigned count, const Projection& p,
                  double tanX, double tanY, double medianMv, double gate, double* scratch) {
    const unsigned stride = (count + 255)/256;
    const double gateSquared = gate*gate;
    Fit winner;
    unsigned bestCount = 0;
    double bestError = std::numeric_limits<double>::infinity();
    const auto consider = [&](const Fit& candidate) {
        unsigned inliers = 0;
        double error = 0.0;
        for (unsigned i = stride/2; i < count; i += stride) {
            Vector3 ray, projected;
            double rx, ry;
            if (!p.residual(samples[i],candidate,ray,projected,rx,ry)) continue;
            const double squared = rx*rx + ry*ry;
            if (squared > gateSquared) continue;
            ++inliers;
            error += squared;
        }
        if (inliers > bestCount || (inliers == bestCount && error < bestError)) {
            winner = candidate;
            bestCount = inliers;
            bestError = error;
        }
    };
    consider(Fit{});

    // The component medians give a coarse pitch/yaw in camera coordinates.
    const auto medComponent = [&](bool horizontal) {
        const double invScale = 1.0/(horizontal ? p.scaleX : p.scaleY);
        for (unsigned i = 0; i < count; ++i) {
            const auto& s = samples[i];
            scratch[i] = horizontal ? s.prevX*invScale - s.rayX : s.prevY*invScale - s.rayY;
        }
        std::nth_element(scratch,scratch + count/2,scratch + count);
        return std::atan(scratch[count/2]);
    };
    const double turn[6]{-medComponent(false),medComponent(true),0,0,0,0};
    Fit median;
    applyStep(median,turn);
    consider(median);

    // Unweighted linearization to cover translation as well as rotation.
    for (unsigned i = 0; i < count; ++i) scratch[i] = samples[i].invZ;
    const unsigned farIndex = count*7/10;
    std::nth_element(scratch,scratch + farIndex,scratch + count);
    const bool skipStationary = medianMv > 4.0;
    const FitPass linear{Weights::Uniform,std::numeric_limits<double>::infinity(),0,
                         scratch[farIndex],stride,skipStationary};
    Fit leastSquares;
    double step[6]{};
    if (fitStep(samples,count,p,linear,leastSquares,step)) {
        applyStep(leastSquares,step);
        consider(leastSquares);
    }

    // Pick observed rays around the centres of a 4x4 image partition.
    // Rays from the outer and opposite regions give long baselines and
    // avoid relying on a character-free patch in any one part of the frame.
    struct Anchor {
        const Sample* sample = nullptr;
        double distanceSquared = std::numeric_limits<double>::infinity();
    };
    Anchor anchors[16];
    const double rayToColumn = 2.0/tanX, rayToRow = 2.0/tanY;
    for (unsigned i = 0; i < count; ++i) {
        const auto& s = samples[i];
        if (skipStationary && s.stationary) continue;
        const double x = 2.0 + s.rayX*rayToColumn;
        const double y = 2.0 - s.rayY*rayToRow;
        const unsigned col = static_cast<unsigned>(x), row = static_cast<unsigned>(y);
        const double dx = x - col - (col == 0 ? 0.70 : col == 3 ? 0.30 : 0.50);
        const double dy = y - row - 0.50;
        const double distanceSquared = dx*dx + dy*dy;
        auto& anchor = anchors[row*4 + col];
        if (distanceSquared < anchor.distanceSquared) anchor = {&s,distanceSquared};
    }
    constexpr unsigned pairs[][2]{{0,3},{1,2},{0,1},{2,3},{0,15},{3,12},
                                  {3,15},{0,12},{4,11},{7,8},{2,14},{7,15}};
    for (const auto& [a,b] : pairs) {
        if (!anchors[a].sample || !anchors[b].sample) continue;
        Fit rotation;
        if (twoRayRotation(*anchors[a].sample,*anchors[b].sample,p,rotation)) consider(rotation);
    }
    return winner;
}

bool plausible(const Fit& fit) {
    const auto& r = fit.rot;
    const auto& t = fit.trans;
    const double determinant =
        r[0][0]*(r[1][1]*r[2][2] - r[1][2]*r[2][1]) -
        r[0][1]*(r[1][0]*r[2][2] - r[1][2]*r[2][0]) +
        r[0][2]*(r[1][0]*r[2][1] - r[1][1]*r[2][0]);
    for (const auto& row : r)
        for (double value : row)
            if (!std::isfinite(value)) return false;
    return std::abs(determinant - 1.0) < 1e-3 &&
        r[0][0] + r[1][1] + r[2][2] > 2.0 && // angle < 60 degrees
        t[0]*t[0] + t[1]*t[1] + t[2]*t[2] < 50.0*50.0;
}

void setIdentity(float matrix[4][4]) {
    for (unsigned r = 0; r < 4; ++r)
        for (unsigned c = 0; c < 4; ++c) matrix[r][c] = r == c ? 1.0f : 0.0f;
}

template <typename Left, typename Right, typename Output>
void multiply4x4(const Left left[4][4], const Right right[4][4], Output product[4][4]) {
    for (unsigned r = 0; r < 4; ++r) {
        for (unsigned c = 0; c < 4; ++c) {
            double value = 0;
            for (unsigned k = 0; k < 4; ++k) value += double(left[r][k])*right[k][c];
            product[r][c] = static_cast<Output>(value);
        }
    }
}

} // namespace

CameraMotion estimateCameraMotion(const Entry& e, const uint8_t* payload,
                                  unsigned workW, unsigned workH) {
    if (!payload || !workW || !workH || !e.renderW || !e.renderH || !e.displayW || !e.displayH ||
        !e.gridW || !e.gridH || e.gridW > maxGridW || e.gridH > maxGridH ||
        e.bytes != unsigned(e.gridW)*e.gridH*6 || (e.flags & (FLAG_CUT | FLAG_MV_INVALID)) ||
        !(e.nearM >= .001f && e.nearM <= 10.0f && e.fovY >= .1f && e.fovY <= 3.1f)) return {};

    unsigned stride = 1;
    while (((e.gridW + stride - 1)/stride)*((e.gridH + stride - 1)/stride) > maxSamples) ++stride;
    const double aspect = double(e.displayW)/e.displayH;
    const double tanY = std::tan(double(e.fovY)*0.5);
    const double tanX = tanY*aspect;
    const double halfW = 0.5*workW, halfH = 0.5*workH;
    const Projection projection{halfW/tanX, -halfH/tanY};
    const double mvToU = 1.0/(16.0*e.renderW), mvToV = 1.0/(16.0*e.renderH);
    const double scaleX = double(workW)/e.renderW, scaleY = double(workH)/e.renderH;
    const bool uniformScale = uint64_t(workW)*e.renderH == uint64_t(workH)*e.renderW;
    const double invDepthUnit = 1.0/(65535.0*e.nearM);

    Sample samples[maxSamples];
    double scratch[maxSamples];
    double workMotionSquared[maxSamples];
    unsigned count = 0;
    for (unsigned gy = stride/2; gy < e.gridH; gy += stride) {
        const double v = (gy + 0.5)/e.gridH;
        for (unsigned gx = stride/2; gx < e.gridW; gx += stride) {
            const double u = (gx + 0.5)/e.gridW;
            const auto* cell = payload + (gy*e.gridW + gx)*6;
            int16_t mv[2];
            uint16_t depth;
            std::memcpy(mv, cell, sizeof(mv));
            std::memcpy(&depth, cell + sizeof(mv), sizeof(depth));
            if (depth == 65535 || std::abs(int(mv[0])) >= 32767 || std::abs(int(mv[1])) >= 32767) continue;
            const double prevU = u + mv[0]*mvToU, prevV = v + mv[1]*mvToV;
            if (prevU < -0.5 || prevU > 1.5 || prevV < -0.5 || prevV > 1.5) continue;
            samples[count] = {(2*u - 1)*tanX, (1 - 2*v)*tanY, depth*invDepthUnit,
                              (2*prevU - 1)*halfW, (2*prevV - 1)*halfH, mv[0] == 0 && mv[1] == 0};
            const double x = mv[0]/16.0, y = mv[1]/16.0;
            scratch[count] = x*x + y*y;
            if (!uniformScale) workMotionSquared[count] = (x*scaleX)*(x*scaleX) + (y*scaleY)*(y*scaleY);
            ++count;
        }
    }
    if (count < minSamples) return {};
    std::nth_element(scratch, scratch + count/2, scratch + count);
    const double medianRenderMv = std::sqrt(scratch[count/2]);
    CameraMotion result;
    result.scaleX = static_cast<float>(projection.scaleX);
    result.scaleY = static_cast<float>(projection.scaleY);
    if (medianRenderMv < 0.25) {
        result.valid = true;
        result.inlierRatio = 1.0f;
        return result;
    }
    double medianMv = medianRenderMv*scaleX;
    if (!uniformScale) {
        std::nth_element(workMotionSquared, workMotionSquared + count/2, workMotionSquared + count);
        medianMv = std::sqrt(workMotionSquared[count/2]);
    }

    const double seedGate = std::max(8.0,0.08*medianMv);
    Fit fit = consensusSeed(samples,count,projection,tanX,tanY,medianMv,seedGate,scratch);
    for (unsigned iteration = 0; iteration < 6; ++iteration) {
        // Reject large foreground residuals before their inverse-depth
        // Jacobians enter the first normal equations.
        const FitPass pass = iteration < 2 ? FitPass{Weights::Huber,seedGate,seedGate*0.5}
            : FitPass{Weights::Tukey,iteration == 2 ? std::max(4.0,0.03*medianMv) : 2.0};
        double step[6]{};
        if (!fitStep(samples,count,projection,pass,fit,step)) return {};
        applyStep(fit, step);
        const auto converged = [](double value) { return std::abs(value) < 1e-7; };
        if (iteration >= 3 && std::all_of(step,step + 6,converged)) break;
    }
    if (!plausible(fit)) return {};

    const double inlierGate = std::max(3.0, 0.03*medianMv);
    unsigned inliers = 0;
    for (unsigned i = 0; i < count; ++i) {
        Vector3 ray, projected;
        double rx, ry;
        if (!projection.residual(samples[i], fit, ray, projected, rx, ry)) continue;
        const double errorSquared = rx*rx + ry*ry;
        if (errorSquared <= inlierGate*inlierGate) scratch[inliers++] = errorSquared;
    }
    const double inlierRatio = double(inliers)/count;
    if (inliers < minSamples || 2*inliers < count) return {};
    std::nth_element(scratch, scratch + inliers/2, scratch + inliers);
    const double medianError = std::sqrt(scratch[inliers/2]);
    if (medianError > std::max(2.5, 0.025*medianMv)) return {};

    result.valid = true;
    result.medianErrorPx = static_cast<float>(medianError);
    result.inlierRatio = static_cast<float>(inlierRatio);
    for (unsigned r = 0; r < 3; ++r) {
        result.trans[r] = static_cast<float>(fit.trans[r]);
        for (unsigned c = 0; c < 3; ++c) result.rot[r][c] = static_cast<float>(fit.rot[r][c]);
    }
    return result;
}

void composeClipCameraMatrices(const float viewToClip[4][4], const float clipToView[4][4],
                               const CameraMotion& motion,
                               float clipToPrevClip[4][4], float prevClipToClip[4][4]) {
    setIdentity(clipToPrevClip);
    setIdentity(prevClipToClip);
    if (!motion.valid) return;

    double viewCurrToPrev[4][4]{}, viewPrevToCurr[4][4]{};
    viewCurrToPrev[3][3] = viewPrevToCurr[3][3] = 1.0;
    for (unsigned r = 0; r < 3; ++r) {
        viewCurrToPrev[3][r] = motion.trans[r];
        for (unsigned c = 0; c < 3; ++c) {
            viewCurrToPrev[r][c] = motion.rot[c][r];
            viewPrevToCurr[r][c] = motion.rot[r][c];
            viewPrevToCurr[3][r] -= double(motion.rot[c][r])*motion.trans[c];
        }
    }
    double intermediate[4][4];
    float forward[4][4], backward[4][4];
    multiply4x4(clipToView, viewCurrToPrev, intermediate);
    multiply4x4(intermediate, viewToClip, forward);
    multiply4x4(clipToView, viewPrevToCurr, intermediate);
    multiply4x4(intermediate, viewToClip, backward);
    for (unsigned r = 0; r < 4; ++r)
        for (unsigned c = 0; c < 4; ++c)
            if (!std::isfinite(forward[r][c]) || !std::isfinite(backward[r][c])) return;
    std::memcpy(clipToPrevClip, forward, sizeof(forward));
    std::memcpy(prevClipToClip, backward, sizeof(backward));
}

} // namespace veyra::pipeline::aux
