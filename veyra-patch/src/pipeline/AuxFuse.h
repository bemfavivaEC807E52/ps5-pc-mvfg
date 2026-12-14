#pragma once

namespace veyra::pipeline::aux {

// Common to unpack, fuse and clean. A colourless FG call uses unpack, while
// the NR pass normally runs fuse without an RGB pair.
// AUX_ALIGNED selects the fuse permutation for a VGA5.4 frame. With it off,
// every shader is the VGA5.3 source token for token.
inline constexpr char auxShaderCommon[] = R"hlsl(
cbuffer Params : register(b0) {
    uint workW, workH, gridW, gridH, renderW, renderH;
    float sourceNear;
    uint useFlow, resetHud, hasColor;
    uint sparseCount, uiHistory;
    float4 camRow0, camRow1, camRow2;
    float2 camScale;
    uint useCamCandidate;
    uint sparseMaskMode;
    uint uiW, uiH, uiFlags, hasUiMask;
#if AUX_ALIGNED
    // The centre of render texel (i, j) samples the unjittered image at
    // (i + 0.5, j + 0.5) + jitterPx.
    float2 jitterPx;
#endif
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

// A working-pixel position in the source lattice, moved to where the jittered
// texels sampled the displayed image.
#if AUX_ALIGNED
#define ALIGNED(position) ((position) + jitterPx * float2(workW, workH) / float2(renderW, renderH))
#else
#define ALIGNED(position) (position)
#endif

int2 cellCenter(int2 gridCell) {
    gridCell = clamp(gridCell, int2(0, 0), int2(gridW, gridH) - 1);
    return int2(ALIGNED((float2(gridCell) + 0.5) * float2(workW, workH) / float2(gridW, gridH)));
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

// The reference cross stays inside the half-open sub-cell containing p + 0.5.
float subcellColorCost(float3 color, int2 index, float2 size) {
    const float2 origin = ALIGNED(index * size);
    const int2 lastPixel = int2(workW, workH) - 1;
    const int2 first = clamp(int2(ceil(origin - 0.5)), int2(0, 0), lastPixel);
    const int2 last = clamp(int2(ceil(origin + size - 0.5)) - 1, first, lastPixel);
    return crossColorCost(color, int2(origin + 0.5 * size), first, last);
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
    const float2 size = float2(workW, workH) / (2.0 * float2(gridW, gridH));
    return subcellColorCost(color, 2 * gridCell + int2(quadrant & 1u, quadrant >> 1u), size);
}

// A displaced rim can mark a whole column of skin as background. Pick the
// most distant other background bit, and the closest marked foreground bit.
float sparseColorCost16(float3 color, int2 gridCell, uint2 sub, uint bits, bool foreground, out int distanceSq) {
    int2 reference = int2(sub);
    int best = foreground ? 19 : -1;
    [loop] while (bits) {
        const uint bit = firstbitlow(bits);
        const int2 pos = int2(bit & 3u, bit >> 2u);
        const int2 delta = pos - int2(sub);
        const int dist = delta.x * delta.x + delta.y * delta.y;
        if (foreground ? dist < best : dist > best) {
            best = dist;
            reference = pos;
            if (foreground && dist == 0) break;
        }
        bits &= bits - 1u;
    }
    distanceSq = best;
    const float2 size = float2(workW, workH) / (4.0 * float2(gridW, gridH));
    return subcellColorCost(color, 4 * gridCell + reference, size);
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

)hlsl"
R"hlsl(
#if AUX_ALIGNED
// The exporter reads mask sample k from depth texel floor((k + 0.5) * render /
// (4 * grid)). At 1984 wide that skips one texel in 31, so the lattice is
// taken from the same integers and not from the nominal quarter-cell grid.
int2 maskTexel(int2 k) {
    return int2((2u * uint2(k) + 1u) * uint2(renderW, renderH) / (8u * uint2(gridW, gridH)));
}

// The last mask sample whose texel index is at most m, or 0 when none is.
int2 maskSampleAtOrBefore(int2 m) {
    const int2 numerator = 8 * int2(gridW, gridH) * (m + 1) - int2(renderW, renderH) - 1;
    return int2(uint2(max(numerator, 0)) / (2u * uint2(renderW, renderH)));
}

// The depth layer the hardware saw at one mask sample: a sparse cell labels
// each of its texels, a plain cell holds one surface.
float3 samplePair(int2 k) {
    const int2 gridCell = k >> 2;
    float3 pair = cell(gridCell);
    uint slot = 0;
    [branch] if (sparseCount != 0) slot = sparseSlotAt(gridCell);
    [branch] if (slot != 0 && slot <= sparseCount) {
        const uint2 words = sparseBg.Load2((slot - 1u) * 12u + 4u);
        const uint bit = uint(k.y & 3) * 4u + uint(k.x & 3);
        if (((words.y >> (16u + bit)) & 1u) == 0u) {
            const int2 mv = int2(asint(words.x << 16u) >> 16, asint(words.x) >> 16);
            pair = float3(float2(mv) * (float2(workW, workH) / (16.0 * float2(renderW, renderH))),
                          (words.y & 65535u) / 65535.0);
        }
    }
    return pair;
}

bool sameSurface(float3 a, float3 b, float tolSq) {
    const float2 delta = a.xy - b.xy;
    return abs(a.z - b.z) <= max(3.0 / 65535.0, 0.08 * max(a.z, b.z)) && dot(delta, delta) < tolSq;
}

// The exporter makes a cell sparse when its closest and farthest samples
// differ by more than max(8%, 0.0005) in depth and 1.5 render pixels in
// motion. A plain cell therefore holds no texel of a surface this far from
// its own. The limits are 1.5x wider to cover slope and motion gradient
// across one cell.
bool splitByExporter(float3 a, float3 b) {
    const float2 delta = (a.xy - b.xy) * float2(renderW, renderH) / float2(workW, workH);
    return abs(a.z - b.z) > max(0.12 * max(a.z, b.z), 0.0008) && dot(delta, delta) > 2.5 * 2.5;
}

// k0 and k1 are the mask samples around the pixel centre in the aligned
// lattice. When all four carry one surface, and each neighbouring cell is
// either that surface or split from it by the exporter, no plain cell can hide
// a second layer and the pixel takes the hardware pair without a colour vote.
// Sky is never split by the exporter, so a sky neighbour leaves it to the vote.
bool certifiedLayer(int2 k0, int2 k1, float2 weight, int2 center, out float3 pair) {
    const float3 p00 = samplePair(k0), p10 = samplePair(int2(k1.x, k0.y));
    const float3 p01 = samplePair(int2(k0.x, k1.y)), p11 = samplePair(k1);
    pair = lerp(lerp(p00, p10, weight.x), lerp(p01, p11, weight.x), weight.y);
    float speedSq = 0.0;
    bool sky = false;
    [loop] for (int i = 0; i < 9; ++i) {
        const float3 value = cell(center + cellOffsets[i]);
        speedSq = max(speedSq, dot(value.xy, value.xy));
        sky = sky || value.z <= 0.0;
    }
    // The interior path's allowance for a perspective ramp on one surface.
    const float cap = max(0.75, 2.5 * float(workW) / 3840.0);
    const float tolSq = clamp(0.05 * 0.05 * speedSq, 0.75 * 0.75, cap * cap);
    bool certified = !sky && sameSurface(p00, p10, tolSq) && sameSurface(p00, p01, tolSq) &&
                     sameSurface(p00, p11, tolSq);
    [loop] for (int n = 0; n < 9 && certified; ++n) {
        const float3 value = cell(center + cellOffsets[n]);
        certified = sameSurface(value, p00, tolSq) || splitByExporter(value, p00);
    }
    return certified;
}
#endif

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
    const bool mask16Mode = (sparseMaskMode & 1u) != 0u;
    // At 4K the live grid has exactly eight pixels per cell. Form the
    // ratio first so reciprocal rounding cannot shift an FP16 ramp by a bin.
    precise float2 gridScale = float2(gridW, gridH) / float2(workW, workH);
    precise float2 gridPos = mask16Mode ? (float2(p) + 0.5) * gridScale :
        (float2(p) + 0.5) * float2(gridW, gridH) / float2(workW, workH);
#if AUX_ALIGNED
    // A VGA5.4 frame states where its texels sampled the displayed image.
    // Place the pixel in that lattice, between the mask samples k0 and k1.
    const float2 texelPos = (float2(p) + 0.5) * float2(renderW, renderH) / float2(workW, workH) - jitterPx;
    const int2 lastSample = 4 * int2(gridW, gridH) - 1;
    const int2 k0 = min(maskSampleAtOrBefore(int2(floor(texelPos - 0.5))), lastSample);
    const int2 k1 = min(k0 + 1, lastSample);
    const float2 firstTexel = float2(maskTexel(k0)) + 0.5;
    const float2 bracket = saturate((texelPos - firstTexel) / max(float2(maskTexel(k1)) + 0.5 - firstTexel, 1.0));
    const int2 nearest = int2(bracket.x < 0.5 ? k0.x : k1.x, bracket.y < 0.5 ? k0.y : k1.y);
    gridPos -= jitterPx * float2(gridW, gridH) / float2(renderW, renderH);
#endif
    float2 g = gridPos - 0.5;
    int2 lo = int2(floor(g));
#if AUX_ALIGNED
    int2 center = nearest >> 2;
#else
    int2 center = int2(floor(g + 0.5));
#endif
    float2 f = frac(g);
    float3 a = cell(lo), b = cell(lo + int2(1, 0));
    float3 c = cell(lo + int2(0, 1)), d = cell(lo + 1);
    float3 low = min(min(a, b), min(c, d));
    float3 high = max(max(a, b), max(c, d));
    float3 spread = high - low;
    const bool sparseTruncated = (sparseMaskMode & 2u) != 0u;
    bool depthInterior = spread.z <= max(3.0 / 65535.0, 0.08 * high.z);
    // Perspective produces a smooth velocity ramp even on a single plane.
    // Compare squared lengths to avoid a square root on every working pixel.
    float motionTolSq = 0.75 * 0.75;
    if (mask16Mode && depthInterior) {
        const float speedSq = max(max(dot(a.xy,a.xy), dot(b.xy,b.xy)),
                                  max(dot(c.xy,c.xy), dot(d.xy,d.xy)));
        const float cap = max(0.75, 2.5 * float(workW) / 3840.0);
        motionTolSq = clamp(0.05 * 0.05 * speedSq, motionTolSq, cap * cap);
    }
    bool interior = dot(spread.xy, spread.xy) < motionTolSq && depthInterior;
    float3 geometric = interior ? lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y) : cell(center);
    float3 selected = geometric;
    uint sparseSlot = 0;
    [branch] if (sparseCount != 0) sparseSlot = sparseSlotAt(center);
    const bool haveSparse = sparseSlot != 0 && sparseSlot <= sparseCount;
    // The render mask can jitter relative to HDMI, and a sky edge may
    // have no sparse entry. Verify both against the displayed colours.
    const bool needsVote = !interior || haveSparse;
    bool selectedSparse = false;
#if AUX_ALIGNED
    // With a known lattice and a complete map the hardware layer is exact
    // away from a silhouette. Only the band it cannot resolve is voted on.
    bool certified = false;
    [branch] if (!sparseTruncated && needsVote && hasColor != 0) {
        float3 hardware;
        certified = certifiedLayer(k0, k1, bracket, center, hardware);
        if (certified) selected = hardware;
    }
    [branch] if (needsVote && !certified && hasColor != 0) {
#else
    [branch] if (needsVote && hasColor != 0) {
#endif
        float3 colors[9];
        [unroll] for (int tap = 0; tap < 9; ++tap) {
            int2 q = clamp(p + taps[tap], int2(0, 0), int2(workW, workH) - 1);
            colors[tap] = currentColor.Load(int3(q, 0)).rgb;
        }
        const float3 crossColor = (colors[0] + colors[1] + colors[2] + colors[3] + colors[4]) * 0.2;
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
        uint2 sub = 0;
        bool foregroundSubcell = false;
        [branch] if (haveSparse) {
            const uint2 words = sparseBg.Load2((sparseSlot - 1u) * 12u + 4u);
            const int2 mv = int2(asint(words.x << 16u) >> 16, asint(words.x) >> 16);
            sparse = float3(float2(mv) * (float2(workW, workH) / (16.0 * float2(renderW, renderH))),
                            (words.y & 65535u) / 65535.0);
            mask = words.y >> 16u;
            if (mask16Mode) {
#if AUX_ALIGNED
                sub = uint2(nearest & 3);
#else
                const float2 cellFrac = gridPos - float2(center);
                sub = uint2(clamp(floor(cellFrac * 4.0), 0.0, 3.0));
#endif
                foregroundSubcell = ((mask >> (sub.y * 4u + sub.x)) & 1u) != 0u;
            } else {
                const bool2 bottomRight = frac(g + 0.5) >= 0.5;
                quadrant = uint(bottomRight.x) | (uint(bottomRight.y) << 1u);
                foregroundSubcell = (mask & (1u << quadrant)) != 0u;
            }
            sparseT = voteRgb(p, sparse.xy, colors);
            bestT = min(bestT, sparseT);
        }

        // Within the visible temporal band, use the matching current colour
        // to keep smooth silhouettes stable. When the warp is unreliable,
        // pick the current surface with only a capped temporal contribution.
        bool visible = bestT < 0.05;
        const bool sparseEligible = haveSparse && (!visible || sparseT <= bestT + 0.025);
        // At an exposed rim a cross can include the moving limb. Give the
        // centre more weight for all candidates but retain all five taps.
        const float3 localColor = mask16Mode && haveSparse && !visible ?
            lerp(crossColor, colors[0], 0.5) : crossColor;
        float backgroundCost = 0.0, foregroundCost = 0.0;
        const bool pureGrid = mask16Mode && !sparseTruncated && farDepth > 0.0;
        bool confirmedNear = pureGrid && !haveSparse && cells9[4].z > farDepth + depthBand;
        [branch] if (mask16Mode && sparseEligible) {
            // Never score the background against the pixel's own 2x2 box.
            const uint others = ~mask & 0xffffu & ~(1u << (sub.y * 4u + sub.x));
            const bool haveReference = others != 0u || (hasDepthJump && any(farCell != center));
            int distanceSq;
            [branch] if (others) backgroundCost = sparseColorCost16(localColor, center, sub, others, false, distanceSq);
            else if (haveReference) backgroundCost = spatialColorCost(localColor, farCell);
            [branch] if ((!visible || !haveReference) && mask != 0u) {
                foregroundCost = sparseColorCost16(localColor, center, sub, mask, true, distanceSq);
                // With only one background bit and no far neighbour, leave
                // the colour vote tied instead of sampling the centre again.
                if (!haveReference) backgroundCost = foregroundCost;
                // Jitter can displace a moving rim by one sub-cell. A similar
                // colour further out on a textured wall cannot extend it.
                const float2 primary = cells9[4].xy;
                confirmedNear = foregroundSubcell || (distanceSq <= 2 &&
                    dot(primary,primary) > motionJumpPx * motionJumpPx && foregroundCost + 0.012 < backgroundCost);
            }
        }
)hlsl"
R"hlsl(
        float bestScore = 2.0;
        float bestTemporalScore = 2.0;
        int selectedIndex = 4;
        [loop] for (int candidate = 0; candidate < 9; ++candidate) {
            float tCost = temporal[candidate];
            if (visible && tCost > bestT + 0.025) continue;
            int2 offset = cellOffsets[candidate];
            int2 gridCell = center + offset;
            float dist = abs(offset.x) + abs(offset.y);
            float sCost = spatialColorCost(localColor, gridCell);
            if (candidate == 4 && !visible && haveSparse && confirmedNear) sCost = foregroundCost;
            const float3 candVal = cells9[candidate];
            const bool candNear = candVal.z > farDepth + depthBand;
            float nearPrior = 0.0;
            [branch] if (!visible && hasDepthJump && candNear && !(candidate == 4 && confirmedNear)) {
                uint slot = 0;
                [branch] if (sparseCount != 0) slot = sparseSlotAt(gridCell);
                bool contaminated = slot != 0 && slot <= sparseCount;
                // A complete VGA5 map already distinguishes a pure surface
                // from a dilated mixed cell. Rotation alone can fail selfWarp5.
                [branch] if (!contaminated && !pureGrid) contaminated = selfWarp5(gridCell, candVal.xy) > 0.06;
                // A dilated near sample can sit on background RGB. Floor that
                // false match once, without stacking a second motion penalty.
                if (contaminated) sCost = max(sCost, 0.12);
                else if (highMotionJump && !foregroundSubcell && !confirmedNear) nearPrior = 0.045;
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
        if (sparseEligible) {
            // The mask breaks colour ties. A failed warp on a rotating
            // surface makes the jittered mask less reliable, not more.
            float sCost, prior;
            [branch] if (mask16Mode) {
                sCost = backgroundCost;
                prior = visible ? (foregroundSubcell ? 0.035 : -0.020)
                                : (foregroundSubcell ? 0.025 : -0.010);
            } else {
                sCost = sparseColorCost(localColor, center, quadrant, mask);
                prior = foregroundSubcell ? 0.045 : -0.015;
            }
            const float score = bilateralScore(visible, sCost, sparseT, 0.0) + prior;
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
