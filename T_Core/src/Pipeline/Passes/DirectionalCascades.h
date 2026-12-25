#pragma once
#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <array>
#include <cmath>
#include <cstdint>

namespace DirectionalCSM
{
    constexpr uint32_t Count = 4;
    constexpr float BlendFraction = 0.1f;

    // std140 PerPass_DirectionalCSM. A zero last split disables sampling.
    struct Uniforms
    {
        std::array<glm::mat4, Count> viewProj{};
        std::array<glm::vec4, Count> atlasUV{};
        glm::vec4 farDepth{0.0f};
        glm::vec4 blendStart{0.0f};
        glm::vec4 viewDepthRow{0.0f};
    };
    static_assert(sizeof(Uniforms) == 368);

    inline Uniforms Fit(const glm::mat4& view, const glm::mat4& projection,
        float nearPlane, float farPlane, glm::vec3 direction, uint32_t tileSize, float casterMargin)
    {
        Uniforms result{};
        if (!(farPlane > nearPlane && nearPlane > 0.0f) || tileSize < 4 || glm::dot(direction, direction) < 1e-8f)
            return result;

        direction = glm::normalize(direction);
        const glm::vec3 up = std::abs(direction.y) > 0.99f ? glm::vec3(0, 0, 1) : glm::vec3(0, 1, 0);
        const glm::mat4 lightRotation = glm::lookAtRH(glm::vec3(0), direction, up);
        const glm::mat4 inverseView = glm::inverse(view);
        const glm::mat4 inverseProjection = glm::inverse(projection);
        result.viewDepthRow = -glm::transpose(view)[2];

        // Unproject one point on each perspective ray, normalised to view Z = -1.
        // Mid clip depth is finite in both NO and ZO camera conventions.
        std::array<glm::vec3, 4> rays;
        for (uint32_t i = 0; i < rays.size(); ++i)
        {
            glm::vec4 p = inverseProjection * glm::vec4(i & 1 ? 1.f : -1.f, i & 2 ? 1.f : -1.f, 0.5f, 1.f);
            rays[i] = glm::vec3(p) / -p.z;
        }

        for (uint32_t i = 0; i < Count; ++i)
        {
            const float t = float(i + 1) / Count;
            // Concentrate the first splits near the eye on long view ranges.
            const float distribution = glm::mix(t, t*t*t, glm::smoothstep(50.f, 500.f, farPlane));
            const float end = glm::mix(glm::mix(nearPlane, farPlane, distribution),
                nearPlane * std::pow(farPlane / nearPlane, t), 0.65f);
            const float previous = i ? result.farDepth[i - 1] : nearPlane;
            const float start = i ? result.blendStart[i - 1] : nearPlane;
            result.farDepth[i] = end;
            result.blendStart[i] = glm::mix(end, previous, BlendFraction);

            glm::vec3 center(0);
            for (const auto& ray : rays)
                center += ray * ((start + end) / 8.f);
            float radius = 0;
            for (const auto& ray : rays)
                radius = glm::max(radius, glm::max(glm::distance(ray * start, center), glm::distance(ray * end, center)));

            // Leave a texel guard band for texel snapping, normal offset bias, and the 3x3 PCF kernel.
            radius = std::ceil(radius * 16.f) / 16.f * (float(tileSize) / glm::max(float(tileSize) - 6.f, 1.f));
            const float texel = 2.f * radius / tileSize;
            glm::vec3 lightCenter(lightRotation * inverseView * glm::vec4(center, 1));
            lightCenter.x = std::round(lightCenter.x / texel) * texel;
            lightCenter.y = std::round(lightCenter.y / texel) * texel;
            const float eyeZ = lightCenter.z + radius + casterMargin;
            const glm::mat4 lightView = glm::translate(glm::mat4(1), -glm::vec3(lightCenter.x, lightCenter.y, eyeZ)) * lightRotation;
            result.viewProj[i] = glm::orthoRH_ZO(-radius, radius, -radius, radius, 0.f,
                2.f * radius + casterMargin) * lightView;
        }
        return result;
    }

    inline Uniforms FitCamera(const glm::mat4& view, const glm::mat4& projection,
        float nearPlane, float farPlane, glm::vec3 direction, uint32_t tileSize, float maxDistance)
    {
        const float end = maxDistance > nearPlane ? glm::min(maxDistance, farPlane) : farPlane;
        // A nearby receiver can be shaded by a roof far outside its camera slice.
        return Fit(view, projection, nearPlane, end, direction, tileSize, glm::max(40.f, farPlane));
    }
}
