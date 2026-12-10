#pragma once
#include "Scene/LocalLights.h"

// Shared by the two mutually exclusive local-light paths in one viewport.
struct LocalLightSettings
{
    bool generated = false;
    std::vector<LocalLightData> lights;
    int tile = 64, slices = 24, capacity = 32;
    bool heatmap = false, diagnostics = false, timeStages = false;
    glm::uvec4 grid{};
    struct Counters {
        uint32_t empty, overflow, total, peak, evaluationsLow, evaluationsHigh;
    } counters{};
    bool valid = false;
    double cullMs = -1, shadeMs = -1;

    std::vector<LocalLightData> Collect(const Scene& scene) const
    {
        return generated ? lights : GatherLocalLights(scene);
    }
};
