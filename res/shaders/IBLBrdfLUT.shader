#shader compute
#version 450

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(rgba16f, binding = 0) writeonly uniform image2D u_BrdfLUT;

layout(push_constant) uniform BrdfPush
{
    // x: lutSize, y: sampleCount
    vec4 params;
} pc;

const float PI = 3.14159265359;

float RadicalInverse_VdC(uint bits)
{
    bits = (bits << 16u) | (bits >> 16u);
    bits = ((bits & 0x55555555u) << 1u) | ((bits & 0xAAAAAAAAu) >> 1u);
    bits = ((bits & 0x33333333u) << 2u) | ((bits & 0xCCCCCCCCu) >> 2u);
    bits = ((bits & 0x0F0F0F0Fu) << 4u) | ((bits & 0xF0F0F0F0u) >> 4u);
    bits = ((bits & 0x00FF00FFu) << 8u) | ((bits & 0xFF00FF00u) >> 8u);
    return float(bits) * 2.3283064365386963e-10;
}

vec2 Hammersley(uint i, uint N)
{
    return vec2(float(i) / float(N), RadicalInverse_VdC(i));
}

// Heitz 2018: "Sampling the GGX Distribution of Visible Normals" (isotropic, N = +Z).
vec3 SampleGGXVNDF(vec3 Ve, float alpha, vec2 Xi)
{
    vec3 Vh = normalize(vec3(alpha * Ve.x, alpha * Ve.y, Ve.z));
    float lensq = Vh.x * Vh.x + Vh.y * Vh.y;
    vec3 T1 = lensq > 1e-16 ? vec3(-Vh.y, Vh.x, 0.0) * inversesqrt(lensq) : vec3(1.0, 0.0, 0.0);
    vec3 T2 = cross(Vh, T1);

    float r = sqrt(clamp(Xi.x, 0.0, 1.0));
    float phi = 2.0 * PI * Xi.y;
    float t1 = r * cos(phi);
    float t2 = r * sin(phi);
    float s = 0.5 * (1.0 + Vh.z);
    t2 = (1.0 - s) * sqrt(max(0.0, 1.0 - t1 * t1)) + s * t2;

    vec3 Nh = t1 * T1 + t2 * T2 + sqrt(max(0.0, 1.0 - t1 * t1 - t2 * t2)) * Vh;
    return normalize(vec3(alpha * Nh.x, alpha * Nh.y, max(0.0, Nh.z)));
}

// Separable Smith G1 matching PBRMasking in PBR.glsl.
float GeometryG1_GGX(float nx, float a2)
{
    return 2.0 * nx / max(nx + sqrt(a2 + (1.0 - a2) * nx * nx), 1e-8);
}

void main()
{
    uint lutSize = uint(pc.params.x + 0.5);
    uvec2 gid = gl_GlobalInvocationID.xy;
    if (gid.x >= lutSize || gid.y >= lutSize)
        return;

    float NdotV = max((float(gid.x) + 0.5) / float(lutSize), 1e-4);
    float roughness = clamp((float(gid.y) + 0.5) / float(lutSize), 0.0, 1.0);
    float alpha = max(roughness * roughness, 0.0025);
    float a2 = alpha * alpha;
    uint sampleCount = max(1u, uint(pc.params.y + 0.5));

    vec3 V = vec3(sqrt(max(1.0 - NdotV * NdotV, 0.0)), 0.0, NdotV);

    float A = 0.0;
    float B = 0.0;

    for (uint i = 0u; i < sampleCount; ++i)
    {
        vec2 Xi = Hammersley(i, sampleCount);
        vec3 H = SampleGGXVNDF(V, alpha, Xi);
        vec3 L = reflect(-V, H);

        float NdotL = L.z;
        float VdotH = dot(V, H);

        if (NdotL > 0.0 && VdotH > 0.0)
        {
            // With VNDF sampling, D(H) * G1(V) / (4 * NdotV) cancels out the PDF exactly,
            // leaving only G1(L) as the single-scattering visibility weight.
            float G_Vis = GeometryG1_GGX(NdotL, a2);
            float Fc = pow(clamp(1.0 - VdotH, 0.0, 1.0), 5.0);

            A += (1.0 - Fc) * G_Vis;
            B += Fc * G_Vis;
        }
    }

    A /= float(sampleCount);
    B /= float(sampleCount);
    imageStore(u_BrdfLUT, ivec2(gid), vec4(A, B, 0.0, 1.0));
}
