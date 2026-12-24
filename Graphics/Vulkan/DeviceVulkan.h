#pragma once

#include "Core/fixed_vector.h"
#include "Graphics/Core/GraphicsCore.h"
#include "Graphics/Core/Types.h"
#include "Graphics/Vulkan/AccelerationStructureVulkan.h"
#include "Graphics/Vulkan/DeviceVulkanFunctions.h"
#include "Graphics/Vulkan/FenceVulkan.h"
#include "Graphics/Vulkan/PipelineDescriptorSetLayoutVulkan.h"
#include "Graphics/Vulkan/TypeConversions.h"
#include "Graphics/Vulkan/DescriptorCache.h"
#include "Lib/VulkanMemoryAllocator/include/vk_mem_alloc.h"
#include "Profiling/Profiling.h"
#include <Core/Assert.h>
#include <Core/SmartPointer.h>

#include <Graphics/Vulkan/SwapchainVulkan.h>
#include <Graphics/Vulkan/CommandBufferVulkan.h>
#include <Graphics/Vulkan/BufferVulkan.h>
#include <Graphics/Vulkan/TextureVulkan.h>
#include <Core/Types.h>

#include <ShaderBytecode/ShaderBytecode.h>

#include <vulkan/vulkan.h>
#include <vector>
#include <deque>
#include <unordered_map>
#include <unordered_set>
#include <atomic>
#include <cassert>
#include <memory>

#include <Common/Image/Image.h>

// disable to make RenderDoc captures
#define ENABLE_RAY_TRACING 1

constexpr int MaxFramesInFlight = 3;

namespace Columbus
{

	class DeviceVulkan;
	class GPUResources;
	class BLASSystem;
	class StreamingSystem;
	class ShaderCache;
	struct ShaderHotReload;
	class ComputePipelineVulkan;
	class GraphicsPipelineVulkan;
	class RayTracingPipelineVulkan;
	struct ProfileMarkerGPU;
	struct ProfileMarkerScopedGPU;

	class GPUProfilerVulkan
	{
	public:
		static constexpr int TimestampQueryCount = 8192;
		QueryPool* Pools[MaxFramesInFlight];

		DeviceVulkan* Device = nullptr;

		std::atomic<int> CurrentTimestampQuery[MaxFramesInFlight]{0};
		std::atomic<int> CurrentMeasurement[MaxFramesInFlight]{0};
		int CurrentFrame = 0;

		bool WasReset = false; // profiler must be reset only once per frame

		struct Measurement
		{
			ProfileCounterGPU* Counter;
			int StartTimestampId;
			int EndTimestampId;
		};

		Measurement Measurements[MaxFramesInFlight][TimestampQueryCount];

	public:
		void Init();
		void Shutdown();

		void BeginFrame();
		void EndFrame();

		struct CounterTiming
		{
			ProfileCounterGPU* Counter;
			double Milliseconds;
		};
		// Read a completed frame slot without changing counters; caller must wait for its GPU work.
		std::vector<CounterTiming> ReadFrameTimings(int FrameIndex) const;

		void Reset(CommandBufferVulkan* CommandBuffer);
		void BeginProfileCounter(ProfileMarkerGPU& Scoped, CommandBufferVulkan* CommandBuffer);
		void EndProfileConter(ProfileMarkerGPU& Scoped, CommandBufferVulkan* CommandBuffer);
	};

	struct ProfileMarkerGPU
	{
		int Id; // measurement id
		ProfileCounterGPU* Counter;

		ProfileMarkerGPU(ProfileCounterGPU* Counter) : Counter(Counter) {}
	};

	struct ProfileMarkerScopedGPU : public ProfileMarkerGPU
	{
		GPUProfilerVulkan* Profiler;
		CommandBufferVulkan* CommandBuffer;

		ProfileMarkerScopedGPU(ProfileCounterGPU* Counter, GPUProfilerVulkan* Profiler, CommandBufferVulkan* CommandBuffer);
		~ProfileMarkerScopedGPU();
	};

	#define PROFILE_GPU(counter, profiler, commandbuffer) Columbus::ProfileMarkerScopedGPU COLUMBUS_UNIQUE_NAME(MarkerGPU)(&counter, profiler, commandbuffer);

	template <typename T>
	struct ResourceDeferredDestroyVulkan
	{
		T Resource;
		int FramesLasted = 0;
	};

	struct CBufferPoolVulkan
	{
		struct FrameCBuffer
		{
			Buffer* Buf = nullptr;
			u32 Size = 0;
			bool Used = false;
		};

		std::vector<FrameCBuffer> Pool[MaxFramesInFlight];
		int CurrentFrame = 0;

	public:
		void BeginFrame();
	};

	// design idea:
	// Everything that goes from the CPU to the GPU's own memory goes through here, and BLAS builds
	// with it: DeviceVulkan::Uploads. Frame data, loaded meshes and textures, streamed mips.
	//
	// Data is copied to staging memory at once, so the caller's can go, and the GPU's part is
	// recorded into the open batch. The batch is submitted when it has a chunk's worth of data or
	// when something else is submitted, whichever is first; nothing waits for it.
	//
	// The rules:
	// - Whatever is submitted after an upload sees it: DeviceVulkan::Submit submits the open batch
	//   first. Frames submitted before it are done reading before it writes.
	// - Uploads to one buffer happen in order. BLASes are built at the end of their batch, after
	//   its copies, many at a time from shared scratch memory.
	// - Destroying a resource a batch still works on waits for that batch (WaitFor, called by the
	//   device's Destroy functions), so a caller may destroy what it has just uploaded.
	//
	// Staging memory comes in chunks, used again once the batches that read them are done. Two are
	// kept, enough for frame data; loading adds more, up to a limit, and they go when idle.
	//
	// Users decide what to upload and how much per frame: StreamingSystem and BLASSystem have budgets.
	// Main thread only.
	class HUploadQueue
	{
	public:
		struct HStaging
		{
			Buffer* Memory  = nullptr;
			u64     Offset  = 0;
			u64     Address = 0; // device address, readable by BLAS builds
			u8*     Mapped  = nullptr;
		};

		void  UploadBuffer(Buffer* Dst, u64 DstOffset, const void* Data, u64 Size);
		void* MapBuffer(Buffer* Dst, u64 DstOffset, u64 Size); // the same, to be written before any other call that uploads or submits

		// For other uploads: staging memory for the open batch (any alignment, not just powers of
		// two), then record what reads it into GetCommandBuffer. In this order: Stage can submit.
		HStaging             Stage(u64 Size, u64 Alignment);
		CommandBufferVulkan* GetCommandBuffer();
		// A Vulkan object the open batch works on: see WaitFor
		template <typename Handle> void Use(Handle Object) { Open().Objects.insert((u64)Object); }

		// Builds it at the end of the open batch, where its inputs must be uploaded or staged by then.
		// The info's geometry pointer and scratch memory are filled in by the queue. Built with
		// ALLOW_COMPACTION, the structure's _CompactedSize is set once the GPU has built it.
		void BuildBLAS(AccelerationStructureVulkan* Structure, const VkAccelerationStructureBuildGeometryInfoKHR& Info, const VkAccelerationStructureGeometryKHR& Geometry, u32 Primitives, u64 ScratchSize);

		void Flush();    // submits the open batch
		void WaitIdle(); // and waits for all of them
		u64  GetOpenBatch() { return Open().Id; }
		void Wait(u64 Batch);
		// Until no batch works on the object
		template <typename Handle> void WaitFor(Handle Object) { WaitForObject((u64)Object); }

	private:
		friend class DeviceVulkan;

		static constexpr u64 ChunkSize  = 16ull << 20; // a larger upload gets a chunk of its size
		static constexpr u64 MaxStaging = 64ull << 20; // then loading waits for the GPU
		static constexpr u64 MinScratch = 16ull << 20;
		static constexpr int KeptChunks = 2;
		static constexpr u64 IdleFrames = 120; // until memory a burst needed is freed

		struct HChunk
		{
			Buffer* Staging   = nullptr;
			u8*     Mapped    = nullptr;
			u64     Address   = 0;
			u64     Size      = 0;
			u64     Used      = 0;
			u64     LastBatch = 0; // that reads it
			u64     LastFrame = 0;
		};

		struct HBuild
		{
			AccelerationStructureVulkan* Structure;
			VkAccelerationStructureBuildGeometryInfoKHR Info;
			VkAccelerationStructureGeometryKHR          Geometry;
			u32 Primitives;
			u64 ScratchSize;
		};

		struct HBatch
		{
			u64                     Id = 0;
			CommandBufferVulkan*    CommandBuffer = nullptr;
			SPtr<FenceVulkan>       Fence;
			u64                     Staged = 0;
			std::unordered_set<u64> Objects;
			std::unordered_map<VkBuffer, std::pair<u64, u64>> Written; // from first to last byte
			std::vector<HBuild>     Builds;
			std::vector<AccelerationStructureVulkan*> Compactable; // a query each
			VkQueryPool             Queries       = VK_NULL_HANDLE;
			u32                     QueryCapacity = 0;
		};

		static u64 AlignUp(u64 Value, u64 Alignment) { return (Value + Alignment - 1) / Alignment * Alignment; }

		void    Init(DeviceVulkan* InDevice);
		void    Shutdown();
		void    BeginFrame();
		HBatch& Open();
		void    Poll();
		void    Reclaim();
		void    WaitForObject(u64 Object);
		HChunk& CreateChunk(u64 Size);
		void    DestroyChunk(size_t Index);
		HChunk& FindChunk(u64 Size, u64 Alignment);
		void    Barrier(VkPipelineStageFlags SrcStages, VkAccessFlags SrcAccess, VkPipelineStageFlags DstStages, VkAccessFlags DstAccess);
		void    RecordBuilds(HBatch& Batch);

		DeviceVulkan* Device = nullptr;

		// batches are numbered from 1 in the order they are submitted
		std::unique_ptr<HBatch>              Current; // the open one
		std::deque<std::unique_ptr<HBatch>>  InFlight;
		std::vector<std::unique_ptr<HBatch>> FreeBatches;
		u64 Submitted = 0;
		u64 Completed = 0;

		std::vector<std::unique_ptr<HChunk>> Chunks;
		u64 StagingSize = 0;

		Buffer* Scratch      = nullptr;
		u64     ScratchBatch = 0;
		u64     ScratchFrame = 0;

		u64 Frame = 0;
		u64 FrameBatches[MaxFramesInFlight]{}; // the last one submitted at each frame's start
	};

	struct DeviceDefaultTextures
	{
		Texture2* White = nullptr;
		Texture2* Black = nullptr;
		Texture2* Transparent = nullptr;
	};

	/** Represents device (GPU) on which Vulkan is executed. */
	class DeviceVulkan
	{
	public:
		VkPhysicalDevice _PhysicalDevice;
		VkDevice _Device;
		VkInstance _Instance;

		VkPhysicalDeviceVulkan12Properties _Vulkan12Properties;
		VkPhysicalDeviceVulkan12Features _Vulkan12Features;
		VkPhysicalDeviceIndexTypeUint8FeaturesKHR _IndexTypeUint8Features;
		VkPhysicalDeviceVulkan11Features _Vulkan11Features{};

		VkPhysicalDeviceAccelerationStructurePropertiesKHR _AccelerationStructureProperties;

		// Textures and materials shared by every scene and renderer on this device, see
		// Graphics/GPUResources.h. Created with the device by InstanceVulkan::CreateDevice.
		GPUResources* Resources = nullptr;
		// Builds and owns the bottom level acceleration structures, see Graphics/BLASSystem.h.
		BLASSystem* BLASes = nullptr;
		// Streams resources (texture mips) in and out within budgets; see StreamingSystem.
		StreamingSystem* Streaming = nullptr;
		VkPhysicalDeviceAccelerationStructureFeaturesKHR _AccelerationStructureFeatures;

		VkPhysicalDeviceRayTracingPipelinePropertiesKHR _RayTracingProperties;
		VkPhysicalDeviceRayTracingPipelineFeaturesKHR _RayTracingFeatures;
		VkPhysicalDeviceRayQueryFeaturesKHR _RayQueryFeatures;

		VkPhysicalDeviceProperties2 _DeviceProperties;
		VkPhysicalDeviceFeatures2 _DeviceFeatures;
		VkPhysicalDeviceMemoryProperties _MemoryProperties;

		uint32 _FamilyIndex; // TODO: multiple families, now supports only graphics
		VkQueue _ComputeQueue = VK_NULL_HANDLE; // TODO: multiple queues

		VkCommandPool _CmdPool;
		VkDescriptorPool _DescriptorPool;

		VmaAllocator _Allocator;

		VulkanFunctions VkFunctions;

		DeviceDefaultTextures DefaultTextures;
		HUploadQueue Uploads;

		GPUProfilerVulkan _Profiler;
		HGPUTrace         Trace;       // all command buffers but the uploads'
		HGPUTrace         UploadTrace;
		CBufferPoolVulkan _CBufPool;
		std::unique_ptr<Columbus::ShaderCache> ShaderCache;
		std::unique_ptr<Columbus::ShaderHotReload> ShaderHotReload;

		std::unordered_map<SamplerDesc, Sampler*, HashSamplerDesc> StaticSamplers;
		std::vector<ComputePipelineVulkan*> CreatedComputePipelines;
		std::vector<GraphicsPipelineVulkan*> CreatedGraphicsPipelines;
		std::vector<RayTracingPipelineVulkan*> CreatedRayTracingPipelines;

		std::vector<ResourceDeferredDestroyVulkan<Buffer*>>       BufferDeferredDestroys;
		std::vector<ResourceDeferredDestroyVulkan<Texture2*>>     TextureDeferredDestroys;
		std::vector<ResourceDeferredDestroyVulkan<SPtr<Texture2>>> SharedTextureDeferredDestroys;
		std::vector<ResourceDeferredDestroyVulkan<AccelerationStructure*>> AccelerationStructureDeferredDestroys;
		std::vector<ResourceDeferredDestroyVulkan<VkRenderPass>>  RenderPassDeferredDestroys;
		std::vector<ResourceDeferredDestroyVulkan<VkFramebuffer>> FramebufferDeferredDestroys;
	private:
		void _DestroyPipelineSetLayouts(const PipelineDescriptorSetLayoutsVulkan& SetLayouts);
		VkPipelineLayout _CreatePipelineLayout(CompiledShaderBytecodeReflection& Reflection, PipelineDescriptorSetLayoutsVulkan& OutSetLayouts);
		VkDescriptorSet _CreateDescriptorSet(const PipelineDescriptorSetLayoutsVulkan& SetLayouts, int Index);
		void _SetDebugName(uint64_t ObjectHandle, VkObjectType Type, const char* Name);

		TextureVulkan* _CreateTexture(const TextureDesc2& Desc);
	public:
		DeviceVulkan(VkPhysicalDevice PhysicalDevice, VkInstance Instance);
		~DeviceVulkan();

		// Features
		bool SupportsRayTracing() const;
		bool SupportsRadianceCache() const;
		bool SupportsRayQuery() const;
		u64 GetUsedDeviceLocalMemoryBytes() const;

		// Low-level API abstraction

		SwapchainVulkan* CreateSwapchain(VkSurfaceKHR surface, SwapchainVulkan* OldSwapchain);
		VkRenderPass CreateRenderPass(std::span<AttachmentDesc> Attachments);
		VkFramebuffer CreateFramebuffer(VkRenderPass Renderpass, const iVector2& Size, std::span<TextureView*> Views, u32 Layers = 1);

		void DestroyRenderPassDeferred(VkRenderPass Renderpass);
		void DestroyFramebufferDeferred(VkFramebuffer Framebuffer);

		CommandBufferVulkan* CreateCommandBuffer();
		SPtr<CommandBufferVulkan> CreateCommandBufferShared();

		// TODO: mesh shaders
		ComputePipeline* CreateComputePipeline(const ComputePipelineDesc& Desc);
		GraphicsPipeline* CreateGraphicsPipeline(const GraphicsPipelineDesc& Desc, VkRenderPass RenderPass);
		RayTracingPipeline* CreateRayTracingPipeline(const RayTracingPipelineDesc& Desc);

		VkDescriptorSet CreateDescriptorSetUnbounded(VkDescriptorSetLayout Layout, int MaxCount);
		VkDescriptorSet CreateDescriptorSet(const ComputePipeline* Pipeline, int Index);
		VkDescriptorSet CreateDescriptorSet(const GraphicsPipeline* Pipeline, int Index);
		VkDescriptorSet CreateDescriptorSet(const RayTracingPipeline* Pipeline, int Index);
		void FreeDescriptorSet(VkDescriptorSet Set);

		// TODO: refactor binding system
		void UpdateDescriptorSet(VkDescriptorSet Set, int BindingId, int ArrayId, const Buffer* Buffer);
		void UpdateDescriptorSet(VkDescriptorSet Set, int BindingId, int ArrayId, const TextureView* View, VkDescriptorType DescriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, const Sampler* Sampler = nullptr);
		void UpdateDescriptorSet(VkDescriptorSet Set, int BindingId, int ArrayId, const AccelerationStructure* TLAS);
		void UpdateDescriptorSet(VkDescriptorSet Set, int BindingId, int ArrayId, const Sampler* Sam);

		// TODO: streaming
		Buffer* CreateBuffer(const BufferDesc& Desc, const void* InitialData);
		void    DestroyBuffer(Buffer* Buf);
		void    DestroyBufferDeferred(Buffer* Buf);
		void*   MapBuffer(const Buffer* Buf);
		void    UnmapBuffer(const Buffer* Buf);
		bool    ReadBuffer(const Buffer* Src, void* Dst, u64 Size);

		// will return a managed filled constant buffer
		Buffer* GetConstantBufferPrepared(u32 Size, void* Data);

		// TODO: data change, streaming, layout transitions
		Texture2* CreateTexture(const TextureDesc2& Desc);
		Texture2* CreateTexture(const Image& Image);
		Texture2* CreateTexture(const Image& Image, const TextureDesc2& Desc);
		// Views are borrowed from the texture's cache and retired together with the image.
		TextureView* GetOrCreateTextureView(Texture2* Source, const TextureViewDesc& Desc);
		TextureView* GetDefaultTextureView(Texture2* Source, TextureBindingFlags Aspect = TextureBindingFlags::AspectColour);
		void      UploadTextureMipData(Texture2* Tex, int Mip, int Layer, const void* Data);
		void      DestroyTexture(Texture2* Tex);
		void      DestroyTextureDeferred(Texture2* Tex);
		void      DestroyTextureDeferred(SPtr<Texture2> Tex); // keeps the object until its image is destroyed
		// Swaps the images (with their memory, layout, views, desc and size) of two textures, so a
		// texture can change its image (streaming more or fewer mips) without changing identity.
		void      SwapTextureImages(Texture2* A, Texture2* B);

		Sampler* CreateSampler(const SamplerDesc& Desc);
		void     DestroySampler(Sampler* Sam);

		// creates a sampler only once
		Sampler* GetStaticSampler(const SamplerDesc& Desc);

		// What material textures sample with (GPUResources set 0, one per address mode): linear,
		// anisotropic filtering from r.Anisotropy, clamped to what the device supports. A static
		// sampler, so a change of the setting gives another one: holders compare and rewrite.
		Sampler* GetMaterialSampler(TextureAddressMode AddressMode);
		u32      GetMaterialAnisotropy() const;

		// helper to create a static sampler with template args
		template <TextureFilter2 Filter=TextureFilter2::Linear, TextureAddressMode Address = TextureAddressMode::ClampToEdge>
		Sampler* GetStaticSampler()
		{
			return GetStaticSampler(SamplerDesc::Create<Filter, Address>());
		}

		// TODO: data sync, bariers, implement in command buffer

		AccelerationStructure* CreateAccelerationStructure(const AccelerationStructureDesc& Desc);
		void                   DestroyAccelerationStructure(AccelerationStructure* AS);
		// Destroys AS once no frame in flight can still use it: for scene geometry removed at runtime
		void                   DestroyAccelerationStructureDeferred(AccelerationStructure* AS);
		void                   UpdateAccelerationStructureBuffer(AccelerationStructure* AS, u32 NumPrimitives); // uploads the instances
		// A copy of a built BLAS in the memory it needs, or nullptr while that isn't known (or saves nothing).
		// Takes its place in what is submitted next; the caller destroys the old one, deferred.
		AccelerationStructure* CompactAccelerationStructure(AccelerationStructure* AS);

		void SetDebugName(const CommandBufferVulkan* CmdBuf, const char* Name);
		void SetDebugName(const ComputePipeline* Pipeline, const char* Name);
		void SetDebugName(const GraphicsPipeline* Pipeline, const char* Name);
		void SetDebugName(const RayTracingPipeline* Pipeline, const char* Name);
		void SetDebugName(const Buffer* Buffer, const char* Name);
		void SetDebugName(const Texture2* Texture, const char* Name);
		void SetDebugName(const TextureView* View, const char* Name);
		void SetDebugName(const AccelerationStructure* AccelerationStructure, const char* Name);

		QueryPool* CreateQueryPool(const QueryPoolDesc& Desc);
		void       DestroyQueryPool(QueryPool* Pool);
		// void       ResetQueryPool(const QueryPool* Pool, u32 FirstQuery, u32 QueryCount);
		// that call is blocking
		void       ReadQueryPoolTimestamps(const QueryPool* Pool, u32 FirstQuery, u32 QueryCount, u64* Data, u32 DataSize);

		// Higher-level API abstraction
		// GPUScene* CreateGPUScene(const char* Name);

		void BeginFrame();
		void EndFrame();

		uint32_t alignedSize(uint32_t value, uint32_t alignment)
        {
	        return (value + alignment - 1) & ~(alignment - 1);
        }

		uint32_t getHandleSizeAligned()
		{
			return alignedSize(_RayTracingProperties.shaderGroupHandleSize, _RayTracingProperties.shaderGroupHandleAlignment);
		}

		uint64_t GetBufferDeviceAddress(const Buffer* Buffer)
		{
			VkBufferDeviceAddressInfo info;
			info.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
			info.pNext = nullptr;
			info.buffer = static_cast<const BufferVulkan*>(Buffer)->_Buffer;

			u64 address = vkGetBufferDeviceAddress(_Device, &info);
			u64 align = Buffer->GetDesc().Alignment;
			if (align == 0)
				return address;

			return (address + (align - 1)) & ~(align - 1);
		}

		SPtr<FenceVulkan> CreateFence(bool signaled)
		{
			return std::make_shared<FenceVulkan>(_Device, signaled);
		}

		VkSemaphore CreateSemaphore()
		{
			VkSemaphoreCreateInfo semaphoreInfo;
			semaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
			semaphoreInfo.pNext = nullptr;
			semaphoreInfo.flags = 0;

			VkSemaphore semaphore;
			if (vkCreateSemaphore(_Device, &semaphoreInfo, nullptr, &semaphore) != VK_SUCCESS)
			{
				COLUMBUS_ASSERT_MESSAGE(false, "Failed to create Vulkan Semaphore")
			}

			return semaphore;
		}

		void WaitForFence(SPtr<FenceVulkan> fence, uint64_t timeout);
		void ResetFence(SPtr<FenceVulkan> fence);

		bool AcqureNextImage(SwapchainVulkan* swapchain, VkSemaphore signalSemaphore, uint32_t& imageIndex);

		void Submit(CommandBufferVulkan* Buffer, SPtr<FenceVulkan> fence, uint32_t waitSemaphoresCount, VkSemaphore* waitSemaphores, uint32_t signalSemaphoresCount, VkSemaphore* signalSemaphores);
		void Submit(CommandBufferVulkan* Buffer);
		void QueueWaitIdle();

		void Present(SwapchainVulkan* swapchain, uint32_t imageIndex, VkSemaphore waitSemaphore);
	};

}
