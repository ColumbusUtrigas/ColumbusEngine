#pragma once

// Mesh geometry on the GPU: the reading side of the format described, with diagrams, in
// Graphics/Mesh.h ("Mesh geometry format"). In short:
//
//   instance record -> header (MeshGeometry) -> LOD entry (MeshLOD) -> streams in the pool
//
// Clusters (MeshCluster) own their vertices; vertex and triangle indices here count in a LOD's
// streams. All offsets are bytes in the geometry pool, whose address is passed in as Pool.
//
// Reading a mesh takes a MeshTriangle, from
//   LoadMeshClusterTriangle   a cluster and its triangle (visibility buffer)
//   LoadMeshTriangle          a triangle of a LOD (ray hits, lightmap bake)
// then LoadMeshVertex per corner. Raster passes have the cluster id and SV_VertexID already.
//
// Visible clusters (Graphics/RenderPasses/GeometryRG.cpp): the cull pass gives each a slot, with a
// draw command and a record (mesh, cluster id) at the same index. The draw's firstInstance is the
// slot, so SV_InstanceID (Vulkan's InstanceIndex, which counts from firstInstance) finds the
// record, and the visibility buffer stores slot << 7 | triangle.
//
// Standalone: included by GPUScene.hlsli and DeformMesh.hlsl, takes buffer addresses.

#define MESH_MAX_LODS       8
#define CLUSTER_SLOT_SHIFT  7u
#define CLUSTER_TRIANGLE_MASK 127u

// A cluster id: its index in the LOD, the LOD in the top 3 bits
#define MESH_CLUSTER_LOD_SHIFT  29u
#define MESH_CLUSTER_INDEX_MASK ((1u << MESH_CLUSTER_LOD_SHIFT) - 1u)

#define MESH_FLAG_FLOAT_POSITIONS 1u // EMeshGeometryFlags
#define MESH_FLAG_FLOAT_UV1       2u
#define MESH_FLAG_FLOAT_UV2       4u

///////////////////////////////////////////////////////////////////////////////////////////////
// Header, LODs, clusters

struct MeshGeometry // GPUMeshGeometry, then LODs[MESH_MAX_LODS] at MESH_GEOMETRY_LODS
{
    float4 BoundsSphere;   // mesh space centre, radius
    float3 PositionCentre;
    uint   LODCount;       // resident or not
    float3 PositionStep;
    uint   Flags;          // MESH_FLAG_*
    int    ShadowLODBias;
    uint   RayTracingLOD;  // the LOD the BLAS is built from
};
#define MESH_GEOMETRY_LODS 64
#define MESH_LOD_STRIDE    48

struct MeshLOD // GPUMeshLOD
{
    uint  Clusters;         // 0: not resident
    uint  Positions;
    uint  PrevPositions;    // 0: the positions
    uint  Normals;
    uint  UV1;
    uint  UV2;              // 0 without
    uint  Triangles;
    uint  TriangleClusters;
    uint  ClusterCount;
    uint  VertexRemap;      // deformed instances: u32 per vertex, its index in the positions and normals; 0: the same
    uint  TriangleCount;
    float Error;            // mesh space
};

struct MeshCluster
{
    uint   VertexOffset;
    uint   TriangleOffset;
    uint   VertexCount;
    uint   TriangleCount;
    float3 ConeAxis;
    float  ConeCutoff;
    float3 Center;
    float  Radius;
    float2 UVMin;
    float  UVStep;
};

MeshGeometry LoadMeshGeometry(uint64_t Geometry)
{
    const float4 W1 = vk::RawBufferLoad<float4>(Geometry + 16, 16);
    const float4 W2 = vk::RawBufferLoad<float4>(Geometry + 32, 16);
    const uint2  W3 = vk::RawBufferLoad<uint2>(Geometry + 48, 8);

    MeshGeometry Result;
    Result.BoundsSphere   = vk::RawBufferLoad<float4>(Geometry, 16);
    Result.PositionCentre = W1.xyz;
    Result.LODCount       = asuint(W1.w);
    Result.PositionStep   = W2.xyz;
    Result.Flags          = asuint(W2.w);
    Result.ShadowLODBias  = int(W3.x);
    Result.RayTracingLOD  = W3.y;
    return Result;
}

MeshLOD LoadMeshLOD(uint64_t Geometry, uint LOD)
{
    const uint64_t Address = Geometry + MESH_GEOMETRY_LODS + LOD * MESH_LOD_STRIDE;
    const uint4 W0 = vk::RawBufferLoad<uint4>(Address, 16);
    const uint4 W1 = vk::RawBufferLoad<uint4>(Address + 16, 16);
    const uint4 W2 = vk::RawBufferLoad<uint4>(Address + 32, 16);

    MeshLOD Result;
    Result.Clusters         = W0.x;
    Result.Positions        = W0.y;
    Result.PrevPositions    = W0.z;
    Result.Normals          = W0.w;
    Result.UV1              = W1.x;
    Result.UV2              = W1.y;
    Result.Triangles        = W1.z;
    Result.TriangleClusters = W1.w;
    Result.ClusterCount     = W2.x;
    Result.VertexRemap      = W2.y;
    Result.TriangleCount    = W2.z;
    Result.Error            = asfloat(W2.w);
    return Result;
}

float4 UnpackSnorm8x4(uint Packed)
{
    const int4 Signed = int4(Packed << 24, Packed << 16, Packed << 8, Packed) >> 24;
    return float4(Signed) / 127.0;
}

MeshCluster LoadMeshCluster(uint64_t Pool, MeshLOD LOD, uint Index)
{
    const uint64_t Address = Pool + LOD.Clusters + uint64_t(Index) * 48;
    const uint4  W0 = vk::RawBufferLoad<uint4>(Address, 16);
    const float4 W1 = vk::RawBufferLoad<float4>(Address + 16, 16);
    const float4 W2 = vk::RawBufferLoad<float4>(Address + 32, 16);
    const float4 Cone = UnpackSnorm8x4(W0.w);

    MeshCluster Result;
    Result.VertexOffset   = W0.x;
    Result.TriangleOffset = W0.y;
    Result.VertexCount    = W0.z & 0xFF;
    Result.TriangleCount  = (W0.z >> 8) & 0xFF;
    Result.ConeAxis       = Cone.xyz;
    Result.ConeCutoff     = Cone.w;
    Result.Center         = W1.xyz;
    Result.Radius         = W1.w;
    Result.UVMin          = W2.xy;
    Result.UVStep         = W2.z;
    return Result;
}

// The record of a visible cluster slot: x = mesh, y = cluster id
uint2 LoadVisibleCluster(uint64_t VisibleClusters, uint Slot)
{
    return vk::RawBufferLoad<uint2>(VisibleClusters + uint64_t(Slot) * 8, 8);
}

///////////////////////////////////////////////////////////////////////////////////////////////
// Vertex encoding, mirrored in Graphics/Mesh.cpp

int2 UnpackInt16x2(uint Packed)
{
    return int2(int(Packed << 16) >> 16, int(Packed) >> 16);
}

// The normal, and the basis its tangent is measured in. Integers decide the hemisphere, so the
// CPU's encoding agrees.
float3 DecodeMeshNormal(uint Packed, out float3 BasisX, out float3 BasisY)
{
    int2      E = UnpackInt16x2(Packed);
    const int Z = 32767 - abs(E.x) - abs(E.y);
    if (Z < 0)
        E = int2((32767 - abs(E.y)) * (E.x >= 0 ? 1 : -1), (32767 - abs(E.x)) * (E.y >= 0 ? 1 : -1));
    const float3 N = normalize(float3(E, Z));

    // Duff et al. 2017, Building an Orthonormal Basis, Revisited
    const float S = Z >= 0 ? 1.0 : -1.0;
    const float A = -1.0 / (S + N.z);
    const float B = N.x * N.y * A;
    BasisX = float3(1.0 + S * N.x * N.x * A, S * B, -S * N.x);
    BasisY = float3(B, S + N.y * N.y * A, -N.y);
    return N;
}

#define MESH_TANGENT_ANGLE_STEP (6.28318530718 / 32768.0)

float4 DecodeMeshTangent(uint Packed, float3 BasisX, float3 BasisY)
{
    float Sin, Cos;
    sincos(float((Packed >> 1) & 0x7FFFu) * MESH_TANGENT_ANGLE_STEP, Sin, Cos);
    return float4(BasisX * Cos + BasisY * Sin, (Packed & 1u) != 0 ? -1.0 : 1.0);
}

uint EncodeMeshNormal(float3 N)
{
    const float L1 = abs(N.x) + abs(N.y) + abs(N.z);
    if (!(L1 > 1e-12))
        return 32767u << 16; // +Y
    float2 E = N.xy / L1;
    if (N.z < 0)
        E = float2((1.0 - abs(E.y)) * (E.x >= 0 ? 1.0 : -1.0), (1.0 - abs(E.x)) * (E.y >= 0 ? 1.0 : -1.0));
    const int2 Q = int2(round(clamp(E, -1.0, 1.0) * 32767.0));
    return (uint(Q.x) & 0xFFFFu) | (uint(Q.y) << 16);
}

uint EncodeMeshTangent(uint PackedNormal, float4 Tangent)
{
    float3 X, Y;
    DecodeMeshNormal(PackedNormal, X, Y);
    const float2 T     = float2(dot(Tangent.xyz, X), dot(Tangent.xyz, Y));
    const float  Angle = any(T != 0) ? atan2(T.y, T.x) : 0.0;
    const uint   Steps = uint(int(round(Angle / MESH_TANGENT_ANGLE_STEP))) & 0x7FFFu;
    return (Steps << 1) | (Tangent.w < 0 ? 1u : 0u);
}

///////////////////////////////////////////////////////////////////////////////////////////////
// Vertices

// Where a LOD's vertex is in the position and normal streams: deformed instances have LOD 0's
uint LoadMeshVertexRemap(uint64_t Pool, MeshLOD LOD, uint Vertex)
{
    return LOD.VertexRemap == 0 ? Vertex : vk::RawBufferLoad<uint>(Pool + LOD.VertexRemap + uint64_t(Vertex) * 4);
}

float3 LoadMeshPosition(uint64_t Pool, MeshGeometry Geometry, MeshLOD LOD, uint Vertex, out uint PackedTangent)
{
    const uint64_t Stream = Pool + LOD.Positions;
    Vertex = LoadMeshVertexRemap(Pool, LOD, Vertex);
    if ((Geometry.Flags & MESH_FLAG_FLOAT_POSITIONS) != 0)
    {
        const uint4 W = vk::RawBufferLoad<uint4>(Stream + uint64_t(Vertex) * 16, 16);
        PackedTangent = W.w;
        return asfloat(W.xyz);
    }

    const uint2 W = vk::RawBufferLoad<uint2>(Stream + uint64_t(Vertex) * 8, 8);
    PackedTangent = W.y >> 16;
    const int3 Steps = int3(UnpackInt16x2(W.x), int(W.y << 16) >> 16);
    return Geometry.PositionCentre + float3(Steps) * Geometry.PositionStep;
}

float3 LoadMeshPosition(uint64_t Pool, MeshGeometry Geometry, MeshLOD LOD, uint Vertex)
{
    uint PackedTangent;
    return LoadMeshPosition(Pool, Geometry, LOD, Vertex, PackedTangent);
}

float2 LoadMeshUV1(uint64_t Pool, MeshGeometry Geometry, MeshLOD LOD, MeshCluster Cluster, uint Vertex)
{
    const uint64_t Stream = Pool + LOD.UV1;
    if ((Geometry.Flags & MESH_FLAG_FLOAT_UV1) != 0)
        return vk::RawBufferLoad<float2>(Stream + uint64_t(Vertex) * 8, 8);
    const uint W = vk::RawBufferLoad<uint>(Stream + uint64_t(Vertex) * 4);
    return Cluster.UVMin + float2(W & 0xFFFFu, W >> 16) * Cluster.UVStep;
}

float2 LoadMeshUV2(uint64_t Pool, MeshGeometry Geometry, MeshLOD LOD, uint Vertex)
{
    if (LOD.UV2 == 0)
        return 0;
    const uint64_t Stream = Pool + LOD.UV2;
    if ((Geometry.Flags & MESH_FLAG_FLOAT_UV2) != 0)
        return vk::RawBufferLoad<float2>(Stream + uint64_t(Vertex) * 8, 8);
    const uint W = vk::RawBufferLoad<uint>(Stream + uint64_t(Vertex) * 4);
    return float2(W & 0xFFFFu, W >> 16) / 65535.0;
}

struct MeshVertex
{
    float3 Position;
    float3 PrevPosition;
    float3 Normal;
    float4 TangentAndSign;
    float2 UV;
    float2 UV2;
};

MeshVertex LoadMeshVertex(uint64_t Pool, MeshGeometry Geometry, MeshLOD LOD, MeshCluster Cluster, uint Vertex)
{
    MeshVertex Result;
    uint PackedTangent;
    Result.Position     = LoadMeshPosition(Pool, Geometry, LOD, Vertex, PackedTangent);
    Result.PrevPosition = Result.Position;
    const uint Shared = LoadMeshVertexRemap(Pool, LOD, Vertex);
    if (LOD.PrevPositions != 0) // a deform output: float3, 16 bytes apart
        Result.PrevPosition = vk::RawBufferLoad<float3>(Pool + LOD.PrevPositions + uint64_t(Shared) * 16, 16);

    float3 BasisX, BasisY;
    Result.Normal         = DecodeMeshNormal(vk::RawBufferLoad<uint>(Pool + LOD.Normals + uint64_t(Shared) * 4), BasisX, BasisY);
    Result.TangentAndSign = DecodeMeshTangent(PackedTangent, BasisX, BasisY);
    Result.UV             = LoadMeshUV1(Pool, Geometry, LOD, Cluster, Vertex);
    Result.UV2            = LoadMeshUV2(Pool, Geometry, LOD, Vertex);
    return Result;
}

///////////////////////////////////////////////////////////////////////////////////////////////
// Triangles

struct MeshTriangle
{
    MeshGeometry Geometry;
    MeshLOD      LOD;
    MeshCluster  Cluster;
    uint3        Vertices; // in the LOD's streams
};

// The three 8-bit indices of a LOD's triangle: three bytes starting anywhere, which two aligned
// u32 loads cover (the pool has slack)
uint3 LoadMeshTriangleIndices(uint64_t Pool, MeshLOD LOD, uint Triangle)
{
    const uint     First   = Triangle * 3;
    const uint64_t Address = Pool + LOD.Triangles + (First & ~3u);
    const uint2    Words   = uint2(vk::RawBufferLoad<uint>(Address), vk::RawBufferLoad<uint>(Address + 4));
    const uint     Shift   = (First & 3u) * 8;
    const uint     Bytes   = Shift == 0 ? Words.x : (Words.x >> Shift) | (Words.y << (32 - Shift));
    return uint3(Bytes & 0xFF, (Bytes >> 8) & 0xFF, (Bytes >> 16) & 0xFF);
}

// A cluster's triangle; ClusterId holds the LOD too
MeshTriangle LoadMeshClusterTriangle(uint64_t Pool, uint64_t Geometry, uint ClusterId, uint Triangle)
{
    MeshTriangle Result;
    Result.Geometry = LoadMeshGeometry(Geometry);
    Result.LOD      = LoadMeshLOD(Geometry, ClusterId >> MESH_CLUSTER_LOD_SHIFT);
    Result.Cluster  = LoadMeshCluster(Pool, Result.LOD, ClusterId & MESH_CLUSTER_INDEX_MASK);
    Result.Vertices = Result.Cluster.VertexOffset + LoadMeshTriangleIndices(Pool, Result.LOD, Result.Cluster.TriangleOffset + Triangle);
    return Result;
}

// A LOD's triangle, by its index in the whole LOD
MeshTriangle LoadMeshTriangle(uint64_t Pool, uint64_t Geometry, uint LODIndex, uint Triangle)
{
    MeshTriangle Result;
    Result.Geometry = LoadMeshGeometry(Geometry);
    Result.LOD      = LoadMeshLOD(Geometry, LODIndex);

    const uint Pair    = vk::RawBufferLoad<uint>(Pool + Result.LOD.TriangleClusters + (Triangle & ~1u) * 2);
    const uint Cluster = (Triangle & 1u) != 0 ? Pair >> 16 : Pair & 0xFFFFu;

    Result.Cluster  = LoadMeshCluster(Pool, Result.LOD, Cluster);
    Result.Vertices = Result.Cluster.VertexOffset + LoadMeshTriangleIndices(Pool, Result.LOD, Triangle);
    return Result;
}

MeshVertex LoadMeshTriangleVertex(uint64_t Pool, MeshTriangle Triangle, uint Corner)
{
    return LoadMeshVertex(Pool, Triangle.Geometry, Triangle.LOD, Triangle.Cluster, Triangle.Vertices[Corner]);
}
