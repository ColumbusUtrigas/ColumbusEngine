#include "Lightmaps.h"
#include "World.h"
#include "Scene/LightmapUVs.h"

#include <algorithm>
#include <climits>
#include <cmath>
#include <unordered_map>

namespace Columbus
{

	namespace
	{
		// Bottom-left skyline packer for one square atlas. Each placed rectangle raises the
		// skyline over its width; new rectangles go where they rest lowest.
		class SkylinePacker
		{
			struct Segment { int X, Y, Width; };

			int Size;
			std::vector<Segment> Skyline;

			// Height a rectangle of Width would rest at when its left edge is at segment Index,
			// or -1 if it overhangs the atlas.
			int RestingHeight(size_t Index, int Width) const
			{
				if (Skyline[Index].X + Width > Size)
					return -1;

				int Height = 0;
				for (int Remaining = Width; Remaining > 0 && Index < Skyline.size(); Index++)
				{
					Height = std::max(Height, Skyline[Index].Y);
					Remaining -= Skyline[Index].Width;
				}
				return Height;
			}

		public:
			explicit SkylinePacker(int InSize) : Size(InSize), Skyline{ { 0, 0, InSize } } {}

			bool Insert(int Width, int Height, int& OutX, int& OutY)
			{
				int BestIndex = -1, BestY = INT_MAX, BestX = INT_MAX;
				for (size_t Index = 0; Index < Skyline.size(); Index++)
				{
					const int Y = RestingHeight(Index, Width);
					if (Y < 0 || Y + Height > Size)
						continue;

					if (Y < BestY || (Y == BestY && Skyline[Index].X < BestX))
					{
						BestIndex = (int)Index;
						BestY = Y;
						BestX = Skyline[Index].X;
					}
				}

				if (BestIndex < 0)
					return false;

				OutX = BestX;
				OutY = BestY;

				// Replace the covered span with the new top edge, trimming the last covered segment.
				const int Right = BestX + Width;
				size_t End = BestIndex;
				while (End < Skyline.size() && Skyline[End].X + Skyline[End].Width <= Right)
					End++;
				if (End < Skyline.size() && Skyline[End].X < Right)
				{
					Skyline[End].Width -= Right - Skyline[End].X;
					Skyline[End].X = Right;
				}
				Skyline.erase(Skyline.begin() + BestIndex, Skyline.begin() + End);
				Skyline.insert(Skyline.begin() + BestIndex, Segment{ BestX, BestY + Height, Width });

				for (size_t Index = 0; Index + 1 < Skyline.size();)
				{
					if (Skyline[Index].Y == Skyline[Index + 1].Y)
					{
						Skyline[Index].Width += Skyline[Index + 1].Width;
						Skyline.erase(Skyline.begin() + Index + 1);
					}
					else Index++;
				}
				return true;
			}
		};

		float CalculateSurfaceArea(const Mesh2& Mesh, const Matrix& Transform)
		{
			double Area = 0.0;
			for (const MeshPrimitive& Primitive : Mesh.Primitives)
			{
				const CPUMeshResource& Cpu = Primitive.CPU;
				std::vector<Vector3> World(Cpu.Vertices.size());
				for (size_t Vertex = 0; Vertex < Cpu.Vertices.size(); Vertex++)
					World[Vertex] = (Transform * Vector4(Cpu.Vertices[Vertex], 1.0f)).XYZ();

				for (size_t Index = 0; Index + 2 < Cpu.Indices.size(); Index += 3)
				{
					const Vector3 A = World[Cpu.Indices[Index + 0]];
					const Vector3 B = World[Cpu.Indices[Index + 1]];
					const Vector3 C = World[Cpu.Indices[Index + 2]];
					Area += 0.5 * Vector3::Cross(B - A, C - A).Length();
				}
			}
			return (float)Area;
		}

		std::string DescribeInstance(const AMeshInstance& Instance)
		{
			return "'" + Instance.Name + "' (" + Instance.Mesh.Path + ")";
		}
	}

	int ClampLightmapAtlasSize(int AtlasSize)
	{
		return std::clamp(AtlasSize, 64, MaxLightmapAtlasSize) & ~3;
	}

	HLightmapLayout BuildLightmapLayout(EngineWorld& World, const HLightmapSettings& Settings)
	{
		HLightmapLayout Layout;
		Layout.AtlasSize = ClampLightmapAtlasSize(Settings.AtlasSize);
		const int Padding = std::clamp(Settings.Padding, 0, 64);

		std::unordered_map<const Mesh2*, float> CoverageCache;

		for (AThing* Thing : World.AllThings)
		{
			AMeshInstance* Instance = Reflection::Cast<AMeshInstance>(Thing);
			if (Instance == nullptr || !Instance->Lightmapped)
				continue;

			const Mesh2* Mesh = Instance->Mesh.Get();
			if (Mesh == nullptr)
			{
				Layout.Warnings.push_back(DescribeInstance(*Instance) + ": mesh not loaded");
				continue;
			}
			if (IsMeshSkinned(*Mesh))
			{
				Layout.Warnings.push_back(DescribeInstance(*Instance) + ": skinned meshes can't be lightmapped");
				continue;
			}

			auto Cached = CoverageCache.find(Mesh);
			if (Cached == CoverageCache.end())
				Cached = CoverageCache.emplace(Mesh, CalculateLightmapUVCoverage(*Mesh)).first;
			const float Coverage = Cached->second;
			if (Coverage <= 0.0f)
			{
				Layout.Warnings.push_back(DescribeInstance(*Instance) + ": mesh has no lightmap UVs; generate them in the mesh editor or with --cli generate-lightmap-uvs");
				continue;
			}

			const float Area = CalculateSurfaceArea(*Mesh, Instance->GetWorldTransform().GetMatrix());
			const float Density = Settings.TexelsPerMetre * Mesh->LightmapScale * Instance->LightmapScale;
			if (!(Area > 0.0f) || !(Density > 0.0f))
			{
				Layout.Warnings.push_back(DescribeInstance(*Instance) + ": zero surface area or texel density");
				continue;
			}

			// The UV2 square of side S puts S^2 * Coverage texels on the surface.
			const float Ideal = std::sqrt(Area / Coverage) * Density;
			const int MinSize = std::clamp(Mesh->ImportSettings.LightmapUVResolution, 16, Layout.AtlasSize);
			int Size = std::clamp((int)std::ceil(Ideal), MinSize, Layout.AtlasSize);
			Size = std::min((Size + 3) & ~3, Layout.AtlasSize); // whole 4x4 blocks, for compression

			HLightmapInstanceLayout& Entry = Layout.Instances.emplace_back();
			Entry.ThingGuid      = (u64)Instance->Guid;
			Entry.Instance       = Instance;
			Entry.MeshInstance   = Instance->GetMeshInstanceHandle();
			Entry.Size           = Size;
			Entry.SurfaceArea    = Area;
			Entry.TexelsPerMetre = Size * std::sqrt(Coverage / Area);
		}

		// Largest first; guid order keeps the layout stable between runs.
		std::sort(Layout.Instances.begin(), Layout.Instances.end(), [](const HLightmapInstanceLayout& A, const HLightmapInstanceLayout& B)
		{
			return A.Size != B.Size ? A.Size > B.Size : A.ThingGuid < B.ThingGuid;
		});

		// Squares are packed with Padding on their right and top; the atlas is extended by the
		// same amount so a square may still touch the far edges.
		std::vector<SkylinePacker> Atlases;
		std::vector<double> UsedTexels;
		const float InvAtlasSize = 1.0f / Layout.AtlasSize;
		for (HLightmapInstanceLayout& Entry : Layout.Instances)
		{
			const int Footprint = Entry.Size + Padding;
			bool Placed = false;
			for (size_t Atlas = 0; Atlas < Atlases.size() && !Placed; Atlas++)
			{
				if (Atlases[Atlas].Insert(Footprint, Footprint, Entry.X, Entry.Y))
				{
					Entry.Atlas = (int)Atlas;
					Placed = true;
				}
			}
			if (!Placed)
			{
				Atlases.emplace_back(Layout.AtlasSize + Padding);
				UsedTexels.push_back(0.0);
				Placed = Atlases.back().Insert(Footprint, Footprint, Entry.X, Entry.Y);
				assert(Placed);
				Entry.Atlas = (int)Atlases.size() - 1;
			}

			UsedTexels[Entry.Atlas] += (double)Entry.Size * Entry.Size;
			Entry.ScaleOffset = Vector4(Entry.Size * InvAtlasSize, Entry.Size * InvAtlasSize, Entry.X * InvAtlasSize, Entry.Y * InvAtlasSize);
		}

		for (double Used : UsedTexels)
			Layout.AtlasOccupancy.push_back((float)(Used / ((double)Layout.AtlasSize * Layout.AtlasSize)));

		return Layout;
	}

	void ApplyLightmapLayout(EngineWorld& World, const HLightmapLayout& Layout)
	{
		// Baked atlases belong to the layout they were baked with.
		World.SceneGPU->ClearLightmapAtlases();

		for (AThing* Thing : World.AllThings)
		{
			if (AMeshInstance* Instance = Reflection::Cast<AMeshInstance>(Thing))
				Instance->SetLightmapPlacement(-1, 0, Vector4(0.0f));
		}

		for (const HLightmapInstanceLayout& Entry : Layout.Instances)
		{
			if (Entry.Instance != nullptr)
				Entry.Instance->SetLightmapPlacement(Entry.Atlas, Layout.AtlasSize, Entry.ScaleOffset);
		}

		World.LightingBake.SetLayout(Layout);
	}

}

using namespace Columbus;

CREFLECT_STRUCT_BEGIN(HLightmapSettings, "")
	CREFLECT_STRUCT_FIELD(float, TexelsPerMetre, "")
	CREFLECT_STRUCT_FIELD(int, AtlasSize, "")
	CREFLECT_STRUCT_FIELD(int, Padding, "")
	CREFLECT_STRUCT_FIELD(int, SamplesPerTexel, "")
	CREFLECT_STRUCT_FIELD(int, Bounces, "")
	CREFLECT_STRUCT_FIELD(float, IndirectClamp, "")
	CREFLECT_STRUCT_FIELD(bool, Denoise, "")
CREFLECT_STRUCT_END()
