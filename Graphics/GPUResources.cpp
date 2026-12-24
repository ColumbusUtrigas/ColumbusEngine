#include "GPUResources.h"
#include "Profiling/Profiling.h"
#include "BLASSystem.h"
#include "Mesh.h"
#include "Core/Assert.h"
#include "Math/MathUtil.h"
#include "System/Log.h"
#include "Common/Float/Float.h"

#include <algorithm>
#include <cmath>
#include <cstring>

DECLARE_MEMORY_PROFILING_COUNTER(MemoryCounter_SceneMeshes); // World.cpp

namespace Columbus
{

	static bool SameHandle(HGPUTexture A, HGPUTexture B)
	{
		return A.index == B.index && A.generation == B.generation;
	}

	static bool SameHandle(HGPUMaterial A, HGPUMaterial B)
	{
		return A.index == B.index && A.generation == B.generation;
	}

	template <typename HandleType>
	static void EraseHandle(std::vector<HandleType>& Handles, HandleType Handle)
	{
		std::erase_if(Handles, [Handle](HandleType Other) { return SameHandle(Other, Handle); });
	}

	// Set 0 layout (see the header); must match the layout reflected from GPUScene.hlsli (see
	// ReflectCompiledShaderBytecode), binding flags included: only the last array is variable.
	static constexpr u32 TextureSetSamplers = 3; // one per TextureAddressMode

	static VkDescriptorSetLayout CreateTextureSetLayout(DeviceVulkan* Device, u32 MaxTextures)
	{
		const VkDescriptorBindingFlags BindingFlags[] = {
			0,
			0,
			VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT | VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT,
		};

		const VkDescriptorSetLayoutBinding Bindings[] = {
			{ 0, VK_DESCRIPTOR_TYPE_SAMPLER,        TextureSetSamplers, VK_SHADER_STAGE_ALL, nullptr },
			{ 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1,                  VK_SHADER_STAGE_ALL, nullptr },
			{ 2, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,  MaxTextures,        VK_SHADER_STAGE_ALL, nullptr },
		};

		VkDescriptorSetLayoutBindingFlagsCreateInfo BindingFlagsInfo{};
		BindingFlagsInfo.sType         = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO;
		BindingFlagsInfo.bindingCount  = (u32)std::size(BindingFlags);
		BindingFlagsInfo.pBindingFlags = BindingFlags;

		VkDescriptorSetLayoutCreateInfo LayoutInfo{};
		LayoutInfo.sType        = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
		LayoutInfo.pNext        = &BindingFlagsInfo;
		LayoutInfo.bindingCount = (u32)std::size(Bindings);
		LayoutInfo.pBindings    = Bindings;

		VkDescriptorSetLayout Layout = VK_NULL_HANDLE;
		VK_CHECK(vkCreateDescriptorSetLayout(Device->_Device, &LayoutInfo, nullptr, &Layout));
		return Layout;
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Lifetime

	GPUResources::GPUResources(DeviceVulkan* InDevice) : Device(InDevice)
	{
		BufferDesc InfoDesc;
		InfoDesc.Size      = sizeof(TextureInfo);
		InfoDesc.BindFlags = BufferType::UAV;
		TextureInfoBuffer = Device->CreateBuffer(InfoDesc, TextureInfo);
		Device->SetDebugName(TextureInfoBuffer, "GPUResources.TextureInfo");

		TextureLayout = CreateTextureSetLayout(Device, MaxTextures);
		for (int Copy = 0; Copy < MaxFramesInFlight; Copy++)
		{
			TextureSets[Copy] = Device->CreateDescriptorSetUnbounded(TextureLayout, MaxTextures);
			Device->UpdateDescriptorSet(TextureSets[Copy], 1, 0, TextureInfoBuffer);
			WriteSamplers(Copy);
		}

		BufferDesc Desc;
		Desc.Size      = MaxMaterials * sizeof(GPUMaterialCompact);
		Desc.BindFlags = BufferType::UAV;
		MaterialsBuffer = Device->CreateBuffer(Desc, nullptr);
		Device->SetDebugName(MaterialsBuffer, "GPUResources.Materials");
	}

	GPUResources::~GPUResources()
	{
		for (int Copy = 0; Copy < MaxFramesInFlight; Copy++)
		{
			Device->FreeDescriptorSet(TextureSets[Copy]);
		}

		vkDestroyDescriptorSetLayout(Device->_Device, TextureLayout, nullptr);

		Device->DestroyBuffer(TextureInfoBuffer);
		Device->DestroyBuffer(MaterialsBuffer);
		Device->DestroyBuffer(GeometryBuffer);
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Geometry pool

	template <typename RangeType>
	static void InsertFreeRange(std::vector<RangeType>& Free, u64 Offset, u64 Size)
	{
		auto It = std::lower_bound(Free.begin(), Free.end(), Offset, [](const auto& R, u64 V) { return R.Offset < V; });
		It = Free.insert(It, { Offset, Size });

		// coalesce with the next and the previous ranges
		if (It + 1 != Free.end() && It->Offset + It->Size == (It + 1)->Offset)
		{
			It->Size += (It + 1)->Size;
			Free.erase(It + 1);
		}
		if (It != Free.begin() && (It - 1)->Offset + (It - 1)->Size == It->Offset)
		{
			(It - 1)->Size += It->Size;
			Free.erase(It);
		}
	}

	void GPUResources::CreateGeometryPool(u64 Size)
	{
		PROFILE_SCOPE("Create geometry pool", Loading);
		if (GeometryBuffer != nullptr)
		{
			if (Size != GeometryCapacity)
				Log::Warning("Geometry pool exists (%llu MB): the requested %llu MB applies after a restart", GeometryCapacity >> 20, Size >> 20);
			return;
		}

		// offsets and the cluster draws' first index (bytes of 8-bit indices) are 32 bit; + 16
		// bytes: the triangle index reads (two aligned u32) can go 4 bytes past the last index
		Size = std::clamp<u64>(Size, 16ull << 20, 4095ull << 20) & ~(GeometryAlignment - 1);
		BufferDesc Desc(Size + 16, BufferType::UAV, true);
		Desc.UsedAsIndexBuffer = true;
		GeometryBuffer   = Device->CreateBuffer(Desc, nullptr);
		GeometryAddress  = GeometryBuffer->GetDeviceAddress();
		GeometryCapacity = Size;
		GeometryUsed     = 0;
		GeometryFree     = { { GeometryAlignment, Size - GeometryAlignment } }; // offset 0 means absent
		Device->SetDebugName(GeometryBuffer, "GPUResources.GeometryPool");
		Log::Message("Geometry pool: %llu MB", Size >> 20);
	}

	u64 GPUResources::AllocateGeometry(u64 Size)
	{
		COLUMBUS_ASSERT_MESSAGE(GeometryBuffer != nullptr, "CreateGeometryPool first");
		Size = (Size + GeometryAlignment - 1) & ~(GeometryAlignment - 1);
		if (Size == 0 || GeometryBuffer == nullptr)
			return InvalidGeometry;

		// first fit
		auto Fit = std::find_if(GeometryFree.begin(), GeometryFree.end(), [Size](const HGeometryRange& R) { return R.Size >= Size; });
		if (Fit == GeometryFree.end())
			return InvalidGeometry;

		const u64 Offset = Fit->Offset;
		Fit->Offset += Size;
		Fit->Size   -= Size;
		if (Fit->Size == 0)
			GeometryFree.erase(Fit);
		GeometryUsed += Size;
		return Offset;
	}

	void GPUResources::FreeGeometry(u64 Offset, u64 Size)
	{
		Size = (Size + GeometryAlignment - 1) & ~(GeometryAlignment - 1);
		if (Offset != InvalidGeometry && Size > 0)
			RetiredGeometry.push_back({ { Offset, Size }, MaxFramesInFlight + 1 });
	}

	void GPUResources::UploadGeometry(u64 Offset, const void* Data, u64 Size)
	{
		if (Size == 0 || GeometryBuffer == nullptr)
			return;

		Device->Uploads.UploadBuffer(GeometryBuffer, Offset, Data, Size);
	}
	///////////////////////////////////////////////////////////////////////////////////////////////
	// Meshes

	struct HMeshMorphVertexDelta // DeformMesh.hlsl
	{
		Vector3 Position;
		Vector3 Normal;
		Vector3 Tangent;
	};
	static_assert(sizeof(HMeshMorphVertexDelta) == 36);

	// Byte offsets of the deform inputs in their block, ~0 without
	struct HDeformInputs
	{
		std::vector<u8> Block;
		u64 BoneIndices = ~0ull, BoneWeights = ~0ull, MorphDeltas = ~0ull, Indices = ~0ull;
		u64 Remaps[MeshMaxLODs]; // LOD 0 has none
	};

	// Bones and morphs of LOD 0's vertices, the traced LOD's triangle list over them, and where
	// the other LODs' vertices are among them
	static HDeformInputs MakeDeformInputs(const MeshPrimitive& Primitive, u32 TracedLOD)
	{
		const CPUMeshResource&  CPU    = Primitive.CPU;
		const MeshClusterData&  Clusters = Primitive.Clusters;
		const std::span<const u32> Source(Clusters.SourceVertices.data(), Clusters.LODs[0].VertexCount);
		const size_t N = CPU.Vertices.size();

		HDeformInputs Result;
		std::fill(std::begin(Result.Remaps), std::end(Result.Remaps), ~0ull);
		std::vector<u8>& Block = Result.Block;
		auto Add = [&Block](const auto& Stream) -> u64
		{
			if (Stream.empty())
				return ~0ull;
			const size_t Offset = Block.size();
			const size_t Size   = Stream.size() * sizeof(Stream[0]);
			Block.resize((Offset + Size + GPUResources::GeometryAlignment - 1) & ~size_t(GPUResources::GeometryAlignment - 1), 0);
			memcpy(Block.data() + Offset, Stream.data(), Size);
			return Offset;
		};
		auto Remap = [&Source](const auto& Stream)
		{
			std::remove_cvref_t<decltype(Stream)> Result;
			Result.reserve(Source.size());
			for (u32 Vertex : Source)
				Result.push_back(Stream[Vertex]);
			return Result;
		};

		const bool bSkinned = CPU.BoneIndices.size() == N && CPU.BoneWeights.size() == N;
		Result.BoneIndices = bSkinned ? Add(Remap(CPU.BoneIndices)) : ~0ull;
		Result.BoneWeights = bSkinned ? Add(Remap(CPU.BoneWeights)) : ~0ull;

		std::vector<HMeshMorphVertexDelta> Deltas;
		Deltas.reserve(CPU.MorphTargets.size() * Source.size());
		for (const MeshMorphTarget& Target : CPU.MorphTargets)
		{
			COLUMBUS_ASSERT(Target.PositionDeltas.size() == N && Target.NormalDeltas.size() == N && Target.TangentDeltas.size() == N);
			for (u32 Vertex : Source)
				Deltas.push_back({ Target.PositionDeltas[Vertex], Target.NormalDeltas[Vertex], Target.TangentDeltas[Vertex] });
		}
		Result.MorphDeltas = Add(Deltas);

		// a source vertex is in LOD 0 once per cluster using it: any of them
		std::vector<u32> LOD0Vertex(N, 0);
		for (u32 v = 0; v < (u32)Source.size(); v++)
			LOD0Vertex[Source[v]] = v;

		std::vector<u32> Indices = Clusters.MakeTriangleList(TracedLOD);
		size_t First = Source.size();
		for (u32 LOD = 1; LOD < (u32)std::min<size_t>(Clusters.LODs.size(), MeshMaxLODs); LOD++)
		{
			std::vector<u32> Vertices(Clusters.SourceVertices.begin() + First, Clusters.SourceVertices.begin() + First + Clusters.LODs[LOD].VertexCount);
			First += Vertices.size();
			for (u32& Vertex : Vertices)
				Vertex = LOD0Vertex[Vertex];
			if (LOD == TracedLOD)
			{
				for (u32& Index : Indices)
					Index = Vertices[Index];
			}
			Result.Remaps[LOD] = Add(Vertices);
		}
		Result.Indices = Add(Indices);
		return Result;
	}

	bool GPUResources::AddMesh(GPUMeshResource& Mesh, const MeshPrimitive& Primitive, const MeshImportSettings& Settings, const std::string& Name)
	{
		PROFILE_SCOPE("Add mesh to pool", Loading);
		const MeshClusterData& Clusters = Primitive.Clusters;
		COLUMBUS_ASSERT(Mesh.Geometry == 0 && Mesh.HasBounds);
		if (Clusters.LODs.empty())
			return false;

		// ---- ranges

		auto Allocate = [this](GPUPoolRange& Range, u64 Size)
		{
			Range.Offset = AllocateGeometry(Size);
			Range.Size   = Range.Offset != InvalidGeometry ? Size : 0;
			AddProfilingMemory(MemoryCounter_SceneMeshes, Range.Size);
			return Range.Offset != InvalidGeometry;
		};

		const u32 LODCount = (u32)std::min<size_t>(Clusters.LODs.size(), MeshMaxLODs);
		u32 TracedLOD = (u32)std::clamp(Settings.RayTracingLODBias, 0, std::max((int)LODCount - 1, 0));
		while (TracedLOD + 1 < LODCount && Clusters.LODs[TracedLOD].TriangleClusters == 0)
			TracedLOD++; // too many clusters for the hit table

		const HDeformInputs Deform = !Clusters.SourceVertices.empty() ? MakeDeformInputs(Primitive, TracedLOD) : HDeformInputs{};
		const std::vector<u8>& DeformInputs = Deform.Block;

		u64  Total = sizeof(GPUMeshGeometry) + DeformInputs.size();
		bool bAllocated = Allocate(Mesh.HeaderRange, sizeof(GPUMeshGeometry));
		for (u32 i = 0; i < LODCount; i++)
		{
			const u64 Size = Clusters.LODs[i].Block.size() * sizeof(u32);
			Total += Size;
			bAllocated = bAllocated && Allocate(Mesh.LODRanges[i], Size);
		}
		if (!DeformInputs.empty())
			bAllocated = bAllocated && Allocate(Mesh.DeformRange, DeformInputs.size());

		if (!bAllocated)
		{
			Log::Error("Geometry pool is full (%llu of %llu MB used): %s (%llu KB) is not drawn. Raise Rendering.GeometryPoolMB in the project.",
				GeometryUsed >> 20, GeometryCapacity >> 20, Name.c_str(), Total >> 10);
			RemoveMesh(Mesh);
			return false;
		}

		// ---- header

		GPUMeshGeometry& Header = Mesh.Header;
		Header.BoundsSphere   = Vector4(Mesh.Bounds.CalcCenter(), Mesh.Bounds.CalcSize().Length() * 0.5f);
		Header.PositionCentre = Clusters.PositionCentre;
		Header.PositionStep   = Clusters.PositionStep;
		Header.Flags          = Clusters.Flags;
		Header.LODCount       = LODCount;
		Header.ShadowLODBias  = Settings.ShadowLODBias;
		Header.RayTracingLOD  = TracedLOD;

		for (u32 i = 0; i < LODCount; i++)
		{
			const MeshLODData& Data = Clusters.LODs[i];
			const u32 Base = (u32)Mesh.LODRanges[i].Offset;
			auto Stream = [Base](u32 Offset) { return Offset != 0 ? Base + Offset : 0; };

			GPUMeshLOD& LOD = Header.LODs[i];
			LOD.Clusters         = Base;
			LOD.Positions        = Stream(Data.Positions);
			LOD.Normals          = Stream(Data.Normals);
			LOD.UV1              = Stream(Data.UV1);
			LOD.UV2              = Stream(Data.UV2);
			LOD.Triangles        = Stream(Data.Triangles);
			LOD.TriangleClusters = Stream(Data.TriangleClusters);
			LOD.ClusterCount     = Data.ClusterCount;
			LOD.TriangleCount    = Data.TriangleCount;
			LOD.Error            = Data.Error;
			Mesh.MaxClusters     = std::max(Mesh.MaxClusters, Data.ClusterCount);
		}

		Mesh.FinestLOD = 0;
		const GPUMeshLOD& Finest = Mesh.GetFinestLOD();
		const MeshCluster* FinestClusters = Clusters.LODs[Mesh.FinestLOD].GetClusters();
		Mesh.Draws.resize(Finest.ClusterCount);
		for (u32 c = 0; c < Finest.ClusterCount; c++)
			Mesh.Draws[c] = { Finest.Triangles + FinestClusters[c].TriangleOffset * 3, FinestClusters[c].GetTriangleCount() * 3, FinestClusters[c].VertexOffset };

		// ---- upload, before the BLAS build reads it

		UploadGeometry(Mesh.HeaderRange.Offset, &Header, sizeof(Header));
		for (u32 i = 0; i < LODCount; i++)
			UploadGeometry(Mesh.LODRanges[i].Offset, Clusters.LODs[i].Block.data(), Mesh.LODRanges[i].Size);
		Mesh.Geometry = GeometryAddress + Mesh.HeaderRange.Offset;

		if (!DeformInputs.empty())
		{
			UploadGeometry(Mesh.DeformRange.Offset, DeformInputs.data(), DeformInputs.size());
			const u64 Base = GeometryAddress + Mesh.DeformRange.Offset;
			auto Stream = [Base](u64 Offset) { return Offset != ~0ull ? Base + Offset : 0; };
			Mesh.BoneIndices      = Stream(Deform.BoneIndices);
			Mesh.BoneWeights      = Stream(Deform.BoneWeights);
			Mesh.MorphDeltas      = Stream(Deform.MorphDeltas);
			Mesh.DeformIndices    = Stream(Deform.Indices);
			for (u32 i = 1; i < LODCount; i++)
				Mesh.DeformRemaps[i] = u32(Mesh.DeformRange.Offset + Deform.Remaps[i]);
			Mesh.MorphTargetCount = (u32)Primitive.CPU.MorphTargets.size();
		}

		// ---- BLAS

		if (Settings.BuildBLAS && Mesh.GetTracedTriangleCount() > 0)
		{
			const GPUMeshLOD& LOD = Header.LODs[Header.RayTracingLOD];
			HBLASRequest Request;
			Request.Positions      = GeometryAddress + LOD.Positions;
			Request.FloatPositions = (Header.Flags & MeshFlagFloatPositions) != 0;
			Request.PositionCentre = Header.PositionCentre;
			Request.PositionStep   = Header.PositionStep;
			Request.VertexCount    = Clusters.LODs[Header.RayTracingLOD].VertexCount;
			Request.Indices        = Clusters.MakeTriangleList(Header.RayTracingLOD);
			Request.Name           = Name + " BLAS";
			Mesh.BLAS = Device->BLASes->Add(Request);
		}
		return true;
	}

	void GPUResources::RemoveMesh(GPUMeshResource& Mesh)
	{
		auto Free = [this](GPUPoolRange& Range)
		{
			FreeGeometry(Range.Offset, Range.Size); // reused after the frames in flight
			RemoveProfilingMemory(MemoryCounter_SceneMeshes, Range.Size);
		};
		Free(Mesh.HeaderRange);
		for (GPUPoolRange& Range : Mesh.LODRanges)
			Free(Range);
		Free(Mesh.DeformRange);
		Device->BLASes->Remove(Mesh.BLAS);
		Mesh = {};
	}

	void GPUResources::DrawMesh(CommandBufferVulkan* CommandBuffer, const GPUMeshResource& Mesh) const
	{
		if (Mesh.Draws.empty())
			return;

		CommandBuffer->BindIndexBuffer(GeometryBuffer, 0, VK_INDEX_TYPE_UINT8_KHR);
		for (u32 c = 0; c < (u32)Mesh.Draws.size(); c++)
		{
			const GPUMeshResource::ClusterDraw& Draw = Mesh.Draws[c];
			CommandBuffer->DrawIndexed(Draw.IndexCount, 1, Draw.FirstIndex, (int32)Draw.VertexOffset, (Mesh.FinestLOD << MeshClusterIdLODShift) | c);
		}
	}


	///////////////////////////////////////////////////////////////////////////////////////////////
	// Textures

	HGPUTexture GPUResources::AddTexture(Texture2* Texture)
	{
		if (Texture == nullptr)
		{
			return {};
		}

		const HGPUTexture Handle = Textures.Add(Texture);
		if (Handle.index >= (u32)MaxTextures)
		{
			Log::Error("GPUResources: more than %d textures, the texture is not visible to shaders", MaxTextures);
			COLUMBUS_ASSERT_MESSAGE(false, "GPUResources: texture table is full");
			Textures.Remove(Handle);
			return {};
		}

		NewTextures.push_back(Handle);
		return Handle;
	}

	void GPUResources::UpdateTexture(HGPUTexture Handle, Texture2* Texture)
	{
		Texture2** Entry = Textures.Get(Handle);
		if (Entry == nullptr || Texture == nullptr || *Entry == Texture)
		{
			return;
		}

		*Entry = Texture;
		for (std::vector<HGPUTexture>& Swapped : SwappedTextures)
		{
			Swapped.push_back(Handle);
		}
		UpdateTextureInfo(Handle);
	}

	void GPUResources::RefreshTexture(HGPUTexture Handle)
	{
		if (!Textures.IsValid(Handle))
		{
			return;
		}

		for (std::vector<HGPUTexture>& Swapped : SwappedTextures)
		{
			EraseHandle(Swapped, Handle);
			Swapped.push_back(Handle);
		}
		UpdateTextureInfo(Handle);
	}

	void GPUResources::RemoveTexture(HGPUTexture Handle)
	{
		if (!Textures.IsValid(Handle))
		{
			return;
		}

		// the texture may be destroyed right after this: never write it again
		EraseHandle(NewTextures, Handle);
		for (std::vector<HGPUTexture>& Swapped : SwappedTextures)
		{
			EraseHandle(Swapped, Handle);
		}

		RetiredTextures.push_back({ Handle, MaxFramesInFlight + 1 });
	}

	void GPUResources::WriteTextureSlot(int Copy, HGPUTexture Handle)
	{
		Texture2** Entry = Textures.Get(Handle);
		if (Entry == nullptr)
		{
			return;
		}

		Device->UpdateDescriptorSet(TextureSets[Copy], 2, Handle.index, Device->GetDefaultTextureView(*Entry));
	}

	void GPUResources::WriteSamplers(int Copy)
	{
		static constexpr TextureAddressMode Modes[TextureSetSamplers] = {
			TextureAddressMode::Repeat, TextureAddressMode::MirroredRepeat, TextureAddressMode::ClampToEdge,
		};

		for (u32 i = 0; i < TextureSetSamplers; i++)
		{
			Device->UpdateDescriptorSet(TextureSets[Copy], 0, i, Device->GetMaterialSampler(Modes[i]));
		}
		SamplerAnisotropy[Copy] = Device->GetMaterialAnisotropy();
	}

	void GPUResources::UpdateTextureInfo(HGPUTexture Handle)
	{
		Texture2** Entry = Textures.Get(Handle);
		if (Entry == nullptr || Handle.index >= (u32)MaxTextures)
		{
			return;
		}

		const Texture2* Texture = *Entry;
		u8 Info = (u8)Texture->ImportSettings.AddressMode & TextureInfoAddressMask;
		if (Texture->GetDesc().Format == TextureFormat::BC5)
		{
			Info |= TextureInfoNormalRG;
		}

		if (TextureInfo[Handle.index] != Info)
		{
			TextureInfo[Handle.index] = Info;
			DirtyTextureInfoWords.push_back(Handle.index / 4);
		}
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Materials

	void MaterialWaterSettings::SetColour(const Vector3& Absorption, const Vector3& Scattering)
	{
		const float Absorbed[3]  = { Absorption.X, Absorption.Y, Absorption.Z };
		const float Scattered[3] = { Scattering.X, Scattering.Y, Scattering.Z };

		// What deep water sends back, through the surface. Water.hlsli WaterScattering is the way back from it
		float Back[3], Lost[3];
		for (int i = 0; i < 3; i++)
		{
			Lost[i] = Math::Max(Absorbed[i] + Scattered[i], 0.001f);
			const float S = std::sqrt(Math::Clamp(1 - Scattered[i] / Lost[i], 0.0f, 1.0f));
			const float R = (1 - S) * (1 - 0.139f * S) / (1 + 1.17f * S);
			Back[i] = 0.528f * R / (1 - 0.48f * R);
		}

		// The distance is only how the tint is written down: where it is neither white nor, in any part, black
		const float Least = Math::Min(Lost[0], Math::Min(Lost[1], Lost[2]));
		const float Most  = Math::Max(Lost[0], Math::Max(Lost[1], Lost[2]));
		Clarity = Math::Min(1.2f / Least, 6.5f / Most);
		Colour  = Vector3(Back[0], Back[1], Back[2]);
		Tint    = Vector3(std::exp(-Lost[0] * Clarity), std::exp(-Lost[1] * Clarity), std::exp(-Lost[2] * Clarity));
	}

	std::span<const WaterPreset> GetWaterPresets()
	{
		// Pure water absorbs 0.34, 0.0565 and 0.0092 of 650, 550 and 450 nm (Pope and Fry 1997). The rest is chosen by eye.
		static const WaterPreset Presets[] =
		{
			{ "Mountain river", Vector3(0.370f, 0.0915f, 0.1192f), Vector3(0.0060f, 0.0090f, 0.0100f) },
			{ "Green lake",     Vector3(0.500f, 0.1565f, 0.5292f), Vector3(0.0220f, 0.0340f, 0.0220f) },
			{ "Muddy flood",    Vector3(0.690f, 1.1565f, 3.2092f), Vector3(0.9500f, 0.8500f, 0.5500f) },
			{ "Deep sea",       Vector3(0.350f, 0.0745f, 0.0312f), Vector3(0.0016f, 0.0028f, 0.0052f) },
		};
		return Presets;
	}

	u32 PackSharedExponent(const Vector3& Colour)
	{
		const auto Channel = [](float Value) { return Value > 0 ? Math::Min(Value, 65408.0f) : 0.0f; }; // and no NaN
		const float R = Channel(Colour.X), G = Channel(Colour.Y), B = Channel(Colour.Z);
		const float Most = Math::Max(R, Math::Max(G, B));
		if (Most <= 0)
			return 0;

		int Exponent = std::max((int)std::floor(std::log2(Most)), -16) + 16;
		if (std::lround(std::ldexp(Most, 24 - Exponent)) > 511) // rounded up to the next power of two
			Exponent++;
		const auto Mantissa = [&](float Value) { return (u32)std::min(std::lround(std::ldexp(Value, 24 - Exponent)), 511l); };
		return Mantissa(R) | Mantissa(G) << 9 | Mantissa(B) << 18 | (u32)Exponent << 27;
	}

	Vector3 UnpackSharedExponent(u32 Packed)
	{
		const float Scale = std::ldexp(1.0f, (int)(Packed >> 27) - 24);
		return Vector3((Packed & 511) * Scale, ((Packed >> 9) & 511) * Scale, ((Packed >> 18) & 511) * Scale);
	}

	GPUMaterialCompact GPUResources::PackMaterial(const Material& Mat) const
	{
		const auto Saturate = [](float Value) { return Math::Clamp(Value, 0.0f, 1.0f); };
		const auto Byte     = [&](float Value) { return (u8)(Saturate(Value) * 255.0f + 0.5f); };
		const auto Root     = [&](float Value) { return Byte(std::sqrt(Saturate(Value))); };
		const auto Half     = [](float Value) { return (u16)Float32to16(Float32{ .f = Math::Clamp(Value, 0.0f, 65504.0f) }).u; };

		if (Mat.ShadingMode == MaterialShadingMode::Water)
		{
			// The colour and roughness are also what rays that hit the water see
			const MaterialWaterSettings& Water = Mat.Water;
			const float Clarity = Math::Max(Water.Clarity, 0.01f);
			const auto  Lost    = [&](float Tint) { return -std::log(Math::Clamp(Tint, 0.001f, 0.999f)) / Clarity; };

			GPUMaterialCompact Packed{};
			Packed.Albedo[0]    = Half(Saturate(Water.Colour.X));
			Packed.Albedo[1]    = Half(Saturate(Water.Colour.Y));
			Packed.Albedo[2]    = Half(Saturate(Water.Colour.Z));
			Packed.Albedo[3]    = Half(1);
			Packed.AlbedoId     = Packed.NormalId = Packed.OrmId = Packed.EmissiveId = (u16)InvalidSlot;
			Packed.Roughness    = Byte(0.05f);
			Packed.ModeAndFlags = (u8)Mat.ShadingMode;
			Packed.Water = {
				.Extinction = { Lost(Water.Tint.X), Lost(Water.Tint.Y), Lost(Water.Tint.Z) },
				.Ripples    = Math::Clamp(Water.Ripples, 0.0f, 4.0f),
				.ShoreFade  = Math::Max(Water.ShoreFade, 0.0f),
				.Smoother   = Math::Clamp(Water.MaxRoughness / MaterialWaterSettings::Roughest, 0.1f, 1.0f), // at a tenth it is a mirror already, and the shading has to get back from it
			};
			return Packed;
		}

		const auto TextureSlot = [this](const AssetRef<Texture2>& Ref)
		{
			const Texture2* Texture = Ref.Get();
			return (u16)(Texture != nullptr ? Slot(Texture->GPU) : InvalidSlot);
		};

		u32 Flags = 0;
		if (Mat.TwoSided)          Flags |= GPUMATERIAL_FLAG_TWO_SIDED;
		if (Mat.Transmission > 0)  Flags |= GPUMATERIAL_FLAG_TRANSMISSION;
		if (Mat.CoatWeight > 0 || Mat.ThinFilmWeight > 0 || Mat.Anisotropy > 0) Flags |= GPUMATERIAL_FLAG_LAYERS;
		if (Mat.GlintWeight > 0 || Mat.Retroreflectivity > 0)                    Flags |= GPUMATERIAL_FLAG_GLINTS_RETRO;

		const float ThinFilmMin = Math::Max(Mat.ThinFilmThicknessMin, 0.0f);
		const float Turns       = Mat.AnisotropyRotation / (2 * Math::FPi);
		const MaterialDecalSettings& Decal = Mat.Decal;

		return GPUMaterialCompact{
			.Albedo     = { Half(Mat.AlbedoFactor.X), Half(Mat.AlbedoFactor.Y), Half(Mat.AlbedoFactor.Z), Half(Mat.AlbedoFactor.W) },
			.Emissive   = PackSharedExponent(Mat.EmissiveFactor.XYZ()),
			.AlbedoId   = TextureSlot(Mat.Albedo),
			.NormalId   = TextureSlot(Mat.Normal),
			.OrmId      = TextureSlot(Mat.Orm),
			.EmissiveId = TextureSlot(Mat.Emissive),
			.Roughness         = Byte(Mat.Roughness),
			.Metallic          = Byte(Mat.Metallic),
			.AlphaCutoff       = (u8)std::ceil(Saturate(Mat.AlphaCutoff) * 255.0f - 1e-3f),
			.OcclusionStrength = Byte(Mat.OcclusionStrength),
			.ModeAndFlags      = u8((u32)Mat.ShadingMode | Flags << 3),
			.DecalStrengths    = { Byte(Decal.Occlusion), Byte(Decal.Emissive), Byte(Decal.Layers), Byte(Decal.Albedo), Byte(Decal.Normal), Byte(Decal.Roughness), Byte(Decal.Metallic) },
			.Layers = {
				.CoatColour           = { Root(Mat.CoatColour.X), Root(Mat.CoatColour.Y), Root(Mat.CoatColour.Z) },
				.CoatWeight           = Byte(Mat.CoatWeight),
				.TransmissionColour   = { Root(Mat.TransmissionColour.X), Root(Mat.TransmissionColour.Y), Root(Mat.TransmissionColour.Z) },
				.Transmission         = Byte(Mat.Transmission),
				.CoatRoughness        = Root(Mat.CoatRoughness),
				.Retroreflectivity    = Byte(Mat.Retroreflectivity),
				.Anisotropy           = Byte(Mat.Anisotropy),
				.AnisotropyRotation   = (u8)std::lround((Turns - std::floor(Turns)) * 256.0f), // a whole turn is 0
				.ThinFilmThickness    = { Half(ThinFilmMin), Half(Math::Max(Mat.ThinFilmThicknessMax, ThinFilmMin)) },
				.ThinFilmWeight       = Byte(Mat.ThinFilmWeight),
				.ThinFilmIOR          = (u8)std::lround(Math::Clamp(Mat.ThinFilmIOR - 1.0f, 0.0f, 2.55f) * 100.0f),
				.GlintWeight          = Root(Mat.GlintWeight),
				.GlintRoughness       = Root(Math::Max(Mat.GlintRoughness, 0.0001f)),
				.GlintDensity         = Half(Math::Min(Mat.GlintDensity, 50.0f)),
				.CoatNormalId         = TextureSlot(Mat.CoatNormal),
				.AnisotropyId         = TextureSlot(Mat.AnisotropyTexture),
				.TransmissionColourId = TextureSlot(Mat.TransmissionColourTexture),
				.ThinFilmId           = TextureSlot(Mat.ThinFilmTexture),
			},
		};
	}

	HGPUMaterial GPUResources::AddMaterial(const Material& Mat)
	{
		const HGPUMaterial Handle = Materials.Add(PackMaterial(Mat));
		if (Handle.index >= (u32)MaxMaterials)
		{
			Log::Error("GPUResources: more than %d materials, the material is not visible to shaders", MaxMaterials);
			COLUMBUS_ASSERT_MESSAGE(false, "GPUResources: material table is full");
			Materials.Remove(Handle);
			return {};
		}

		DirtyMaterials.push_back(Handle);
		return Handle;
	}

	void GPUResources::UpdateMaterial(HGPUMaterial Handle, const Material& Mat)
	{
		GPUMaterialCompact* Entry = Materials.Get(Handle);
		if (Entry == nullptr)
		{
			return;
		}

		const GPUMaterialCompact Packed = PackMaterial(Mat);
		if (memcmp(Entry, &Packed, sizeof(Packed)) == 0)
		{
			return;
		}

		*Entry = Packed;
		DirtyMaterials.push_back(Handle);
	}

	void GPUResources::RemoveMaterial(HGPUMaterial Handle)
	{
		if (!Materials.IsValid(Handle))
		{
			return;
		}

		EraseHandle(DirtyMaterials, Handle);
		RetiredMaterials.push_back({ Handle, MaxFramesInFlight + 1 });
	}

	const GPUMaterialCompact* GPUResources::GetMaterial(HGPUMaterial Handle) const
	{
		return Materials.Get(Handle);
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Slots

	int GPUResources::Slot(HGPUTexture Handle) const
	{
		return Textures.IsValid(Handle) ? (int)Handle.index : InvalidSlot;
	}

	int GPUResources::Slot(HGPUMaterial Handle) const
	{
		return Materials.IsValid(Handle) ? (int)Handle.index : InvalidSlot;
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Frame

	template <typename TableType, typename HandleType>
	static void RunRetired(TableType& Table, std::vector<HandleType>& Retired)
	{
		for (size_t i = 0; i < Retired.size();)
		{
			if (--Retired[i].FramesLeft <= 0)
			{
				Table.Remove(Retired[i].Handle);
				Retired[i] = Retired.back();
				Retired.pop_back();
			}
			else
			{
				i++;
			}
		}
	}

	void GPUResources::BeginFrame()
	{
		CurrentCopy = (CurrentCopy + 1) % MaxFramesInFlight;

		// this copy was last bound MaxFramesInFlight frames ago, so the GPU is done with it
		for (HGPUTexture Handle : SwappedTextures[CurrentCopy])
		{
			WriteTextureSlot(CurrentCopy, Handle);
		}
		SwappedTextures[CurrentCopy].clear();

		if (SamplerAnisotropy[CurrentCopy] != Device->GetMaterialAnisotropy())
		{
			WriteSamplers(CurrentCopy);
		}

		RunRetired(Textures, RetiredTextures);
		RunRetired(Materials, RetiredMaterials);

		for (size_t i = 0; i < RetiredGeometry.size();)
		{
			if (--RetiredGeometry[i].FramesLeft <= 0)
			{
				InsertFreeRange(GeometryFree, RetiredGeometry[i].Handle.Offset, RetiredGeometry[i].Handle.Size);
				GeometryUsed -= RetiredGeometry[i].Handle.Size;
				RetiredGeometry[i] = RetiredGeometry.back();
				RetiredGeometry.pop_back();
			}
			else
			{
				i++;
			}
		}
	}

	void GPUResources::Flush()
	{
		PROFILE_SCOPE("Update material resources", Geometry);
		for (HGPUTexture Handle : NewTextures)
		{
			for (int Copy = 0; Copy < MaxFramesInFlight; Copy++)
			{
				WriteTextureSlot(Copy, Handle);
			}
			UpdateTextureInfo(Handle);
		}
		NewTextures.clear();

		// a removed slot keeps its stale byte until reused: nothing reads it meanwhile
		std::sort(DirtyTextureInfoWords.begin(), DirtyTextureInfoWords.end());
		DirtyTextureInfoWords.erase(std::unique(DirtyTextureInfoWords.begin(), DirtyTextureInfoWords.end()), DirtyTextureInfoWords.end());
		for (u32 Word : DirtyTextureInfoWords)
		{
			Device->Uploads.UploadBuffer(TextureInfoBuffer, Word * 4, TextureInfo + Word * 4, 4);
		}
		DirtyTextureInfoWords.clear();

		for (HGPUMaterial Handle : DirtyMaterials)
		{
			if (const GPUMaterialCompact* Entry = Materials.Get(Handle))
			{
				Device->Uploads.UploadBuffer(MaterialsBuffer, Handle.index * sizeof(GPUMaterialCompact), Entry, sizeof(GPUMaterialCompact));
			}
		}
		DirtyMaterials.clear();
	}

}
