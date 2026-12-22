#include "DeviceVulkan.h"
#include "Counters.h"
#include "AccelerationStructureVulkan.h"
#include "Graphics/Core/AccelerationStructure.h"
#include "Profiling/Profiling.h"
#include "Core/Tasks.h"

#include <algorithm>

IMPLEMENT_COUNTING_PROFILING_COUNTER("BLAS count", PROFILING_CATEGORY_VULKAN_LOW_LEVEL, CountingCounter_Vulkan_BLASes, false);
IMPLEMENT_COUNTING_PROFILING_COUNTER("TLAS count", PROFILING_CATEGORY_VULKAN_LOW_LEVEL, CountingCounter_Vulkan_TLASes, false);

static constexpr uint64_t TransformAlignment = 16;
static constexpr uint64_t ScratchAlignment   = 256;

namespace Columbus
{
	static VkBuildAccelerationStructureFlagsKHR GetBuildFlags(const AccelerationStructureDesc& Desc)
	{
		VkBuildAccelerationStructureFlagsKHR Flags = Desc.PreferFastBuild
			? VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR
			: VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;

		if (Desc.AllowUpdate)
			Flags |= VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR;
		else if (Desc.Type == AccelerationStructureType::BLAS)
			Flags |= VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_COMPACTION_BIT_KHR; // see CompactAccelerationStructure

		return Flags;
	}

	static VkAccelerationStructureGeometryTrianglesDataKHR GetTrianglesBLAS(const AccelerationStructureDesc& Desc)
	{
		VkAccelerationStructureGeometryTrianglesDataKHR result{};
		result.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
		result.vertexFormat = Desc.VertexFormat == AccelerationStructureVertexFormat::Snorm16x4 ? VK_FORMAT_R16G16B16A16_SNORM : VK_FORMAT_R32G32B32_SFLOAT;
		result.vertexData.deviceAddress = Desc.VerticesAddress;
		result.vertexStride = Desc.VertexStride;
		result.maxVertex = (uint32_t)std::max(Desc.VerticesCount - 1, 0);
		result.indexType = VK_INDEX_TYPE_UINT32;
		result.indexData.deviceAddress = Desc.IndicesAddress;
		return result;
	}

	static VkAccelerationStructureInstanceKHR MakeInstanceTLAS(const AccelerationStructureInstance& Instance, u32 Index)
	{
		VkAccelerationStructureInstanceKHR Result{};
		*((Columbus::Vector4*)Result.transform.matrix[0]) = Instance.Transform.GetRow(0);
		*((Columbus::Vector4*)Result.transform.matrix[1]) = Instance.Transform.GetRow(1);
		*((Columbus::Vector4*)Result.transform.matrix[2]) = Instance.Transform.GetRow(2);

		Result.instanceCustomIndex = Index; // TODO
		Result.mask = Instance.Mask;
		Result.instanceShaderBindingTableRecordOffset = 0;
		Result.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR |
			(Instance.AlphaTested ? VK_GEOMETRY_INSTANCE_FORCE_NO_OPAQUE_BIT_KHR : VK_GEOMETRY_INSTANCE_FORCE_OPAQUE_BIT_KHR);
		Result.accelerationStructureReference = Instance.Blas == nullptr ? 0 : static_cast<AccelerationStructureVulkan*>(Instance.Blas)->_DeviceAddress; // TODO
		return Result;
	}

	static VkAccelerationStructureGeometryInstancesDataKHR PrepareInstancesTLAS(const AccelerationStructureDesc& Desc, DeviceVulkan* Device, Buffer*& InstancesBuffer)
	{
		std::vector<VkAccelerationStructureInstanceKHR> instances(Desc.Instances.size());
		for (size_t i = 0; i < instances.size(); i++)
			instances[i] = MakeInstanceTLAS(Desc.Instances[i], (u32)i);

		BufferDesc InstancesDesc(instances.size() * sizeof(VkAccelerationStructureInstanceKHR), BufferType::AccelerationStructureInput);
		InstancesDesc.Alignment = TransformAlignment;
		InstancesBuffer = Device->CreateBuffer(InstancesDesc, instances.data());

		VkDeviceOrHostAddressConstKHR instanceDataDeviceAddress{};
		instanceDataDeviceAddress.deviceAddress = Device->GetBufferDeviceAddress(InstancesBuffer);

		VkAccelerationStructureGeometryInstancesDataKHR result;
		result.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
		result.pNext = nullptr;
		result.arrayOfPointers = VK_FALSE;
		result.data = instanceDataDeviceAddress;

		return result;
	}

	// The structure itself, empty: its memory, handle and address
	static void CreateStorage(DeviceVulkan* Device, AccelerationStructureVulkan* Structure, VkAccelerationStructureTypeKHR Type, u64 Size)
	{
		Structure->_Buffer = Device->CreateBuffer({ Size, BufferType::AccelerationStructureStorage }, nullptr);
		Structure->SetSize(Structure->_Buffer->GetSize());

		VkAccelerationStructureCreateInfoKHR CreateInfo{ VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR };
		CreateInfo.buffer = static_cast<BufferVulkan*>(Structure->_Buffer)->_Buffer;
		CreateInfo.size   = Size;
		CreateInfo.type   = Type;
		VK_CHECK(Device->VkFunctions.vkCreateAccelerationStructure(Device->_Device, &CreateInfo, nullptr, &Structure->_Handle));

		VkAccelerationStructureDeviceAddressInfoKHR AddressInfo{ VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR };
		AddressInfo.accelerationStructure = Structure->_Handle;
		Structure->_DeviceAddress = Device->VkFunctions.vkGetAccelerationStructureDeviceAddress(Device->_Device, &AddressInfo);
	}

	AccelerationStructure* DeviceVulkan::CreateAccelerationStructure(const AccelerationStructureDesc& Desc)
	{
		if (!SupportsRayTracing())
			return nullptr;

		auto result = new AccelerationStructureVulkan(Desc);

		VkAccelerationStructureTypeKHR type;
		uint32_t numPrimitives = 0;

		// Build info
		VkAccelerationStructureGeometryKHR accelerationStructureGeometry{};
		accelerationStructureGeometry.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
		accelerationStructureGeometry.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;

		if (Desc.Type == AccelerationStructureType::BLAS)
		{
			accelerationStructureGeometry.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
			accelerationStructureGeometry.geometry.triangles = GetTrianglesBLAS(Desc);
			if (Desc.HasTransform)
			{
				COLUMBUS_ASSERT_MESSAGE(!Desc.AllowUpdate, "The transform is only kept for the first build");
				accelerationStructureGeometry.geometry.triangles.transformData.deviceAddress = 1; // sizes depend on having one; set below
			}
			type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
			numPrimitives = Desc.IndicesCount / 3;

			AddProfilingCount(CountingCounter_Vulkan_BLASes, 1);
		} else
		{
			accelerationStructureGeometry.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
			accelerationStructureGeometry.geometry.instances = PrepareInstancesTLAS(Desc, this, result->_InstancesBuffer);
			type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
			numPrimitives = Desc.Instances.size();

			AddProfilingCount(CountingCounter_Vulkan_TLASes, 1);
		}

		VkAccelerationStructureBuildGeometryInfoKHR accelerationStructureBuildGeometryInfo{};
		accelerationStructureBuildGeometryInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
		accelerationStructureBuildGeometryInfo.type = type;
		accelerationStructureBuildGeometryInfo.flags = GetBuildFlags(Desc);
		accelerationStructureBuildGeometryInfo.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
		accelerationStructureBuildGeometryInfo.geometryCount = 1;
		accelerationStructureBuildGeometryInfo.pGeometries = &accelerationStructureGeometry;

		// Get size info
		VkAccelerationStructureBuildSizesInfoKHR accelerationStructureBuildSizesInfo{};
		accelerationStructureBuildSizesInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
		VkFunctions.vkGetAccelerationStructureBuildSizes(_Device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &accelerationStructureBuildGeometryInfo, &numPrimitives, &accelerationStructureBuildSizesInfo);

		CreateStorage(this, result, type, accelerationStructureBuildSizesInfo.accelerationStructureSize);

		accelerationStructureBuildGeometryInfo.dstAccelerationStructure = result->_Handle;

		// BLASes are built by the upload queue, with its scratch memory
		if (Desc.Type == AccelerationStructureType::BLAS)
		{
			const VkTransformMatrixKHR Transform = {
				Desc.Scale.X, 0.0f, 0.0f, Desc.Translation.X,
				0.0f, Desc.Scale.Y, 0.0f, Desc.Translation.Y,
				0.0f, 0.0f, Desc.Scale.Z, Desc.Translation.Z
			};
			const u64 IndicesSize = Desc.Indices != nullptr ? Desc.IndicesCount * sizeof(u32) : 0;
			if (IndicesSize > 0 || Desc.HasTransform)
			{
				const HUploadQueue::HStaging Staging = Uploads.Stage(sizeof(Transform) + IndicesSize, TransformAlignment);
				memcpy(Staging.Mapped, &Transform, sizeof(Transform));
				if (Desc.HasTransform)
					accelerationStructureGeometry.geometry.triangles.transformData.deviceAddress = Staging.Address;
				if (IndicesSize > 0)
				{
					memcpy(Staging.Mapped + sizeof(Transform), Desc.Indices, IndicesSize);
					accelerationStructureGeometry.geometry.triangles.indexData.deviceAddress = Staging.Address + sizeof(Transform);
				}
			}
			result->GetDescMut().Indices = nullptr;
			Uploads.BuildBLAS(result, accelerationStructureBuildGeometryInfo, accelerationStructureGeometry, numPrimitives, accelerationStructureBuildSizesInfo.buildScratchSize);
		}

		// Scratch memory of its own, for the builds and updates of every frame
		if (Desc.Type == AccelerationStructureType::TLAS || Desc.AllowUpdate)
		{
			const u64 scratchSize = std::max<u64>(accelerationStructureBuildSizesInfo.buildScratchSize, Desc.AllowUpdate ? accelerationStructureBuildSizesInfo.updateScratchSize : 0);
			BufferDesc ScratchDesc(scratchSize, BufferType::UAV, true);
			ScratchDesc.Alignment = ScratchAlignment;
			result->_ScratchBuffer = CreateBuffer(ScratchDesc, nullptr);
		}

		if (Desc.Type == AccelerationStructureType::TLAS)
		{
			accelerationStructureBuildGeometryInfo.scratchData.deviceAddress = GetBufferDeviceAddress(result->_ScratchBuffer);

			VkAccelerationStructureBuildRangeInfoKHR Range{};
			Range.primitiveCount = numPrimitives;
			VkAccelerationStructureBuildRangeInfoKHR* Ranges = &Range;

			auto commandBuffer = CreateCommandBufferShared();
			commandBuffer->Begin();
			VkFunctions.vkCmdBuildAccelerationStructures(commandBuffer->_CmdBuf, 1, &accelerationStructureBuildGeometryInfo, &Ranges);
			commandBuffer->End();
			Submit(commandBuffer.get());
			QueueWaitIdle();
		}

		return result;
	}

	AccelerationStructure* DeviceVulkan::CompactAccelerationStructure(AccelerationStructure* AS)
	{
		auto Source = static_cast<AccelerationStructureVulkan*>(AS);
		if (Source->_CompactedSize == 0 || Source->_CompactedSize >= Source->_Buffer->GetDesc().Size)
			return nullptr;

		auto Result = new AccelerationStructureVulkan(AS->GetDesc());
		CreateStorage(this, Result, VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, Source->_CompactedSize);
		AddProfilingCount(CountingCounter_Vulkan_BLASes, 1);

		VkCopyAccelerationStructureInfoKHR Copy{ VK_STRUCTURE_TYPE_COPY_ACCELERATION_STRUCTURE_INFO_KHR };
		Copy.src  = Source->_Handle;
		Copy.dst  = Result->_Handle;
		Copy.mode = VK_COPY_ACCELERATION_STRUCTURE_MODE_COMPACT_KHR;
		VkFunctions.vkCmdCopyAccelerationStructure(Uploads.GetCommandBuffer()->_CmdBuf, &Copy);
		Uploads.Use(Source->_Handle);
		Uploads.Use(Result->_Handle);
		return Result;
	}

	void DeviceVulkan::DestroyAccelerationStructureDeferred(AccelerationStructure* AS)
	{
		if (AS == nullptr)
			return;

		AccelerationStructureDeferredDestroys.push_back(ResourceDeferredDestroyVulkan<AccelerationStructure*> {
			.Resource = AS,
			.FramesLasted = 0,
		});
	}

	void DeviceVulkan::DestroyAccelerationStructure(AccelerationStructure* AS)
	{
		if (AS == nullptr)
			return;

		auto vkas = static_cast<AccelerationStructureVulkan*>(AS);
		COLUMBUS_ASSERT(vkas);
		Uploads.WaitFor(vkas->_Handle);

		if (AS->GetDesc().Type == AccelerationStructureType::BLAS)
		{
			RemoveProfilingCount(CountingCounter_Vulkan_BLASes, 1);
		} else
		{
			RemoveProfilingCount(CountingCounter_Vulkan_TLASes, 1);
		}

		VkFunctions.vkDestroyAccelerationStructure(_Device, vkas->_Handle, nullptr);

		DestroyBuffer(vkas->_Buffer);
		DestroyBuffer(vkas->_InstancesBuffer);
		DestroyBuffer(vkas->_ScratchBuffer);

		delete AS;
	}

	void DeviceVulkan::UpdateAccelerationStructureBuffer(AccelerationStructure* AS, u32 NumPrimitives)
	{
		auto vkas = static_cast<AccelerationStructureVulkan*>(AS);

		assert(AS->GetDesc().Type == AccelerationStructureType::TLAS);

		const std::vector<AccelerationStructureInstance>& Instances = AS->GetDesc().Instances;
		COLUMBUS_ASSERT(NumPrimitives <= Instances.size());
		if (NumPrimitives == 0)
			return;

		// Each made on the stack and stored whole: its bitfields would read this memory back, which is slow
		auto* Records = (VkAccelerationStructureInstanceKHR*)Uploads.MapBuffer(vkas->_InstancesBuffer, 0, sizeof(VkAccelerationStructureInstanceKHR) * NumPrimitives);
		TaskSystem::Get().ParallelFor("Write instances", NumPrimitives, 1024, [&](u32 Begin, u32 End)
		{
			for (u32 i = Begin; i < End; i++)
				Records[i] = MakeInstanceTLAS(Instances[i], i);
		}, EProfileColour::Geometry);
	}

	void CommandBufferVulkan::BuildAccelerationStructure(AccelerationStructure* AS, u32 NumPrimitives, AccelerationStructureBuildMode Mode)
	{
		auto vkas = static_cast<AccelerationStructureVulkan*>(AS);
		const AccelerationStructureDesc& Desc = AS->GetDesc();
		const bool bUpdate = Mode == AccelerationStructureBuildMode::Update && Desc.AllowUpdate;

		COLUMBUS_ASSERT(Mode == AccelerationStructureBuildMode::Build || Desc.AllowUpdate);

		VkAccelerationStructureGeometryKHR accelerationStructureGeometry{};
		accelerationStructureGeometry.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
		accelerationStructureGeometry.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;

		VkAccelerationStructureTypeKHR Type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
		if (Desc.Type == AccelerationStructureType::BLAS)
		{
			accelerationStructureGeometry.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
			accelerationStructureGeometry.geometry.triangles = GetTrianglesBLAS(Desc);
			Type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
		}
		else
		{
			VkDeviceOrHostAddressConstKHR instanceDataDeviceAddress{};
			instanceDataDeviceAddress.deviceAddress = vkas->_InstancesBuffer->GetDeviceAddress();

			VkAccelerationStructureGeometryInstancesDataKHR instances;
			instances.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
			instances.pNext = nullptr;
			instances.arrayOfPointers = VK_FALSE;
			instances.data = instanceDataDeviceAddress;

			accelerationStructureGeometry.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
			accelerationStructureGeometry.geometry.instances = instances;
			Type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
		}

		VkAccelerationStructureBuildGeometryInfoKHR accelerationStructureBuildGeometryInfo{};
		accelerationStructureBuildGeometryInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
		accelerationStructureBuildGeometryInfo.type = Type;
		accelerationStructureBuildGeometryInfo.flags = GetBuildFlags(Desc);
		accelerationStructureBuildGeometryInfo.mode = bUpdate
			? VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR
			: VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
		accelerationStructureBuildGeometryInfo.geometryCount = 1;
		accelerationStructureBuildGeometryInfo.pGeometries = &accelerationStructureGeometry;
		accelerationStructureBuildGeometryInfo.srcAccelerationStructure = bUpdate ? vkas->_Handle : VK_NULL_HANDLE;
		accelerationStructureBuildGeometryInfo.dstAccelerationStructure = vkas->_Handle;
		accelerationStructureBuildGeometryInfo.scratchData.deviceAddress = vkas->_ScratchBuffer->GetDeviceAddress();

		// Build ranges
		VkAccelerationStructureBuildRangeInfoKHR accelerationStructureBuildRangeInfo{};
		accelerationStructureBuildRangeInfo.primitiveCount = NumPrimitives;
		accelerationStructureBuildRangeInfo.primitiveOffset = 0;
		accelerationStructureBuildRangeInfo.firstVertex = 0;
		accelerationStructureBuildRangeInfo.transformOffset = 0;
		std::vector<VkAccelerationStructureBuildRangeInfoKHR*> accelerationBuildStructureRangeInfos = { &accelerationStructureBuildRangeInfo };

		_Functions.vkCmdBuildAccelerationStructures(_CmdBuf, 1, &accelerationStructureBuildGeometryInfo, accelerationBuildStructureRangeInfos.data());
	}

}
