#pragma once

// ---------------------------------------------------------------------------
// RHIRayTracingScene — 硬件光追加速结构（BLAS / TLAS）的最小后端抽象
//
// 只服务于“在 compute shader 里用 ray query 求交”这一种用法：没有 RT pipeline、
// 没有 SBT。几何输入是 BVHBuilder 产出的“平铺”数据（BVHBuildSettings::buildTrees
// = false）：三角形按网格原始顺序排列，实例按输入顺序排列，所以
//   TLAS instanceIndex       == BVHSceneData::instances 下标
//   BLAS primitiveIndex      == 网格内三角形下标（全局 = instance.triangleOffset + primitive）
// 着色器的表面重建代码因此与软件 BVH 路径完全共用。
//
// 后端：
//   Vulkan  VK_KHR_acceleration_structure + VK_KHR_ray_query（设备支持时）
//   OpenGL  不支持（IsSupported() == false），PT 使用软件 BVH
// ---------------------------------------------------------------------------

#include "Core/Core.h"
#include "HeadLine.h"
#include <cstdint>
#include <string>
#include <vector>

struct BVHSceneData;
struct BVHBLASHint;
class RHIMesh;
class RHIBuffer;

// The same skinned vertices feed raster, ray-query primitive attributes and BLAS.
// Only dirty poses need dispatch, except when the flat scene buffers are repacked.
struct RHISkinningBatch
{
	struct Job
	{
		uint32_t blasIndex = 0;
		Ref<RHIMesh> source, output;
		Ref<RHIBuffer> palette;
	};
	std::vector<Job> jobs;
	Ref<RHIBuffer> triangles, attribs;
};

struct RHIRayTracingBuildStats
{
	uint32_t blasCount = 0;          // 当前驻留的 BLAS 数
	uint32_t blasBuilt = 0;          // 最近一次 Update 完整构建的 BLAS 数（0 = 只重建了 TLAS）
	uint32_t blasRefitted = 0;       // 最近一次 Update 以 UPDATE 模式 refit 的 BLAS 数
	uint32_t skinnedMeshes = 0;
	uint32_t instanceCount = 0;
	uint32_t triangleCount = 0;
	uint64_t blasBytes = 0;
	uint64_t tlasBytes = 0;
	uint64_t scratchBytes = 0;
	float cpuMilliseconds = 0.0f;    // 记录 + 提交 + 等待完成（含上传）
	float gpuBlasMilliseconds = -1.0f;   // GPU 时间戳；-1 = 不可用
	float gpuTlasMilliseconds = -1.0f;
};

class T_API RHIRayTracingScene
{
public:
	virtual ~RHIRayTracingScene() = default;

	// 增量更新加速结构。blasKeys 与 flatGeometry.blas[] 一一对应（BVHBuilder::GetBLASKeys）：
	//   * 键已在缓存里的 BLAS 原样复用（键不变 = 三角形内容不变）
	//   * 新键才构建 BLAS；不再出现的键释放
	//   * hints（与 blasKeys 一一对应，可为空）：新键标了 refitFrom 且旧 BLAS 允许更新时，
	//     对旧 BLAS 做 refit（UPDATE）并换成新键；dynamic 的网格构建时带 ALLOW_UPDATE
	//   * TLAS 每次调用都按当前实例重建（实例 / 变换变化）
	// materialMasks 按材质索引指定实例可见性位，未提供时默认为 0xff。
	// 阻塞到 GPU 构建完成。返回 false 时保留上一次成功的结果。
	virtual bool Update(const BVHSceneData& flatGeometry, const std::vector<uint64_t>& blasKeys,
		const std::vector<BVHBLASHint>& hints, const std::vector<uint8_t>& materialMasks = {},
		const RHISkinningBatch& skin = {}) = 0;

	// 丢弃全部缓存的 BLAS / TLAS。
	virtual void Clear() = 0;

	virtual bool IsValid() const = 0;
	virtual const RHIRayTracingBuildStats& GetStats() const = 0;

	// 当前后端 + 设备是否能做 ray query。false 时 GetUnsupportedReason() 给出原因。
	static bool IsSupported();
	static std::string GetUnsupportedReason();

	// 不支持时返回 nullptr。
	static Ref<RHIRayTracingScene> Create();
};
