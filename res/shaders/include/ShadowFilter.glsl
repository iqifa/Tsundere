#ifndef TS_SHADOW_FILTER
#define TS_SHADOW_FILTER
// Octahedral world normal, positive view depth, luminance second moment.
vec3 DecodeNormal(vec2 oct)
{
    vec3 n = vec3(oct, 1.0 - abs(oct.x) - abs(oct.y));
    n.xy -= sign(n.xy) * max(-n.z, 0.0);
    return normalize(n);
}
float MeanVisibility(vec3 v) { return dot(v, vec3(0.2126, 0.7152, 0.0722)); }
#endif
