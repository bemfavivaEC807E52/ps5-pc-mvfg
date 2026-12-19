#pragma once

namespace veyra::pipeline::aux {

// Common to unpack, fuse and clean. A colourless FG call uses unpack, while
// the NR pass normally runs fuse without an RGB pair.
// AUX_ALIGNED selects the fuse permutation for frames with TAA jitter.
inline constexpr char auxShaderCommon[] = R"hlsl(
cbuffer Params : register(b0) {
    uint workW, workH, gridW, gridH, renderW, renderH;
    float sourceNear;
    uint useFlow, resetHud, hasColor;
    uint sparseCount, uiHistory;
    float4 camRow0, camRow1, camRow2;
    float2 camScale;
    uint useCamCandidate;
    // mask16, unbounded truncation, ranked truncation, sky-only
    // truncation, FG rim protection (bits 0..4).
    uint sparseMaskMode;
    uint uiW, uiH, uiFlags, hasUiMask;
#if AUX_ALIGNED
    // The centre of render texel (i, j) samples the unjittered image at
    // (i + 0.5, j + 0.5) + jitterPx.
    float2 jitterPx;
    // Squared render-pixel motion difference beyond which the exporter is
    // known to have split a cell: 2.5^2 for a complete map.
    float splitSq;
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

// The cell whose closest and farthest samples the exporter took from texel t.
int2 texelCell(int2 t) {
    return int2((uint2(t + 1) * uint2(gridW, gridH) - 1u) / uint2(renderW, renderH));
}

bool sparseAt(int2 gridCell, out uint slot) {
    slot = 0;
    [branch] if (sparseCount != 0) slot = sparseSlotAt(gridCell);
    return slot != 0 && slot <= sparseCount;
}

// The cell that labels texel t for a pixel at texelPos, the place of the
// label in that cell's mask, and the texel the label was read from. A plain
// cell holds one surface across the texels it scanned. In a sparse cell the
// label is the bit of the sample that read t, or of the nearer sample beside
// a texel none read: the earlier one before the texel's centre. At 1984 wide
// the last sample of almost every second cell reads the next cell's first
// texel: that bit labels the texel when both cells are sparse, and the
// texel's own cell labels it with its nearest sample when only it is.
bool texelHome(int2 t, float2 texelPos, out int2 home, out int2 sub, out uint slot, out int2 source) {
    home = texelCell(t);
    const int2 before = maskSampleAtOrBefore(t);
    const int2 k = min(before + int2((maskTexel(before) < t) & (texelPos >= float2(t) + 0.5)),
                       4 * int2(gridW, gridH) - 1);
    const int2 reader = k >> 2;
    [branch] if (any(reader != home)) {
        uint homeSlot, readerSlot;
        if (sparseAt(home, homeSlot) && sparseAt(reader, readerSlot)) home = reader;
    }
    const bool mixed = sparseAt(home, slot);
    sub = mixed ? clamp(k - 4 * home, 0, 3) : 0;
    source = mixed ? maskTexel(4 * home + sub) : t;
    return mixed;
}

// The depth layer the hardware saw at one texel, and the slot of the sparse
// cell that labels it, or zero for a plain cell.
float3 texelPair(int2 t, float2 texelPos, out int2 home, out int2 source, out uint slot) {
    int2 sub;
    const bool mixed = texelHome(t, texelPos, home, sub, slot, source);
    float3 pair = cell(home);
    [branch] if (mixed) {
        const uint2 words = sparseBg.Load2((slot - 1u) * 12u + 4u);
        if (((words.y >> (16u + uint(sub.y * 4 + sub.x))) & 1u) == 0u) {
            const int2 mv = int2(asint(words.x << 16u) >> 16, asint(words.x) >> 16);
            pair = float3(float2(mv) * (float2(workW, workH) / (16.0 * float2(renderW, renderH))),
                          (words.y & 65535u) / 65535.0);
        }
    } else slot = 0u;
    return pair;
}

// Two depths the exporter does not tell apart.
bool oneBand(float3 a, float3 b) {
    return abs(a.z - b.z) <= max(3.0 / 65535.0, 0.08 * max(a.z, b.z));
}

bool sameSurface(float3 a, float3 b, float tolSq) {
    const float2 delta = a.xy - b.xy;
    return oneBand(a, b) && dot(delta, delta) < tolSq;
}

// The exporter makes a cell sparse when its closest and farthest samples
// differ by more than max(8%, 0.0005) in depth and 1.5 render pixels in
// motion and, since VGA5.7, that much depth lies empty between the two sides
// of its mask. A plain cell therefore holds no second layer this far from its
// own; since VGA5.7 it may hold one surface that runs this far, which no mask
// could label. The limits are 1.5x wider to cover slope and motion gradient
// across one cell. A truncated map keeps the cells with the largest motion
// difference and states the smallest it kept in full, which splitSq carries.
float renderDiffSq(float2 a, float2 b) {
    const float2 delta = (a - b) * float2(renderW, renderH) / float2(workW, workH);
    return dot(delta, delta);
}

bool splitByExporter(float3 a, float3 b, float threshold) {
    return abs(a.z - b.z) > max(0.12 * max(a.z, b.z), 0.0008) && renderDiffSq(a.xy, b.xy) > threshold;
}

// Two steps of one line are alike when they differ by no more than half
// their mean: an edge beside a flat differs by all of it, and quantisation by
// 0.25 px. The result is the squared tolerance for either, 1.5x their mean,
// or zero.
float alikeSq(float2 step, float2 other) {
    const float2 sum = step + other, difference = step - other;
    return dot(difference, difference) <= 0.25 * dot(sum, sum) + 0.0625 ? 0.5625 * dot(sum, sum) : 0.0;
}

// A limb turning about a joint keeps one depth while its motion changes by
// a steady step from cell to cell. Each cell holds the motion of its closest
// texel, wherever in the cell that is, so the step from one cell to the next
// varies and is shortest across the limb's axis.
// first and second lie side by side on one line, with two cells before and
// two after them. Their difference is a step of a ramp on one surface, and
// not an edge between two, when it is no larger than the step beside it, or
// like the step beside it or the one after that. Only cells of this line
// and on this depth are heard: a ramp along another line says nothing here.
// The result is the squared tolerance for the pair.
float pairToleranceSq(float3 before2, float3 before, float3 first, float3 second, float3 after, float3 after2,
                      float tolSq) {
    const float2 step = second.xy - first.xy, back = first.xy - before.xy, on = after.xy - second.xy;
    const bool hasBack = oneBand(before, first), hasOn = oneBand(second, after);
    float widest = 0.0;
    if (hasBack) widest = max(dot(back, back), alikeSq(step, back));
    if (hasBack && oneBand(before2, before)) widest = max(widest, alikeSq(step, before.xy - before2.xy));
    if (hasOn) widest = max(widest, max(dot(on, on), alikeSq(step, on)));
    if (hasOn && oneBand(after, after2)) widest = max(widest, alikeSq(step, after2.xy - after.xy));
    const float cap = 16.0 * float(workW) / 3840.0;
    return max(tolSq, min(widest, cap * cap));
}

// Whether the cells at first and first + along, which hold a and b on one
// depth, are one step of a ramp or less. The rest of the line is loaded only
// for a pair that moves further apart than tolSq.
bool rampStep(int2 first, int2 along, float3 a, float3 b, float tolSq) {
    const float2 step = b.xy - a.xy;
    bool within = dot(step, step) < tolSq;
    [branch] if (!within)
        within = dot(step, step) < pairToleranceSq(cell(first - 2 * along), cell(first - along), a, b,
                                                   cell(first + 2 * along), cell(first + 3 * along), tolSq);
    return within;
}

// Whether the neighbours of the cell at centre on one line are its own
// surface: x for the one before it and y for the one after.
bool2 ownSurface(int2 centre, int2 along, float3 mid, float tolSq, out float3 before, out float3 after) {
    before = cell(centre - along);
    after = cell(centre + along);
    bool2 own = bool2(sameSurface(before, mid, tolSq), sameSurface(after, mid, tolSq));
    [branch] if ((!own.x && oneBand(before, mid)) || (!own.y && oneBand(after, mid))) {
        const float3 before2 = cell(centre - 2 * along), before3 = cell(centre - 3 * along);
        const float3 after2 = cell(centre + 2 * along), after3 = cell(centre + 3 * along);
        own = bool2(sameSurface(before, mid, pairToleranceSq(after2, after, mid, before, before2, before3, tolSq)),
                    sameSurface(after, mid, pairToleranceSq(before2, before, mid, after, after2, after3, tolSq)));
    }
    return own;
}

// The step from cell to cell on one line through mid, given which of its two
// neighbours are its own surface.
float2 lineGradient(float3 before, float3 mid, float3 after, bool2 own) {
    return own.x && own.y ? 0.5 * (after.xy - before.xy) :
        (own.y ? after.xy - mid.xy : (own.x ? mid.xy - before.xy : float2(0.0, 0.0)));
}

)hlsl"
R"hlsl(
// The displayed colour at the centre of texel t.
float3 texelColor(int2 t) {
    const float2 position = ALIGNED((float2(t) + 0.5) * float2(workW, workH) / float2(renderW, renderH));
    return currentColor.Load(int3(clamp(int2(position), int2(0, 0), int2(workW, workH) - 1), 0)).rgb;
}

// VGA5.6. The sparse cell in slot, at cellAt, lies on a depth edge and states
// what the exporter saw of its two layers' colours before the upscaler. A
// pixel is about to leave its own texel's layer for the other one, by
// evidence: how much closer its colour is to the other layer's reference
// than to its own. The result is whether the statement lets it.
// It speaks of the cell's own two layers, upper and lower, and of no third.
// Where colour does not tell them apart, two samples of one texture differ as
// one of each does, and the evidence must exceed two thirds of the distance
// between the two references.
// Where one layer is the darker, the order of two lumas survives any tone
// curve. The cell's mask labels sixteen texels. Those with no texel of the
// other layer beside them show a layer's own range: all of a layer's, when
// it has none such. If the darker layer's brightest lies below the brighter
// layer's darkest in the picture as well, the pixel leaves only from the
// other layer's half of that gap, where a texture on its own layer does not
// reach. If it does not, blur has mixed the two, and the two references must
// at least show the order the exporter saw.
bool hintAllows(uint slot, int2 cellAt, float upper, float lower, bool otherNear, float3 color, float3 own,
                float3 other, float evidence) {
    const uint3 entry = sparseBg.Load3((slot - 1u) * 12u);
    const uint hint = entry.x >> 30u;
    bool allowed = true;
    [branch] if (hint != 0u && oneBand(float3(0.0, 0.0, upper), float3(0.0, 0.0, cell(cellAt).z)) &&
                 oneBand(float3(0.0, 0.0, lower), float3(0.0, 0.0, (entry.z & 65535u) / 65535.0))) {
        [branch] if (hint == 3u) {
            allowed = evidence > (2.0 / 3.0) * dot(abs(own - other), rgbWeights);
        } else {
            // Every luma takes the sign that makes the other layer the darker.
            const float towards = (hint == 1u) == otherNear ? 1.0 : -1.0;
            const uint m = entry.z >> 16u;
            const uint l = ((m << 1u) & 0xeeeeu) | (m & 0x1111u), r = ((m >> 1u) & 0x7777u) | (m & 0x8888u);
            const uint u = ((m << 4u) & 0xfff0u) | (m & 0x000fu), d = ((m >> 4u) & 0x0fffu) | (m & 0xf000u);
            const uint innerNear = m & l & r & u & d, innerFar = ~(m | l | r | u | d) & 0xffffu;
            const uint used = (innerNear != 0u ? innerNear : m) | (innerFar != 0u ? innerFar : (~m & 0xffffu));
            float otherHigh = -1e9, ownLow = 1e9;
            [unroll] for (int k = 0; k < 16; ++k) {
                const float y = towards * dot(texelColor(maskTexel(4 * cellAt + int2(k & 3, k >> 2))), lumaWeights);
                const bool isOther = (((m >> uint(k)) & 1u) != 0u) == otherNear;
                const bool counted = ((used >> uint(k)) & 1u) != 0u;
                if (counted && isOther) otherHigh = max(otherHigh, y);
                if (counted && !isOther) ownLow = min(ownLow, y);
            }
            allowed = otherHigh > -1e8 && ownLow < 1e8 && ownLow - otherHigh > 0.012 ?
                towards * dot(color, lumaWeights) < 0.5 * (otherHigh + ownLow) :
                towards * dot(own - other, lumaWeights) > 0.012;
        }
    }
    return allowed;
}

// t0 and t1 are the texels whose centres lie around the pixel centre in the
// aligned lattice, and nearest is the one that holds it. The pixel takes the
// hardware layer of one of them, so no choice moves a silhouette further than
// the next texel. That layer is exact in a sparse cell, where the mask labels
// the texels. In a plain cell it is exact when each neighbouring cell is
// either the cell's own surface or split from it by the exporter, so that no
// second layer can hide. Sky samples can be missing from the map,
// so a sky neighbour leaves it to the vote. A neighbour is the cell's own surface
// within the tolerance of the line through the two.
bool certifiedLayer(int2 p, float2 texelPos, int2 t0, int2 t1, int2 nearest, float2 gridPos,
                    bool completeHere, float3 skyCam, out float3 pair) {
    int2 home, source;
    uint ownSlot;
    pair = texelPair(nearest, texelPos, home, source, ownSlot);
    // The first of the other three texels that lies on another depth: beside
    // the pixel's own, then above or below it, then diagonal.
    const int2 across = t0 + t1 - nearest;
    float3 otherPair = pair;
    int2 otherHome = home, otherSource = source;
    uint otherSlot = ownSlot;
    bool edge = false;
    [unroll] for (int i = 1; i < 4; ++i) {
        int2 h, s;
        uint slotAt;
        const float3 value = texelPair(int2((i & 1) ? across.x : nearest.x, (i & 2) ? across.y : nearest.y),
                                       texelPos, h, s, slotAt);
        if (!edge && abs(value.z - pair.z) > max(3.0 / 65535.0, 0.08 * max(value.z, pair.z))) {
            edge = true;
            otherPair = value;
            otherHome = h;
            otherSource = s;
            otherSlot = slotAt;
        }
    }
    [branch] if (edge) {
        // Across a depth edge the silhouette passes between two texel
        // centres. The pixel leaves its own texel's layer only for the
        // colour at the texel the other layer was read from.
        const float3 color = currentColor.Load(int3(p, 0)).rgb;
        const float3 own = texelColor(source), other = texelColor(otherSource);
        const float costOwn = dot(abs(color - own), rgbWeights), costOther = dot(abs(color - other), rgbWeights);
        bool leaves = costOther + 0.012 < costOwn;
        // VGA5.6: the pixel's own cell speaks for the edge if it is sparse,
        // and the other texel's if only that one is. A hint only ever keeps
        // the pixel where the hardware put it.
        const uint hintSlot = ownSlot != 0u ? ownSlot : otherSlot;
        [branch] if (leaves && hintSlot != 0u) {
            const bool otherNear = otherPair.z > pair.z;
            leaves = hintAllows(hintSlot, ownSlot != 0u ? home : otherHome, otherNear ? otherPair.z : pair.z,
                                otherNear ? pair.z : otherPair.z, otherNear, color, own, other, costOwn - costOther);
        }
        if (leaves) {
            pair = otherPair;
            home = otherHome;
            // Colour can move the sample to a different primary. The
            // centre's sky guarantee does not transfer across that edge.
            if (skyCam.z != 0.0) completeHere = renderDiffSq(cell(home).xy, skyCam.xy) > splitSq;
        }
    }
    const float3 mid = cell(home);
    float speedSq = 0.0;
    bool sky = false;
    [unroll] for (int n = 0; n < 9; ++n) {
        const float3 value = cell(home + cellOffsets[n]);
        speedSq = max(speedSq, dot(value.xy, value.xy));
        sky = sky || value.z <= 0.0;
    }
    // The interior path's allowance for a perspective ramp on one surface.
    const float cap = max(0.75, 2.5 * float(workW) / 3840.0);
    const float tolSq = clamp(0.05 * 0.05 * speedSq, 0.75 * 0.75, cap * cap);
    // A texel that is not on the far layer follows the primary's ramp, each
    // axis by the cells of its own row or column. On a truncated map the cell
    // may be one whose far layer was dropped, and the floor bounds what its
    // far texels lose only while they keep the cell's own motion.
    const float threshold = completeHere ? 6.25 : splitSq;
    const bool carried = completeHere && all(pair == mid);
    uint slot;
    const bool plain = !sparseAt(home, slot);
    bool certified = !sky;
    [branch] if (carried || (certified && plain)) {
        float3 l, r, u, d;
        const bool2 row = ownSurface(home, int2(1, 0), mid, tolSq, l, r);
        const bool2 column = ownSurface(home, int2(0, 1), mid, tolSq, u, d);
        if (carried) {
            const float2 offset = gridPos - (float2(home) + 0.5);
            pair.xy = mid.xy + lineGradient(l, mid, r, row) * offset.x + lineGradient(u, mid, d, column) * offset.y;
        }
        certified = certified && (!plain ||
            ((row.x || splitByExporter(l, mid, threshold)) && (row.y || splitByExporter(r, mid, threshold)) &&
             (column.x || splitByExporter(u, mid, threshold)) && (column.y || splitByExporter(d, mid, threshold))));
        [branch] if (certified && plain) {
            float3 a, b, c, e;
            const bool2 falling = ownSurface(home, int2(1, 1), mid, tolSq, a, b);
            const bool2 rising = ownSurface(home, int2(1, -1), mid, tolSq, c, e);
            certified = (falling.x || splitByExporter(a, mid, threshold)) && (falling.y || splitByExporter(b, mid, threshold)) &&
                        (rising.x || splitByExporter(c, mid, threshold)) && (rising.y || splitByExporter(e, mid, threshold));
        }
    }
    return certified;
}

// VGA5.7. Whether the previous picture can show the surface that the pixel
// at p is on, where the surface's motion says it was. It cannot outside the
// picture. It cannot behind a nearer surface either: one that lies on the way
// there now and that, moved back by its own motion, covered the place. Beside
// a subject that holds its screen position the same strip is uncovered frame
// after frame, and so is the strip at the edge where the picture enters. A
// warp that fails there says nothing about a HUD.
bool shownBefore(int2 p, float2 gridPos, float3 own) {
    const float2 before = float2(p) + own.xy;
    bool shown = all(before >= 0.0) && all(before <= float2(workW, workH) - 1.0);
    [branch] if (shown) {
        const float2 toGrid = float2(gridW, gridH) / float2(workW, workH);
        float3 nearest = own;
        [unroll] for (int k = 1; k <= 8; ++k) {
            const float3 value = cell(int2(floor(gridPos + own.xy * toGrid * (k / 8.0))));
            if (value.z > nearest.z) nearest = value;
        }
        [branch] if (nearest.z - own.z > max(3.0 / 65535.0, 0.08 * nearest.z)) {
            // The lattice holds a silhouette within half a cell of where the picture shows it.
            const float2 at = gridPos + (own.xy - nearest.xy) * toGrid;
            const float2 slack = 0.5 * normalize(own.xy * toGrid);
            shown = !(oneBand(cell(int2(floor(at))), nearest) || oneBand(cell(int2(floor(at - slack))), nearest) ||
                      oneBand(cell(int2(floor(at + slack))), nearest));
        }
    }
    return shown;
}

float currentLuma(float2 pixel) {
    return dot(currentColor.SampleLevel(linearClamp, (pixel + 0.5) / float2(workW, workH), 0).rgb, lumaWeights);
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
    // Place the pixel in that lattice, between the centres of texels t0 and t1.
    const float2 texelPos = (float2(p) + 0.5) * float2(renderW, renderH) / float2(workW, workH) - jitterPx;
    const int2 lastTexel = int2(renderW, renderH) - 1;
    // Each end is clamped by itself: at the first row and column both are texel 0.
    const int2 below = int2(floor(texelPos - 0.5));
    const int2 t0 = clamp(below, int2(0, 0), lastTexel);
    const int2 t1 = clamp(below + 1, int2(0, 0), lastTexel);
    const int2 nearest = clamp(int2(floor(texelPos)), int2(0, 0), lastTexel);
    gridPos -= jitterPx * float2(gridW, gridH) / float2(renderW, renderH);
#endif
    float2 g = gridPos - 0.5;
    int2 lo = int2(floor(g));
#if AUX_ALIGNED
    int2 center, nearestSub, nearestSource;
    uint nearestSlot;
    texelHome(nearest, texelPos, center, nearestSub, nearestSlot, nearestSource);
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
#if AUX_ALIGNED
    // The exporter stores only the nearest and farthest layers. A
    // discarded sky-backed cell may also hide a second non-sky frond.
    // Only a valid sky warp beyond the floor rules out that loss.
    float3 skyCam = 0;
    bool skyGuaranteed = false;
#if !AUX_NR
    [branch] if ((sparseMaskMode & 8u) && useCamCandidate != 0 && hasColor != 0) {
        const float3 mid = cell(center);
        if (mid.z > 0.0) skyCam = cameraMotionAt(p, 0.0);
        skyGuaranteed = skyCam.z != 0.0 && renderDiffSq(mid.xy, skyCam.xy) > splitSq;
    }
#endif
    const bool completeHere = (sparseMaskMode & 14u) == 0u || skyGuaranteed;
    // One depth with a wider spread is either a ramp or an edge in contact.
    // It is a ramp where each pair of the four cells is a step of one along
    // its own row or column. Only a complete map takes a value from a ramp:
    // a truncated one may have dropped the far layer of any of these cells.
    bool ramp = false;
    [branch] if (mask16Mode && completeHere && depthInterior &&
                 dot(spread.xy, spread.xy) >= motionTolSq) {
        const int2 x = int2(1, 0), y = int2(0, 1);
        ramp = rampStep(lo, x, a, b, motionTolSq) && rampStep(lo + y, x, c, d, motionTolSq) &&
               rampStep(lo, y, a, c, motionTolSq) && rampStep(lo + x, y, b, d, motionTolSq);
    }
    bool interior = (dot(spread.xy, spread.xy) < motionTolSq || ramp) && depthInterior;
#else
    bool interior = dot(spread.xy, spread.xy) < motionTolSq && depthInterior;
#endif
    float3 geometric = interior ? lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y) : cell(center);
    float3 selected = geometric;
#if AUX_ALIGNED
    const uint sparseSlot = nearestSlot;
#else
    uint sparseSlot = 0;
    [branch] if (sparseCount != 0) sparseSlot = sparseSlotAt(center);
#endif
    const bool haveSparse = sparseSlot != 0 && sparseSlot <= sparseCount;
    // The render mask can jitter relative to HDMI, and a sky edge may
    // have no sparse entry. Verify both against the displayed colours.
    const bool needsVote = !interior || haveSparse;
    bool selectedSparse = false;
#if AUX_ALIGNED
    // With a known lattice the hardware layer is exact wherever the map can
    // rule out a second one. Only what it cannot rule out is voted on.
    bool certified = false;
    [branch] if (!sparseTruncated && needsVote && hasColor != 0) {
        float3 hardware;
        certified = certifiedLayer(p, texelPos, t0, t1, nearest, gridPos, completeHere, skyCam, hardware);
        if (certified) selected = hardware;
    }
    bool vote = needsVote && !certified;
#if !AUX_NR
    // Only a plain cell with a plausible missing sky layer needs the
    // extra neighbourhood check. Invalid warps keep the VGA5.7 path.
    if (haveSparse || skyGuaranteed) skyCam = 0;
    [branch] if (interior && skyCam.z != 0.0) {
        [unroll] for (int k = 0; k < 9; ++k)
            vote = vote || cell(center + cellOffsets[k]).z <= 0.0;
    }
    float bestNonSky = 1.0;
#endif
    [branch] if (vote && hasColor != 0) {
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
#if AUX_ALIGNED
        uint hint = 0;
#endif
        [branch] if (haveSparse) {
#if AUX_ALIGNED
            const uint3 entry = sparseBg.Load3((sparseSlot - 1u) * 12u);
            const uint2 words = entry.yz;
            hint = entry.x >> 30u;
#else
            const uint2 words = sparseBg.Load2((sparseSlot - 1u) * 12u + 4u);
#endif
            const int2 mv = int2(asint(words.x << 16u) >> 16, asint(words.x) >> 16);
            sparse = float3(float2(mv) * (float2(workW, workH) / (16.0 * float2(renderW, renderH))),
                            (words.y & 65535u) / 65535.0);
            mask = words.y >> 16u;
            if (mask16Mode) {
#if AUX_ALIGNED
                sub = uint2(nearestSub);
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
#if AUX_ALIGNED
        // VGA5.6: where the exporter saw no colour that tells the cell's two
        // layers apart and no warp matches, only the mask does. A candidate on
        // the depth of the layer the mask rules out is not heard.
        const bool flat = mask16Mode && haveSparse && hint == 3u && !visible;
        const float3 unheard = foregroundSubcell ? sparse : cells9[4];
        const bool sparseEligible = haveSparse && (!visible || sparseT <= bestT + 0.025) &&
                                    !(flat && foregroundSubcell);
#else
        const bool sparseEligible = haveSparse && (!visible || sparseT <= bestT + 0.025);
#endif
        // At an exposed rim a cross can include the moving limb. Give the
        // centre more weight for all candidates but retain all five taps.
        const float3 localColor = mask16Mode && haveSparse && !visible ?
            lerp(crossColor, colors[0], 0.5) : crossColor;
        float backgroundCost = 0.0, foregroundCost = 0.0;
#if AUX_ALIGNED
        // A truncated map that states what it kept is complete for layers
        // that move further apart than that.
        const bool pureGrid = mask16Mode && !sparseTruncated && farDepth > 0.0 &&
                              (completeHere || renderDiffSq(nearMv, farMv) > splitSq);
#else
        const bool pureGrid = mask16Mode && !sparseTruncated && farDepth > 0.0;
#endif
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
#if AUX_ALIGNED
            if (flat && oneBand(cells9[candidate], unheard)) continue;
#endif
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
#if AUX_ALIGNED
        // The camera candidate carries the far depth.
        if (haveCamera && (!visible || cameraT <= bestT + 0.025) && !(flat && foregroundSubcell)) {
#else
        if (haveCamera && (!visible || cameraT <= bestT + 0.025)) {
#endif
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

#if AUX_ALIGNED && !AUX_NR
        // A visible sky neighbour already went through the ordinary vote.
        if (farDepth <= 0.0) skyCam = 0;
        bestNonSky = bestT;
#endif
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

#if AUX_ALIGNED && !AUX_NR
    // With no sky sample there is no spatial reference. Only admit a
    // projectable, visible warp outside the foliage's temporal tie band.
    // A stationary tie cannot win. Reject a mismatched centre before
    // fetching either 9-tap patch across the interior of a leaf.
    [branch] if (skyCam.z != 0.0 && selected.z > 0.0 && any(skyCam.xy != selected.xy)) {
        const float2 uv = (float2(p) + skyCam.xy + 0.5) / float2(workW, workH);
        const float3 diff = currentColor.Load(int3(p, 0)).rgb - previousColor.SampleLevel(linearClamp, uv, 0).rgb;
        if (dot(abs(diff), rgbWeights) >= 0.05) skyCam = 0;
    } else skyCam = 0;
    [branch] if (skyCam.z != 0.0) {
        float3 patch[9];
        [unroll] for (int i = 0; i < 9; ++i)
            patch[i] = currentColor.Load(int3(clamp(p + taps[i], int2(0, 0), int2(workW, workH) - 1), 0)).rgb;
        const float skyT = voteRgb(p, skyCam.xy, patch);
        [branch] if (skyT < 0.05 && skyT + 0.025 < bestNonSky) {
            float foliageT = voteRgb(p, selected.xy, patch);
            [branch] if (!vote && skyT + 0.025 < foliageT) {
                [loop] for (int k = 0; k < 9; ++k) {
                    const float2 mv = cell(center + cellOffsets[k]).xy;
                    if (any(mv != selected.xy)) foliageT = min(foliageT, voteRgb(p, mv, patch));
                    if (skyT + 0.025 >= foliageT) break;
                }
            }
            if (skyT + 0.025 < foliageT) selected = float3(skyCam.xy, 0.0);
        }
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
#if AUX_ALIGNED
                // VGA5.7. An overlay contradicts the motion both ways: what the motion brings
                // here did not arrive, and what lay here did not move on. A mismatch one way
                // only says that the other place looked different: an overlay or a shadow
                // one step upstream, a trail, a surface that was hidden.
                [branch] if (contradiction) {
                    const float yPrev = dot(previousColor.Load(int3(p, 0)).rgb, lumaWeights);
                    contradiction = abs(yPrev - currentLuma(float2(p) - selected.xy)) > threshold &&
                                    shownBefore(p, gridPos, selected);
                }
#endif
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
Texture2D<float4> currentColor : register(t3);
SamplerState linearClamp : register(s0);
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

// Four gathers cover the twelve test positions. Reject a whole flat
// neighbourhood before fetching any extra motion or displayed colour.
uint closerMask(int2 p, float z) {
    const float2 uv = float2(p) / float2(workW, workH);
    // Solve z - q > .08 * (far - q) for q. Gather channels are
    // bottom-left, bottom-right, top-right, top-left. Pack axial taps
    // first, then diagonals, then the four at distance two.
    const float threshold = min(z - 0.0001, (z - 0.08 * (1000.0 / 999.9)) / 0.92);
    const uint4 l = uint4(rawDepth.GatherRed(linearClamp, uv, int2(-1, 0)) < threshold);
    const uint4 r = uint4(rawDepth.GatherRed(linearClamp, uv, int2(2, 1)) < threshold);
    const uint4 u = uint4(rawDepth.GatherRed(linearClamp, uv, int2(1, -1)) < threshold);
    const uint4 d = uint4(rawDepth.GatherRed(linearClamp, uv, int2(0, 2)) < threshold);
    const uint near = l.y | (r.w<<1) | (u.x<<2) | (d.z<<3) | (l.z<<4) | (u.y<<5) | (d.w<<6) | (r.x<<7);
    return workW > 1920u ? near | (l.x<<8) | (r.z<<9) | (u.w<<10) | (d.y<<11) : near;
}

bool supports(int2 p, float3 q) {
    // A load outside the frame yields zero. Never count that as support
    // for a near-plane sample, nor clamp it back to the candidate itself.
    const float3 s = pairAt(p);
    return s.z > 0.0 && sameLayer(q, s);
}

float3 dilateRim(int2 p, float3 bg, uint candidates) {
    static const int2 steps[8] = {
        int2(-1,0), int2(1,0), int2(0,-1), int2(0,1),
        int2(-1,-1), int2(1,-1), int2(-1,1), int2(1,1)
    };
    const float jump = 4.0 * float(workW) / 3840.0;
    // Use the closest supported direction. Trying unrelated colours
    // until one matches would also promote random texture at a corner.
    int i;
    int2 dir, at;
    float3 q;
    bool inward;
    [loop] for (;;) {
        if (!candidates) return bg;
        i = firstbitlow(candidates);
        candidates &= candidates - 1u;
        dir = steps[i & 7];
        at = p + (i < 8 ? 1 : 2) * dir;
        q = pairAt(at);
        const float2 delta = q.xy - bg.xy;
        if (q.z <= 0.0 || bg.z - q.z <= max(0.0001, 0.08 * (1000.0 / 999.9 - q.z)) ||
            dot(delta, delta) <= jump * jump) continue;
        if (nativeUiAt(at)) continue;
        inward = supports(at + dir, q);
        [branch] if (!inward) {
            uint count = 0;
            [unroll] for (int k = 0; k < 4; ++k) count += uint(supports(at + steps[k], q));
            if (count < 2) continue;
        }
        break;
    }
    // Prefer the second outward sample beyond a two-pixel blend.
    int2 outside = p - dir;
    if (!supports(outside, bg)) return bg;
    if (workW > 1920u && supports(outside - dir, bg)) outside -= dir;
    const float3 fgColor = currentColor.Load(int3(inward ? at + dir : at, 0)).rgb;
    const float3 bgColor = currentColor.Load(int3(outside, 0)).rgb;
    const float3 span = fgColor - bgColor;
    if (dot(abs(span), float3(0.35, 0.45, 0.20)) <= 0.03) return bg;
    const float3 bleed = currentColor.Load(int3(p, 0)).rgb - bgColor;
    const float alpha = dot(bleed, span) / dot(span, span);
    const float3 residual = bleed - alpha * span;
    // Neither a pure foreground sample on a short hardware mask nor
    // the middle of a broad motion blur is an AA transition. Require
    // the colour to level off beyond the two references, and the
    // nearer sample to be further along the same edge than this one.
    if (alpha < 0.15 || alpha > 0.90 || dot(residual, residual) >= 0.04 * dot(bleed, bleed)) return bg;
    const float3 inner = currentColor.Load(int3(at, 0)).rgb - bgColor;
    if (dot(inner, span) < (alpha + 0.08) * dot(span, span)) return bg;
    const float limit = 0.10 * 0.10 * dot(span, span);
    const int2 outer = outside - dir;
    if (!supports(outer, bg)) return bg;
    const float3 tail = currentColor.Load(int3(outer, 0)).rgb - bgColor;
    if (dot(tail, tail) > limit) return bg;
    [branch] if (inward && supports(at + 2*dir, q)) {
        const float3 head = currentColor.Load(int3(at + 2*dir, 0)).rgb - fgColor;
        if (dot(head, head) > 0.20 * 0.20 * dot(span, span)) return bg;
    }
    // Reject isolated grains on a textured wall: require continuity
    // along at least one side of this short contour.
    const int2 tangent = int2(-dir.y, dir.x);
    const float3 left = currentColor.Load(int3(p - tangent, 0)).rgb - (bgColor + bleed);
    const float3 right = currentColor.Load(int3(p + tangent, 0)).rgb - (bgColor + bleed);
    if (min(dot(left,left),dot(right,right)) > limit) return bg;
    // A real silhouette separates coherent colours on both sides.
    // A random bright/dark grain can mimic a blend on one scanline.
    const float3 sideA = currentColor.Load(int3(outside - tangent, 0)).rgb - bgColor;
    const float3 sideB = currentColor.Load(int3(outside + tangent, 0)).rgb - bgColor;
    if (max(dot(sideA,sideA),dot(sideB,sideB)) > limit) return bg;
    const float3 across = currentColor.Load(int3(p - dir, 0)).rgb - bgColor;
    if (dot(across, span) > (alpha - 0.08) * dot(span, span)) return bg;
    // Do not jump over a clean background pixel or an intervening layer.
    [branch] if (i >= 8) {
        if (!supports(p + dir, bg)) return bg;
        const float3 between = currentColor.Load(int3(p + dir, 0)).rgb - bgColor;
        if (dot(between, span) < dot(bleed, span)) return bg;
    }
    return q;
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
    const bool canDilate = (sparseMaskMode & 16u) && result.z > 0.0;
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
        [branch] if (canDilate && result.z > 0.0) {
            const uint candidates = closerMask(thread.xy, result.z);
            [branch] if (candidates != 0u) result = dilateRim(thread.xy, result, candidates);
        }
    }
    motion[thread.xy] = result.xy;
    depth[thread.xy] = result.z;
}
)hlsl";

} // namespace veyra::pipeline::aux
