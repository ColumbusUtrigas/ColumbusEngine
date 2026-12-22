#include "LightmapUVs.h"
#include "Profiling/Profiling.h"

#include "System/Log.h"
#include "Lib/xatlas/xatlas.h"

#include <algorithm>
#include <cmath>
#include <memory>

namespace Columbus
{

	namespace
	{
		struct XAtlasDeleter
		{
			void operator()(xatlas::Atlas* Atlas) const { xatlas::Destroy(Atlas); }
		};

		bool HasGeometry(const CPUMeshResource& Cpu)
		{
			return !Cpu.Vertices.empty() && !Cpu.Indices.empty();
		}

		// Streams that do not hold one value per source vertex are left as they are;
		// mesh post-processing rebuilds or defaults them.
		template <typename T>
		void RemapStream(std::vector<T>& Stream, const xatlas::Mesh& Output, size_t SourceVertexCount)
		{
			if (Stream.size() != SourceVertexCount)
				return;

			std::vector<T> Remapped(Output.vertexCount);
			for (u32 Vertex = 0; Vertex < Output.vertexCount; Vertex++)
				Remapped[Vertex] = Stream[Output.vertexArray[Vertex].xref];

			Stream.swap(Remapped);
		}
	}

	bool IsMeshSkinned(const Mesh2& Mesh)
	{
		return std::any_of(Mesh.Primitives.begin(), Mesh.Primitives.end(), [](const MeshPrimitive& Primitive)
		{
			return !Primitive.CPU.BoneIndices.empty();
		});
	}

	bool MeshHasLightmapUVs(const Mesh2& Mesh)
	{
		bool AnyGeometry = false;
		for (const MeshPrimitive& Primitive : Mesh.Primitives)
		{
			if (!HasGeometry(Primitive.CPU))
				continue;

			AnyGeometry = true;
			if (Primitive.CPU.UV2.size() != Primitive.CPU.Vertices.size())
				return false;
		}

		return AnyGeometry;
	}

	float CalculateLightmapUVCoverage(const Mesh2& Mesh)
	{
		if (!MeshHasLightmapUVs(Mesh))
			return 0.0f;

		double Area = 0.0;
		for (const MeshPrimitive& Primitive : Mesh.Primitives)
		{
			const CPUMeshResource& Cpu = Primitive.CPU;
			for (size_t Index = 0; Index + 2 < Cpu.Indices.size(); Index += 3)
			{
				const Vector2 A = Cpu.UV2[Cpu.Indices[Index + 0]];
				const Vector2 B = Cpu.UV2[Cpu.Indices[Index + 1]];
				const Vector2 C = Cpu.UV2[Cpu.Indices[Index + 2]];
				Area += 0.5 * std::abs((double)(B.X - A.X) * (C.Y - A.Y) - (double)(C.X - A.X) * (B.Y - A.Y));
			}
		}

		return (float)std::min(Area, 1.0);
	}

	bool GenerateLightmapUVs(Mesh2& Mesh, std::string* OutError)
	{
		PROFILE_SCOPE("Generate lightmap UVs", Loading);
		// built from the UVs too: rebuilt with the runtime resources
		for (MeshPrimitive& Primitive : Mesh.Primitives)
			Primitive.Clusters = {};
		Mesh.Collision = {};
		Mesh.CollisionTriMesh.reset();

		const auto Fail = [OutError](const std::string& Message)
		{
			if (OutError != nullptr)
				*OutError = Message;
			Log::Error("[LightmapUVs] %s", Message.c_str());
			return false;
		};

		if (IsMeshSkinned(Mesh))
			return Fail("Skinned meshes are not lightmapped.");

		std::unique_ptr<xatlas::Atlas, XAtlasDeleter> Atlas(xatlas::Create());

		// Output mesh i corresponds to the i-th primitive that has geometry.
		std::vector<size_t> AddedPrimitives;
		for (size_t PrimitiveIndex = 0; PrimitiveIndex < Mesh.Primitives.size(); PrimitiveIndex++)
		{
			const CPUMeshResource& Cpu = Mesh.Primitives[PrimitiveIndex].CPU;
			if (!HasGeometry(Cpu))
				continue;

			xatlas::MeshDecl Decl;
			Decl.vertexPositionData   = Cpu.Vertices.data();
			Decl.vertexPositionStride = sizeof(Vector3);
			Decl.vertexCount          = (u32)Cpu.Vertices.size();
			Decl.indexData            = Cpu.Indices.data();
			Decl.indexCount           = (u32)Cpu.Indices.size();
			Decl.indexFormat          = xatlas::IndexFormat::UInt32;
			if (Cpu.Normals.size() == Cpu.Vertices.size())
			{
				Decl.vertexNormalData   = Cpu.Normals.data();
				Decl.vertexNormalStride = sizeof(Vector3);
			}

			const xatlas::AddMeshError Error = xatlas::AddMesh(Atlas.get(), Decl, (u32)Mesh.Primitives.size());
			if (Error != xatlas::AddMeshError::Success)
				return Fail(std::string("Primitive ") + std::to_string(PrimitiveIndex) + ": " + xatlas::StringForEnum(Error));

			AddedPrimitives.push_back(PrimitiveIndex);
		}

		if (AddedPrimitives.empty())
			return Fail("Mesh has no geometry.");

		xatlas::ComputeCharts(Atlas.get(), xatlas::ChartOptions{});

		// Charts are packed into one square of Resolution texels with padding for that size.
		// xatlas's texelsPerUnit estimate can spill into a second atlas, overflow the square, or
		// leave most of it empty (tiny meshes), so search for the largest density that fits:
		// Fits is the largest density known to fit, TooBig the smallest known not to. Leaves
		// the atlas packed at Fits; returns 0 when nothing fits.
		const auto PackIntoSquare = [&Atlas](u32 Resolution) -> float
		{
			xatlas::PackOptions Pack;
			Pack.resolution = Resolution;
			Pack.padding    = 1; // plus bilinear: charts are at least 2 texels apart at Resolution
			Pack.bilinear   = true;
			xatlas::PackCharts(Atlas.get(), Pack);

			const auto FitsOneSquare = [&]() { return Atlas->atlasCount == 1 && Atlas->width <= Resolution && Atlas->height <= Resolution; };
			float Fits = 0.0f, TooBig = 0.0f;
			for (int Attempt = 0, Shrinks = 0; Attempt < 16; Attempt++)
			{
				const float Current = Atlas->texelsPerUnit;
				if (FitsOneSquare())
					Fits = std::max(Fits, Current);
				else
					TooBig = TooBig == 0.0f ? Current : std::min(TooBig, Current);

				// Converged, or so many charts that padding alone overflows the square.
				if ((Fits > 0.0f && TooBig > 0.0f && TooBig <= Fits * 1.02f) || (Fits == 0.0f && Shrinks == 6))
					break;

				Shrinks += Fits == 0.0f;
				Pack.texelsPerUnit = TooBig == 0.0f ? Current * 2.0f : Fits == 0.0f ? Current * 0.7f : 0.5f * (Fits + TooBig);
				xatlas::PackCharts(Atlas.get(), Pack);
			}

			if (Fits > 0.0f && (Atlas->texelsPerUnit != Fits || !FitsOneSquare()))
			{
				Pack.texelsPerUnit = Fits;
				xatlas::PackCharts(Atlas.get(), Pack);
			}
			return FitsOneSquare() ? Fits : 0.0f;
		};

		// Meshes with many charts can't keep their padding in a small square; double it until
		// they fit, and store the resolution the layout was built for.
		u32 Resolution = (u32)std::clamp(Mesh.ImportSettings.LightmapUVResolution, 16, 4096);
		while (PackIntoSquare(Resolution) == 0.0f || Atlas->chartCount == 0)
		{
			if (Resolution >= 4096 || Atlas->chartCount == 0)
				return Fail("Could not pack charts into one " + std::to_string(Resolution) + " texel square.");
			Resolution *= 2;
		}
		if ((int)Resolution != Mesh.ImportSettings.LightmapUVResolution)
			Log::Warning("[LightmapUVs] %u charts don't fit %d texels with padding; LightmapUVResolution raised to %u", Atlas->chartCount, Mesh.ImportSettings.LightmapUVResolution, Resolution);

		const float Normaliser = (float)Resolution; // the layout fits the square

		for (size_t OutputIndex = 0; OutputIndex < AddedPrimitives.size(); OutputIndex++)
		{
			const xatlas::Mesh& Output = Atlas->meshes[OutputIndex];
			CPUMeshResource& Cpu = Mesh.Primitives[AddedPrimitives[OutputIndex]].CPU;
			const size_t SourceVertexCount = Cpu.Vertices.size();

			RemapStream(Cpu.Normals, Output, SourceVertexCount);
			RemapStream(Cpu.Tangents, Output, SourceVertexCount);
			RemapStream(Cpu.UV1, Output, SourceVertexCount);
			RemapStream(Cpu.BoneIndices, Output, SourceVertexCount);
			RemapStream(Cpu.BoneWeights, Output, SourceVertexCount);
			for (MeshMorphTarget& Target : Cpu.MorphTargets)
			{
				RemapStream(Target.PositionDeltas, Output, SourceVertexCount);
				RemapStream(Target.NormalDeltas, Output, SourceVertexCount);
				RemapStream(Target.TangentDeltas, Output, SourceVertexCount);
			}
			RemapStream(Cpu.Vertices, Output, SourceVertexCount);

			// Vertices of faces xatlas ignored (degenerate) have no chart and get UV2 = 0.
			Cpu.UV2.resize(Output.vertexCount);
			for (u32 Vertex = 0; Vertex < Output.vertexCount; Vertex++)
			{
				const xatlas::Vertex& Source = Output.vertexArray[Vertex];
				Cpu.UV2[Vertex] = Source.chartIndex >= 0 ? Vector2(Source.uv[0] / Normaliser, Source.uv[1] / Normaliser) : Vector2(0.0f, 0.0f);
			}

			Cpu.Indices.assign(Output.indexArray, Output.indexArray + Output.indexCount);
		}

		Mesh.ImportSettings.LightmapUVResolution = (int)Resolution;
		Log::Message("[LightmapUVs] %u charts in %u texels (%.0f%% used), atlas %ux%u, %.3f texels per unit", Atlas->chartCount, Resolution, Atlas->utilization[0] * 100.0f, Atlas->width, Atlas->height, Atlas->texelsPerUnit);
		return true;
	}

}
