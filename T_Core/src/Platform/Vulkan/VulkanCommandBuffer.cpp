#include "VulkanCommandBuffer.h"
#include "Debug/Profiler.h"
#include "Platform/Vulkan/VulkanFramebuffer.h"
#include "Platform/Vulkan/VulkanBuffer.h"
#include "Platform/Vulkan/VulkanTexture2D.h"
#include "Platform/Vulkan/VulkanTextureCube.h"
#include "Platform/Vulkan/VulkanPipeline.h"
#include "Platform/Vulkan/VulkanDescriptorSet.h"
#include "Platform/RHI/RHIVulkanContext.h"
#include "Platform/RHI/RHIContext.h"
#include "Debug/Debug.h"

#include <vector>

#ifdef RenderAPI_Vulkan
#endif

namespace
{
    RHIVulkanContext* Context()
    {
        auto& c = RHIContext::Get();
        return c ? dynamic_cast<RHIVulkanContext*>(c.get()) : nullptr;
    }
    VkCommandBuffer Cmd()
    {
        auto* c = Context();
        return c ? c->GetCurrentVkCommandBuffer() : VK_NULL_HANDLE;
    }
    VkAttachmentLoadOp Load(AttachmentLoadOp op)
    {
        return op == AttachmentLoadOp::Clear ? VK_ATTACHMENT_LOAD_OP_CLEAR :
               op == AttachmentLoadOp::DontCare ? VK_ATTACHMENT_LOAD_OP_DONT_CARE :
               VK_ATTACHMENT_LOAD_OP_LOAD;
    }
    VkAttachmentStoreOp Store(AttachmentStoreOp op)
    {
        return op == AttachmentStoreOp::DontCare ? VK_ATTACHMENT_STORE_OP_DONT_CARE :
                                                    VK_ATTACHMENT_STORE_OP_STORE;
    }

    bool HasStencil(Format format)
    {
        return format == Format::D24_UNORM_S8_UINT ||
               format == Format::D32_SFLOAT_S8_UINT;
    }

    void GetLayoutAccess(
        VkImageLayout layout,
        VkPipelineStageFlags& stage,
        VkAccessFlags& access)
    {
        switch (layout)
        {
        case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
            stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            access = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                     VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            break;
        case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
        case VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL:
            stage = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                    VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
            access = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
            if (layout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL)
                access |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            break;
        case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
            stage = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
            access = VK_ACCESS_SHADER_READ_BIT;
            break;
        case VK_IMAGE_LAYOUT_GENERAL:
            stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
            access = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
            break;
        case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
            stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
            access = VK_ACCESS_TRANSFER_READ_BIT;
            break;
        case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
            stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
            access = VK_ACCESS_TRANSFER_WRITE_BIT;
            break;
        case VK_IMAGE_LAYOUT_UNDEFINED:
        default:
            stage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
            access = 0;
            break;
        }
    }

    void TransitionImage(
        VkCommandBuffer command,
        VulkanTexture2D& texture,
        VkImageLayout newLayout)
    {
        const VkImageLayout oldLayout = texture.GetLayout();
        if (oldLayout == newLayout)
            return;

        VkPipelineStageFlags sourceStage = 0;
        VkPipelineStageFlags destinationStage = 0;
        VkAccessFlags sourceAccess = 0;
        VkAccessFlags destinationAccess = 0;
        GetLayoutAccess(oldLayout, sourceStage, sourceAccess);
        GetLayoutAccess(newLayout, destinationStage, destinationAccess);

        VkImageMemoryBarrier barrier{};
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barrier.srcAccessMask = sourceAccess;
        barrier.dstAccessMask = destinationAccess;
        barrier.oldLayout = oldLayout;
        barrier.newLayout = newLayout;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = texture.GetImage();
        barrier.subresourceRange.aspectMask = texture.GetAspectMask();
        barrier.subresourceRange.baseMipLevel = 0;
        barrier.subresourceRange.levelCount = 1;
        barrier.subresourceRange.baseArrayLayer = 0;
        barrier.subresourceRange.layerCount = 1;

        vkCmdPipelineBarrier(
            command,
            sourceStage,
            destinationStage,
            0,
            0,
            nullptr,
            0,
            nullptr,
            1,
            &barrier);
        texture.SetLayout(newLayout);
    }

    void TransitionCubeMap(
        VkCommandBuffer command,
        VulkanTextureCube& cubemap,
        VkImageLayout newLayout)
    {
        const VkImageLayout oldLayout = cubemap.GetLayout();
        if (oldLayout == newLayout)
            return;

        VkPipelineStageFlags sourceStage = 0;
        VkPipelineStageFlags destinationStage = 0;
        VkAccessFlags sourceAccess = 0;
        VkAccessFlags destinationAccess = 0;
        GetLayoutAccess(oldLayout, sourceStage, sourceAccess);
        GetLayoutAccess(newLayout, destinationStage, destinationAccess);

        VkImageMemoryBarrier barrier{};
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barrier.srcAccessMask = sourceAccess;
        barrier.dstAccessMask = destinationAccess;
        barrier.oldLayout = oldLayout;
        barrier.newLayout = newLayout;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = cubemap.GetImage();
        barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        barrier.subresourceRange.baseMipLevel = 0;
        barrier.subresourceRange.levelCount = cubemap.GetMipLevels();
        barrier.subresourceRange.baseArrayLayer = 0;
        barrier.subresourceRange.layerCount = 6;

        vkCmdPipelineBarrier(
            command,
            sourceStage,
            destinationStage,
            0,
            0,
            nullptr,
            0,
            nullptr,
            1,
            &barrier);
        cubemap.SetLayout(newLayout);
    }
}

void VulkanCommandBuffer::Begin() {}
void VulkanCommandBuffer::End() {}
void VulkanCommandBuffer::Submit() {}

void VulkanCommandBuffer::BeginRenderPass(Ref<RHIFramebuffer> fb, const float clear[4])
{
    RenderPassBeginInfo info;
    if (!fb) return;
    info.colorAttachments.resize(fb->GetColorAttachmentCount());
    for (auto& a : info.colorAttachments)
    {
        a.loadOp = AttachmentLoadOp::Clear;
        a.clearValue = { clear[0], clear[1], clear[2], clear[3] };
    }
    info.hasDepth = fb->GetDepthAttachment() != nullptr;
    info.depth.loadOp = AttachmentLoadOp::Clear;
    info.depth.stencilLoadOp = AttachmentLoadOp::Clear;
    BeginRenderPass(fb, info);
}

void VulkanCommandBuffer::BeginRenderPass(Ref<RHIFramebuffer> fb, const RenderPassBeginInfo& info)
{
    VkCommandBuffer command = Cmd();
    if (!fb || command == VK_NULL_HANDLE || m_RenderingActive)
        return;

    if (fb->GetWidth() == 0 || fb->GetHeight() == 0)
    {
        Error_Core("VulkanCommandBuffer: cannot begin rendering with a zero-sized framebuffer");
        return;
    }

    const uint32_t colorAttachmentCount = fb->GetColorAttachmentCount();
    uint32_t sampleCount = 0;
    std::vector<VkRenderingAttachmentInfo> color(colorAttachmentCount);

    for (uint32_t i = 0; i < colorAttachmentCount; ++i)
    {
        auto* texture = dynamic_cast<VulkanTexture2D*>(fb->GetColorAttachment(i));
        if (!texture || texture->GetImageView() == VK_NULL_HANDLE)
        {
            Error_Core("VulkanCommandBuffer: color attachment {} is not a valid Vulkan texture", i);
            return;
        }
        if (texture->GetWidth() != fb->GetWidth() ||
            texture->GetHeight() != fb->GetHeight() ||
            (sampleCount != 0 && texture->GetSampleCount() != sampleCount))
        {
            Error_Core("VulkanCommandBuffer: color attachment {} does not match framebuffer extent/sample count", i);
            return;
        }
        if (sampleCount == 0)
            sampleCount = texture->GetSampleCount();

        const auto* src = i < info.colorAttachments.size()
            ? &info.colorAttachments[i]
            : nullptr;
        TransitionImage(command, *texture, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);

        color[i].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        color[i].imageView = texture->GetImageView();
        color[i].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        color[i].loadOp = src ? Load(src->loadOp) : VK_ATTACHMENT_LOAD_OP_LOAD;
        color[i].storeOp = src ? Store(src->storeOp) : VK_ATTACHMENT_STORE_OP_STORE;
        if (src)
        {
            color[i].clearValue.color = {{
                src->clearValue[0],
                src->clearValue[1],
                src->clearValue[2],
                src->clearValue[3] }};
        }

        if (src && src->resolveTarget)
        {
            auto* resolve = dynamic_cast<VulkanTexture2D*>(src->resolveTarget);
            if (!resolve || resolve->GetImageView() == VK_NULL_HANDLE ||
                texture->GetSampleCount() == 1 || resolve->GetSampleCount() != 1 ||
                resolve->GetWidth() != texture->GetWidth() ||
                resolve->GetHeight() != texture->GetHeight())
            {
                Error_Core("VulkanCommandBuffer: color attachment {} has an invalid resolve target", i);
                return;
            }
            TransitionImage(command, *resolve, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            color[i].resolveMode = VK_RESOLVE_MODE_AVERAGE_BIT;
            color[i].resolveImageView = resolve->GetImageView();
            color[i].resolveImageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        }
    }

    auto* depthTexture = info.hasDepth
        ? dynamic_cast<VulkanTexture2D*>(fb->GetDepthAttachment())
        : nullptr;
    if (info.hasDepth && !depthTexture)
    {
        Error_Core("VulkanCommandBuffer: render pass declares depth but the framebuffer has no Vulkan depth attachment");
        return;
    }

    if (info.hasDepth && info.depth.readOnly &&
        info.depth.loadOp == AttachmentLoadOp::Clear)
    {
        Error_Core("VulkanCommandBuffer: a read-only depth attachment cannot use load-op Clear");
        return;
    }

    VkRenderingAttachmentInfo depth{};
    VkRenderingAttachmentInfo stencil{};
    const bool hasDepth = depthTexture != nullptr;
    const Format depthFormat = fb->GetDepthAttachmentFormat();
    const bool hasStencil = hasDepth && HasStencil(depthFormat);
    if (hasDepth)
    {
        if (depthTexture->GetWidth() != fb->GetWidth() ||
            depthTexture->GetHeight() != fb->GetHeight() ||
            (sampleCount != 0 && depthTexture->GetSampleCount() != sampleCount))
        {
            Error_Core("VulkanCommandBuffer: depth attachment does not match framebuffer extent/sample count");
            return;
        }
        if (sampleCount == 0)
            sampleCount = depthTexture->GetSampleCount();

        const VkImageLayout depthLayout = info.depth.readOnly
            ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
            : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        TransitionImage(command, *depthTexture, depthLayout);

        depth.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        depth.imageView = depthTexture->GetImageView();
        depth.imageLayout = depthLayout;
        depth.loadOp = Load(info.depth.loadOp);
        depth.storeOp = Store(info.depth.storeOp);
        depth.clearValue.depthStencil = {
            info.depth.clearDepth,
            info.depth.clearStencil };

        if (info.depth.resolveTarget)
        {
            auto* resolve = dynamic_cast<VulkanTexture2D*>(info.depth.resolveTarget);
            if (!resolve || resolve->GetImageView() == VK_NULL_HANDLE ||
                depthTexture->GetSampleCount() == 1 || resolve->GetSampleCount() != 1 ||
                resolve->GetWidth() != depthTexture->GetWidth() ||
                resolve->GetHeight() != depthTexture->GetHeight() ||
                resolve->GetFormat() != depthTexture->GetFormat())
            {
                Error_Core("VulkanCommandBuffer: depth attachment has an invalid resolve target");
                return;
            }
            TransitionImage(command, *resolve, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
            // SAMPLE_ZERO is the only depth/stencil resolve mode every device must support,
            // and depth and stencil must use the same mode unless independentResolveNone is set.
            depth.resolveMode = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
            depth.resolveImageView = resolve->GetImageView();
            depth.resolveImageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        }

        if (hasStencil)
        {
            stencil = depth;
            stencil.loadOp = Load(info.depth.stencilLoadOp);
            stencil.storeOp = Store(info.depth.stencilStoreOp);
        }
    }

    VkRenderingInfo rendering{};
    rendering.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    rendering.renderArea.extent = { fb->GetWidth(), fb->GetHeight() };
    rendering.layerCount = 1;
    rendering.colorAttachmentCount = static_cast<uint32_t>(color.size());
    rendering.pColorAttachments = color.empty() ? nullptr : color.data();
    rendering.pDepthAttachment = hasDepth ? &depth : nullptr;
    rendering.pStencilAttachment = hasStencil ? &stencil : nullptr;
    vkCmdBeginRendering(command, &rendering);
    m_RenderingActive = true;
}

void VulkanCommandBuffer::EndRenderPass()
{
    VkCommandBuffer command = Cmd();
    if (m_RenderingActive && command != VK_NULL_HANDLE)
        vkCmdEndRendering(command);
    m_RenderingActive = false;
}

void VulkanCommandBuffer::BindPipeline(Ref<RHIPipeline> pipeline)
{
    m_CurrentPipeline = VK_NULL_HANDLE;
    m_CurrentPipelineLayout = VK_NULL_HANDLE;
    auto* p = pipeline ? dynamic_cast<VulkanPipeline*>(pipeline.get()) : nullptr;
    VkCommandBuffer command = Cmd();
    if (!p || p->GetPipeline() == VK_NULL_HANDLE || command == VK_NULL_HANDLE) return;
    p->Bind();
    m_CurrentPipeline = p->GetPipeline();
    m_CurrentPipelineLayout = p->GetPipelineLayout();
    m_CurrentBindPoint = p->GetBindPoint();
    m_CurrentPushStages = p->GetPushConstantStages();
    m_CurrentTopology = p->GetTopology();
}

void VulkanCommandBuffer::BindVertexBuffer(Ref<RHIBuffer> vb, uint32_t binding)
{
    auto* b = vb ? dynamic_cast<VulkanBuffer*>(vb.get()) : nullptr;
    VkCommandBuffer command = Cmd();
    if (!b || command == VK_NULL_HANDLE) return;
    VkBuffer buffers[] = { b->GetBuffer() };
    VkDeviceSize offsets[] = { 0 };
    vkCmdBindVertexBuffers(command, binding, 1, buffers, offsets);
}

void VulkanCommandBuffer::BindIndexBuffer(Ref<RHIBuffer> ib)
{
    auto* b = ib ? dynamic_cast<VulkanBuffer*>(ib.get()) : nullptr;
    VkCommandBuffer command = Cmd();
    if (!b || command == VK_NULL_HANDLE) return;
    vkCmdBindIndexBuffer(command, b->GetBuffer(), 0, VK_INDEX_TYPE_UINT32);
    m_CurrentIndexBuffer = b->GetBuffer();
}

void VulkanCommandBuffer::BindDescriptorSet(
    Ref<RHIDescriptorSet> set,
    uint32_t slot,
    const uint32_t* dynamicOffsets,
    uint32_t dynamicOffsetCount)
{
    auto* descriptorSet = set
        ? dynamic_cast<VulkanDescriptorSet*>(set.get())
        : nullptr;
    VkCommandBuffer command = Cmd();
    if (!descriptorSet ||
        command == VK_NULL_HANDLE ||
        m_CurrentPipelineLayout == VK_NULL_HANDLE)
    {
        return;
    }

    const VkDescriptorSet nativeSet = descriptorSet->GetDescriptorSet();
    if (nativeSet == VK_NULL_HANDLE)
        return;

    vkCmdBindDescriptorSets(
        command,
        m_CurrentBindPoint,
        m_CurrentPipelineLayout,
        slot,
        1,
        &nativeSet,
        dynamicOffsetCount,
        dynamicOffsets);
}

void VulkanCommandBuffer::PushConstants(const void* data, uint32_t size)
{
    VkCommandBuffer command = Cmd();
    if (!data || size == 0 || command == VK_NULL_HANDLE ||
        m_CurrentPipelineLayout == VK_NULL_HANDLE)
        return;

    vkCmdPushConstants(
        command,
        m_CurrentPipelineLayout,
        m_CurrentPushStages,
        0,
        size,
        data);
}
namespace {
    uint32_t ComputeVkTriangleCount(PrimitiveTopology topology, uint32_t count)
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

void VulkanCommandBuffer::Draw(uint32_t count, uint32_t first)
{
    if (Cmd() && m_CurrentPipeline)
    {
        vkCmdDraw(Cmd(), count, 1, first, 0);
        Engine::Profiler::RecordDraw(count, ComputeVkTriangleCount(m_CurrentTopology, count));
    }
}
void VulkanCommandBuffer::DrawIndexed(uint32_t count, uint32_t first)
{
    if (Cmd() && m_CurrentPipeline && m_CurrentIndexBuffer)
    {
        vkCmdDrawIndexed(Cmd(), count, 1, first, 0, 0);
        Engine::Profiler::RecordDrawIndexed(count, ComputeVkTriangleCount(m_CurrentTopology, count));
    }
}
void VulkanCommandBuffer::DrawFullscreenQuad() { Draw(3, 0); }
void VulkanCommandBuffer::Dispatch(uint32_t x, uint32_t y, uint32_t z)
{
    if (Cmd() && m_CurrentPipeline && m_CurrentBindPoint == VK_PIPELINE_BIND_POINT_COMPUTE)
    {
        vkCmdDispatch(Cmd(), x, y, z);
        Engine::Profiler::RecordDispatch();
    }
}
void VulkanCommandBuffer::DispatchIndirect(Ref<RHIBuffer> indirectBuffer, uint32_t offset)
{
    auto* b = indirectBuffer ? dynamic_cast<VulkanBuffer*>(indirectBuffer.get()) : nullptr;
    if (b && Cmd() && m_CurrentPipeline && m_CurrentBindPoint == VK_PIPELINE_BIND_POINT_COMPUTE)
    {
        vkCmdDispatchIndirect(Cmd(), b->GetBuffer(), static_cast<VkDeviceSize>(offset));
        Engine::Profiler::RecordDispatch();
    }
}

void VulkanCommandBuffer::ResourceBarrier()
{
    ResourceBarrier(BarrierFlags::ShaderImage | BarrierFlags::TextureFetch);
}

// Execution + memory dependency for incoherent writes (compute image/SSBO
// stores) made visible to the following reads. Image *layout* changes are
// tracked per texture (TransitionImage); this only covers memory hazards, so a
// global VkMemoryBarrier is sufficient. Not legal inside dynamic rendering.
void VulkanCommandBuffer::ResourceBarrier(BarrierFlags flags)
{
    VkCommandBuffer command = Cmd();
    if (flags == BarrierFlags::None || command == VK_NULL_HANDLE || m_RenderingActive)
        return;

    VkMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    barrier.dstAccessMask = 0;
    VkPipelineStageFlags dstStages = 0;
    if ((flags & BarrierFlags::ShaderImage) || (flags & BarrierFlags::StorageBuffer))
    {
        barrier.dstAccessMask |= VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        dstStages |= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                     VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    }
    if (flags & BarrierFlags::TextureFetch)
    {
        barrier.dstAccessMask |= VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
        dstStages |= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                     VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
    }
    if (flags & BarrierFlags::Framebuffer)
    {
        barrier.dstAccessMask |= VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        dstStages |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    }
    if (flags & BarrierFlags::HostRead)
    {
        barrier.dstAccessMask |= VK_ACCESS_HOST_READ_BIT;
        dstStages |= VK_PIPELINE_STAGE_HOST_BIT;
    }
    if (flags & BarrierFlags::IndirectCommand)
    {
        barrier.dstAccessMask |= VK_ACCESS_INDIRECT_COMMAND_READ_BIT;
        dstStages |= VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;
    }
    if (dstStages == 0)
        return;

    vkCmdPipelineBarrier(command,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
        dstStages, 0, 1, &barrier, 0, nullptr, 0, nullptr);
}

void VulkanCommandBuffer::SetViewport(const Viewport& vp)
{
    if (!Cmd()) return;
    VkViewport value{ vp.x, vp.y, vp.width, vp.height, vp.minDepth, vp.maxDepth };
    vkCmdSetViewport(Cmd(), 0, 1, &value);
}
void VulkanCommandBuffer::SetScissor(const Scissor& sc)
{
    if (!Cmd()) return;
    VkRect2D value{ { sc.x, sc.y }, { sc.width, sc.height } };
    vkCmdSetScissor(Cmd(), 0, 1, &value);
}
void VulkanCommandBuffer::SetDepthTest(bool) {}
void VulkanCommandBuffer::SetDepthFunc(CompareOp) {}
void VulkanCommandBuffer::SetCullMode(CullMode) {}
void VulkanCommandBuffer::SetPointSize(float) {}
void VulkanCommandBuffer::SetBlendState(bool, BlendFactor, BlendFactor) {}
void VulkanCommandBuffer::CopyTexture(RHITexture2D* src, RHITexture2D* dst)
{
    auto* source = dynamic_cast<VulkanTexture2D*>(src);
    auto* destination = dynamic_cast<VulkanTexture2D*>(dst);
    VkCommandBuffer command = Cmd();
    if (!command || !source || !destination || source == destination)
        return;

    if (source->GetAspectMask() != destination->GetAspectMask() ||
        source->GetFormat() != destination->GetFormat() ||
        source->GetSampleCount() != 1 || destination->GetSampleCount() != 1 ||
        source->GetWidth() != destination->GetWidth() ||
        source->GetHeight() != destination->GetHeight())
    {
        Error_Core("VulkanCommandBuffer: CopyTexture requires matching single-sampled textures");
        return;
    }

    TransitionImage(command, *source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    TransitionImage(command, *destination, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageCopy regions[2]{};
    uint32_t count = 0;
    for (auto aspect : { VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_ASPECT_STENCIL_BIT })
    {
        if ((source->GetAspectMask() & aspect) == 0)
            continue;
        auto& region = regions[count++];
        region.srcSubresource = { static_cast<VkImageAspectFlags>(aspect), 0, 0, 1 };
        region.dstSubresource = region.srcSubresource;
        region.extent = { source->GetWidth(), source->GetHeight(), 1 };
    }
    vkCmdCopyImage(command, source->GetImage(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        destination->GetImage(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, count, regions);
}

void VulkanCommandBuffer::PrepareTextureForSampling(RHITexture2D* texture)
{
    auto* vulkanTexture = dynamic_cast<VulkanTexture2D*>(texture);
    VkCommandBuffer command = Cmd();
    if (!vulkanTexture || command == VK_NULL_HANDLE)
    {
        Error_Core("VulkanCommandBuffer: cannot prepare invalid texture for sampling");
        return;
    }

    TransitionImage(command, *vulkanTexture, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
}
void VulkanCommandBuffer::PrepareTextureForStorage(RHITexture2D* texture)
{
    auto* vulkanTexture = dynamic_cast<VulkanTexture2D*>(texture);
    VkCommandBuffer command = Cmd();
    if (!vulkanTexture || command == VK_NULL_HANDLE || m_RenderingActive)
    {
        Error_Core("VulkanCommandBuffer: cannot prepare invalid texture for storage access");
        return;
    }

    // GENERAL is the only layout valid for STORAGE_IMAGE descriptors. The
    // transition carries the barrier against the previous use (e.g. last
    // frame's sampling by the viewport pass) and preserves contents.
    TransitionImage(command, *vulkanTexture, VK_IMAGE_LAYOUT_GENERAL);
}

void VulkanCommandBuffer::PrepareCubeMapForSampling(RHITextureCube* cubemap)
{
    auto* vulkanCube = dynamic_cast<VulkanTextureCube*>(cubemap);
    VkCommandBuffer command = Cmd();
    if (!vulkanCube || command == VK_NULL_HANDLE || m_RenderingActive)
    {
        Error_Core("VulkanCommandBuffer: cannot prepare invalid cubemap for sampling");
        return;
    }

    TransitionCubeMap(command, *vulkanCube, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
}

void VulkanCommandBuffer::PrepareCubeMapForStorage(RHITextureCube* cubemap)
{
    auto* vulkanCube = dynamic_cast<VulkanTextureCube*>(cubemap);
    VkCommandBuffer command = Cmd();
    if (!vulkanCube || command == VK_NULL_HANDLE || m_RenderingActive)
    {
        Error_Core("VulkanCommandBuffer: cannot prepare invalid cubemap for storage access");
        return;
    }

    TransitionCubeMap(command, *vulkanCube, VK_IMAGE_LAYOUT_GENERAL);
}

void VulkanCommandBuffer::BindTexture2D(uint32_t, uintptr_t) {}
void VulkanCommandBuffer::BindTextureCube(uint32_t, uintptr_t) {}
void VulkanCommandBuffer::BlitDepth(Ref<RHIFramebuffer>, Ref<RHIFramebuffer>) {}

Ref<RHICommandBuffer> RHICommandBuffer::Create()
{
    return CreateRef<VulkanCommandBuffer>();
}
