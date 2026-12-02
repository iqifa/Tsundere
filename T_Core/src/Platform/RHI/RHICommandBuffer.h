#pragma once

#include "RHITypes.h"
#include "Core/Core.h"
#include "HeadLine.h"

#include <array>
#include <vector>

class RHIBuffer;
class RHITexture2D;
class RHITextureCube;
class RHIStorageImage;
class RHIFramebuffer;
class RHIShader;
class RHIPipeline;
class RHIDescriptorSet;

struct ColorClear
{
    bool enabled = false;
    std::array<float, 4> value = { 0.0f, 0.0f, 0.0f, 1.0f };
};

enum class AttachmentLoadOp : uint8_t
{
    Load,
    Clear,
    DontCare
};

enum class AttachmentStoreOp : uint8_t
{
    Store,
    DontCare
};

struct ColorAttachmentBeginInfo
{
    AttachmentLoadOp loadOp = AttachmentLoadOp::Load;
    AttachmentStoreOp storeOp = AttachmentStoreOp::Store;
    std::array<float, 4> clearValue = { 0.0f, 0.0f, 0.0f, 1.0f };
    // Single-sample target the multisampled attachment is averaged into at pass end.
    RHITexture2D* resolveTarget = nullptr;
};

struct DepthAttachmentBeginInfo
{
    AttachmentLoadOp loadOp = AttachmentLoadOp::Load;
    AttachmentStoreOp storeOp = AttachmentStoreOp::Store;
    float clearDepth = 1.0f;
    AttachmentLoadOp stencilLoadOp = AttachmentLoadOp::Load;
    AttachmentStoreOp stencilStoreOp = AttachmentStoreOp::Store;
    uint32_t clearStencil = 0;
    bool readOnly = false;
    // Depth has no meaningful average, so this resolves sample 0.
    RHITexture2D* resolveTarget = nullptr;
};

struct RenderPassBeginInfo
{
    std::vector<ColorAttachmentBeginInfo> colorAttachments;
    bool hasDepth = false;
    DepthAttachmentBeginInfo depth;

    // Legacy fields retained for source compatibility.
    std::vector<ColorClear> colorClears;
    bool clearDepth = false;
    float depthClearValue = 1.0f;
    bool clearStencil = false;
    uint32_t stencilClearValue = 0;
};

class T_API RHICommandBuffer
{
public:
    virtual ~RHICommandBuffer() = default;
    virtual void Begin() = 0;
    virtual void End() = 0;
    virtual void Submit() = 0;
    virtual void BeginRenderPass(Ref<RHIFramebuffer> fb, const float clearColor[4]) = 0;
    virtual void BeginRenderPass(Ref<RHIFramebuffer> fb, const RenderPassBeginInfo& info) = 0;
    virtual void EndRenderPass() = 0;
    virtual void BindPipeline(Ref<RHIPipeline> pipeline) = 0;
    virtual void BindVertexBuffer(Ref<RHIBuffer> vb, uint32_t binding = 0) = 0;
    virtual void BindIndexBuffer(Ref<RHIBuffer> ib) = 0;
    virtual void BindDescriptorSet(Ref<RHIDescriptorSet> set, uint32_t slot = 0,
                                   const uint32_t* dynamicOffsets = nullptr,
                                   uint32_t dynamicOffsetCount = 0) = 0;
    // Raw push-constant bytes, starting at offset 0. The bound pipeline's range
    // must be at least `size` bytes. Layout is the shader block's SPIR-V
    // layout: OpenGL splits the blob onto reflected members, Vulkan copies it.
    virtual void PushConstants(const void* data, uint32_t size) = 0;
    virtual void Draw(uint32_t vertexCount, uint32_t firstVertex = 0) = 0;
    virtual void DrawIndexed(uint32_t indexCount, uint32_t firstIndex = 0) = 0;
    virtual void DrawFullscreenQuad() = 0;
    virtual void Dispatch(uint32_t groupsX, uint32_t groupsY = 1, uint32_t groupsZ = 1) = 0;
    virtual void DispatchIndirect(Ref<RHIBuffer> indirectBuffer, uint32_t offset = 0) = 0;
    virtual void ResourceBarrier() = 0;
    virtual void ResourceBarrier(BarrierFlags flags) = 0;
    virtual void SetViewport(const Viewport& vp) = 0;
    virtual void SetScissor(const Scissor& sc) = 0;
    virtual void SetDepthTest(bool enable) = 0;
    virtual void SetDepthFunc(CompareOp op) = 0;
    virtual void SetCullMode(CullMode mode) = 0;
    virtual void SetPointSize(float size) = 0;
    virtual void SetBlendState(bool enable, BlendFactor src = BlendFactor::One, BlendFactor dst = BlendFactor::Zero) = 0;
    virtual void CopyTexture(RHITexture2D* src, RHITexture2D* dst) = 0;
    virtual void PrepareTextureForSampling(RHITexture2D* texture) { (void)texture; }
    // Compute 写入（imageStore）之前调用。Vulkan 转到 GENERAL 布局；OpenGL 无需处理。
    // RDG 对声明为 WriteUAV 的纹理自动调用。
    virtual void PrepareTextureForStorage(RHITexture2D* texture) { (void)texture; }
    virtual void PrepareCubeMapForSampling(RHITextureCube* cubemap) { (void)cubemap; }
    virtual void PrepareCubeMapForStorage(RHITextureCube* cubemap) { (void)cubemap; }
    virtual void BindTexture2D(uint32_t slot, uintptr_t nativeID) = 0;
    virtual void BindTextureCube(uint32_t slot, uintptr_t nativeID) = 0;
    virtual void BlitDepth(Ref<RHIFramebuffer> src, Ref<RHIFramebuffer> dst) = 0;
    static Ref<RHICommandBuffer> Create();
};
