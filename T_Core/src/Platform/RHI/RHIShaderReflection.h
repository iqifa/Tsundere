#pragma once

#include <cstdint>
#include <string>
#include <vector>

// Resource layout reflected from compiled SPIR-V (see ShaderCompiler.cpp).
// Offsets and sizes follow the block's declared layout (std140 / std430), so
// C++ structs mirroring a block can be checked against them at load time.

struct ShaderBlockMember
{
    std::string Name;
    std::string Type;
    uint32_t    Offset      = 0;
    uint32_t    Size        = 0;   // 0 for runtime-sized arrays
    uint32_t    ArrayStride = 0;   // 0 when the member is not an array
};

struct ShaderBlock
{
    std::string Name;
    uint32_t    Set     = 0;
    uint32_t    Binding = 0;
    uint32_t    Size    = 0;       // declared size, excluding a trailing runtime array
    std::vector<ShaderBlockMember> Members;
};

struct ShaderImageBinding
{
    std::string Name;
    std::string Type;              // GLSL type name, e.g. "sampler2D", "image2D"
    uint32_t    Set     = 0;
    uint32_t    Binding = 0;
};

enum class MaterialRenderPass { Legacy, Forward, GBuffer };
enum class DeferredShadingModel { DefaultLit = 0, Unlit = 1, ClearCoat = 2, Subsurface = 3 };

inline bool IsComplexShadingModel(DeferredShadingModel model)
{
    return model == DeferredShadingModel::ClearCoat || model == DeferredShadingModel::Subsurface;
}

struct ShaderFragmentOutput
{
    uint32_t Location;
    std::string Type;
};

struct ShaderReflection
{ 
    bool Transparent = false;
    bool Water = false;
    MaterialRenderPass RenderPass = MaterialRenderPass::Legacy;
    DeferredShadingModel ShadingModel = DeferredShadingModel::DefaultLit;
    std::vector<ShaderFragmentOutput> FragmentOutputs;
    std::vector<ShaderBlock>        UniformBlocks;
    std::vector<ShaderBlock>        StorageBlocks;
    std::vector<ShaderImageBinding> SampledImages;
    std::vector<ShaderImageBinding> StorageImages;
    // Vulkan ray query: `uniform accelerationStructureEXT` bindings (Type = "accelerationStructureEXT").
    std::vector<ShaderImageBinding> AccelerationStructures;
    // Push-constant block. Name is the GLSL instance name (the `pc` in
    // `uniform DrawPush { ... } pc`). Members carry the SPIR-V offset, which
    // is the same layout Vulkan copies with vkCmdPushConstants.
    std::vector<ShaderBlock>        PushConstants;
    // Simple scalar/vector vertex inputs. Keep the original layout for
    // unreflected programs, composite attributes and locations above 31.
    uint32_t VertexInputMask = UINT32_MAX;
    bool UsesVertexInput(uint32_t location) const
    {
        return location >= 32u || (VertexInputMask & (1u << location)) != 0u;
    }

    const ShaderBlock* FindUniformBlock(uint32_t binding, uint32_t set = 0) const
    {
        return Find(UniformBlocks, binding, set);
    }

    const ShaderBlock* FindStorageBlock(uint32_t binding, uint32_t set = 0) const
    {
        return Find(StorageBlocks, binding, set);
    }

private:
    static const ShaderBlock* Find(const std::vector<ShaderBlock>& blocks, uint32_t binding, uint32_t set)
    {
        for (const auto& block : blocks)
            if (block.Binding == binding && block.Set == set)
                return &block;
        return nullptr;
    }
};

inline bool IsSceneTexture(const std::string& name)
{
    return name == "u_OpaqueColor" || name == "u_OpaqueDepth" || name == "u_SurfelProbes" ||
        name == "u_SceneSky";
}
