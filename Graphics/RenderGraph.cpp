#include "RenderGraph.h"
#include "Common/Image/Image.h"
#include "Core/Util.h"
#include "Graphics/Core/Buffer.h"
#include "Graphics/Core/GraphicsCore.h"
#include "Graphics/Core/Types.h"
#include "Graphics/Vulkan/BufferVulkan.h"
#include "Graphics/Vulkan/CommandBufferVulkan.h"
#include "Graphics/Vulkan/SwapchainVulkan.h"
#include "Graphics/Vulkan/PipelinesVulkan.h"
#include "Graphics/Vulkan/TextureVulkan.h"
#include "Graphics/Vulkan/TypeConversions.h"
#include "Core/Hash.h"
#include "Math/Vector2.h"
#include "Profiling/Profiling.h"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <vulkan/vulkan.hpp>

IMPLEMENT_CPU_PROFILING_COUNTER("RG Clear", "RenderGraph", Counter_RenderGraphClear);
IMPLEMENT_CPU_PROFILING_COUNTER("RG Build", "RenderGraph", Counter_RenderGraphBuild);
IMPLEMENT_CPU_PROFILING_COUNTER("RG Execute", "RenderGraph", Counter_RenderGraphExecute);

IMPLEMENT_MEMORY_PROFILING_COUNTER("RG Textures", "RenderGraphMemory", MemoryCounter_RenderGraphTextures);
IMPLEMENT_MEMORY_PROFILING_COUNTER("RG Buffers", "RenderGraphMemory", MemoryCounter_RenderGraphBuffers);
IMPLEMENT_MEMORY_PROFILING_COUNTER("RG CPU Side", "RenderGraphMemory", MemoryCounter_RenderGraphCPU);
IMPLEMENT_MEMORY_PROFILING_COUNTER("RG Allocator Waste", "RenderGraphMemory", MemoryCounter_RenderGraphAllocatorWaste);
IMPLEMENT_MEMORY_PROFILING_COUNTER("RG Allocator Used", "RenderGraphMemory", MemoryCounter_RenderGraphAllocatorUsed);

IMPLEMENT_GPU_PROFILING_COUNTER("RG GPU Frame", "RenderGraphGPU", GpuCounter_RenderGraphFrame);

namespace std {
	template <> struct hash<Columbus::RenderPassAttachment>
	{
		size_t operator()(const Columbus::RenderPassAttachment & x) const
		{
			size_t Hash = 0;
			hash_combine(Hash, x.LoadOp);
			hash_combine(Hash, x.Texture);
			return Hash;
		}
	};
}

size_t Columbus::HashRenderPassParameters::operator()(const Columbus::RenderPassParameters& Params) const
{
	size_t Hash = 0;

	for (auto& A : Params.ColorAttachments)
		hash_combine(Hash, A);

	hash_combine(Hash, Params.DepthStencilAttachment);

	return Hash;
}

namespace Columbus
{
	static u32 ComputeGPUSceneTextureSetCapacity(const SPtr<GPUScene>& Scene)
	{
		if (!Scene)
			return 0;

		const u32 TextureCount = std::max<u32>(1, (u32)Scene->Textures.Size());
		u32 Capacity = 16;
		while (Capacity < TextureCount)
		{
			Capacity *= 2;
		}
		return Capacity;
	}

	static void EnsureGPUSceneTextureDescriptorSets(RenderGraphData& RenderData, const SPtr<DeviceVulkan>& Device, const SPtr<GPUScene>& Scene)
	{
		if (!Scene)
			return;

		const u32 RequiredCapacity = ComputeGPUSceneTextureSetCapacity(Scene);
		if (RequiredCapacity <= RenderData.GPUSceneData.TextureSetCapacity &&
			RenderData.GPUSceneData.TextureSet != VK_NULL_HANDLE &&
			RenderData.GPUSceneData.TextureSetNonCombined != VK_NULL_HANDLE)
		{
			return;
		}

		Device->FreeDescriptorSet(RenderData.GPUSceneData.TextureSet);
		RenderData.GPUSceneData.TextureSet = VK_NULL_HANDLE;
		Device->FreeDescriptorSet(RenderData.GPUSceneData.TextureSetNonCombined);
		RenderData.GPUSceneData.TextureSetNonCombined = VK_NULL_HANDLE;

		RenderData.GPUSceneData.TextureSet = Device->CreateDescriptorSetUnbounded(RenderData.GPUSceneLayout.TextureLayout, RequiredCapacity);
		RenderData.GPUSceneData.TextureSetNonCombined = Device->CreateDescriptorSetUnbounded(RenderData.GPUSceneLayout.TextureLayoutNonCombined, RequiredCapacity);
		RenderData.GPUSceneData.TextureSetCapacity = RequiredCapacity;
	}

	void RenderGraphContext::DispatchComputePixels(const ComputePipeline* Pipeline, iVector3 GroupSize, iVector3 Pixels)
	{
		const iVector3 Groups = (Pixels + GroupSize - 1) / GroupSize;
		CommandBuffer->Dispatch(Groups.X, Groups.Y, Groups.Z);
	}

	void RenderGraphData::ClearDescriptorData()
	{
		for (auto& DescriptorData : DescriptorSets[CurrentPerFrameData])
		{
			memset(DescriptorData.second.NumUsedThisFrame, 0, sizeof(DescriptorData.second.NumUsedThisFrame));
		}
	}

	template <typename PipelineType, typename VulkanPipelineType>
	static VkDescriptorSet GetDescriptorSetCached(RenderGraphData& RenderData, SPtr<DeviceVulkan> Device, const PipelineType* InPipeline, int Index)
	{
		auto vkpipe = static_cast<const VulkanPipelineType*>(InPipeline);
		VkPipeline Pipeline = vkpipe->pipeline;

		auto& DescriptorCache = RenderData.DescriptorSets[RenderData.CurrentPerFrameData];
		if (DescriptorCache.find(Pipeline) == DescriptorCache.end())
		{
			auto DescriptorSetData = RenderGraphData::PipelineDescriptorSetFrameData();

			DescriptorCache[Pipeline] = DescriptorSetData;
		}

		auto& PipelineDescriptorsData = DescriptorCache[Pipeline];

		if (PipelineDescriptorsData.NumUsedThisFrame[Index] >= PipelineDescriptorsData.DescriptorSets[Index].size())
		{
			PipelineDescriptorsData.DescriptorSets[Index].push_back(Device->CreateDescriptorSet(InPipeline, Index));
		}

		return PipelineDescriptorsData.DescriptorSets[Index][PipelineDescriptorsData.NumUsedThisFrame[Index]++];
	}

	VkDescriptorSet RenderGraphContext::GetDescriptorSet(const ComputePipeline* Pipeline, int Index)
	{
		return GetDescriptorSetCached<ComputePipeline, ComputePipelineVulkan>(RenderData, Device, Pipeline, Index);
	}

	VkDescriptorSet RenderGraphContext::GetDescriptorSet(const GraphicsPipeline* Pipeline, int Index)
	{
		return GetDescriptorSetCached<GraphicsPipeline, GraphicsPipelineVulkan>(RenderData, Device, Pipeline, Index);
	}

	VkDescriptorSet RenderGraphContext::GetDescriptorSet(const RayTracingPipeline* Pipeline, int Index)
	{
		return GetDescriptorSetCached<RayTracingPipeline, RayTracingPipelineVulkan>(RenderData, Device, Pipeline, Index);
	}

	void RenderGraphContext::BindGPUScene(const ComputePipeline* Pipeline, bool UseCombinedSampler)
	{
		CommandBuffer->BindDescriptorSetsCompute(Pipeline, 0, 1, UseCombinedSampler ? &RenderData.GPUSceneData.TextureSet : &RenderData.GPUSceneData.TextureSetNonCombined);
		CommandBuffer->BindDescriptorSetsCompute(Pipeline, 1, 1, &RenderData.GPUSceneData.SceneSet);
	}

	void RenderGraphContext::BindGPUScene(const GraphicsPipeline* Pipeline, bool UseCombinedSampler)
	{
		CommandBuffer->BindDescriptorSetsGraphics(Pipeline, 0, 1, UseCombinedSampler ? &RenderData.GPUSceneData.TextureSet : &RenderData.GPUSceneData.TextureSetNonCombined);
		CommandBuffer->BindDescriptorSetsGraphics(Pipeline, 1, 1, &RenderData.GPUSceneData.SceneSet);
	}

	void RenderGraphContext::BindGPUScene(const RayTracingPipeline* Pipeline, bool UseCombinedSampler)
	{
		CommandBuffer->BindDescriptorSetsRayTracing(Pipeline, 0, 1, UseCombinedSampler ? &RenderData.GPUSceneData.TextureSet : &RenderData.GPUSceneData.TextureSetNonCombined);
		CommandBuffer->BindDescriptorSetsRayTracing(Pipeline, 1, 1, &RenderData.GPUSceneData.SceneSet);
	}

	SPtr<Texture2> RenderGraphContext::GetRenderGraphTexture(RenderGraphTextureRef Ref)
	{
		bool ValidUsage = false;

		// TODO: optimize or give option to turn off validation
		for (const auto& Read : Graph.Passes[CurrentPass].Dependencies.TextureReadResources)
		{
			if (Read.Texture == Ref && Read.Range.BaseMip == 0 && Read.Range.MipCount == Graph.Textures[Ref].Desc.Mips && Read.Range.BaseLayer == 0 && Read.Range.LayerCount == TextureUtils::TextureLayerCount(Graph.Textures[Ref].Desc))
			{
				ValidUsage = true;
				break;
			}
		}

		for (const auto& Write : Graph.Passes[CurrentPass].Dependencies.TextureWriteResources)
		{
			if (Write.Texture == Ref && Write.Range.BaseMip == 0 && Write.Range.MipCount == Graph.Textures[Ref].Desc.Mips && Write.Range.BaseLayer == 0 && Write.Range.LayerCount == TextureUtils::TextureLayerCount(Graph.Textures[Ref].Desc))
			{
				ValidUsage = true;
				break;
			}
		}

		if (!ValidUsage)
		{
			Log::Error("RenderGraph Validation: Texture %s isn't defined as a dependency of pass %s, but this pass tries to access it",
				Graph.Textures[Ref].DebugName.c_str(), Graph.Passes[CurrentPass].Name);
		}

		return Graph.Textures[Ref].Texture;
	}

	namespace
	{
		VkImageAspectFlags TextureRangeAspect(TextureFormat Format, TextureBindingFlags Aspect)
		{
			if (Aspect == TextureBindingFlags::AspectColour)
			{
				return TextureFormatToAspectMaskVk(Format);
			}
			return ((u32(Aspect) & 1) ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | ((u32(Aspect) & 2) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
		}

		bool ContainsTextureRange(const TextureViewDesc& Outer, const TextureViewDesc& Inner, TextureFormat Format)
		{
			return Outer.BaseMip <= Inner.BaseMip && Outer.BaseMip + Outer.MipCount >= Inner.BaseMip + Inner.MipCount &&
				Outer.BaseLayer <= Inner.BaseLayer && Outer.BaseLayer + Outer.LayerCount >= Inner.BaseLayer + Inner.LayerCount &&
				(TextureRangeAspect(Format, Outer.Aspect) & TextureRangeAspect(Format, Inner.Aspect)) == TextureRangeAspect(Format, Inner.Aspect);
		}
	}

	SPtr<TextureView> RenderGraphContext::GetRenderGraphTextureView(RenderGraphTextureViewRef View, TextureBindingFlags Aspect)
	{
		const auto& Record = Graph.GetTextureView(View);
		TextureViewDesc Range = Record.Desc;
		if (Aspect != TextureBindingFlags::AspectColour)
		{
			Range.Aspect = Aspect;
		}

		const auto& Pass = Graph.Passes[CurrentPass];
		const auto Declared = [&](const auto& Accesses)
		{
			return std::any_of(Accesses.begin(), Accesses.end(), [&](const auto& Access)
			{
				return Access.Texture == Record.Texture && ContainsTextureRange(Access.Range, Range, Graph.Textures[Record.Texture].Desc.Format);
			});
		};
		COLUMBUS_ASSERT_MESSAGE(Declared(Pass.Dependencies.GetTextureReads()) || Declared(Pass.Dependencies.GetTextureWrites()), "Texture view is outside the pass's declared subresource range");
		return SPtr<TextureView>(Graph.Textures[Record.Texture].Texture, Graph.ResolveTextureView(View, Aspect));
	}

	SPtr<TextureView> RenderGraphContext::GetRenderGraphStorageView(RenderGraphTextureRef Ref, TextureBindingFlags Aspect)
	{
		const auto& Desc = Graph.Textures[Ref].Desc;
		const auto View = Graph.CreateTextureView(Ref, { .ViewType = Desc.Type, .MipCount = 1, .Aspect = Aspect });
		return GetRenderGraphTextureView(View, Aspect);
	}

	SPtr<Buffer> RenderGraphContext::GetRenderGraphBuffer(RenderGraphBufferRef Ref)
	{
		bool ValidUsage = false;

		// TODO: optimize or give option to turn off validation
		for (const auto& Read : Graph.Passes[CurrentPass].Dependencies.BufferReadResources)
		{
			if (Read.Buffer == Ref)
			{
				ValidUsage = true;
				break;
			}
		}

		for (const auto& Write : Graph.Passes[CurrentPass].Dependencies.BufferWriteResources)
		{
			if (Write.Buffer == Ref)
			{
				ValidUsage = true;
				break;
			}
		}

		if (!ValidUsage)
		{
			Log::Error("RenderGraph Validation: Buffer %s isn't defined as a dependency of pass %s, but this pass tries to access it",
				Graph.Buffers[Ref].DebugName.c_str(), Graph.Passes[CurrentPass].Name);
		}

		return Graph.Buffers[Ref].Buffer;
	}

	RenderGraphScopedMarker::RenderGraphScopedMarker(RenderGraph& Graph, const char* Marker) : Graph(Graph)
	{
		Graph.PushMarker(Marker);
	}

	RenderGraphScopedMarker::~RenderGraphScopedMarker()
	{
		Graph.PopMarker();
	}

	RenderGraph::RenderGraph(SPtr<DeviceVulkan> Device, SPtr<GPUScene> Scene) : Device(Device), Scene(Scene)
	{
		for (auto& PerFrameData : RenderData.PerFrameData)
		{
			PerFrameData.SubmitSemaphore = Device->CreateSemaphore();
		}

		// Assuming that GPUScene is completely static, fill it in
		// TODO: fully refactor
		// TODO: move to GPUScene

		if (Scene)
		{
			// brute-generate VkDescriptorSetLayout
			auto CreateLayout = [&](uint32_t bindingNum, std::span<VkDescriptorType> types, uint32_t count, bool unbounded = true, u32 bindingCount = 1)
			{
				VkDescriptorBindingFlags bindingFlags = VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT | VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT;

				VkDescriptorSetLayoutBindingFlagsCreateInfo bindingFlagsInfo;
				bindingFlagsInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO;
				bindingFlagsInfo.pNext = nullptr;
				bindingFlagsInfo.bindingCount = 1;
				bindingFlagsInfo.pBindingFlags = &bindingFlags;

				fixed_vector<VkDescriptorSetLayoutBinding, 16> bindings;
				for (u32 i = 0; i < bindingCount; i++)
				{
					VkDescriptorSetLayoutBinding binding;
					binding.binding = bindingNum + i;
					binding.descriptorType = types.size() > i ? types[i] : types[0];
					binding.descriptorCount = count;
					binding.stageFlags = VK_SHADER_STAGE_ALL;
					binding.pImmutableSamplers = nullptr;
					bindings.push_back(binding);
				}

				VkDescriptorSetLayoutCreateInfo setLayoutInfo;
				setLayoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
				setLayoutInfo.pNext = unbounded ? &bindingFlagsInfo : nullptr;
				setLayoutInfo.flags = 0;
				setLayoutInfo.bindingCount = bindingCount;
				setLayoutInfo.pBindings = bindings.data();

				VkDescriptorSetLayout layout;

				VK_CHECK(vkCreateDescriptorSetLayout(Device->_Device, &setLayoutInfo, nullptr, &layout));

				return layout;
			};

			// TODO: unify texture set
			VkDescriptorType TextureTypes[] = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER };
			VkDescriptorType TextureTypesNonCombined[] = { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE };
			VkDescriptorType SceneTypes[] = {
				VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
				VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
				VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
				VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
				VK_DESCRIPTOR_TYPE_SAMPLER
			};

			RenderData.GPUSceneLayout.TextureLayout = CreateLayout(0, TextureTypes, 2000);
			RenderData.GPUSceneLayout.SceneLayout = CreateLayout(0, SceneTypes, 1, false, 5);

			RenderData.GPUSceneLayout.TextureLayoutNonCombined = CreateLayout(0, TextureTypesNonCombined, 2000);

			EnsureGPUSceneTextureDescriptorSets(RenderData, Device, Scene);
			RenderData.GPUSceneData.SceneSet = Device->CreateDescriptorSetUnbounded(RenderData.GPUSceneLayout.SceneLayout, 0);


			Device->UpdateDescriptorSet(RenderData.GPUSceneData.SceneSet, 0, 0, Scene->SceneBuffer);
			Device->UpdateDescriptorSet(RenderData.GPUSceneData.SceneSet, 1, 0, Scene->LightsBuffer);
			Device->UpdateDescriptorSet(RenderData.GPUSceneData.SceneSet, 2, 0, Scene->MeshesBuffer);
			Device->UpdateDescriptorSet(RenderData.GPUSceneData.SceneSet, 3, 0, Scene->MaterialsBuffer);
			Device->UpdateDescriptorSet(RenderData.GPUSceneData.SceneSet, 4, 0, Device->GetStaticSampler<TextureFilter2::Linear, TextureAddressMode::Repeat>());
		}
	}

	RenderGraph::~RenderGraph()
	{
		for (int FrameIndex = 0; FrameIndex < MaxFramesInFlight; FrameIndex++)
		{
			for (auto& PipelineEntry : RenderData.DescriptorSets[FrameIndex])
			{
				for (auto& DescriptorSetArray : PipelineEntry.second.DescriptorSets)
				{
					for (VkDescriptorSet DescriptorSet : DescriptorSetArray)
					{
						Device->FreeDescriptorSet(DescriptorSet);
					}
					DescriptorSetArray.clear();
				}
			}
			RenderData.DescriptorSets[FrameIndex].clear();
		}

		Device->FreeDescriptorSet(RenderData.GPUSceneData.TextureSet);
		RenderData.GPUSceneData.TextureSet = VK_NULL_HANDLE;
		Device->FreeDescriptorSet(RenderData.GPUSceneData.TextureSetNonCombined);
		RenderData.GPUSceneData.TextureSetNonCombined = VK_NULL_HANDLE;
		Device->FreeDescriptorSet(RenderData.GPUSceneData.SceneSet);
		RenderData.GPUSceneData.SceneSet = VK_NULL_HANDLE;
		RenderData.GPUSceneData.TextureSetCapacity = 0;

		for (auto& ParamsFramebufferPair : VulkanFramebuffers)
		{
			vkDestroyFramebuffer(Device->_Device, ParamsFramebufferPair.second, nullptr);
		}
		VulkanFramebuffers.clear();

		for (auto& ParamsRenderPassPair : VulkanRenderPasses)
		{
			vkDestroyRenderPass(Device->_Device, ParamsRenderPassPair.second, nullptr);
		}
		VulkanRenderPasses.clear();

		for (auto& DescPool : TextureResourcePool)
		{
			TexturePool& Pool = DescPool.second;
			for (auto& PooledTexture : Pool)
			{
				Texture2* Texture = PooledTexture.Texture.get();
				if (Texture != nullptr)
				{
					RemoveProfilingMemory(MemoryCounter_RenderGraphTextures, Texture->GetSize());
					Device->DestroyTexture(Texture);
				}
			}
		}
		TextureResourcePool.clear();

		for (auto& DescPool : BufferResourcePool)
		{
			BufferPool& Pool = DescPool.second;
			for (auto& PooledBuffer : Pool)
			{
				Buffer* Buffer = PooledBuffer.Buffer.get();
				if (Buffer != nullptr)
				{
					RemoveProfilingMemory(MemoryCounter_RenderGraphBuffers, Buffer->GetSize());
					Device->DestroyBuffer(Buffer);
				}
			}
		}
		BufferResourcePool.clear();

		if (RenderData.GPUSceneLayout.TextureLayout != VK_NULL_HANDLE)
		{
			vkDestroyDescriptorSetLayout(Device->_Device, RenderData.GPUSceneLayout.TextureLayout, nullptr);
		}
		if (RenderData.GPUSceneLayout.TextureLayoutNonCombined != VK_NULL_HANDLE)
		{
			vkDestroyDescriptorSetLayout(Device->_Device, RenderData.GPUSceneLayout.TextureLayoutNonCombined, nullptr);
		}
		if (RenderData.GPUSceneLayout.SceneLayout != VK_NULL_HANDLE)
		{
			vkDestroyDescriptorSetLayout(Device->_Device, RenderData.GPUSceneLayout.SceneLayout, nullptr);
		}

		for (int i = 0; i < MaxFramesInFlight; i++)
		{
			auto& Data = RenderData.PerFrameData[i];

			vkDestroySemaphore(Device->_Device, Data.SubmitSemaphore, nullptr);

			for (VkSemaphore& Semaph : Data.CommandBuffersSemaphores)
			{
				vkDestroySemaphore(Device->_Device, Semaph, nullptr);
			}

			for (CommandBufferVulkan* CmdBuf : Data.CommandBuffers)
			{
				delete CmdBuf;
			}
		}
	}

	RenderGraphTextureRef RenderGraph::CreateTexture(const TextureDesc2& Desc, const char* Name)
	{
		// on texture creation stage, we just create a description and a handle for it
		// the actual texture will be allocated on graph build stage

		int Id = static_cast<int>(Textures.size());
		Textures.push_back(RenderGraphTexture(Desc, Name, Id, Allocator));
		return Id;
	}

	RenderGraphTextureViewRef RenderGraph::CreateTextureView(RenderGraphTextureRef Texture, const TextureViewDesc& Desc)
	{
		TextureViewDesc Resolved = Desc;
		const bool Valid = Texture >= 0 && size_t(Texture) < Textures.size() && TextureUtils::ResolveTextureViewDesc(Textures[Texture].Desc, Resolved);
		COLUMBUS_ASSERT_MESSAGE(Valid, "Invalid render graph texture view");
		if (!Valid)
		{
			Log::Error("Invalid render graph texture view");
			return {};
		}

		for (int i = 0; i < int(TextureViews.size()); ++i)
		{
			if (TextureViews[i].Texture == Texture && TextureViews[i].Desc == Resolved)
			{
				return { i };
			}
		}

		const int Index = int(TextureViews.size());
		TextureViews.push_back({ Texture, Resolved });
		return { Index };
	}

	const RenderGraphTextureView& RenderGraph::GetTextureView(RenderGraphTextureViewRef View) const
	{
		COLUMBUS_ASSERT(View.Index >= 0 && size_t(View.Index) < TextureViews.size());
		return TextureViews[View.Index];
	}

	TextureDesc2 RenderGraph::GetTextureDesc(RenderGraphTextureViewRef View) const
	{
		const auto& Record = GetTextureView(View);
		return TextureUtils::TextureViewTextureDesc(Textures[Record.Texture].Desc, Record.Desc);
	}

	iVector2 RenderGraph::GetTextureSize2D(RenderGraphTextureViewRef View) const
	{
		const auto Desc = GetTextureDesc(View);
		return { int(Desc.Width), int(Desc.Height) };
	}

	TextureView* RenderGraph::ResolveTextureView(RenderGraphTextureViewRef View, TextureBindingFlags Aspect)
	{
		const auto& Record = GetTextureView(View);
		Texture2* Texture = Textures[Record.Texture].Texture.get();
		TextureViewDesc Desc = Record.Desc;
		if (Aspect != TextureBindingFlags::AspectColour)
		{
			Desc.Aspect = Aspect;
		}

		return Device->GetOrCreateTextureView(Texture, Desc);
	}

	RenderGraphBufferRef RenderGraph::CreateBuffer(const BufferDesc& Desc, const char* Name)
	{
		int Id = static_cast<int>(Buffers.size());
		Buffers.push_back(RenderGraphBuffer(Desc, Name, Id, Allocator));
		return Id;
	}

	RenderGraphTextureRef RenderGraph::RegisterExternalTexture(SPtr<Texture2> Tex, const char* Name)
	{
		for (const auto& Existing : Textures)
		{
			if (Existing.bExternal && Existing.Texture.get() == Tex.get())
			{
				return Existing.Id;
			}
		}

		int Id = static_cast<int>(Textures.size());
		auto RGTex = RenderGraphTexture(Tex->GetDesc(), Name, Id, Allocator);
		RGTex.Texture = Tex;
		RGTex.bExternal = true;
		Textures.push_back(RGTex);
		return Id;
	}

	RenderGraphBufferRef RenderGraph::RegisterExternalBuffer(Buffer* Buf, const char* Name)
	{
		for (const RenderGraphBuffer& ExistingBuffer : Buffers)
		{
			if (ExistingBuffer.bExternal && ExistingBuffer.Buffer.get() == Buf)
			{
				return ExistingBuffer.Id;
			}
		}

		int Id = static_cast<int>(Buffers.size());
		auto RGBuf = RenderGraphBuffer(Buf->GetDesc(), Name, Id, Allocator);
		RGBuf.Buffer = SPtr<Buffer>(Buf, [](Buffer*) {});
		RGBuf.AllocatedSize = Buf->GetSize();
		RGBuf.bExternal = true;
		Buffers.push_back(RGBuf);
		return Id;
	}

	TextureDesc2 RenderGraph::GetTextureDesc(RenderGraphTextureRef Texture) const
	{
		return Textures[Texture].Desc;
	}

	BufferDesc RenderGraph::GetBufferDesc(RenderGraphBufferRef Buffer) const
	{
		return Buffers[Buffer].Desc;
	}

	const char* RenderGraph::GetTextureName(RenderGraphTextureRef Texture) const
	{
		return Textures[Texture].DebugName.c_str();
	}

	const char* RenderGraph::GetBufferName(RenderGraphBufferRef Buffer) const
	{
		return Buffers[Buffer].DebugName.c_str();
	}

	iVector2 RenderGraph::GetTextureSize2D(RenderGraphTextureRef Texture) const
	{
		return iVector2((int)Textures[Texture].Desc.Width, (int)Textures[Texture].Desc.Height);
	}

	Texture2* RenderGraph::GetTextureAfterExecution(RenderGraphTextureRef Texture) const
	{
		COLUMBUS_ASSERT(ExecutionHasFinished && "Trying to read RG texture before execution");
		return Textures[Texture].Texture.get();
	}

	SPtr<Texture2> RenderGraph::GetTextureAfterExecutionShared(RenderGraphTextureRef Texture) const
	{
		COLUMBUS_ASSERT(ExecutionHasFinished && "Trying to read RG texture before execution");
		return Textures[Texture].Texture;
	}

	// TODO: unify allocation logic for textures and buffers?
	void RenderGraph::AllocateTexture(RenderGraphTexture& Texture)
	{
		if (Texture.bExternal)
			return; // don't do anything with the external resource

		const auto ApplyTextureFromPool = [&Texture, this](RenderGraphPooledTexture& PooledTexture) {
			Texture.Texture = PooledTexture.Texture;
			Texture.AllocatedSize = PooledTexture.Texture->GetSize();
			PooledTexture.Used = true;
			PooledTexture.UnusedFrames = 0;
			Device->SetDebugName(Texture.Texture.get(), Texture.DebugName.c_str());
		};

		if (TextureResourcePool.contains(Texture.Desc))
		{
			auto& TextureResources = TextureResourcePool[Texture.Desc];

			// Search for the first unused texture with matching Desc
			auto FoundRef = std::find_if(TextureResources.begin(), TextureResources.end(), [](RenderGraphPooledTexture& Tex) {
				return !Tex.Used;
			});

			if (FoundRef != TextureResources.end()) // Found
			{
				ApplyTextureFromPool(*FoundRef);
				return;
			}
		} else
		{
			// No matching Desc, ensure that list exists
			TextureResourcePool[Texture.Desc] = std::vector<RenderGraphPooledTexture>();
		}

		Log::Message("RenderGraph texture allocated: %s (%ix%ix%i)", Texture.DebugName.c_str(), Texture.Desc.Width, Texture.Desc.Height, Texture.Desc.Depth);

		// No available texture with matching Desc found, create a new one
		RenderGraphPooledTexture& Result = TextureResourcePool[Texture.Desc].emplace_back(
			RenderGraphPooledTexture{ SPtr<Texture2>(Device->CreateTexture(Texture.Desc)), false }
		);
		ApplyTextureFromPool(Result);
		AddProfilingMemory(MemoryCounter_RenderGraphTextures, Result.Texture->GetSize());
	}

	// TODO: unify allocation logic for textures and buffers?
	void RenderGraph::AllocateBuffer(RenderGraphBuffer& Buffer)
	{
		if (Buffer.bExternal)
			return; // don't do anything with the external resource

		const auto ApplyBufferFromPool = [&Buffer, this](RenderGraphPooledBuffer& PooledBuffer) {
			Buffer.Buffer = PooledBuffer.Buffer;
			Buffer.AllocatedSize = PooledBuffer.Buffer->GetSize();
			PooledBuffer.Used = true;
			PooledBuffer.UnusedFrames = 0;
			Device->SetDebugName(Buffer.Buffer.get(), Buffer.DebugName.c_str());
		};

		if (BufferResourcePool.contains(Buffer.Desc))
		{
			auto& BufferResources = BufferResourcePool[Buffer.Desc];

			// Search for the first unused buffer with matching Desc
			auto FoundRef = std::find_if(BufferResources.begin(), BufferResources.end(), [](RenderGraphPooledBuffer& Buf) {
				return !Buf.Used;
			});

			if (FoundRef != BufferResources.end()) // Found
			{
				ApplyBufferFromPool(*FoundRef);
				return;
			}
		} else
		{
			// No matching Desc, ensure that list exists
			BufferResourcePool[Buffer.Desc] = std::vector<RenderGraphPooledBuffer>();
		}

		double Size = 0;
		const char* HumanizedSize = HumanizeBytes(Buffer.Desc.Size, Size);
		Log::Message("RenderGraph buffer allocated: %s (%.2f %s)", Buffer.DebugName.c_str(), Size, HumanizedSize);

		// No available buffer with matching Desc found, create a new one
		RenderGraphPooledBuffer& Result = BufferResourcePool[Buffer.Desc].emplace_back(
			RenderGraphPooledBuffer{ SPtr<Columbus::Buffer>(Device->CreateBuffer(Buffer.Desc, nullptr)), false }
		);
		ApplyBufferFromPool(Result);
		AddProfilingMemory(MemoryCounter_RenderGraphBuffers, Result.Buffer->GetSize());
	}

	void RenderGraph::ResolveTextureDependency(RenderPassTextureDependency& Dependency)
	{
		if (Dependency.View.Index >= 0)
		{
			const auto& View = GetTextureView(Dependency.View);
			const auto Aspect = Dependency.Range.Aspect;
			Dependency.Texture = View.Texture;
			Dependency.Range   = View.Desc;
			if (Aspect != TextureBindingFlags::AspectColour)
			{
				Dependency.Range.Aspect = Aspect;
			}
		}
		if (Dependency.View.Index < 0 && Dependency.Texture >= 0 && size_t(Dependency.Texture) < Textures.size())
		{
			Dependency.Range.ViewType = Textures[Dependency.Texture].Desc.Type;
		}
		const bool Valid = Dependency.Texture >= 0 && size_t(Dependency.Texture) < Textures.size() && TextureUtils::ResolveTextureViewDesc(Textures[Dependency.Texture].Desc, Dependency.Range);
		COLUMBUS_ASSERT_MESSAGE(Valid, "Invalid render graph texture dependency range");
	}

	void RenderGraph::AddPass(const char* Name, RenderGraphPassType Type, RenderPassParameters Parameters, RenderPassDependencies Dependencies, RenderGraphExecutionFunc ExecuteCallback)
	{
		int PassId = static_cast<int>(Passes.size());
		RenderPass Pass {
			Allocator.StrDup(Name), PassId, Type, Parameters, Dependencies, ExecuteCallback,
			RenderGraphDynamicArray<RenderGraphTextureBarrier>(Allocator),
			RenderGraphDynamicArray<RenderGraphBufferBarrier>(Allocator),
		};

		const auto AddAttachment = [&](RenderPassAttachment& Attachment, VkAccessFlags Access, VkPipelineStageFlags Stage)
		{
			if (Attachment.View.Index < 0)
			{
				const auto& Desc = Textures[Attachment.Texture].Desc;
				Attachment.View = CreateTextureView(Attachment.Texture, { .ViewType = Desc.Type, .MipCount = 1 });
			}
			Attachment.Texture = GetTextureView(Attachment.View).Texture;
			COLUMBUS_ASSERT(GetTextureDesc(Attachment.View).Mips == 1);
			Pass.Dependencies.Write(Attachment.View, Access, Stage);
		};

		for (auto& Attachment : Pass.Parameters.ColorAttachments)
		{
			if (Attachment)
			{
				AddAttachment(*Attachment, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
			}
		}

		if (Pass.Parameters.DepthStencilAttachment)
		{
			AddAttachment(*Pass.Parameters.DepthStencilAttachment, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT, VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT);
		}

		for (auto& Read : Pass.Dependencies.TextureReadResources)
		{
			ResolveTextureDependency(Read);
		}
		for (auto& Write : Pass.Dependencies.TextureWriteResources)
		{
			ResolveTextureDependency(Write);
		}

		if (Pass.Parameters.ViewportSize == iVector2(-1))
		{
			for (const auto& Attachment : Pass.Parameters.ColorAttachments)
			{
				if (Attachment)
				{
					Pass.Parameters.ViewportSize = GetTextureSize2D(Attachment->View);
					break;
				}
			}
			if (Pass.Parameters.ViewportSize == iVector2(-1) && Pass.Parameters.DepthStencilAttachment)
			{
				Pass.Parameters.ViewportSize = GetTextureSize2D(Pass.Parameters.DepthStencilAttachment->View);
			}
		}

		// TODO: validate for duplicates

		// versioning
		for (RenderPassTextureDependency& Read : Pass.Dependencies.TextureReadResources)
		{
			Read.Version = Textures[Read.Texture].Version;
		}

		for (RenderPassBufferDependency& Read : Pass.Dependencies.BufferReadResources)
		{
			Read.Version = Buffers[Read.Buffer].Version;
		}
		
		for (RenderPassTextureDependency& Write : Pass.Dependencies.TextureWriteResources)
		{
			// Texture hazards are compiled per subresource; this version is only a whole-image snapshot.

			Textures[Write.Texture].Version++;
			Write.Version = Textures[Write.Texture].Version;
		}

		for (RenderPassBufferDependency& Write : Pass.Dependencies.BufferWriteResources)
		{
			// If there was a version of a buffer before, we overwrite this buffer and, therefore, depend on it
			if (Buffers[Write.Buffer].Version >= 0)
			{
				Pass.Dependencies.ReadBuffer(Write.Buffer, Write.Access, Write.Stage);
				Pass.Dependencies.BufferReadResources[Pass.Dependencies.BufferReadResources.size() - 1].Version = Buffers[Write.Buffer].Version;
			}

			Buffers[Write.Buffer].Version++;
			Write.Version = Buffers[Write.Buffer].Version;
		}

		Passes.emplace_back(std::move(Pass));
	}

	void RenderGraph::PushMarker(const char* Marker)
	{
		MarkersStack.push(RenderGraphMarker{
			.Marker = Allocator.StrDup(Marker), .PassId = (RenderGraphPassId)Passes.size(), .Type = RenderGraphMarker::TypePush
		});
	}

	void RenderGraph::PopMarker()
	{
		MarkersStack.push(RenderGraphMarker{
			.Marker = "", .PassId = (RenderGraphPassId)Passes.size(), .Type = RenderGraphMarker::TypePop
		});
	}

	void RenderGraph::ExtractTexture(RenderGraphTextureRef Src, Texture2** Dst)
	{
		Extractions.push_back(RenderGraphTextureExtraction{ .Src = Src, .Version = Textures[Src].Version, .Dst = Dst });
	}

	bool RenderGraph::CreateHistoryTexture(Texture2** Dst, const TextureDesc2& Desc, const char* DebugName)
	{
		if (*Dst == nullptr || (*Dst)->GetDesc() != Desc)
		{
			TextureDesc2 DescCreate = Desc;
			DescCreate.Usage = DescCreate.Usage | TextureUsage::Sampled;

			// destroy the old one when safe
			if (*Dst != nullptr)
			{
				Device->DestroyTextureDeferred(*Dst);
			}

			*Dst = Device->CreateTexture(DescCreate);
			Device->SetDebugName(*Dst, DebugName);
			TextureInvalidations.push_back(RenderGraphHistoryInvalidation{ .Dst = *Dst });
			return true;
		}

		return false;
	}

	void RenderGraph::Clear()
	{
		PROFILE_CPU(Counter_RenderGraphClear);

		ExecutionHasFinished = false;
		Passes.clear();
		Textures.clear();
		TextureViews.clear();
		Buffers.clear();
		Extractions.clear();
		TextureInvalidations.clear();
		RenderData.ClearDescriptorData();

		// update resources usage flags, destroy previously unused resources
		for (auto& DescPool : TextureResourcePool)
		{
			TexturePool& Pool = DescPool.second;

			for (int i = 0; i < (int)Pool.size(); i++)
			{
				RenderGraphPooledTexture& PooledTexture = Pool[i];

				// unused textures cleanup logic
				if (PooledTexture.UnusedFrames > MaxFramesInFlight)
				{
					Texture2* Texture = Pool[i].Texture.get();

					Log::Message("RenderGraph texture deleted: %ix%ix%i", Texture->GetDesc().Width, Texture->GetDesc().Height, Texture->GetDesc().Depth);
					RemoveProfilingMemory(MemoryCounter_RenderGraphTextures, Texture->GetSize());

					// invalidate related framebuffers and render passes
					InvalidateVulkanFramebuffers(Texture);
					InvalidateVulkanRenderPasses(Texture);

					Device->DestroyTexture(Texture);

					Pool.erase(Pool.begin() + i);
					i--;
				}
				else
				{
					if (!PooledTexture.Used)
						PooledTexture.UnusedFrames++;

					PooledTexture.Used = false;
				}
			}
		}

		for (auto& DescPool : BufferResourcePool)
		{
			BufferPool& Pool = DescPool.second;

			for (int i = 0; i < (int)Pool.size(); i++)
			{
				RenderGraphPooledBuffer& PooledBuffer = Pool[i];

				// unused buffers cleanup logic
				if (PooledBuffer.UnusedFrames > MaxFramesInFlight)
				{
					Buffer* Buffer = Pool[i].Buffer.get();
					
					double Size;
					const char* Suffix = HumanizeBytes(Buffer->GetSize(), Size);

					Log::Message("RenderGraph buffer deleted: %0.2f %s", Size, Suffix);
					RemoveProfilingMemory(MemoryCounter_RenderGraphBuffers, Buffer->GetSize());

					Device->DestroyBuffer(Buffer);

					Pool.erase(Pool.begin() + i);
					i--;
				}
				else
				{
					if (!PooledBuffer.Used)
						PooledBuffer.UnusedFrames++;

					PooledBuffer.Used = false;
				}
			}
		}

		// Peak use of the fixed pool this frame (RenderGraphMemoryPoolSize), including execution.
		SetProfilingMemory(MemoryCounter_RenderGraphAllocatorUsed, Allocator.CurrentOffset);
		Allocator.Clear();
		ExecutionHasFinished = false;
	}

	////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
	// Texture subresource dependency compilation

	namespace
	{
		struct SubresourceAccess
		{
			VkAccessFlags        WriterAccess = 0;
			VkPipelineStageFlags WriterStage  = 0;

			VkAccessFlags        ReaderAccess = 0;
			VkPipelineStageFlags ReaderStages = 0;
			bool                 Written      = false;
		};

		template <typename F>
		void VisitTextureSubresources(const TextureDesc2& Desc, const TextureViewDesc& Range, std::span<SubresourceAccess> States, const F& Function)
		{
			const auto AllAspects = TextureFormatToAspectMaskVk(Desc.Format);
			const auto Aspects    = TextureRangeAspect(Desc.Format, Range.Aspect);
			const u32 Layers = TextureUtils::TextureLayerCount(Desc);
			u32       Plane  = 0;

			for (u32 Aspect = VK_IMAGE_ASPECT_COLOR_BIT; Aspect <= VK_IMAGE_ASPECT_STENCIL_BIT; Aspect <<= 1)
			{
				if (!(AllAspects & Aspect))
				{
					continue;
				}

				if (Aspects & Aspect)
				{
					for (u32 Layer = Range.BaseLayer; Layer < Range.BaseLayer + Range.LayerCount; ++Layer)
					{
						for (u32 Mip = Range.BaseMip; Mip < Range.BaseMip + Range.MipCount; ++Mip)
						{
							Function(States[(size_t(Plane) * Layers + Layer) * Desc.Mips + Mip]);
						}
					}
				}
				++Plane;
			}
		}

		void AppendTextureBarrier(RenderPass& Pass, const RenderPassTextureDependency& Access, VkAccessFlags SourceAccess, VkPipelineStageFlags SourceStages)
		{
			if (SourceStages == 0)
			{
				return;
			}

			for (auto& Barrier : Pass.TextureBarriers)
			{
				if (Barrier.Texture == Access.Texture && Barrier.Range == Access.Range)
				{
					Barrier.Writer.Access |= SourceAccess;
					Barrier.Writer.Stage  |= SourceStages;
					Barrier.Reader.Access |= Access.Access;
					Barrier.Reader.Stage  |= Access.Stage;
					return;
				}
			}

			RenderPassTextureDependency Source = Access;
			Source.Access = SourceAccess;
			Source.Stage  = SourceStages;
			Pass.TextureBarriers.push_back({ Access.Texture, Source, Access, Access.Range });
		}
	}

	void RenderGraph::BuildTextureBarriers()
	{
		RenderGraphDynamicArray<size_t> Offsets(Allocator);
		Offsets.reserve(Textures.size() + 1);
		size_t StateCount = 0;
		for (const auto& Texture : Textures)
		{
			Offsets.push_back(StateCount);
			const auto Format = TextureFormatGetInfo(Texture.Desc.Format);
			const u32 Planes  = Format.HasDepth || Format.HasStencil ? u32(Format.HasDepth) + u32(Format.HasStencil) : 1u;
			StateCount += size_t(Texture.Desc.Mips) * TextureUtils::TextureLayerCount(Texture.Desc) * Planes;
		}
		Offsets.push_back(StateCount);

		RenderGraphDynamicArray<SubresourceAccess> States(Allocator);
		States.resize(StateCount);

		const auto Enumerate = [&](const RenderPassTextureDependency& Access, const auto& Function)
		{
			const size_t Offset = Offsets[Access.Texture];
			VisitTextureSubresources(Textures[Access.Texture].Desc, Access.Range, { States.data() + Offset, Offsets[Access.Texture + 1] - Offset }, Function);
		};

		for (auto& Pass : Passes)
		{
			// Derive all barriers from the state before this pass, allowing reads and writes to disjoint mips in one pass.
			const auto AddBarriers = [&](const RenderPassTextureDependency& Access, bool Write)
			{
				VkAccessFlags SourceAccess = 0;
				VkPipelineStageFlags SourceStages = 0;
				bool UndefinedRead = false;

				Enumerate(Access, [&](const SubresourceAccess& State)
				{
					SourceAccess |= State.WriterAccess;
					SourceStages |= State.WriterStage;
					if (Write)
					{
						SourceAccess |= State.ReaderAccess;
						SourceStages |= State.ReaderStages;
					}
					UndefinedRead |= !Write && !State.Written && !Textures[Access.Texture].bExternal;
				});

				if (UndefinedRead)
				{
					Log::Error("RenderGraph Validation: pass %s reads an unwritten subresource of %s", Pass.Name, Textures[Access.Texture].DebugName.c_str());
				}

				AppendTextureBarrier(Pass, Access, SourceAccess, SourceStages);
			};

			for (const auto& Read : Pass.Dependencies.TextureReadResources)
			{
				AddBarriers(Read, false);
			}
			for (const auto& Write : Pass.Dependencies.TextureWriteResources)
			{
				AddBarriers(Write, true);
			}

			for (const auto& Read : Pass.Dependencies.TextureReadResources)
			{
				Enumerate(Read, [&](SubresourceAccess& State)
				{
					State.ReaderAccess |= Read.Access;
					State.ReaderStages |= Read.Stage;
				});
			}
			for (const auto& Write : Pass.Dependencies.TextureWriteResources)
			{
				Enumerate(Write, [&](SubresourceAccess& State)
				{
					State.WriterAccess = Write.Access;
					State.WriterStage  = Write.Stage;
					State.ReaderAccess = 0;
					State.ReaderStages = 0;
					State.Written      = true;
				});
			}
		}
	}

	void RenderGraph::Build()
	{
		PROFILE_CPU(Counter_RenderGraphBuild);
		// TODO: topological sort and graph reordering

		// virtual resources allocation on build
		for (auto& Texture : Textures)
		{
			AllocateTexture(Texture);
		}

		for (auto& Buffer : Buffers)
		{
			AllocateBuffer(Buffer);
		}

		const auto UpdateTextureLifetime = [](RenderGraphTexture& Texture, RenderGraphPassId PassId) {
			if (PassId < Texture.FirstUsage) Texture.FirstUsage = PassId;
			if (PassId > Texture.LastUsage)  Texture.LastUsage  = PassId;
		};

		const auto UpdateBufferLifetime = [](RenderGraphBuffer& Buffer, RenderGraphPassId PassId) {
			if (PassId < Buffer.FirstUsage) Buffer.FirstUsage = PassId;
			if (PassId > Buffer.LastUsage)  Buffer.LastUsage  = PassId;
		};

		// derive lifetime information about resources
		// assuming that Passes is topologically sorted
		for (auto& Pass : Passes)
		{
			for (const auto& Read : Pass.Dependencies.TextureReadResources)
			{
				auto& GraphTexture = Textures[Read.Texture];

				// update resource lifetime
				UpdateTextureLifetime(GraphTexture, Pass.Id);

				// update resource consumers
				GraphTexture.Readers.push_back(Pass.Id);
			}

			for (const auto& Read : Pass.Dependencies.BufferReadResources)
			{
				auto& GraphBuffer = Buffers[Read.Buffer];

				// update resource lifetime
				UpdateBufferLifetime(GraphBuffer, Pass.Id);

				// update resource consumers
				GraphBuffer.Readers.push_back(Pass.Id);
			}

			for (const auto& Write : Pass.Dependencies.TextureWriteResources)
			{
				auto& GraphTexture = Textures[Write.Texture];

				// update resource lifetime
				UpdateTextureLifetime(GraphTexture, Pass.Id);

				// update resource producer
				if (GraphTexture.Writer == -1)
				{
					GraphTexture.Writer = Pass.Id;
				}
				else
				{
					// TODO: proper validation
					// Log::Error("RenderGraph Validation: Texture %s can have only one producer, %s writes over it, was written in %s before",
					// 	GraphTexture.DebugName.c_str(), Pass.Name.c_str(), Passes[GraphTexture.Writer].Name.c_str());
				}
			}

			for (const auto& Write : Pass.Dependencies.BufferWriteResources)
			{
				auto& GraphBuffer = Buffers[Write.Buffer];

				// update resource lifetime
				UpdateBufferLifetime(GraphBuffer, Pass.Id);

				// update resource producer
				if (GraphBuffer.Writer == -1)
				{
					GraphBuffer.Writer = Pass.Id;
				}
				else
				{
					// TODO: proper validation
					// Log::Error("RenderGraph Validation: Buffer %s can have only one producer, %s writes over it, was written in %s before",
					// 	GraphBuffer.DebugName.c_str(), Pass.Name.c_str(), Passes[GraphBuffer.Writer].Name.c_str());
				}
			}
		}

		// Validate resources
		for (auto& Texture : Textures)
		{
			// it is illegal to read from a resource that hasn't been written before
			if (Texture.Readers.size() > 0 && Texture.Writer == -1 && !Texture.bExternal)
			{
				Log::Error("RenderGraph Validation: Texture %s is being read but no passes have ever written to it", Texture.DebugName.c_str());
			}
		}

		for (auto& Buffer : Buffers)
		{
			// it is illegal to read from a resource that hasn't been written before
			if (Buffer.Readers.size() > 0 && Buffer.Writer == -1 && !Buffer.bExternal)
			{
				Log::Error("RenderGraph Validation: Buffer %s is being read but no passes have ever written to it", Buffer.DebugName.c_str());
			}
		}

		BuildTextureBarriers();

		for (auto& Pass : Passes)
		{
			for (const auto& Read : Pass.Dependencies.BufferReadResources)
			{
				if (Read.Version < 0)
				{
					continue;
				}

				for (int WriterPassId = Pass.Id - 1; WriterPassId >= 0; WriterPassId--)
				{
					const auto& WriterPass = Passes[WriterPassId];
					bool bFoundWriter = false;

					for (const auto& WriterPassWrite : WriterPass.Dependencies.BufferWriteResources)
					{
						if (WriterPassWrite.Buffer == Read.Buffer && WriterPassWrite.Version == Read.Version)
						{
							Pass.BufferBarriers.push_back(RenderGraphBufferBarrier { Read.Buffer, WriterPassWrite, Read });
							bFoundWriter = true;
							break;
						}
					}

					if (bFoundWriter)
					{
						break;
					}
				}
			}
		}

		// test: dump resources lifetime information, TODO: expose into debug dump
		#if 0
		for (auto& Texture : Textures)
		{
			printf("Texture lifetime: %s lives between %s and %s\n", Texture.DebugName.c_str(), Passes[Texture.FirstUsage].Name.c_str(), Passes[Texture.LastUsage].Name.c_str());
		}

		for (auto& Buffer : Buffers)
		{
			printf("Buffer lifetime: %s lives between %s and %s\n", Buffer.DebugName.c_str(), Passes[Buffer.FirstUsage].Name.c_str(), Passes[Buffer.LastUsage].Name.c_str());
		}
		#endif

		// test: dump scheduling and barriers information, TODO: expose into debug dump
		#if 0
		{
			printf("RenderGraph Scheduling: ");
			for (auto& Pass : Passes)
			{
				printf("%s (texture barriers:", Pass.Name.c_str());
				for (auto& Barrier : Pass.TextureBarriers)
				{
					printf(" %s_v%i,", Textures[Barrier.Texture].DebugName.c_str(), Barrier.Reader.Version);
				}
				printf("),");

				printf(" (buffer barriers:");
				for (auto& Barrier : Pass.BufferBarriers)
				{
					printf(" %s_v%i,", Buffers[Barrier.Buffer].DebugName.c_str(), Barrier.Reader.Version);
				}
				printf("),");
			}
			printf("\n");
		}
		#endif

		// some vulkan-specific stuff for renderpasses
		for (RenderPass& Pass : Passes)
		{
			if (Pass.Type == RenderGraphPassType::Raster)
			{
				if (Pass.Parameters.ViewportSize == iVector2(-1))
				{
					Pass.Parameters.ViewportSize = RenderData.DefaultViewportSize;
				}

				RenderGraphPassParametersRHI RHIParams;

				// convert Pass.Parameters into RHIParams
				{
					RHIParams.Size = Pass.Parameters.ViewportSize;

					for (auto& ColorAttachment : Pass.Parameters.ColorAttachments)
					{
						if (ColorAttachment)
						{
							TextureView*  View   = ResolveTextureView(ColorAttachment->View);
							TextureFormat Format = View->GetTexture()->GetDesc().Format;

							RHIParams.AttachmentDescs[RHIParams.NumUsedAttachments] = AttachmentDesc(AttachmentType::Color, ColorAttachment->LoadOp, Format);
							RHIParams.AttachmentViews[RHIParams.NumUsedAttachments] = View;
							RHIParams.NumUsedAttachments++;
						}
					}

					if (Pass.Parameters.DepthStencilAttachment)
					{
						auto Attachment = Pass.Parameters.DepthStencilAttachment;
						TextureView* View = ResolveTextureView(Attachment->View);

						RHIParams.AttachmentDescs[RHIParams.NumUsedAttachments] = AttachmentDesc(AttachmentType::DepthStencil, Attachment->LoadOp, View->GetTexture()->GetDesc().Format);
						RHIParams.AttachmentViews[RHIParams.NumUsedAttachments] = View;
						RHIParams.NumUsedAttachments++;
					}
				}

				if (RHIParams.NumUsedAttachments > 0)
				{
					RHIParams.Layers = TextureUtils::TextureLayerCount(RHIParams.AttachmentViews[0]->GetTextureDesc());
					for (int i = 0; i < RHIParams.NumUsedAttachments; ++i)
					{
						const auto& Desc = RHIParams.AttachmentViews[i]->GetTextureDesc();
						COLUMBUS_ASSERT_MESSAGE(Desc.Width >= u32(RHIParams.Size.X) && Desc.Height >= u32(RHIParams.Size.Y), "Attachment mip is smaller than the viewport");
						RHIParams.Layers = std::min(RHIParams.Layers, TextureUtils::TextureLayerCount(Desc));
					}
				}

				Pass.VulkanRenderPass = Pass.Parameters.ExternalRenderPass == NULL ? GetOrCreateVulkanRenderPass(RHIParams) : Pass.Parameters.ExternalRenderPass;
				Pass.VulkanFramebuffer = GetOrCreateVulkanFramebuffer(RHIParams, Pass.VulkanRenderPass);
			}
		}

		// update CPU memory stats
		SetProfilingMemory(MemoryCounter_RenderGraphCPU, 0);
		AddProfilingMemory(MemoryCounter_RenderGraphCPU, Passes.size() * sizeof(RenderPass));
		AddProfilingMemory(MemoryCounter_RenderGraphCPU, Textures.size() * sizeof(RenderGraphTexture));
		AddProfilingMemory(MemoryCounter_RenderGraphCPU, TextureViews.size() * sizeof(RenderGraphTextureView));
		AddProfilingMemory(MemoryCounter_RenderGraphCPU, Buffers.size() * sizeof(RenderGraphBuffer));
		AddProfilingMemory(MemoryCounter_RenderGraphCPU, Extractions.size() * sizeof(RenderGraphTextureExtraction));
		AddProfilingMemory(MemoryCounter_RenderGraphCPU, TextureInvalidations.size() * sizeof(RenderGraphHistoryInvalidation));
		AddProfilingMemory(MemoryCounter_RenderGraphCPU, MarkersStack.size() * sizeof(RenderGraphMarker));
		AddProfilingMemory(MemoryCounter_RenderGraphCPU, sizeof(RenderGraphData));
		AddProfilingMemory(MemoryCounter_RenderGraphCPU, Allocator.GetTotalAllocated());

		SetProfilingMemory(MemoryCounter_RenderGraphAllocatorWaste, Allocator.CurrentOffset - Allocator.AttemptsToDeallocate);
	}

	RenderGraphExecuteResults RenderGraph::Execute(const RenderGraphExecuteParameters& Parameters)
	{
		RenderData.CurrentPerFrameData = (RenderData.CurrentPerFrameData + 1) % MaxFramesInFlight;
		RenderData.ClearDescriptorData();
		auto& PerFrameData = RenderData.PerFrameData[RenderData.CurrentPerFrameData];
		PerFrameData.CurrentCmdBuffer = -1;

		assert(Parameters.DefaultViewportSize.X > 0 && Parameters.DefaultViewportSize.Y > 0);
		RenderData.DefaultViewportSize = Parameters.DefaultViewportSize;

		PerFrameData.FirstSemaphore = Parameters.WaitSemaphore;

		// TODO: refactor that mechanism
		// TODO: move to GPUScene
		if (Scene)
		{
			EnsureGPUSceneTextureDescriptorSets(RenderData, Device, Scene);
			for (int i = 0; i < Scene->Textures.Size(); i++)
			{
				Texture2*    Texture = Scene->Textures[i];
				TextureView* View    = Device->GetDefaultTextureView(Texture);
				Sampler*     Sampler = Device->GetStaticSampler(SamplerDesc::Create(TextureFilter2::Linear, Texture->ImportSettings.AddressMode));

				Device->UpdateDescriptorSet(RenderData.GPUSceneData.TextureSet, 0, i, View, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, Sampler);
				Device->UpdateDescriptorSet(RenderData.GPUSceneData.TextureSetNonCombined, 0, i, View);
			}
		}

		Build();

		PROFILE_CPU(Counter_RenderGraphExecute);

		int CmdBufferSubmissions = 1;
		for (RenderPass& Pass : Passes)
		{
			if (Pass.Parameters.SubmitBeforeExecution)
			{
				CmdBufferSubmissions++;
			}
		}
		// CmdBufferSubmissions - 1 == number of in-between semaphores

		auto CommandBuffer = PerFrameData.GetNextCommandBuffer(Device);
		auto WaitSemaphore = PerFrameData.GetPreviousSemaphore(Device, CmdBufferSubmissions);
		auto SignalSemaphore = PerFrameData.GetNextSemaphore(Device, CmdBufferSubmissions);

		// TODO: multithreaded rendering
		RenderGraphContext Context{NULL, -1, Device, Scene, CommandBuffer, RenderData, *this};
		CommandBuffer->Reset();
		CommandBuffer->Begin();

		// TODO: move profiler calls out from rendergraph
		ProfileMarkerGPU GpuTimeMarker(&GpuCounter_RenderGraphFrame);
		Context.Device->_Profiler.Reset(CommandBuffer);
		Context.Device->_Profiler.BeginProfileCounter(GpuTimeMarker, CommandBuffer);

		auto EvaluateMarker = [this, &CommandBuffer]()
		{
			RenderGraphMarker Marker = MarkersStack.front();
			switch (Marker.Type)
			{
				case RenderGraphMarker::TypePush: CommandBuffer->BeginDebugMarker(Marker.Marker); break;
				case RenderGraphMarker::TypePop:  CommandBuffer->EndDebugMarker(); break;
				default: COLUMBUS_ASSERT_MESSAGE(false, "Invalid marker"); break;
			}
			MarkersStack.pop();
		};

		// Join accesses from earlier submissions before reusing pooled images. Within this graph, barriers are range-aware.
		VkMemoryBarrier PreviousFrame{};
		PreviousFrame.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
		PreviousFrame.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
		PreviousFrame.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
		vkCmdPipelineBarrier(CommandBuffer->_CmdBuf, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &PreviousFrame, 0, nullptr, 0, nullptr);

		for (auto& Texture : Textures)
		{
			if (static_cast<TextureVulkan*>(Texture.Texture.get())->GetLayout() != VK_IMAGE_LAYOUT_GENERAL)
			{
				CommandBuffer->TransitionImageLayout(Texture.Texture.get(), VK_IMAGE_LAYOUT_GENERAL);
			}
		}

		// history invalidations
		if (TextureInvalidations.size() > 0)
		{
			CommandBuffer->BeginDebugMarker("History Invalidations");
			for (RenderGraphHistoryInvalidation& Invalidation : TextureInvalidations)
			{
				if (static_cast<TextureVulkan*>(Invalidation.Dst)->GetLayout() != VK_IMAGE_LAYOUT_GENERAL)
				{
					CommandBuffer->TransitionImageLayout(Invalidation.Dst, VK_IMAGE_LAYOUT_GENERAL);
				}
				CommandBuffer->MemsetTexture(Invalidation.Dst, Vector4(0, 0, 0, 0));
			}

			// History initialization occurs outside the pass list; expose its transfer writes to the first consumers.
			VkMemoryBarrier Initialized = PreviousFrame;
			Initialized.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
			vkCmdPipelineBarrier(CommandBuffer->_CmdBuf, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &Initialized, 0, nullptr, 0, nullptr);
			CommandBuffer->EndDebugMarker();
		}

		// graph execution
		for (auto& Pass : Passes)
		{
			if (Pass.Parameters.SubmitBeforeExecution)
			{
				CommandBuffer->End();

				Device->Submit(CommandBuffer, nullptr, WaitSemaphore ? 1 : 0, WaitSemaphore ? &WaitSemaphore : nullptr, 1, &SignalSemaphore);

				CommandBuffer = PerFrameData.GetNextCommandBuffer(Device);
				WaitSemaphore = PerFrameData.GetPreviousSemaphore(Device, CmdBufferSubmissions);
				SignalSemaphore = PerFrameData.GetNextSemaphore(Device, CmdBufferSubmissions);

				Context.CommandBuffer = CommandBuffer;
				CommandBuffer->Reset();
				CommandBuffer->Begin();
			}

			Context.CurrentPass = Pass.Id;

			while (!MarkersStack.empty() && MarkersStack.front().PassId == Pass.Id)
			{
				EvaluateMarker();
			}

			for (RenderPassTextureDependency& TexWrite : Pass.Dependencies.TextureWriteResources)
			{
				Textures[TexWrite.Texture].CurrentVersion++;
			}

			for (RenderPassBufferDependency& BufWrite : Pass.Dependencies.BufferWriteResources)
			{
				Buffers[BufWrite.Buffer].CurrentVersion++;
			}

			// pass marker
			CommandBuffer->BeginDebugMarker(Pass.Name);

			// issue barriers for this pass
			for (const auto& Barrier : Pass.TextureBarriers)
			{
				const RenderGraphTexture& GraphTexture = Textures[Barrier.Texture];

				TextureVulkan* Texture = static_cast<TextureVulkan*>(GraphTexture.Texture.get());

				VkImageMemoryBarrier VkBarrier;
				VkBarrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
				VkBarrier.pNext = nullptr;
				VkBarrier.srcAccessMask = Barrier.Writer.Access;
				VkBarrier.dstAccessMask = Barrier.Reader.Access;
				VkBarrier.oldLayout = Texture->GetLayout();
				VkBarrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
				VkBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				VkBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				VkBarrier.image = Texture->_Image;
				VkBarrier.subresourceRange.aspectMask = TextureRangeAspect(Texture->GetDesc().Format, Barrier.Range.Aspect);
				VkBarrier.subresourceRange.baseMipLevel = Barrier.Range.BaseMip;
				VkBarrier.subresourceRange.levelCount = Barrier.Range.MipCount;
				VkBarrier.subresourceRange.baseArrayLayer = Barrier.Range.BaseLayer;
				VkBarrier.subresourceRange.layerCount = Barrier.Range.LayerCount;

				vkCmdPipelineBarrier(CommandBuffer->_CmdBuf, Barrier.Writer.Stage, Barrier.Reader.Stage, 0,
					0, 0, // memory barrier
					0, 0, // buffer memory barrier
					1, (VkImageMemoryBarrier*)&VkBarrier);

				Texture->_Layout = VK_IMAGE_LAYOUT_GENERAL; // TODO: proper tracking system
			}

			for (const auto& Barrier : Pass.BufferBarriers)
			{
				const RenderGraphBuffer& GraphBuffer = Buffers[Barrier.Buffer];

				BufferVulkan* Buffer = static_cast<BufferVulkan*>(GraphBuffer.Buffer.get());

				VkBufferMemoryBarrier VkBarrier;
				VkBarrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
				VkBarrier.pNext = nullptr;
				VkBarrier.srcAccessMask = Barrier.Writer.Access;
				VkBarrier.dstAccessMask = Barrier.Reader.Access;
				VkBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				VkBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				VkBarrier.buffer = Buffer->_Buffer;
				VkBarrier.offset = 0; // TODO?
				VkBarrier.size = GraphBuffer.Desc.Size;

				vkCmdPipelineBarrier(CommandBuffer->_CmdBuf, Barrier.Writer.Stage, Barrier.Reader.Stage, 0,
					0, 0, // memory barrier
					1, &VkBarrier, // buffer memory barrier
					0, 0  // image memory barrier
				);
			}

			if (Pass.Type == RenderGraphPassType::Raster)
			{
				fixed_vector<VkClearValue, 16> ClearValues;
				for (const auto& Attachment : Pass.Parameters.ColorAttachments)
				{
					if (Attachment && Attachment->LoadOp == AttachmentLoadOp::Clear)
					{
						ClearValues.push_back(AttachmentClearValueToVk(Attachment->ClearValue, false));
					}
				}

				if (Pass.Parameters.DepthStencilAttachment && Pass.Parameters.DepthStencilAttachment->LoadOp == AttachmentLoadOp::Clear)
				{
					ClearValues.push_back(AttachmentClearValueToVk(Pass.Parameters.DepthStencilAttachment->ClearValue, true));
				}

				Context.VulkanRenderPass = Pass.VulkanRenderPass;

				// TODO: resize, extent
				VkRect2D PassRect {
					.offset { .x = 0, .y = 0 },
					.extent {
						.width = (u32)Pass.Parameters.ViewportSize.X,
						.height = (u32)Pass.Parameters.ViewportSize.Y,
					},
				};

				CommandBuffer->BeginRenderPass(Pass.VulkanRenderPass, PassRect, Pass.VulkanFramebuffer, (u32)ClearValues.size(), ClearValues.data());
				CommandBuffer->SetViewport(0, 0, (float)Pass.Parameters.ViewportSize.X, (float)Pass.Parameters.ViewportSize.Y, 0, 1);
				CommandBuffer->SetScissor(0, 0, (u32)Pass.Parameters.ViewportSize.X, (u32)Pass.Parameters.ViewportSize.Y);
				Pass.ExecutionFunc(Context);
				CommandBuffer->EndRenderPass();

				{
					// raster pass transitions attachments layouts
					// TODO: better system?
					for (auto& Attachment : Pass.Parameters.ColorAttachments)
					{
						if (Attachment && Textures[Attachment->Texture].Texture)
						{
							TextureVulkan* Texture = static_cast<TextureVulkan*>(Textures[Attachment->Texture].Texture.get());
							if (Texture != nullptr)
							{
								Texture->_Layout = VK_IMAGE_LAYOUT_GENERAL;
							}
						}
					}

					if (Pass.Parameters.DepthStencilAttachment)
					{
						TextureVulkan* Texture = static_cast<TextureVulkan*>(Textures[Pass.Parameters.DepthStencilAttachment->Texture].Texture.get());
						if (Texture != nullptr)
						{
							Texture->_Layout = VK_IMAGE_LAYOUT_GENERAL;
						}
					}
				}
			}
			else
			{
				Pass.ExecutionFunc(Context);
			}

			// pass marker
			CommandBuffer->EndDebugMarker();
		}

		// evaluate all last markers
		while (!MarkersStack.empty())
		{
			EvaluateMarker();
		}

		// extractions
		CommandBuffer->BeginDebugMarker("Extract");
		for (RenderGraphTextureExtraction& Extraction : Extractions)
		{
			if (Extraction.Version == Textures[Extraction.Src].CurrentVersion)
			{
				CommandBuffer->BeginDebugMarker(Textures[Extraction.Src].DebugName.c_str());

				if (*Extraction.Dst == nullptr || (*Extraction.Dst != nullptr && (*Extraction.Dst)->GetDesc() != Textures[Extraction.Src].Desc))
				{
					// TODO: move to allocation phase?
					// TODO: resize invalidation
					if (*Extraction.Dst != nullptr)
					{
						Device->DestroyTextureDeferred(*Extraction.Dst);
					}
					*Extraction.Dst = Device->CreateTexture(Textures[Extraction.Src].Desc);
				}

				iVector3 Size = { (int)Textures[Extraction.Src].Desc.Width, (int)Textures[Extraction.Src].Desc.Height, (int)Textures[Extraction.Src].Desc.Depth };

				auto SrcLayout = static_cast<TextureVulkan*>(Textures[Extraction.Src].Texture.get())->GetLayout();
				auto DstLayout = static_cast<TextureVulkan*>(*Extraction.Dst)->GetLayout();

				// TODO: layout management
				CommandBuffer->TransitionImageLayout(Textures[Extraction.Src].Texture.get(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
				CommandBuffer->TransitionImageLayout(*Extraction.Dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
				CommandBuffer->CopyImage(Textures[Extraction.Src].Texture.get(), *Extraction.Dst, {}, {}, Size);
				CommandBuffer->TransitionImageLayout(Textures[Extraction.Src].Texture.get(), SrcLayout);
				//CommandBuffer->TransitionImageLayout(*Extraction.Dst, DstLayout);
				CommandBuffer->TransitionImageLayout(*Extraction.Dst, VK_IMAGE_LAYOUT_GENERAL);
				CommandBuffer->EndDebugMarker();
			}
		}
		CommandBuffer->EndDebugMarker();

		Context.Device->_Profiler.EndProfileConter(GpuTimeMarker, CommandBuffer);
		CommandBuffer->End();
		Device->Submit(CommandBuffer, Parameters.SignalFence, WaitSemaphore ? 1 : 0, WaitSemaphore ? &WaitSemaphore : nullptr, 1, &SignalSemaphore);

		RenderGraphExecuteResults Result;
		Result.FinishSemaphore = SignalSemaphore;

		ExecutionHasFinished = true;

		return Result;
	}

	std::string RenderGraph::ExportGraphviz()
	{
		// TODO: colour-mark nodes

		std::string Result;

		Result += "digraph G {\n";

		for (const auto& Pass : Passes)
		{
			Result += std::string(Pass.Name) + " [shape=circle]\n";
		}

		for (const auto& Texture : Textures)
		{
			for (int Version = 0; Version <= Texture.Version; Version++)
			{
				Result += Texture.DebugName + "_v" + std::to_string(Version) + " [shape=box]\n";
			}
		}

		for (const auto& Buffer : Buffers)
		{
			for (int Version = 0; Version <= Buffer.Version; Version++)
			{
				Result += Buffer.DebugName + + "_v" + std::to_string(Version) + " [shape=box]\n";
			}
		}

		for (const auto& Pass : Passes)
		{
			for (const auto& Read : Pass.Dependencies.TextureReadResources)
			{
				Result += Textures[Read.Texture].DebugName + "_v" + std::to_string(Read.Version) + " -> " + Pass.Name + "\n";
			}

			for (const auto& Read : Pass.Dependencies.BufferReadResources)
			{
				Result += Buffers[Read.Buffer].DebugName + "_v" + std::to_string(Read.Version) + " -> " + Pass.Name + "\n";
			}

			for (const auto& Write : Pass.Dependencies.TextureWriteResources)
			{
				Result += std::string(Pass.Name) + " -> " + Textures[Write.Texture].DebugName + "_v" + std::to_string(Write.Version) + "\n";
			}

			for (const auto& Write : Pass.Dependencies.BufferWriteResources)
			{
				Result += std::string(Pass.Name) + " -> " + Buffers[Write.Buffer].DebugName + "_v" + std::to_string(Write.Version) + "\n";
			}
		}

		Result += "}\n";

		return Result;
	}

	void RenderGraph::PrintDebugInformation()
	{
		// TODO
	}

	void RenderGraph::GetDebugInformation(RenderGraphDebugInformation& Info)
	{
		Info.Passes = Passes;
		Info.Textures = Textures;
		Info.Buffers = Buffers;
	}

	VkRenderPass RenderGraph::GetOrCreateVulkanRenderPass(RenderGraphPassParametersRHI& AttachmentParams)
	{
		for (const auto& ParamsPassPair : VulkanRenderPasses)
		{
			if (ParamsPassPair.first.EqualsDescs(AttachmentParams))
				return ParamsPassPair.second;
		}

		Log::Message("Call: CreateRenderPass");

		std::pair<RenderGraphPassParametersRHI, VkRenderPass> NewPair = {
			AttachmentParams,
			Device->CreateRenderPass(std::span<AttachmentDesc>(AttachmentParams.AttachmentDescs, AttachmentParams.NumUsedAttachments))
		};

		VulkanRenderPasses.push_back(NewPair);
		return NewPair.second;
	}

	VkFramebuffer RenderGraph::GetOrCreateVulkanFramebuffer(RenderGraphPassParametersRHI& AttachmentParams, VkRenderPass RenderPassVulkan)
	{
		for (const auto& ParamsFramebufferPair : VulkanFramebuffers)
		{
			if (ParamsFramebufferPair.first.EqualsDescsAndTexturesAndSize(AttachmentParams))
				return ParamsFramebufferPair.second;
		}

		Log::Message("Call: CreateFramebuffer: %ix%i", AttachmentParams.Size.X, AttachmentParams.Size.Y);

		std::pair<RenderGraphPassParametersRHI, VkFramebuffer> NewPair = {
			AttachmentParams,
			Device->CreateFramebuffer(RenderPassVulkan, AttachmentParams.Size, std::span<TextureView*>(AttachmentParams.AttachmentViews, AttachmentParams.NumUsedAttachments), AttachmentParams.Layers)
		};

		VulkanFramebuffers.push_back(NewPair);
		return NewPair.second;
	}

	void RenderGraph::InvalidateVulkanFramebuffers(Texture2* TextureBeingDeleted)
	{
		for (int i = 0; i < (int)VulkanFramebuffers.size(); i++)
		{
			const auto& ParamsFramebufferPair = VulkanFramebuffers[i];

			bool Found = false;

			for (int j = 0; j < (int)ParamsFramebufferPair.first.NumUsedAttachments; j++)
			{
				if (ParamsFramebufferPair.first.AttachmentViews[j]->GetTexture() == TextureBeingDeleted)
				{
					Found = true;
				}
			}

			if (Found)
			{
				Log::Message("Invalidation: DestroyFramebuffer");

				Device->DestroyFramebufferDeferred(ParamsFramebufferPair.second);
				VulkanFramebuffers.erase(VulkanFramebuffers.begin() + i);
				i--;
			}
		}
	}

	void RenderGraph::InvalidateVulkanRenderPasses(Texture2* TextureBeingDeleted)
	{
		for (int i = 0; i < (int)VulkanRenderPasses.size(); i++)
		{
			const auto& ParamsRenderPassPair = VulkanRenderPasses[i];

			bool Found = false;


			for (int j = 0; j < (int)ParamsRenderPassPair.first.NumUsedAttachments; j++)
			{
				if (ParamsRenderPassPair.first.AttachmentViews[j]->GetTexture() == TextureBeingDeleted)
				{
					Found = true;
				}
			}

			if (Found)
			{
				Log::Message("Invalidation: DestroyRenderPass");

				Device->DestroyRenderPassDeferred(ParamsRenderPassPair.second);
				VulkanRenderPasses.erase(VulkanRenderPasses.begin() + i);
				i--;
			}
		}
	}

}
