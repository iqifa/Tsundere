#pragma once
#include "Scene/Scene.h"
#include <vector>

// Matches Light in shaders/include/Lighting.glsl (std430, four vec4s).
struct LocalLightData
{
    glm::vec4 directionAmbient;
    glm::vec4 colorIntensity;
    glm::vec4 positionType;
    glm::vec4 params;
};
static_assert(sizeof(LocalLightData) == 64);

inline std::vector<LocalLightData> GatherLocalLights(const Scene& scene, bool includeDirectional = false,
    entt::entity shadowedDirectional = entt::null, std::vector<entt::entity>* outEntities = nullptr)
{
    std::vector<LocalLightData> result;
    if (outEntities)
        outEntities->clear();
    for (auto [id, transform, light] : scene.m_Registry.view<const Component::Transform, const Component::Light>().each())
    {
        using Type = Component::Light::LightType;
        if (!scene.IsActive(id) || (!includeDirectional && light.type == Type::Directional)) continue;
        // Pack SourceRadius into unused slots without changing the 64-byte Light ABI:
        //   Directional : directionAmbient.w = Ambient,      params.x = AngularRadius (deg)
        //   Point       : directionAmbient.w = SourceRadius, params   = (range, falloff, 0, 0)
        //   Spot        : directionAmbient.w = SourceRadius, params   = (range, falloff, innerDeg, outerDeg)
        //   Area        : directionAmbient.w = 0,            params   = (width, height, shape, 0)
        const float sourceRadius = light.SourceRadius > 0.0f ? light.SourceRadius : 0.0f;
        const float dirW = light.type == Type::Directional ? light.Ambient
                         : (light.type == Type::Point || light.type == Type::Spot) ? sourceRadius
                         : 0.0f;
        glm::vec4 params{ light.Params.Data[0], light.Params.Data[1], light.Params.Data[2], light.Params.Data[3] };
        if (light.type == Type::Directional)
            params = { sourceRadius, 0.0f, 0.0f, id == shadowedDirectional ? 1.0f : 0.0f };
        else if (light.type == Type::Point)
            params = { light.Params.Attenuation.Radius, light.Params.Attenuation.Falloff, 0.0f, 0.0f };
        else if (light.type == Type::Area)
            params = { light.Params.Area.Width, light.Params.Area.Height,
                static_cast<float>(light.Params.Area.Shape), 0.0f };

        result.push_back({ {Component::LightDirection(transform), dirW}, {light.Color, light.Intensity},
            {transform.Position, static_cast<float>(light.type)}, params });
        if (outEntities)
            outEntities->push_back(id);
    }
    return result;
}
