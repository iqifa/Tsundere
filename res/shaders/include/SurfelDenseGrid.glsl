// Only split overflowing cells. The scan/scatter pass has finished using the
// registration scratch by this point. Reuse it for 4^3 short lists per cell.
// Two 16-bit pool IDs fit in one word. The original flat lists remain intact.
const uint DENSE_WORDS = 1u + QUERY_SURFELS / 2u;
const uint DENSE_LIST = 0x80000000u;

vec3 DenseCoordinates(uint cell, vec3 p)
{
    if (cell < uint(SURFEL_GRID_CENTER_CELLS))
        return (p + SURFEL_GRID_HALF) / SURFEL_GRID_CELL - vec3(cell % 32u, (cell / 32u) % 32u, cell / 1024u);
    uint index = cell - uint(SURFEL_GRID_CENTER_CELLS);
    uint face = index / uint(SURFEL_GRID_FACE_CELLS * SURFEL_GRID_SLICES);
    int slice = int(index / uint(SURFEL_GRID_FACE_CELLS)) % SURFEL_GRID_SLICES;
    vec3 f = SurfelFaceCoordinates(p, int(face));
    float nearZ = SurfelGridBoundary(slice);
    vec2 xy = (f.xy / f.z + 1.0) / SURFEL_GRID_SLOPE - vec2(index % 32u, (index / 32u) % 32u);
    return vec3(xy, (f.z / nearZ - 1.0) / SURFEL_GRID_SLOPE);
}

uvec2 SurfelQuery(uint cell, vec3 p)
{
    uvec2 span = CellSpan(cell);
    uint count = span.y - span.x;
    if (count <= QUERY_SURFELS)
        return uvec2(span.x, count);
    uint slot = u_DenseSlots[span.x / QUERY_SURFELS];
    if (slot >= DENSE_CELLS)
        return uvec2(span.x, QUERY_SURFELS);
    uvec3 sub = uvec3(clamp(floor(DenseCoordinates(cell, p - u_GridOrigin.xyz) * 4.0), 0.0, 3.0));
    uint offset = (slot * 64u + sub.x + 4u * sub.y + 16u * sub.z) * DENSE_WORDS;
    return uvec2(DENSE_LIST | offset, u_Registrations[offset]);
}

uint QueryMember(uvec2 query, uint index)
{
    if ((query.x & DENSE_LIST) == 0u)
        return u_CellIds[query.x + index];
    uint pair = u_Registrations[(query.x & ~DENSE_LIST) + 1u + index / 2u];
    return (pair >> (16u * (index & 1u))) & 65535u;
}

// Conservative bounds in world coordinates, including slanted frustum cells.
void DenseBounds(uint cell, uint lane, out vec3 lo, out vec3 hi)
{
    vec3 sub = 0.25 * vec3(uvec3(lane, lane >> 2u, lane >> 4u) & uvec3(3u));
    if (cell < uint(SURFEL_GRID_CENTER_CELLS))
    {
        vec3 base = vec3(cell % 32u, (cell / 32u) % 32u, cell / 1024u);
        lo = (base + sub) * SURFEL_GRID_CELL - SURFEL_GRID_HALF;
        hi = lo + vec3(0.25 * SURFEL_GRID_CELL);
        return;
    }
    uint index = cell - uint(SURFEL_GRID_CENTER_CELLS);
    int face = int(index / uint(SURFEL_GRID_FACE_CELLS * SURFEL_GRID_SLICES));
    int slice = int(index / uint(SURFEL_GRID_FACE_CELLS)) % SURFEL_GRID_SLICES;
    float nearZ = SurfelGridBoundary(slice);
    float z0 = nearZ * (1.0 + sub.z * SURFEL_GRID_SLOPE);
    float z1 = z0 + nearZ * (0.25 * SURFEL_GRID_SLOPE);
    vec2 minSlope = (vec2(index % 32u, (index / 32u) % 32u) + sub.xy) * SURFEL_GRID_SLOPE - 1.0;
    vec2 maxSlope = minSlope + 0.25 * SURFEL_GRID_SLOPE;
    vec3 a = SurfelFaceWorld(vec3(min(minSlope * z0, minSlope * z1), z0), face);
    vec3 b = SurfelFaceWorld(vec3(max(maxSlope * z0, maxSlope * z1), z1), face);
    lo = min(a, b);
    hi = max(a, b);
}

void BuildDenseCell(uint slot, uint lane)
{
    if (slot >= DENSE_CELLS)
        return;
    uint cell = u_DenseCells[slot];
    vec3 lo, hi;
    DenseBounds(cell, lane, lo, hi);
    uvec2 span = CellSpan(cell);
    uint offset = (64u * slot + lane) * DENSE_WORDS;
    uint count = 0u, first = 0u;
    for (uint i = span.x; i < span.y && count < QUERY_SURFELS; ++i)
    {
        uint id = u_CellIds[i];
        vec4 disk = u_Surfels[id].positionRadius;
        vec3 center = disk.xyz - u_GridOrigin.xyz;
        vec3 delta = center - clamp(center, lo, hi);
        float extent = disk.w * 1.001 + 1e-6;
        if (dot(delta, delta) > extent * extent)
            continue;
        if ((count & 1u) == 0u)
            first = id;
        else
            u_Registrations[offset + 1u + count / 2u] = first | (id << 16u);
        ++count;
    }
    if ((count & 1u) != 0u)
        u_Registrations[offset + 1u + count / 2u] = first;
    u_Registrations[offset] = count;
}
