#include "GLTextureCube.h"
#include "Core/Assets/CubemapAsset.h"
#include "GLDebug.h"
#include "Debug/Debug.h"
#include "stb_image/stb_image.h"
#include <algorithm>

namespace
{
    unsigned int ToGLInternalFormat(Format fmt)
    {
        switch (fmt)
        {
        case Format::R8_UNORM:    return GL_R8;
        case Format::RGBA8_UNORM: return GL_RGBA8;
        case Format::RGBA8_SRGB:  return GL_SRGB8_ALPHA8;
        case Format::R16F:        return GL_R16F;
        case Format::RG16F:       return GL_RG16F;
        case Format::RGBA16F:     return GL_RGBA16F;
        case Format::RGBA32F:     return GL_RGBA32F;
        default:                  return GL_RGBA8;
        }
    }

    unsigned int ToGLAccess(ImageAccess access)
    {
        switch (access)
        {
        case ImageAccess::ReadOnly:  return GL_READ_ONLY;
        case ImageAccess::WriteOnly: return GL_WRITE_ONLY;
        case ImageAccess::ReadWrite: return GL_READ_WRITE;
        default:                     return GL_READ_WRITE;
        }
    }
}

GLTextureCube::GLTextureCube(unsigned int existingGLID, uint32_t size)
    : m_RendererID(existingGLID), m_Size(size), m_MipLevels(1), m_Format(Format::RGBA8_UNORM)
    , m_OwnsTexture(false)   // borrowed reference
{
}

GLTextureCube::GLTextureCube(const TextureCubeDesc& desc)
    : m_Size(desc.size)
    , m_MipLevels(std::max<uint32_t>(1u, desc.mipLevels))
    , m_Format(desc.format)
{
    GLCall(glEnable(GL_TEXTURE_CUBE_MAP_SEAMLESS));

    // Empty GPU cubemap allocation (e.g. IBL irradiance / prefiltered environment map).
    if (desc.assetPath.empty() && desc.facePaths.empty())
    {
        if (m_Size == 0)
        {
            Error_Core("GLTextureCube: empty GPU cubemap requires size > 0");
            return;
        }

        GLCall(glGenTextures(1, &m_RendererID));
        GLCall(glBindTexture(GL_TEXTURE_CUBE_MAP, m_RendererID));
        GLCall(glTexStorage2D(GL_TEXTURE_CUBE_MAP, static_cast<GLsizei>(m_MipLevels),
            ToGLInternalFormat(m_Format), static_cast<GLsizei>(m_Size), static_cast<GLsizei>(m_Size)));

        const GLint minFilter = (m_MipLevels > 1)
            ? (desc.minFilter == FilterMode::Nearest ? GL_NEAREST_MIPMAP_NEAREST : GL_LINEAR_MIPMAP_LINEAR)
            : (desc.minFilter == FilterMode::Nearest ? GL_NEAREST : GL_LINEAR);
        const GLint magFilter = desc.magFilter == FilterMode::Nearest ? GL_NEAREST : GL_LINEAR;

        GLCall(glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, minFilter));
        GLCall(glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, magFilter));
        GLCall(glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE));
        GLCall(glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE));
        GLCall(glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE));
        GLCall(glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_BASE_LEVEL, 0));
        GLCall(glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAX_LEVEL, static_cast<GLint>(m_MipLevels - 1)));
        GLCall(glBindTexture(GL_TEXTURE_CUBE_MAP, 0));
        return;
    }

    Engine::CubemapAsset packed;
    if (!desc.assetPath.empty())
    {
        packed = Engine::CubemapAsset::Load(desc.assetPath);
        m_Size = packed.size;
    }
    if (desc.assetPath.empty() && desc.facePaths.size() < 6)
    {
        Error_Core("GLTextureCube: need 6 face paths, got {}", desc.facePaths.size());
        return;
    }

    GLCall(glGenTextures(1, &m_RendererID));
    GLCall(glBindTexture(GL_TEXTURE_CUBE_MAP, m_RendererID));

    for (unsigned int i = 0; i < 6; i++)
    {
        if (!packed.pixels.empty())
        {
            GLCall(glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + i, 0, GL_RGBA8,
                m_Size, m_Size, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                packed.pixels.data() + size_t(i) * m_Size * m_Size * 4));
            continue;
        }
        int w, h, ch;
        // Cubemap faces are authored for the unflipped OpenGL convention.
        // 2D loads flip vertically; sharing that flag turns the sky upside down.
        unsigned char* data = Engine::LoadImageSTB(desc.facePaths[i].c_str(), &w, &h, &ch, 4, false);
        if (data)
        {
            if (m_Size == 0) { m_Size = static_cast<uint32_t>(w); }
            GLCall(glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + i, 0, GL_RGBA8,
                w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, data));
            stbi_image_free(data);
        }
        else
        {
            Error_Core("GLTextureCube: failed to load face {}: {}", i, desc.facePaths[i]);
        }
    }

    GLCall(glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_LINEAR));
    GLCall(glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_LINEAR));
    GLCall(glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE));
    GLCall(glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE));
    GLCall(glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE));

    GLCall(glBindTexture(GL_TEXTURE_CUBE_MAP, 0));
}

GLTextureCube::~GLTextureCube()
{
    if (m_OwnsTexture && m_RendererID)
        GLCall(glDeleteTextures(1, &m_RendererID));
}

void GLTextureCube::Bind(uint32_t slot)
{
    GLCall(glActiveTexture(GL_TEXTURE0 + slot));
    GLCall(glBindTexture(GL_TEXTURE_CUBE_MAP, m_RendererID));
}

void GLTextureCube::BindAsImage(uint32_t slot, ImageAccess access, uint32_t mipLevel)
{
    const uint32_t clampedMip = std::min(mipLevel, m_MipLevels > 0 ? m_MipLevels - 1 : 0u);
    GLCall(glBindImageTexture(slot, m_RendererID, static_cast<GLint>(clampedMip), GL_TRUE, 0,
        ToGLAccess(access), ToGLInternalFormat(m_Format)));
}

void GLTextureCube::UnbindAsImage(uint32_t slot)
{
    GLCall(glBindImageTexture(slot, 0, 0, GL_TRUE, 0, GL_READ_ONLY, ToGLInternalFormat(m_Format)));
}
