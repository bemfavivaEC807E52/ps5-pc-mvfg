#pragma once

namespace veyra::pipeline::aux {

// Common to unpack, fuse and clean. A colourless FG call uses unpack, while
// the NR pass normally runs fuse without an RGB pair.
inline constexpr char auxShaderCommon[] = R"hlsl(
cbuffer Params : register(b0) {
    uint workW, workH, gridW, gridH, renderW, renderH;
    float sourceNear;
    uint useFlow, resetHud, hasColor;
    uint sparseCount, uiHistory;
    float4 camRow0, camRow1, camRow2;
    float2 camScale;
    uint useCamCandidate;
    float camPad;
    uint uiW, uiH, uiFlags, hasUiMask;
};
ByteAddressBuffer uiMask : register(t6);
RWTexture2D<float> hudHistory : register(u2);

bool nativeUiAt(uint2 p) {
    bool nativeUi = false;
    [branch] if (hasUiMask != 0 && uiW > 0 && uiH > 0) {
        uint2 u = min(uint2((float2(p) + 0.5) * float2(uiW, uiH) / float2(workW, workH)),
                      uint2(uiW, uiH) - 1u);
        uint wordIndex = u.y * ((uiW + 15u) >> 4u) + (u.x >> 4u);
        uint uiClass = (uiMask.Load(wordIndex * 4u) >> ((u.x & 15u) * 2u)) & 3u;
        nativeUi = uiClass >= 2u;
    }
    return nativeUi;
}

// No RGB vote is possible here. Only carry a native lock across a dropout.
bool colorlessHud(uint2 p, float2 mv, bool nativeUi) {
    float age = 0;
    [branch] if (uiHistory != 0) {
        age = resetHud != 0 ? 0.0 : hudHistory[p];
        age = nativeUi ? 0.625 : saturate(age - (dot(mv,mv) >= 0.25 * 0.25 ? 0.016 : 0.0));
        hudHistory[p] = age;
    }
    return age > 0.5;
}
)hlsl";

// All motion is current-to-previous in working pixels. Depth stays in the
// source's reversed-infinite domain until the final write.
inline constexpr char fuseShader[] = R"hlsl(
ByteAddressBuffer cells : register(t0);
Texture2D<float4> currentColor : register(t1);
Texture2D<float4> previousColor : register(t2);
Texture2D<float2> flow : register(t3);
ByteAddressBuffer sparseIndexMap : register(t4);
ByteAddressBuffer sparseBg : register(t5);
RWTexture2D<float2> motion : register(u0);
RWTexture2D<float> depth : register(u1);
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

float crossColorCost(float3 color, int2 center, int2 first, int2 last) {
    float3 average = 0;
    [unroll] for (int i = 0; i < 5; ++i) {
        int2 q = clamp(center + taps[i], first, last);
        average += currentColor.Load(int3(q, 0)).rgb;
    }
    return dot(abs(color - average * 0.2), rgbWeights);
}

int2 cellCenter(int2 gridCell) {
    gridCell = clamp(gridCell, int2(0, 0), int2(gridW, gridH) - 1);
    return int2((float2(gridCell) + 0.5) * float2(workW, workH) / float2(gridW, gridH));
}

float spatialColorCost(float3 color, int2 gridCell) {
    return crossColorCost(color, cellCenter(gridCell), int2(0, 0), int2(workW, workH) - 1);
}

uint sparseSlotAt(int2 gridCell) {
    gridCell = clamp(gridCell, int2(0, 0), int2(gridW, gridH) - 1);
    const uint index = gridCell.y * gridW + gridCell.x;
    const uint word = sparseIndexMap.Load((index & ~1u) * 2u);
    return (word >> ((index & 1u) * 16u)) & 65535u;
}

float selfWarp5(int2 gridCell, float2 mv) {
    const int2 cPos = cellCenter(gridCell);
    const float2 warped = float2(cPos) + mv;
    const int2 last = int2(workW, workH) - 1;
    // The extrema of the entire cross must be in view. Clamped previous
    // samples cannot establish that a near cell is contaminated.
    float cost = 0.0;
    [branch] if (all(warped >= 1.0) && all(warped <= float2(last) - 1.0)) {
        float3 current = 0, prior = 0;
        [unroll] for (int tap = 0; tap < 5; ++tap) {
            current += currentColor.Load(int3(clamp(cPos + taps[tap], int2(0, 0), last), 0)).rgb;
            float2 uv = (warped + float2(taps[tap]) + 0.5) / float2(workW, workH);
            prior += previousColor.SampleLevel(linearClamp, uv, 0).rgb;
        }
        cost = dot(abs((current - prior) * 0.2), rgbWeights);
    }
    return cost;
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
    // A pixel belongs to the half-open quadrant containing its centre (p + 0.5).
    const float2 size = float2(workW, workH) / (2.0 * float2(gridW, gridH));
    const float2 origin = (2 * gridCell + int2(quadrant & 1u, quadrant >> 1u)) * size;
    const int2 lastPixel = int2(workW, workH) - 1;
    const int2 first = clamp(int2(ceil(origin - 0.5)), int2(0, 0), lastPixel);
    const int2 last = clamp(int2(ceil(origin + size - 0.5)) - 1, first, lastPixel);
    return crossColorCost(color, int2(origin + 0.5 * size), first, last);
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
    // A newly exposed surface can have neither a valid warp nor the nearest
    // cell. Keep distance to a weak tie-break (~one 8-bit level per step).
    return visible ? spatial + 0.02 * distance
                   : spatial + 0.004 * distance + 0.10 * min(temporal, 0.15);
}
)hlsl"
R"hlsl(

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
    [branch] if (sparseCount != 0) sparseSlot = sparseSlotAt(center);
    const bool haveSparse = sparseSlot != 0 && sparseSlot <= sparseCount;
    bool selectedSparse = false;
    if ((!interior || haveSparse) && hasColor != 0) {
        float3 colors[9];
        [unroll] for (int tap = 0; tap < 9; ++tap) {
            int2 q = clamp(p + taps[tap], int2(0, 0), int2(workW, workH) - 1);
            colors[tap] = currentColor.Load(int3(q, 0)).rgb;
        }
        const float3 localColor = (colors[0] + colors[1] + colors[2] + colors[3] + colors[4]) * 0.2;
        float temporal[9];
        float3 cells9[9];
        float bestT = 1.0;
        float farDepth = 1.0, nearDepth = 0.0, distanceToFar = 3.0;
        float2 nearMv = 0, farMv = 0;
        int2 farCell = center;
        [loop] for (int warp = 0; warp < 9; ++warp) {
            const int2 offset = cellOffsets[warp];
            const float3 candidateValue = cell(center + offset);
            cells9[warp] = candidateValue;
            float tCost = voteRgb(p, candidateValue.xy, colors);
            temporal[warp] = tCost;
            bestT = min(bestT, tCost);
            if (candidateValue.z > nearDepth) {
                nearDepth = candidateValue.z;
                nearMv = candidateValue.xy;
            }
            const float distance = abs(offset.x) + abs(offset.y);
            if (candidateValue.z < farDepth || (candidateValue.z == farDepth && distance < distanceToFar)) {
                farDepth = candidateValue.z;
                farMv = candidateValue.xy;
                farCell = center + offset;
                distanceToFar = distance;
            }
        }
        const float depthBand = max(3.0 / 65535.0, 0.08 * nearDepth);
        const bool hasDepthJump = nearDepth - farDepth > depthBand;
        const float motionJumpPx = 4.0 * float(workW) / 3840.0;
        const bool highMotionJump = dot(nearMv - farMv, nearMv - farMv) > motionJumpPx * motionJumpPx;
        float3 camera = 0;
        if (useCamCandidate != 0 && hasDepthJump)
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
        const bool foregroundQuadrant = haveSparse && ((mask & (1u << quadrant)) != 0u);
        int selectedIndex = 4;
        [loop] for (int candidate = 0; candidate < 9; ++candidate) {
            float tCost = temporal[candidate];
            if (visible && tCost > bestT + 0.025) continue;
            int2 offset = cellOffsets[candidate];
            int2 gridCell = center + offset;
            float dist = abs(offset.x) + abs(offset.y);
            float sCost = spatialColorCost(localColor, gridCell);
            const float3 candVal = cells9[candidate];
            const bool candNear = candVal.z > farDepth + depthBand;
            float nearPrior = 0.0;
            [branch] if (!visible && hasDepthJump && candNear) {
                uint slot = 0;
                [branch] if (sparseCount != 0) slot = sparseSlotAt(gridCell);
                bool contaminated = slot != 0 && slot <= sparseCount;
                [branch] if (!contaminated) contaminated = selfWarp5(gridCell, candVal.xy) > 0.06;
                // A dilated near sample can sit on background RGB. Floor that
                // false match once, without stacking a second motion penalty.
                if (contaminated) sCost = max(sCost, 0.12);
                else if (highMotionJump && !foregroundQuadrant) nearPrior = 0.045;
            }
            float score = bilateralScore(visible, sCost, tCost, dist) + nearPrior;
            float temporalScore = tCost + 0.015 * dist;
            if (score < bestScore || (score == bestScore && temporalScore < bestTemporalScore)) {
                bestScore = score;
                bestTemporalScore = temporalScore;
                selectedIndex = candidate;
            }
        }
        selected = cells9[selectedIndex];
        bool selectedCamera = false;
        if (haveCamera && (!visible || cameraT <= bestT + 0.025)) {
            // Match the current colour against the cell supplying the far
            // depth. The analytic vector and that depth win or lose together.
            const float score = bilateralScore(visible, spatialColorCost(localColor, farCell), cameraT, distanceToFar);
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
            const float score = bilateralScore(visible, sparseColorCost(localColor, center, quadrant, mask),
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

    const bool nativeUi = nativeUiAt(p);
    bool hud = false;
    if (hasColor == 0) {
        hud = colorlessHud(p, geometric.xy, nativeUi);
    } else if (nativeUi) {
        hudHistory[p] = 0.625;
        hud = true;
    } else {
        // Either motion can follow the moving background at a stationary rim.
        // Accumulate HUD evidence only when both warps contradict the pixel.
        const float selectedSq = dot(selected.xy, selected.xy);
        const float geometricSq = dot(geometric.xy, geometric.xy);
        bool contradiction = false;
        [branch] if (min(selectedSq, geometricSq) > 1.5 * 1.5) {
            const float yCur = dot(currentColor.Load(int3(p, 0)).rgb, lumaWeights);
            const float still = abs(yCur - dot(previousColor.Load(int3(p, 0)).rgb, lumaWeights));
            [branch] if (still < 0.01) {
                const float threshold = 4.0 * still + 0.01;
                contradiction = abs(yCur - previousLuma(float2(p) + selected.xy)) > threshold;
                [branch] if (contradiction && any(selected.xy != geometric.xy))
                    contradiction = abs(yCur - previousLuma(float2(p) + geometric.xy)) > threshold;
            }
        }
        // Hold a real HUD while both estimates are stationary.
        const bool moving = max(selectedSq, geometricSq) >= 0.25 * 0.25;
        float previous = resetHud != 0 ? 0.0 : hudHistory[p];
        float age = saturate(previous + (contradiction ? 0.125 : (moving ? -0.016 : 0.0)));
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

// FG only. The inputs already contain half-precision motion and normal-Z depth.
inline constexpr char cleanShader[] = R"hlsl(
Texture2D<float2> rawMotion : register(t1);
Texture2D<float> rawDepth : register(t2);
RWTexture2D<float2> motion : register(u0);
RWTexture2D<float> depth : register(u1);

float3 pairAt(int2 p) {
    return float3(rawMotion.Load(int3(p, 0)), rawDepth.Load(int3(p, 0)));
}

bool sameLayer(float3 a, float3 b) {
    float2 delta = a.xy - b.xy;
    // Compare relative inverse depth, accounting for the FG normal-Z mapping.
    float zBand = max(0.0001, 0.08 * (1000.0 / 999.9 - min(a.z, b.z)));
    return dot(delta, delta) <= 0.75 * 0.75 && abs(a.z - b.z) <= zBand;
}

// Only unchanged pairs without opposite axial support need the wider ring.
void cleanPair(int2 p, inout float3 c, out bool checkRing) {
    checkRing = false;
    int2 lo = max(p - 1, int2(0, 0));
    int2 hi = min(p + 1, int2(workW, workH) - 1);
    float3 l = pairAt(int2(lo.x, p.y)), r = pairAt(int2(hi.x, p.y));
    uint support = uint(sameLayer(c, l)) + uint(sameLayer(c, r));
    [branch] if (support == 2) return;

    float3 u = pairAt(int2(p.x, lo.y)), d = pairAt(int2(p.x, hi.y));
    uint vertical = uint(sameLayer(c, u)) + uint(sameLayer(c, d));
    [branch] if (vertical == 2) return;
    checkRing = true;
    support += vertical;
    // Two axial neighbours preserve a line or a square corner. A tooth
    // sticking out of a flat edge has only one, even with two rear diagonals.
    [branch] if (support >= 2) return;

    // Three agreeing axial neighbours must include an opposite pair.
    // Require a majority of the full ring before copying a discrete sample.
    float3 candidate = sameLayer(l, r) ? l : u;
    uint votes = uint(sameLayer(candidate, l)) + uint(sameLayer(candidate, r))
               + uint(sameLayer(candidate, u)) + uint(sameLayer(candidate, d));
    if (votes < 3) return;
    votes += uint(sameLayer(candidate, pairAt(lo))) + uint(sameLayer(candidate, pairAt(hi)))
           + uint(sameLayer(candidate, pairAt(int2(lo.x, hi.y))))
           + uint(sameLayer(candidate, pairAt(int2(hi.x, lo.y))));
    if (votes >= 5) {
        c = candidate;
        checkRing = false;
    }
}

void cleanRing(int2 p, inout float3 c) {
    const int2 lo = max(p - 2, int2(0, 0));
    const int2 hi = min(p + 2, int2(workW, workH) - 1);
    const float3 l = pairAt(int2(lo.x, p.y)), r = pairAt(int2(hi.x, p.y));
    const float3 u = pairAt(int2(p.x, lo.y)), d = pairAt(int2(p.x, hi.y));
    // Seven votes require three axial votes, including one opposite pair.
    const float3 candidate = sameLayer(l, r) ? l : u;
    [branch] if (sameLayer(c, candidate)) return;
    const int4 axial = int4(sameLayer(candidate,l), sameLayer(candidate,r),
                            sameLayer(candidate,u), sameLayer(candidate,d));
    int votes = axial.x + axial.y + axial.z + axial.w;
    [branch] if (votes < 3) return;
    const int4 diagonal = int4(sameLayer(candidate,pairAt(lo)), sameLayer(candidate,pairAt(hi)),
                               sameLayer(candidate,pairAt(int2(lo.x,hi.y))),
                               sameLayer(candidate,pairAt(int2(hi.x,lo.y))));
    votes += diagonal.x + diagonal.y + diagonal.z + diagonal.w;
    [branch] if (votes < 7) return;
    // A 2px line end and the corner of a 2x3 speck have the same 7/8 ring.
    // Only in that tie, follow the single dissenting tap for one more step.
    [branch] if (votes == 7) {
        const int2 step = axial.xz - axial.yw + (diagonal.x - diagonal.y) * int2(1,1)
                         + (diagonal.z - diagonal.w) * int2(1,-1);
        const int2 end = p + 3*step;
        [branch] if (all(end >= 0) && all(end < int2(workW, workH))) {
            if (sameLayer(c, pairAt(p+step)) && sameLayer(c, pairAt(p+2*step)) &&
                sameLayer(c, pairAt(end))) return;
        }
    }
    c = candidate;
}

[numthreads(8, 8, 1)]
void main(uint3 thread : SV_DispatchThreadID) {
    if (thread.x >= workW || thread.y >= workH) return;
    float3 result = pairAt(thread.xy);
    // At small extents a confirmed glyph may cover just one output pixel.
    // Keep its pair even during the short dropout grace period.
    bool locked = false;
    [branch] if (all(result == 0.0)) {
        [branch] if (hasUiMask != 0u) locked = nativeUiAt(thread.xy);
        else if ((uiHistory & 2u) != 0u) locked = hudHistory[thread.xy] > 0.5;
    }
    [branch] if (!locked) {
        bool checkRing;
        cleanPair(thread.xy, result, checkRing);
        [branch] if (checkRing && !all(result == 0.0)) cleanRing(thread.xy, result);
    }
    motion[thread.xy] = result.xy;
    depth[thread.xy] = result.z;
}
)hlsl";

} // namespace veyra::pipeline::aux
