#pragma once

#include "Platform/RHI/RHIDescriptorSet.h"
#include "Core/Core.h"
#include <vector>

// GL implementation of RHIDescriptorSet.
// Stores bindings and applies them immediately via glActiveTexture/glBindTexture/glBindImageTexture/glBindBufferBase.
// This bridges OpenGL's implicit binding model with the RHI's explicit descriptor set model.
class T_API GLDescriptorSet : public RHIDescriptorSet
{
public:
    GLDescriptorSet() = default;
    ~GLDescriptorSet() override = default;

    void BindTexture(uint32_t binding, Ref<RHITexture2D> texture, uint32_t unit) override;
    void BindTexture(uint32_t binding, RHITexture2D* texture, uint32_t unit) override;
    void BindCubeMap(uint32_t binding, Ref<RHITextureCube> cubemap, uint32_t unit) override;
    void BindStorageImage(uint32_t binding, Ref<RHIStorageImage> image, ImageAccess access, uint32_t unit) override;
    void BindStorageTexture(uint32_t binding, RHITexture2D* texture, ImageAccess access, uint32_t unit) override;
    void BindStorageCubeMap(uint32_t binding, RHITextureCube* cubemap, ImageAccess access,
                            uint32_t unit, uint32_t mipLevel = 0) override;
    void BindUniformBuffer(uint32_t binding, Ref<RHIBuffer> buffer, uint32_t dynamicRange = 0) override;
    void BindStorageBuffer(uint32_t binding, Ref<RHIBuffer> buffer) override;

    void MarkBindingAsDynamic(uint32_t binding) override;

    void Apply(uint32_t slot = 0, const uint32_t* dynamicOffsets = nullptr,
              uint32_t dynamicOffsetCount = 0) override;
    void Reset() override;

    uintptr_t GetLayoutNativeID() const override { return 0; }

private:
    struct TextureBinding {
        Ref<RHITexture2D> ownedTexture;
        RHITexture2D* texture = nullptr;
        uint32_t unit;
    };
    struct CubeMapBinding {
        Ref<RHITextureCube> cubemap;
        uint32_t unit;
    };
    struct StorageImageBinding {
        Ref<RHIStorageImage> image;
        uint32_t unit;
        ImageAccess access;
    };
    struct StorageTextureBinding {
        RHITexture2D* texture = nullptr;
        uint32_t unit;
        ImageAccess access;
    };
    struct StorageCubeMapBinding {
        RHITextureCube* cubemap = nullptr;
        uint32_t unit;
        ImageAccess access;
        uint32_t mipLevel = 0;
    };
    struct BufferBinding {
        Ref<RHIBuffer> buffer;
        uint32_t slot;
        bool isStorage;
        uint32_t dynamicRange = 0;
    };

    std::vector<TextureBinding> m_Textures;
    std::vector<CubeMapBinding> m_Cubemaps;
    std::vector<StorageImageBinding> m_StorageImages;
    std::vector<StorageTextureBinding> m_StorageTextures;
    std::vector<StorageCubeMapBinding> m_StorageCubemaps;
    std::vector<BufferBinding> m_Buffers;
};

// Factory — compile-time binding
#ifdef RenderAPI_OpenGL
inline Ref<RHIDescriptorSet> RHIDescriptorSet::Create()
{
    return CreateRef<GLDescriptorSet>();
}
#endif
