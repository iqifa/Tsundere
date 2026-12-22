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
    uvec3 fine = uvec3(clamp(floor(DenseCoordinates(cell, p - u_BuiltGridOrigin.xyz) * 8.0), 0.0, 7.0));
    uvec3 sub = fine >> 1u;
    uint offset = (slot * 64u + sub.x + 4u * sub.y + 16u * sub.z) * DENSE_WORDS;
    // A tagged header points at eight child lists instead of a count.
    uint countOrLink = u_Registrations[offset];
    if ((countOrLink & DENSE_LIST) != 0u)
    {
        uvec3 child = fine & 1u;
        offset = (countOrLink & ~DENSE_LIST) + (child.x + 2u * child.y + 4u * child.z) * DENSE_WORDS;
        countOrLink = u_Registrations[offset];
    }
    return uvec2(DENSE_LIST | offset, countOrLink);
}

uint QueryMember(uvec2 query, uint index)
{
    if ((query.x & DENSE_LIST) == 0u)
        return u_CellIds[query.x + index];
    uint pair = u_Registrations[(query.x & ~DENSE_LIST) + 1u + index / 2u];
    return (pair >> (16u * (index & 1u))) & 65535u;
}

// Conservative bounds in world coordinates, including slanted frustum cells.
void DenseBounds(uint cell, vec3 sub, float scale, out vec3 lo, out vec3 hi)
{
    if (cell < uint(SURFEL_GRID_CENTER_CELLS))
    {
        vec3 base = vec3(cell % 32u, (cell / 32u) % 32u, cell / 1024u);
        lo = (base + sub) * SURFEL_GRID_CELL - SURFEL_GRID_HALF;
        hi = lo + vec3(scale * SURFEL_GRID_CELL);
        return;
    }
    uint index = cell - uint(SURFEL_GRID_CENTER_CELLS);
    int face = int(index / uint(SURFEL_GRID_FACE_CELLS * SURFEL_GRID_SLICES));
    int slice = int(index / uint(SURFEL_GRID_FACE_CELLS)) % SURFEL_GRID_SLICES;
    float nearZ = SurfelGridBoundary(slice);
    float z0 = nearZ * (1.0 + sub.z * SURFEL_GRID_SLOPE);
    float z1 = z0 + nearZ * (scale * SURFEL_GRID_SLOPE);
    vec2 minSlope = (vec2(index % 32u, (index / 32u) % 32u) + sub.xy) * SURFEL_GRID_SLOPE - 1.0;
    vec2 maxSlope = minSlope + scale * SURFEL_GRID_SLOPE;
    vec3 a = SurfelFaceWorld(vec3(min(minSlope * z0, minSlope * z1), z0), face);
    vec3 b = SurfelFaceWorld(vec3(max(maxSlope * z0, maxSlope * z1), z1), face);
    lo = min(a, b);
    hi = max(a, b);
}

// Keep a valid short list even when a 49th overlapping disk is found.
// Only the overflowing subcells need a finer spatial partition.
bool BuildDenseList(uvec2 span, vec3 lo, vec3 hi, uint offset)
{
    uint count = 0u, first = 0u;
    for (uint i = span.x; i < span.y; ++i)
    {
        uint id = u_CellIds[i];
        vec4 disk = u_Surfels[id].positionRadius;
        vec3 center = disk.xyz - u_GridOrigin.xyz;
        vec3 delta = center - clamp(center, lo, hi);
        float extent = disk.w * 1.001 + 1e-6;
        if (dot(delta, delta) > extent * extent)
            continue;
        if (count == QUERY_SURFELS)
        {
            u_Registrations[offset] = count;
            return false;
        }
        if ((count & 1u) == 0u)
            first = id;
        else
            u_Registrations[offset + 1u + count / 2u] = first | (id << 16u);
        ++count;
    }
    if ((count & 1u) != 0u)
        u_Registrations[offset + 1u + count / 2u] = first;
    u_Registrations[offset] = count;
    return true;
}

shared uint g_SplitCount;
shared uvec2 g_Splits[64];

vec3 DenseSubcell(uint index)
{
    return 0.25 * vec3(uvec3(index, index >> 2u, index >> 4u) & 3u);
}

void BuildDenseCell(uint slot, uint lane)
{
    if (slot >= DENSE_CELLS)
        return;
    uint cell = u_DenseCells[slot];
    uvec2 span = CellSpan(cell);
    if (lane == 0u)
        g_SplitCount = 0u;
    barrier();

    uint offset = (64u * slot + lane) * DENSE_WORDS;
    vec3 lo, hi;
    DenseBounds(cell, DenseSubcell(lane), 0.25, lo, hi);
    if (!BuildDenseList(span, lo, hi, offset))
    {
        // Borrow groups of eight from unused slots. If the scratch is
        // full the original bounded list remains valid.
        uint index = u_DenseArgs.x * 8u + atomicAdd(u_DenseArgs.w, 1u);
        if (index < DENSE_CELLS * 8u)
        {
            uint base = index * 8u * DENSE_WORDS;
            uint job = atomicAdd(g_SplitCount, 1u);
            g_Splits[job] = uvec2(lane, base);
            u_Registrations[offset] = base | DENSE_LIST;
        }
    }
    barrier();

    // Keep the whole workgroup available for the children. A single
    // overflowing subcell used to rescan the parent span eight times in
    // one lane while the rest of the workgroup waited.
    for (uint item = lane; item < 8u * g_SplitCount; item += 64u)
    {
        uvec2 job = g_Splits[item / 8u];
        uint child = item & 7u;
        vec3 sub = 0.125 * vec3(uvec3(child, child >> 1u, child >> 2u) & 1u);
        DenseBounds(cell, DenseSubcell(job.x) + sub, 0.125, lo, hi);
        BuildDenseList(span, lo, hi, job.y + child * DENSE_WORDS);
    }
}
