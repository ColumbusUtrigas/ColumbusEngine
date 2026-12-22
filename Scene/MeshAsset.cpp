#include "MeshAsset.h"
#include "Profiling/Profiling.h"

#include "Core/Asset.h"
#include "Core/Serialisation.h"
#include "System/Log.h"
#include "Common/Model/Model.h"
#include "LightmapUVs.h"

#include <algorithm>
#include <cctype>
#include <cfloat>
#include <cmath>
#include <filesystem>

namespace Columbus
{

	namespace
	{
		static std::string ToLowerCopy(std::string Value)
		{
			std::transform(Value.begin(), Value.end(), Value.begin(), [](unsigned char C) { return (char)tolower(C); });
			return Value;
		}

		static std::string NormalisePathSeparators(std::string Path)
		{
			std::replace(Path.begin(), Path.end(), '\\', '/');
			return Path;
		}

		static std::string MakeMeshSourcePathForAsset(const char* SourcePath)
		{
			if (SourcePath == nullptr)
				return {};

			std::string Result = NormalisePathSeparators(SourcePath);
			AssetSystem& Assets = AssetSystem::Get();

			if (!Assets.SourceDataPath.empty() && Assets.IsPathInSourceFolder(Result))
				return Assets.MakePathRelativeToSourceFolder(Result);

			return Result;
		}

		static std::string ResolveMeshSourcePath(const std::string& SourcePath)
		{
			if (SourcePath.empty())
				return {};

			std::filesystem::path Path(SourcePath);
			if (Path.is_absolute())
				return NormalisePathSeparators(Path.string());

			AssetSystem& Assets = AssetSystem::Get();
			if (!Assets.SourceDataPath.empty())
				return NormalisePathSeparators((std::filesystem::path(Assets.SourceDataPath) / Path).string());

			return NormalisePathSeparators(Path.string());
		}

		static void GenerateFallbackTangents(CPUMeshResource& Mesh)
		{
			Mesh.Tangents.resize(Mesh.Vertices.size());
			for (size_t Index = 0; Index < Mesh.Vertices.size(); Index++)
			{
				Vector3 Normal = Index < Mesh.Normals.size() ? Mesh.Normals[Index] : Vector3(0.0f, 1.0f, 0.0f);
				if (Normal.Length() <= 1e-6f)
					Normal = Vector3(0.0f, 1.0f, 0.0f);

				const Vector3 Helper = fabsf(Normal.Y) > 0.999f ? Vector3(0.0f, 0.0f, 1.0f) : Vector3(0.0f, 1.0f, 0.0f);
				const Vector3 Tangent = Vector3::Cross(Normal, Helper).Normalized();
				Mesh.Tangents[Index] = Vector4(Tangent, 1.0f);
			}
		}

		static void NormaliseMorphTargets(CPUMeshResource& Mesh, size_t MorphCount)
		{
			const size_t VertexCount = Mesh.Vertices.size();
			assert(Mesh.MorphTargets.size() == MorphCount);

			for (MeshMorphTarget& Target : Mesh.MorphTargets)
			{
				const bool bHasPosition = !Target.PositionDeltas.empty();
				const bool bHasNormal = !Target.NormalDeltas.empty();
				const bool bHasTangent = !Target.TangentDeltas.empty();

				assert(bHasPosition || bHasNormal || bHasTangent);
				assert(!bHasPosition || Target.PositionDeltas.size() == VertexCount);
				assert(!bHasNormal || Target.NormalDeltas.size() == VertexCount);
				assert(!bHasTangent || Target.TangentDeltas.size() == VertexCount);

				if (!bHasPosition)
					Target.PositionDeltas.assign(VertexCount, Vector3(0.0f));
				if (!bHasNormal)
					Target.NormalDeltas.assign(VertexCount, Vector3(0.0f));
				if (!bHasTangent)
					Target.TangentDeltas.assign(VertexCount, Vector3(0.0f));
			}
		}

		static void NormaliseMeshResource(CPUMeshResource& Mesh, const MeshImportSettings& Settings, size_t MorphCount)
		{
			if (Mesh.UV1.size() != Mesh.Vertices.size())
				Mesh.UV1.assign(Mesh.Vertices.size(), Vector2(0.0f, 0.0f));

			const bool bHasBoneIndices = !Mesh.BoneIndices.empty();
			const bool bHasBoneWeights = !Mesh.BoneWeights.empty();
			assert(bHasBoneIndices == bHasBoneWeights);
			assert(!bHasBoneIndices || Mesh.BoneIndices.size() == Mesh.Vertices.size());
			assert(!bHasBoneWeights || Mesh.BoneWeights.size() == Mesh.Vertices.size());

			if (Mesh.Normals.size() != Mesh.Vertices.size())
				Mesh.CalculateNormals();

			if (Settings.GenerateTangents)
				Mesh.CalculateTangents();
			else
				GenerateFallbackTangents(Mesh);

			NormaliseMorphTargets(Mesh, MorphCount);
		}

		static void ApplyImportScale(CPUMeshResource& Mesh, float Scale)
		{
			if (fabsf(Scale - 1.0f) <= 1e-6f)
				return;

			for (Vector3& Vertex : Mesh.Vertices)
				Vertex *= Scale;

			for (MeshMorphTarget& Target : Mesh.MorphTargets)
			{
				for (Vector3& Delta : Target.PositionDeltas)
					Delta *= Scale;
			}
		}

		static Box CalculateMeshBounds(const CPUMeshResource& Mesh)
		{
			Vector3 MinVertex(FLT_MAX);
			Vector3 MaxVertex(-FLT_MAX);

			for (const Vector3& Vertex : Mesh.Vertices)
			{
				MinVertex = Vector3::Min(Vertex, MinVertex);
				MaxVertex = Vector3::Max(Vertex, MaxVertex);
			}

			for (const MeshMorphTarget& Target : Mesh.MorphTargets)
			{
				assert(Target.PositionDeltas.size() == Mesh.Vertices.size());

				for (size_t VertexIndex = 0; VertexIndex < Mesh.Vertices.size(); VertexIndex++)
				{
					const Vector3 MorphedVertex = Mesh.Vertices[VertexIndex] + Target.PositionDeltas[VertexIndex];
					MinVertex = Vector3::Min(MorphedVertex, MinVertex);
					MaxVertex = Vector3::Max(MorphedVertex, MaxVertex);
				}
			}

			if (Mesh.Vertices.empty())
				return Box(Vector3(0.0f), Vector3(0.0f));

			return Box(MinVertex, MaxVertex);
		}

		static void PostProcessMeshAsset(Mesh2& Mesh)
		{
			PROFILE_SCOPE("Finish mesh", Loading);
			Mesh.BoundingBox = Box(Vector3(FLT_MAX), Vector3(-FLT_MAX));

			for (MeshPrimitive& Primitive : Mesh.Primitives)
			{
				NormaliseMeshResource(Primitive.CPU, Mesh.ImportSettings, Mesh.Morphs.size());
				Primitive.BoundingBox = CalculateMeshBounds(Primitive.CPU);
				Mesh.BoundingBox.Min = Vector3::Min(Mesh.BoundingBox.Min, Primitive.BoundingBox.Min);
				Mesh.BoundingBox.Max = Vector3::Max(Mesh.BoundingBox.Max, Primitive.BoundingBox.Max);
			}

			if (Mesh.Primitives.empty())
				Mesh.BoundingBox = Box(Vector3(0.0f), Vector3(0.0f));
		}

		static Mesh2* CreateMeshAssetFromModel(const Model& MeshModel, const char* SourcePath)
		{
			Mesh2* Result = new Mesh2();
			Result->SourcePath = MakeMeshSourcePathForAsset(SourcePath);
			Result->DefaultCollisionSettings.Shape.Type = ECollisionShape::TriMesh;

			for (size_t PrimitiveIndex = 0; PrimitiveIndex < MeshModel.GetSubModelsCount(); PrimitiveIndex++)
			{
				const SubModel& SourcePrimitive = MeshModel.GetSubModel((int)PrimitiveIndex);
				MeshPrimitive& Primitive = Result->Primitives.emplace_back();
				Primitive.Name = "Primitive " + std::to_string(PrimitiveIndex);
				CPUMeshResource& CpuMesh = Primitive.CPU;

				CpuMesh.Vertices.reserve(SourcePrimitive.VerticesCount);
				CpuMesh.Normals.reserve(SourcePrimitive.VerticesCount);
				CpuMesh.UV1.reserve(SourcePrimitive.VerticesCount);
				CpuMesh.Indices.reserve(SourcePrimitive.IndicesCount);

				for (u32 VertexIndex = 0; VertexIndex < SourcePrimitive.VerticesCount; VertexIndex++)
				{
					CpuMesh.Vertices.push_back(SourcePrimitive.Positions[VertexIndex]);
					if (SourcePrimitive.Normals)
						CpuMesh.Normals.push_back(SourcePrimitive.Normals[VertexIndex]);
					if (SourcePrimitive.UVs)
						CpuMesh.UV1.push_back(SourcePrimitive.UVs[VertexIndex]);
				}

				for (u32 Index = 0; Index < SourcePrimitive.IndicesCount; Index++)
					CpuMesh.Indices.push_back((u32)SourcePrimitive.Indices[Index]);
			}

			PostProcessMeshAsset(*Result);
			return Result;
		}

		static void ApplyMeshImportSettingsToAsset(Mesh2& Mesh)
		{
			for (MeshPrimitive& Primitive : Mesh.Primitives)
				ApplyImportScale(Primitive.CPU, Mesh.ImportSettings.ImportScale);
		}

		// Build step, not run on load: generation splits vertices, so it must happen once.
		static void BuildLightmapUVs(Mesh2& Mesh)
		{
			if (!Mesh.ImportSettings.GenerateLightmapUVs || IsMeshSkinned(Mesh))
				return;

			if (!GenerateLightmapUVs(Mesh))
				Log::Warning("Mesh %s has no lightmap UVs; it can't be lightmapped", Mesh.SourcePath.c_str());
		}

		static Mesh2* ImportMeshAssetFromSourceInternal(const char* SourcePath)
		{
			Model MeshModel;
			if (!MeshModel.Load(SourcePath))
				return nullptr;

			return CreateMeshAssetFromModel(MeshModel, SourcePath);
		}

		static Mesh2* LoadMeshAssetBinaryInternal(const char* Path)
		{
			PROFILE_SCOPE("Read mesh", Loading);
			PROFILE_TEXT("%s", Path);
			DataStream Stream = DataStream::CreateFromFile(Path, "rb");
			if (!Stream.IsValid())
			{
				Log::Error("Couldn't open mesh asset %s", Path);
				return nullptr;
			}

			return ReadMeshAsset(Path, Stream);
		}
	}

	Mesh2* ReadMeshAsset(const char* Path, DataStream& File)
	{
		PROFILE_SCOPE("Unpack mesh", Loading);
		PROFILE_TEXT("%s", Path);
		Mesh2* Mesh = new Mesh2();
		if (!Reflection_DeserialiseStructBinary(File, *Mesh))
		{
			delete Mesh;
			Log::Error("Couldn't deserialize mesh asset %s", Path);
			return nullptr;
		}

		PostProcessMeshAsset(*Mesh);
		return Mesh;
	}

	Mesh2* LoadMeshAssetFromFile(const char* Path)
	{
		const std::string Extension = ToLowerCopy(std::filesystem::path(Path).extension().string());
		if (Extension == ".cas")
			return LoadMeshAssetBinaryInternal(Path);

		// Raw source loads are not built assets: no lightmap UV generation on every load.
		return ImportMeshAssetFromSourceInternal(Path);
	}

	Mesh2* CreateMeshAssetFromPrimitives(std::span<const CPUMeshResource> MeshPrimitives, std::span<const MeshMorph> Morphs, const char* SourcePath)
	{
		Mesh2* Result = new Mesh2();
		Result->SourcePath = MakeMeshSourcePathForAsset(SourcePath);
		Result->DefaultCollisionSettings.Shape.Type = ECollisionShape::TriMesh;
		Result->Morphs.assign(Morphs.begin(), Morphs.end());
		Result->Primitives.reserve(MeshPrimitives.size());

		for (size_t PrimitiveIndex = 0; PrimitiveIndex < MeshPrimitives.size(); PrimitiveIndex++)
		{
			MeshPrimitive& Primitive = Result->Primitives.emplace_back();
			Primitive.Name = "Primitive " + std::to_string(PrimitiveIndex);
			Primitive.CPU = MeshPrimitives[PrimitiveIndex];
		}

		PostProcessMeshAsset(*Result);
		BuildLightmapUVs(*Result);
		return Result;
	}

	Mesh2* ImportMeshAssetFromSource(const char* SourcePath)
	{
		Mesh2* Result = ImportMeshAssetFromSourceInternal(SourcePath);
		if (Result != nullptr)
			BuildLightmapUVs(*Result);
		return Result;
	}

	Mesh2* RebuildMeshAssetForEditor(const Mesh2& SourceAsset)
	{
		const std::string ResolvedSourcePath = ResolveMeshSourcePath(SourceAsset.SourcePath);
		if (!ResolvedSourcePath.empty() && std::filesystem::exists(ResolvedSourcePath))
		{
			if (Mesh2* ReimportedMesh = ImportMeshAssetFromSourceInternal(ResolvedSourcePath.c_str()))
			{
				ReimportedMesh->ImportSettings = SourceAsset.ImportSettings;
				ReimportedMesh->LightmapScale = SourceAsset.LightmapScale;
				ReimportedMesh->DefaultCollisionSettings = SourceAsset.DefaultCollisionSettings;
				ReimportedMesh->Skeleton = SourceAsset.Skeleton;
				ReimportedMesh->Sockets = SourceAsset.Sockets;
				for (size_t PrimitiveIndex = 0; PrimitiveIndex < ReimportedMesh->Primitives.size(); PrimitiveIndex++)
				{
					if (PrimitiveIndex < SourceAsset.Primitives.size())
					{
						ReimportedMesh->Primitives[PrimitiveIndex].Name = SourceAsset.Primitives[PrimitiveIndex].Name;
						ReimportedMesh->Primitives[PrimitiveIndex].DefaultMaterial = SourceAsset.Primitives[PrimitiveIndex].DefaultMaterial;
					}
				}
				ApplyMeshImportSettingsToAsset(*ReimportedMesh);
				PostProcessMeshAsset(*ReimportedMesh);
				BuildLightmapUVs(*ReimportedMesh);
				return ReimportedMesh;
			}
		}

		Mesh2* Mesh = new Mesh2();
		Mesh->SourcePath = SourceAsset.SourcePath;
		Mesh->Skeleton = SourceAsset.Skeleton;
		Mesh->ImportSettings = SourceAsset.ImportSettings;
		Mesh->LightmapScale = SourceAsset.LightmapScale;
		Mesh->DefaultCollisionSettings = SourceAsset.DefaultCollisionSettings;
		Mesh->Sockets = SourceAsset.Sockets;
		Mesh->Morphs = SourceAsset.Morphs;
		Mesh->Primitives.reserve(SourceAsset.Primitives.size());

		for (const MeshPrimitive& SourcePrimitive : SourceAsset.Primitives)
		{
			MeshPrimitive& Primitive = Mesh->Primitives.emplace_back();
			Primitive.Name = SourcePrimitive.Name;
			Primitive.DefaultMaterial = SourcePrimitive.DefaultMaterial;
			Primitive.CPU = SourcePrimitive.CPU;
		}

		// Without the source file, a disabled setting keeps the existing UV2.
		PostProcessMeshAsset(*Mesh);
		BuildLightmapUVs(*Mesh);
		return Mesh;
	}

	bool CookMeshAsset(Mesh2& Mesh)
	{
		PROFILE_SCOPE("Cook mesh", Loading);
		PostProcessMeshAsset(Mesh);

		bool bCooked = false;
		for (MeshPrimitive& Primitive : Mesh.Primitives)
		{
			if (!Primitive.CPU.Vertices.empty() && !Primitive.CPU.Indices.empty() && !Primitive.Clusters.IsCurrentFor(Primitive.CPU))
			{
				BuildMeshClusters(Primitive, Mesh.ImportSettings);
				bCooked = true;
			}
		}

		return Physics::CookMeshCollision(Mesh) || bCooked;
	}

	bool SaveMeshAssetToFile(const Mesh2& Mesh, const char* Path)
	{
		CookMeshAsset(const_cast<Mesh2&>(Mesh));

		DataStream Stream = DataStream::CreateFromFile(Path, "wb");
		if (!Stream.IsValid())
			return false;

		return Reflection_SerialiseStructBinary(Stream, const_cast<Mesh2&>(Mesh));
	}

}
