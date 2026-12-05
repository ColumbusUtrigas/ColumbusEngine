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

	class AccelerationStructure;

	struct AccelerationStructureInstance
	{
		Matrix Transform;
		AccelerationStructure* Blas;

		// Non-opaque for rays without RAY_FLAG_FORCE_OPAQUE, so their any-hit shader can reject
		// cut-out texels. Every other instance is forced opaque and never invokes any-hit.
		bool AlphaTested = false;
	};

	struct AccelerationStructureDesc
	{
		AccelerationStructureType Type;

		// BLAS-only
		Buffer* Vertices;
		Buffer* Indices;
		int VerticesCount;
		int IndicesCount;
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
