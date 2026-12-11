#pragma once

namespace veyra::pipeline::aux {

// All motion is current-to-previous in working pixels. Depth stays in the
// source's reversed-infinite domain until the final write.
inline constexpr char fuseShader[] = R"hlsl(
cbuffer Params : register(b0) {
    uint workW, workH, gridW, gridH, renderW, renderH;
    float sourceNear;
    uint useFlow, resetHud, hasColor;
    uint sparseCount;
    float4 camRow0, camRow1, camRow2;
    float2 camScale;
    uint useCamCandidate;
    float camPad;
};
ByteAddressBuffer cells : register(t0);
Texture2D<float4> currentColor : register(t1);
Texture2D<float4> previousColor : register(t2);
Texture2D<float2> flow : register(t3);
ByteAddressBuffer sparseIndexMap : register(t4);
ByteAddressBuffer sparseBg : register(t5);
RWTexture2D<float2> motion : register(u0);
RWTexture2D<float> depth : register(u1);
RWTexture2D<float> hudHistory : register(u2);
SamplerState linearClamp : register(s0);

float3 cell(int2 grid) {
    grid = clamp(grid, int2(0, 0), int2(gridW, gridH) - 1);
    uint index = grid.y * gridW + grid.x;
    uint2 words = cells.Load2((index * 6) & ~3u);
    uint xy = (index & 1) ? ((words.x >> 16) | (words.y << 16)) : words.x;
    uint z = (index & 1) ? (words.y >> 16) : (words.y & 65535u);
    int2 mv = int2(asint(xy << 16) >> 16, asint(xy) >> 16);
    return float3(float2(mv) * (float2(workW, workH) / (16.0 * float2(renderW, renderH))), z / 65535.0);
}

static const float3 lumaWeights = float3(0.2627, 0.6780, 0.0593);
static const float3 rgbWeights = float3(0.35, 0.45, 0.20);
static const int2 taps[9] = {
    int2(0, 0), int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1),
    int2(-2, -2), int2(2, -2), int2(-2, 2), int2(2, 2)
};
static const int2 cellOffsets[9] = {
    int2(-1, -1), int2(0, -1), int2(1, -1),
    int2(-1,  0), int2(0,  0), int2(1,  0),
    int2(-1,  1), int2(0,  1), int2(1,  1)
};

float previousLuma(float2 pixel) {
    float2 uv = (pixel + 0.5) / float2(workW, workH);
    return dot(previousColor.SampleLevel(linearClamp, uv, 0).rgb, lumaWeights);
}

float voteRgb(int2 p, float2 mv, float3 colors[9]) {
    int2 last = int2(workW, workH) - 1;
    float2 warped = float2(p) + mv;
    float cost = 9.0;
    if (all(warped >= 0.0) && all(warped <= float2(last))) {
        cost = 0.0;
        [unroll] for (int i = 0; i < 9; ++i) {
            int2 q = clamp(p + taps[i], int2(0, 0), last);
            float2 uv = (float2(q) + mv + 0.5) / float2(workW, workH);
            float3 prior = previousColor.SampleLevel(linearClamp, uv, 0).rgb;
            cost += dot(abs(colors[i] - prior), rgbWeights);
        }
    }
    return cost / 9.0;
}

float spatialColorCost(float3 color, int2 gridCell) {
    int2 last = int2(workW, workH) - 1;
    gridCell = clamp(gridCell, int2(0, 0), int2(gridW, gridH) - 1);
    int2 center = clamp(int2(floor((float2(gridCell) + 0.5) * float2(workW, workH) /
                                  float2(gridW, gridH))), int2(0, 0), last);
    float3 average = 0;
    [unroll] for (int i = 0; i < 5; ++i) {
        int2 q = clamp(center + taps[i], int2(0, 0), last);
        average += currentColor.Load(int3(q, 0)).rgb;
    }
    return dot(abs(color - average * 0.2), rgbWeights);
}

float sparseColorCost(float3 color, int2 gridCell, uint quadrant, uint mask) {
    // Use the matching background quadrant as the current-frame colour reference.
    const uint background = ~mask & 15u;
    if (background && !(background & (1u << quadrant))) {
        const uint horizontal = quadrant ^ 1u;
        const uint vertical = quadrant ^ 2u;
        quadrant = background & (1u << horizontal) ? horizontal :
            (background & (1u << vertical) ? vertical : quadrant ^ 3u);
    }
    const float2 localCenter = float2(quadrant & 1u, quadrant >> 1u) * 0.5 + 0.25;
    const int2 samplePoint = clamp(int2((float2(gridCell) + localCenter) * float2(workW, workH) /
        float2(gridW, gridH)), int2(0, 0), int2(workW, workH) - 1);
    return dot(abs(color - currentColor.Load(int3(samplePoint, 0)).rgb), rgbWeights);
}

float3 cameraMotionAt(int2 p, float reversedZ) {
    const float2 extent = float2(workW, workH);
    const float2 centered = float2(p) + 0.5 - extent * 0.5;
    // Match AuxCameraMotion's signed focal lengths and use the packed
    // reversed-infinite depth directly. Zero is a direction at infinity.
    const float4 ray = float4(centered / camScale, 1.0, reversedZ / sourceNear);
    const float3 q = float3(dot(camRow0, ray), dot(camRow1, ray), dot(camRow2, ray));
    const bool projectable = all(isfinite(q)) && q.z > 1e-3;
    const float2 mv = camScale * (q.xy / (projectable ? q.z : 1.0)) - centered;
    const float2 warped = float2(p) + mv;
    const bool valid = projectable && all(isfinite(mv)) && all(abs(mv) <= extent) &&
                       all(warped >= 0.0) && all(warped <= extent - 1.0);
    return valid ? float3(mv, 1.0) : float3(0.0, 0.0, 0.0);
}

float bilateralScore(bool visible, float spatial, float temporal, float distance) {
    return visible ? spatial + 0.02 * distance
                   : spatial + 0.025 * distance + 0.25 * min(temporal, 0.20);
}

[numthreads(8, 8, 1)]
void main(uint3 thread : SV_DispatchThreadID) {
    if (thread.x >= workW || thread.y >= workH) return;
    int2 p = thread.xy;
    float2 g = (float2(p) + 0.5) * float2(gridW, gridH) / float2(workW, workH) - 0.5;
    int2 lo = int2(floor(g));
    int2 center = int2(floor(g + 0.5));
    float2 f = frac(g);
    float3 a = cell(lo), b = cell(lo + int2(1, 0));
    float3 c = cell(lo + int2(0, 1)), d = cell(lo + 1);
    float3 low = min(min(a, b), min(c, d));
    float3 high = max(max(a, b), max(c, d));
    float3 spread = high - low;
    bool depthInterior = spread.z <= max(3.0 / 65535.0, 0.08 * high.z);
    bool interior = dot(spread.xy, spread.xy) < 0.75 * 0.75 && depthInterior;
    float3 geometric = interior ? lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y) : cell(center);
    float3 selected = geometric;
    uint sparseSlot = 0;
    [branch] if (sparseCount != 0) {
        const uint cellIdx = center.y * gridW + center.x;
        const uint word = sparseIndexMap.Load((cellIdx & ~1u) * 2u);
        sparseSlot = (word >> ((cellIdx & 1u) * 16u)) & 65535u;
    }
    const bool haveSparse = sparseSlot != 0 && sparseSlot <= sparseCount;
    bool selectedSparse = false;
    if ((!interior || haveSparse) && hasColor != 0) {
        float3 colors[9];
        [unroll] for (int tap = 0; tap < 9; ++tap) {
            int2 q = clamp(p + taps[tap], int2(0, 0), int2(workW, workH) - 1);
            colors[tap] = currentColor.Load(int3(q, 0)).rgb;
        }
        float temporal[9];
        float bestT = 1.0;
        float farDepth = 1.0, nearDepth = 0.0, distanceToFar = 3.0;
        int2 farCell = center;
        [loop] for (int warp = 0; warp < 9; ++warp) {
            const int2 offset = cellOffsets[warp];
            const float3 candidateValue = cell(center + offset);
            float tCost = voteRgb(p, candidateValue.xy, colors);
            temporal[warp] = tCost;
            bestT = min(bestT, tCost);
            if (useCamCandidate != 0) {
                nearDepth = max(nearDepth, candidateValue.z);
                const float distance = abs(offset.x) + abs(offset.y);
                if (candidateValue.z < farDepth || (candidateValue.z == farDepth && distance < distanceToFar)) {
                    farDepth = candidateValue.z;
                    farCell = center + offset;
                    distanceToFar = distance;
                }
            }
        }
        float3 camera = 0;
        if (useCamCandidate != 0 && nearDepth - farDepth > max(3.0 / 65535.0, 0.08 * nearDepth))
            camera = cameraMotionAt(p, farDepth);
        const bool haveCamera = camera.z != 0.0;
        float cameraT = haveCamera ? voteRgb(p, camera.xy, colors) : 1.0;
        bestT = min(bestT, cameraT);

        float3 sparse = 0;
        float sparseT = 1.0;
        uint quadrant = 0, mask = 0;
        [branch] if (haveSparse) {
            const uint2 words = sparseBg.Load2((sparseSlot - 1u) * 12u + 4u);
            const int2 mv = int2(asint(words.x << 16u) >> 16, asint(words.x) >> 16);
            sparse = float3(float2(mv) * (float2(workW, workH) / (16.0 * float2(renderW, renderH))),
                (words.y & 65535u) / 65535.0);
            mask = (words.y >> 16u) & 15u;
            const bool2 bottomRight = frac(g + 0.5) >= 0.5;
            quadrant = uint(bottomRight.x) | (uint(bottomRight.y) << 1u);
            sparseT = voteRgb(p, sparse.xy, colors);
            bestT = min(bestT, sparseT);
        }

        // Within the visible temporal band, use the matching current colour
        // to keep smooth silhouettes stable. When the warp is unreliable,
        // pick the current surface with only a capped temporal contribution.
        bool visible = bestT < 0.05;
        float bestScore = 2.0;
        float bestTemporalScore = 2.0;
        int2 selectedCell = center;
        [loop] for (int candidate = 0; candidate < 9; ++candidate) {
            float tCost = temporal[candidate];
            if (visible && tCost > bestT + 0.025) continue;
            int2 offset = cellOffsets[candidate];
            int2 gridCell = center + offset;
            float dist = abs(offset.x) + abs(offset.y);
            float sCost = spatialColorCost(colors[0], gridCell);
            float score = bilateralScore(visible, sCost, tCost, dist);
            float temporalScore = tCost + 0.015 * dist;
            if (score < bestScore || (score == bestScore && temporalScore < bestTemporalScore)) {
                bestScore = score;
                bestTemporalScore = temporalScore;
                selectedCell = gridCell;
            }
        }
        selected = cell(selectedCell);
        bool selectedCamera = false;
        if (haveCamera && (!visible || cameraT <= bestT + 0.025)) {
            // Match the current colour against the cell supplying the far
            // depth. The analytic vector and that depth win or lose together.
            const float score = bilateralScore(visible, spatialColorCost(colors[0], farCell), cameraT, distanceToFar);
            const float temporalScore = cameraT + 0.015 * distanceToFar;
            selectedCamera = score < bestScore || (score == bestScore && temporalScore < bestTemporalScore);
            if (selectedCamera) {
                bestScore = score;
                bestTemporalScore = temporalScore;
                selected = float3(camera.xy, farDepth);
            }
        }
        if (haveSparse && (!visible || sparseT <= bestT + 0.025)) {
            // The mask breaks weak ties around a rim. Colour and temporal
            // agreement remain stronger evidence than the coarse quadrants.
            const float prior = mask & (1u << quadrant) ? 0.045 : -0.015;
            const float score = bilateralScore(visible, sparseColorCost(colors[0], center, quadrant, mask),
                sparseT, 0.0) + prior;
            selectedSparse = score < bestScore || (score == bestScore && sparseT < bestTemporalScore);
            if (selectedSparse) selected = sparse;
        }

        // Optical flow has no depth sample. Rescue only when every native
        // warp failed, no background pair won, and flow gives a decisive match.
        if (useFlow != 0 && !visible && !selectedCamera && !selectedSparse) {
            float2 of = flow.Load(int3(p, 0));
            float flowTCost = voteRgb(p, of, colors);
            if (flowTCost < 0.04 && flowTCost + 0.04 < bestT && flowTCost < 0.5 * bestT) {
                selected.xy = of;
            }
        }
    }
#if AUX_NR
    else if (hasColor == 0 && useFlow != 0) {
        float2 of = flow.Load(int3(p, 0));
        if (dot(geometric.xy, geometric.xy) > 2.25 && dot(of, of) < 0.0625) {
            // Displayed content is stationary where the geometry is moving.
            selected = float3(of, 1.0);
        } else if (!interior) {
            // Use NVOF to choose among nearby vectors on this depth layer.
            float2 delta = geometric.xy - of;
            float best = dot(delta, delta);
            float depthBand = max(3.0 / 65535.0, 0.08 * geometric.z);
            [loop] for (int y = -1; y <= 1; ++y) {
                [loop] for (int x = -1; x <= 1; ++x) {
                    float3 candidate = cell(center + int2(x, y));
                    delta = candidate.xy - of;
                    float cost = dot(delta,delta) + 0.25 * (abs(x) + abs(y));
                    if (abs(candidate.z - geometric.z) <= depthBand && cost < best) {
                        best = cost;
                        selected.xy = candidate.xy;
                    }
                }
            }
            // Keep discontinuities sharp when the motion estimates disagree.
            float flowDistance = length(selected.xy - of);
            if (flowDistance < 1.0) selected.xy = lerp(selected.xy, of, 0.25 * (1.0 - flowDistance));
        }
    } else if (hasColor == 0 && depthInterior) {
        // Depth continuity is still usable when the caller falls back from native MV.
        selected.z = lerp(lerp(a.z, b.z, f.x), lerp(c.z, d.z, f.x), f.y);
    }
#endif

    // The disagreement with geometric motion identifies a stationary overlay.
    bool hud = false;
    if (hasColor != 0) {
        float yCur = dot(currentColor.Load(int3(p, 0)).rgb, lumaWeights);
        float still = abs(yCur - previousLuma(p));
        const float2 surfaceMotion = selectedSparse ? selected.xy : geometric.xy;
        float warped = abs(yCur - previousLuma(float2(p) + surfaceMotion));
        float motionSq = dot(surfaceMotion, surfaceMotion);
        bool contradiction = motionSq > 1.5 * 1.5 && still < 0.01 && warped > 4.0 * still + 0.01;
        float previous = resetHud != 0 ? 0.0 : hudHistory[p];
        float age = saturate(previous + (contradiction ? 0.125 : (motionSq >= 0.25 * 0.25 ? -0.016 : 0.0)));
        hudHistory[p] = age;
        hud = age > 0.5;
    }
    motion[p] = hud ? float2(0, 0) : selected.xy;
#if AUX_NR
    depth[p] = hud ? 1.0 : selected.z;
#else
    depth[p] = hud ? 0.0 : saturate((1000.0 / 999.9) * (1.0 - 0.1 * selected.z / sourceNear));
#endif
}
)hlsl";

} // namespace veyra::pipeline::aux
