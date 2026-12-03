#pragma once
#include <cstdint>
#include <string>
#include <array>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include<Platform/RenderAPI.h>
#include<Platform/RHI/RHIGpuTimer.h>
#include<Debug/Debug.h>
using ResourceId = uint32_t;
using PassId = uint32_t;
constexpr ResourceId InvalidResourceId = UINT32_MAX;
constexpr PassId InvalidPassId = UINT32_MAX;

class T_API RenderGraph;
class T_API RenderGraphBuilder;
class T_API RenderGraphContext;
class T_API RenderGraphPass;
struct RGPass;

namespace RenderGraphPipelineHelper
{
    bool ExtractRenderingSignature(
        const RGPass&,
        const RenderGraph&,
        RenderingSignature&);
}

// Handles carry the generation of the graph that produced them. Reset() bumps
// the generation, so a handle held across a rebuild fails validation instead of
// silently resolving to whatever resource now occupies that index.
struct T_API RGTextureHandle
{
	ResourceId id = InvalidResourceId;
	uint32_t generation = 0;
};

struct T_API RGBufferHandle
{
	ResourceId id = InvalidResourceId;
	uint32_t generation = 0;
};

struct T_API RDGTextureDesc {
	uint32_t width = 0;
	uint32_t height = 0;
	uint32_t mipLevel = 1;
	uint32_t arrayLayers = 1;
	uint32_t sampleCount = 1;
	Format format = Format::RGBA8_UNORM;
	TextureUsage usage = TextureUsage::ColorAttachment;

	// Sampler state — needed because graph-created textures are sampled directly.
	// A shadow map, for example, requires ClampToBorder + white border so that
	// lookups outside the light frustum return "not in shadow".
	FilterMode minFilter = FilterMode::Linear;
	FilterMode magFilter = FilterMode::Linear;
	WrapMode wrapS = WrapMode::ClampToEdge;
	WrapMode wrapT = WrapMode::ClampToEdge;
	std::array<float, 4> borderColor = { 1.0f, 1.0f, 1.0f, 1.0f };
};

struct T_API RDGBufferDesc
{
	uint32_t size = 0;
	BufferUsage usage = BufferUsage::Storage;
};

// One cached framebuffer object, keyed by the attachment handles requested.
// The key is what the caller asked for, not what resolved successfully — a
// partial key would never match again and would leak an FBO every frame.
struct T_API RDGFrameBuffer {
	Ref<RHIFramebuffer> framebuffer;
	std::vector<ResourceId> colors;
	ResourceId depth = InvalidResourceId;
	uint32_t width = 0;
	uint32_t height = 0;
};

#pragma region RDGResource
enum class T_API RGResourceType
{
	Texture,
	Buffer
};

struct T_API RGResource
{
	std::string name;
	RGResourceType type;

	RDGTextureDesc textureDesc;
	RDGBufferDesc bufferDesc;

	bool imported = false;
	bool exported = false;

	RHITexture2D* importedTexture = nullptr;
	RHIBuffer* importedBuffer = nullptr;

	Ref<RHITexture2D>physicalTexture = nullptr;
	Ref<RHIBuffer>physicalBuffer = nullptr;

	// Execution-order positions of first/last use, filled in by Compile() after
	// the topological sort. Declaration order is not execution order, so these
	// are only meaningful once executionOrder_ exists.
	int firstPass = -1;
	int lastPass = -1;
};

enum class T_API RGAccess
{
	ReadSRV,
	WriteUAV,
	RenderTarget,
	DepthRead,
	DepthWrite,
	CopySrc,
	CopyDst,
	Present
};

struct T_API RGResourceAccess
{
	ResourceId resource;
	RGAccess access;
};

struct T_API ResourceDependencyState
{
	PassId lastWriter = InvalidPassId;
	std::vector<PassId> readers;

	// How the last writer wrote. Needed to decide whether a following read
	// requires a barrier at all: a render-target write is already ordered by
	// the GL pipeline, an image/SSBO write is not.
	RGAccess lastWriterAccess = RGAccess::RenderTarget;
};

// Why an edge exists. Debug-only record: edges_ stays the deduplicated
// adjacency used for sorting, this keeps one entry per (resource, hazard) so
// tooling can show every resource that forces an ordering.
enum class T_API RGHazard
{
	RAW,    // read after write
	WAR,    // write after read
	WAW     // write after write
};

struct T_API RGEdgeInfo
{
	PassId from = InvalidPassId;
	PassId to = InvalidPassId;
	ResourceId resource = InvalidResourceId;
	RGHazard hazard = RGHazard::RAW;
};
#pragma endregion

#pragma region Pass

enum class T_API RGLoadOp
{
	Load,       // preserve existing contents
	Clear,      // clear to the attachment's clear value
	DontCare
};

enum class T_API RGStoreOp
{
	Store,
	DontCare
};

struct T_API RGColorAttachment
{
	RGTextureHandle texture;

	uint32_t slot = 0;

	RGLoadOp loadOp = RGLoadOp::Clear;
	RGStoreOp storeOp = RGStoreOp::Store;

	std::array<float, 4> clearColor = { 0.0f, 0.0f, 0.0f, 1.0f };

	// Optional single-sample texture the MSAA attachment resolves into at pass end.
	RGTextureHandle resolveTarget;
};

struct T_API RGDepthAttachment
{
	RGTextureHandle texture;

	RGLoadOp loadOp = RGLoadOp::Clear;
	RGStoreOp storeOp = RGStoreOp::Store;

	float clearDepth = 1.0f;

	RGLoadOp stencilLoadOp = RGLoadOp::Clear;
	RGStoreOp stencilStoreOp = RGStoreOp::Store;
	uint32_t clearStencil = 0;

	// A depth attachment the pass only tests against, never writes.
	bool readOnly = false;

	RGTextureHandle resolveTarget;
};

struct RGTextureCopyInfo
{
	RGTextureHandle source;
	RGTextureHandle destination;
	bool afterRender = false;
};

struct T_API RGPass
{
	std::string name;
	std::string group;   // Hierarchical scope path, e.g. "PostProcess/Bloom"
	Ref<RenderGraphPass> instance;

	std::vector<RGResourceAccess> reads;
	std::vector<RGResourceAccess> writes;
	std::vector<RGTextureCopyInfo> textureCopies;

	// Render-target description. Empty colorAttachments + no depthAttachment
	// means this is a compute/copy pass and the graph binds no framebuffer.
	std::vector<RGColorAttachment> colorAttachments;
	std::optional<RGDepthAttachment> depthAttachment;

	// 0 = derive from the first attachment's texture dimensions.
	uint32_t viewportWidth = 0;
	uint32_t viewportHeight = 0;

	// Derived by Compile(), issued by Execute() immediately before this pass
	// runs. Covers only cross-pass hazards the graph can see from declared
	// reads/writes; a hazard entirely inside one pass's body (a compute
	// dispatch feeding a draw in the same pass) is invisible here and must
	// still be handled by that pass.
	BarrierFlags barriers = BarrierFlags::None;

	bool culled = false;
	bool setupComplete = false;

	// Lazily created per-pass GPU timestamp query timer for profiling.
	Ref<RHIGpuTimer> gpuTimer;
};

#pragma endregion

class T_API RenderGraph
{
	friend class RenderGraphBuilder;
	friend class RenderGraphContext;
	friend bool RenderGraphPipelineHelper::ExtractRenderingSignature(
		const RGPass&,
		const RenderGraph&,
		RenderingSignature&);

public:
	~RenderGraph();
	RGTextureHandle CreateTexture(
		const RDGTextureDesc& desc,
		std::string_view name);

	RGTextureHandle ImportTexture(
		RHITexture2D* texture,
		const RDGTextureDesc& desc,
		std::string_view name);

	void AliasTexture(std::string_view name, RGTextureHandle handle);
	void ExportTexture(RGTextureHandle handle);

	RGBufferHandle CreateBuffer(
		const RDGBufferDesc& desc,
		std::string_view name);

	RGBufferHandle ImportBuffer(
		RHIBuffer* buffer,
		const RDGBufferDesc& desc,
		std::string_view name);

	void ExportBuffer(RGBufferHandle handle);

	// 注册一个 RenderGraphPass 实例。Pass 的 Setup() 会在 Compile() 时调用，
	// Execute() 会在 Execute() 时调用。group 为空时使用当前 Scope 路径。
	void AddPass(Ref<RenderGraphPass> pass, std::string_view group = {});

	// 嵌套分组作用域（用于可视化折叠与归类，不影响实际执行）。
	void PushScope(std::string_view name, bool collapsedByDefault = false);
	void PopScope();
	bool IsScopeCollapsedByDefault(const std::string& scopePath) const;

	struct T_API Scope
	{
		RenderGraph& graph;
		Scope(RenderGraph& g, std::string_view name, bool collapsedByDefault = false)
			: graph(g)
		{
			graph.PushScope(name, collapsedByDefault);
		}
		~Scope() { graph.PopScope(); }
		Scope(const Scope&) = delete;
		Scope& operator=(const Scope&) = delete;
	};

	void Compile();
	void Execute(RHIContext& context);


	void BuildExecutionOrder();

	void AddEdge(PassId from, PassId to);
	void Reset();

	// Reads a resource the graph has finished producing. Only valid for handles
	// passed to ExportTexture/ExportBuffer: an ordinary transient resource has
	// no guaranteed contents once execution ends, and may later be aliased onto
	// another resource's memory.
	RHITexture2D* GetExportedTexture(RGTextureHandle handle);
	RHIBuffer* GetExportedBuffer(RGBufferHandle handle);

	// 按名字查找已注册的纹理/缓冲资源。如果不存在，返回 invalid handle。
	RGTextureHandle GetTextureByName(const std::string& name);
	RGBufferHandle GetBufferByName(const std::string& name);

	// 按名字导出资源（用于 ImGui 显示等）
	RHITexture2D* GetExportedTextureByName(const std::string& name);
	RHIBuffer* GetExportedBufferByName(const std::string& name);

	// Current handle generation. Callers holding handles across a Reset() can
	// compare against this to know they need to rebuild.
	uint32_t GetGeneration() const { return generation_; }

	// Read-only views of the compiled graph, for editor tooling. Valid until
	// the next Reset()/Compile(); do not hold the references across frames.
	const std::vector<RGPass>& GetPasses() const { return passes_; }
	const std::vector<RGResource>& GetResources() const { return resources_; }
	const std::vector<PassId>& GetExecutionOrder() const { return executionOrder_; }
	const std::vector<RGEdgeInfo>& GetEdgeInfos() const { return edgeInfos_; }

	// Bumped by every Compile(), so viewers can tell a recompile of the same
	// generation (Compile() without Reset()) from an unchanged graph.
	uint32_t GetCompileSerial() const { return compileSerial_; }

private:
	std::vector<RGResource> resources_;
	std::vector<RGPass> passes_;
	std::vector<RDGFrameBuffer> framebuffers_;

	std::vector<std::vector<PassId>> edges_;
	std::vector<PassId> executionOrder_;
	std::vector<RGEdgeInfo> edgeInfos_;

	uint32_t generation_ = 1;
	uint32_t compileSerial_ = 0;

	// 资源名称 -> Handle 的映射，用于按名字查找资源
	std::unordered_map<std::string, RGTextureHandle> namedTextures_;
	std::unordered_map<std::string, RGBufferHandle> namedBuffers_;

	// 当前分组作用域栈与默认折叠集合
	std::vector<std::string> scopeStack_;
	std::unordered_set<std::string> collapsedScopes_;

	std::string CurrentScopePath() const;

	void AllocateTransientResources();

	// Appends to edgeInfos_; called next to each AddEdge() in Compile().
	void RecordEdge(PassId from, PassId to, ResourceId resource, RGHazard hazard);

	// Fills in firstPass/lastPass using positions in executionOrder_.
	void ComputeResourceLifetimes();

	// Binds the pass's attachments and drives the render pass around its Execute().
	void ExecutePass(RGPass& pass, RHICommandBuffer& commandBuffer);

	RHITexture2D* GetTexture(RGTextureHandle handle);
	RHIBuffer* GetBuffer(RGBufferHandle handle);

	// Resolves (and caches) a framebuffer over graph-owned textures.
	Ref<RHIFramebuffer> GetFramebuffer(
		const std::vector<RGTextureHandle>& colors,
		RGTextureHandle depth = {});
};
