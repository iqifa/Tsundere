#ifndef TS_SURFEL_MEAN_GLSL
#define TS_SURFEL_MEAN_GLSL

// Multi-scale mean estimator, Ray Tracing Gems chapter 25, PDF pp. 26–27.
// Bootstrap the statistics from actual samples before clipping outliers.
float UpdateSurfelMean(vec3 batch, vec3 batchVariance, uint previous, uint count, float editBlend,
                      inout vec4 longTerm, inout vec4 shortTerm, inout vec3 variance, float gainFloor)
{
    if (previous < 16u)
    {
        float weight = float(count) / float(previous + count);
        vec3 delta = batch - longTerm.rgb;
        longTerm.rgb += weight * delta;
        variance = mix(variance, batchVariance + delta * (batch - longTerm.rgb), weight);
        shortTerm.rgb = longTerm.rgb;
        return weight;
    }

    vec3 sigma = sqrt(max(variance, vec3(1e-5)));
    if (editBlend == 0.0)
        batch = min(batch, shortTerm.rgb + 0.1 + 8.0 * sigma);
    // GIBS p. 76: the batch size supplies the relative confidence. Four
    // rays give the base coefficients, and the gain is bounded for large batches.
    float confidence = 2.0 * float(count) / (float(count) + 4.0);
    vec3 delta = batch - shortTerm.rgb;
    shortTerm.rgb += max(0.08 * confidence, editBlend) * delta;
    variance = max(mix(variance, batchVariance + delta * (batch - shortTerm.rgb), 0.04 * confidence), vec3(0));
    sigma = sqrt(max(variance, vec3(1e-5)));

    const vec3 luma = vec3(0.299, 0.587, 0.114);
    float disagreement = dot(luma, abs(shortTerm.rgb - longTerm.rgb) / sigma);
    shortTerm.a = mix(shortTerm.a, disagreement, 0.08);
    float catchUp = smoothstep(0.0, 1.0, disagreement * max(0.02, shortTerm.a - 0.2));
    float blend = max(1.0 / 256.0, catchUp) * longTerm.a;
    float noiseReduction = clamp(0.5 * dot(luma, shortTerm.rgb / sigma), 1.0 / 32.0, 1.0);
    longTerm.a = mix(longTerm.a, noiseReduction, 0.1);
    float gain = clamp(max(blend * confidence, max(editBlend, gainFloor)), 0.0, 1.0);
    longTerm.rgb = mix(longTerm.rgb, batch, gain);
    return gain;
}

#endif
