#pragma once

#include <Core/Types.h>

namespace Columbus
{

	enum class BufferType
	{
		Array,
		Index,
		Constant,
		UAV,
		AccelerationStructureStorage,
		AccelerationStructureInput,
		ShaderBindingTable,
		IndirectArgs, // written by compute shaders, consumed by indirect dispatches
	};

	enum class BufferMapAccess
	{
		Read,
		Write,
		ReadWrite
	};

	enum class BufferUsage
	{
		Static,
		Dynamic,
		Stream
	};

	enum class BufferCpuAccess
	{
		Read,
		Write,
		Copy
	};

	struct BufferDesc
	{
		uint64 Size = 0;
		uint64 Alignment = 0;
		BufferUsage Usage = BufferUsage::Static;
		BufferType BindFlags = BufferType::Array;
		BufferCpuAccess CpuAccess = BufferCpuAccess::Write;
		uint32 MiscFlags = 0;
		uint32 StructureByteStride = 0;
		bool UsedInAccelerationStructure = false;
		bool UsedAsIndexBuffer = false; // also bindable with vkCmdBindIndexBuffer
		bool HostVisible = false; // TODO: should this be separated into a buffer type?

		BufferDesc() {}
		BufferDesc(uint64 Size, BufferType BindFlags, bool UsedInAccelerationStructure = false) :
			Size(Size), BindFlags(BindFlags), UsedInAccelerationStructure(UsedInAccelerationStructure) {}
		BufferDesc(
			uint64 Size,
			BufferType BindFlags,
			BufferUsage Usage,
			BufferCpuAccess CpuAccess
		) :
			Size(Size),
			BindFlags(BindFlags),
			Usage(Usage),
			CpuAccess(CpuAccess) {}

		bool operator==(const BufferDesc&) const = default;
	};

	struct HashBufferDesc
	{
		size_t operator()(const BufferDesc&) const;
	};

	class Buffer
	{
	protected:
		BufferDesc Desc;
		u64 Size = 0; // allocation size, occupied memory
		u64 DeviceAddress = 0;

		Buffer(const BufferDesc& Desc) : Desc(Desc) {}
	public:
		const BufferDesc& GetDesc() const { return Desc; }
		virtual void* GetHandle() = 0;

		u64 GetSize() const { return Size; }
		u64 GetDeviceAddress() const { return DeviceAddress; }

		virtual ~Buffer() = default;
	};

}
