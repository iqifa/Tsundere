#pragma once

#include "Platform/RHI/RHITexture.h"

// GL implementation of RHITextureCube.
// Wraps GL_TEXTURE_CUBE_MAP, uses stb_image for 6-face loading.
class T_API GLTextureCube : public RHITextureCube
{
public:
    explicit GLTextureCube(const TextureCubeDesc& desc);

    // Wrap an existing GL cubemap (borrowed — does NOT delete on destruction)
    GLTextureCube(unsigned int existingGLID, uint32_t size);

    ~GLTextureCube() override;

    void Bind(uint32_t slot) override;
    void BindAsImage(uint32_t slot, ImageAccess access, uint32_t mipLevel = 0) override;
    void UnbindAsImage(uint32_t slot) override;

    uint32_t GetSize() const override { return m_Size; }
    uint32_t GetMipLevels() const override { return m_MipLevels; }
    Format GetFormat() const override { return m_Format; }
    uintptr_t GetNativeID() const override { return static_cast<uintptr_t>(m_RendererID); }

    unsigned int GetGLID() const { return m_RendererID; }

private:
    unsigned int m_RendererID = 0;
    uint32_t m_Size = 0;
    uint32_t m_MipLevels = 1;
    Format m_Format = Format::RGBA8_UNORM;
    bool m_OwnsTexture = true;       // false = wrapped (borrowed) texture
};

// Factory
#ifdef RenderAPI_OpenGL
inline Ref<RHITextureCube> RHITextureCube::Create(const TextureCubeDesc& desc)
{
    return CreateRef<GLTextureCube>(desc);
}
#endif
