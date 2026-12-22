#pragma once

#include <Math/Box.h>
#include <Graphics/Core/GraphicsCore.h>
#include <Animation/Skeleton.h>
#include <Core/Asset.h>
#include <Core/StableSparseArray.h>
#include <Graphics/Material.h>
#include <Core/Reflection.h>
#include <Physics/PhysicsShape.h>
#include <Scene/Transform.h>
#include <string>

namespace Columbus
{
	struct MeshImportSettings
	{
		bool GenerateTangents = true;
		float ImportScale = 1.0f;
		bool BuildBLAS = true;

		// Generate a lightmap UV layout (UV2) shared by all primitives when the mesh is built.
		// Skinned meshes are never lightmapped and are skipped. When false, UV2 from the
		// source file (glTF TEXCOORD_1) is kept as authored.
		bool GenerateLightmapUVs = true;
		// Smallest lightmap size, in texels, that this mesh's instances get. Chart padding is
		// sized for it, so larger instances keep at least that padding.
		int LightmapUVResolution = 64;

		// Levels of detail, simplified from the previous one down to LODReduction of its
		// triangles each, until MaxLODs or until simplification stops paying off. Picked per
		// view by their simplification error on screen. 1 keeps only the source geometry.
		int   MaxLODs      = 8;
		float LODReduction = 0.5f;
		// Added to the LOD shadow views pick for this mesh (theirs is by shadow texel size):
		// positive casts coarser shadows.
		int   ShadowLODBias = 0;
		// The LOD that rays see, for all of the mesh's instances: 0 the finest.
		int   RayTracingLODBias = 0;
	};

	// ===========================================================================================
	// Mesh geometry format
	//
	// A mesh asset (.cas) keeps, per primitive, the source geometry (CPUMeshResource: editing,
	// physics) and what the GPU draws, built from it (MeshClusterData): LODs made of clusters.
	//
	//   MeshPrimitive
	//     CPU       source vertices and triangles
	//     Clusters  LOD 0: MeshLODData { counts, stream offsets, Block }     finest
	//               LOD 1: ...  about LODReduction of the previous LOD's triangles
	//     GPU       where it all is on the GPU (GPUMeshResource)
	//
	// A cluster is up to 64 vertices and 124 triangles, the unit of culling and drawing. It owns
	// its vertices: one shared with a neighbour is stored in both. So a LOD needs nothing from
	// other LODs, and is one block of bytes, the same in the asset and in GPU memory:
	//
	//   LOD block                                                              bytes
	//     Clusters          MeshCluster per cluster                            48
	//     Positions         s16 grid xyz + tangent16 per vertex                8   (float: 16)
	//     Normals           octahedral snorm16 x2 per vertex                   4
	//     UV1               16-bit steps from the cluster's UV minimum         4   (float: 8)
	//     UV2               unorm16 x2, the lightmap UV; absent without        4   (float: 8)
	//     Triangles         3 cluster-local vertex indices, 8 bits each        3
	//     TriangleClusters  u16 per triangle: its cluster; absent above        2
	//                       MeshMaxClusters clusters (a coarser LOD is traced)
	//
	//   Cluster c's vertices are [VertexOffset, + VertexCount) of the LOD's vertex streams, its
	//   triangles [TriangleOffset, + TriangleCount) of the LOD's triangles.
	//
	// On the GPU everything lives in the geometry pool, one fixed buffer (GPUResources):
	//
	//   instance record (GPUSceneMeshCompact)
	//     Geometry --> header (GPUMeshGeometry), always resident
	//                    bounds, position decoding, flags
	//                    LODs[0] --> LOD block 0    a pool range of its own; not resident
	//                    LODs[1] --> LOD block 1    when its Clusters offset is 0
	//                    ...
	//
	//   A LOD entry holds the pool byte offset of every stream (0: absent), so a stream can also
	//   be elsewhere: a deformed (skinned, morphed) instance has its own header, which takes
	//   positions, normals and clusters (for their posed bounds) from the instance's deform
	//   outputs, the rest from the mesh. Only LOD 0's vertices are deformed: simplifying keeps
	//   source vertices, so the other LODs use them too, through VertexRemap.
	//
	// How a vertex is found:
	//   raster   cluster draws bind the pool as an 8-bit index buffer: firstIndex is the cluster's
	//            first triangle byte, vertexOffset its VertexOffset, so SV_VertexID is the
	//            vertex's index in the LOD's streams; firstInstance leads to the cluster
	//   shading  the visibility buffer's (cluster slot, triangle) --> cluster, three 8-bit indices
	//   rays     a BLAS is built from one LOD, triangles in LOD order, so a hit's PrimitiveIndex t
	//            is LOD triangle t: cluster = TriangleClusters[t], then
	//            its triangle t - TriangleOffset, as shading does
	//
	// Vertex encoding (BuildMeshClusters, EncodeMeshNormal, EncodeMeshTangent in Mesh.cpp, decoded in MeshClusters.hlsli):
	//   position  centre + s16 * step, one grid for the whole primitive so LODs and clusters meet
	//             exactly. Steps are powers of two and the centre a multiple of them: round
	//             coordinates stay exact, so meshes built to fit side by side still do. When a
	//             step would exceed MeshMaxPositionStep (over about 32 m) the primitive stores
	//             float3 + tangent instead (MeshFlagFloatPositions); deform outputs always do.
	//   tangent   15-bit angle around the normal from a basis derived from it, and the
	//             bitangent's sign in bit 0
	//   UV1       cluster UVMin + u16 * UVStep, a power of two, so round UVs stay exact. When a
	//             cluster would need steps above MeshMaxUVStep: MeshFlagFloatUV1.
	//
	// Bump MeshClusterBuildVersion when any of this changes: assets rebuild on load.
	//
	// See also: Shaders/MeshClusters.hlsli (the GPU side), GPUResources.h (pool, mesh upload),
	// BLASSystem.h (ray tracing), RenderPasses/GeometryRG.cpp (culling and draws).
	// ===========================================================================================

	// Sizes are meshoptimizer's recommendation; a triangle's index in its cluster fits 7 bits
	// (VisibilityBuffer.hlsli).
	inline constexpr u32 MeshClusterMaxVertices  = 64;
	inline constexpr u32 MeshClusterMaxTriangles = 124;
	inline constexpr u32 MeshMaxLODs             = 8;
	inline constexpr u32 MeshMaxClusters         = 65536;    // in a LOD with TriangleClusters: 16 bit
	inline constexpr u32 MeshClusterBuildVersion = 2;
	inline constexpr float MeshMaxPositionStep   = 1.0f / 2048.0f; // mesh units
	inline constexpr float MeshMaxUVStep         = 1.0f / 4096.0f;

	// A cluster's index in its LOD with the LOD in the top bits, see MESH_CLUSTER_* in MeshClusters.hlsli
	inline constexpr u32 MeshClusterIdLODShift = 29;

	enum EMeshGeometryFlags : u32 // MESH_FLAG_* in MeshClusters.hlsli
	{
		MeshFlagFloatPositions = 1,
		MeshFlagFloatUV1       = 2,
		MeshFlagFloatUV2       = 4,
	};

	struct MeshCluster // MeshCluster in MeshClusters.hlsli
	{
		u32   VertexOffset;
		u32   TriangleOffset;
		u32   Counts;    // vertices | triangles << 8
		u32   Cone;      // backface cone: axis xyz, cutoff, s8 each (meshopt, conservative)
		float Center[3]; // bounding sphere, mesh space
		float Radius;
		float UVMin[2];
		float UVStep;
		u32   _Pad;

		u32 GetVertexCount() const   { return Counts & 0xFF; }
		u32 GetTriangleCount() const { return (Counts >> 8) & 0xFF; }
	};
	static_assert(sizeof(MeshCluster) == 48, "MeshCluster must match MeshClusters.hlsli");

	// A built LOD: Block, and the byte offsets of its streams in it (Clusters is at 0; UV2 0: absent)
	struct MeshLODData
	{
		u32   ClusterCount  = 0;
		u32   VertexCount   = 0;
		u32   TriangleCount = 0;
		float Error         = 0; // simplification error from the source geometry, in mesh units

		u32 Positions        = 0;
		u32 Normals          = 0;
		u32 UV1              = 0;
		u32 UV2              = 0;
		u32 Triangles        = 0;
		u32 TriangleClusters = 0;

		std::vector<u32> Block;

		const MeshCluster* GetClusters() const { return reinterpret_cast<const MeshCluster*>(Block.data()); }
		const u8*          GetTriangles() const { return reinterpret_cast<const u8*>(Block.data()) + Triangles; }
	};

	// A primitive's LODs, built from its CPU geometry (BuildMeshClusters)
	struct MeshClusterData
	{
		u32 BuildVersion = 0; // MeshClusterBuildVersion when built
		u32 SourceVertexCount = 0; // of the CPU geometry it was built from. An in-place edit that
		u32 SourceIndexCount  = 0; // keeps the counts must reset the data (GenerateLightmapUVs)

		u32     Flags = 0; // EMeshGeometryFlags
		Vector3 PositionCentre = Vector3(0.0f);
		Vector3 PositionStep   = Vector3(1.0f);

		std::vector<MeshLODData> LODs;
		std::vector<u32> SourceVertices; // skinned or morphed: every LOD's vertices as source vertices, LOD after LOD

		bool IsCurrentFor(const struct CPUMeshResource& Mesh) const;
		// Triangle list of a LOD over its vertices, in TriangleClusters order: BLAS build input
		std::vector<u32> MakeTriangleList(u32 LOD) const;
	};

	struct MeshMorphTarget
	{
		std::vector<Vector3> PositionDeltas;
		std::vector<Vector3> NormalDeltas;
		std::vector<Vector3> TangentDeltas;
	};

	struct MeshMorph
	{
		std::string Name;
		float DefaultWeight = 0.0f;
	};

	// all geometry is indexed
	struct CPUMeshResource
	{
		std::vector<Vector3> Vertices;
		std::vector<Vector3> Normals;
		std::vector<Vector4> Tangents; // xyz - tangent, w - sign for bitangent
		std::vector<Vector2> UV1;
		std::vector<Vector2> UV2;
		std::vector<iVector4> BoneIndices;
		std::vector<Vector4>  BoneWeights;
		std::vector<u32> Indices;
		std::vector<MeshMorphTarget> MorphTargets;

		void CalculateNormals();
		void CalculateTangents();
		bool IsSkeletal() { return !BoneIndices.empty(); }
		bool HasMorphTargets() const { return !MorphTargets.empty(); }
		bool IsDeformable() const { return !BoneIndices.empty() || !MorphTargets.empty(); }
	};

	// A resident LOD: byte offsets of its streams in the geometry pool (0: absent)
	struct GPUMeshLOD // MeshLOD in MeshClusters.hlsli
	{
		u32   Clusters;         // 0: the LOD isn't resident
		u32   Positions;
		u32   PrevPositions;    // deformed instances only; 0: the positions
		u32   Normals;
		u32   UV1;
		u32   UV2;
		u32   Triangles;
		u32   TriangleClusters;
		u32   ClusterCount;
		u32   VertexRemap;      // deformed instances only: u32 per vertex, its index in the positions and normals; 0: the same
		u32   TriangleCount;
		float Error;
	};
	static_assert(sizeof(GPUMeshLOD) == 48, "GPUMeshLOD must match MeshLOD in MeshClusters.hlsli");

	// A primitive's header: everything shaders need to read the mesh. See the format above.
	struct GPUMeshGeometry // MeshGeometry in MeshClusters.hlsli
	{
		Vector4 BoundsSphere;   // mesh space centre, radius
		Vector3 PositionCentre;
		u32     LODCount;       // LODs the mesh has, resident or not
		Vector3 PositionStep;
		u32     Flags;          // EMeshGeometryFlags
		i32     ShadowLODBias;
		u32     RayTracingLOD;  // the LOD the BLAS is built from
		u32     _Pad[2];
		GPUMeshLOD LODs[MeshMaxLODs];
	};
	static_assert(sizeof(GPUMeshGeometry) == 64 + 48 * MeshMaxLODs, "GPUMeshGeometry must match MeshClusters.hlsli");

	class AccelerationStructure;
	using HGPUBLAS = TStableSparseArray<AccelerationStructure*>::Handle; // BLASSystem.h

	struct GPUPoolRange
	{
		u64 Offset = ~0ull; // GPUResources::InvalidGeometry without
		u64 Size   = 0;
	};

	// A primitive on the GPU, see the format above. Made by GPUResources::AddMesh.
	struct GPUMeshResource
	{
		GPUMeshGeometry Header{};
		u64             Geometry = 0; // the header's device address; 0: nothing to draw

		GPUPoolRange HeaderRange;
		GPUPoolRange LODRanges[MeshMaxLODs];
		u32 FinestLOD   = 0; // the finest resident one
		u32 MaxClusters = 0; // in any resident LOD: the upper bound of what an instance draws

		HGPUBLAS BLAS; // of Header.RayTracingLOD

		// The finest LOD's clusters, for passes that draw a mesh without GPU culling (GPUResources::DrawMesh)
		struct ClusterDraw
		{
			u32 FirstIndex, IndexCount, VertexOffset;
		};
		std::vector<ClusterDraw> Draws;

		// Skinned or morphed: deform inputs, in a range of their own, at device addresses. Per
		// vertex of LOD 0, whose deformed vertices all LODs use.
		GPUPoolRange DeformRange;
		u64 BoneIndices   = 0; // int4 per vertex
		u64 BoneWeights   = 0; // float4 per vertex
		u64 MorphDeltas   = 0; // HMeshMorphVertexDelta per target and vertex
		u64 DeformIndices = 0; // u32 triangle list of the traced LOD: BLAS refits read it every time
		u32 DeformRemaps[MeshMaxLODs]{}; // GPUMeshLOD::VertexRemap
		u32 MorphTargetCount = 0;

		// Derived geometry metadata shared by instance shadow-caster bounds.
		Box              Bounds;
		std::vector<Box> MorphPositionBounds;
		std::vector<Box> BoneBounds; // see Box::CalcDeformedBox
		bool             HasBounds = false;

		const GPUMeshLOD& GetFinestLOD() const { return Header.LODs[FinestLOD]; }
		// Triangles of a LOD that LoadMeshTriangle (MeshClusters.hlsli) can load: 0 when it isn't
		// resident or has no hit table
		u32 GetTriangleCount(u32 LOD) const { return Header.LODs[LOD].TriangleClusters != 0 ? Header.LODs[LOD].TriangleCount : 0; }
		u32 GetTracedTriangleCount() const { return GetTriangleCount(Header.RayTracingLOD); }
		// The finest such LOD: what the lightmap bake rasterises and debug drawing shows
		u32 GetFinestTriangleLOD() const
		{
			u32 LOD = 0;
			while (LOD + 1 < Header.LODCount && GetTriangleCount(LOD) == 0)
				LOD++;
			return LOD;
		}
	};

	struct MeshPrimitive
	{
		std::string Name;
		AssetRef<Material> DefaultMaterial;

		Box BoundingBox;

		CPUMeshResource CPU;
		MeshClusterData Clusters;
		GPUMeshResource GPU;
	};

	// Vertex encoding, mirrored in MeshClusters.hlsli
	u32     EncodeMeshNormal(const Vector3& Normal);
	Vector3 DecodeMeshNormal(u32 Packed, Vector3& BasisX, Vector3& BasisY);
	u32     EncodeMeshTangent(u32 PackedNormal, const Vector4& Tangent);
	Vector4 DecodeMeshTangent(u32 PackedNormal, u32 PackedTangent);

	// Builds the primitive's LODs and clusters from its CPU geometry, which must be complete
	// (normals, tangents, UV1 for every vertex)
	void BuildMeshClusters(MeshPrimitive& Primitive, const MeshImportSettings& Settings);

	// What the GPU upload needs of a loaded mesh, worked out from its CPU geometry: missing streams,
	// clusters that aren't current, bounds. Touches only the mesh, on any thread.
	void PrepareMeshRuntimeData(Mesh2& MeshAsset);

	struct MeshSocket
	{
		std::string Name;
		Transform LocalTransform;
	};

	struct Mesh2
	{
		std::string SourcePath;
		AssetRef<Skeleton> Skeleton;
		MeshImportSettings ImportSettings;
		HCollisionSettings DefaultCollisionSettings;
		Box BoundingBox;

		// Default lightmap texel density multiplier for this mesh's instances, on top of the
		// level's texels per metre. Instances multiply it by their own scale.
		float LightmapScale = 1.0f;

		// Default for this mesh's instances: casts into raster shadow maps and onto ray traced
		// shadow rays. Instances can override it, see AMeshInstance::ShadowCasting.
		bool CastShadows = true;

		// Foliage volumes place on it: their ground capture renders only meshes with this set.
		bool FoliageGround = false;

		std::vector<MeshSocket> Sockets;
		std::vector<MeshMorph> Morphs;
		std::vector<MeshPrimitive> Primitives;

		MeshCollisionData Collision;
		std::shared_ptr<HCollisionTriMesh> CollisionTriMesh; // made when the first object collides with it
	};
}

CREFLECT_DECLARE_STRUCT(Columbus::MeshImportSettings, 3, "C4E6BEF8-E86B-4DB5-9501-58A3DF57F324");
CREFLECT_DECLARE_STRUCT(Columbus::MeshMorphTarget, 2, "4DEB3A14-A0A6-48D4-85E7-1E4656E9C257");
CREFLECT_DECLARE_STRUCT(Columbus::MeshMorph, 1, "18F71438-0148-405D-BD89-60903955C21F");
CREFLECT_DECLARE_STRUCT(Columbus::CPUMeshResource, 3, "DF3E2144-55B9-4112-8A26-CA6DC6B7E5E1");
CREFLECT_DECLARE_STRUCT(Columbus::MeshLODData, 2, "6A1F0C52-93D4-4E7B-8C2A-5B1E0F7D3A94");
CREFLECT_DECLARE_STRUCT(Columbus::MeshClusterData, 2, "B2D47E19-0A63-4C58-9F1E-7C3A2D5B8E06");
CREFLECT_DECLARE_STRUCT(Columbus::MeshPrimitive, 3, "BD5F2842-E2EF-4903-8C1D-7B4D6A698C63");
CREFLECT_DECLARE_STRUCT(Columbus::MeshSocket, 1, "EC8E7216-0E57-4FE2-9241-28127DD2A8AF");
CREFLECT_DECLARE_STRUCT(Columbus::Mesh2, 8, "7E656E4D-782F-4723-809F-0A12DC33FE99");
