#pragma once

#include "RHITypes.h"
#include "RHIBuffer.h"
#include "RHITexture.h"
#include "RHIRayTracing.h"
#include "Core/Core.h"
#include "HeadLine.h"

// Descriptor set — bundles texture/buffer bindings into one object.
// GL backend: Apply() immediately calls glActiveTexture/glBindTexture/glBindBufferBase.
// VK backend: stores VkDescriptorSet, Apply() records vkCmdBindDescriptorSets.

class T_API RHIDescriptorSet
{
public:
    virtual ~RHIDescriptorSet() = default;

    // Bind a 2D texture to a sampler binding point. The binding corresponds
    // to the `layout(binding=N)` qualifier on the GLSL sampler declaration.
    // The unit is the texture unit number used by the GLSL sampler2D
    // declaration; the two are decoupled because descriptor sets only care
    // about the binding, while the unit is a GL-specific concept used at
    // glBindTexture time. For Vulkan, the unit is ignored.
    virtual void BindTexture(uint32_t binding, Ref<RHITexture2D> texture, uint32_t unit) = 0;

    // Bind a non-owning texture reference. Render-graph resources are owned by
    // the graph and are only exposed as raw pointers during pass execution.
    virtual void BindTexture(uint32_t binding, RHITexture2D* texture, uint32_t unit) = 0;

    // Bind a cube map to a sampler slot.
    virtual void BindCubeMap(uint32_t binding, Ref<RHITextureCube> cubemap, uint32_t unit) = 0;

    // Bind a storage image for compute shader read/write.
    virtual void BindStorageImage(uint32_t binding, Ref<RHIStorageImage> image, ImageAccess access, uint32_t unit) = 0;

    // Bind a graph/persistent 2D texture (created with TextureUsage::Storage) as a
    // storage image (`layout(binding = N, rgba32f) uniform image2D`).
    // GL: glBindImageTexture(unit). VK: STORAGE_IMAGE descriptor in GENERAL layout
    // (call RHICommandBuffer::PrepareTextureForStorage first; RDG does it for WriteUAV).
    virtual void BindStorageTexture(uint32_t binding, RHITexture2D* texture, ImageAccess access, uint32_t unit) = 0;

    // Bind a storage-capable cubemap mip level as an imageCube for compute writes.
    // GL: glBindImageTexture(unit, id, mipLevel, GL_TRUE, 0, ...).
    // VK: STORAGE_IMAGE descriptor using a per-mip CUBE view in GENERAL layout.
    virtual void BindStorageCubeMap(uint32_t binding, RHITextureCube* cubemap, ImageAccess access,
                                    uint32_t unit, uint32_t mipLevel = 0) = 0;

    // Bind a top-level acceleration structure (`uniform accelerationStructureEXT`).
    // Only backends with RHIRayTracingScene::IsSupported() implement it.
    virtual void BindAccelerationStructure(uint32_t binding, Ref<RHIRayTracingScene> scene)
    {
        (void)binding;
        (void)scene;
    }

    // Bind a uniform buffer or storage buffer to a binding point.
    // For uniform buffers the descriptor carries the full buffer object —
    // the set "knows" which UBO binding it represents.
    // dynamicRange: For dynamic buffers, specifies the size of a single element
    //               (used in Vulkan to set descriptor range). If 0, uses full buffer size.
    virtual void BindUniformBuffer(uint32_t binding, Ref<RHIBuffer> buffer, uint32_t dynamicRange = 0) = 0;
    virtual void BindStorageBuffer(uint32_t binding, Ref<RHIBuffer> buffer) = 0;

    // Mark a buffer binding as dynamic (allows dynamic offsets in BindDescriptorSet).
    // Must be called BEFORE Apply() to take effect in Vulkan descriptor set layout.
    // For OpenGL, this is handled automatically in Apply() via glBindBufferRange.
    virtual void MarkBindingAsDynamic(uint32_t binding) = 0;

    // Apply all bindings now.
    // GL: immediate glActiveTexture + glBindTexture + glBindBufferBase calls.
    // VK: records VkDescriptorSet binding for later vkCmdBindDescriptorSets.
    // dynamicOffsets: array of offsets for dynamic uniform buffers (in binding order)
    // dynamicOffsetCount: number of dynamic offsets provided
    virtual void Apply(uint32_t slot = 0, const uint32_t* dynamicOffsets = nullptr,
                      uint32_t dynamicOffsetCount = 0) = 0;

    // Reset all bindings (called each frame before rebuilding the set)
    virtual void Reset() = 0;

    // Backend-native descriptor-set layout used when constructing a pipeline.
    // GL returns zero; Vulkan returns VkDescriptorSetLayout cast to uintptr_t.
    virtual uintptr_t GetLayoutNativeID() const { return 0; }

    // Factory
    static Ref<RHIDescriptorSet> Create();
};
