#shader compute
#version 450

// Vertex.h uses a tightly packed 22-word stride. Use scalar arrays so that
// std430 vec3 alignment cannot change the offsets used by vertex input.
layout(local_size_x=64) in;
layout(push_constant) uniform SkinRange { uvec4 range; };
layout(std430, binding=0) readonly buffer BindPose { uint src[]; };
layout(std430, binding=1) readonly buffer Indices { uint indices[]; };
layout(std430, binding=2) readonly buffer SkinPalette { mat4 bones[]; };
layout(std430, binding=3) buffer DrawVertices { uint dst[]; };
struct Triangle { vec4 a, b, c; };
struct Attributes { vec4 na, nb, nc; vec2 ta, tb, tc, pad; };
layout(std430, binding=4) writeonly buffer Positions { Triangle triangles[]; };
layout(std430, binding=5) writeonly buffer Shading { Attributes attribs[]; };

vec3 Unit(vec3 v, vec3 fallback)
{
    float l2 = dot(v, v);
    return l2 > 1e-24 && !isinf(l2) ? v * inversesqrt(l2) : fallback;
}

vec3 Source(uint i) { return uintBitsToFloat(uvec3(src[i], src[i+1], src[i+2])); }
vec3 Output3(uint i) { return uintBitsToFloat(uvec3(dst[i], dst[i+1], dst[i+2])); }
vec2 UV(uint i) { return uintBitsToFloat(uvec2(dst[i+6], dst[i+7])); }
void Store(uint i, vec3 value)
{
    uvec3 bits = floatBitsToUint(value);
    dst[i] = bits.x;
    dst[i+1] = bits.y;
    dst[i+2] = bits.z;
}

void Deform(uint i)
{
    mat4 m = mat4(0.0);
    float sum = 0.0;
    for (uint k=0; k<4; ++k)
    {
        uint id = src[i+14+k];
        float w = uintBitsToFloat(src[i+18+k]);
        if (id < uint(bones.length()) && w > 0.0 && !isinf(w))
        {
            m += bones[id] * w;
            sum += w;
        }
    }
    for (uint k=0; k<22; ++k)
        dst[i+k] = src[i+k];
    if (!(sum > 0.0) || isinf(sum))
        return;
    m /= sum;
    mat3 linear = mat3(m);
    mat3 normal = abs(determinant(linear)) > 1e-8 ? transpose(inverse(linear)) : linear;
    Store(i, (m * vec4(Source(i), 1.0)).xyz);
    Store(i+3, Unit(normal * Source(i+3), vec3(0)));
    Store(i+8, Unit(linear * Source(i+8), vec3(0)));
    Store(i+11, Unit(linear * Source(i+11), vec3(0)));
}

void ExpandTriangle(uint i)
{
    uint a = indices[3*i] * 22, b = indices[3*i+1] * 22, c = indices[3*i+2] * 22;
    vec3 x = Output3(a), y = Output3(b), z = Output3(c);
    vec3 n = Unit(cross(y-x, z-x), vec3(0,1,0));
    uint slot = range.z + i;
    triangles[slot] = Triangle(vec4(x,0), vec4(y,0), vec4(z,0));
    attribs[slot] = Attributes(vec4(Unit(Output3(a+3), n),0), vec4(Unit(Output3(b+3), n),0),
        vec4(Unit(Output3(c+3), n),0), UV(a), UV(b), UV(c), vec2(0));
}

void main()
{
    uint i = gl_GlobalInvocationID.x + gl_GlobalInvocationID.y * gl_NumWorkGroups.x * gl_WorkGroupSize.x;
    if (range.w == 0u)
    {
        if (i < range.x) Deform(i * 22);
    }
    else if (i < range.y)
        ExpandTriangle(i);
}
