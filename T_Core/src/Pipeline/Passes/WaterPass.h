#pragma once

#include "Pipeline/Passes/TransparentPass.h"
#include "Pipeline/Passes/PathTracingPass.h"
#include <chrono>

// Water shares the forward mesh interface and depth test with transparency,
// and uses the same jittered camera as its opaque inputs, before TAA.
class WaterPass final : public TransparentPass
{
public:
    using TransparentPass::TransparentPass;
    const char* GetName() const override { return "Water"; }

    // Extend the render target downwards for refracted rays. The display,
    // picking and gizmos keep the original viewport and pixel density.
    struct Viewport
    {
        uint32_t width, height;
        glm::uvec4 crop; // x, y, width, height
        glm::mat4 projection{1.0f};
    };

    static Viewport GetViewport(uint32_t width, uint32_t height, bool overscan)
    {
        Viewport v{width, height, {0, 0, width, height}};
        if (!overscan || !width || !height) return v;
        const uint32_t border = (std::min(width, height) + 15u) / 16u + 1u;
        v.width += 2 * border;
        v.height += 6 * border;
        v.crop.x = border;
        v.crop.y = 5 * border;
        v.projection[0][0] = float(width) / v.width;
        v.projection[1][1] = float(height) / v.height;
        v.projection[3][1] = float(4 * border) / v.height;
        return v;
    }

    static bool HasWater(const Scene& scene)
    {
        for (auto [id, renderer] : scene.m_Registry.view<const Component::MeshRender>().each())
        {
            if (!scene.IsActive(id) || renderer.ModelPath.empty()) continue;
            for (const auto& material : renderer.materials)
                if (material && material->GetShader() && material->GetShader()->GetReflection().Water)
                    return true;
        }
        return false;
    }

protected:
    bool IsWaterPass() const override { return true; }

    void PreparePassResources(const Scene& scene, ForwardMeshRenderer::Textures& textures) override
    {
        // Use the existing ForwardLocalLights layout. A device-local upload
        // needs a staging copy, so keep it across frames until a light changes.
        const auto version = SceneChanges::Version(SceneChanges::Category::Lights);
        if (!m_Lights || version != m_LightVersion)
        {
            auto lights = GatherLocalLights(scene, true);
            if (lights.empty()) lights.push_back({});
            const auto bytes = static_cast<uint32_t>(lights.size() * sizeof(LocalLightData));
            if (!m_Lights || m_Lights->GetSize() != bytes)
                m_Lights = RHIBuffer::Create({bytes, BufferUsage::Storage, false, lights.data()});
            else
                m_Lights->Upload(lights.data(), bytes);
            m_LightVersion = version;
        }
        textures.passLights = m_Lights;

        using Clock = std::chrono::steady_clock;
        static const auto start = Clock::now();
        if (currentcamera && currentcamera->skybox)
            textures.sceneSky = currentcamera->skybox->m_Cmp;

        // Read the same environment as PT without changing opaque lighting.
        const auto& settings = GPUPathTracePass::GetSettings();
        const Uniforms data{
            {currentcamera->getpos(), 1.0f},
            {settings.environmentColor, settings.environmentIntensity},
            std::chrono::duration<float>(Clock::now() - start).count(),
            textures.sceneSky ? 1 : 0, {}
        };
        if (!m_Uniforms)
            m_Uniforms = RHIBuffer::Create({sizeof(data), BufferUsage::Uniform, true, &data});
        else
            m_Uniforms->Upload(&data, sizeof(data));
        textures.passUniforms = m_Uniforms;
    }

private:
    struct Uniforms
    {
        glm::vec4 viewPos;
        glm::vec4 environment;
        float timeSeconds;
        int32_t hasSky;
        glm::vec2 padding;
    };
    static_assert(sizeof(Uniforms) == 48);
    Ref<RHIBuffer> m_Uniforms;
    Ref<RHIBuffer> m_Lights;
    uint64_t m_LightVersion = 0;
};
