#pragma once

#include "Pipeline/RenderGraphPass.h"
#include <cstring>

struct OpaqueSceneInputs
{
	const char* colorName;
	const char* depthName;
	RGTextureHandle color;
	RGTextureHandle depth;
	RGTextureHandle velocity;
	Format colorFormat = Format::RGBA8_UNORM;

	Format ColorFormat() const { return colorFormat; }

	bool IsValid() const
	{
		return color.id != InvalidResourceId && depth.id != InvalidResourceId &&
			velocity.id != InvalidResourceId;
	}
};

inline OpaqueSceneInputs ReadOpaqueSceneInputs(RenderGraphBuilder& builder)
{
	// Water and shadow denoising replace color only. Keep the opaque
	// depth/velocity pair, without also adding a read of the original color.
	RGTextureHandle composite;
	const char* compositeName = nullptr;
	for (const char* name : { "Water.SceneColor", "ShadowDenoise.SceneColor" })
	{
		composite = builder.ReadTexture(name);
		if (composite.id != InvalidResourceId)
		{
			compositeName = name;
			break;
		}
	}
	const auto read = [&](const char* color, const char* depth, const char* velocity)
	{
		const auto sceneColor = compositeName ? composite : builder.ReadTexture(color);
		OpaqueSceneInputs inputs{ compositeName ? compositeName : color, depth, sceneColor,
			builder.ReadTexture(depth), builder.ReadTexture(velocity) };
		if (inputs.IsValid())
			inputs.colorFormat = builder.GetTextureDesc(sceneColor).format;
		return inputs;
	};
	const auto mixed = read("ForwardOpaque.SceneColor", "ForwardOpaque.Depth", "ForwardOpaque.Velocity");
	if (mixed.IsValid())
		return mixed;
	const auto deferred = read("DeferredLight.Light", "Gbuffer.Depth", "Gbuffer.Velocity");
	if (deferred.IsValid())
		return deferred;
	return read("Geometry.SceneColor", "Geometry.Depth", "Geometry.Velocity");
}
