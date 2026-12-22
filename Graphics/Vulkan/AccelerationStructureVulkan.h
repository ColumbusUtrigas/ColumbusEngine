#pragma once

#include <Graphics/Core/GraphicsCore.h>
#include <vulkan/vulkan.h>

namespace Columbus
{

	class AccelerationStructureVulkan : public AccelerationStructure
	{
	public:
		VkAccelerationStructureKHR _Handle = 0;
		Buffer* _Buffer = nullptr;
		Buffer* _ScratchBuffer = nullptr;
		Buffer* _InstancesBuffer = nullptr; // TLAS only
		u64 _CompactedSize = 0; // what a static BLAS needs, known some time after its build

		uint64_t _DeviceAddress = 0;

	public:
		AccelerationStructureVulkan(const AccelerationStructureDesc& Desc) : AccelerationStructure(Desc) {}

		void SetSize(u64 SizeBytes)
		{
			Size = SizeBytes;
		}
	};

}
