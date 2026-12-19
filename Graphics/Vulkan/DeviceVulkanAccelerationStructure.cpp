#include "DeviceVulkan.h"
#include "Counters.h"
#include "AccelerationStructureVulkan.h"
#include "Graphics/Core/AccelerationStructure.h"
#include "Profiling/Profiling.h"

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

		return Flags;
	}

	static VkAccelerationStructureGeometryTrianglesDataKHR PrepareTrianglesBLAS(const AccelerationStructureDesc& Desc, DeviceVulkan* Device, Buffer*& TransformBuffer)
	{
		// TODO: move somewhere else
		// Setup identity transform matrix
		VkTransformMatrixKHR transformMatrix = {
			1.0f, 0.0f, 0.0f, 0.0f,
			0.0f, 1.0f, 0.0f, 0.0f,
			0.0f, 0.0f, 1.0f, 0.0f
		};
		BufferDesc TransformDesc(sizeof(transformMatrix), BufferType::AccelerationStructureInput);
		TransformDesc.Alignment = TransformAlignment;
		TransformBuffer = Device->CreateBuffer(TransformDesc, &transformMatrix);
		Device->SetDebugName(TransformBuffer, "BLAS Transform Buf");

		VkDeviceOrHostAddressConstKHR vertexBufferDeviceAddress{};
		VkDeviceOrHostAddressConstKHR indexBufferDeviceAddress{};
		VkDeviceOrHostAddressConstKHR transformBufferDeviceAddress{};

		vertexBufferDeviceAddress.deviceAddress = Device->GetBufferDeviceAddress(Desc.Vertices);
		transformBufferDeviceAddress.deviceAddress = Device->GetBufferDeviceAddress(TransformBuffer);
		indexBufferDeviceAddress.deviceAddress = Device->GetBufferDeviceAddress(Desc.Indices);

		VkAccelerationStructureGeometryTrianglesDataKHR result;
		result.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
		result.pNext = nullptr;
		result.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
		result.vertexData = vertexBufferDeviceAddress;
		result.vertexStride = sizeof(Columbus::Vector3);
		result.maxVertex = Desc.VerticesCount;
		result.indexType = VK_INDEX_TYPE_UINT32;
		result.indexData = indexBufferDeviceAddress;
		result.transformData = transformBufferDeviceAddress;

		return result;
	}

	static std::vector<VkAccelerationStructureInstanceKHR> FillInstancesTLAS(const AccelerationStructureDesc& Desc)
	{
		std::vector<VkAccelerationStructureInstanceKHR> instances(Desc.Instances.size());

		for (int i = 0; i < Desc.Instances.size(); i++)
		{
			VkTransformMatrixKHR transformMatrix;
			*((Columbus::Vector4*)transformMatrix.matrix[0]) = Desc.Instances[i].Transform.GetRow(0);
			*((Columbus::Vector4*)transformMatrix.matrix[1]) = Desc.Instances[i].Transform.GetRow(1);
			*((Columbus::Vector4*)transformMatrix.matrix[2]) = Desc.Instances[i].Transform.GetRow(2);

			instances[i].transform = transformMatrix;
			instances[i].instanceCustomIndex = i; // TODO
			instances[i].mask = Desc.Instances[i].Mask;
			instances[i].instanceShaderBindingTableRecordOffset = 0;
			instances[i].flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR |
				(Desc.Instances[i].AlphaTested ? VK_GEOMETRY_INSTANCE_FORCE_NO_OPAQUE_BIT_KHR : VK_GEOMETRY_INSTANCE_FORCE_OPAQUE_BIT_KHR);
			instances[i].accelerationStructureReference = Desc.Instances[i].Blas == nullptr ? 0 : static_cast<AccelerationStructureVulkan*>(Desc.Instances[i].Blas)->_DeviceAddress; // TODO
		}

		return instances;
	}

	static VkAccelerationStructureGeometryInstancesDataKHR PrepareInstancesTLAS(const AccelerationStructureDesc& Desc, DeviceVulkan* Device, Buffer*& InstancesBuffer)
	{
		std::vector<VkAccelerationStructureInstanceKHR> instances = FillInstancesTLAS(Desc);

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

		// BLAS/TLAS build buffer
		Buffer*& TransformOrInstancesBuffer = result->_TransformOrInstancesBuffer;

		if (Desc.Type == AccelerationStructureType::BLAS)
		{
			accelerationStructureGeometry.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
			accelerationStructureGeometry.geometry.triangles = PrepareTrianglesBLAS(Desc, this, TransformOrInstancesBuffer);
			type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
			numPrimitives = Desc.IndicesCount / 3;

			AddProfilingCount(CountingCounter_Vulkan_BLASes, 1);
		} else
		{
			accelerationStructureGeometry.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
			accelerationStructureGeometry.geometry.instances = PrepareInstancesTLAS(Desc, this, TransformOrInstancesBuffer);
			type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
			numPrimitives = Desc.Instances.size();

			AddProfilingCount(CountingCounter_Vulkan_TLASes, 1);

			BufferDesc UploadDesc = TransformOrInstancesBuffer->GetDesc();
			UploadDesc.HostVisible = true;

			for (Buffer*& UploadBuf : result->_InstancesUploadBuffers)
			{
				UploadBuf = CreateBuffer(UploadDesc, nullptr);
			}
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

		// Allocate AS storage buffer
		result->_Buffer = CreateBuffer({accelerationStructureBuildSizesInfo.accelerationStructureSize, BufferType::AccelerationStructureStorage}, nullptr);

		// AS create info
		VkAccelerationStructureCreateInfoKHR accelerationStructureCreateInfo{};
		accelerationStructureCreateInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR;
		accelerationStructureCreateInfo.buffer = static_cast<BufferVulkan*>(result->_Buffer)->_Buffer;
		accelerationStructureCreateInfo.size = accelerationStructureBuildSizesInfo.accelerationStructureSize;
		accelerationStructureCreateInfo.type = type;
		VkFunctions.vkCreateAccelerationStructure(_Device, &accelerationStructureCreateInfo, nullptr, &result->_Handle);

		// Get AS device memory address
		VkAccelerationStructureDeviceAddressInfoKHR accelerationDeviceAddressInfo{};
		accelerationDeviceAddressInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR;
		accelerationDeviceAddressInfo.accelerationStructure = result->_Handle;
		result->_DeviceAddress = VkFunctions.vkGetAccelerationStructureDeviceAddress(_Device, &accelerationDeviceAddressInfo);

		// Create a small scratch buffer used during build of the acceleration structure
		u64 scratchSize = accelerationStructureBuildSizesInfo.buildScratchSize;
		if (Desc.AllowUpdate)
			scratchSize = std::max<u64>(scratchSize, accelerationStructureBuildSizesInfo.updateScratchSize);
		BufferDesc ScratchDesc(scratchSize, BufferType::UAV, true);
		ScratchDesc.Alignment = ScratchAlignment;
		result->_ScratchBuffer = CreateBuffer(ScratchDesc, nullptr);
		u64 scratchBufferDeviceAddress = GetBufferDeviceAddress(result->_ScratchBuffer);

		accelerationStructureBuildGeometryInfo.dstAccelerationStructure = result->_Handle;
		accelerationStructureBuildGeometryInfo.scratchData.deviceAddress = scratchBufferDeviceAddress;

		// Build ranges
		VkAccelerationStructureBuildRangeInfoKHR accelerationStructureBuildRangeInfo{};
		accelerationStructureBuildRangeInfo.primitiveCount = numPrimitives;
		accelerationStructureBuildRangeInfo.primitiveOffset = 0;
		accelerationStructureBuildRangeInfo.firstVertex = 0;
		accelerationStructureBuildRangeInfo.transformOffset = 0;
		std::vector<VkAccelerationStructureBuildRangeInfoKHR*> accelerationBuildStructureRangeInfos = { &accelerationStructureBuildRangeInfo };

		// Execute build
		auto commandBuffer = CreateCommandBufferShared();
		commandBuffer->Begin();
		VkFunctions.vkCmdBuildAccelerationStructures(commandBuffer->_CmdBuf, 1, &accelerationStructureBuildGeometryInfo, accelerationBuildStructureRangeInfos.data());
		commandBuffer->End();
		Submit(commandBuffer.get());
		QueueWaitIdle();

		result->SetSize(result->_Buffer->GetSize());

		return result;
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

		if (AS->GetDesc().Type == AccelerationStructureType::BLAS)
		{
			RemoveProfilingCount(CountingCounter_Vulkan_BLASes, 1);
		} else
		{
			RemoveProfilingCount(CountingCounter_Vulkan_TLASes, 1);
		}

		VkFunctions.vkDestroyAccelerationStructure(_Device, vkas->_Handle, nullptr);

		for (Buffer*& UploadBuf : vkas->_InstancesUploadBuffers)
		{
			DestroyBuffer(UploadBuf);
			UploadBuf = nullptr;
		}

		DestroyBuffer(vkas->_Buffer);
		DestroyBuffer(vkas->_TransformOrInstancesBuffer);
		DestroyBuffer(vkas->_ScratchBuffer);

		delete AS;
	}

	void DeviceVulkan::UpdateAccelerationStructureBuffer(AccelerationStructure* AS, CommandBufferVulkan* CmdBuf, u32 NumPrimitives)
	{
		auto vkas = static_cast<AccelerationStructureVulkan*>(AS);

		assert(AS->GetDesc().Type == AccelerationStructureType::TLAS);

		std::vector<VkAccelerationStructureInstanceKHR> instances = FillInstancesTLAS(AS->GetDesc());

		// upload
		if (NumPrimitives > 0)
		{
			Buffer* UploadBuffer = vkas->_InstancesUploadBuffers[vkas->CurrentUploadId];
			vkas->CurrentUploadId++;
			vkas->CurrentUploadId = vkas->CurrentUploadId % 3;

			void* Ptr = MapBuffer(UploadBuffer);
			memcpy(Ptr, instances.data(), sizeof(VkAccelerationStructureInstanceKHR) * NumPrimitives);
			UnmapBuffer(UploadBuffer);

			CmdBuf->CopyBuffer(UploadBuffer, vkas->_TransformOrInstancesBuffer, 0, 0, sizeof(VkAccelerationStructureInstanceKHR) * NumPrimitives);
		}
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
			VkDeviceOrHostAddressConstKHR vertexBufferDeviceAddress{};
			vertexBufferDeviceAddress.deviceAddress = Desc.Vertices->GetDeviceAddress();

			VkDeviceOrHostAddressConstKHR indexBufferDeviceAddress{};
			indexBufferDeviceAddress.deviceAddress = Desc.Indices->GetDeviceAddress();

			VkDeviceOrHostAddressConstKHR transformBufferDeviceAddress{};
			transformBufferDeviceAddress.deviceAddress = vkas->_TransformOrInstancesBuffer->GetDeviceAddress();

			VkAccelerationStructureGeometryTrianglesDataKHR triangles;
			triangles.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
			triangles.pNext = nullptr;
			triangles.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
			triangles.vertexData = vertexBufferDeviceAddress;
			triangles.vertexStride = sizeof(Columbus::Vector3);
			triangles.maxVertex = Desc.VerticesCount;
			triangles.indexType = VK_INDEX_TYPE_UINT32;
			triangles.indexData = indexBufferDeviceAddress;
			triangles.transformData = transformBufferDeviceAddress;

			accelerationStructureGeometry.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
			accelerationStructureGeometry.geometry.triangles = triangles;
			Type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
		}
		else
		{
			VkDeviceOrHostAddressConstKHR instanceDataDeviceAddress{};
			instanceDataDeviceAddress.deviceAddress = vkas->_TransformOrInstancesBuffer->GetDeviceAddress();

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
