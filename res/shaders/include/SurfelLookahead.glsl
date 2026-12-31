// Estimate the footprint when the hit reaches the viewport. Using its
// current, more oblique view depth would plant too many undersized disks.
float ArrivalRadius(vec3 p, vec3 n, vec2 ndc)
{
    vec2 edge = clamp(ndc, -1.0, 1.0) * (0.5 * u_Environment.x * vec2(u_Config.yz));
    float depth = length(p - u_Camera.xyz) * inversesqrt(1.0 + dot(edge, edge));
    return SurfelRadius(p, n, depth * u_Environment.x);
}

void FindAhead(uint index)
{
    if (index >= pc.stage.w)
        return;
    u_Ahead[index].instance = EMPTY;

    // Stratify the capped budget over both strips, including the first
    // step inside the viewport so the first frame of a turn gets samples.
    uint rng = PT_InitRng(index, 917u, u_Frame.x);
    ivec2 span = ivec2(pc.stage.yz);
    uvec2 size = uvec2(abs(span));
    uint horizontal = size.x * u_Frame.w;
    uint total = horizontal + size.y * u_Frame.z;
    uint tap = min(uint((float(index) + PT_Rand(rng)) * float(total) / float(pc.stage.w)), total - 1u);
    bool alongX = tap < horizontal;
    uint width = alongX ? size.x : size.y;
    uint height = alongX ? u_Frame.w : u_Frame.z;
    tap = alongX ? tap : tap - horizontal;
    float lane = (float(tap % height) + PT_Rand(rng)) / float(height);
    // Spend a quarter of taps just inside the edge. Space the remaining
    // taps progressively farther apart towards the end of the prediction.
    float t = (float(tap / height) + PT_Rand(rng)) / float(width) - 0.25;
    float inset = float(width) * t * (t < 0.0 ? 0.4 : 0.6 + 0.8 * t);
    float margin = inset / float(alongX ? u_Frame.z : u_Frame.w);
    // When yaw and pitch change together, extend each strip into its
    // half of the incoming corner. The in-view taps stay on the G-buffer.
    int transverse = alongX ? span.y : span.x;
    float extension = max(inset, 0.0) * float(abs(transverse)) / float(width * height);
    lane += extension * (transverse < 0 ? lane - 1.0 : lane);
    float side = (alongX ? span.x : span.y) < 0 ? -margin : 1.0 + margin;
    vec2 uv = alongX ? vec2(side, lane) : vec2(lane, side);
    vec2 ndc = 2.0 * uv - 1.0;

    // A ray query supplies a real triangle anchor where there is no G-buffer.
    vec4 nearH = u_InvViewProj * vec4(ndc, 1, 1);
    vec3 offset = nearH.xyz / nearH.w - u_Camera.xyz;
    float nearT = length(offset);
    if (nearT <= 0.0)
        return;
    vec3 dir = offset / nearT;
    PTHit hit;
    if (!PT_IntersectScene(PTRay(u_Camera.xyz, nearT, dir, PT_INF), hit))
        return;
    Anchor anchor = Anchor(hit.instance, hit.primitive, hit.bary);
    vec3 p, n;
    vec4 lighting;
    if (!AnchorSurface(anchor, p, n, lighting))
        return;
    vec4 clip = u_ViewProj * vec4(p, 1);
    if (clip.z < 0.0 || clip.z >= clip.w)
        return;
    if (dot(n, dir) > 0.0)
    {
        anchor.triangleAndSide |= 0x80000000u;
        n = -n;
    }
    float pixelSize = WorldPixelSize(p);
    if (margin <= 0.0)
    {
        uvec2 pixel = min(uvec2(uv * vec2(u_Config.yz)), u_Config.yz - 1u);
        vec3 q, m;
        float qDepth;
        if (!ReadSurface(pixel, q, m, qDepth) || dot(m, n) < 0.95 ||
            length(q - p) > 2.0 * pixelSize + 2.0 * DepthPositionError(q, qDepth))
            return;
    }

    float radius = ArrivalRadius(p, n, ndc);
    float area = 256.0 * pixelSize * pixelSize / max(abs(dot(dir, n)), 0.2);
    float freeFraction = 1.0 - float(u_ActiveArgs.w) / float(CAPACITY);
    // Already visible samples only need to bridge holes until the next
    // screen pass. Avoid covering the same patch twice at the edge.
    float threshold = mix(0.1, margin <= 0.0 ? 0.2 : 0.6, smoothstep(0.0, 0.18, freeFraction));
    // Fill the leading edge first without adding more intersection queries.
    float urgent = 1.0 - smoothstep(0.0, max(1.0, float(width) / 3.0), inset);
    float probability = (1.0 + urgent) * 1.5 * area / (PI * radius * radius);
    if (PT_Rand(rng) < probability && !AlreadyCovered(p, n, 0.0, threshold, false))
        u_Ahead[index] = anchor;
}

void SpawnAhead(uint index)
{
    if (index >= pc.stage.y || u_Ahead[index].instance == EMPTY)
        return;
    Anchor anchor = u_Ahead[index];
    vec3 p, n;
    vec4 lighting;
    if (!AnchorSurface(anchor, p, n, lighting))
        return;
    vec4 clip = u_ViewProj * vec4(p, 1);
    vec2 ndc = clip.xy / clip.w;
    StartDisk(anchor, p, n, lighting, ArrivalRadius(p, n, ndc), all(lessThanEqual(abs(ndc), vec2(1))));
}
