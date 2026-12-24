#include "CommandBufferVulkan.h"
#include "Graphics/GPUResources.h"
#include "Graphics/BLASSystem.h"
#include "Graphics/StreamingSystem.h"

#include "Common/Image/Image.h"
#include "Core/Assert.h"
#include "Core/CVar.h"
#include "Core/fixed_vector.h"
#include "Graphics/Core/GraphicsCore.h"
#include "Graphics/Vulkan/AccelerationStructureVulkan.h"
#include "Graphics/Vulkan/Common.h"
#include "Profiling/Profiling.h"
#include "System/Log.h"
#include "TypeConversions.h"
#include "DeviceVulkan.h"

#include "Counters.h"
#include "PipelinesVulkan.h"
#include "BufferVulkan.h"
#include "TextureVulkan.h"
#include "QueryPoolVulkan.h"

#include <Graphics/ShaderCache.h>
#include <Graphics/ShaderHotReload.h>

#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <vulkan/vulkan.h>
#include <vulkan/vulkan.hpp>
#include <vulkan/vulkan_core.h>

#define VMA_IMPLEMENTATION
#include <Lib/VulkanMemoryAllocator/include/vk_mem_alloc.h>

IMPLEMENT_MEMORY_PROFILING_COUNTER("Buffers", PROFILING_CATEGORY_VULKAN_LOW_LEVEL, MemoryCounter_Vulkan_AllocatedBuffers);

static ConsoleVariable<int> CVar_Anisotropy("r.Anisotropy", "Anisotropic filtering of material textures: 1 (off), 2, 4, 8 or 16; clamped to what the GPU supports", 8);
IMPLEMENT_MEMORY_PROFILING_COUNTER("Host-visible buffers", PROFILING_CATEGORY_VULKAN_LOW_LEVEL, MemoryCounter_Vulkan_AllocatedHostVisibleBuffers);
IMPLEMENT_MEMORY_PROFILING_COUNTER("Images", PROFILING_CATEGORY_VULKAN_LOW_LEVEL, MemoryCounter_Vulkan_AllocatedImages);

IMPLEMENT_CPU_PROFILING_COUNTER("Submit Time", PROFILING_CATEGORY_VULKAN_LOW_LEVEL, CpuCounter_Vulkan_SubmitTime, true);
IMPLEMENT_CPU_PROFILING_COUNTER("QueueWaitIdle Time", PROFILING_CATEGORY_VULKAN_LOW_LEVEL, CpuCounter_Vulkan_QueueWaitIdleTime, true);
IMPLEMENT_CPU_PROFILING_COUNTER("Fence Wait Time", PROFILING_CATEGORY_VULKAN_LOW_LEVEL, CpuCounter_Vulkan_FenceWaitTime, true);
IMPLEMENT_CPU_PROFILING_COUNTER("AcquireImage Time", PROFILING_CATEGORY_VULKAN_LOW_LEVEL, CpuCounter_Vulkan_AcquireImageTime, true);
IMPLEMENT_CPU_PROFILING_COUNTER("Present Time", PROFILING_CATEGORY_VULKAN_LOW_LEVEL, CpuCounter_Vulkan_PresentTime, true);

IMPLEMENT_COUNTING_PROFILING_COUNTER("Buffers count", PROFILING_CATEGORY_VULKAN_LOW_LEVEL, CountingCounter_Vulkan_Buffers, false);
IMPLEMENT_COUNTING_PROFILING_COUNTER("CBuffers count", PROFILING_CATEGORY_VULKAN_LOW_LEVEL, CountingCounter_Vulkan_CBuffers, false);
IMPLEMENT_COUNTING_PROFILING_COUNTER("Images count", PROFILING_CATEGORY_VULKAN_LOW_LEVEL, CountingCounter_Vulkan_Images, false);
IMPLEMENT_COUNTING_PROFILING_COUNTER("Pipeline layouts count", PROFILING_CATEGORY_VULKAN_LOW_LEVEL, CountingCounter_Vulkan_PipelineLayouts, false);
IMPLEMENT_COUNTING_PROFILING_COUNTER("Descriptor sets count", PROFILING_CATEGORY_VULKAN_LOW_LEVEL, CountingCounter_Vulkan_DescriptorSets, false);
IMPLEMENT_COUNTING_PROFILING_COUNTER("Render passes count", PROFILING_CATEGORY_VULKAN_LOW_LEVEL, CountingCounter_Vulkan_RenderPasses, false);
IMPLEMENT_COUNTING_PROFILING_COUNTER("Framebuffers count", PROFILING_CATEGORY_VULKAN_LOW_LEVEL, CountingCounter_Vulkan_Framebuffers, false);

ConsoleVariable<bool> RayTracing_CVar("r.RayTracing", "Controls whether ray tracing features are supported", true);

namespace Columbus
{

	void CBufferPoolVulkan::BeginFrame()
	{
		CurrentFrame = (CurrentFrame + 1) % MaxFramesInFlight;
		for (auto& entry : Pool[CurrentFrame])
			entry.Used = false;
	}

	DeviceVulkan::DeviceVulkan(VkPhysicalDevice PhysicalDevice, VkInstance Instance) :
		_PhysicalDevice(PhysicalDevice), _Instance(Instance)
	{
		ShaderCache = std::make_unique<Columbus::ShaderCache>();
		ShaderHotReload = std::make_unique<Columbus::ShaderHotReload>();

		VkFunctions.LoadFunctions(Instance);

		_AccelerationStructureFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR;
		_AccelerationStructureFeatures.pNext = nullptr;
		_RayTracingFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR;
		_RayTracingFeatures.pNext = &_AccelerationStructureFeatures;
		//_RayQueryFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR;
		//_RayQueryFeatures.pNext = &_RayTracingFeatures;

		_Vulkan12Features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
		_Vulkan12Features.pNext = ENABLE_RAY_TRACING ? &_RayTracingFeatures : nullptr;
		_DeviceFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
		_Vulkan11Features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
		_Vulkan11Features.pNext = &_Vulkan12Features;
		_IndexTypeUint8Features = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INDEX_TYPE_UINT8_FEATURES_KHR };
		_IndexTypeUint8Features.pNext = &_Vulkan11Features;
		_DeviceFeatures.pNext = &_IndexTypeUint8Features;

		vkGetPhysicalDeviceFeatures2(PhysicalDevice, &_DeviceFeatures);

		// Only enable the Vulkan 1.1 feature required by native SHaRC buffer storage.
		const VkBool32 StorageBuffer16BitAccess = _Vulkan11Features.storageBuffer16BitAccess;
		_Vulkan11Features = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES };
		_Vulkan11Features.pNext = &_Vulkan12Features;
		_Vulkan11Features.storageBuffer16BitAccess = StorageBuffer16BitAccess;

		_RayTracingProperties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_PROPERTIES_KHR;
		_RayTracingProperties.pNext = nullptr;
		_DeviceProperties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
		_DeviceProperties.pNext = ENABLE_RAY_TRACING ? &_RayTracingProperties : nullptr;

		vkGetPhysicalDeviceProperties2(PhysicalDevice, &_DeviceProperties);
		vkGetPhysicalDeviceMemoryProperties(PhysicalDevice, &_MemoryProperties);

		// logic if features are enabled/disabled
		COLUMBUS_ASSERT(_Vulkan12Features.descriptorIndexing); // non-uniform descriptor indexing
		COLUMBUS_ASSERT(_Vulkan12Features.descriptorBindingPartiallyBound);
		COLUMBUS_ASSERT(_Vulkan12Features.descriptorBindingUpdateUnusedWhilePending); // shared bindless set, see GPUResources
		COLUMBUS_ASSERT(_Vulkan12Features.bufferDeviceAddress);
		COLUMBUS_ASSERT(_Vulkan12Features.drawIndirectCount); // GPU-driven cluster draws
		COLUMBUS_ASSERT(_DeviceFeatures.features.multiDrawIndirect);
		COLUMBUS_ASSERT(_IndexTypeUint8Features.indexTypeUint8); // 8-bit cluster triangle indices, see GPUResources' geometry pool
#if ENABLE_RAY_TRACING
		// TOOD: make some features optional
		COLUMBUS_ASSERT(_RayTracingFeatures.rayTracingPipeline);
#endif

		Log::Message("Creating Vulkan logical device on %s", _DeviceProperties.properties.deviceName);

		// enumerate queue families
		uint32_t queueFamilyCount;
		vkGetPhysicalDeviceQueueFamilyProperties(_PhysicalDevice, &queueFamilyCount, nullptr);
		std::vector<VkQueueFamilyProperties> qFamProps(queueFamilyCount);
		vkGetPhysicalDeviceQueueFamilyProperties(_PhysicalDevice, &queueFamilyCount, qFamProps.data());

		// find first suitable queue family
		_FamilyIndex = -1;
		for (uint32 i = 0; i < qFamProps.size(); i++)
		{
			if (qFamProps[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)
			{
				_FamilyIndex = i;
				break;
			}
		}

		COLUMBUS_ASSERT_MESSAGE(_FamilyIndex != -1, "Failed to choose queue family");

		float queuePriorities = 1.0f;
		VkDeviceQueueCreateInfo queueCreateInfo;
		queueCreateInfo.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
		queueCreateInfo.pNext = nullptr;
		queueCreateInfo.flags = 0;
		queueCreateInfo.queueFamilyIndex = _FamilyIndex;
		queueCreateInfo.queueCount = 1;
		queueCreateInfo.pQueuePriorities = &queuePriorities;

		std::vector<const char*> extensions = {
			VK_KHR_SWAPCHAIN_EXTENSION_NAME,

#if ENABLE_RAY_TRACING
				VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME,
				VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME,
				VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME,
				VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME
#endif
		};

		auto IsDeviceExtensionSupported = [PhysicalDevice](const char* ExtensionName)
		{
			u32 ExtensionCount = 0;
			vkEnumerateDeviceExtensionProperties(PhysicalDevice, nullptr, &ExtensionCount, nullptr);
			std::vector<VkExtensionProperties> ExtensionProperties(ExtensionCount);
			vkEnumerateDeviceExtensionProperties(PhysicalDevice, nullptr, &ExtensionCount, ExtensionProperties.data());

			for (const VkExtensionProperties& Extension : ExtensionProperties)
			{
				if (strcmp(Extension.extensionName, ExtensionName) == 0)
				{
					return true;
				}
			}

			return false;
		};

		// 8-bit indices: KHR (Vulkan 1.4 core) or the EXT it was promoted from, same feature struct
		extensions.push_back(IsDeviceExtensionSupported(VK_KHR_INDEX_TYPE_UINT8_EXTENSION_NAME) ? VK_KHR_INDEX_TYPE_UINT8_EXTENSION_NAME : VK_EXT_INDEX_TYPE_UINT8_EXTENSION_NAME);

		if (IsVulkanDebugEnabled() && IsDeviceExtensionSupported(VK_EXT_DEVICE_ADDRESS_BINDING_REPORT_EXTENSION_NAME))
		{
			extensions.push_back(VK_EXT_DEVICE_ADDRESS_BINDING_REPORT_EXTENSION_NAME);
		}

#ifdef TRACY_ENABLE
		const bool bGPUTrace = _Vulkan12Features.hostQueryReset && IsDeviceExtensionSupported(VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME);
		if (bGPUTrace)
			extensions.push_back(VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME);
#endif

		VkDeviceCreateInfo info;
		info.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
		info.pNext = &_DeviceFeatures;
		info.flags = 0;
		info.queueCreateInfoCount = 1;
		info.pQueueCreateInfos = &queueCreateInfo;
		info.enabledLayerCount = 0;
		info.ppEnabledLayerNames = nullptr;
		info.enabledExtensionCount = extensions.size();
		info.ppEnabledExtensionNames = extensions.data();
		info.pEnabledFeatures = nullptr;

		VK_CHECK(vkCreateDevice(PhysicalDevice, &info, nullptr, &_Device));

		vkGetDeviceQueue(_Device, _FamilyIndex, 0, &_ComputeQueue);

		// create buffer pool
		VkCommandPoolCreateInfo commandPoolInfo;
		commandPoolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
		commandPoolInfo.pNext = nullptr;
		commandPoolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
		commandPoolInfo.queueFamilyIndex = _FamilyIndex;

		VK_CHECK(vkCreateCommandPool(_Device, &commandPoolInfo, nullptr, &_CmdPool));

		fixed_vector<VkDescriptorPoolSize, 16> poolSizes;
		poolSizes.push_back(VkDescriptorPoolSize{ VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 8192 });
		poolSizes.push_back(VkDescriptorPoolSize{ VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2048 });
		// GPUResources takes MaxFramesInFlight bindless copies of 2000 sampled images; combined ones
		// are only for pass-local bindings and ImGui
		poolSizes.push_back(VkDescriptorPoolSize{ VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2048 });
		poolSizes.push_back(VkDescriptorPoolSize{ VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 16384 });
		poolSizes.push_back(VkDescriptorPoolSize{ VK_DESCRIPTOR_TYPE_SAMPLER, 8192 });
		poolSizes.push_back(VkDescriptorPoolSize{ VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2048 });
		poolSizes.push_back(VkDescriptorPoolSize{ VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 512 });
#if ENABLE_RAY_TRACING
		poolSizes.push_back(VkDescriptorPoolSize{ VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 32 });
#endif

		VkDescriptorPoolCreateInfo descriptorPoolInfo;
		descriptorPoolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
		descriptorPoolInfo.pNext = nullptr;
		descriptorPoolInfo.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
		descriptorPoolInfo.maxSets = 4096;
		descriptorPoolInfo.poolSizeCount = poolSizes.size();
		descriptorPoolInfo.pPoolSizes = poolSizes.data();

		VK_CHECK(vkCreateDescriptorPool(_Device, &descriptorPoolInfo, nullptr, &_DescriptorPool));

		// initialise VMA
		VmaAllocatorCreateInfo allocatorInfo = {};
		allocatorInfo.physicalDevice = PhysicalDevice;
		allocatorInfo.device = _Device;
		allocatorInfo.instance = Instance;
		allocatorInfo.flags = VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT;
		VK_CHECK(vmaCreateAllocator(&allocatorInfo, &_Allocator));

		// initialise profiling
		_Profiler.Device = this;
		_Profiler.Init();
#ifdef TRACY_ENABLE
		if (bGPUTrace)
		{
			Trace.Init("Frame", Instance, PhysicalDevice, _Device);
			UploadTrace.Init("Uploads", Instance, PhysicalDevice, _Device);
		}
#endif

		Uploads.Init(this);

		// initialise default textures
		{
			Image img;
			img.Width = 1;
			img.Height = 1;
			img.Format = TextureFormat::RGBA8;

			u32 White = 0xFFFFFFFF;
			u32 Black = 0x00000000;
			u32 Transparent = 0xFFFFFF00;

			img.Data = (u8*)&White;
			DefaultTextures.White = CreateTexture(img);

			img.Data = (u8*)&Black;
			DefaultTextures.Black = CreateTexture(img);

			img.Data = (u8*)&Transparent;
			DefaultTextures.Transparent = CreateTexture(img);

			img.Data = nullptr;
		}
	}

	DeviceVulkan::~DeviceVulkan()
	{
		Uploads.WaitIdle();
		VK_CHECK(vkDeviceWaitIdle(_Device));

		delete Streaming;
		Streaming = nullptr;

		delete BLASes;
		BLASes = nullptr;

		delete Resources;
		Resources = nullptr;

		for (RayTracingPipelineVulkan* Pipeline : CreatedRayTracingPipelines)
		{
			if (Pipeline == nullptr)
				continue;

			DestroyBuffer(Pipeline->RayGenSBT);
			DestroyBuffer(Pipeline->MissSBT);
			DestroyBuffer(Pipeline->HitSBT);
			DestroyBuffer(Pipeline->CallableSBT);

			vkDestroyPipeline(_Device, Pipeline->pipeline, nullptr);
			vkDestroyPipelineLayout(_Device, Pipeline->layout, nullptr);
			_DestroyPipelineSetLayouts(Pipeline->SetLayouts);

			RemoveProfilingCount(CountingCounter_Vulkan_PipelinesRayTracing, 1);
			RemoveProfilingCount(CountingCounter_Vulkan_Pipelines, 1);
			delete Pipeline;
		}
		CreatedRayTracingPipelines.clear();

		for (GraphicsPipelineVulkan* Pipeline : CreatedGraphicsPipelines)
		{
			if (Pipeline == nullptr)
				continue;

			vkDestroyPipeline(_Device, Pipeline->pipeline, nullptr);
			vkDestroyPipelineLayout(_Device, Pipeline->layout, nullptr);
			_DestroyPipelineSetLayouts(Pipeline->SetLayouts);

			RemoveProfilingCount(CountingCounter_Vulkan_PipelinesGraphics, 1);
			RemoveProfilingCount(CountingCounter_Vulkan_Pipelines, 1);
			delete Pipeline;
		}
		CreatedGraphicsPipelines.clear();

		for (ComputePipelineVulkan* Pipeline : CreatedComputePipelines)
		{
			if (Pipeline == nullptr)
				continue;

			vkDestroyPipeline(_Device, Pipeline->pipeline, nullptr);
			vkDestroyPipelineLayout(_Device, Pipeline->layout, nullptr);
			_DestroyPipelineSetLayouts(Pipeline->SetLayouts);

			RemoveProfilingCount(CountingCounter_Vulkan_PipelinesCompute, 1);
			RemoveProfilingCount(CountingCounter_Vulkan_Pipelines, 1);
			delete Pipeline;
		}
		CreatedComputePipelines.clear();

		for (auto& Deferred : BufferDeferredDestroys)
		{
			DestroyBuffer(Deferred.Resource);
		}
		BufferDeferredDestroys.clear();

		for (auto& Deferred : TextureDeferredDestroys)
		{
			DestroyTexture(Deferred.Resource);
		}
		TextureDeferredDestroys.clear();

		for (auto& Deferred : SharedTextureDeferredDestroys)
		{
			DestroyTexture(Deferred.Resource.get());
		}
		SharedTextureDeferredDestroys.clear();

		for (auto& Deferred : AccelerationStructureDeferredDestroys)
		{
			DestroyAccelerationStructure(Deferred.Resource);
		}
		AccelerationStructureDeferredDestroys.clear();

		for (auto& Deferred : RenderPassDeferredDestroys)
		{
			vkDestroyRenderPass(_Device, Deferred.Resource, nullptr);
		}
		RenderPassDeferredDestroys.clear();

		for (auto& Deferred : FramebufferDeferredDestroys)
		{
			vkDestroyFramebuffer(_Device, Deferred.Resource, nullptr);
		}
		FramebufferDeferredDestroys.clear();

		for (int FrameIndex = 0; FrameIndex < MaxFramesInFlight; FrameIndex++)
		{
			for (auto& FrameBuffer : _CBufPool.Pool[FrameIndex])
			{
				DestroyBuffer(FrameBuffer.Buf);
				FrameBuffer.Buf = nullptr;
			}
			_CBufPool.Pool[FrameIndex].clear();
		}

		for (auto& [Desc, Sampler] : StaticSamplers)
		{
			(void)Desc;
			DestroySampler(Sampler);
		}
		StaticSamplers.clear();

		DestroyTexture(DefaultTextures.White);
		DestroyTexture(DefaultTextures.Black);
		DestroyTexture(DefaultTextures.Transparent);
		DefaultTextures.White = nullptr;
		DefaultTextures.Black = nullptr;
		DefaultTextures.Transparent = nullptr;

		_Profiler.Shutdown();
		Trace.Shutdown();
		UploadTrace.Shutdown();
		Uploads.Shutdown();

		VmaTotalStatistics TotalStats{};
		vmaCalculateStatistics(_Allocator, &TotalStats);
		if (TotalStats.total.statistics.allocationCount > 0)
		{
			char* StatsString = nullptr;
			vmaBuildStatsString(_Allocator, &StatsString, VK_TRUE);

			const std::filesystem::path DumpPath = std::filesystem::absolute("vma_shutdown_dump.json");
			std::ofstream DumpFile(DumpPath, std::ios::binary | std::ios::trunc);
			if (DumpFile.is_open() && StatsString != nullptr)
			{
				DumpFile << StatsString;
				DumpFile.close();
				Log::Error("VMA leak dump written to %s (%u allocations still alive, %llu bytes).",
					DumpPath.string().c_str(),
					TotalStats.total.statistics.allocationCount,
					static_cast<unsigned long long>(TotalStats.total.statistics.allocationBytes));
			}
			else
			{
				Log::Error("VMA leak dump failed to write (%u allocations still alive, %llu bytes).",
					TotalStats.total.statistics.allocationCount,
					static_cast<unsigned long long>(TotalStats.total.statistics.allocationBytes));
			}

			if (StatsString != nullptr)
			{
				vmaFreeStatsString(_Allocator, StatsString);
			}
		}

		vmaDestroyAllocator(_Allocator);
		vkDestroyDescriptorPool(_Device, _DescriptorPool, nullptr);
		vkDestroyCommandPool(_Device, _CmdPool, nullptr);
		vkDestroyDevice(_Device, nullptr);
	}

	void DeviceVulkan::_DestroyPipelineSetLayouts(const PipelineDescriptorSetLayoutsVulkan& SetLayouts)
	{
		for (u32 i = 0; i < SetLayouts.UsedLayouts; i++)
		{
			if (SetLayouts.Layouts[i] != VK_NULL_HANDLE)
			{
				vkDestroyDescriptorSetLayout(_Device, SetLayouts.Layouts[i], nullptr);
				RemoveProfilingCount(CountingCounter_Vulkan_PipelineLayouts, 1);
			}
		}
	}

	bool DeviceVulkan::SupportsRadianceCache() const
	{
		return SupportsRayTracing() && _DeviceFeatures.features.shaderInt64 && _Vulkan12Features.shaderFloat16 &&
		       _Vulkan12Features.shaderBufferInt64Atomics && _Vulkan11Features.storageBuffer16BitAccess;
	}

	bool DeviceVulkan::SupportsRayTracing() const
	{
		return ENABLE_RAY_TRACING && RayTracing_CVar.GetValue() && _RayTracingFeatures.rayTracingPipeline;
	}

	bool DeviceVulkan::SupportsRayQuery() const
	{
		return ENABLE_RAY_TRACING && RayTracing_CVar.GetValue() && _RayQueryFeatures.rayQuery;
	}

	u64 DeviceVulkan::GetUsedDeviceLocalMemoryBytes() const
	{
		VmaBudget Budgets[VK_MAX_MEMORY_HEAPS] = {};
		vmaGetHeapBudgets(_Allocator, Budgets);

		u64 TotalUsage = 0;
		bool bFoundDeviceLocalHeap = false;
		for (uint32 HeapIndex = 0; HeapIndex < _MemoryProperties.memoryHeapCount; ++HeapIndex)
		{
			if (_MemoryProperties.memoryHeaps[HeapIndex].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
			{
				bFoundDeviceLocalHeap = true;
				TotalUsage += Budgets[HeapIndex].usage;
			}
		}

		if (bFoundDeviceLocalHeap)
			return TotalUsage;

		for (uint32 HeapIndex = 0; HeapIndex < _MemoryProperties.memoryHeapCount; ++HeapIndex)
			TotalUsage += Budgets[HeapIndex].usage;

		return TotalUsage;
	}

	SwapchainVulkan* DeviceVulkan::CreateSwapchain(VkSurfaceKHR surface, SwapchainVulkan* OldSwapchain)
	{
		return new SwapchainVulkan(_Device, _PhysicalDevice, surface, OldSwapchain);
	}

	VkRenderPass DeviceVulkan::CreateRenderPass(std::span<AttachmentDesc> Attachments)
	{
		fixed_vector<VkAttachmentDescription, 16> VkAttachmentDescs;
		fixed_vector<VkAttachmentReference, 16> VkColorAttachmentRefs;
		VkAttachmentReference VkDepthStencilAttachmentRef;
		VkAttachmentReference* pVkDepthStencilAttachmentRef = nullptr;

		VkPipelineStageFlags DstStageMask = 0;
		VkAccessFlags DstAccessMask = 0;

		for (size_t i = 0; i < Attachments.size(); i++)
		{
			VkAttachmentDescription Attachment{};
			Attachment.format = TextureFormatToVK(Attachments[i].Format);
			Attachment.samples = VK_SAMPLE_COUNT_1_BIT;
			// Attachment.storeOp = AttachmentStoreOpToVK(Attachments[i].StoreOp);
			Attachment.loadOp = AttachmentLoadOpToVk(Attachments[i].LoadOp);
			Attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE; // TODO?
			Attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; /// TODO
			Attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE; // TODO

			if (Attachments[i].LoadOp == AttachmentLoadOp::Load)
			{
				// Attachment.initialLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR; // TODO
				Attachment.initialLayout = VK_IMAGE_LAYOUT_GENERAL; // TODO
			} else
			{
				Attachment.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED; // TODO
			}
			Attachment.finalLayout = VK_IMAGE_LAYOUT_GENERAL;

			VkAttachmentReference Reference{};
			Reference.attachment = i;

			switch (Attachments[i].Type)
			{
			case AttachmentType::Color:
				DstStageMask |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
				DstAccessMask |= VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
				Reference.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
				VkColorAttachmentRefs.push_back(Reference);
				break;
			case AttachmentType::DepthStencil:
				DstStageMask |= (VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT);
				DstAccessMask |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
				Reference.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
				VkDepthStencilAttachmentRef = Reference;
				pVkDepthStencilAttachmentRef = &VkDepthStencilAttachmentRef;
				break;
			}

			VkAttachmentDescs.push_back(Attachment);
		}

		VkSubpassDescription subpass{};
		subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
		subpass.colorAttachmentCount = VkColorAttachmentRefs.size();
		subpass.pColorAttachments = VkColorAttachmentRefs.data();
		subpass.pDepthStencilAttachment = pVkDepthStencilAttachmentRef;

		VkSubpassDependency dependency{};
		dependency.srcSubpass = VK_SUBPASS_EXTERNAL;
		dependency.dstSubpass = 0;
		dependency.srcStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
		dependency.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
		dependency.dstStageMask = DstStageMask;
		dependency.dstAccessMask = DstAccessMask;

		// Include the implicit final-layout transition in synchronization with later graph accesses.
		VkSubpassDependency Dependencies[2] = { dependency, {} };
		Dependencies[1].srcSubpass    = 0;
		Dependencies[1].dstSubpass    = VK_SUBPASS_EXTERNAL;
		Dependencies[1].srcStageMask  = DstStageMask;
		Dependencies[1].dstStageMask  = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
		Dependencies[1].srcAccessMask = DstAccessMask;
		Dependencies[1].dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;

		VkRenderPassCreateInfo renderPassInfo{};
		renderPassInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
		renderPassInfo.attachmentCount = VkAttachmentDescs.size();
		renderPassInfo.pAttachments = VkAttachmentDescs.data();
		renderPassInfo.subpassCount = 1;
		renderPassInfo.pSubpasses = &subpass;
		renderPassInfo.dependencyCount = 2;
		renderPassInfo.pDependencies = Dependencies;

		VkRenderPass renderPass;

		VK_CHECK(vkCreateRenderPass(_Device, &renderPassInfo, nullptr, &renderPass));

		AddProfilingCount(CountingCounter_Vulkan_RenderPasses, 1);

		return renderPass;
	}

	VkFramebuffer DeviceVulkan::CreateFramebuffer(VkRenderPass Renderpass, const iVector2& Size, std::span<TextureView*> Views, u32 Layers)
	{
		fixed_vector<VkImageView, 16> AttachmentViews;
		for (TextureView* Attachment : Views)
		{
			AttachmentViews.push_back(static_cast<TextureViewVulkan*>(Attachment)->_View);
		}

		VkFramebufferCreateInfo framebufferInfo{};
		framebufferInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
		framebufferInfo.renderPass = Renderpass;
		framebufferInfo.attachmentCount = AttachmentViews.size();
		framebufferInfo.pAttachments = AttachmentViews.data();
		framebufferInfo.width = Size.X;
		framebufferInfo.height = Size.Y;
		framebufferInfo.layers = Layers;

		VkFramebuffer Result;

		VK_CHECK(vkCreateFramebuffer(_Device, &framebufferInfo, nullptr, &Result));

		AddProfilingCount(CountingCounter_Vulkan_Framebuffers, 1);

		return Result;
	}

	void DeviceVulkan::DestroyRenderPassDeferred(VkRenderPass Renderpass)
	{
		RenderPassDeferredDestroys.push_back(ResourceDeferredDestroyVulkan<VkRenderPass> {
			.Resource = Renderpass,
			.FramesLasted = 0,
		});
	}

	void DeviceVulkan::DestroyFramebufferDeferred(VkFramebuffer Framebuffer)
	{
		FramebufferDeferredDestroys.push_back(ResourceDeferredDestroyVulkan<VkFramebuffer> {
			.Resource = Framebuffer,
			.FramesLasted = 0,
		});
	}

	CommandBufferVulkan* DeviceVulkan::CreateCommandBuffer()
	{
		VkCommandBufferAllocateInfo commandBufferInfo;
		commandBufferInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
		commandBufferInfo.pNext = nullptr;
		commandBufferInfo.commandPool = _CmdPool;
		commandBufferInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		commandBufferInfo.commandBufferCount = 1;

		VkCommandBuffer result;
		VK_CHECK(vkAllocateCommandBuffers(_Device, &commandBufferInfo, &result));

		CommandBufferVulkan* CommandBuffer = new CommandBufferVulkan(_Device, _CmdPool, result, VkFunctions);
		CommandBuffer->Trace = &Trace;
		return CommandBuffer;
	}

	SPtr<CommandBufferVulkan> DeviceVulkan::CreateCommandBufferShared()
	{
		return std::shared_ptr<CommandBufferVulkan>(CreateCommandBuffer());
	}

	VkDescriptorSet DeviceVulkan::CreateDescriptorSetUnbounded(VkDescriptorSetLayout Layout, int MaxCount)
	{
		PipelineDescriptorSetLayoutsVulkan Layouts;
		Layouts.Layouts[0] = Layout;
		Layouts.VariableCountMax[0] = MaxCount;
		Layouts.UsedLayouts = 1;

		return _CreateDescriptorSet(Layouts, 0);
	}

	VkDescriptorSet DeviceVulkan::CreateDescriptorSet(const ComputePipeline* Pipeline, int Index)
	{
		auto vkpipe = static_cast<const ComputePipelineVulkan*>(Pipeline);

		return _CreateDescriptorSet(vkpipe->SetLayouts, Index);
	}

	VkDescriptorSet DeviceVulkan::CreateDescriptorSet(const GraphicsPipeline* Pipeline, int Index)
	{
		auto vkpipe = static_cast<const GraphicsPipelineVulkan*>(Pipeline);

		return _CreateDescriptorSet(vkpipe->SetLayouts, Index);
	}

	VkDescriptorSet DeviceVulkan::CreateDescriptorSet(const RayTracingPipeline* Pipeline, int Index)
	{
		auto vkpipe = static_cast<const RayTracingPipelineVulkan*>(Pipeline);

		return _CreateDescriptorSet(vkpipe->SetLayouts, Index);
	}

	void DeviceVulkan::FreeDescriptorSet(VkDescriptorSet Set)
	{
		if (Set == VK_NULL_HANDLE)
			return;

		VK_CHECK(vkFreeDescriptorSets(_Device, _DescriptorPool, 1, &Set));
		RemoveProfilingCount(CountingCounter_Vulkan_DescriptorSets, 1);
	}

	void DeviceVulkan::UpdateDescriptorSet(VkDescriptorSet Set, int BindingId, int ArrayId, const Buffer* Buffer)
	{
		VkDescriptorBufferInfo bufferInfo;
		bufferInfo.buffer = static_cast<const BufferVulkan*>(Buffer)->_Buffer;
		bufferInfo.offset = 0;
		bufferInfo.range = VK_WHOLE_SIZE;

		VkDescriptorType Type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		if (Buffer->GetDesc().BindFlags == BufferType::Constant)
		{
			Type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
		}

		VkWriteDescriptorSet write;
		write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		write.pNext = nullptr;
		write.dstSet = Set;
		write.dstBinding = BindingId;
		write.dstArrayElement = ArrayId;
		write.descriptorCount = 1;
		write.descriptorType = Type;
		write.pImageInfo = nullptr;
		write.pBufferInfo = &bufferInfo;
		write.pTexelBufferView = nullptr;

		vkUpdateDescriptorSets(_Device, 1, &write, 0, nullptr);
	}

	void DeviceVulkan::UpdateDescriptorSet(VkDescriptorSet Set, int BindingId, int ArrayId, const TextureView* View, VkDescriptorType DescriptorType, const Sampler* Sampler)
	{
		const bool HasView    = View != nullptr;
		const bool HasSampler = DescriptorType != VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER || Sampler != nullptr;
		COLUMBUS_ASSERT_MESSAGE(HasView && HasSampler, "Texture binding requires a view and combined bindings require a sampler");
		if (!HasView || !HasSampler)
		{
			Log::Error("Invalid texture descriptor binding");
			return;
		}

		const auto* TextureVk = static_cast<const TextureVulkan*>(View->GetTexture());
		const auto* ViewVk    = static_cast<const TextureViewVulkan*>(View);

		VkDescriptorImageInfo ImageInfo{};
		ImageInfo.imageLayout = TextureVk->GetLayout();
		ImageInfo.imageView   = ViewVk->_View;
		ImageInfo.sampler     = Sampler ? static_cast<const SamplerVulkan*>(Sampler)->_Sampler : VK_NULL_HANDLE;

		VkWriteDescriptorSet Write{};
		Write.sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		Write.dstSet          = Set;
		Write.dstBinding      = BindingId;
		Write.dstArrayElement = ArrayId;
		Write.descriptorCount = 1;
		Write.descriptorType  = DescriptorType;
		Write.pImageInfo      = &ImageInfo;

		vkUpdateDescriptorSets(_Device, 1, &Write, 0, nullptr);
	}

	void DeviceVulkan::UpdateDescriptorSet(VkDescriptorSet Set, int BindingId, int ArrayId, const AccelerationStructure* TLAS)
	{
		VkWriteDescriptorSetAccelerationStructureKHR ASinfo{};
		ASinfo.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR;
		ASinfo.accelerationStructureCount = 1;
		ASinfo.pAccelerationStructures = &static_cast<const AccelerationStructureVulkan*>(TLAS)->_Handle;

		VkWriteDescriptorSet write{};
		write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		// The specialized acceleration structure descriptor has to be chained
		write.pNext = &ASinfo;
		write.dstSet = Set;
		write.dstBinding = BindingId;
		write.dstArrayElement = ArrayId;
		write.descriptorCount = 1;
		write.descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;

		vkUpdateDescriptorSets(_Device, 1, &write, 0, nullptr);
	}

	void DeviceVulkan::UpdateDescriptorSet(VkDescriptorSet Set, int BindingId, int ArrayId, const Sampler* Sam)
	{
		VkDescriptorImageInfo imageInfo{};
		imageInfo.sampler = static_cast<const SamplerVulkan*>(Sam)->_Sampler;

		VkWriteDescriptorSet write{};
		write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		write.pNext = nullptr;
		write.dstSet = Set;
		write.dstBinding = BindingId;
		write.dstArrayElement = ArrayId;
		write.descriptorCount = 1;
		write.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
		write.pImageInfo = &imageInfo;

		vkUpdateDescriptorSets(_Device, 1, &write, 0, nullptr);
	}

	Buffer* DeviceVulkan::CreateBuffer(const BufferDesc& Desc, const void* InitialData)
	{
		// TODO: Enhance buffer creation
		auto result = new BufferVulkan(Desc);

		VkBufferCreateInfo bufferInfo = {};
		bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
		bufferInfo.size = Desc.Size + Desc.Alignment;

		// TODO: enhance
		if (Desc.HostVisible)
		{
			bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
		}
		else
		{
			// TODO
			bufferInfo.usage = BufferTypeToVK(Desc.BindFlags) | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
		}

		if (Desc.BindFlags == BufferType::Constant)
		{
			bufferInfo.usage |= VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
		}

		if (InitialData != nullptr)
		{
			bufferInfo.usage |= VK_BUFFER_USAGE_TRANSFER_DST_BIT;
		}

		//if (deviceAddres.BindFlags)
		{
			bufferInfo.usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
		}
		if (Desc.UsedInAccelerationStructure)
		{
			bufferInfo.usage |= VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
		}
		if (Desc.UsedAsIndexBuffer)
		{
			bufferInfo.usage |= VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
		}

		VmaAllocationCreateInfo vmaallocInfo = {};

		if (Desc.HostVisible)
		{
			vmaallocInfo.usage = VMA_MEMORY_USAGE_AUTO;
			vmaallocInfo.flags = Desc.CpuAccess == BufferCpuAccess::Read
				? VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT
				: VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT;
			vmaallocInfo.requiredFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
		}
		else
		{
			vmaallocInfo.usage = VMA_MEMORY_USAGE_GPU_ONLY;
		}

		VK_CHECK(vmaCreateBufferWithAlignment(_Allocator, &bufferInfo, &vmaallocInfo, Desc.Alignment,
			&result->_Buffer,
			&result->_Allocation,
			nullptr));

		VmaAllocationInfo allocationInfo;
		vmaGetAllocationInfo(_Allocator, result->_Allocation, &allocationInfo);

		result->SetSize(allocationInfo.size);

		if (!Desc.HostVisible)
		{
			VkBufferDeviceAddressInfo Info;
			Info.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
			Info.pNext = nullptr;
			Info.buffer = result->_Buffer;
			VkDeviceAddress Address = vkGetBufferDeviceAddress(_Device, &Info);
			result->SetDeviceAddress((u64)Address);
		}

		AddProfilingMemory(MemoryCounter_Vulkan_AllocatedBuffers, allocationInfo.size);
		if (Desc.HostVisible)
		{
			AddProfilingMemory(MemoryCounter_Vulkan_AllocatedHostVisibleBuffers, allocationInfo.size);
		}
		AddProfilingCount(CountingCounter_Vulkan_Buffers, 1);

		if (InitialData != nullptr)
		{
			if (Desc.HostVisible)
			{
				COLUMBUS_ASSERT_MESSAGE(false, "Host-visible buffer creation with initial data isn't supported");
			}
			else
			{
				Uploads.UploadBuffer(result, 0, InitialData, Desc.Size);
			}
		}

		return result;
	}

	void DeviceVulkan::DestroyBuffer(Buffer* Buf)
	{
		if (Buf == nullptr)
			return;

		auto vkbuf = static_cast<BufferVulkan*>(Buf);
		COLUMBUS_ASSERT(vkbuf);
		Uploads.WaitFor(vkbuf->_Buffer);

		RemoveProfilingMemory(MemoryCounter_Vulkan_AllocatedBuffers, Buf->GetSize());
		if (Buf->GetDesc().HostVisible)
		{
			RemoveProfilingMemory(MemoryCounter_Vulkan_AllocatedHostVisibleBuffers, Buf->GetSize());
		}
		RemoveProfilingCount(CountingCounter_Vulkan_Buffers, 1);

		vmaDestroyBuffer(_Allocator, vkbuf->_Buffer, vkbuf->_Allocation);
	}

	void DeviceVulkan::DestroyBufferDeferred(Buffer* Buf)
	{
		BufferDeferredDestroys.push_back(ResourceDeferredDestroyVulkan<Buffer*> {
			.Resource = Buf,
			.FramesLasted = 0,
		});
	}

	void* DeviceVulkan::MapBuffer(const Buffer* Buf)
	{
		COLUMBUS_ASSERT_MESSAGE(Buf->GetDesc().HostVisible, "MapBuffer is available only for host-visible buffers");

		const BufferVulkan* vkbuf = static_cast<const BufferVulkan*>(Buf);
		void* Memory = nullptr;
		VK_CHECK(vmaMapMemory(_Allocator, vkbuf->_Allocation, &Memory));
		return Memory;
	}

	void DeviceVulkan::UnmapBuffer(const Buffer* Buf)
	{
		COLUMBUS_ASSERT_MESSAGE(Buf->GetDesc().HostVisible, "UnmapBuffer is available only for host-visible buffers");

		const BufferVulkan* vkbuf = static_cast<const BufferVulkan*>(Buf);
		vmaUnmapMemory(_Allocator, vkbuf->_Allocation);
	}

	bool DeviceVulkan::ReadBuffer(const Buffer* Src, void* Dst, u64 Size)
	{
		if (Src == nullptr || Dst == nullptr || Size == 0)
			return false;

		BufferDesc ReadbackDesc(Size, BufferType::Array);
		ReadbackDesc.HostVisible = true;
		ReadbackDesc.CpuAccess = BufferCpuAccess::Read;
		Buffer* ReadbackBuffer = CreateBuffer(ReadbackDesc, nullptr);

		auto CmdBuf = CreateCommandBufferShared();
		CmdBuf->Begin();

		const BufferVulkan* SrcVk = static_cast<const BufferVulkan*>(Src);
		const BufferVulkan* DstVk = static_cast<const BufferVulkan*>(ReadbackBuffer);

		VkBufferMemoryBarrier Barrier{};
		Barrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
		Barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
		Barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
		Barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		Barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		Barrier.buffer = SrcVk->_Buffer;
		Barrier.offset = 0;
		Barrier.size = Size;
		vkCmdPipelineBarrier(CmdBuf->_CmdBuf, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 1, &Barrier, 0, nullptr);

		VkBufferCopy Copy{};
		Copy.size = Size;
		vkCmdCopyBuffer(CmdBuf->_CmdBuf, SrcVk->_Buffer, DstVk->_Buffer, 1, &Copy);

		CmdBuf->End();
		Submit(CmdBuf.get());
		QueueWaitIdle();

		void* Data = MapBuffer(ReadbackBuffer);
		memcpy(Dst, Data, Size);
		UnmapBuffer(ReadbackBuffer);
		DestroyBuffer(ReadbackBuffer);
		return true;
	}

	constexpr size_t Align(size_t value, size_t alignment)
	{
		return (value + alignment - 1) & ~(alignment - 1);
	}

	Buffer* DeviceVulkan::GetConstantBufferPrepared(u32 Size, void* Data)
	{
		auto& FrameBuffers = _CBufPool.Pool[_CBufPool.CurrentFrame];

		// Round size up to alignment
		const u32 AlignedSize = Align(Size, 256);

		// Try to reuse an existing unused buffer of same size
		for (auto& entry : FrameBuffers)
		{
			if (!entry.Used && entry.Size == AlignedSize)
			{
				void* MappedPtr = MapBuffer(entry.Buf);
				memcpy(MappedPtr, Data, Size);
				UnmapBuffer(entry.Buf);
				entry.Used = true;
				return entry.Buf;
			}
		}

		// Allocate a new one
		BufferDesc CBDesc(AlignedSize, BufferType::Constant);
		CBDesc.HostVisible = true;

		Buffer* NewBuf = CreateBuffer(CBDesc, nullptr);
		void* MappedPtr = MapBuffer(NewBuf);
		memcpy(MappedPtr, Data, Size);
		UnmapBuffer(NewBuf);

		AddProfilingCount(CountingCounter_Vulkan_CBuffers, 1);

		FrameBuffers.push_back({ NewBuf, AlignedSize, true });
		return NewBuf;
	}

	// TODO: move all this logic to command buffer
	void TransitionImageLayout(VkCommandBuffer cmdbuf, VkImage image,
		VkImageLayout oldLayout, VkImageLayout newLayout,
		VkAccessFlags srcAccessMaks, VkAccessFlags dstAccessMask,
		VkPipelineStageFlags srcStageMask, VkPipelineStageFlags dstStageMask, int layers, TextureFormat format, int mipLevels = 1)
	{
		VkImageMemoryBarrier barrier{};
		barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		barrier.oldLayout = oldLayout;
		barrier.newLayout = newLayout;
		barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		barrier.image = image;
		barrier.subresourceRange.aspectMask = TextureFormatToAspectMaskVk(format);
		barrier.subresourceRange.baseMipLevel = 0;
		barrier.subresourceRange.levelCount = mipLevels;
		barrier.subresourceRange.baseArrayLayer = 0;
		barrier.subresourceRange.layerCount = layers;
		barrier.srcAccessMask = srcAccessMaks;
		barrier.dstAccessMask = dstAccessMask;
		vkCmdPipelineBarrier(
			cmdbuf,
			srcStageMask, dstStageMask,
			0,
			0, nullptr,
			0, nullptr,
			1, &barrier
		);
	}

	Texture2* DeviceVulkan::CreateTexture(const TextureDesc2& Desc)
	{
		auto result = _CreateTexture(Desc);

		VkImageLayout newLayout = VK_IMAGE_LAYOUT_UNDEFINED;

		switch (Desc.Usage)
		{
		case TextureUsage::Sampled:
			newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
			break;
		case TextureUsage::Storage:
			newLayout = VK_IMAGE_LAYOUT_GENERAL;
			break;
		case TextureUsage::StorageSampled:
			newLayout = VK_IMAGE_LAYOUT_GENERAL;
			break;
		case TextureUsage::RenderTargetColor:
			newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
			break;
		case TextureUsage::RenderTargetDepth:
			newLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
			break;
		case TextureUsage::StorageSampled | TextureUsage::RenderTargetColor:
			newLayout = VK_IMAGE_LAYOUT_GENERAL;
			break;
		case TextureUsage::Sampled | TextureUsage::RenderTargetColor:
		case TextureUsage::Sampled | TextureUsage::RenderTargetDepth:
			newLayout = VK_IMAGE_LAYOUT_GENERAL;
			break;
		default: COLUMBUS_ASSERT(false);
		};

		Uploads.Use(result->_Image);
		TransitionImageLayout(Uploads.GetCommandBuffer()->_CmdBuf,
				result->_Image, result->_Layout, newLayout,
			0, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
			VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
			TextureUtils::TextureLayerCount(Desc), Desc.Format, Desc.Mips
		);

		result->_Layout = newLayout;

		return result;
	}

	Texture2* DeviceVulkan::CreateTexture(const Image& Image)
	{
		TextureDesc2 desc;
		desc.Usage = TextureUsage::Sampled;
		TextureUtils::SetTextureDescImageFields(desc, Image);
		auto result = _CreateTexture(desc);

		UploadTextureMipData(result, 0, 0, Image.GetData());

		return result;
	}

	Texture2* DeviceVulkan::CreateTexture(const Image& Image, const TextureDesc2& Desc)
	{
		TextureDesc2 UploadDesc = Desc;
		UploadDesc.Usage = TextureUsage::Sampled;
		TextureUtils::SetTextureDescImageFields(UploadDesc, Image, Desc.ArrayLayers);

		auto result = _CreateTexture(UploadDesc);
		UploadTextureMipData(result, 0, 0, Image.GetData());
		return result;
	}

	void DeviceVulkan::UploadTextureMipData(Texture2* Tex, int Mip, int Layer, const void* Data)
	{
		TextureVulkan* vktex = static_cast<TextureVulkan*>(Tex);
		TextureDesc2 Desc = Tex->GetDesc();

		Image Img; // dummy image for size calculations
		Img.Width = Desc.Width;
		Img.Height = Desc.Height;
		Img.Depth = Desc.Depth;
		Img.Format = Desc.Format;
		Img.MipMaps = Desc.Mips;
		Img.Type = TextureUtils::ImageTypeFromTextureType(Desc.Type);

		const bool bUploadWholeTexture = Mip == 0 && Layer == 0;
		const u32 FirstMip = bUploadWholeTexture ? 0u : (u32)Mip;
		const u32 MipCount = bUploadWholeTexture ? Desc.Mips : 1u;
		const u32 FirstLayer = bUploadWholeTexture ? 0u : (u32)Layer;
		const u32 LayerCount = bUploadWholeTexture ? TextureUtils::TextureLayerCount(Desc) : 1u;

		u64 UploadBytes = 0;
		if (bUploadWholeTexture)
		{
			UploadBytes = Img.GetFullSize();
		}
		else
		{
			UploadBytes = Img.GetSize((u32)Mip);
		}

		// aligned for every texel format, 12-byte ones included
		const HUploadQueue::HStaging Staging = Uploads.Stage(UploadBytes, 48);
		memcpy(Staging.Mapped, Data, UploadBytes);
		const VkCommandBuffer Cmd = Uploads.GetCommandBuffer()->_CmdBuf;
		Uploads.Use(vktex->_Image);

		TransitionImageLayout(Cmd,
			vktex->_Image,
			vktex->_Layout,
			VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
			0, VK_ACCESS_TRANSFER_WRITE_BIT,
			VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
			TextureUtils::TextureLayerCount(Desc), Desc.Format, Desc.Mips
		);

		std::vector<VkBufferImageCopy> regions;
		regions.reserve(MipCount * LayerCount);

		for (u32 CurrentLayer = 0; CurrentLayer < LayerCount; CurrentLayer++)
		{
			for (u32 MipIndex = 0; MipIndex < MipCount; MipIndex++)
			{
				const u32 CurrentMip = FirstMip + MipIndex;
				const u32 ImageLayer = FirstLayer + CurrentLayer;
				VkBufferImageCopy Region{};
				Region.bufferOffset = Staging.Offset + (bUploadWholeTexture ? Img.GetOffset(ImageLayer, CurrentMip) : 0);
				Region.bufferRowLength = 0;
				Region.bufferImageHeight = 0;
				Region.imageSubresource.aspectMask = TextureFormatToAspectMaskVk(Desc.Format);
				Region.imageSubresource.mipLevel = CurrentMip;
				Region.imageSubresource.baseArrayLayer = ImageLayer;
				Region.imageSubresource.layerCount = 1;
				Region.imageOffset = { 0, 0, 0 };
				Region.imageExtent = {
					Math::Max(1u, Img.GetWidth() >> CurrentMip),
					Math::Max(1u, Img.GetHeight() >> CurrentMip),
					Desc.Type == TextureType::Texture3D ? Math::Max(1u, Img.GetDepth() >> CurrentMip) : 1u
				};
				regions.push_back(Region);
			}
		}

		vkCmdCopyBufferToImage(Cmd,
			static_cast<BufferVulkan*>(Staging.Memory)->_Buffer,
			vktex->_Image,
			VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
			(u32)regions.size(),
			regions.data()
		);

		TransitionImageLayout(Cmd,
			vktex->_Image,
			VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
			VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
			VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
			VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
			TextureUtils::TextureLayerCount(Desc), Desc.Format, Desc.Mips
		);
		vktex->_Layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	}

	void UploadTextureData(Texture2* Tex, int Mip, int NumMips, const void* Data)
	{
	}

	TextureView* DeviceVulkan::GetOrCreateTextureView(Texture2* Source, const TextureViewDesc& Desc)
	{
		TextureViewDesc Resolved = Desc;
		const bool Valid = Source && TextureUtils::ResolveTextureViewDesc(Source->GetDesc(), Resolved);
		COLUMBUS_ASSERT_MESSAGE(Valid, "Invalid texture view subresource range");
		if (!Valid)
		{
			Log::Error("Invalid texture view subresource range");
			return nullptr;
		}

		auto* Texture = static_cast<TextureVulkan*>(Source);
		for (TextureViewVulkan* View : Texture->_CachedViews)
		{
			if (View->GetDesc() == Resolved)
			{
				return View;
			}
		}

		auto* View = new TextureViewVulkan(Source, Resolved);
		const VkImageAspectFlags Aspect = TextureViewAspectMaskVk(Source->GetDesc().Format, Resolved.Aspect);

		VkImageViewCreateInfo ViewInfo{};
		ViewInfo.sType    = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
		ViewInfo.image    = Texture->_Image;
		ViewInfo.viewType = TextureTypeToViewTypeVk(Resolved.ViewType);
		ViewInfo.format   = TextureFormatToVK(Source->GetDesc().Format);
		ViewInfo.subresourceRange = { Aspect, Resolved.BaseMip, Resolved.MipCount, Resolved.BaseLayer, Resolved.LayerCount };
		VK_CHECK(vkCreateImageView(_Device, &ViewInfo, nullptr, &View->_View));

		Texture->_CachedViews.push_back(View);
		return View;
	}

	TextureView* DeviceVulkan::GetDefaultTextureView(Texture2* Source, TextureBindingFlags Aspect)
	{
		COLUMBUS_ASSERT(Source != nullptr);
		if (!Source)
		{
			return nullptr;
		}
		return GetOrCreateTextureView(Source, { .ViewType = Source->GetDesc().Type, .Aspect = Aspect });
	}

	void DeviceVulkan::DestroyTexture(Texture2* Tex)
	{
		if (!Tex)
		{
			return;
		}

		auto* Texture = static_cast<TextureVulkan*>(Tex);
		Uploads.WaitFor(Texture->_Image);
		for (TextureViewVulkan* View : Texture->_CachedViews)
		{
			vkDestroyImageView(_Device, View->_View, nullptr);
			delete View;
		}
		Texture->_CachedViews.clear();

		RemoveProfilingMemory(MemoryCounter_Vulkan_AllocatedImages, Tex->GetSize());
		RemoveProfilingCount(CountingCounter_Vulkan_Images, 1);
		vmaDestroyImage(_Allocator, Texture->_Image, Texture->_Allocation);
	}

	void DeviceVulkan::SwapTextureImages(Texture2* A, Texture2* B)
	{
		auto* VkA = static_cast<TextureVulkan*>(A);
		auto* VkB = static_cast<TextureVulkan*>(B);

		std::swap(VkA->_Image, VkB->_Image);
		std::swap(VkA->_Allocation, VkB->_Allocation);
		std::swap(VkA->_Layout, VkB->_Layout);
		std::swap(VkA->_CachedViews, VkB->_CachedViews);
		for (TextureViewVulkan* View : VkA->_CachedViews) View->Texture = A;
		for (TextureViewVulkan* View : VkB->_CachedViews) View->Texture = B;

		const TextureDesc2 DescA = A->GetDesc();
		A->SetDesc(B->GetDesc());
		B->SetDesc(DescA);

		const u64 SizeA = A->GetSize();
		VkA->SetSize(B->GetSize());
		VkB->SetSize(SizeA);
	}

	void DeviceVulkan::DestroyTextureDeferred(Texture2* Tex)
	{
		TextureDeferredDestroys.push_back(ResourceDeferredDestroyVulkan <Texture2*> {
			.Resource = Tex,
			.FramesLasted = 0,
		});
	}

	void DeviceVulkan::DestroyTextureDeferred(SPtr<Texture2> Tex)
	{
		SharedTextureDeferredDestroys.push_back(ResourceDeferredDestroyVulkan<SPtr<Texture2>> {
			.Resource = std::move(Tex),
			.FramesLasted = 0,
		});
	}

	Sampler* DeviceVulkan::CreateSampler(const SamplerDesc& Desc)
	{
		SamplerVulkan* Result = new SamplerVulkan(Desc);

		VkSamplerCreateInfo samplerInfo;
		samplerInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
		samplerInfo.pNext = nullptr;
		samplerInfo.flags = 0;
		samplerInfo.magFilter = TextureFilterToVk(Desc.MagFilter);
		samplerInfo.minFilter = TextureFilterToVk(Desc.MinFilter);
		samplerInfo.mipmapMode = TextureFilterMipToVk(Desc.MipFilter);
		samplerInfo.addressModeU = TextureAddressModeToVk(Desc.AddressU);
		samplerInfo.addressModeV = TextureAddressModeToVk(Desc.AddressV);
		samplerInfo.addressModeW = TextureAddressModeToVk(Desc.AddressW);
		samplerInfo.mipLodBias = Desc.LodBias;
		samplerInfo.anisotropyEnable = Desc.Anisotropy > 1;
		samplerInfo.maxAnisotropy = Desc.Anisotropy;
		samplerInfo.compareEnable = Desc.CompareEnable;
		samplerInfo.compareOp = ComparisonFuncToVk(Desc.CompareOp);
		samplerInfo.minLod = Desc.MinLOD;
		samplerInfo.maxLod = Desc.MaxLOD;
		samplerInfo.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
		samplerInfo.unnormalizedCoordinates = false;
		VK_CHECK(vkCreateSampler(_Device, &samplerInfo, nullptr, &Result->_Sampler));

		return Result;
	}

	void DeviceVulkan::DestroySampler(Sampler* Sam)
	{
		if (Sam == nullptr)
			return;

		auto vksam = static_cast<SamplerVulkan*>(Sam);
		vkDestroySampler(_Device, vksam->_Sampler, nullptr);

		delete Sam;
	}

	Sampler* DeviceVulkan::GetStaticSampler(const SamplerDesc& Desc)
	{
		if (!StaticSamplers.contains(Desc))
		{
			StaticSamplers[Desc] = CreateSampler(Desc);
		}
		
		return StaticSamplers[Desc];
	}

	u32 DeviceVulkan::GetMaterialAnisotropy() const
	{
		if (!_DeviceFeatures.features.samplerAnisotropy)
			return 1;
		const u32 Limit = (u32)std::max(1.0f, _DeviceProperties.properties.limits.maxSamplerAnisotropy);
		return std::clamp((u32)std::max(1, CVar_Anisotropy.GetValue()), 1u, Limit);
	}

	Sampler* DeviceVulkan::GetMaterialSampler(TextureAddressMode AddressMode)
	{
		SamplerDesc Desc = SamplerDesc::Create(TextureFilter2::Linear, AddressMode);
		Desc.Anisotropy = GetMaterialAnisotropy();
		return GetStaticSampler(Desc);
	}

	void DeviceVulkan::SetDebugName(const CommandBufferVulkan* CmdBuf, const char* Name)
	{
		_SetDebugName((uint64_t)CmdBuf->_CmdBuf, VK_OBJECT_TYPE_COMMAND_BUFFER, Name);
	}
	void DeviceVulkan::SetDebugName(const ComputePipeline* Pipeline, const char* Name)
	{
		_SetDebugName((uint64_t)static_cast<const ComputePipelineVulkan*>(Pipeline)->pipeline, VK_OBJECT_TYPE_PIPELINE, Name);
	}
	void DeviceVulkan::SetDebugName(const GraphicsPipeline* Pipeline, const char* Name)
	{
		_SetDebugName((uint64_t)static_cast<const GraphicsPipelineVulkan*>(Pipeline)->pipeline, VK_OBJECT_TYPE_PIPELINE, Name);
	}
	void DeviceVulkan::SetDebugName(const RayTracingPipeline* Pipeline, const char* Name)
	{
		_SetDebugName((uint64_t)static_cast<const RayTracingPipelineVulkan*>(Pipeline)->pipeline, VK_OBJECT_TYPE_PIPELINE, Name);
	}
	void DeviceVulkan::SetDebugName(const Buffer* Buffer, const char* Name)
	{
		const BufferVulkan* VkBuffer = static_cast<const BufferVulkan*>(Buffer);
		_SetDebugName((uint64_t)VkBuffer->_Buffer, VK_OBJECT_TYPE_BUFFER, Name);
		if (VkBuffer->_Allocation != nullptr)
		{
			vmaSetAllocationName(_Allocator, VkBuffer->_Allocation, Name);
		}
	}
	void DeviceVulkan::SetDebugName(const Texture2* Texture, const char* Name)
	{
		auto vktex = static_cast<const TextureVulkan*>(Texture);
		_SetDebugName((uint64_t)vktex->_Image, VK_OBJECT_TYPE_IMAGE, Name);
		if (vktex->_Allocation != nullptr)
		{
			vmaSetAllocationName(_Allocator, vktex->_Allocation, Name);
		}
	}

	void DeviceVulkan::SetDebugName(const TextureView* View, const char* Name)
	{
		const auto* ViewVk = static_cast<const TextureViewVulkan*>(View);
		_SetDebugName((uint64_t)ViewVk->_View, VK_OBJECT_TYPE_IMAGE_VIEW, Name);
	}

	void DeviceVulkan::SetDebugName(const AccelerationStructure* AccelerationStructure, const char* Name)
	{
		if (SupportsRayTracing())
		{
			_SetDebugName((uint64_t)static_cast<const AccelerationStructureVulkan*>(AccelerationStructure)->_Handle, VK_OBJECT_TYPE_ACCELERATION_STRUCTURE_KHR, Name);
		}
	}

	QueryPool* DeviceVulkan::CreateQueryPool(const QueryPoolDesc& Desc)
	{
		QueryPoolVulkan* Pool = new QueryPoolVulkan(Desc);

		VkQueryPoolCreateInfo Info;
		Info.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
		Info.pNext = nullptr;
		Info.flags = 0;
		Info.queryType = QueryPoolTypeToVk(Desc.Type);
		Info.queryCount = Desc.Count;
		Info.pipelineStatistics = 0;

		VK_CHECK(vkCreateQueryPool(_Device, &Info, nullptr, &Pool->_Pool));

		return Pool;
	}

	void DeviceVulkan::DestroyQueryPool(QueryPool* Pool)
	{
		if (Pool == nullptr)
			return;

		vkDestroyQueryPool(_Device, static_cast<QueryPoolVulkan*>(Pool)->_Pool, nullptr);

		delete Pool;
	}

	// void DeviceVulkan::ResetQueryPool(const QueryPool* Pool, u32 FirstQuery, u32 QueryCount)
	// {
	// 	const QueryPoolVulkan* vkPool = static_cast<const QueryPoolVulkan*>(Pool);

	// 	vkResetQueryPool(_Device, vkPool->_Pool, FirstQuery, QueryCount);
	// }

	void DeviceVulkan::ReadQueryPoolTimestamps(const QueryPool* Pool, u32 FirstQuery, u32 QueryCount, u64* Data, u32 DataSize)
	{
		const QueryPoolVulkan* vkPool = static_cast<const QueryPoolVulkan*>(Pool);

		VkResult Result = vkGetQueryPoolResults(_Device, vkPool->_Pool, FirstQuery, QueryCount, DataSize, Data, sizeof(u64), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);

		if (Result == VK_NOT_READY)
		{
			Log::Warning("[Vulkan] Query pool results not ready");
			return;
		}

		VK_CHECK(Result);
	}

	template <typename T>
	static void RunDeferredDestroyLogic(std::vector<ResourceDeferredDestroyVulkan<T>>& DeferredDestroys, DeviceVulkan* Device, std::function<void(DeviceVulkan*, T)> DestroyFunc)
	{
		for (int i = 0; i < (int)DeferredDestroys.size(); i++)
		{
			auto& Destroy = DeferredDestroys[i];
			Destroy.FramesLasted++;
			if (Destroy.FramesLasted > MaxFramesInFlight)
			{
				DestroyFunc(Device, Destroy.Resource);
				DeferredDestroys.erase(DeferredDestroys.begin() + i);
				i--;
			}
		}
	}

	void DeviceVulkan::BeginFrame()
	{
		PROFILE_FRAME();
		PROFILE_SCOPE("Device begin frame", Frame);
		PROFILE_PLOT("Uploaded MB", MemoryCounter_Vulkan_Uploaded.Memory / 1048576.0); // by the frame before
		PROFILE_PLOT("Pipelines", CountingCounter_Vulkan_Pipelines.Count); // steps up when one is created
		if (IsProfilerConnected())
			PROFILE_PLOT("GPU memory MB", GetUsedDeviceLocalMemoryBytes() / 1048576.0);

		_Profiler.BeginFrame();
		_CBufPool.BeginFrame();
		Uploads.BeginFrame();
		Trace.BeginFrame();
		UploadTrace.BeginFrame();

		// run deferred destroy logic

		RunDeferredDestroyLogic<Buffer*>(BufferDeferredDestroys, this, [](DeviceVulkan* Dev, Buffer* Buf) {
			Dev->DestroyBuffer(Buf);
		});
		RunDeferredDestroyLogic<Texture2*>(TextureDeferredDestroys, this, [](DeviceVulkan* Dev, Texture2* Tex) {
			Dev->DestroyTexture(Tex);
		});
		RunDeferredDestroyLogic<SPtr<Texture2>>(SharedTextureDeferredDestroys, this, [](DeviceVulkan* Dev, SPtr<Texture2> Tex) {
			Dev->DestroyTexture(Tex.get());
		});
		RunDeferredDestroyLogic<AccelerationStructure*>(AccelerationStructureDeferredDestroys, this, [](DeviceVulkan* Dev, AccelerationStructure* AS) {
			Dev->DestroyAccelerationStructure(AS);
		});
		RunDeferredDestroyLogic<VkRenderPass>(RenderPassDeferredDestroys, this, [](DeviceVulkan* Dev, VkRenderPass Pass) {
			vkDestroyRenderPass(Dev->_Device, Pass, nullptr);
		});
		RunDeferredDestroyLogic<VkFramebuffer>(FramebufferDeferredDestroys, this, [](DeviceVulkan* Dev, VkFramebuffer Framebuffer) {
			vkDestroyFramebuffer(Dev->_Device, Framebuffer, nullptr);
		});

		if (Resources)
		{
			Resources->BeginFrame();
		}
		if (BLASes)
		{
			BLASes->BeginFrame();
		}
	}

	void DeviceVulkan::EndFrame()
	{
		// Blocks until the GPU has done the frame before: what paces the CPU, not only a readback
		PROFILE_SCOPE("Wait for GPU (last frame's timings)", Wait);
		_Profiler.EndFrame();
	}


	void DeviceVulkan::WaitForFence(SPtr<FenceVulkan> fence, uint64_t timeout)
	{
		PROFILE_CPU(CpuCounter_Vulkan_FenceWaitTime, Wait);

		vkWaitForFences(_Device, 1, &fence->_Fence, true, timeout);
	}

	void DeviceVulkan::ResetFence(SPtr<FenceVulkan> fence)
	{
		vkResetFences(_Device, 1, &fence->_Fence);
	}

	bool DeviceVulkan::AcqureNextImage(SwapchainVulkan* swapchain, VkSemaphore signalSemaphore, uint32_t& imageIndex)
	{
		PROFILE_CPU(CpuCounter_Vulkan_AcquireImageTime, Wait);

		VkResult Result = vkAcquireNextImageKHR(_Device, swapchain->swapChain, UINT64_MAX, signalSemaphore, nullptr, &imageIndex);

		if (Result == VK_ERROR_OUT_OF_DATE_KHR)
		{
			return false;
		}

		VK_CHECK(Result);
		return true;
	}

	void DeviceVulkan::Submit(CommandBufferVulkan* Buffer, SPtr<FenceVulkan> fence, uint32_t waitSemaphoresCount, VkSemaphore* waitSemaphores, uint32_t signalSemaphoresCount, VkSemaphore* signalSemaphores)
	{
		PROFILE_CPU(CpuCounter_Vulkan_SubmitTime, Frame);
		Uploads.Flush(); // what is submitted sees them

		VkPipelineStageFlags waitStages[] = {
			VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
			VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
			VK_PIPELINE_STAGE_ALL_COMMANDS_BIT
		};

		VkSubmitInfo submit_info;
		submit_info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
		submit_info.pNext = nullptr;
		submit_info.waitSemaphoreCount = waitSemaphoresCount;
		submit_info.pWaitSemaphores = waitSemaphores;
		submit_info.pWaitDstStageMask = waitStages;
		submit_info.commandBufferCount = 1;
		submit_info.pCommandBuffers = &Buffer->_GetHandle();
		submit_info.signalSemaphoreCount = signalSemaphoresCount;
		submit_info.pSignalSemaphores = signalSemaphores;

		if (fence)
		{
			VK_CHECK(vkQueueSubmit(_ComputeQueue, 1, &submit_info, fence->_Fence));
		}
		else
		{
			VK_CHECK(vkQueueSubmit(_ComputeQueue, 1, &submit_info, VK_NULL_HANDLE));
		}
	}

	void DeviceVulkan::Submit(CommandBufferVulkan* Buffer)
	{
		PROFILE_CPU(CpuCounter_Vulkan_SubmitTime, Frame);
		Uploads.Flush(); // what is submitted sees them

		VkSubmitInfo submit_info;
		submit_info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
		submit_info.pNext = nullptr;
		submit_info.waitSemaphoreCount = 0;
		submit_info.pWaitSemaphores = nullptr;
		submit_info.pWaitDstStageMask = nullptr;
		submit_info.commandBufferCount = 1;
		submit_info.pCommandBuffers = &Buffer->_CmdBuf;
		submit_info.signalSemaphoreCount = 0;
		submit_info.pSignalSemaphores = nullptr;

		VK_CHECK(vkQueueSubmit(_ComputeQueue, 1, &submit_info, NULL));
	}

	void DeviceVulkan::QueueWaitIdle()
	{
		PROFILE_CPU(CpuCounter_Vulkan_QueueWaitIdleTime, Stall);
		Uploads.Flush();

		VK_CHECK(vkQueueWaitIdle(_ComputeQueue));
	}

	void DeviceVulkan::Present(SwapchainVulkan* swapchain, uint32_t imageIndex, VkSemaphore waitSemaphore)
	{
		PROFILE_CPU(CpuCounter_Vulkan_PresentTime, Wait);

		VkPresentInfoKHR presentInfo{};
		presentInfo.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;

		presentInfo.waitSemaphoreCount = 1;
		presentInfo.pWaitSemaphores = &waitSemaphore;

		VkSwapchainKHR swapChains[] = { swapchain->swapChain };
		presentInfo.swapchainCount = 1;
		presentInfo.pSwapchains = swapChains;

		presentInfo.pImageIndices = &imageIndex;

		if (vkQueuePresentKHR(_ComputeQueue, &presentInfo) != VK_SUCCESS)
		{
			swapchain->IsOutdated = true;
		}
	}

	VkPipelineLayout DeviceVulkan::_CreatePipelineLayout(CompiledShaderBytecodeReflection& Reflection, PipelineDescriptorSetLayoutsVulkan& OutSetLayouts)
	{
		// TODO: Caching scheme
		for (int i = 0; i < Reflection.DescriptorSets.size(); i++)
		{
			auto& setInfo = Reflection.DescriptorSets[i];

			VkDescriptorSetLayoutBindingFlagsCreateInfo bindingFlagsInfo;
			bindingFlagsInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO;
			bindingFlagsInfo.pNext = nullptr;
			bindingFlagsInfo.bindingCount = setInfo.BindingFlags.size();
			bindingFlagsInfo.pBindingFlags = setInfo.BindingFlags.data();

			VkDescriptorSetLayoutCreateInfo setLayoutInfo;
			setLayoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
			setLayoutInfo.pNext = nullptr;
			setLayoutInfo.flags = 0;
			setLayoutInfo.bindingCount = setInfo.Bindings.size();
			setLayoutInfo.pBindings = setInfo.Bindings.data();

			OutSetLayouts.VariableCountMax[i] = setInfo.VariableCountMax;
			if (setInfo.VariableCountMax > 0)
			{
				setLayoutInfo.pNext = &bindingFlagsInfo;
			}

			OutSetLayouts.UsedLayouts++;
			VK_CHECK(vkCreateDescriptorSetLayout(_Device, &setLayoutInfo, nullptr, &OutSetLayouts.Layouts[i]));

			AddProfilingCount(CountingCounter_Vulkan_PipelineLayouts, 1);
		}

		VkPipelineLayoutCreateInfo layoutInfo;
		layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
		layoutInfo.pNext = nullptr;
		layoutInfo.flags = 0;
		layoutInfo.setLayoutCount = Reflection.DescriptorSets.size();
		layoutInfo.pSetLayouts = OutSetLayouts.Layouts;
		layoutInfo.pushConstantRangeCount = Reflection.PushConstants.size();
		layoutInfo.pPushConstantRanges = Reflection.PushConstants.data();

		VkPipelineLayout Layout;
		VK_CHECK(vkCreatePipelineLayout(_Device, &layoutInfo, nullptr, &Layout));

		return Layout;
	}

	VkDescriptorSet DeviceVulkan::_CreateDescriptorSet(const PipelineDescriptorSetLayoutsVulkan& SetLayouts, int Index)
	{
		const bool ValidIndex = Index >= 0 && Index < int(SetLayouts.UsedLayouts);
		const bool HasLayout  = ValidIndex && SetLayouts.Layouts[Index] != VK_NULL_HANDLE;

		if (!HasLayout)
		{
			Log::Error("Descriptor set %d is absent from the pipeline layout. Rebuild shaders for the active configuration.", Index);
			COLUMBUS_ASSERT_MESSAGE(false, "Descriptor set is absent from the pipeline layout. Rebuild shaders for the active configuration.");
			return VK_NULL_HANDLE;
		}

		// only for variable descriptor counts
		VkDescriptorSetVariableDescriptorCountAllocateInfo descriptorSetCounts;
		descriptorSetCounts.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_ALLOCATE_INFO;
		descriptorSetCounts.pNext = nullptr;
		descriptorSetCounts.descriptorSetCount = 1;
		descriptorSetCounts.pDescriptorCounts = &SetLayouts.VariableCountMax[Index];

		VkDescriptorSetAllocateInfo descriptorSetInfo;
		descriptorSetInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
		descriptorSetInfo.pNext = nullptr;
		descriptorSetInfo.descriptorPool = _DescriptorPool;
		descriptorSetInfo.descriptorSetCount = 1;
		descriptorSetInfo.pSetLayouts = &SetLayouts.Layouts[Index];

		if (SetLayouts.VariableCountMax[Index] > 0)
		{
			descriptorSetInfo.pNext = &descriptorSetCounts;
		}

		VkDescriptorSet result;

		AddProfilingCount(CountingCounter_Vulkan_DescriptorSets, 1);

		VK_CHECK(vkAllocateDescriptorSets(_Device, &descriptorSetInfo, &result));

		return result;
	}

	void DeviceVulkan::_SetDebugName(uint64_t ObjectHandle, VkObjectType Type, const char* Name)
	{
		if (IsVulkanDebugEnabled())
		{
			VkDebugUtilsObjectNameInfoEXT nameInfo;
			nameInfo.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT;
			nameInfo.pNext = nullptr;
			nameInfo.objectType = Type;
			nameInfo.objectHandle = ObjectHandle;
			nameInfo.pObjectName = Name;
			VK_CHECK(VkFunctions.vkSetDebugUtilsObjectName(_Device, &nameInfo));
		}
	}

	TextureVulkan* DeviceVulkan::_CreateTexture(const TextureDesc2& Desc)
	{
		const TextureDesc2 NormalizedDesc = TextureUtils::NormalizeTextureDesc(Desc);
		auto result = new TextureVulkan(NormalizedDesc);

		VkImageCreateInfo imageInfo{};
		imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
		imageInfo.pNext = NULL;
		imageInfo.flags = TextureTypeToImageFlagsVk(NormalizedDesc.Type);
		imageInfo.imageType = TextureTypeToImageTypeVk(NormalizedDesc.Type);
		imageInfo.format = TextureFormatToVK(NormalizedDesc.Format);
		imageInfo.extent.width = NormalizedDesc.Width;
		imageInfo.extent.height = NormalizedDesc.Height;
		imageInfo.extent.depth = NormalizedDesc.Depth;
		imageInfo.mipLevels = NormalizedDesc.Mips;
		imageInfo.arrayLayers = NormalizedDesc.ArrayLayers;
		imageInfo.samples = SampleCountToVk(NormalizedDesc.Samples);
		imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
		imageInfo.usage = TextureUsageToImageUsageVk(NormalizedDesc.Usage) | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT; // TODO
		imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		imageInfo.queueFamilyIndexCount = 1;
		imageInfo.pQueueFamilyIndices = &_FamilyIndex;
		imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

		VmaAllocationCreateInfo vmaallocInfo = {};
		vmaallocInfo.usage = VMA_MEMORY_USAGE_AUTO;
		VK_CHECK(vmaCreateImage(_Allocator, &imageInfo, &vmaallocInfo, &result->_Image, &result->_Allocation, nullptr));

		VmaAllocationInfo allocationInfo;
		vmaGetAllocationInfo(_Allocator, result->_Allocation, &allocationInfo);
		result->SetSize(allocationInfo.size);

		AddProfilingMemory(MemoryCounter_Vulkan_AllocatedImages, allocationInfo.size);
		AddProfilingCount(CountingCounter_Vulkan_Images, 1);

		result->_Layout = VK_IMAGE_LAYOUT_UNDEFINED;

		return result;
	}

}
