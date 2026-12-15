#ifndef TS_SURFEL_GRID_GLSL
#define TS_SURFEL_GRID_GLSL

// SIGGRAPH 2021 GIBS, pp. 30–40. A cube and six frusta share their first face.
// World axes stay fixed as the center follows the camera.
const int SURFEL_GRID_SIDE = 32;
const int SURFEL_GRID_SLICES = 192;
const int SURFEL_GRID_FACE_CELLS = SURFEL_GRID_SIDE * SURFEL_GRID_SIDE;
const int SURFEL_GRID_CENTER_CELLS = SURFEL_GRID_FACE_CELLS * SURFEL_GRID_SIDE;
const uint SURFEL_GRID_CELLS = uint(SURFEL_GRID_CENTER_CELLS + 6 * SURFEL_GRID_FACE_CELLS * SURFEL_GRID_SLICES);
const float SURFEL_GRID_CELL = 0.16;
const float SURFEL_GRID_HALF = float(SURFEL_GRID_SIDE) * SURFEL_GRID_CELL * 0.5;
const float SURFEL_GRID_SLOPE = 2.0 / float(SURFEL_GRID_SIDE);
const float SURFEL_GRID_GROWTH = 1.0 + SURFEL_GRID_SLOPE;
const int SURFEL_GRID_CENTER = 6;

float SurfelGridDepth(vec3 p)
{
    vec3 a = abs(p);
    return max(a.x, max(a.y, a.z));
}

float SurfelGridRadiusLimit(vec3 p)
{
    return 0.45 * SURFEL_GRID_CELL * max(1.0, SurfelGridDepth(p) / SURFEL_GRID_HALF);
}

vec3 SurfelFaceCoordinates(vec3 p, int face)
{
    int axis = face / 2;
    return vec3(p[(axis + 1) % 3], p[(axis + 2) % 3], (face & 1) == 0 ? p[axis] : -p[axis]);
}

vec3 SurfelFaceWorld(vec3 p, int face)
{
    int axis = face / 2;
    vec3 v;
    v[axis] = (face & 1) == 0 ? p.z : -p.z;
    v[(axis + 1) % 3] = p.x;
    v[(axis + 2) % 3] = p.y;
    return v;
}

int SurfelGridSlice(float depth)
{
    return int(floor(log2(max(depth / SURFEL_GRID_HALF, 1.0)) / log2(SURFEL_GRID_GROWTH)));
}

float SurfelGridBoundary(int slice)
{
    return SURFEL_GRID_HALF * pow(SURFEL_GRID_GROWTH, float(slice));
}

ivec2 SurfelGridSlopeCells(vec2 slopes)
{
    return clamp(ivec2(floor((slopes + 1.0) / SURFEL_GRID_SLOPE)),
                 ivec2(0), ivec2(SURFEL_GRID_SIDE - 1));
}

uint SurfelGridCellIndex(int face, ivec3 cell)
{
    int index = cell.x + cell.y * SURFEL_GRID_SIDE + cell.z * SURFEL_GRID_FACE_CELLS;
    return uint(face == SURFEL_GRID_CENTER ? index :
        SURFEL_GRID_CENTER_CELLS + face * SURFEL_GRID_SLICES * SURFEL_GRID_FACE_CELLS + index);
}

uint SurfelGridLookup(vec3 p)
{
    vec3 a = abs(p);
    int axis = a.x >= a.y && a.x >= a.z ? 0 : (a.y >= a.z ? 1 : 2);
    float depth = a[axis];
    if (depth < SURFEL_GRID_HALF)
    {
        ivec3 cell = clamp(ivec3(floor((p + SURFEL_GRID_HALF) / SURFEL_GRID_CELL)),
                           ivec3(0), ivec3(SURFEL_GRID_SIDE - 1));
        return SurfelGridCellIndex(SURFEL_GRID_CENTER, cell);
    }
    int slice = SurfelGridSlice(depth);
    if (slice >= SURFEL_GRID_SLICES)
        return SURFEL_GRID_CELLS;
    int face = 2 * axis + (p[axis] < 0.0 ? 1 : 0);
    return SurfelGridCellIndex(face, ivec3(SurfelGridSlopeCells(SurfelFaceCoordinates(p, face).xy / depth), slice));
}

uint SurfelMorton3(uvec3 p)
{
    uint key = 0u;
    for (uint bit = 0u; bit < 3u; ++bit)
    {
        uvec3 b = (p >> bit) & uvec3(1);
        key |= (b.x | (b.y << 1u) | (b.z << 2u)) << (3u * bit);
    }
    return key;
}

// Distinct coarse spatial keys for the near cube and each frustum. Far
// cells still group by face and projected position instead of XOR folding.
uint SurfelSpatialBin(uint cell)
{
    const uint faceArea = uint(SURFEL_GRID_FACE_CELLS);
    const uint centerCount = uint(SURFEL_GRID_CENTER_CELLS);
    if (cell < centerCount)
    {
        uvec3 coord = uvec3(cell % 32u, (cell / 32u) % 32u, cell / faceArea);
        return SurfelMorton3(coord / 4u);
    }
    uint index = cell - centerCount;
    uint face = min(index / (faceArea * uint(SURFEL_GRID_SLICES)), 5u);
    uint inFace = index % (faceArea * uint(SURFEL_GRID_SLICES));
    uint angular = SurfelMorton3(uvec3((inFace % 32u) / 4u, ((inFace / 32u) % 32u) / 4u, 0u));
    uint morton2 = 0u;
    for (uint bit = 0u; bit < 3u; ++bit)
        morton2 |= ((angular >> (3u * bit)) & 3u) << (2u * bit);
    uint band = min(inFace / faceArea / 8u, 8u);
    return 512u + 576u * face + 64u * band + morton2;
}

void SurfelGridPlanes(int face, ivec3 cell, out vec4 planes[6])
{
    if (face == SURFEL_GRID_CENTER)
    {
        vec3 lo = vec3(cell) * SURFEL_GRID_CELL - SURFEL_GRID_HALF;
        vec3 hi = lo + SURFEL_GRID_CELL;
        planes[0] = vec4(-1, 0, 0, -lo.x);
        planes[1] = vec4( 1, 0, 0,  hi.x);
        planes[2] = vec4(0, -1, 0, -lo.y);
        planes[3] = vec4(0,  1, 0,  hi.y);
        planes[4] = vec4(0, 0, -1, -lo.z);
        planes[5] = vec4(0, 0,  1,  hi.z);
        return;
    }
    vec2 lo = vec2(cell.xy) * SURFEL_GRID_SLOPE - 1.0;
    vec2 hi = lo + SURFEL_GRID_SLOPE;
    planes[0] = vec4(SurfelFaceWorld(vec3(-1, 0, lo.x), face), 0);
    planes[1] = vec4(SurfelFaceWorld(vec3( 1, 0,-hi.x), face), 0);
    planes[2] = vec4(SurfelFaceWorld(vec3(0, -1, lo.y), face), 0);
    planes[3] = vec4(SurfelFaceWorld(vec3(0,  1,-hi.y), face), 0);
    planes[4] = vec4(SurfelFaceWorld(vec3(0, 0,-1), face), -SurfelGridBoundary(cell.z));
    planes[5] = vec4(SurfelFaceWorld(vec3(0, 0, 1), face),  SurfelGridBoundary(cell.z + 1));
}

bool SurfelDiskContainsCandidate(vec3 p, float radius, vec4 cuts[6], int count, float tolerance)
{
    if (dot(p, p) > radius * radius)
        return false;
    for (int i = 0; i < count; ++i)
        if (dot(cuts[i].xyz, p) > cuts[i].w + tolerance)
            return false;
    return true;
}

// Intersect the actual oriented disk with a cell. The point of the clipped
// tangent plane nearest the disk center is the origin, an edge projection,
// or the intersection of two edges. All three cases are tested.
bool SurfelDiskIntersectsCell(vec3 p, vec3 n, float radius, int face, ivec3 cell)
{
    vec4 planes[6];
    SurfelGridPlanes(face, cell, planes);
    vec4 cuts[6];
    int count = 0;
    bool centerInside = true;
    float tolerance = max(1e-6, radius * 1e-5);
    for (int i = 0; i < 6; ++i)
    {
        vec3 a = planes[i].xyz - dot(planes[i].xyz, n) * n;
        float b = planes[i].w - dot(planes[i].xyz, p);
        float reach = radius * length(a);
        if (b < -reach - tolerance)
            return false;
        if (b >= reach)
            continue;
        cuts[count++] = vec4(a, b);
        centerInside = centerInside && b >= -tolerance;
    }
    if (centerInside)
        return true;

    float testRadius = radius + tolerance;
    for (int i = 0; i < count; ++i)
    {
        vec3 a = cuts[i].xyz;
        float b = cuts[i].w;
        float aa = dot(a, a);
        if (aa > 1e-12 && SurfelDiskContainsCandidate(a * (b / aa), testRadius, cuts, count, tolerance))
            return true;
        for (int j = 0; j < i; ++j)
        {
            vec3 c = cuts[j].xyz;
            vec3 edge = cross(a, c);
            float denominator = dot(edge, n);
            if (abs(denominator) <= 1e-8)
                continue;
            vec3 q = (b * cross(c, n) + cuts[j].w * cross(n, a)) / denominator;
            if (SurfelDiskContainsCandidate(q, testRadius, cuts, count, tolerance))
                return true;
        }
    }
    return false;
}

#endif
