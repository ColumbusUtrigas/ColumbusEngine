#include "BLASSystem.h"
#include "Graphics/Core/AccelerationStructure.h"
#include "Profiling/Profiling.h"

DECLARE_MEMORY_PROFILING_COUNTER(MemoryCounter_SceneBLAS); // World.cpp

namespace Columbus
{
	static constexpr int CompactionsPerFrame = 256;

	BLASSystem::~BLASSystem()
	{
		for (int i = 0; i < (int)Structures.Size(); i++)
			Device->DestroyAccelerationStructure(Structures.Data()[i]);
	}

	HGPUBLAS BLASSystem::Add(const HBLASRequest& Request)
	{
		const u32 IndexCount = Request.ResidentIndices != 0 ? Request.ResidentIndexCount : (u32)Request.Indices.size();
		if (!Device->SupportsRayTracing() || Request.Positions == 0 || IndexCount < 3)
			return {};
		COLUMBUS_ASSERT(!Request.AllowRefit || Request.ResidentIndices != 0);

		AccelerationStructureDesc Desc;
		Desc.Type            = AccelerationStructureType::BLAS;
		Desc.VerticesAddress = Request.Positions;
		Desc.IndicesAddress  = Request.ResidentIndices;
		Desc.Indices         = Request.ResidentIndices == 0 ? Request.Indices.data() : nullptr;
		Desc.VerticesCount   = (int)Request.VertexCount;
		Desc.IndicesCount    = (int)IndexCount;
		Desc.AllowUpdate     = Request.AllowRefit;
		Desc.PreferFastBuild = Request.AllowRefit;
		if (Request.FloatPositions)
		{
			Desc.VertexFormat = AccelerationStructureVertexFormat::Float3;
			Desc.VertexStride = 16;
		}
		else
		{
			Desc.VertexFormat = AccelerationStructureVertexFormat::Snorm16x4;
			Desc.VertexStride = 8;
			Desc.HasTransform = true;
			Desc.Translation  = Request.PositionCentre;
			Desc.Scale        = Request.PositionStep * 32767.0f; // snorm: s16 / 32767
		}

		AccelerationStructure* Structure = Device->CreateAccelerationStructure(Desc);
		if (Structure == nullptr)
			return {};

		if (!Request.Name.empty())
			Device->SetDebugName(Structure, Request.Name.c_str());
		AddProfilingMemory(MemoryCounter_SceneBLAS, Structure->GetSize());
		const HGPUBLAS Handle = Structures.Add(Structure);
		if (!Desc.AllowUpdate)
			Compactions.push_back({ Handle, Request.Name });
		return Handle;
	}

	void BLASSystem::BeginFrame()
	{
		PROFILE_SCOPE("Compact BLASes", Geometry);
		for (int i = 0; i < CompactionsPerFrame && !Compactions.empty(); i++)
		{
			const HCompaction& Next = Compactions.front();
			if (AccelerationStructure** Structure = Structures.Get(Next.BLAS))
			{
				if (static_cast<AccelerationStructureVulkan*>(*Structure)->_CompactedSize == 0)
					break; // not built yet, nor those after it

				if (AccelerationStructure* Compacted = Device->CompactAccelerationStructure(*Structure))
				{
					if (!Next.Name.empty())
						Device->SetDebugName(Compacted, Next.Name.c_str());
					RemoveProfilingMemory(MemoryCounter_SceneBLAS, (*Structure)->GetSize());
					AddProfilingMemory(MemoryCounter_SceneBLAS, Compacted->GetSize());
					Device->DestroyAccelerationStructureDeferred(*Structure); // frames in flight trace it
					*Structure = Compacted;
				}
			}
			Compactions.pop_front();
		}
	}

	void BLASSystem::Remove(HGPUBLAS& Handle)
	{
		if (AccelerationStructure* Structure = Get(Handle))
		{
			RemoveProfilingMemory(MemoryCounter_SceneBLAS, Structure->GetSize());
			Device->DestroyAccelerationStructureDeferred(Structure);
			Structures.Remove(Handle);
		}
		Handle = {};
	}

	AccelerationStructure* BLASSystem::Get(HGPUBLAS Handle) const
	{
		AccelerationStructure* const* Found = Structures.Get(Handle);
		return Found != nullptr ? *Found : nullptr;
	}

	u64 BLASSystem::GetSize(HGPUBLAS Handle) const
	{
		const AccelerationStructure* Structure = Get(Handle);
		return Structure != nullptr ? Structure->GetSize() : 0;
	}

}
