#include "RenderGraphPass.h"
#include "RenderGraphPipelineHelper.h"
#include <Platform/RHI/RHIPipeline.h>
#include <stdexcept>

// ============================================================================
// RenderGraphBuilder 实现
// ============================================================================

RenderGraphBuilder::RenderGraphBuilder(RenderGraph& graph, RGPass& pass, const std::string& passName)
    : m_Graph(graph), m_Pass(pass), m_PassName(passName)
{
}

RGTextureHandle RenderGraphBuilder::ReadTexture(const std::string& name, RGAccess access)
{
    // 先尝试从本地缓存查找（Pass 创建的资源）
    auto localIt = m_LocalTextures.find(name);
    if (localIt != m_LocalTextures.end())
    {
        RGTextureHandle handle = localIt->second;
        m_Pass.reads.push_back({ handle.id, access });
        return handle;
    }

    // 尝试从全局查找
    RGTextureHandle handle = m_Graph.GetTextureByName(name);
    if (handle.id != InvalidResourceId)
    {
        m_Pass.reads.push_back({ handle.id, access });
    }

    return handle;
}

void RenderGraphBuilder::DescribeTextureCopy(RGTextureHandle source, RGTextureHandle destination, bool afterRender)
{
    m_Pass.textureCopies.push_back({ source, destination, afterRender });
}

const RDGTextureDesc& RenderGraphBuilder::GetTextureDesc(RGTextureHandle handle) const
{
    if (handle.generation != m_Graph.GetGeneration())
        throw std::invalid_argument("RenderGraphBuilder::GetTextureDesc: stale texture handle");
    return m_Graph.resources_.at(handle.id).textureDesc;
}

RGBufferHandle RenderGraphBuilder::ReadBuffer(const std::string& name, RGAccess access)
{
    auto localIt = m_LocalBuffers.find(name);
    if (localIt != m_LocalBuffers.end())
    {
        RGBufferHandle handle = localIt->second;
        m_Pass.reads.push_back({ handle.id, access });
        return handle;
    }

    RGBufferHandle handle = m_Graph.GetBufferByName(name);
    if (handle.id != InvalidResourceId)
    {
        m_Pass.reads.push_back({ handle.id, access });
    }

    return handle;
}

RGTextureHandle RenderGraphBuilder::CreateTexture(const std::string& name, const RDGTextureDesc& desc)
{
    // 使用 PassName.ResourceName 作为全局名称
    std::string fullName = m_PassName + "." + name;

    RGTextureHandle handle = m_Graph.CreateTexture(desc, fullName);

    // 缓存到本地映射
    m_LocalTextures[name] = handle;

    return handle;
}

RGBufferHandle RenderGraphBuilder::CreateBuffer(const std::string& name, const RDGBufferDesc& desc)
{
    std::string fullName = m_PassName + "." + name;

    RGBufferHandle handle = m_Graph.CreateBuffer(desc, fullName);

    m_LocalBuffers[name] = handle;

    return handle;
}

RGTextureHandle RenderGraphBuilder::ImportTexture(RHITexture2D* texture, const RDGTextureDesc& desc, const std::string& name)
{
    std::string fullName = m_PassName + "." + name;

    RGTextureHandle handle = m_Graph.ImportTexture(texture, desc, fullName);

    m_LocalTextures[name] = handle;

    return handle;
}

RGBufferHandle RenderGraphBuilder::ImportBuffer(RHIBuffer* buffer, const RDGBufferDesc& desc, const std::string& name)
{
    std::string fullName = m_PassName + "." + name;

    RGBufferHandle handle = m_Graph.ImportBuffer(buffer, desc, fullName);

    m_LocalBuffers[name] = handle;

    return handle;
}

void RenderGraphBuilder::AliasTexture(const std::string& name, RGTextureHandle handle)
{
    std::string fullName = m_PassName + "." + name;
    m_Graph.AliasTexture(fullName, handle);
    m_LocalTextures[name] = handle;
}

void RenderGraphBuilder::SetColorOutput(
    uint32_t slot,
    RGTextureHandle texture,
    RGLoadOp loadOp,
    const std::array<float, 4>& clearColor)
{
    // 检查是否已经绑定了该 slot
    for (const auto& existing : m_Pass.colorAttachments)
    {
        if (existing.slot == slot)
        {
            Error_Core("RenderGraph: pass {0} binds color slot {1} twice", m_PassName, slot);
            return;
        }
    }

    RGColorAttachment attachment;
    attachment.texture = texture;
    attachment.slot = slot;
    attachment.loadOp = loadOp;
    attachment.clearColor = clearColor;

    m_Pass.colorAttachments.push_back(attachment);

    // 自动注册为 Write 依赖
    m_Pass.writes.push_back({ texture.id, RGAccess::RenderTarget });
}

void RenderGraphBuilder::SetDepthOutput(
    RGTextureHandle texture,
    RGLoadOp loadOp,
    float clearDepth,
    bool readOnly)
{
    if (m_Pass.depthAttachment.has_value())
    {
        Error_Core("RenderGraph: pass {} binds a depth attachment twice", m_PassName);
        return;
    }

    RGDepthAttachment attachment;
    attachment.texture = texture;
    attachment.loadOp = loadOp;
    attachment.clearDepth = clearDepth;
    attachment.stencilLoadOp = loadOp;
    attachment.clearStencil = 0;
    attachment.readOnly = readOnly;

    m_Pass.depthAttachment = attachment;

    // 注册依赖
    if (readOnly)
        m_Pass.reads.push_back({ texture.id, RGAccess::DepthRead });
    else
        m_Pass.writes.push_back({ texture.id, RGAccess::DepthWrite });
}

void RenderGraphBuilder::SetStencilOps(RGLoadOp stencilLoadOp, uint32_t clearStencil, RGStoreOp stencilStoreOp)
{
    if (!m_Pass.depthAttachment.has_value())
    {
        Error_Core("RenderGraph: pass {} configures stencil ops before SetDepthOutput", m_PassName);
        return;
    }
    m_Pass.depthAttachment->stencilLoadOp = stencilLoadOp;
    m_Pass.depthAttachment->stencilStoreOp = stencilStoreOp;
    m_Pass.depthAttachment->clearStencil = clearStencil;
}

void RenderGraphBuilder::SetColorResolve(uint32_t slot, RGTextureHandle target)
{
    for (auto& attachment : m_Pass.colorAttachments)
    {
        if (attachment.slot != slot)
            continue;

        attachment.resolveTarget = target;
        m_Pass.writes.push_back({ target.id, RGAccess::RenderTarget });
        return;
    }
    Error_Core("RenderGraph: pass {0} resolves color slot {1} before SetColorOutput", m_PassName, slot);
}

void RenderGraphBuilder::SetDepthResolve(RGTextureHandle target)
{
    if (!m_Pass.depthAttachment.has_value())
    {
        Error_Core("RenderGraph: pass {} resolves depth before SetDepthOutput", m_PassName);
        return;
    }

    m_Pass.depthAttachment->resolveTarget = target;
    m_Pass.writes.push_back({ target.id, RGAccess::DepthWrite });
}

void RenderGraphBuilder::WriteTexture(RGTextureHandle texture, RGAccess access)
{
    if (access == RGAccess::RenderTarget || access == RGAccess::DepthWrite)
    {
        Error_Core("RenderGraph: pass {} must declare render targets via "
                   "SetColorOutput/SetDepthOutput, not WriteTexture", m_PassName);
        return;
    }

    m_Pass.writes.push_back({ texture.id, access });
}

void RenderGraphBuilder::WriteBuffer(RGBufferHandle buffer, RGAccess access)
{
    m_Pass.writes.push_back({ buffer.id, access });
}

void RenderGraphBuilder::SetViewport(uint32_t width, uint32_t height)
{
    m_Pass.viewportWidth = width;
    m_Pass.viewportHeight = height;
}

void RenderGraphBuilder::Export(RGTextureHandle texture)
{
    m_Graph.ExportTexture(texture);
}

void RenderGraphBuilder::Export(RGBufferHandle buffer)
{
    m_Graph.ExportBuffer(buffer);
}

bool RenderGraphBuilder::GetRenderingSignature(RenderingSignature& signature) const
{
    return RenderGraphPipelineHelper::ExtractRenderingSignature(m_Pass, m_Graph, signature);
}

Ref<RHIPipeline> RenderGraphBuilder::CreatePipeline(
    Ref<RHIShader> shader,
    const VertexLayout& vertexLayout,
    const PipelineDesc* baseDesc)
{
    // 使用 helper 从 pass 提取 attachment 配置
    PipelineDesc desc = RenderGraphPipelineHelper::CreatePipelineDescForPass(
        m_Pass,
        m_Graph,
        shader,
        vertexLayout,
        baseDesc
    );

    if (!desc.shader)
    {
        Error_Core("RenderGraph: pass {} has an invalid pipeline rendering signature", m_Pass.name);
        return nullptr;
    }

    return RHIPipeline::Create(desc);
}

// ============================================================================
// RenderGraphContext 实现
// ============================================================================

RHITexture2D* RenderGraphContext::GetTexture(RGTextureHandle handle)
{
    return m_Graph.GetTexture(handle);
}

RHIBuffer* RenderGraphContext::GetBuffer(RGBufferHandle handle)
{
    return m_Graph.GetBuffer(handle);
}

void RenderGraphContext::BindTexture(uint32_t slot, RGTextureHandle handle)
{
    RHITexture2D* texture = GetTexture(handle);
    if (texture)
    {
        m_Cmd.BindTexture2D(slot, texture->GetNativeID());
    }
}
