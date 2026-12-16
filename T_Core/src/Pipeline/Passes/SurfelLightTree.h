#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include "Pipeline/PathTracing/PathTraceScene.h"

// GIBS pp. 135-140. Keep the build view in the buffer so camera motion
// does not invalidate the ordering, bounds or cached upload.
namespace SurfelLightTree
{
	enum Kind : uint32_t { Local, Directional, Mixed };
	struct Node
	{
		glm::vec4 loPower;  // min position (or incident direction), luminance-weighted power
		glm::vec4 hiRange;  // max position, maximum finite range (-1 for unbounded)
		glm::uvec4 links;   // left, right, kind, light index (UINT32_MAX for internal nodes)
	};
	static_assert(sizeof(Node) == 48 && offsetof(Node, links) == 32, "Match SurfelLightcuts.glsl");

	inline uint32_t Spread(uint32_t x)
	{
		x = (x | (x << 16)) & 0x030000ffu;
		x = (x | (x <<  8)) & 0x0300f00fu;
		x = (x | (x <<  4)) & 0x030c30c3u;
		return (x | (x << 2)) & 0x09249249u;
	}

	inline Node MakeLeaf(const PathTracing::GPULight& light, uint32_t index, const glm::mat4& frame)
	{
		const int type = int(light.positionType.w + 0.5f);
		const glm::mat3 axes(frame);
		glm::vec3 p = axes * (glm::vec3(light.positionType) - glm::vec3(frame[3]));
		float power = glm::dot(glm::abs(glm::vec3(light.colorIntensity)), glm::vec3(0.2126f, 0.7152f, 0.0722f))
			* glm::max(0.0f, light.colorIntensity.w);
		float radius = 0.0f;
		float range = glm::max(1e-4f, light.params.x);
		if (type == 0)
		{
			const glm::vec3 d = -glm::vec3(light.directionAmbient);
			p = axes * (d / std::sqrt(glm::max(glm::dot(d, d), 1e-16f)));
			range = -1.0f;
		}
		else if (type == 3)
		{
			const float w = glm::max(0.0f, light.params.x), h = glm::max(0.0f, light.params.y);
			const bool disk = int(light.params.z + 0.5f) == 1;
			// Include every possible emitter sample even for oblique rectangles.
			radius = 0.5f * (disk ? w : std::sqrt(w * w + h * h));
			power *= disk ? 3.14159265f * radius * radius : w * h;
			range = -1.0f;
		}
		return {glm::vec4(p - radius, power), glm::vec4(p + radius, range),
			glm::uvec4(0u, 0u, type == 0 ? Directional : Local, index)};
	}

	inline std::vector<Node> Build(const std::vector<PathTracing::GPULight>& lights, const glm::mat4& frame)
	{
		if (lights.empty())
			return {};
		struct Leaf { Node node; uint32_t key; };
		std::vector<Leaf> leaves;
		leaves.reserve(lights.size());
		glm::vec3 lo[2]{glm::vec3(1e30f), glm::vec3(1e30f)}, hi[2]{-lo[0], -lo[1]};
		uint32_t localCount = 0;
		for (uint32_t i = 0; i < lights.size(); ++i)
		{
			const Node n = MakeLeaf(lights[i], i, frame);
			const uint32_t k = n.links.z;
			lo[k] = glm::min(lo[k], glm::vec3(n.loPower));
			hi[k] = glm::max(hi[k], glm::vec3(n.hiRange));
			if (k == Local) ++localCount;
			leaves.push_back({n, 0u});
		}
		for (Leaf& leaf : leaves)
		{
			const Node& n = leaf.node;
			const uint32_t k = n.links.z;
			const glm::vec3 center = 0.5f * (glm::vec3(n.loPower) + glm::vec3(n.hiRange));
			const glm::vec3 uvw = (center - lo[k]) / glm::max(hi[k] - lo[k], glm::vec3(1e-6f));
			const glm::uvec3 p(glm::clamp(uvw, 0.0f, 1.0f) * 1023.0f);
			leaf.key = (k << 30) | Spread(p.x) | (Spread(p.y) << 1) | (Spread(p.z) << 2);
		}
		std::sort(leaves.begin(), leaves.end(), [](const Leaf& a, const Leaf& b) {
			return a.key == b.key ? a.node.links.w < b.node.links.w : a.key < b.key;
		});

		// Disjoint directional and local roots give each its own sample.
		// Median splits keep identical Morton codes balanced.
		std::vector<Node> nodes;
		nodes.reserve(2 * lights.size() - 1);
		auto build = [&](auto&& self, uint32_t begin, uint32_t end) -> uint32_t {
			const uint32_t index = static_cast<uint32_t>(nodes.size());
			nodes.emplace_back();
			if (end - begin == 1)
				nodes[index] = leaves[begin].node;
			else
			{
				const bool mixed = begin < localCount && localCount < end;
				const uint32_t mid = mixed ? localCount : begin + (end - begin) / 2;
				const uint32_t left = self(self, begin, mid);
				const uint32_t right = self(self, mid, end);
				const Node& a = nodes[left];
				const Node& b = nodes[right];
				const float range = a.hiRange.w < 0 || b.hiRange.w < 0 ? -1.0f : glm::max(a.hiRange.w, b.hiRange.w);
				nodes[index] = {glm::vec4(glm::min(glm::vec3(a.loPower), glm::vec3(b.loPower)), a.loPower.w + b.loPower.w),
					glm::vec4(glm::max(glm::vec3(a.hiRange), glm::vec3(b.hiRange)), range),
					glm::uvec4(left, right, mixed ? Mixed : a.links.z, UINT32_MAX)};
			}
			return index;
		};
		build(build, 0u, static_cast<uint32_t>(leaves.size()));
		return nodes;
	}
}
