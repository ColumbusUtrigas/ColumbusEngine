#pragma once

#include <Graphics/Core/Buffer.h>
#include <Math/Matrix.h>
#include <vector>

namespace Columbus
{

	enum class AccelerationStructureType
	{
		BLAS, // Bottom-level
		TLAS, // Top-level
	};

	enum class AccelerationStructureBuildMode
	{
		Build,
		Update,
	};

	enum class AccelerationStructureVertexFormat
	{
		Float3,
		Snorm16x4, // w ignored
	};

	class AccelerationStructure;

	struct AccelerationStructureInstance
	{
		Matrix Transform;
		AccelerationStructure* Blas;

		// Non-opaque for rays without RAY_FLAG_FORCE_OPAQUE, so their any-hit shader can reject
		// cut-out texels. Every other instance is forced opaque and never invokes any-hit.
		bool AlphaTested = false;

		// Ray masks select instances whose mask shares a bit with them; shadow rays use
		// RT_INSTANCE_MASK_SHADOW_CASTER (GPUScene.hlsli), which instances that cast no shadow lack,
		// all others RT_INSTANCE_MASK_VISIBLE, which shadow only instances and water lack. Those that see
		// water add RT_INSTANCE_MASK_WATER.
		u8 Mask = 0xFF;
	};

	static constexpr u8 RTInstanceMaskShadowCaster = 0x01; // mirrored in GPUScene.hlsli
	static constexpr u8 RTInstanceMaskWater        = 0x02; // water: only rays that ask for it, light goes through
	static constexpr u8 RTInstanceMaskVisible      = 0xFC;

	struct AccelerationStructureDesc
	{
		AccelerationStructureType Type;

		// BLAS-only: device addresses. Read by builds and updates only, so geometry that isn't
		// updated (AllowUpdate) can go once built.
		u64 VerticesAddress = 0;
		u64 IndicesAddress  = 0; // u32 triangle list
		const u32* Indices  = nullptr; // or here: copied, for the first build only
		int VerticesCount = 0;
		int IndicesCount  = 0;
		AccelerationStructureVertexFormat VertexFormat = AccelerationStructureVertexFormat::Float3;
		u32 VertexStride = sizeof(Vector3);
		// applied to the vertices by the build: Translation + Vertex * Scale. Scale can't have zeros.
		bool    HasTransform = false;
		Vector3 Translation = Vector3(0.0f);
		Vector3 Scale       = Vector3(1.0f);
		bool AllowUpdate = false;
		bool PreferFastBuild = false;

		// TLAS-only
		std::vector<AccelerationStructureInstance> Instances;
	};

	class AccelerationStructure
	{
	protected:
		AccelerationStructureDesc _Desc;
		AccelerationStructure(const AccelerationStructureDesc& Desc) : _Desc(Desc) {}

		u64 Size = 0;
	public:
		const AccelerationStructureDesc& GetDesc() const { return _Desc; }
		AccelerationStructureDesc& GetDescMut() { return _Desc; }

		u64 GetSize() const { return Size; }

		virtual ~AccelerationStructure() = default;
	};

}
