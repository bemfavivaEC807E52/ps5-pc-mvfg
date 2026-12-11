#pragma once

#include <cstdint>

namespace veyra::pipeline::aux {

struct Entry;

struct CameraMotion {
    bool valid = false;
    // Column-vector view transform: P_prev = rot * P_curr + trans.
    float rot[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
    float trans[3] = {0, 0, 0}; // metres
    // Centered working pixels per unit view ray. Y is negative (screen down).
    float scaleX = 0, scaleY = 0;
    float medianErrorPx = 0;
    float inlierRatio = 0;
};

CameraMotion estimateCameraMotion(const Entry& entry, const uint8_t* payload,
                                  unsigned workW, unsigned workH);

// NGX uses row vectors and row-major matrices. Invalid inputs yield two identities.
void composeClipCameraMatrices(const float viewToClip[4][4], const float clipToView[4][4],
                               const CameraMotion& motion,
                               float clipToPrevClip[4][4], float prevClipToClip[4][4]);

} // namespace veyra::pipeline::aux
