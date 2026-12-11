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

	Format ColorFormat() const
	{
		return colorName && (std::strcmp(colorName, "ShadowDenoise.SceneColor") == 0 ||
			std::strcmp(colorName, "ForwardOpaque.SceneColor") == 0 ||
			std::strcmp(colorName, "DeferredLight.Light") == 0)
			? Format::RGBA16F : Format::RGBA8_UNORM;
	}

	bool IsValid() const
	{
		return color.id != InvalidResourceId && depth.id != InvalidResourceId &&
			velocity.id != InvalidResourceId;
	}
};

inline OpaqueSceneInputs ReadOpaqueSceneInputs(RenderGraphBuilder& builder)
{
	const auto read = [&](const char* color, const char* depth, const char* velocity)
	{
		return OpaqueSceneInputs{ color, depth, builder.ReadTexture(color),
			builder.ReadTexture(depth), builder.ReadTexture(velocity) };
	};
	const auto filtered = builder.ReadTexture("ShadowDenoise.SceneColor");
	if (filtered.id != InvalidResourceId)
	{
		const bool mixed = builder.ReadTexture("ForwardOpaque.Depth").id != InvalidResourceId;
		const char* depth = mixed ? "ForwardOpaque.Depth" : "Geometry.Depth";
		return { "ShadowDenoise.SceneColor", depth, filtered, builder.ReadTexture(depth),
			builder.ReadTexture(mixed ? "ForwardOpaque.Velocity" : "Geometry.Velocity") };
	}
	const auto mixed = read("ForwardOpaque.SceneColor", "ForwardOpaque.Depth", "ForwardOpaque.Velocity");
	if (mixed.IsValid())
		return mixed;
	const auto deferred = read("DeferredLight.Light", "Gbuffer.Depth", "Gbuffer.Velocity");
	if (deferred.IsValid())
		return deferred;
	return read("Geometry.SceneColor", "Geometry.Depth", "Geometry.Velocity");
}
