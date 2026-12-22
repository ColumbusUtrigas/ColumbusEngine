#include "Mesh.h"
#include "Profiling/Profiling.h"
#include <Lib/meshoptimizer/meshoptimizer.h>

#include <algorithm>
#include <bit>
#include <cfloat>
#include <cmath>
#include <cstring>

namespace Columbus
{
	void CPUMeshResource::CalculateNormals()
	{
		Normals.assign(Vertices.size(), Vector3(0.0f));

		for (u32 i = 0; i + 2 < (u32)Indices.size(); i += 3)
		{
			const u32 i1 = Indices[i + 0];
			const u32 i2 = Indices[i + 1];
			const u32 i3 = Indices[i + 2];

			if (i1 >= Vertices.size() || i2 >= Vertices.size() || i3 >= Vertices.size())
				continue;

			const Vector3 Edge1 = Vertices[i2] - Vertices[i1];
			const Vector3 Edge2 = Vertices[i3] - Vertices[i1];
			const Vector3 FaceNormal = Vector3::Cross(Edge1, Edge2);

			Normals[i1] += FaceNormal;
			Normals[i2] += FaceNormal;
			Normals[i3] += FaceNormal;
		}

		for (Vector3& Normal : Normals)
		{
			if (Normal.Length() > 1e-6f)
				Normal = Normal.Normalized();
			else
				Normal = Vector3(0.0f, 1.0f, 0.0f);
		}
	}

	void CPUMeshResource::CalculateTangents()
	{
		Tangents.resize(Vertices.size());

		std::vector<Vector3> tan1(Vertices.size(), Vector3(0, 0, 0));
		std::vector<Vector3> tan2(Vertices.size(), Vector3(0, 0, 0));

		// Iterate over triangles to accumulate weighted tangents

		if (!UV1.empty())
		{
			for (u32 i = 0; i < (u32)Indices.size(); i += 3)
			{
				u32 i1 = Indices[i];
				u32 i2 = Indices[i + 1];
				u32 i3 = Indices[i + 2];

				Vector3 v1 = Vertices[i1];
				Vector3 v2 = Vertices[i2];
				Vector3 v3 = Vertices[i3];

				Vector2 w1 = UV1[i1];
				Vector2 w2 = UV1[i2];
				Vector2 w3 = UV1[i3];

				float x1 = v2.X - v1.X;
				float x2 = v3.X - v1.X;
				float y1 = v2.Y - v1.Y;
				float y2 = v3.Y - v1.Y;
				float z1 = v2.Z - v1.Z;
				float z2 = v3.Z - v1.Z;

				float s1 = w2.X - w1.X;
				float s2 = w3.X - w1.X;
				float t1 = w2.Y - w1.Y;
				float t2 = w3.Y - w1.Y;

				float det = s1 * t2 - s2 * t1;

				if (fabsf(det) > 1e-6f)
				{
					float r = 1.0f / det;

					// S-Direction (Tangent)
					Vector3 sdir((t2 * x1 - t1 * x2) * r, (t2 * y1 - t1 * y2) * r, (t2 * z1 - t1 * z2) * r);
					// T-Direction (Bitangent/Binormal)
					Vector3 tdir((s1 * x2 - s2 * x1) * r, (s1 * y2 - s2 * y1) * r, (s1 * z2 - s2 * z1) * r);

					// ACCUMULATE: Add to existing values for shared vertices
					tan1[i1] += sdir;
					tan1[i2] += sdir;
					tan1[i3] += sdir;

					tan2[i1] += tdir;
					tan2[i2] += tdir;
					tan2[i3] += tdir;
				}
			}
		}

		// Iterate over vertices to Orthogonalize and Calculate Handedness
		for (u32 a = 0; a < (u32)Vertices.size(); a++)
		{
			Vector3 n = Normals[a];
			Vector3 t = tan1[a];

			if (t.Length() < 1e-5f)
			{
				// We need a vector perpendicular to Normal.
				// If Normal is roughly pointing up Y, use Z as the helper. 
				// Otherwise use Y.
				Vector3 helper = (fabsf(n.Y) > 0.999f) ? Vector3(0, 0, 1) : Vector3(0, 1, 0);

				// Generate a valid Tangent
				t = Vector3::Cross(n, helper).Normalized();
				float w = 1.0f;
				Tangents[a] = Vector4(t, w);
			}
			else
			{
				// Gram-Schmidt Orthogonalize
				Vector3 xyz = (t - n * Vector3::Dot(n, t)).Normalized();

				// Calculate Handedness
				float w = (Vector3::Dot(Vector3::Cross(n, t), tan2[a]) < 0.0f) ? -1.0f : 1.0f;
				Tangents[a] = Vector4(xyz, w);
			}
		}
	}

}

// ---- Vertex encoding ----------------------------------------------------------------------
// Mirrored in Shaders/MeshClusters.hlsli; the format is described in Mesh.h.

namespace Columbus
{
	static u32 PackSnorm16x2(float X, float Y)
	{
		auto Pack = [](float V) { return u32(u16(i16(std::lround(std::clamp(V, -1.0f, 1.0f) * 32767.0f)))); };
		return Pack(X) | (Pack(Y) << 16);
	}

	u32 EncodeMeshNormal(const Vector3& Normal)
	{
		const float L1 = fabsf(Normal.X) + fabsf(Normal.Y) + fabsf(Normal.Z);
		if (!(L1 > 1e-12f) || !std::isfinite(L1))
			return EncodeMeshNormal(Vector3(0, 1, 0));

		float X = Normal.X / L1;
		float Y = Normal.Y / L1;
		if (Normal.Z < 0.0f)
		{
			const float FoldedX = (1.0f - fabsf(Y)) * (X >= 0.0f ? 1.0f : -1.0f);
			const float FoldedY = (1.0f - fabsf(X)) * (Y >= 0.0f ? 1.0f : -1.0f);
			X = FoldedX;
			Y = FoldedY;
		}
		return PackSnorm16x2(X, Y);
	}

	// The tangent basis comes from the packed normal, and its hemisphere from integers, so the CPU
	// and the GPU always agree on it
	Vector3 DecodeMeshNormal(u32 Packed, Vector3& BasisX, Vector3& BasisY)
	{
		int X = i16(Packed & 0xFFFF);
		int Y = i16(Packed >> 16);
		const int Z = 32767 - abs(X) - abs(Y);
		if (Z < 0)
		{
			const int FoldedX = (32767 - abs(Y)) * (X >= 0 ? 1 : -1);
			const int FoldedY = (32767 - abs(X)) * (Y >= 0 ? 1 : -1);
			X = FoldedX;
			Y = FoldedY;
		}
		const Vector3 N = Vector3((float)X, (float)Y, (float)Z).Normalized();

		// Duff et al. 2017, Building an Orthonormal Basis, Revisited
		const float S = Z >= 0 ? 1.0f : -1.0f;
		const float A = -1.0f / (S + N.Z);
		const float B = N.X * N.Y * A;
		BasisX = Vector3(1.0f + S * N.X * N.X * A, S * B, -S * N.X);
		BasisY = Vector3(B, S + N.Y * N.Y * A, -N.Y);
		return N;
	}

	static constexpr float MeshTangentSteps = 32768.0f;
	static constexpr float TwoPi = 6.28318530718f;

	u32 EncodeMeshTangent(u32 PackedNormal, const Vector4& Tangent)
	{
		Vector3 X, Y;
		DecodeMeshNormal(PackedNormal, X, Y);
		const Vector3 T(Tangent.X, Tangent.Y, Tangent.Z);
		const float Angle = atan2f(Vector3::Dot(T, Y), Vector3::Dot(T, X)); // 0 for no tangent
		const u32   Steps = std::isfinite(Angle) ? u32(std::lround(Angle / TwoPi * MeshTangentSteps)) & 0x7FFF : 0;
		return (Steps << 1) | (Tangent.W < 0.0f ? 1u : 0u);
	}

	Vector4 DecodeMeshTangent(u32 PackedNormal, u32 PackedTangent)
	{
		Vector3 X, Y;
		DecodeMeshNormal(PackedNormal, X, Y);
		const float Angle = float((PackedTangent >> 1) & 0x7FFF) * (TwoPi / MeshTangentSteps);
		return Vector4(X * cosf(Angle) + Y * sinf(Angle), (PackedTangent & 1) != 0 ? -1.0f : 1.0f);
	}
}

// ---- LODs and clusters --------------------------------------------------------------------

namespace Columbus
{
	bool MeshClusterData::IsCurrentFor(const CPUMeshResource& Mesh) const
	{
		if (Mesh.IsDeformable())
		{
			size_t Vertices = 0;
			for (const MeshLODData& LOD : LODs)
				Vertices += LOD.VertexCount;
			if (SourceVertices.size() != Vertices)
				return false; // built when only LOD 0 deformed
		}
		return BuildVersion == MeshClusterBuildVersion
			&& SourceVertexCount == (u32)Mesh.Vertices.size()
			&& SourceIndexCount == (u32)Mesh.Indices.size()
			&& !LODs.empty();
	}

	std::vector<u32> MeshClusterData::MakeTriangleList(u32 LOD) const
	{
		const MeshLODData& Data = LODs[LOD];
		const MeshCluster* Clusters  = Data.GetClusters();
		const u8*          Triangles = Data.GetTriangles();

		std::vector<u32> Result;
		Result.reserve(size_t(Data.TriangleCount) * 3);
		for (u32 c = 0; c < Data.ClusterCount; c++)
		{
			const u32 First = Clusters[c].TriangleOffset * 3;
			for (u32 i = 0; i < Clusters[c].GetTriangleCount() * 3; i++)
				Result.push_back(Clusters[c].VertexOffset + Triangles[First + i]);
		}
		return Result;
	}

	namespace
	{
		// A LOD's clusters before encoding: vertices are source vertices
		struct HBuiltLOD
		{
			float Error = 0;
			std::vector<MeshCluster> Clusters;
			std::vector<u32> Vertices;
			std::vector<u8>  Triangles;
		};

		// Appends a stream to a LOD block, 16-byte aligned; returns its byte offset
		u32 AddStream(std::vector<u32>& Block, const void* Data, size_t Size)
		{
			const size_t Offset = Block.size() * 4;
			Block.resize((Offset + ((Size + 15) & ~size_t(15))) / 4, 0);
			if (Size > 0)
				memcpy(reinterpret_cast<u8*>(Block.data()) + Offset, Data, Size);
			return (u32)Offset;
		}

		Vector2 FiniteUV(const std::vector<Vector2>& UVs, u32 Vertex)
		{
			const Vector2 UV = UVs[Vertex];
			return std::isfinite(UV.X) && std::isfinite(UV.Y) ? UV : Vector2(0.0f, 0.0f);
		}

		// The cluster's UV1 grid. Minimum and step are such that round UVs stay exact, and
		// neighbours with the same step share the grid.
		void FitClusterUVs(MeshCluster& Cluster, const std::vector<u32>& Vertices, const std::vector<Vector2>& UVs)
		{
			Vector2 Min(FLT_MAX, FLT_MAX), Max(-FLT_MAX, -FLT_MAX);
			for (u32 i = 0; i < Cluster.GetVertexCount(); i++)
			{
				const Vector2 UV = FiniteUV(UVs, Vertices[Cluster.VertexOffset + i]);
				Min = Vector2(std::min(Min.X, UV.X), std::min(Min.Y, UV.Y));
				Max = Vector2(std::max(Max.X, UV.X), std::max(Max.Y, UV.Y));
			}

			const float Range = std::max(Max.X - Min.X, Max.Y - Min.Y);
			float Step = 1.0f / float(1 << 20);
			while (Range > Step * 65534.0f) // one step spare: the minimum is rounded down
				Step *= 2.0f;
			Cluster.UVMin[0] = floorf(Min.X / Step) * Step;
			Cluster.UVMin[1] = floorf(Min.Y / Step) * Step;
			Cluster.UVStep   = Step;
		}
	}

	// Each LOD is simplified from the previous one, so errors add up. Simplification uses the
	// normals and UVs too, so shading and texturing hold; its seams are found by position.
	void BuildMeshClusters(MeshPrimitive& Primitive, const MeshImportSettings& Settings)
	{
		PROFILE_SCOPE("Build clusters and LODs", Loading);
		const CPUMeshResource& Mesh = Primitive.CPU;
		MeshClusterData& Out = Primitive.Clusters;
		Out = {};
		Out.BuildVersion      = MeshClusterBuildVersion;
		Out.SourceVertexCount = (u32)Mesh.Vertices.size();
		Out.SourceIndexCount  = (u32)Mesh.Indices.size();

		const size_t VertexCount = Mesh.Vertices.size();
		if (VertexCount == 0 || Mesh.Indices.size() < 3)
			return;
		COLUMBUS_ASSERT(Mesh.Normals.size() == VertexCount && Mesh.Tangents.size() == VertexCount && Mesh.UV1.size() == VertexCount);

		constexpr size_t PositionStride = sizeof(Vector3);
		const bool bUV2 = Mesh.UV2.size() == VertexCount;

		// ---- position grid

		Vector3 Min(FLT_MAX), Max(-FLT_MAX);
		for (const Vector3& Vertex : Mesh.Vertices)
		{
			Min = Vector3::Min(Min, Vertex);
			Max = Vector3::Max(Max, Vertex);
		}
		auto FitAxis = [&Out](float AxisMin, float AxisMax, float& Centre, float& Step)
		{
			Step = 1.0f / float(1 << 20); // never 0: decoding must stay invertible for the BLAS build
			while ((AxisMax - AxisMin) * 0.5f > Step * 32766.0f) // one step spare: the centre is rounded
				Step *= 2.0f;
			Centre = std::round((AxisMin + AxisMax) * 0.5f / Step) * Step;
			if (!(Step <= MeshMaxPositionStep))
				Out.Flags |= MeshFlagFloatPositions;
		};
		FitAxis(Min.X, Max.X, Out.PositionCentre.X, Out.PositionStep.X);
		FitAxis(Min.Y, Max.Y, Out.PositionCentre.Y, Out.PositionStep.Y);
		FitAxis(Min.Z, Max.Z, Out.PositionCentre.Z, Out.PositionStep.Z);

		std::vector<i16>     Quantised;
		std::vector<Vector3> Decoded = Mesh.Vertices; // what the GPU sees: cluster bounds hold for it
		if ((Out.Flags & MeshFlagFloatPositions) == 0)
		{
			Quantised.resize(VertexCount * 3);
			for (size_t i = 0; i < VertexCount; i++)
			{
				const Vector3 P = Mesh.Vertices[i] - Out.PositionCentre;
				const float Steps[3] = { P.X / Out.PositionStep.X, P.Y / Out.PositionStep.Y, P.Z / Out.PositionStep.Z };
				for (int a = 0; a < 3; a++)
					Quantised[i * 3 + a] = i16(std::lround(std::clamp(Steps[a], -32767.0f, 32767.0f)));
				Decoded[i] = Out.PositionCentre + Vector3((float)Quantised[i * 3], (float)Quantised[i * 3 + 1], (float)Quantised[i * 3 + 2]) * Out.PositionStep;
			}
		}

		// ---- simplify and cluster

		const float* Positions = &Mesh.Vertices[0].X;

		// Normals weigh less than UVs: a normal off by a bit shades almost the same
		// (nx ny nz, u v). Deformable meshes add what moves the vertex, so that vertices moving
		// differently aren't merged: a blend of its bones' arbitrary directions, and how far
		// morphs take it.
		const bool   bDeformable    = Mesh.IsDeformable();
		const size_t AttributeCount = bDeformable ? 9 : 5;
		const float  AttributeWeights[9] = { 0.5f, 0.5f, 0.5f, 1.0f, 1.0f, 0.5f, 0.5f, 0.5f, 1.0f };
		std::vector<float> Attributes(VertexCount * AttributeCount, 0.0f);
		for (size_t i = 0; i < VertexCount; i++)
		{
			float* A = &Attributes[i * AttributeCount];
			A[0] = Mesh.Normals[i].X; A[1] = Mesh.Normals[i].Y; A[2] = Mesh.Normals[i].Z;
			A[3] = Mesh.UV1[i].X;     A[4] = Mesh.UV1[i].Y;
		}
		if (bDeformable)
		{
			const float InvExtent = 1.0f / std::max({ Max.X - Min.X, Max.Y - Min.Y, Max.Z - Min.Z, 1e-6f });
			for (size_t i = 0; i < VertexCount; i++)
			{
				float* A = &Attributes[i * AttributeCount];
				if (Mesh.BoneIndices.size() == VertexCount && Mesh.BoneWeights.size() == VertexCount)
				{
					const i32   Bones[4]   = { Mesh.BoneIndices[i].X, Mesh.BoneIndices[i].Y, Mesh.BoneIndices[i].Z, Mesh.BoneIndices[i].W };
					const float Weights[4] = { Mesh.BoneWeights[i].X, Mesh.BoneWeights[i].Y, Mesh.BoneWeights[i].Z, Mesh.BoneWeights[i].W };
					for (int b = 0; b < 4; b++)
					{
						const float Angle = float(u32(Bones[b]) * 2654435761u >> 16) * (6.2831853f / 65536.0f);
						const float Z     = float((u32(Bones[b]) * 40503u) & 0xFFFFu) / 32768.0f - 1.0f;
						const float Ring  = sqrtf(std::max(1.0f - Z * Z, 0.0f));
						A[5] += Weights[b] * Ring * cosf(Angle);
						A[6] += Weights[b] * Ring * sinf(Angle);
						A[7] += Weights[b] * Z;
					}
				}
				for (const MeshMorphTarget& Target : Mesh.MorphTargets)
				{
					if (Target.PositionDeltas.size() == VertexCount)
						A[8] = std::max(A[8], Target.PositionDeltas[i].Length() * InvExtent);
				}
			}
		}

		const float  Scale        = meshopt_simplifyScale(Positions, VertexCount, PositionStride);
		const u32    MaxLODs      = (u32)std::clamp(Settings.MaxLODs, 1, (int)MeshMaxLODs);
		const float  Reduction    = std::clamp(Settings.LODReduction, 0.05f, 0.95f);
		constexpr float MaxStepError = 0.1f; // of the mesh's extent per LOD step, keeps far LODs recognisable

		std::vector<HBuiltLOD> Built;
		std::vector<u32> Current = Mesh.Indices;
		float Error = 0.0f;

		std::vector<meshopt_Meshlet> Meshlets;
		std::vector<u32> MeshletVertices;
		std::vector<u8>  MeshletTriangles;

		for (u32 Level = 0; Level < MaxLODs; Level++)
		{
			if (Level > 0)
			{
				const size_t Target = size_t(double(Current.size()) * Reduction) / 3 * 3;
				if (Target < 3)
					break;

				std::vector<u32> Next(Current.size());
				float StepError = 0.0f;
				const size_t Count = meshopt_simplifyWithAttributes(Next.data(), Current.data(), Current.size(), Positions, VertexCount, PositionStride,
					Attributes.data(), AttributeCount * sizeof(float), AttributeWeights, AttributeCount, nullptr, Target, MaxStepError, 0, &StepError);

				// not worth a level: too little removed
				if (Count < 3 || double(Count) > double(Current.size()) * 0.85)
					break;

				Next.resize(Count);
				Current.swap(Next);
				Error += StepError * Scale;
			}

			const size_t MaxMeshlets = meshopt_buildMeshletsBound(Current.size(), MeshClusterMaxVertices, MeshClusterMaxTriangles);
			Meshlets.resize(MaxMeshlets);
			MeshletVertices.resize(Current.size());
			MeshletTriangles.resize(Current.size());
			const size_t MeshletCount = meshopt_buildMeshlets(Meshlets.data(), MeshletVertices.data(), MeshletTriangles.data(), Current.data(), Current.size(),
				Positions, VertexCount, PositionStride, MeshClusterMaxVertices, MeshClusterMaxTriangles, 0.25f);

			HBuiltLOD& LOD = Built.emplace_back();
			LOD.Error = Error;
			LOD.Clusters.reserve(MeshletCount);
			for (size_t m = 0; m < MeshletCount; m++)
			{
				const meshopt_Meshlet& Meshlet = Meshlets[m];
				u32* Vertices  = &MeshletVertices[Meshlet.vertex_offset];
				u8*  Triangles = &MeshletTriangles[Meshlet.triangle_offset];
				meshopt_optimizeMeshlet(Vertices, Triangles, Meshlet.triangle_count, Meshlet.vertex_count);
				const meshopt_Bounds Bounds = meshopt_computeMeshletBounds(Vertices, Triangles, Meshlet.triangle_count, &Decoded[0].X, VertexCount, PositionStride);

				MeshCluster Cluster{};
				Cluster.VertexOffset   = (u32)LOD.Vertices.size();
				Cluster.TriangleOffset = (u32)(LOD.Triangles.size() / 3);
				Cluster.Counts = Meshlet.vertex_count | (Meshlet.triangle_count << 8);
				Cluster.Cone   = u32(u8(Bounds.cone_axis_s8[0])) | (u32(u8(Bounds.cone_axis_s8[1])) << 8) | (u32(u8(Bounds.cone_axis_s8[2])) << 16) | (u32(u8(Bounds.cone_cutoff_s8)) << 24);
				memcpy(Cluster.Center, Bounds.center, sizeof(Cluster.Center));
				Cluster.Radius = Bounds.radius;

				LOD.Vertices.insert(LOD.Vertices.end(), Vertices, Vertices + Meshlet.vertex_count);
				LOD.Triangles.insert(LOD.Triangles.end(), Triangles, Triangles + Meshlet.triangle_count * 3);
				FitClusterUVs(Cluster, LOD.Vertices, Mesh.UV1);
				if (!(Cluster.UVStep <= MeshMaxUVStep))
					Out.Flags |= MeshFlagFloatUV1;
				LOD.Clusters.push_back(Cluster);
			}
		}

		if (bUV2)
		{
			for (u32 Vertex : Built[0].Vertices)
			{
				const Vector2 UV = Mesh.UV2[Vertex];
				if (!(UV.X >= 0.0f && UV.X <= 1.0f && UV.Y >= 0.0f && UV.Y <= 1.0f))
				{
					Out.Flags |= MeshFlagFloatUV2;
					break;
				}
			}
		}

		// ---- encode the blocks

		for (const HBuiltLOD& LOD : Built)
		{
			const size_t N = LOD.Vertices.size();
			std::vector<u32> PackedPositions, Normals(N), UV1, UV2;
			PackedPositions.reserve(N * 4);
			UV1.reserve(N * 2);

			for (size_t i = 0; i < N; i++)
			{
				const u32 Vertex  = LOD.Vertices[i];
				Normals[i] = EncodeMeshNormal(Mesh.Normals[Vertex]);
				const u32 Tangent = EncodeMeshTangent(Normals[i], Mesh.Tangents[Vertex]);
				if (Out.Flags & MeshFlagFloatPositions)
				{
					const Vector3& P = Mesh.Vertices[Vertex];
					PackedPositions.insert(PackedPositions.end(), { std::bit_cast<u32>(P.X), std::bit_cast<u32>(P.Y), std::bit_cast<u32>(P.Z), Tangent });
				}
				else
				{
					const i16* Q = &Quantised[size_t(Vertex) * 3];
					PackedPositions.push_back(u32(u16(Q[0])) | (u32(u16(Q[1])) << 16));
					PackedPositions.push_back(u32(u16(Q[2])) | (Tangent << 16)); // w: the BLAS build ignores it
				}

				if (bUV2)
				{
					const Vector2 UV = FiniteUV(Mesh.UV2, Vertex);
					if (Out.Flags & MeshFlagFloatUV2)
						UV2.insert(UV2.end(), { std::bit_cast<u32>(UV.X), std::bit_cast<u32>(UV.Y) });
					else
						UV2.push_back(u32(std::lround(UV.X * 65535.0f)) | (u32(std::lround(UV.Y * 65535.0f)) << 16));
				}
			}

			std::vector<u16> TriangleClusters;
			TriangleClusters.reserve(LOD.Triangles.size() / 3);
			for (size_t c = 0; c < LOD.Clusters.size(); c++)
			{
				const MeshCluster& Cluster = LOD.Clusters[c];
				for (u32 i = 0; i < Cluster.GetVertexCount(); i++)
				{
					const Vector2 UV = FiniteUV(Mesh.UV1, LOD.Vertices[Cluster.VertexOffset + i]);
					if (Out.Flags & MeshFlagFloatUV1)
						UV1.insert(UV1.end(), { std::bit_cast<u32>(UV.X), std::bit_cast<u32>(UV.Y) });
					else
					{
						auto Pack = [&Cluster](float V, float Min) { return u32(std::clamp<long>(std::lround((V - Min) / Cluster.UVStep), 0, 65535)); };
						UV1.push_back(Pack(UV.X, Cluster.UVMin[0]) | (Pack(UV.Y, Cluster.UVMin[1]) << 16));
					}
				}
				TriangleClusters.insert(TriangleClusters.end(), Cluster.GetTriangleCount(), u16(c));
			}

			MeshLODData& Data = Out.LODs.emplace_back();
			Data.ClusterCount  = (u32)LOD.Clusters.size();
			Data.VertexCount   = (u32)N;
			Data.TriangleCount = (u32)(LOD.Triangles.size() / 3);
			Data.Error         = LOD.Error;
			AddStream(Data.Block, LOD.Clusters.data(), LOD.Clusters.size() * sizeof(MeshCluster));
			Data.Positions = AddStream(Data.Block, PackedPositions.data(), PackedPositions.size() * 4);
			Data.Normals   = AddStream(Data.Block, Normals.data(), Normals.size() * 4);
			Data.UV1       = AddStream(Data.Block, UV1.data(), UV1.size() * 4);
			if (bUV2)
				Data.UV2   = AddStream(Data.Block, UV2.data(), UV2.size() * 4);
			Data.Triangles        = AddStream(Data.Block, LOD.Triangles.data(), LOD.Triangles.size());
			if (LOD.Clusters.size() <= MeshMaxClusters)
				Data.TriangleClusters = AddStream(Data.Block, TriangleClusters.data(), TriangleClusters.size() * 2);
		}

		if (bDeformable)
		{
			for (const HBuiltLOD& LOD : Built)
				Out.SourceVertices.insert(Out.SourceVertices.end(), LOD.Vertices.begin(), LOD.Vertices.end());
		}
	}

	void PrepareMeshRuntimeData(Mesh2& MeshAsset)
	{
		PROFILE_SCOPE("Prepare mesh", Loading);
		MeshAsset.BoundingBox = Box(Vector3(FLT_MAX), Vector3(-FLT_MAX));
		bool bHasAnyBounds = false;

		for (MeshPrimitive& Primitive : MeshAsset.Primitives)
		{
			CPUMeshResource& CPUMesh = Primitive.CPU;
			GPUMeshResource& GPUMesh = Primitive.GPU;

			if (CPUMesh.Vertices.empty() || CPUMesh.Indices.empty())
				continue;

			if (CPUMesh.UV1.size() != CPUMesh.Vertices.size())
				CPUMesh.UV1.assign(CPUMesh.Vertices.size(), Vector2(0.0f, 0.0f));

			if (CPUMesh.Normals.size() != CPUMesh.Vertices.size())
				CPUMesh.CalculateNormals();

			if (CPUMesh.Tangents.size() != CPUMesh.Vertices.size())
				CPUMesh.CalculateTangents();

			// loaded assets keep theirs; new or changed geometry gets them here, and keeps them when saved
			if (!Primitive.Clusters.IsCurrentFor(CPUMesh))
				BuildMeshClusters(Primitive, MeshAsset.ImportSettings);

			for (const MeshMorphTarget& Target : CPUMesh.MorphTargets)
			{
				Box DeltaBounds; // Include zero for conservative inactive-vertex coverage.
				for (const Vector3& Delta : Target.PositionDeltas)
				{
					DeltaBounds.Min = Vector3::Min(DeltaBounds.Min, Delta);
					DeltaBounds.Max = Vector3::Max(DeltaBounds.Max, Delta);
				}
				GPUMesh.MorphPositionBounds.push_back(DeltaBounds);
			}

			if (CPUMesh.BoneIndices.size() == CPUMesh.Vertices.size() && CPUMesh.BoneWeights.size() == CPUMesh.Vertices.size())
			{
				const Box Empty(Vector3(FLT_MAX), Vector3(-FLT_MAX));
				GPUMesh.BoneBounds.assign(1, Empty);
				auto Include = [&](size_t Index, const Vector3& Vertex)
				{
					if (Index >= GPUMesh.BoneBounds.size())
						GPUMesh.BoneBounds.resize(Index + 1, Empty);
					GPUMesh.BoneBounds[Index].Min = Vector3::Min(GPUMesh.BoneBounds[Index].Min, Vertex);
					GPUMesh.BoneBounds[Index].Max = Vector3::Max(GPUMesh.BoneBounds[Index].Max, Vertex);
				};
				for (size_t VertexIndex = 0; VertexIndex < CPUMesh.Vertices.size(); VertexIndex++)
				{
					const iVector4& Bones   = CPUMesh.BoneIndices[VertexIndex];
					const Vector4&  Weights = CPUMesh.BoneWeights[VertexIndex];
					const Vector3&  Vertex  = CPUMesh.Vertices[VertexIndex];
					bool bMoved = false;
					for (const auto& [Bone, Weight] : { std::pair(Bones.X, Weights.X), std::pair(Bones.Y, Weights.Y), std::pair(Bones.Z, Weights.Z), std::pair(Bones.W, Weights.W) })
					{
						if (Weight > 0.0f && Bone >= 0)
						{
							Include(size_t(Bone) + 1, Vertex);
							bMoved = true;
						}
					}
					if (!bMoved)
						Include(0, Vertex);
				}
			}

			Vector3 MinVertex(FLT_MAX);
			Vector3 MaxVertex(-FLT_MAX);
			for (const Vector3& Vertex : CPUMesh.Vertices)
			{
				MinVertex = Vector3::Min(Vertex, MinVertex);
				MaxVertex = Vector3::Max(Vertex, MaxVertex);
			}

			GPUMesh.Bounds    = Box(MinVertex, MaxVertex);
			GPUMesh.HasBounds = true;
			for (const MeshMorphTarget& Target : CPUMesh.MorphTargets)
			{
				assert(Target.PositionDeltas.size() == CPUMesh.Vertices.size());

				for (size_t VertexIndex = 0; VertexIndex < CPUMesh.Vertices.size(); VertexIndex++)
				{
					const Vector3 MorphedVertex = CPUMesh.Vertices[VertexIndex] + Target.PositionDeltas[VertexIndex];
					MinVertex = Vector3::Min(MorphedVertex, MinVertex);
					MaxVertex = Vector3::Max(MorphedVertex, MaxVertex);
				}
			}

			Primitive.BoundingBox = CPUMesh.Vertices.empty() ? Box(Vector3(0.0f), Vector3(0.0f)) : Box(MinVertex, MaxVertex);
			MeshAsset.BoundingBox.Min = Vector3::Min(MeshAsset.BoundingBox.Min, Primitive.BoundingBox.Min);
			MeshAsset.BoundingBox.Max = Vector3::Max(MeshAsset.BoundingBox.Max, Primitive.BoundingBox.Max);
			bHasAnyBounds = true;
		}

		if (!bHasAnyBounds)
			MeshAsset.BoundingBox = Box(Vector3(0.0f), Vector3(0.0f));
	}
}
