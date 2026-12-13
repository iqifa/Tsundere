#pragma once

#include "Pipeline/PathTracing/PathTraceScene.h"

class PathTraceBaseColorCache
{
public:
	bool Prepare(RHICommandBuffer& cmd, const PathTraceScene& scene)
	{
		const auto buffer = scene.GetBaseColorBuffer();
		if (m_BakedBuffer == buffer)
			return !!buffer;
		const auto& sources = scene.GetBaseColorSources();
		if (!sources.empty() && !m_Pipeline)
		{
			auto shader = RHIShader::CreateCompute("res/shaders/PathTraceBaseColor.shader");
			if (!shader)
				return false;
			m_Descriptors = RHIDescriptorSet::Create();
			m_Descriptors->BindTexture(0, sources[0].texture, 0);
			m_Descriptors->BindStorageBuffer(1, buffer);
			PipelineDesc desc;
			desc.shader = shader;
			desc.isCompute = true;
			desc.pushConstantSize = sizeof(glm::uvec4);
			desc.descriptorSets = { m_Descriptors };
			m_Pipeline = RHIPipeline::Create(desc);
			if (!m_Pipeline)
				return false;
		}
		for (const auto& source : sources)
		{
			m_Descriptors->Reset();
			m_Descriptors->BindTexture(0, source.texture, 0);
			m_Descriptors->BindStorageBuffer(1, buffer);
			m_Descriptors->Apply(0);
			cmd.BindPipeline(m_Pipeline);
			cmd.BindDescriptorSet(m_Descriptors, 0);
			cmd.PushConstants(&source.layout, sizeof(source.layout));
			cmd.Dispatch((source.layout.y + 7) / 8, (source.layout.z + 7) / 8, 1);
		}
		if (!sources.empty())
			cmd.ResourceBarrier(BarrierFlags::StorageBuffer);
		m_BakedBuffer = buffer;
		return true;
	}

private:
	Ref<RHIBuffer> m_BakedBuffer;
	Ref<RHIPipeline> m_Pipeline;
	Ref<RHIDescriptorSet> m_Descriptors;
};
