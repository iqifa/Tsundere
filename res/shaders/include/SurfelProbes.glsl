#ifndef TS_SURFEL_PROBES
#define TS_SURFEL_PROBES

// GIBS pp. 156-176. Four toroidal 8^3 grids, each with nine SH coefficients,
// three history rows and two local occluder planes. World keys retain overlap.
const int PROBE_LEVELS = 4;
const int PROBE_ROWS = 14;
float ProbeStep(int level) { return 0.5 * exp2(float(2 * level)); }
int ProbeRow(int bank, int level) { return 1 + (bank * PROBE_LEVELS + level) * PROBE_ROWS; }
int ProbeSlot(ivec3 cell)
{
    ivec3 v = cell & ivec3(7);
    return v.x + 8 * v.y + 64 * v.z;
}

ivec3 ProbeCorner(int i) { return ivec3(i, i >> 1, i >> 2) & ivec3(1); }
float ProbeWeight(vec3 f, ivec3 corner)
{
    vec3 w = mix(1.0 - f, f, vec3(corner));
    return w.x * w.y * w.z;
}

// Real SH through band 2 in a polynomial basis. The normalization and
// clamped-cosine convolution factors are folded into projection below.
void ProbeBasis(vec3 d, out float b[9])
{
    b[0] = 1.0;
    b[1] = d.x; b[2] = d.y; b[3] = d.z;
    b[4] = d.x * d.y; b[5] = d.y * d.z; b[6] = d.z * d.x;
    b[7] = d.x * d.x - d.y * d.y;
    b[8] = 3.0 * d.z * d.z - 1.0;
}

#ifdef TS_SURFEL_TRACE
layout(std430, binding = 32) buffer ProbeUsage { uint u_ProbeUsed[]; };

// A small conservative proxy for walls intersecting the interpolation cube.
// Store in units of one grid step relative to the probe. Static geometry
// reuses these planes instead of tracing six extra rays on every update.
void ProbeBlockers(vec3 p, float stepSize, out vec4 a, out vec4 b)
{
    a = b = vec4(0, 0, 0, 4);
    for (int i = 0; i < 6; ++i)
    {
        vec3 d = vec3(0);
        d[i / 2] = (i & 1) == 0 ? 1.0 : -1.0;
        PTHit hit;
        if (!PT_IntersectScene(PTRay(p, 0.0001 * stepSize, d, 1.75 * stepSize), hit))
            continue;
        vec3 n = -PT_ReconstructSurface(hit, d).geometricNormal;
        vec4 plane = vec4(n, dot(n, d) * hit.t / stepSize);
        if (dot(n, a.xyz) > 0.999)
            a.w = min(plane.w, a.w);
        else if (dot(n, b.xyz) > 0.999)
            b.w = min(plane.w, b.w);
        else if (plane.w < b.w)
            b = plane;
        if (b.w < a.w)
        {
            vec4 t = a;
            a = b;
            b = t;
        }
    }
}

bool BehindProbePlane(vec4 plane, vec3 offset)
{
    return dot(plane.xyz, offset) > plane.w + 0.0005;
}
layout(binding = 27, rgba32f) uniform image2D u_ProbeAtlas;

// Seed newly exposed cells from the previous, coarser level. Never read
// the bank currently being written by other workgroups.
float SeedProbe(vec3 p, int bank, int level, inout vec3 history[9])
{
    vec3 q = p / ProbeStep(level);
    int row = ProbeRow(bank, level);
    float total = 0.0;
    for (int i = 0; i < 8; ++i)
    {
        ivec3 corner = ProbeCorner(i);
        ivec3 cell = ivec3(floor(q)) + corner;
        int x = ProbeSlot(cell);
        vec4 key = imageLoad(u_ProbeAtlas, ivec2(x, row + 11));
        if (key.w <= 0.0 || any(notEqual(key.xyz, vec3(cell)))) continue;
        vec3 offset = q - vec3(cell);
        if (BehindProbePlane(imageLoad(u_ProbeAtlas, ivec2(x, row + 12)), offset) ||
            BehindProbePlane(imageLoad(u_ProbeAtlas, ivec2(x, row + 13)), offset)) continue;
        float w = ProbeWeight(fract(q), corner);
        for (int k = 0; k < 9; ++k)
            history[k] += w * imageLoad(u_ProbeAtlas, ivec2(x, row + k)).rgb;
        total += w;
    }
    if (total > 0.0)
        for (int k = 0; k < 9; ++k) history[k] /= total;
    return total;
}

void TraceProbe(uint index)
{
    int level = int(index / 512u);
    int bank = int(u_Frame.x & 1u);
    if (index == 0u)
        imageStore(u_ProbeAtlas, ivec2(0), vec4(u_Camera.xyz, float((u_Frame.x & 255u) + 1u)));
    float stepSize = ProbeStep(level);
    ivec3 local = ivec3(index, index >> 3u, index >> 6u) & ivec3(7);
    ivec3 cell = ivec3(floor(u_Camera.xyz / stepSize)) - 3 + local;
    vec3 p = vec3(cell) * stepSize;
    int x = ProbeSlot(cell);
    int row = ProbeRow(bank, level), old = ProbeRow(1 - bank, level);
    bool reset = (u_Geometry.w & 4u) != 0u;
    vec4 key = reset ? vec4(0) : imageLoad(u_ProbeAtlas, ivec2(x, old + 11));
    bool valid = key.w > 0.0 && all(equal(key.xyz, vec3(cell)));
    int feedback = level * 512 + x;
    // Marked only by fragments that survived depth testing and sampled this
    // toroidal slot last frame. Reject stale marks when the clipmap scrolls.
    uint sourceFrame = valid && u_ProbeUsed[feedback] != 0u ? u_Frame.x - 1u : 0u;
    u_ProbeUsed[feedback] = 0u;
    vec4 oldA = valid ? imageLoad(u_ProbeAtlas, ivec2(x, old + 12)) : vec4(0);
    vec4 oldB = valid ? imageLoad(u_ProbeAtlas, ivec2(x, old + 13)) : vec4(0);
    vec4 a = oldA, b = oldB;
    if (!valid || u_Geometry.x != 0u || (u_Geometry.w & 16u) != 0u)
        ProbeBlockers(p, stepSize, a, b);
    bool changed = valid && (length(a - oldA) > 0.025 || length(b - oldB) > 0.025);
    valid = valid && !changed;
    imageStore(u_ProbeAtlas, ivec2(x, row + 12), a);
    imageStore(u_ProbeAtlas, ivec2(x, row + 13), b);
    vec3 history[9], batch[9];
    for (int k = 0; k < 9; ++k)
    {
        history[k] = valid ? imageLoad(u_ProbeAtlas, ivec2(x, old + k)).rgb : vec3(0);
        batch[k] = vec3(0);
    }
    uint previous = valid ? uint(key.w) : 0u;
    if (!reset && !valid && !changed && level + 1 < PROBE_LEVELS && SeedProbe(p, 1 - bank, level + 1, history) > 0.0)
        previous = 4u;
    vec4 mean = valid ? imageLoad(u_ProbeAtlas, ivec2(x, old)) : vec4(history[0], 1);
    vec4 recent = valid ? imageLoad(u_ProbeAtlas, ivec2(x, old + 9)) : vec4(history[0], 0);
    vec3 variance = valid ? imageLoad(u_ProbeAtlas, ivec2(x, old + 10)).rgb : vec3(0);
    float noise = sqrt(max(0.0, PT_Luminance(variance))) / max(0.05, PT_Luminance(mean.rgb));
    uint count = previous < 16u || (u_Geometry.w & 8u) != 0u ? 4u :
        1u + uint(round(3.0 * smoothstep(0.25, 2.0, noise)));
    // Use a persistent, randomly shifted low-discrepancy sequence per world
    // cell. Tiny emitters should not depend on the first few independent rays.
    uint spatial = PT_Pcg(uint(cell.x)) ^ PT_Pcg(uint(cell.y) + 7919u) ^ PT_Pcg(uint(cell.z) + 104729u);
    uint scramble = PT_InitRng(spatial, uint(level), 0xcab5u);
    vec2 shift = vec2(PT_Rand(scramble), PT_Rand(scramble));
    uint rng = PT_InitRng(index, 0xcab5u, u_Frame.x);
    vec3 squares = vec3(0);
    const float scale[9] = float[9](1.0, 2.0, 2.0, 2.0, 3.75, 3.75, 3.75, 0.9375, 0.3125);
    for (uint i = 0u; i < count; ++i)
    {
        vec2 uv = fract(shift + float(previous + i) * vec2(0.754877666, 0.569840296));
        float z = 2.0 * uv.x - 1.0;
        float phi = 2.0 * PI * uv.y;
        vec3 d = vec3(sqrt(max(0.0, 1.0 - z*z)) * vec2(cos(phi), sin(phi)), z);
        float distance;
        vec3 sampleL = TraceBounce(p, d, sourceFrame, rng, distance);
        float basis[9];
        ProbeBasis(d, basis);
        for (int k = 0; k < 9; ++k)
            batch[k] += sampleL * (basis[k] * scale[k] / float(count));
        squares += sampleL * sampleL;
    }
    // Sparse probes often miss bright patches in their first 16 rays. Keep
    // at least the running-average gain through the first 512 samples, then
    // retain a finite history. Apply that same gain to all signed SH bands.
    float floorGain = float(count) / min(512.0, float(previous + count));
    float gain = UpdateSurfelMean(batch[0], max(squares / float(count) - batch[0]*batch[0], vec3(0)),
        previous, count, max(u_Environment.z, floorGain), mean, recent, variance, 0.0);
    imageStore(u_ProbeAtlas, ivec2(x, row), mean);
    for (int k = 1; k < 9; ++k)
        imageStore(u_ProbeAtlas, ivec2(x, row + k), vec4(mix(history[k], batch[k], gain), 0));
    imageStore(u_ProbeAtlas, ivec2(x, row + 9), recent);
    imageStore(u_ProbeAtlas, ivec2(x, row + 10), vec4(variance, 0));
    uint next = previous + count;
    imageStore(u_ProbeAtlas, ivec2(x, row + 11), vec4(cell, next >= 65536u ? next - 32768u : next));
}
#else
layout(binding = 27) uniform sampler2D u_SurfelProbes;
#ifdef TS_FRAGMENT_ATOMICS
layout(early_fragment_tests) in;
layout(std430, binding = 28) buffer SurfelProbeUsage { uint u_ProbeUsed[]; };
#endif

vec3 SampleSurfelProbes(vec3 p, vec3 n)
{
    if (any(notEqual(textureSize(u_SurfelProbes, 0), ivec2(512, 1 + 2 * PROBE_LEVELS * PROBE_ROWS)))) return vec3(0);
    vec4 header = texelFetch(u_SurfelProbes, ivec2(0), 0);
    if (header.w < 1.0) return vec3(0);
    float b[9];
    ProbeBasis(n, b);
    vec3 result = vec3(0);
    float left = 1.0;
    for (int level = 0; level < PROBE_LEVELS && left > 0.0; ++level)
    {
        float stepSize = ProbeStep(level);
        vec3 q = p / stepSize;
        // A level spans [floor(camera)-3, floor(camera)+4]. Fade across
        // its last guaranteed cell, independently of toroidal scroll jumps.
        vec3 edge = abs((p - header.xyz) / stepSize);
        float blend = 1.0 - smoothstep(2.0, 3.0, max(edge.x, max(edge.y, edge.z)));
        if (blend <= 0.0) continue;
        int row = ProbeRow((int(header.w) - 1) & 1, level);
        vec3 value = vec3(0);
        float total = 0.0;
        for (int i = 0; i < 8; ++i)
        {
            ivec3 corner = ProbeCorner(i);
            int x = ProbeSlot(ivec3(floor(q)) + corner);
            vec4 planeA = texelFetch(u_SurfelProbes, ivec2(x, row + 12), 0);
            vec4 planeB = texelFetch(u_SurfelProbes, ivec2(x, row + 13), 0);
            vec3 offset = fract(q) - vec3(corner);
            float w = ProbeWeight(fract(q), corner);
            if (w <= 0.0 || dot(planeA.xyz, offset) > planeA.w + 0.0005 ||
                dot(planeB.xyz, offset) > planeB.w + 0.0005)
                continue;
#ifdef TS_FRAGMENT_ATOMICS
            // Rotate the marked corners over four frames to reduce contention.
            if (((int(gl_FragCoord.x) + 2 * int(gl_FragCoord.y) + int(header.w) + i) & 3) == 0)
                atomicOr(u_ProbeUsed[level * 512 + x], 1u);
#endif
            vec3 v = texelFetch(u_SurfelProbes, ivec2(x, row), 0).rgb;
            // Sloan window 1 / (1 + lambda * l^2 * (l+1)^2), lambda = 0.01.
            for (int k = 1; k < 9; ++k)
                v += texelFetch(u_SurfelProbes, ivec2(x, row + k), 0).rgb * b[k] / (k < 4 ? 1.04 : 1.36);
            value += w * v;
            total += w;
        }
        if (total <= 1e-5) continue;
        result += left * blend * max(value / total, vec3(0));
        left *= 1.0 - blend;
    }
    return result;
}
#endif
#endif
