#include "GLCommandBuffer.h"
#include "GLBuffer.h"
#include "GLFramebuffer.h"
#include "GLPipeline.h"
#include "GLDescriptorSet.h"
#include "GLDebug.h"
#include "Debug/Profiler.h"
#include "Platform/RenderAPIConfig.h"
#include "Platform/RHI/RHIShader.h"
#include "Platform/RHI/RHITexture.h"
#include "GL/glew.h"

void GLCommandBuffer::Begin()
{
    // GL executes immediately — no begin needed
}

void GLCommandBuffer::End()
{
    // No deferred recording
}

void GLCommandBuffer::Submit()
{
    // Commands were already executed
}

void GLCommandBuffer::BeginRenderPass(Ref<RHIFramebuffer> fb, const float clearColor[4])
{
    m_RenderPassFramebuffer = fb;
    m_RenderPassInfo = {};
    if (fb)
    {
        fb->Bind();
    }
    else
    {
        GLCall(glBindFramebuffer(GL_FRAMEBUFFER, 0));
    }
    GLCall(glClearColor(clearColor[0], clearColor[1], clearColor[2], clearColor[3]));

    // Only clear depth if the FBO has a depth attachment (default FB always has depth)
    GLbitfield clearMask = GL_COLOR_BUFFER_BIT;
    if (!fb || fb->GetDepthAttachmentID() != 0)
        clearMask |= GL_DEPTH_BUFFER_BIT;

    GLCall(glClear(clearMask));
}

void GLCommandBuffer::BeginRenderPass(Ref<RHIFramebuffer> fb, const RenderPassBeginInfo& info)
{
    m_RenderPassFramebuffer = fb;
    m_RenderPassInfo = info;
    if (fb)
    {
        fb->Bind();   // also sets the viewport to the FBO size
    }
    else
    {
        GLCall(glBindFramebuffer(GL_FRAMEBUFFER, 0));
    }

    // Per-attachment color clear. glClearBufferfv targets one draw buffer at a
    // time, so each MRT slot can get its own clear value — glClearColor+glClear
    // would force every attachment to the same value.
    const size_t colorCount = !info.colorAttachments.empty()
        ? info.colorAttachments.size()
        : info.colorClears.size();
    for (size_t slot = 0; slot < colorCount; ++slot)
    {
        bool shouldClear = false;
        const std::array<float, 4>* clearValue = nullptr;
        if (!info.colorAttachments.empty())
        {
            const ColorAttachmentBeginInfo& attachment = info.colorAttachments[slot];
            shouldClear = attachment.loadOp == AttachmentLoadOp::Clear;
            clearValue = &attachment.clearValue;
        }
        else
        {
            const ColorClear& clear = info.colorClears[slot];
            shouldClear = clear.enabled;
            clearValue = &clear.value;
        }

        if (!shouldClear)
            continue;

        GLCall(glClearBufferfv(
            GL_COLOR,
            static_cast<GLint>(slot),
            clearValue->data()));
    }

    const bool clearDepth = info.hasDepth
        ? info.depth.loadOp == AttachmentLoadOp::Clear
        : info.clearDepth;
    const float depthClearValue = info.hasDepth
        ? info.depth.clearDepth
        : info.depthClearValue;
    const bool clearStencil = info.hasDepth
        ? info.depth.stencilLoadOp == AttachmentLoadOp::Clear
        : info.clearStencil;
    const uint32_t stencilClearValue = info.hasDepth
        ? info.depth.clearStencil
        : info.stencilClearValue;

    if (clearDepth && clearStencil)
    {
        GLCall(glDepthMask(GL_TRUE));
        GLCall(glStencilMask(0xFF));
        GLCall(glClearBufferfi(GL_DEPTH_STENCIL, 0,
            depthClearValue, static_cast<GLint>(stencilClearValue)));
    }
    else if (clearDepth)
    {
        // Depth writes must be enabled for a depth clear to take effect.
        GLCall(glDepthMask(GL_TRUE));
        GLCall(glClearBufferfv(GL_DEPTH, 0, &depthClearValue));
    }
    else if (clearStencil)
    {
        GLCall(glStencilMask(0xFF));
        const GLint stencil = static_cast<GLint>(stencilClearValue);
        GLCall(glClearBufferiv(GL_STENCIL, 0, &stencil));
    }

    if (info.hasDepth)
        GLCall(glDepthMask(info.depth.readOnly ? GL_FALSE : GL_TRUE));
}

void GLCommandBuffer::EndRenderPass()
{
    // Resolve exported RDG targets without changing cached framebuffer MRT state.
    GLuint resolveFbo = 0;
    GLint previousReadBuffer = GL_NONE;
    const GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST);
    auto prepare = [&]() {
        if (resolveFbo) return;
        m_RenderPassFramebuffer->Bind();
        GLCall(glGetIntegerv(GL_READ_BUFFER, &previousReadBuffer));
        GLCall(glGenFramebuffers(1, &resolveFbo));
        GLCall(glBindFramebuffer(GL_DRAW_FRAMEBUFFER, resolveFbo));
        GLCall(glDisable(GL_SCISSOR_TEST));
    };
    if (m_RenderPassFramebuffer)
    {
        const auto w = m_RenderPassFramebuffer->GetWidth();
        const auto h = m_RenderPassFramebuffer->GetHeight();
        for (size_t slot = 0; slot < m_RenderPassInfo.colorAttachments.size(); ++slot)
        {
            auto* target = m_RenderPassInfo.colorAttachments[slot].resolveTarget;
            if (!target) continue;
            prepare();
            GLCall(glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                GL_TEXTURE_2D, static_cast<GLuint>(target->GetNativeID()), 0));
            GLCall(glDrawBuffer(GL_COLOR_ATTACHMENT0));
            GLCall(glReadBuffer(GL_COLOR_ATTACHMENT0 + static_cast<GLenum>(slot)));
            GLCall(glBlitFramebuffer(0, 0, w, h, 0, 0, target->GetWidth(), target->GetHeight(),
                GL_COLOR_BUFFER_BIT, GL_NEAREST));
        }
        auto* depth = m_RenderPassInfo.hasDepth ? m_RenderPassInfo.depth.resolveTarget : nullptr;
        if (depth)
        {
            prepare();
            GLCall(glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0));
            GLCall(glDrawBuffer(GL_NONE));
            const bool stencil = depth->GetFormat() == Format::D24_UNORM_S8_UINT ||
                depth->GetFormat() == Format::D32_SFLOAT_S8_UINT;
            GLCall(glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER,
                stencil ? GL_DEPTH_STENCIL_ATTACHMENT : GL_DEPTH_ATTACHMENT,
                GL_TEXTURE_2D, static_cast<GLuint>(depth->GetNativeID()), 0));
            GLCall(glBlitFramebuffer(0, 0, w, h, 0, 0, depth->GetWidth(), depth->GetHeight(),
                GL_DEPTH_BUFFER_BIT, GL_NEAREST));
        }
    }
    if (resolveFbo)
    {
        GLCall(glReadBuffer(previousReadBuffer));
        GLCall(glDeleteFramebuffers(1, &resolveFbo));
        if (scissor) { GLCall(glEnable(GL_SCISSOR_TEST)); }
    }
    GLCall(glBindFramebuffer(GL_FRAMEBUFFER, 0));
    m_RenderPassFramebuffer.reset();
    m_RenderPassInfo = {};
}

void GLCommandBuffer::BindPipeline(Ref<RHIPipeline> pipeline)
{
    if (pipeline)
    {
        pipeline->Bind();
        m_CurrentPipeline = std::static_pointer_cast<GLPipeline>(pipeline);
    }
    else
    {
        m_CurrentPipeline.reset();
    }
}

void GLCommandBuffer::BindVertexBuffer(Ref<RHIBuffer> vb, uint32_t binding)
{
    if (!vb || !m_CurrentPipeline)
        return;

    auto* glBuf = static_cast<GLBuffer*>(vb.get());
    if (!glBuf) return;

    // Attribute pointers are VAO state, and glVertexAttribPointer captures the
    // currently-bound GL_ARRAY_BUFFER. Re-bind the pipeline's VAO, bind this VB,
    // then re-specify the attribute layout so the VAO references THIS buffer.
    // (Vulkan binds the buffer directly and this re-spec is unnecessary, so the
    //  VK backend just records vkCmdBindVertexBuffers and ignores the layout.)
    m_CurrentPipeline->BindVertexArray();
    GLCall(glBindBuffer(GL_ARRAY_BUFFER, glBuf->GetGLID()));
    GLPipelineUtil::SetupVertexAttributes(m_CurrentPipeline->GetVertexLayout());

    (void)binding;  // GL core profile has no vertex binding index (pre-4.3 model)
}

void GLCommandBuffer::BindIndexBuffer(Ref<RHIBuffer> ib)
{
    if (!ib || !m_CurrentPipeline)
        return;

    auto* glBuf = static_cast<GLBuffer*>(ib.get());
    if (!glBuf) return;

    // The element-array buffer binding is stored in the VAO, so the pipeline's
    // VAO must be current when it is bound.
    m_CurrentPipeline->BindVertexArray();
    GLCall(glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, glBuf->GetGLID()));
}

void GLCommandBuffer::BindDescriptorSet(Ref<RHIDescriptorSet> set, uint32_t slot,
                                        const uint32_t* dynamicOffsets,
                                        uint32_t dynamicOffsetCount)
{
    if (set)
        set->Apply(slot, dynamicOffsets, dynamicOffsetCount);
}

void GLCommandBuffer::PushConstants(const void* data, uint32_t size)
{
    if (!data || size == 0 || !m_CurrentPipeline)
        return;

    Ref<RHIShader> shader = m_CurrentPipeline->GetShader();
    if (shader)
        shader->ApplyPushConstants(data, size);
}

namespace {
    uint32_t ComputeTriangleCount(PrimitiveTopology topology, uint32_t count)
    {
        switch (topology)
        {
        case PrimitiveTopology::Triangles:
            return count / 3;
        case PrimitiveTopology::TriangleStrip:
            return count >= 3 ? (count - 2) : 0;
        default:
            return 0;
        }
    }
}

void GLCommandBuffer::Draw(uint32_t vertexCount, uint32_t firstVertex)
{
    const PrimitiveTopology topo = m_CurrentPipeline
        ? m_CurrentPipeline->GetTopology()
        : PrimitiveTopology::Triangles;
    unsigned int prim = GLPipelineUtil::ToGLPrimitive(topo);
    GLCall(glDrawArrays(prim, firstVertex, vertexCount));
    Engine::Profiler::RecordDraw(vertexCount, ComputeTriangleCount(topo, vertexCount));
}

void GLCommandBuffer::DrawIndexed(uint32_t indexCount, uint32_t firstIndex)
{
    const PrimitiveTopology topo = m_CurrentPipeline
        ? m_CurrentPipeline->GetTopology()
        : PrimitiveTopology::Triangles;
    unsigned int prim = GLPipelineUtil::ToGLPrimitive(topo);
    GLCall(glDrawElements(prim, indexCount, GL_UNSIGNED_INT,
        reinterpret_cast<void*>(static_cast<uintptr_t>(firstIndex * sizeof(unsigned int)))));
    Engine::Profiler::RecordDrawIndexed(indexCount, ComputeTriangleCount(topo, indexCount));
}

void GLCommandBuffer::DrawFullscreenQuad()
{
    // Draw 3 vertices — vertex shader generates fullscreen triangle from gl_VertexID
    GLCall(glDrawArrays(GL_TRIANGLES, 0, 3));
    Engine::Profiler::RecordDraw(3, 1);
}

void GLCommandBuffer::Dispatch(uint32_t groupsX, uint32_t groupsY, uint32_t groupsZ)
{
    GLCall(glDispatchCompute(groupsX, groupsY, groupsZ));
    Engine::Profiler::RecordDispatch();
}

void GLCommandBuffer::DispatchIndirect(Ref<RHIBuffer> indirectBuffer, uint32_t offset)
{
    if (!indirectBuffer)
        return;
    auto* glBuf = static_cast<GLBuffer*>(indirectBuffer.get());
    if (!glBuf)
        return;
    GLCall(glBindBuffer(GL_DISPATCH_INDIRECT_BUFFER, glBuf->GetGLID()));
    GLCall(glDispatchComputeIndirect(static_cast<GLintptr>(offset)));
    GLCall(glBindBuffer(GL_DISPATCH_INDIRECT_BUFFER, 0));
    Engine::Profiler::RecordDispatch();
}

void GLCommandBuffer::ResourceBarrier()
{
    GLCall(glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT));
}

void GLCommandBuffer::ResourceBarrier(BarrierFlags flags)
{
    if (flags == BarrierFlags::None)
        return;

    GLbitfield bits = 0;
    if (flags & BarrierFlags::ShaderImage)   bits |= GL_SHADER_IMAGE_ACCESS_BARRIER_BIT;
    // RDG also uses TextureFetch for CopySrc. glCopyImageSubData requires the
    // texture-update barrier when its source was last written by imageStore.
    if (flags & BarrierFlags::TextureFetch)  bits |= GL_TEXTURE_FETCH_BARRIER_BIT | GL_TEXTURE_UPDATE_BARRIER_BIT;
    if (flags & BarrierFlags::HostRead)        bits |= GL_BUFFER_UPDATE_BARRIER_BIT;
    if (flags & BarrierFlags::StorageBuffer)   bits |= GL_SHADER_STORAGE_BARRIER_BIT;
    if (flags & BarrierFlags::Framebuffer)     bits |= GL_FRAMEBUFFER_BARRIER_BIT;
    if (flags & BarrierFlags::IndirectCommand) bits |= GL_COMMAND_BARRIER_BIT;

    if (bits)
        GLCall(glMemoryBarrier(bits));
}

void GLCommandBuffer::SetViewport(const Viewport& vp)
{
    GLCall(glViewport(static_cast<GLint>(vp.x), static_cast<GLint>(vp.y),
        static_cast<GLsizei>(vp.width), static_cast<GLsizei>(vp.height)));
}

void GLCommandBuffer::SetScissor(const Scissor& sc)
{
    GLCall(glScissor(sc.x, sc.y, sc.width, sc.height));
}

void GLCommandBuffer::SetDepthTest(bool enable)
{
    // Braces required: GLCall() expands to multiple statements (incl. an ASSERT
    // with its own if), so a brace-less if/else would bind the else to the
    // macro's internal if.
    if (enable)
    {
        GLCall(glEnable(GL_DEPTH_TEST));
    }
    else
    {
        GLCall(glDisable(GL_DEPTH_TEST));
    }
}

void GLCommandBuffer::SetDepthFunc(CompareOp op)
{
    GLCall(glDepthFunc(GLPipelineUtil::ToGLCompareOp(op)));
}

void GLCommandBuffer::SetCullMode(CullMode mode)
{
    if (mode == CullMode::None)
    {
        GLCall(glDisable(GL_CULL_FACE));
    }
    else
    {
        GLCall(glEnable(GL_CULL_FACE));
        GLCall(glCullFace(GLPipelineUtil::ToGLCullFace(mode)));
    }
}

void GLCommandBuffer::SetPointSize(float size)
{
    GLCall(glPointSize(size));
}

void GLCommandBuffer::SetBlendState(bool enable, BlendFactor src, BlendFactor dst)
{
    if (enable)
    {
        GLCall(glEnable(GL_BLEND));
        GLCall(glBlendFunc(GLPipelineUtil::ToGLBlendFactor(src), GLPipelineUtil::ToGLBlendFactor(dst)));
    }
    else
    {
        GLCall(glDisable(GL_BLEND));
    }
}

void GLCommandBuffer::CopyTexture(RHITexture2D* src, RHITexture2D* dst)
{
    if (!src || !dst) return;

    GLCall(glCopyImageSubData(
        static_cast<unsigned int>(src->GetNativeID()), GL_TEXTURE_2D, 0, 0, 0, 0,
        static_cast<unsigned int>(dst->GetNativeID()), GL_TEXTURE_2D, 0, 0, 0, 0,
        static_cast<GLint>(src->GetWidth()),
        static_cast<GLint>(src->GetHeight()), 1));
}

void GLCommandBuffer::BindTexture2D(uint32_t slot, uintptr_t nativeID)
{
    GLCall(glActiveTexture(GL_TEXTURE0 + slot));
    GLCall(glBindTexture(GL_TEXTURE_2D, static_cast<unsigned int>(nativeID)));
}

void GLCommandBuffer::BindTextureCube(uint32_t slot, uintptr_t nativeID)
{
    GLCall(glActiveTexture(GL_TEXTURE0 + slot));
    GLCall(glBindTexture(GL_TEXTURE_CUBE_MAP, static_cast<unsigned int>(nativeID)));
}

void GLCommandBuffer::BlitDepth(Ref<RHIFramebuffer> src, Ref<RHIFramebuffer> dst)
{
    if (!src || !dst) return;

    GLCall(glBindFramebuffer(GL_READ_FRAMEBUFFER,
        static_cast<unsigned int>(src->GetFramebufferID())));
    GLCall(glBindFramebuffer(GL_DRAW_FRAMEBUFFER,
        static_cast<unsigned int>(dst->GetFramebufferID())));
    GLCall(glBlitFramebuffer(
        0, 0, src->GetWidth(), src->GetHeight(),
        0, 0, dst->GetWidth(), dst->GetHeight(),
        GL_DEPTH_BUFFER_BIT, GL_NEAREST));
    GLCall(glBindFramebuffer(GL_FRAMEBUFFER, 0));
}

#ifdef RenderAPI_OpenGL
Ref<RHICommandBuffer> RHICommandBuffer::Create()
{
    return CreateRef<GLCommandBuffer>();
}
#endif
