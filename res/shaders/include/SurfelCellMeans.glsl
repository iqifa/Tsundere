// GIBS p.40. A full-cell fallback is important when the first N disks
// miss a receiver. Do not share it across a corner or through a thin wall.
// Keep a single plane inline. Mixed cells borrow the tail of the now idle
// grid registration scratch; each plane owns at least one original entry.
const uint MEAN_BASE = DENSE_CELLS * 64u * DENSE_WORDS;
const uint MAX_PLANES = 4u;
const uint MULTI_PLANE = 0xffff0000u;

uvec2 PackPlaneMean(vec4 sum, uint id)
{
    vec3 mean = clamp(sum.rgb / sum.w, 0.0, 65504.0);
    return uvec2(packHalf2x16(mean.xy), packHalf2x16(vec2(mean.z, 0)) | ((id + 1u) << 16u));
}

void BuildCellMean(uint index)
{
    if (index >= u_TouchedCount)
        return;
    uint cell = u_TouchedCells[index];
    uvec2 span = CellSpan(cell);
    u_CellMean[cell] = uvec2(0);
    uint planes = 0u;
    uint ids[MAX_PLANES];
    vec4 sums[MAX_PLANES];
    for (uint entry = span.x; entry < span.y; ++entry)
    {
        uint id = u_CellIds[entry];
        Surfel s = u_Surfels[id];
        if (s.state.x == 0u || s.state.z == 0u)
            continue;
        // A directional blocker makes the correct mean receiver-dependent.
        // Preserve the bounded, visibility-weighted fallback in this case.
        if (s.variance.w != 0.0)
            return;
        uint k = 0u;
        for (; k < planes; ++k)
        {
            Surfel ref = u_Surfels[ids[k]];
            vec3 delta = s.positionRadius.xyz - ref.positionRadius.xyz;
            float tolerance = 0.025 * min(s.positionRadius.w, ref.positionRadius.w);
            if (dot(s.normal.xyz, ref.normal.xyz) >= 0.995 &&
                max(abs(dot(delta, s.normal.xyz)), abs(dot(delta, ref.normal.xyz))) <= tolerance)
                break;
        }
        if (k == planes)
        {
            if (planes == MAX_PLANES)
                return;
            ids[k] = id;
            sums[k] = vec4(0);
            ++planes;
        }
        ids[k] = min(id, ids[k]);
        float area = s.positionRadius.w * s.positionRadius.w;
        sums[k] += vec4(s.mean.rgb, 1) * (area * min(1.0, float(s.state.z) / 8.0));
    }
    if (planes == 1u)
        u_CellMean[cell] = PackPlaneMean(sums[0], ids[0]);
    else if (planes > 1u && MEAN_BASE + 2u * (span.x + planes) <= CAPACITY * GRID_LINKS)
    {
        uint base = MEAN_BASE + 2u * span.x;
        for (uint k = 0u; k < planes; ++k)
        {
            uvec2 packed = PackPlaneMean(sums[k], ids[k]);
            u_Registrations[base + 2u * k] = packed.x;
            u_Registrations[base + 2u * k + 1u] = packed.y;
        }
        u_CellMean[cell] = uvec2(base, MULTI_PLANE | planes);
    }
}

uint MatchCellMean(uint cell, vec3 p, vec3 n, float depthError, out vec3 light)
{
    light = vec3(0);
    uvec2 cached = u_CellMean[cell];
    if (cached.y == 0u)
        return EMPTY;
    bool mixed = (cached.y & MULTI_PLANE) == MULTI_PLANE;
    uint count = mixed ? cached.y & 65535u : 1u;
    float best = 1e9;
    uint selected = EMPTY;
    for (uint i = 0u; i < count; ++i)
    {
        uint start = cached.x + i * 2u;
        uvec2 packed = mixed ? uvec2(u_Registrations[start], u_Registrations[start + 1u]) : cached;
        uint id = (packed.y >> 16u) - 1u;
        Surfel s = u_Surfels[id];
        vec3 delta = p - s.positionRadius.xyz;
        float separation = abs(dot(delta, s.normal.xyz)) / s.positionRadius.w;
        float limit = max(0.025, min(0.25, 2.0 * depthError / max(s.positionRadius.w, 1e-6)));
        if (dot(n, s.normal.xyz) >= 0.99 && separation <= limit && separation < best)
        {
            best = separation;
            selected = id;
            light = vec3(unpackHalf2x16(packed.x), unpackHalf2x16(packed.y & 65535u).x);
        }
    }
    return selected;
}
