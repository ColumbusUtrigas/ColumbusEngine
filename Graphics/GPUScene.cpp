#include "GPUScene.h"
#include "Profiling/Profiling.h"
#include "Graphics/StreamingSystem.h"
#include "GPUResources.h"
#include "BLASSystem.h"
#include "ShadowMaps.h"
#include "Lightmaps.h"
#include "Core/Hash.h"
#include "Core/Tasks.h"
#include <cstring>

#include "BRDFLUT.h"
#include "LTC.h"
#include "Graphics/Core/ShaderDebugText.h"

#include <filesystem>
#include <cmath>
#include <numeric>
#include <vector>
#include <stdio.h>

DECLARE_MEMORY_PROFILING_COUNTER(MemoryCounter_SceneMeshes);
IMPLEMENT_MEMORY_PROFILING_COUNTER("Animation/deform", "SceneMemory", MemoryCounter_SceneAnimationDeform);
IMPLEMENT_MEMORY_PROFILING_COUNTER("Irradiance probes", "SceneMemory", MemoryCounter_SceneIrradianceProbes);
IMPLEMENT_MEMORY_PROFILING_COUNTER("Reflection captures", "SceneMemory", MemoryCounter_SceneReflectionCaptures);
IMPLEMENT_MEMORY_PROFILING_COUNTER("Lightmaps", "SceneMemory", MemoryCounter_SceneLightmaps);

namespace Columbus
{
	IMPLEMENT_CPU_PROFILING_COUNTER("Shadow interactions", "Render", CpuCounterShadowInteractions);
	///////////////////////////////////////////////////////////////////////////////////////////
	// Glint noise: a CPU port of Glints2023NoiseInit.shader from the standalone source of
	// Deliot and Belcour 2023 (see Glints.hlsli). Each texel packs, as pairs of halves in the
	// bits of an RGBA32F texel, a uniform and a gaussian random number for itself and its +y, +x
	// and +xy neighbours, so the NDF gets four bilinear corners from one fetch.

	static u32 GlintFloatToHalf(float Value)
	{
		u32 Bits;
		memcpy(&Bits, &Value, sizeof(Bits));
		const u32 Sign     = (Bits >> 16) & 0x8000u;
		const int Exponent = (int)((Bits >> 23) & 0xFFu) - 127 + 15;
		const u32 Mantissa = Bits & 0x7FFFFFu;

		if (Exponent <= 0)
		{
			if (Exponent < -10)
			{
				return Sign;
			}
			const u32 M = Mantissa | 0x800000u;
			return Sign | (M >> (14 - Exponent));
		}
		if (Exponent >= 31)
		{
			return Sign | 0x7BFFu; // clamp to the largest finite half
		}
		return Sign | ((u32)Exponent << 10) | (Mantissa >> 13);
	}

	static float GlintPackHalves(float A, float B)
	{
		const u32 Packed = (GlintFloatToHalf(A) << 16) | GlintFloatToHalf(B);
		float Result;
		memcpy(&Result, &Packed, sizeof(Result));
		return Result;
	}

	static u32 GlintWangHash(u32 Seed)
	{
		Seed = (Seed ^ 61u) ^ (Seed >> 16);
		Seed *= 9u;
		Seed = Seed ^ (Seed >> 4);
		Seed *= 0x27d4eb2du;
		Seed = Seed ^ (Seed >> 15);
		return Seed;
	}

	static float GlintXorshiftFloat(u32& State)
	{
		State ^= (State << 13);
		State ^= (State >> 17);
		State ^= (State << 5);
		return (float)State * (1.0f / 4294967296.0f);
	}

	static float GlintErfInv(float X)
	{
		float W = -logf((1.0f - X) * (1.0f + X));
		float P;
		if (W < 5.0f)
		{
			W = W - 2.5f;
			P = 2.81022636e-08f;
			P = 3.43273939e-07f + P * W;
			P = -3.5233877e-06f + P * W;
			P = -4.39150654e-06f + P * W;
			P = 0.00021858087f + P * W;
			P = -0.00125372503f + P * W;
			P = -0.00417768164f + P * W;
			P = 0.246640727f + P * W;
			P = 1.50140941f + P * W;
		}
		else
		{
			W = sqrtf(W) - 3.0f;
			P = -0.000200214257f;
			P = 0.000100950558f + P * W;
			P = 0.00134934322f + P * W;
			P = -0.00367342844f + P * W;
			P = 0.00573950773f + P * W;
			P = -0.0076224613f + P * W;
			P = 0.00943887047f + P * W;
			P = 1.00167406f + P * W;
			P = 2.83297682f + P * W;
		}
		return P * X;
	}

	static std::vector<float> CreateGlintNoiseMap(u32 Size)
	{
		const u32 Seed = 0;

		// uniform and standard gaussian numbers of one cell
		const auto Cell = [Size, Seed](u32 X, u32 Y, float& Uniform, float& Gaussian)
		{
			const u32 FlatId = (Y * 123u) * Size + X * 123u;
			u32 State = GlintWangHash(FlatId + Size * Size * Seed);
			Uniform = GlintXorshiftFloat(State);
			const float U = GlintXorshiftFloat(State);
			Gaussian = 1.41421356f * GlintErfInv(2.0f * U - 1.0f);
		};

		std::vector<float> Result((size_t)Size * Size * 4);
		for (u32 Y = 0; Y < Size; Y++)
		{
			for (u32 X = 0; X < Size; X++)
			{
				const u32 Neighbours[4][2] = { { X, Y }, { X, (Y + 1) % Size }, { (X + 1) % Size, Y }, { (X + 1) % Size, (Y + 1) % Size } };
				for (int i = 0; i < 4; i++)
				{
					float Uniform, Gaussian;
					Cell(Neighbours[i][0], Neighbours[i][1], Uniform, Gaussian);
					Result[((size_t)Y * Size + X) * 4 + i] = GlintPackHalves(Uniform, Gaussian);
				}
			}
		}

		return Result;
	}

	// The foam on water (Water.hlsli FoamPattern): cellular noise (Worley 1996) of three sizes of bubbles,
	// brightest on the walls between them. Every value is as frequent as any other, so that the part
	// brighter than 1 - x is x. Repeats.
	static Texture2* CreateFoamPattern(DeviceVulkan* Device)
	{
		constexpr int Size = 256;
		std::vector<float> Walls(Size * Size);

		TaskSystem::Get().ParallelFor("Foam pattern", Size, 16, [&](u32 Begin, u32 End)
		{
			for (u32 y = Begin; y < End; y++)
			{
				for (int x = 0; x < Size; x++)
				{
					float Sum = 0;
					for (int Cells : { 7, 17, 41 })
					{
						const float X = (x + 0.5f) * Cells / Size, Y = (y + 0.5f) * Cells / Size;
						float Nearest = 9, Second = 9;
						for (int j = -1; j <= 1; j++)
						{
							for (int i = -1; i <= 1; i++)
							{
								const int CellX = (int)X + i, CellY = (int)Y + j;
								u32 State = GlintWangHash(u32((CellX + Cells) % Cells) + u32((CellY + Cells) % Cells) * 64u + u32(Cells) * 4096u);
								const float Dx = CellX + GlintXorshiftFloat(State) - X;
								const float Dy = CellY + GlintXorshiftFloat(State) - Y;
								const float Distance = sqrtf(Dx * Dx + Dy * Dy);
								if (Distance < Nearest)
									Second = Nearest, Nearest = Distance;
								else
									Second = Math::Min(Second, Distance);
							}
						}
						Sum += expf(-(Second - Nearest) * 6.0f) * (Cells == 7 ? 1.0f : Cells == 17 ? 0.7f : 0.4f);
					}
					Walls[y * Size + x] = Sum;
				}
			}
		}, EProfileColour::Geometry);

		std::vector<u32> Order(Walls.size());
		std::iota(Order.begin(), Order.end(), 0u);
		std::sort(Order.begin(), Order.end(), [&](u32 A, u32 B) { return Walls[A] < Walls[B]; });
		std::vector<u8> Texels(Walls.size());
		for (size_t i = 0; i < Order.size(); i++)
			Texels[Order[i]] = (u8)(i * 256 / Order.size());

		TextureDesc2 Desc;
		Desc.Width = Desc.Height = Size;
		Desc.Format = TextureFormat::R8;
		Desc.Mips   = 9;
		Texture2* Texture = Device->CreateTexture(Desc);
		Device->SetDebugName(Texture, "Foam Pattern");
		std::vector<u8> Mips = Texels; // one after the other
		for (int Next = Size / 2; Next > 0; Next /= 2)
		{
			for (int y = 0; y < Next; y++)
				for (int x = 0; x < Next; x++) // in place: a texel is read before it is written over
					Texels[y * Next + x] = u8((Texels[4 * y * Next + 2 * x] + Texels[4 * y * Next + 2 * x + 1] +
						Texels[(4 * y + 2) * Next + 2 * x] + Texels[(4 * y + 2) * Next + 2 * x + 1] + 2) / 4);
			Mips.insert(Mips.end(), Texels.begin(), Texels.begin() + Next * Next);
		}
		Device->UploadTextureMipData(Texture, 0, 0, Mips.data());
		return Texture;
	}

	// The random numbers at the corners of WaterNoise (Water.hlsli), which mixes them as the sampler filters. The second
	// channel is the first one moved, by what the shader moves from a slice of time to the next: one sample has two slices
	static Texture2* CreateWaterNoise(DeviceVulkan* Device)
	{
		constexpr int Size = 512, SliceX = 37, SliceY = 17; // in the shader too
		std::vector<u8> Numbers(Size * Size);
		u32 State = GlintWangHash(1);
		for (u8& Number : Numbers)
			Number = (u8)Math::Min((int)(GlintXorshiftFloat(State) * 256), 255);

		std::vector<u8> Texels(Numbers.size() * 2);
		for (int y = 0; y < Size; y++)
		{
			for (int x = 0; x < Size; x++)
			{
				Texels[(y * Size + x) * 2 + 0] = Numbers[y * Size + x];
				Texels[(y * Size + x) * 2 + 1] = Numbers[(y + SliceY) % Size * Size + (x + SliceX) % Size];
			}
		}

		TextureDesc2 Desc;
		Desc.Width = Desc.Height = Size;
		Desc.Format = TextureFormat::RG8;
		Texture2* Texture = Device->CreateTexture(Desc);
		Device->SetDebugName(Texture, "Water Noise");
		Device->UploadTextureMipData(Texture, 0, 0, Texels.data());
		return Texture;
	}

	// Gradient noise that repeats after Period cells, sampled Size times along each side: about -1 to 1
	static std::vector<float> CreatePeriodicNoise(int Size, int Period, u32 Seed)
	{
		std::vector<Vector3> Gradients(Period * Period * Period);
		u32 State = GlintWangHash(Seed);
		for (Vector3& Gradient : Gradients)
		{
			do
			{
				Gradient = Vector3(GlintXorshiftFloat(State), GlintXorshiftFloat(State), GlintXorshiftFloat(State)) * 2.0f - Vector3(1.0f);
			} while (Gradient.Length() > 1 || Gradient.Length() < 0.1f);
			Gradient = Gradient.Normalized();
		}

		// Along an axis all rows are alike
		struct HAxis { int Cell[2]; float Offset, Weight; };
		std::vector<HAxis> Axis(Size);
		for (int i = 0; i < Size; i++)
		{
			const float P = (i + 0.5f) * Period / Size;
			const int   C = (int)P;
			const float F = P - C;
			Axis[i] = { { C % Period, (C + 1) % Period }, F, F * F * F * (F * (F * 6 - 15) + 10) };
		}

		std::vector<float> Values(Size * Size * Size);
		for (int z = 0; z < Size; z++)
		{
			for (int y = 0; y < Size; y++)
			{
				for (int x = 0; x < Size; x++)
				{
					float Sum = 0;
					for (int i = 0; i < 8; i++)
					{
						const int X = i & 1, Y = (i >> 1) & 1, Z = i >> 2;
						const Vector3& G = Gradients[(Axis[z].Cell[Z] * Period + Axis[y].Cell[Y]) * Period + Axis[x].Cell[X]];
						const float Along = G.X * (Axis[x].Offset - X) + G.Y * (Axis[y].Offset - Y) + G.Z * (Axis[z].Offset - Z);
						Sum += Along * (X ? Axis[x].Weight : 1 - Axis[x].Weight) * (Y ? Axis[y].Weight : 1 - Axis[y].Weight) * (Z ? Axis[z].Weight : 1 - Axis[z].Weight);
					}
					Values[(z * Size + y) * Size + x] = Sum * 1.5f;
				}
			}
		}
		return Values;
	}

	// For fog (VolumetricFog/Fog.hlsli), a tile of 8 features: red has wisps, three octaves of noise, green and blue the
	// first one alone, two that differ. All around 0.5
	static Texture2* CreateFogNoise(DeviceVulkan* Device)
	{
		constexpr int Size = 64, Period = 8;
		const std::vector<float> Base = CreatePeriodicNoise(Size, Period, 7);
		const auto At = [&](int x, int y, int z) { return Base[((z & (Size - 1)) * Size + (y & (Size - 1))) * Size + (x & (Size - 1))]; };
		const auto Pack = [](float Value) { return (u8)Math::Clamp((Value * 0.5f + 0.5f) * 255.0f + 0.5f, 0.0f, 255.0f); };

		std::vector<u8> Texels(Size * Size * Size * 4);
		for (int z = 0; z < Size; z++)
		{
			for (int y = 0; y < Size; y++)
			{
				for (int x = 0; x < Size; x++)
				{
					u8* Texel = &Texels[((z * Size + y) * Size + x) * 4];
					// The finer octaves are the first one, read faster and from elsewhere
					Texel[0] = Pack((At(x, y, z) + 0.5f * At(x * 2 + 11, y * 2 + 23, z * 2 + 37) + 0.25f * At(x * 4 + 41, y * 4 + 5, z * 4 + 17)) / 1.3f);
					Texel[1] = Pack(At(x + 29, y + 13, z + 43));
					Texel[2] = Pack(At(z + 7, x + 47, y + 19));
					Texel[3] = 255;
				}
			}
		}

		TextureDesc2 Desc;
		Desc.Type   = TextureType::Texture3D;
		Desc.Width  = Desc.Height = Desc.Depth = Size;
		Desc.Mips   = 7;
		Desc.Format = TextureFormat::RGBA8;
		Texture2* Texture = Device->CreateTexture(Desc);
		Device->SetDebugName(Texture, "Fog Noise");

		std::vector<u8> Mips = Texels; // one after the other
		for (int Next = Size / 2; Next > 0; Next /= 2)
		{
			std::vector<u8> Smaller(Next * Next * Next * 4);
			for (int i = 0; i < (int)Smaller.size(); i++)
			{
				const int x = i / 4 % Next, y = i / 4 / Next % Next, z = i / 4 / Next / Next;
				int Sum = 4;
				for (int j = 0; j < 8; j++)
					Sum += Texels[(((z * 2 + (j >> 2)) * Next * 2 + y * 2 + ((j >> 1) & 1)) * Next * 2 + x * 2 + (j & 1)) * 4 + i % 4];
				Smaller[i] = u8(Sum / 8);
			}
			Texels = std::move(Smaller);
			Mips.insert(Mips.end(), Texels.begin(), Texels.end());
		}
		Device->UploadTextureMipData(Texture, 0, 0, Mips.data());
		return Texture;
	}

	static void CreateGPUSceneBuffers(SPtr<DeviceVulkan> Device, u64 Size, const char* Name, Buffer*& Buf)
	{
		BufferDesc Desc;
		Desc.Size = Size;
		Desc.BindFlags = BufferType::UAV;
		Buf = Device->CreateBuffer(Desc, nullptr);
		Device->SetDebugName(Buf, Name);
	}

	static void DestroyGPUSceneBuffers(SPtr<DeviceVulkan> Device, Buffer* Buf)
	{
		Device->DestroyBuffer(Buf);
	}

	// An empty TLAS sized for Capacity instances
	static AccelerationStructure* CreateSceneTLAS(SPtr<DeviceVulkan> Device, u32 Capacity)
	{
		AccelerationStructureDesc TlasDesc{};
		TlasDesc.Type = AccelerationStructureType::TLAS;
		TlasDesc.Instances.assign(Capacity, { Matrix(1), nullptr });
		return Device->CreateAccelerationStructure(TlasDesc);
	}

	void GPUScene::EnsureMeshCapacity()
	{
		const u32 Needed = (u32)Meshes.Size();
		if (Needed <= MeshCapacity)
			return;

		u32 Capacity = MeshCapacity;
		while (Capacity < Needed)
			Capacity *= 2;

		// the scene set and the TLAS are in use by the frames in flight; growing is rare
		Device->QueueWaitIdle();

		DestroyGPUSceneBuffers(Device, MeshesBuffer);
		CreateGPUSceneBuffers(Device, u64(Capacity) * sizeof(GPUSceneMeshCompact), "GPUScene.Meshes", MeshesBuffer);
		Device->UpdateDescriptorSet(SceneSet, 2, 0, MeshesBuffer);
		DestroyGPUSceneBuffers(Device, PreviousTransformsBuffer);
		CreateGPUSceneBuffers(Device, u64(Capacity) * sizeof(GPUMatrix3x4), "GPUScene.PreviousTransforms", PreviousTransformsBuffer);
		Device->UpdateDescriptorSet(SceneSet, 5, 0, PreviousTransformsBuffer);
		bMeshRecordsLost = true;

		Device->DestroyAccelerationStructure(TLAS);
		TLAS = CreateSceneTLAS(Device, Capacity);

		Log::Message("GPUScene: mesh capacity %u -> %u", MeshCapacity, Capacity);
		MeshCapacity = Capacity;
	}

	static VkDescriptorSetLayout CreateSceneSetLayout(DeviceVulkan* Device)
	{
		const VkDescriptorType Types[] = {
			VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, // 0 scene
			VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, // 1 lights
			VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, // 2 meshes
			VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, // 3 materials (GPUResources)
			VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, // 4 texture streaming feedback (StreamingSystem)
			VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, // 5 previous transforms
			VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, // 6 waters
		};

		VkDescriptorSetLayoutBinding Bindings[std::size(Types)];
		for (u32 i = 0; i < std::size(Types); i++)
		{
			Bindings[i] = VkDescriptorSetLayoutBinding{};
			Bindings[i].binding         = i;
			Bindings[i].descriptorType  = Types[i];
			Bindings[i].descriptorCount = 1;
			Bindings[i].stageFlags      = VK_SHADER_STAGE_ALL;
		}

		VkDescriptorSetLayoutCreateInfo LayoutInfo{};
		LayoutInfo.sType        = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
		LayoutInfo.bindingCount = (u32)std::size(Bindings);
		LayoutInfo.pBindings    = Bindings;

		VkDescriptorSetLayout Layout = VK_NULL_HANDLE;
		VK_CHECK(vkCreateDescriptorSetLayout(Device->_Device, &LayoutInfo, nullptr, &Layout));
		return Layout;
	}

	static void DestroySceneMeshDeform(SPtr<DeviceVulkan> Device, GPUMeshDeform* Deform)
	{
		if (Deform == nullptr)
			return;

		Device->Resources->FreeGeometry(Deform->Range.Offset, Deform->Range.Size); // reused after the frames in flight
		RemoveProfilingMemory(MemoryCounter_SceneMeshes, Deform->Range.Size);
		RemoveProfilingMemory(MemoryCounter_SceneAnimationDeform, Deform->Range.Size + Device->BLASes->GetSize(Deform->BLAS));
		Device->BLASes->Remove(Deform->BLAS);

		*Deform = {};
	}

	static GPUMeshDeform* CreateSceneMeshDeform(SPtr<DeviceVulkan> Device, const Mesh2* MeshAsset, const MeshPrimitive& Primitive)
	{
		if (Device == nullptr || MeshAsset == nullptr)
			return nullptr;

		const CPUMeshResource&  CPU    = Primitive.CPU;
		const GPUMeshResource&  GPU    = Primitive.GPU;
		const std::vector<u32>& Source = Primitive.Clusters.SourceVertices;
		const bool bSkinned = GPU.BoneIndices != 0 && GPU.BoneWeights != 0;
		const bool bMorphed = GPU.MorphDeltas != 0 && GPU.MorphTargetCount > 0;
		if (GPU.Geometry == 0 || (!bSkinned && !bMorphed))
			return nullptr;

		std::string DebugName = std::filesystem::path(MeshAsset->SourcePath).filename().string();
		if (!Primitive.Name.empty())
			DebugName += DebugName.empty() ? Primitive.Name : (" " + Primitive.Name);

		// One range of the geometry pool: the instance's header, then the deform outputs, LOD 0's
		// positions, previous positions and normals, starting as the rest pose, and every LOD's
		// clusters, for their posed bounds (DeformMesh.hlsl writes them before they are read).
		// Coarser LODs' vertices are among LOD 0's: they find theirs with VertexRemap. UVs and
		// triangles stay the mesh's.
		const u64 N = Primitive.Clusters.LODs[0].VertexCount;
		COLUMBUS_ASSERT(Source.size() >= N);
		u32 ClusterCount = 0;
		for (u32 i = 0; i < GPU.Header.LODCount; i++)
			ClusterCount += GPU.Header.LODs[i].ClusterCount;
		auto Align = [](u64 V) { return (V + GPUResources::GeometryAlignment - 1) & ~(GPUResources::GeometryAlignment - 1); };
		const u64 HeaderSize    = Align(sizeof(GPUMeshGeometry));
		const u64 PositionsSize = sizeof(Vector4) * N;
		const u64 NormalsSize   = Align(sizeof(u32) * N);
		const u64 Size = HeaderSize + PositionsSize * 2 + NormalsSize + Align(sizeof(MeshCluster) * ClusterCount);

		GPUResources& Resources = *Device->Resources;
		const u64 Offset = Resources.AllocateGeometry(Size);
		if (Offset == GPUResources::InvalidGeometry)
		{
			Log::Error("Geometry pool is full (%llu of %llu MB used): %s doesn't deform. Raise Rendering.GeometryPoolMB in the project.",
				Resources.GetGeometryUsed() >> 20, Resources.GetGeometryCapacity() >> 20, DebugName.c_str());
			return nullptr;
		}

		GPUMeshDeform* Deform = new GPUMeshDeform();
		Deform->VertexCount   = (u32)N;
		Deform->Range         = { Offset, Size };
		Deform->Header        = Resources.GetGeometryAddress() + Offset;
		Deform->Positions     = Deform->Header + HeaderSize;
		Deform->PrevPositions = Deform->Positions + PositionsSize;
		Deform->Normals       = Deform->PrevPositions + PositionsSize;
		Deform->ClusterCount  = ClusterCount;

		GPUMeshGeometry Header = GPU.Header;
		Header.Flags |= MeshFlagFloatPositions;
		u32 Clusters = u32(Offset + HeaderSize + PositionsSize * 2 + NormalsSize);
		for (u32 i = 0; i < Header.LODCount; i++)
		{
			GPUMeshLOD& LOD = Header.LODs[i];
			LOD.Clusters      = Clusters;
			LOD.Positions     = u32(Offset + HeaderSize);
			LOD.PrevPositions = u32(Offset + HeaderSize + PositionsSize);
			LOD.Normals       = u32(Offset + HeaderSize + PositionsSize * 2);
			LOD.VertexRemap   = GPU.DeformRemaps[i];
			Clusters += LOD.ClusterCount * sizeof(MeshCluster);
		}

		std::vector<u32> Block(Size / sizeof(u32), 0);
		memcpy(Block.data(), &Header, sizeof(Header));
		u32* Positions     = Block.data() + HeaderSize / 4;
		u32* PrevPositions = Positions + N * 4;
		u32* Normals       = PrevPositions + N * 4;
		for (u64 i = 0; i < N; i++)
		{
			const u32 Vertex = Source[i];
			Normals[i] = EncodeMeshNormal(CPU.Normals[Vertex]);
			memcpy(Positions + i * 4, &CPU.Vertices[Vertex], sizeof(Vector3));
			Positions[i * 4 + 3] = EncodeMeshTangent(Normals[i], CPU.Tangents[Vertex]);
			memcpy(PrevPositions + i * 4, &CPU.Vertices[Vertex], sizeof(Vector3));
		}
		Resources.UploadGeometry(Offset, Block.data(), Size);

		if (MeshAsset->ImportSettings.BuildBLAS && GPU.GetTracedTriangleCount() > 0)
		{
			HBLASRequest Request;
			Request.Positions          = Deform->Positions;
			Request.FloatPositions     = true;
			Request.VertexCount        = Deform->VertexCount;
			Request.ResidentIndices    = GPU.DeformIndices;
			Request.ResidentIndexCount = GPU.GetTracedTriangleCount() * 3;
			Request.AllowRefit         = true;
			Request.Name               = DebugName + " Deform BLAS";
			Deform->BLAS = Device->BLASes->Add(Request);
		}

		AddProfilingMemory(MemoryCounter_SceneMeshes, Size);
		AddProfilingMemory(MemoryCounter_SceneAnimationDeform, Size + Device->BLASes->GetSize(Deform->BLAS));

		return Deform;
	}

	static GPUViewCamera CreateCameraCompact(const Camera& Camera)
	{
		return GPUViewCamera
		{
			.ViewMatrix           = Camera.GetViewMatrix(),
			.ProjectionMatrix     = Camera.GetProjectionMatrix(),
			.ViewProjectionMatrix = Camera.GetViewProjection(),

			.InverseViewMatrix           = Camera.GetViewMatrix().GetInverted(),
			.InverseProjectionMatrix     = Camera.GetProjectionMatrix().GetInverted(),
			.InverseViewProjectionMatrix = Camera.GetViewProjection().GetInverted(),

			.CameraPosition = Vector4(Camera.Pos, 0),
			.CameraForward  = Vector4(Camera.Direction(), 0),
			.CameraUp       = Vector4(Camera.Up(), 0),
			.CameraRight    = Vector4(Camera.Right(), 0),
			.Jittering      = Camera.GetJittering(),
		};
	}

	bool GPULight::NeedsRTShadowDenoiser() const
	{
		if ((Flags & ELightFlags::Shadow) == (ELightFlags)0)
		{
			return false;
		}

		// if very dim it doesn't affect lighting too much
		if (Color.XYZ().Length() < 0.001f)
			return false;

		return SourceRadius > 0.0001f ||
			((Type == LightType::Rectangle || Type == LightType::Disc) && (SizeOrSpotAngles.X > 0.0001f || SizeOrSpotAngles.Y > 0.0001f));
	}

	GPULightCompact CreateCompact(const GPULight& Light)
	{
		return GPULightCompact{
			.Position            = Light.Position,
			.Direction           = Light.Direction,
			.Color               = Light.Color,
			.Type                = Light.Type,
			.Range               = Light.Range,
			.SourceRadius        = Light.SourceRadius,
			.VolumetricIntensity = Light.VolumetricIntensity,
			.Flags               = Light.Flags,
			.SizeOrSpotAngles    = Light.SizeOrSpotAngles,
			.ShadowResolution    = Light.ShadowResolution,
			.FirstShadowView     = Light.FirstShadowView,
			.ShadowViewCount     = Light.ShadowViewCount,
			.RTShadowMaskIndex   = Light.RTShadowMaskIndex,
			.ShadowDepthBias     = Light.ShadowDepthBias,
			.ShadowNormalBias    = Light.ShadowNormalBias,
			.ShadowSlopeBias     = Light.ShadowSlopeBias,
			.ShadowFilterRadius  = Light.ShadowFilterRadius,
			.ShadowDistance      = Light.ShadowDistance,
			.ShadowCascadeCount  = Light.ShadowCascadeCount,
			.ShadowSplitLambda   = Light.ShadowSplitLambda,
			.ShadowCascadeBlend  = Light.ShadowCascadeBlend,
			.ShadowConeAngle     = Light.ShadowConeAngle,
			.ContactShadowLength = Light.ContactShadowLength,
		};
	}

	void GPUScene::Update()
	{
		PROFILE_SCOPE("Update scene", Geometry);
		// Shadow casters depend on the materials' shading and alpha, which change through
		// GPUResources::UpdateMaterial: the shared table is small, hash it.
		size_t MaterialHash = 0;

		const TStableSparseArray<GPUMaterialCompact>& MaterialTable = Device->Resources->GetMaterialTable();
		for (size_t i = 0; i < MaterialTable.Size(); i++)
		{
			const GPUMaterialCompact& Material = MaterialTable.Data()[i];
			const HGPUMaterial        Handle   = MaterialTable.GetHandleAtDenseIndex(i);
			hash_combine(MaterialHash, Handle.index);
			hash_combine(MaterialHash, Handle.generation);
			hash_combine(MaterialHash, Material.ModeAndFlags);
			hash_combine(MaterialHash, Material.AlphaCutoff);
			hash_combine(MaterialHash, Material.Albedo[3]);
			hash_combine(MaterialHash, Material.AlbedoId);
		}

		if (MaterialHash != ShadowMaterialHash)
		{
			ShadowMaterialHash = MaterialHash;

			for (GPULight& Light : Lights)
			{
				RebuildShadowCasters(Light);
			}
		}

		for (int i = 0; i < (int)Lights.Size(); i++)
		{
			const GPULight& SceneLight = Lights.Data()[i];

			// select first directional light as sun direction
			if (SceneLight.Type == LightType::Directional)
			{
				SunDirection = Vector4(SceneLight.Direction.XYZ().Normalized(), 0);
			}
		}
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Persistent local-light shadow interactions

	Box GPUScene::GetMeshBounds(const GPUSceneMesh& Mesh)
	{
		return GetLocalMeshBounds(Mesh).CalcTransformedBox(Mesh.Transform);
	}

	Box GPUScene::GetLocalMeshBounds(const GPUSceneMesh& Mesh)
	{
		const auto& Resource = *Mesh.MeshResource;

		if (!Resource.HasBounds)
		{
			return Box(Vector3(1), Vector3(-1));
		}

		Box Local = Resource.Bounds;

		if (Mesh.Deform)
		{
			const auto* Instance = MeshInstances.Get(Mesh.Instance);
			COLUMBUS_ASSERT(Instance != nullptr);

			const std::span<const float> Weights = Resource.MorphDeltas ? std::span<const float>(Instance->MorphWeights) : std::span<const float>();
			const std::span<const Matrix> Skins = Resource.BoneIndices && Resource.BoneWeights ? std::span<const Matrix>(Instance->SkinMatrices) : std::span<const Matrix>();
			Local = Local.CalcDeformedBox(Resource.MorphPositionBounds, Weights, Skins, Resource.BoneBounds);
		}

		return Local;
	}

	HStableFoliageVolumeId GPUScene::AddFoliageVolume()
	{
		return FoliageVolumes.Add(GPUFoliageVolume{});
	}

	void GPUScene::UpdateFoliageVolume(HStableFoliageVolumeId Id, const Matrix& LocalToWorld, std::vector<GPUFoliageLayer> Layers,
		const void* HeightmapSource, const u16* Heights, int Width, int Height, bool bReuploadHeights)
	{
		GPUFoliageVolume* Volume = FoliageVolumes.Get(Id);
		if (Volume == nullptr)
			return;

		Volume->LocalToWorld = LocalToWorld;
		Volume->WorldBounds  = Box(Vector3(-0.5f), Vector3(0.5f)).CalcTransformedBox(LocalToWorld);
		Volume->Layers       = std::move(Layers);

		const bool bNoHeights = HeightmapSource == nullptr || Heights == nullptr || Width <= 0 || Height <= 0;
		if (bNoHeights || HeightmapSource != Volume->HeightsSource || bReuploadHeights)
		{
			if (Volume->Heights)
				Device->DestroyBufferDeferred(Volume->Heights);
			Volume->Heights = nullptr;
			Volume->HeightsSource = nullptr;
			Volume->Width = Volume->Height = 0;

			if (!bNoHeights)
			{
				// padded to whole u32s: the shaders read heights two at a time
				const u64 Bytes = ((u64)Width * Height * sizeof(u16) + 3) & ~3ull;
				std::vector<u8> Padded(Bytes, 0);
				memcpy(Padded.data(), Heights, (size_t)Width * Height * sizeof(u16));

				BufferDesc Desc;
				Desc.Size      = Bytes;
				Desc.BindFlags = BufferType::UAV;
				Volume->Heights = Device->CreateBuffer(Desc, Padded.data());
				Device->SetDebugName(Volume->Heights, "GPUScene.FoliageHeights");
				Volume->HeightsSource = HeightmapSource;
				Volume->Width  = Width;
				Volume->Height = Height;
			}
		}
	}

	void GPUScene::RemoveFoliageVolume(HStableFoliageVolumeId Id)
	{
		GPUFoliageVolume* Volume = FoliageVolumes.Get(Id);
		if (Volume == nullptr)
			return;
		if (Volume->Heights)
			Device->DestroyBufferDeferred(Volume->Heights);
		FoliageVolumes.Remove(Id);
	}

	MaterialShadingMode GPUScene::GetShadingMode(const GPUSceneMesh& Mesh) const
	{
		const GPUMaterialCompact* Material = Device->Resources->GetMaterial(Mesh.MaterialId);
		return Material != nullptr ? Material->GetShadingMode() : MaterialShadingMode::Opaque;
	}

	static bool IsShadowCaster(GPUScene& Scene, const GPUSceneMesh* Mesh)
	{
		if (!Mesh || !Mesh->MeshResource || Mesh->MeshResource->Geometry == 0)
		{
			return false;
		}

		const MaterialShadingMode Mode = Scene.GetShadingMode(*Mesh);
		return Mesh->CastShadows && !IsDrawnOverScene(Mode);
	}

	static bool HasLocalShadow(const GPULight& Light)
	{
		const bool Local = Light.Type == LightType::Point || Light.Type == LightType::Spot || Light.Type == LightType::Rectangle || Light.Type == LightType::Disc;
		return Local && (Light.Flags & ELightFlags::Shadow) != 0;
	}

	void GPUScene::UpdateShadowCaster(HStableMeshId Id, bool Removed)
	{
		PROFILE_CPU(CpuCounterShadowInteractions, Shadows);

		const u64 Key = (u64(Id.generation) << 32) | Id.index;
		const auto* Mesh = Removed ? nullptr : Meshes.Get(Id);
		const bool Caster = IsShadowCaster(*this, Mesh);
		const Box Bounds = Caster ? GetMeshBounds(*Mesh) : Box();

		for (GPULight& Light : Lights)
		{
			if (!HasLocalShadow(Light))
			{
				continue;
			}

			const auto Existing = Light.ShadowCasters.find(Key);
			const u32 OldMask  = Existing == Light.ShadowCasters.end() ? 0 : Existing->second;
			const u32 FaceMask = Caster ? ShadowCasterViewMask(Light, Bounds) : 0;

			if (FaceMask)
			{
				Light.ShadowCasters[Key] = FaceMask;
			}
			else
			{
				Light.ShadowCasters.erase(Key);
			}

			if (OldMask || FaceMask)
			{
				++Light.ShadowRevision;

				for (u32 i = 0; i < Light.ShadowCasterCounts.size(); ++i)
				{
					if (OldMask & (1u << i))
					{
						--Light.ShadowCasterCounts[i];
					}

					if (FaceMask & (1u << i))
					{
						++Light.ShadowCasterCounts[i];
					}
				}
			}
		}
	}

	void GPUScene::RebuildShadowCasters(GPULight& Light)
	{
		PROFILE_CPU(CpuCounterShadowInteractions, Shadows);

		Light.ShadowCasters.clear();
		Light.ShadowCasterCounts.fill(0);
		++Light.ShadowRevision;

		if (!HasLocalShadow(Light))
		{
			return;
		}

		for (u32 i = 0; i < Meshes.Size(); ++i)
		{
			if (!IsShadowCaster(*this, &Meshes[i]))
			{
				continue;
			}

			const u32 Mask = ShadowCasterViewMask(Light, GetMeshBounds(Meshes[i]));

			if (Mask)
			{
				const auto Id = Meshes.GetHandleAtDenseIndex(i);
				Light.ShadowCasters.emplace((u64(Id.generation) << 32) | Id.index, Mask);

				for (u32 Face = 0; Face < Light.ShadowCasterCounts.size(); ++Face)
				{
					Light.ShadowCasterCounts[Face] += (Mask >> Face) & 1u;
				}
			}
		}
	}

	bool GPUScene::IsMeshInstanceValid(HStableMeshInstanceId Id) const
	{
		return MeshInstances.IsValid(Id);
	}

	HStableMeshInstanceId GPUScene::AddMeshInstance(Mesh2& MeshAsset, const GPUSceneMeshInstanceState& State)
	{
		PROFILE_SCOPE("Add mesh instance", Geometry);
		assert(State.Materials.size() == MeshAsset.Primitives.size());
		assert(State.MorphWeights.size() == MeshAsset.Morphs.size());

		GPUSceneMeshInstance Instance;
		Instance.Primitives.reserve(MeshAsset.Primitives.size());
		Instance.SkinMatrices.assign(State.SkinMatrices.begin(), State.SkinMatrices.end());
		Instance.MorphWeights.assign(State.MorphWeights.begin(), State.MorphWeights.end());

		const HStableMeshInstanceId InstanceId = MeshInstances.Add(Instance);
		GPUSceneMeshInstance* StoredInstance = MeshInstances.Get(InstanceId);
		assert(StoredInstance != nullptr);
		StoredInstance->Water = SetWater(0, { State.WaterMap, State.WaterFlow, State.WaterExtent });

		for (size_t PrimitiveIndex = 0; PrimitiveIndex < MeshAsset.Primitives.size(); PrimitiveIndex++)
		{
			MeshPrimitive& Primitive = MeshAsset.Primitives[PrimitiveIndex];
			assert(Primitive.CPU.MorphTargets.size() == MeshAsset.Morphs.size());

			GPUSceneMesh Mesh;
			Mesh.MeshResource = &Primitive.GPU;
			Mesh.Instance = InstanceId;
			Mesh.Transform = State.Transform;
			Mesh.PrevTransform = State.Transform;
			Mesh.MaterialId = State.Materials[PrimitiveIndex];
			Mesh.CastShadows = State.CastShadows;
			Mesh.VisibleInMainView = State.VisibleInMainView;
			Mesh.DecalLayers = State.DecalLayers;
			Mesh.Water = StoredInstance->Water;
			Mesh.Ocean = State.Ocean;

			Mesh.Deform = CreateSceneMeshDeform(Device, &MeshAsset, Primitive);
			StoredInstance->Primitives.push_back(Meshes.Add(Mesh));
			MarkMeshChanged(StoredInstance->Primitives.back());
		}

		if (!StoredInstance->SkinMatrices.empty() || !StoredInstance->MorphWeights.empty())
			DeformingInstances.push_back(InstanceId);

		for (HStableMeshId Id : StoredInstance->Primitives)
		{
			UpdateShadowCaster(Id);
		}

		return InstanceId;
	}

	void GPUScene::RemoveMeshInstance(HStableMeshInstanceId Id)
	{
		GPUSceneMeshInstance* Instance = MeshInstances.Get(Id);
		assert(Instance != nullptr);

		for (HStableMeshId PrimitiveId : Instance->Primitives)
		{
			GPUSceneMesh* Mesh = Meshes.Get(PrimitiveId);
			assert(Mesh != nullptr);
			DestroySceneMeshDeform(Device, Mesh->Deform);
			delete Mesh->Deform;
			Mesh->Deform = nullptr;
			UpdateShadowCaster(PrimitiveId, true);

			// the last mesh takes its place
			const u32 Index = (u32)Meshes.GetDenseIndex(PrimitiveId);
			Meshes.Remove(PrimitiveId);
			if (Index < Meshes.Size())
				MarkMeshChanged(Meshes.GetHandleAtDenseIndex(Index));
		}

		if (!Instance->SkinMatrices.empty() || !Instance->MorphWeights.empty())
			std::erase_if(DeformingInstances, [Id](HStableMeshInstanceId Other) { return Other.index == Id.index; });
		SetWater(Instance->Water, {});
		MeshInstances.Remove(Id);
	}

	u32 GPUScene::SetWater(u32 Number, const GPUWaterCompact& Water)
	{
		if (Waters[Number] == Water)
			return Number;

		if (Water == GPUWaterCompact{})
		{
			Waters[Number] = {};
			FreeWaters.push_back(Number);
			return 0;
		}

		if (Number == 0)
		{
			if (!FreeWaters.empty())
			{
				Number = FreeWaters.back();
				FreeWaters.pop_back();
			}
			else if (Waters.size() < MaxWaters)
			{
				Number = (u32)Waters.size();
				Waters.emplace_back();
			}
			else
			{
				Log::Error("GPUScene: more than %d waters, one has no waves", MaxWaters - 1);
				return 0;
			}
		}
		Waters[Number] = Water;
		bWatersChanged = true;
		return Number;
	}

	void PackLightmapPlacement(int TextureId, int AtlasSize, const Vector4& ScaleOffset, u32 (&Out)[2])
	{
		assert(TextureId < 0xFFFF && AtlasSize % 4 == 0 && AtlasSize <= MaxLightmapAtlasSize);
		const auto Texels = [&](float Share) { return (u32)std::lround(Share * AtlasSize); };
		const u32  Size   = Texels(ScaleOffset.X);
		Out[0] = u32(TextureId & 0xFFFF) | u32(AtlasSize / 4) << 16 | (Size & 31) << 27;
		Out[1] = Texels(ScaleOffset.Z) | Texels(ScaleOffset.W) << 12 | (Size >> 5) << 24;
	}

	void GPUScene::SetMeshInstanceLightmap(HStableMeshInstanceId Id, int Atlas, int AtlasSize, const Vector4& ScaleOffset)
	{
		GPUSceneMeshInstance* Instance = MeshInstances.Get(Id);
		assert(Instance != nullptr);

		for (HStableMeshId PrimitiveId : Instance->Primitives)
		{
			GPUSceneMesh* Mesh = Meshes.Get(PrimitiveId);
			assert(Mesh != nullptr);
			Mesh->LightmapId		  = Atlas;
			Mesh->LightmapAtlasSize   = Atlas >= 0 ? AtlasSize : 0;
			Mesh->LightmapScaleOffset = Atlas >= 0 ? ScaleOffset : Vector4(0.0f);
			MarkMeshChanged(PrimitiveId);
		}
	}

	void GPUScene::SetLightmapAtlasTexture(int Index, Texture2* Texture, int AtlasSize)
	{
		assert(Index >= 0);
		if ((int)LightmapAtlases.size() <= Index)
			LightmapAtlases.resize(Index + 1);

		GPULightmapAtlas& Atlas = LightmapAtlases[Index];
		const int OldTextureIndex = GetLightmapTextureIndex(Index);
		if (Atlas.Texture != nullptr && Atlas.Texture != Texture)
		{
			Device->Resources->RemoveTexture(Atlas.TextureId);
			RemoveProfilingMemory(MemoryCounter_SceneLightmaps, Atlas.Texture->GetSize());
			Device->DestroyTextureDeferred(Atlas.Texture);
		}

		if (Texture != nullptr && Atlas.Texture != Texture)
		{
			Atlas.TextureId = Device->Resources->AddTexture(Texture);
			AddProfilingMemory(MemoryCounter_SceneLightmaps, Texture->GetSize());
			Device->SetDebugName(Texture, "GPUScene.LightmapAtlas");
		}

		if (Texture == nullptr)
			Atlas.TextureId = {};
		Atlas.Texture   = Texture;
		Atlas.AtlasSize = Texture != nullptr ? AtlasSize : 0;

		if (GetLightmapTextureIndex(Index) != OldTextureIndex)
		{
			for (u32 i = 0; i < (u32)Meshes.Size(); i++)
			{
				if (Meshes[i].LightmapId == Index)
					MarkMeshChanged(Meshes.GetHandleAtDenseIndex(i));
			}
		}
	}

	void GPUScene::ClearLightmapAtlases()
	{
		for (int Index = 0; Index < (int)LightmapAtlases.size(); Index++)
			SetLightmapAtlasTexture(Index, nullptr, 0);
		LightmapAtlases.clear();
	}

	int GPUScene::GetLightmapTextureIndex(int Atlas) const
	{
		if (Atlas < 0 || Atlas >= (int)LightmapAtlases.size() || LightmapAtlases[Atlas].Texture == nullptr)
			return -1;

		return Device->Resources->Slot(LightmapAtlases[Atlas].TextureId);
	}

	void GPUScene::ClearMeshLightmaps()
	{
		for (u32 Index = 0; Index < Meshes.Size(); Index++)
		{
			GPUSceneMesh& Mesh = Meshes[Index];
			Mesh.LightmapId		  = -1;
			Mesh.LightmapAtlasSize   = 0;
			Mesh.LightmapScaleOffset = Vector4(0.0f);
			MarkMeshChanged(Meshes.GetHandleAtDenseIndex(Index));
		}
	}

	void GPUScene::UpdateMeshInstance(HStableMeshInstanceId Id, const GPUSceneMeshInstanceState& State)
	{
		GPUSceneMeshInstance* Instance = MeshInstances.Get(Id);
		assert(Instance != nullptr);
		assert(State.Materials.size() == Instance->Primitives.size());
		assert(State.SkinMatrices.size() == Instance->SkinMatrices.size());
		assert(State.MorphWeights.size() == Instance->MorphWeights.size());

		const bool SkinChanged  = !State.SkinMatrices.empty() && memcmp(Instance->SkinMatrices.data(), State.SkinMatrices.data(), State.SkinMatrices.size_bytes()) != 0;
		const bool MorphChanged = !State.MorphWeights.empty() && memcmp(Instance->MorphWeights.data(), State.MorphWeights.data(), State.MorphWeights.size_bytes()) != 0;

		Instance->SkinMatrices.assign(State.SkinMatrices.begin(), State.SkinMatrices.end());
		Instance->MorphWeights.assign(State.MorphWeights.begin(), State.MorphWeights.end());
		Instance->Water = SetWater(Instance->Water, { State.WaterMap, State.WaterFlow, State.WaterExtent });

		for (size_t PrimitiveIndex = 0; PrimitiveIndex < Instance->Primitives.size(); PrimitiveIndex++)
		{
			GPUSceneMesh* Mesh = Meshes.Get(Instance->Primitives[PrimitiveIndex]);
			assert(Mesh != nullptr);
			const auto MaterialId = State.Materials[PrimitiveIndex];
			const bool TransformChanged = memcmp(&Mesh->Transform, &State.Transform, sizeof(Matrix)) != 0;
			const bool MaterialChanged  = Mesh->MaterialId.index != MaterialId.index || Mesh->MaterialId.generation != MaterialId.generation;
			const bool ShadowsChanged   = Mesh->CastShadows != State.CastShadows;
			const bool FlagsChanged     = Mesh->VisibleInMainView != State.VisibleInMainView || Mesh->DecalLayers != State.DecalLayers || Mesh->Water != Instance->Water;

			Mesh->Transform   = State.Transform;
			Mesh->MaterialId  = MaterialId;
			Mesh->CastShadows = State.CastShadows;
			Mesh->VisibleInMainView = State.VisibleInMainView;
			Mesh->DecalLayers = State.DecalLayers;
			Mesh->Water = Instance->Water;
			Mesh->Ocean = State.Ocean;

			// not the pose: that isn't in the record
			if (TransformChanged || MaterialChanged || ShadowsChanged || FlagsChanged)
			{
				MarkMeshChanged(Instance->Primitives[PrimitiveIndex]);
			}

			if (TransformChanged || MaterialChanged || ShadowsChanged || SkinChanged || MorphChanged)
			{
				UpdateShadowCaster(Instance->Primitives[PrimitiveIndex]);
			}
		}
	}

	void GPUScene::MarkMeshChanged(HStableMeshId Id)
	{
		GPUSceneMesh* Mesh = Meshes.Get(Id);
		assert(Mesh != nullptr);

		Mesh->Current = false;
		if (!Mesh->InChanged)
		{
			Mesh->InChanged = true;
			ChangedMeshes.push_back(Id);
		}
	}

	std::vector<GPUScene::HMeshRange> GPUScene::TakeChangedMeshes()
	{
		std::vector<u32> Indices;
		Indices.reserve(ChangedMeshes.size());
		for (HStableMeshId Id : ChangedMeshes)
		{
			if (GPUSceneMesh* Mesh = Meshes.Get(Id))
			{
				Mesh->Uploaded = true;
				Mesh->Current  = true;
				Indices.push_back((u32)Meshes.GetDenseIndex(Id));
			}
		}
		bMeshRecordsUploaded = true;

		// With many, all: the workers write one range together
		const u32 Count = (u32)Meshes.Size();
		if (bMeshRecordsLost || Indices.size() > Count / 8)
		{
			bMeshRecordsLost = false;
			return { { 0, Count } };
		}

		// Near ones share a copy: a few records that didn't change cost less than another
		constexpr u32 MaxGap = 8;
		std::sort(Indices.begin(), Indices.end());
		std::vector<HMeshRange> Ranges;
		for (u32 Index : Indices)
		{
			if (Ranges.empty() || Index > Ranges.back().First + Ranges.back().Count + MaxGap)
				Ranges.push_back({ Index, 1 });
			else
				Ranges.back().Count = Index - Ranges.back().First + 1;
		}
		return Ranges;
	}

	void GPUScene::SavePreviousMeshTransforms()
	{
		PROFILE_SCOPE("Save previous transforms", Geometry);

		// The scene wasn't drawn last frame: nobody has motion history
		if (!bMeshRecordsUploaded)
		{
			for (u32 i = 0; i < (u32)Meshes.Size(); i++)
			{
				GPUSceneMesh& Mesh = Meshes[i];
				Mesh.PrevTransform      = Mesh.Transform;
				Mesh.MotionHistoryValid = false;
				Mesh.Uploaded           = false;
				MarkMeshChanged(Meshes.GetHandleAtDenseIndex(i));
			}
			return;
		}
		bMeshRecordsUploaded = false;

		// Those not listed have settled: they stand still and were drawn
		std::erase_if(ChangedMeshes, [this](HStableMeshId Id)
		{
			GPUSceneMesh* Mesh = Meshes.Get(Id);
			if (Mesh == nullptr)
				return true;

			const bool Settled = Mesh->Current && Mesh->MotionHistoryValid && memcmp(&Mesh->PrevTransform, &Mesh->Transform, sizeof(Matrix)) == 0;
			Mesh->PrevTransform      = Mesh->Transform;
			Mesh->MotionHistoryValid = Mesh->Uploaded;
			Mesh->Current            = Settled;
			Mesh->InChanged          = !Settled;
			return Settled;
		});
	}

	HStableLightId GPUScene::AddLight(const GPULight& Light)
	{
		const auto Id = Lights.Add(Light);
		RebuildShadowCasters(*Lights.Get(Id));
		return Id;
	}

	void GPUScene::UpdateLight(HStableLightId Id, const GPULight& Light)
	{
		GPULight* Existing = Lights.Get(Id);
		if (Existing == nullptr)
		{
			return;
		}

		const bool TransformChanged  = Existing->Position != Light.Position || Existing->Direction != Light.Direction;
		const bool InfluenceChanged  = Existing->Type != Light.Type || Existing->Flags != Light.Flags || Existing->Range != Light.Range || Existing->SizeOrSpotAngles != Light.SizeOrSpotAngles;
		const bool ProjectionChanged = Existing->ShadowNearPlane != Light.ShadowNearPlane || Existing->ShadowDistance != Light.ShadowDistance || Existing->ShadowConeAngle != Light.ShadowConeAngle;
		const bool RasterChanged     = Existing->ShadowResolution != Light.ShadowResolution || Existing->ShadowNormalBias != Light.ShadowNormalBias || Existing->ShadowSlopeBias != Light.ShadowSlopeBias;

		auto Casters = std::move(Existing->ShadowCasters);
		const u64  Revision = Existing->ShadowRevision;
		const auto Counts   = Existing->ShadowCasterCounts;

		*Existing = Light;
		Existing->ShadowCasters      = std::move(Casters);
		Existing->ShadowRevision     = Revision;
		Existing->ShadowCasterCounts = Counts;

		if (TransformChanged || InfluenceChanged || ProjectionChanged || RasterChanged)
		{
			RebuildShadowCasters(*Existing);
		}
	}

	void GPUScene::RemoveLight(HStableLightId Id)
	{
		Lights.Remove(Id);
	}

	HStableParticlesId GPUScene::AddParticleSystem(HParticleEmitterInstanceCPU* Emitter)
	{
		GPUSceneParticles Resource;
		Resource.ParticleInstance = Emitter;

		BufferDesc Desc;
		Desc.BindFlags = BufferType::UAV;
		Desc.Size = Emitter->Settings->MaxParticles * sizeof(GPUParticleCompact);

		Resource.DataBuffer = Device->CreateBuffer(Desc, nullptr);
		Device->SetDebugName(Resource.DataBuffer, "GPUScene.ParticleBuffer");

		return Particles.Add(Resource);
	}

	void GPUScene::DeleteParticleSystem(HStableParticlesId Id)
	{
		GPUSceneParticles* Resource = Particles.Get(Id);
		if (Resource && Resource->DataBuffer)
		{
			Device->DestroyBufferDeferred(Resource->DataBuffer);
		}

		Particles.Remove(Id);
	}

	HStableIrradianceVolumeId GPUScene::AddIrradianceVolume()
	{
		return IrradianceVolumes.Add(GPUIrradianceVolume{});
	}

	void GPUScene::RemoveIrradianceVolume(HStableIrradianceVolumeId Id)
	{
		if (GPUIrradianceVolume* Volume = IrradianceVolumes.Get(Id))
		{
			ReleaseIrradianceProbes(*Volume, true);
		}

		IrradianceVolumes.Remove(Id);
	}

	void GPUScene::SetIrradianceProbes(GPUIrradianceVolume& Volume, const void* Data, u64 Size)
	{
		ReleaseIrradianceProbes(Volume, true);

		if (Data == nullptr || Size == 0)
			return;

		BufferDesc Desc;
		Desc.BindFlags = BufferType::UAV;
		Desc.Size = Size;
		Volume.Probes = Device->CreateBuffer(Desc, Data);
		Volume.ProbeStride = sizeof(GPUIrradianceProbe);
		Device->SetDebugName(Volume.Probes, "GPUScene.IrradianceProbes");
		AddProfilingMemory(MemoryCounter_SceneIrradianceProbes, Volume.Probes->GetSize());
	}

	void GPUScene::ReleaseIrradianceProbes(GPUIrradianceVolume& Volume, bool bDeferred)
	{
		if (Volume.Probes == nullptr)
			return;

		RemoveProfilingMemory(MemoryCounter_SceneIrradianceProbes, Volume.Probes->GetSize());
		if (bDeferred)
			Device->DestroyBufferDeferred(Volume.Probes);
		else
			Device->DestroyBuffer(Volume.Probes);
		Volume.Probes = nullptr;
	}

	HStableReflectionCaptureId GPUScene::AddReflectionCapture()
	{
		return ReflectionCaptures.Add(GPUReflectionCapture{});
	}

	void GPUScene::RemoveReflectionCapture(HStableReflectionCaptureId Id)
	{
		if (GPUReflectionCapture* Capture = ReflectionCaptures.Get(Id))
		{
			ReleaseReflectionRadiance(*Capture, true);
		}

		ReflectionCaptures.Remove(Id);
	}

	Texture2* GPUScene::EnsureReflectionBakeCubemap(GPUReflectionCapture& Capture)
	{
		if (Capture.Resolution <= 0)
			return nullptr;

		const int MipCount = (int)ImageUtils::ImageFullMipCount((u32)Capture.Resolution, (u32)Capture.Resolution, 1);

		TextureDesc2 Desc;
		Desc.Type = TextureType::TextureCube;
		Desc.Usage = TextureUsage::StorageSampled;
		Desc.Width = (u32)Capture.Resolution;
		Desc.Height = (u32)Capture.Resolution;
		Desc.Mips = (u32)MipCount;
		Desc.Format = TextureFormat::RGBA32F;

		if (Capture.Radiance != nullptr && Capture.Radiance->GetDesc() == TextureUtils::NormalizeTextureDesc(Desc))
		{
			Capture.MipCount = MipCount;
			return Capture.Radiance;
		}

		ReleaseReflectionRadiance(Capture, true);

		Capture.Radiance = Device->CreateTexture(Desc);
		Capture.MipCount = MipCount;
		if (Capture.Radiance != nullptr)
		{
			Device->SetDebugName(Capture.Radiance, "GPUScene.ReflectionCaptureRadiance");
			AddProfilingMemory(MemoryCounter_SceneReflectionCaptures, Capture.Radiance->GetSize());
		}

		return Capture.Radiance;
	}

	bool GPUScene::SetReflectionRadiance(GPUReflectionCapture& Capture, const Image& CubeImage)
	{
		TextureDesc2 Desc;
		Desc.Usage = TextureUsage::Sampled;
		TextureUtils::SetTextureDescImageFields(Desc, CubeImage);

		Texture2* NewRadiance = Device->CreateTexture(CubeImage, Desc);
		if (NewRadiance == nullptr)
			return false;

		ReleaseReflectionRadiance(Capture, true);

		Capture.Radiance = NewRadiance;
		Capture.MipCount = (int)Math::Max(1u, (u32)CubeImage.MipMaps);
		Device->SetDebugName(Capture.Radiance, "GPUScene.ReflectionCaptureRadiance");
		AddProfilingMemory(MemoryCounter_SceneReflectionCaptures, Capture.Radiance->GetSize());
		return true;
	}

	void GPUScene::ReleaseReflectionRadiance(GPUReflectionCapture& Capture, bool bDeferred)
	{
		if (Capture.Radiance == nullptr)
			return;

		RemoveProfilingMemory(MemoryCounter_SceneReflectionCaptures, Capture.Radiance->GetSize());
		if (bDeferred)
			Device->DestroyTextureDeferred(Capture.Radiance);
		else
			Device->DestroyTexture(Capture.Radiance);
		Capture.Radiance = nullptr;
	}

	void GPUScene::ReleaseSkyMaps(bool bDeferred)
	{
		const auto Destroy = [&](Texture2* Texture)
		{
			if (Texture == nullptr)
				return;
			if (bDeferred)
				Device->DestroyTextureDeferred(Texture);
			else
				Device->DestroyTexture(Texture);
		};
		for (HSkyMaps::HMap& Map : SkyMaps.Maps)
		{
			if (Map.Texture != nullptr)
				Device->Resources->RemoveTexture(Map.Id);
			if (Map.Shadow != nullptr)
				Device->Resources->RemoveTexture(Map.ShadowId);
			Destroy(Map.Texture);
			Destroy(Map.Shadow);
		}
		Destroy(SkyMaps.Noise);
		SkyMaps = {};
	}

	GPUSceneCompact GPUScene::CreateCompact(const RenderView& View) const
	{
		Vector4 SHR(1, 0, 0, 0);
		Vector4 SHG(1, 0, 0, 0);
		Vector4 SHB(1, 0, 0, 0);

		HSkySettings SkyConverted = Sky;
		// convert units
		{
			SkyConverted.SunAngularRadius = Math::Radians(SkyConverted.SunAngularRadius);
			SkyConverted.SunDiscSoftness *= 0.001f;

			SkyConverted.PlanetRadiusKm     *= 1000;
			SkyConverted.AtmosphereHeightKm *= 1000;
			SkyConverted.RayleightHeightKm  *= 1000;
			SkyConverted.MieHeight          *= 1000;
			SkyConverted.OzonePeak          *= 1000;
			SkyConverted.OzoneFalloff       *= 1000;
		}

		return GPUSceneCompact
		{
			.CameraCur  = CreateCameraCompact(View.CameraCur),
			.CameraPrev = CreateCameraCompact(View.CameraPrev),

			.RenderSize = View.RenderSize,
			.OutputSize = View.OutputSize,

			.SunDirection = SunDirection,
			.SkySHR       = SHR,
			.SkySHG       = SHG,
			.SkySHB       = SHB,
			.SkyAverage   = Vector4(0),

			.MeshesCount    = (u32)Meshes.Size(),
			.MaterialsCount = (u32)Device->Resources->GetMaterialTable().Size(),
			.TexturesCount  = (u32)GPUResources::MaxTextures,
			.LightsCount    = (u32)Lights.Size(),
			.DecalsCount    = 0, // the view's visible decals, set by UploadGPUSceneRG

			.DebugFlags = 0u,

			.Sky = SkyConverted,

			.WindDirection = Wind.Direction,
			.WindSpeed     = Wind.Speed,
			.WindGusts     = Wind.Gusts,
			.Time          = Time,
			.WindSwell     = Wind.Swell,
			.WaterNoiseTexture = Device->Resources->Slot(WaterNoiseId),
		};
	}

	GPUScene* GPUScene::CreateGPUScene(SPtr<DeviceVulkan> Device)
	{
		GPUScene* Scene = new GPUScene();
		Scene->Device = Device;

		CreateGPUSceneBuffers(Device, sizeof(GPUSceneCompact), "GPUScene.Scene", Scene->SceneBuffer);
		CreateGPUSceneBuffers(Device, GPUScene::MaxGPULights * sizeof(GPULightCompact), "GPUScene.Lights", Scene->LightsBuffer);
		Scene->MeshCapacity = GPUScene::InitialMeshCapacity;
		CreateGPUSceneBuffers(Device, u64(Scene->MeshCapacity) * sizeof(GPUSceneMeshCompact), "GPUScene.Meshes", Scene->MeshesBuffer);
		CreateGPUSceneBuffers(Device, u64(Scene->MeshCapacity) * sizeof(GPUMatrix3x4), "GPUScene.PreviousTransforms", Scene->PreviousTransformsBuffer);
		CreateGPUSceneBuffers(Device, GPUScene::MaxWaters * sizeof(GPUWaterCompact), "GPUScene.Waters", Scene->WatersBuffer);
		CreateGPUSceneBuffers(Device, GPUScene::MaxVisibleDecals * sizeof(GPUDecalCompact), "GPUScene.Decals", Scene->DecalsBuffers);
		CreateGPUSceneBuffers(Device, GPUScene::MaxFogVolumes * sizeof(GPUFogVolumeCompact), "GPUScene.FogVolumes", Scene->FogVolumesBuffer);
		CreateGPUSceneBuffers(Device, GPUScene::MaxFogVolumes * sizeof(u32), "GPUScene.FogLights", Scene->FogLightsBuffer);
		CreateGPUSceneBuffers(Device, GPUScene::MaxSkinMatrices * sizeof(Matrix), "GPUScene.SkinMatrices", Scene->SkinMatricesBuffer);
		CreateGPUSceneBuffers(Device, GPUScene::MaxMorphWeights * sizeof(float), "GPUScene.MorphWeights", Scene->MorphWeightsBuffer);
		CreateGPUSceneBuffers(Device, GPUScene::MaxFoliageVolumes * sizeof(GPUFoliageVolumeCompact), "GPUScene.FoliageVolumes", Scene->FoliageVolumesBuffer);
		CreateGPUSceneBuffers(Device, GPUScene::MaxFoliagePrototypes * sizeof(GPUFoliagePrototypeCompact), "GPUScene.FoliagePrototypes", Scene->FoliagePrototypesBuffer);
		AddProfilingMemory(MemoryCounter_SceneAnimationDeform, Scene->SkinMatricesBuffer->GetSize());
		AddProfilingMemory(MemoryCounter_SceneAnimationDeform, Scene->MorphWeightsBuffer->GetSize());

		// scene descriptor set (set 1)
		{
			Scene->SceneSetLayout = CreateSceneSetLayout(Device.get());
			Scene->SceneSet = Device->CreateDescriptorSetUnbounded(Scene->SceneSetLayout, 0);

			Device->UpdateDescriptorSet(Scene->SceneSet, 0, 0, Scene->SceneBuffer);
			Device->UpdateDescriptorSet(Scene->SceneSet, 1, 0, Scene->LightsBuffer);
			Device->UpdateDescriptorSet(Scene->SceneSet, 2, 0, Scene->MeshesBuffer);
			Device->UpdateDescriptorSet(Scene->SceneSet, 3, 0, Device->Resources->GetMaterialsBuffer());
			Device->UpdateDescriptorSet(Scene->SceneSet, 4, 0, Device->Streaming->GetFeedbackBuffer());
			Device->UpdateDescriptorSet(Scene->SceneSet, 5, 0, Scene->PreviousTransformsBuffer);
			Device->UpdateDescriptorSet(Scene->SceneSet, 6, 0, Scene->WatersBuffer);
		}

		// populate LTC look up tables
		{
			TextureDesc2 LTCDesc;
			LTCDesc.Width = 64;
			LTCDesc.Height = 64;
			LTCDesc.Format = TextureFormat::RGBA32F;

			Scene->LTC_1 = Device->CreateTexture(LTCDesc);
			Scene->LTC_2 = Device->CreateTexture(LTCDesc);

			Device->UploadTextureMipData(Scene->LTC_1, 0, 0, LTC::LTC_1);
			Device->UploadTextureMipData(Scene->LTC_2, 0, 0, LTC::LTC_2);
		}

		// populate split-sum environment BRDF look up table
		{
			TextureDesc2 BRDFDesc;
			BRDFDesc.Width = BRDFLUT::BRDF_LUT_SIZE;
			BRDFDesc.Height = BRDFLUT::BRDF_LUT_SIZE;
			BRDFDesc.Format = TextureFormat::RG16F;

			Scene->BRDF_LUT = Device->CreateTexture(BRDFDesc);
			Device->UploadTextureMipData(Scene->BRDF_LUT, 0, 0, BRDFLUT::BRDF_LUT_RG16F);
		}
		
		// glint noise, see Glints.hlsli
		{
			constexpr u32 GlintNoiseSize = 512; // GLINT_NOISE_MAP_SIZE
			const std::vector<float> Noise = CreateGlintNoiseMap(GlintNoiseSize);

			TextureDesc2 NoiseDesc;
			NoiseDesc.Width  = GlintNoiseSize;
			NoiseDesc.Height = GlintNoiseSize;
			NoiseDesc.Format = TextureFormat::RGBA32F;

			Scene->GlintNoise = Device->CreateTexture(NoiseDesc);
			Device->UploadTextureMipData(Scene->GlintNoise, 0, 0, Noise.data());
		}

		Scene->FoamPattern  = CreateFoamPattern(Device.get());
		Scene->FogNoise     = CreateFogNoise(Device.get());
		Scene->WaterNoise   = CreateWaterNoise(Device.get());
		Scene->WaterNoiseId = Device->Resources->AddTexture(Scene->WaterNoise);

		Scene->DebugFontAtlas = ShaderDebugText::CreateFontAtlas(Device);

		Scene->TLAS = CreateSceneTLAS(Device, Scene->MeshCapacity);

		return Scene;
	}

	void GPUScene::DestroyGPUScene(GPUScene* Scene, SPtr<DeviceVulkan> Device)
	{
		// the atlases are the scene's own textures; asset textures belong to their assets
		Scene->ClearLightmapAtlases();

		for (GPUSceneMesh& Mesh : Scene->Meshes)
		{
			DestroySceneMeshDeform(Device, Mesh.Deform);
			delete Mesh.Deform;
			Mesh.Deform = nullptr;
		}

		for (const auto& ParticleEntry : Scene->Particles)
		{
			if (ParticleEntry.DataBuffer)
			{
				Device->DestroyBuffer(ParticleEntry.DataBuffer);
			}
		}

		for (GPUIrradianceVolume& Volume : Scene->IrradianceVolumes)
		{
			Scene->ReleaseIrradianceProbes(Volume, false);
		}

		for (GPUReflectionCapture& Capture : Scene->ReflectionCaptures)
		{
			Scene->ReleaseReflectionRadiance(Capture, false);
		}

		Device->FreeDescriptorSet(Scene->SceneSet);
		vkDestroyDescriptorSetLayout(Device->_Device, Scene->SceneSetLayout, nullptr);

		DestroyGPUSceneBuffers(Device, Scene->SceneBuffer);
		DestroyGPUSceneBuffers(Device, Scene->LightsBuffer);
		DestroyGPUSceneBuffers(Device, Scene->MeshesBuffer);
		DestroyGPUSceneBuffers(Device, Scene->PreviousTransformsBuffer);
		DestroyGPUSceneBuffers(Device, Scene->WatersBuffer);
		DestroyGPUSceneBuffers(Device, Scene->DecalsBuffers);
		DestroyGPUSceneBuffers(Device, Scene->FogVolumesBuffer);
		DestroyGPUSceneBuffers(Device, Scene->FogLightsBuffer);
		RemoveProfilingMemory(MemoryCounter_SceneAnimationDeform, Scene->SkinMatricesBuffer->GetSize());
		RemoveProfilingMemory(MemoryCounter_SceneAnimationDeform, Scene->MorphWeightsBuffer->GetSize());
		DestroyGPUSceneBuffers(Device, Scene->SkinMatricesBuffer);
		DestroyGPUSceneBuffers(Device, Scene->MorphWeightsBuffer);
		DestroyGPUSceneBuffers(Device, Scene->FoliageVolumesBuffer);
		DestroyGPUSceneBuffers(Device, Scene->FoliagePrototypesBuffer);
		if (Scene->FoliageInstancesBuffer)
			DestroyGPUSceneBuffers(Device, Scene->FoliageInstancesBuffer);
		for (Buffer* ClusterBuffer : { Scene->CullViewsBuffer, Scene->ClusterDrawArgsBuffer, Scene->VisibleClustersBuffer, Scene->ClusterBatchesBuffer, Scene->CullInstancesBuffer })
		{
			if (ClusterBuffer)
				DestroyGPUSceneBuffers(Device, ClusterBuffer);
		}
		for (GPUScene::HClusterCountersReadback& Readback : Scene->ClusterReadback)
		{
			if (Readback.Buffer)
			{
				Device->UnmapBuffer(Readback.Buffer);
				Device->DestroyBuffer(Readback.Buffer);
			}
			Readback = {};
		}
		for (u32 i = 0; i < (u32)Scene->FoliageVolumes.Size(); i++)
			if (Scene->FoliageVolumes[i].Heights)
				DestroyGPUSceneBuffers(Device, Scene->FoliageVolumes[i].Heights);

		Device->DestroyTexture(Scene->LTC_1);
		Device->DestroyTexture(Scene->LTC_2);
		Device->DestroyTexture(Scene->BRDF_LUT);
		Device->DestroyTexture(Scene->GlintNoise);
		Device->DestroyTexture(Scene->FoamPattern);
		Device->Resources->RemoveTexture(Scene->WaterNoiseId);
		Device->DestroyTexture(Scene->WaterNoise);
		Device->DestroyTexture(Scene->FogNoise);
		Scene->ReleaseSkyMaps(false);
		for (HGPUBLAS& BLAS : Scene->Ocean.BLAS)
			Device->BLASes->Remove(BLAS);
		if (Scene->Ocean.Vertices)
			Device->DestroyBuffer(Scene->Ocean.Vertices);
		ShaderDebugText::DestroyFontAtlas(Device, Scene->DebugFontAtlas);

		Device->DestroyAccelerationStructure(Scene->TLAS);

		Scene->Device.reset();
		delete Scene;
	}
}
