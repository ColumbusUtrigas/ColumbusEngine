#pragma pack_matrix(row_major)

// GPU-driven cluster culling, see Graphics/RenderPasses/GeometryRG.cpp and MeshClusters.hlsli.
// Passes (PASS):
//   0 instances: a thread per mesh record (or per mesh of the view's list: a shadow view's
//     casters). Skips what the view doesn't draw, culls the bounding sphere against the frustum
//     (and the excluded view), picks the LOD by projected error and appends the LOD's clusters
//     as batches of up to 64.
//   1 arguments: one thread, turns a view's batch (or deferred cluster) count into a dispatch.
//   2 clusters: a group per batch, a thread per cluster. Frustum, normal cone and occlusion
//     culling, then a slot in the mesh's bin: a draw command and a record (mesh, cluster) at
//     the same index.
//   3 phase two: a thread per cluster phase 1 deferred, tested against this frame's HZB.
//   4 foliage: a thread per instance placed this frame (Foliage/FoliageGenerate.hlsl), for the
//     main view. Does passes 0 and 2 at once: its meshes have a few clusters, a group for each
//     would be wasted. A clump is a few dozen triangles, so a draw command each costs more
//     than drawing it: visible clusters join the instanced draw of their mesh's cluster, whose
//     slots are consecutive (GPUFoliagePrototypeCompact). Phase two draws them one by one.
//
// Occlusion, two phases (main view): phase 1 tests clusters against last frame's HZB with last
// frame's transforms and view, draws what was visible and defers the rest to its phase two view.
// The HZB is then built from phase 1's depth (HZB.hlsl) and phase 2 draws the deferred clusters
// it doesn't hide. Nothing needs marking as an occluder; what just became hidden costs a frame.
//
// Deformed meshes (skinned, morphed) have headers and clusters with the bounds of their pose
// (DeformMesh.hlsl) and no normal cones; the rest is the same.

#include "GPUScene.hlsli"

// Matches GPUCullView in Graphics/GPUScene.h
struct GPUCullView
{
    float4x4 ViewProjection;
    float4   Origin;    // xyz camera position; w 1 perspective, 0 orthographic
    float4   Direction; // xyz view direction (orthographic); w LOD scale: pixels per unit error at distance 1 (or per unit, orthographic)
    float    LODErrorPixels;
    int      ForceLOD;  // -1: by error
    int      LODBias;
    uint     Flags;     // CULL_VIEW_FLAG_*
    uint4    BinBase;   // first slot of each bin
    uint4    BinCapacity;
    uint     BatchBase;
    uint     BatchCapacity;
    uint     CounterBase; // u32 offset of the view's counters
    float    ExcludeLimit;
    float4x4 Exclude;     // CULL_VIEW_FLAG_EXCLUDE: what lies entirely inside |x|, |y| <= ExcludeLimit, 0 <= z <= w of this is skipped
    uint     InstanceBase;
    uint     InstanceCount; // ~0u: every mesh, else the view's list in Instances
    uint     PhaseTwoView;  // CULL_VIEW_FLAG_OCCLUSION_PREV: where occluded clusters go
    uint     HZBMips;
    float4x4 OcclusionViewProjection; // the view the HZB was made with
    float2   ScreenSize;              // pixels of the depth the HZB was made from
    uint2    HZBSize;                 // mip 0
};

#define CULL_VIEW_FLAG_SHADOW         1u  // draws shadow casters (GPUSCENE_MESH_FLAG_CAST_SHADOWS), not the main view's meshes
#define CULL_VIEW_FLAG_NO_FRUSTUM     2u  // debug: no frustum culling
#define CULL_VIEW_FLAG_NO_CONE        4u  // debug, and shadows (they draw both faces): no normal cone culling
#define CULL_VIEW_FLAG_EXCLUDE        8u  // a cascade: skips what the previous cascade holds entirely
#define CULL_VIEW_FLAG_OCCLUSION      16u // tests clusters against the bound HZB
#define CULL_VIEW_FLAG_OCCLUSION_PREV 32u // phase 1: last frame's HZB, with the meshes' previous transforms

// Bins, matching EClusterBin in C++: bit 0 alpha masked, bit 1 two-sided
#define CLUSTER_BIN_NONE 0xFFu

// Counters of a view, at CounterBase (u32): batch count (phase two views: deferred clusters),
// 3 unused, bin counts (4), then statistics: instances drawn, clusters tested, clusters occluded,
// foliage clusters drawn instanced
#define COUNTER_BATCHES   0
#define COUNTER_BINS      4
#define COUNTER_INSTANCES 8
#define COUNTER_CLUSTERS  9
#define COUNTER_OCCLUDED  10
#define COUNTER_FOLIAGE   11
#define COUNTERS_PER_VIEW 12

#define CLUSTER_DISPATCH_WIDTH 4096u

[[vk::binding(0, 2)]] StructuredBuffer<GPUCullView> Views;
[[vk::binding(1, 2)]] RWStructuredBuffer<uint>      Counters;
#if PASS == 1
[[vk::binding(2, 2)]] RWStructuredBuffer<uint4>     DispatchArgs; // per view: the cluster pass's group counts
#else
[[vk::binding(2, 2)]] RWStructuredBuffer<uint4>     Batches;  // mesh index, first cluster, count | bin << 8 | flags << 16, unused; phase two: mesh index, cluster
#endif
[[vk::binding(3, 2)]] RWStructuredBuffer<uint>      DrawArgs; // VkDrawIndexedIndirectCommand per slot, 5 u32
[[vk::binding(4, 2)]] RWStructuredBuffer<uint2>     Records;  // per slot: mesh index (MESH_INDEX_FOLIAGE_BIT), cluster
[[vk::binding(5, 2)]] StructuredBuffer<uint>        Instances; // the mesh lists of views; PASS 4: the number of foliage instances
[[vk::binding(6, 2)]] StructuredBuffer<float>       HZB;       // CULL_VIEW_FLAG_OCCLUSION, see HZB.hlsl

[[vk::push_constant]]
struct _Params
{
    uint View;
    uint MeshCount; // PASS 0: the mesh records; PASS 1: 1 when the view's items are deferred clusters (a group per 64); PASS 4: the foliage instances' capacity
} Parameters;

#define BATCH_FLAG_TWO_SIDED 1u // no cone culling

float MaxScale(float3x4 M)
{
    return sqrt(max(max(dot(M[0].xyz, M[0].xyz), dot(M[1].xyz, M[1].xyz)), dot(M[2].xyz, M[2].xyz)));
}

// The view's frustum planes, inward, from its view-projection (reverse Z: 0 <= z <= w). A far
// plane at infinity has no normal and is skipped.
bool SphereInFrustum(GPUCullView View, float3 Center, float Radius)
{
    const float4x4 M = View.ViewProjection;
    const float4 Planes[5] = { M[3] + M[0], M[3] - M[0], M[3] + M[1], M[3] - M[1], M[2] };
    [unroll]
    for (uint i = 0; i < 5; i++)
    {
        if (dot(Planes[i].xyz, Center) + Planes[i].w < -Radius * length(Planes[i].xyz))
            return false;
    }
    const float4 Near = M[3] - M[2];
    const float  NearLength = length(Near.xyz);
    if (NearLength > 1e-6 && dot(Near.xyz, Center) + Near.w < -Radius * NearLength)
        return false;
    return true;
}

// Entirely inside the excluded view: whoever receives this caster's shadow reads the excluded
// view (cascades are picked by which one contains the point, see ShadowMaps.hlsli)
bool SphereExcluded(GPUCullView View, float3 Center, float Radius)
{
    if ((View.Flags & CULL_VIEW_FLAG_EXCLUDE) == 0)
        return false;
    const float4x4 M = View.Exclude;
    const float L = View.ExcludeLimit;
    const float4 Planes[6] = { M[3] * L + M[0], M[3] * L - M[0], M[3] * L + M[1], M[3] * L - M[1], M[2], M[3] - M[2] };
    [unroll]
    for (uint i = 0; i < 6; i++)
    {
        if (dot(Planes[i].xyz, Center) + Planes[i].w < Radius * length(Planes[i].xyz))
            return false;
    }
    return true;
}

// Behind the farthest depth the HZB has over its screen rectangle. Conservative: a sphere
// crossing the camera plane, or reaching off screen, is never occluded.
bool SphereOccluded(GPUCullView View, float3 Center, float Radius)
{
    const float4x4 M = View.OcclusionViewProjection;
    float2 MinNdc = 1e9;
    float2 MaxNdc = -1e9;
    float  Nearest = 0; // reverse Z: the largest depth

    [unroll]
    for (uint i = 0; i < 8; i++)
    {
        const float3 Corner = Center + Radius * float3((i & 1) ? 1 : -1, (i & 2) ? 1 : -1, (i & 4) ? 1 : -1);
        const float4 Clip = mul(M, float4(Corner, 1));
        if (Clip.w <= 1e-5)
            return false;
        const float3 Ndc = Clip.xyz / Clip.w;
        MinNdc  = min(MinNdc, Ndc.xy);
        MaxNdc  = max(MaxNdc, Ndc.xy);
        Nearest = max(Nearest, Ndc.z);
    }

    if (Nearest >= 1 || any(MinNdc < -1) || any(MaxNdc > 1))
        return false;

    // pixels; the raster flips y (clip * float4(1, -1, 1, 1))
    const float2 Min = float2(MinNdc.x * 0.5 + 0.5, 0.5 - MaxNdc.y * 0.5) * View.ScreenSize;
    const float2 Max = float2(MaxNdc.x * 0.5 + 0.5, 0.5 - MinNdc.y * 0.5) * View.ScreenSize;

    // the mip whose texels (2^(mip+1) pixels) the rectangle spans at most two of
    const float Extent = max(Max.x - Min.x, Max.y - Min.y);
    const uint  Mip    = min((uint)max(ceil(log2(max(Extent, 1.0))) - 1, 0.0), View.HZBMips - 1);

    uint  Offset = 0;
    uint2 Size   = View.HZBSize;
    for (uint m = 0; m < Mip; m++)
    {
        Offset += Size.x * Size.y;
        Size = (Size + 1) / 2;
    }

    const float TexelPixels = float(2u << Mip);
    const uint2 T0 = min(uint2(Min / TexelPixels), Size - 1);
    const uint2 T1 = min(uint2(Max / TexelPixels), Size - 1);

    const float Farthest = min(
        min(HZB[Offset + T0.y * Size.x + T0.x], HZB[Offset + T0.y * Size.x + T1.x]),
        min(HZB[Offset + T1.y * Size.x + T0.x], HZB[Offset + T1.y * Size.x + T1.x]));
    return Nearest < Farthest;
}

// Shadows draw transparent casters as opaque (GetClusterBin in GeometryRG.cpp)
uint MeshBin(GPUSceneMeshCompact Mesh, bool Shadow)
{
    if (Mesh.MaterialId() < 0)
        return 0;
    const GPUSceneMaterialCompact Material = GPUScene::GPUSceneMaterials[Mesh.MaterialId()];
    if (!Shadow && (Material.ShadingMode() == MATERIAL_SHADING_TRANSPARENT || Material.ShadingMode() == MATERIAL_SHADING_REFRACTIVE || Material.ShadingMode() == MATERIAL_SHADING_WATER))
        return CLUSTER_BIN_NONE;
    return (Material.ShadingMode() == MATERIAL_SHADING_MASKED ? 1u : 0u) | ((Material.Flags() & GPUMATERIAL_FLAG_TWO_SIDED) != 0 ? 2u : 0u);
}

#if PASS == 0 || PASS == 4

// The LOD of the mesh the view draws, if it draws the mesh: its sphere against the frustum and
// the excluded view, then the coarsest LOD whose error stays under the pixel threshold
bool SelectMeshLOD(GPUCullView View, GPUSceneMeshCompact Mesh, out uint LODIndex, out MeshLOD Result)
{
    LODIndex = 0;
    Result   = (MeshLOD)0;

    const bool Shadow = (View.Flags & CULL_VIEW_FLAG_SHADOW) != 0;
    const MeshGeometry Geometry = LoadMeshGeometry(GPUScene::GetMeshGeometry(Mesh));
    const float3 Center = mul(Mesh.Transform, float4(Geometry.BoundsSphere.xyz, 1));
    const float  Scale  = MaxScale(Mesh.Transform);
    const float  Radius = Geometry.BoundsSphere.w * Scale;

    if ((View.Flags & CULL_VIEW_FLAG_NO_FRUSTUM) == 0 && !SphereInFrustum(View, Center, Radius))
        return false;
    if (SphereExcluded(View, Center, Radius))
        return false;

    const int LODCount = int(Geometry.LODCount);
    int LOD = 0;
    if (View.ForceLOD >= 0)
    {
        LOD = View.ForceLOD;
    }
    else
    {
        const float Distance = View.Origin.w > 0 ? max(length(Center - View.Origin.xyz) - Radius, 1e-3) : 1.0;
        const float PixelsPerUnit = View.Direction.w / Distance * Scale;
        for (int i = 1; i < LODCount; i++)
        {
            if (LoadMeshLOD(GPUScene::GetMeshGeometry(Mesh), i).Error * PixelsPerUnit > View.LODErrorPixels)
                break;
            LOD = i;
        }
    }
    LOD = clamp(LOD + View.LODBias + (Shadow ? Geometry.ShadowLODBias : 0), 0, LODCount - 1);

    // not resident: the next coarser one that is (the coarsest always is)
    Result = LoadMeshLOD(GPUScene::GetMeshGeometry(Mesh), LOD);
    while (Result.Clusters == 0 && LOD + 1 < LODCount)
        Result = LoadMeshLOD(GPUScene::GetMeshGeometry(Mesh), ++LOD);
    LODIndex = LOD;
    return Result.Clusters != 0;
}

#endif

#if PASS == 2 || PASS == 3 || PASS == 4

// Frustum, exclusion and normal cone
bool ClusterVisible(GPUCullView View, GPUSceneMeshCompact Mesh, MeshCluster Cluster, bool TwoSided)
{
    const float3 Center = mul(Mesh.Transform, float4(Cluster.Center, 1));
    const float  Radius = Cluster.Radius * MaxScale(Mesh.Transform);

    if ((View.Flags & CULL_VIEW_FLAG_NO_FRUSTUM) == 0 && !SphereInFrustum(View, Center, Radius))
        return false;
    if (SphereExcluded(View, Center, Radius))
        return false;

    // backfacing cone: every triangle faces away from every point of the view. The winding the
    // rasteriser culls flips with a mirroring transform, so does the axis.
    if (!TwoSided && (View.Flags & CULL_VIEW_FLAG_NO_CONE) == 0 && Cluster.ConeCutoff < 1)
    {
        const float Mirror = determinant((float3x3)Mesh.Transform) < 0 ? -1 : 1;
        const float3 Axis = normalize(mul(MeshNormalMatrix(Mesh.Transform), Cluster.ConeAxis)) * Mirror;
        if (View.Origin.w > 0)
        {
            const float3 ToCenter = Center - View.Origin.xyz;
            return dot(ToCenter, Axis) < Cluster.ConeCutoff * length(ToCenter) + Radius;
        }
        return dot(View.Direction.xyz, Axis) < Cluster.ConeCutoff;
    }
    return true;
}

bool ClusterOccluded(GPUCullView View, uint MeshIndex, GPUSceneMeshCompact Mesh, MeshCluster Cluster)
{
    if ((View.Flags & CULL_VIEW_FLAG_OCCLUSION) == 0)
        return false;
    float3x4 Transform = Mesh.Transform;
    if ((View.Flags & CULL_VIEW_FLAG_OCCLUSION_PREV) != 0)
        Transform = GPUScene::LoadPreviousTransform(MeshIndex, Mesh);
    return SphereOccluded(View, mul(Transform, float4(Cluster.Center, 1)), Cluster.Radius * MaxScale(Transform));
}

// Phase 1's tests: what last frame's HZB hides goes to the phase two view
bool ClusterDrawnPhaseOne(GPUCullView View, uint MeshIndex, GPUSceneMeshCompact Mesh, uint ClusterId, MeshCluster Cluster, bool TwoSided)
{
    if (!ClusterVisible(View, Mesh, Cluster, TwoSided))
        return false;
    if (!ClusterOccluded(View, MeshIndex, Mesh, Cluster))
        return true;

    const GPUCullView PhaseTwo = Views[View.PhaseTwoView];
    uint Deferred;
    InterlockedAdd(Counters[PhaseTwo.CounterBase + COUNTER_BATCHES], 1, Deferred);
    if (Deferred < PhaseTwo.BatchCapacity)
        Batches[PhaseTwo.BatchBase + Deferred] = uint4(MeshIndex, ClusterId, 0, 0);
    return false;
}

// A slot in its bin per visible cluster of the wave, one atomic per wave and bin. Every lane of
// the wave calls it.
void EmitClusters(GPUCullView View, bool Visible, uint Bin, uint MeshIndex, uint ClusterId, MeshLOD LOD, MeshCluster Cluster)
{
    // lanes may differ in bin (phase two), so a round per bin present
    bool Pending = Visible;
    while (WaveActiveAnyTrue(Pending))
    {
        const uint WaveBin = WaveActiveMin(Pending ? Bin : 0xFFFFFFFFu);
        const bool Mine    = Pending && Bin == WaveBin;
        const uint Count   = WaveActiveCountBits(Mine); // outside the branch: there only one lane is active
        uint Base = 0;
        if (WaveIsFirstLane())
            InterlockedAdd(Counters[View.CounterBase + COUNTER_BINS + WaveBin], Count, Base);
        Base = WaveReadLaneFirst(Base);
        const uint Index = Base + WavePrefixCountBits(Mine);

        if (Mine)
        {
            Pending = false;
            if (Index < View.BinCapacity[Bin])
            {
                const uint Slot = View.BinBase[Bin] + Index;
                DrawArgs[Slot * 5 + 0] = Cluster.TriangleCount * 3;
                DrawArgs[Slot * 5 + 1] = 1;
                DrawArgs[Slot * 5 + 2] = LOD.Triangles + Cluster.TriangleOffset * 3; // 8-bit indices: bytes in the pool
                DrawArgs[Slot * 5 + 3] = Cluster.VertexOffset; // SV_VertexID = this + local index: the vertex in the LOD
                DrawArgs[Slot * 5 + 4] = Slot;
                Records[Slot] = uint2(MeshIndex, ClusterId);
            }
        }
    }
}

#endif

#if PASS == 0

[numthreads(64, 1, 1)]
void main(uint3 Id : SV_DispatchThreadID)
{
    const GPUCullView View = Views[Parameters.View];
    const bool List = View.InstanceCount != ~0u;
    if (Id.x >= (List ? View.InstanceCount : Parameters.MeshCount))
        return;

    const uint MeshIndex = List ? Instances[View.InstanceBase + Id.x] : Id.x;
    const GPUSceneMeshCompact Mesh = GPUScene::GPUSceneMeshes[MeshIndex];
    if (Mesh.Geometry == 0)
        return;

    const bool Shadow = (View.Flags & CULL_VIEW_FLAG_SHADOW) != 0;
    if (Shadow ? (Mesh.Flags() & GPUSCENE_MESH_FLAG_CAST_SHADOWS) == 0 : (Mesh.Flags() & GPUSCENE_MESH_FLAG_SHADOW_ONLY) != 0)
        return;

    const uint Bin = MeshBin(Mesh, Shadow);
    if (Bin == CLUSTER_BIN_NONE)
        return;

    uint    LOD;
    MeshLOD Range;
    if (!SelectMeshLOD(View, Mesh, LOD, Range))
        return;
    const uint BatchCount = (Range.ClusterCount + 63) / 64;

    uint First;
    InterlockedAdd(Counters[View.CounterBase + COUNTER_BATCHES], BatchCount, First);
    InterlockedAdd(Counters[View.CounterBase + COUNTER_INSTANCES], 1);

    const uint Flags = (Bin & 2u) != 0 ? BATCH_FLAG_TWO_SIDED : 0;

    for (uint b = 0; b < BatchCount; b++)
    {
        if (First + b >= View.BatchCapacity)
            break;
        const uint Count = min(64u, Range.ClusterCount - b * 64);
        Batches[View.BatchBase + First + b] = uint4(MeshIndex, (LOD << MESH_CLUSTER_LOD_SHIFT) | (b * 64), Count | (Bin << 8) | (Flags << 16), 0);
    }
}

#elif PASS == 1

[numthreads(1, 1, 1)]
void main()
{
    const GPUCullView View = Views[Parameters.View];
    const uint Items  = min(Counters[View.CounterBase + COUNTER_BATCHES], View.BatchCapacity);
    const uint Groups = Parameters.MeshCount != 0 ? (Items + 63) / 64 : Items;
    DispatchArgs[Parameters.View] = uint4(min(Groups, CLUSTER_DISPATCH_WIDTH), (Groups + CLUSTER_DISPATCH_WIDTH - 1) / CLUSTER_DISPATCH_WIDTH, 1, 0);
}

#elif PASS == 2

[numthreads(64, 1, 1)]
void main(uint3 Group : SV_GroupID, uint Thread : SV_GroupIndex)
{
    const GPUCullView View = Views[Parameters.View];
    const uint BatchIndex = Group.y * CLUSTER_DISPATCH_WIDTH + Group.x;
    if (BatchIndex >= min(Counters[View.CounterBase + COUNTER_BATCHES], View.BatchCapacity))
        return;

    const uint4 Batch = Batches[View.BatchBase + BatchIndex];
    const uint  Count = Batch.z & 0xFF;
    const uint  Bin   = (Batch.z >> 8) & 0xFF;
    const uint  Flags = Batch.z >> 16;

    const GPUSceneMeshCompact Mesh = GPUScene::GPUSceneMeshes[Batch.x];
    const uint ClusterId = Batch.y + Thread;
    const MeshLOD LOD = LoadMeshLOD(GPUScene::GetMeshGeometry(Mesh), ClusterId >> MESH_CLUSTER_LOD_SHIFT);
    bool Visible = Thread < Count;

    MeshCluster Cluster = (MeshCluster)0;
    if (Visible)
    {
        Cluster = LoadMeshCluster(GPUScene::GPUSceneScene[0].GeometryPool, LOD, ClusterId & MESH_CLUSTER_INDEX_MASK);
        Visible = ClusterDrawnPhaseOne(View, Batch.x, Mesh, ClusterId, Cluster, (Flags & BATCH_FLAG_TWO_SIDED) != 0);
    }

    const uint Tested = WaveActiveCountBits(Thread < Count); // outside the branch: there only one lane is active
    if (WaveIsFirstLane())
        InterlockedAdd(Counters[View.CounterBase + COUNTER_CLUSTERS], Tested);

    EmitClusters(View, Visible, Bin, Batch.x, ClusterId, LOD, Cluster);
}

#elif PASS == 3

[numthreads(64, 1, 1)]
void main(uint3 Group : SV_GroupID, uint Thread : SV_GroupIndex)
{
    const GPUCullView View = Views[Parameters.View];
    const uint Index = (Group.y * CLUSTER_DISPATCH_WIDTH + Group.x) * 64 + Thread;
    const bool Valid = Index < min(Counters[View.CounterBase + COUNTER_BATCHES], View.BatchCapacity);

    uint MeshIndex = 0;
    uint ClusterId = 0;
    MeshLOD LOD = (MeshLOD)0;
    uint Bin = 0;
    GPUSceneMeshCompact Mesh = (GPUSceneMeshCompact)0;
    MeshCluster Cluster = (MeshCluster)0;
    bool Visible = false;
    if (Valid)
    {
        const uint4 Item = Batches[View.BatchBase + Index];
        MeshIndex    = Item.x;
        ClusterId    = Item.y;
        Mesh         = GPUScene::LoadSceneMesh(MeshIndex);
        Bin          = MeshBin(Mesh, false);
        LOD          = LoadMeshLOD(GPUScene::GetMeshGeometry(Mesh), ClusterId >> MESH_CLUSTER_LOD_SHIFT);
        Cluster      = LoadMeshCluster(GPUScene::GPUSceneScene[0].GeometryPool, LOD, ClusterId & MESH_CLUSTER_INDEX_MASK);
        Visible      = !ClusterOccluded(View, MeshIndex, Mesh, Cluster);
    }

    const uint Occluded = WaveActiveCountBits(Valid && !Visible);
    if (WaveIsFirstLane())
        InterlockedAdd(Counters[View.CounterBase + COUNTER_OCCLUDED], Occluded);

    EmitClusters(View, Visible, Bin, MeshIndex, ClusterId, LOD, Cluster);
}

#elif PASS == 4

[numthreads(64, 1, 1)]
void main(uint3 Id : SV_DispatchThreadID)
{
    const GPUCullView View = Views[Parameters.View];
    const uint MeshIndex = MESH_INDEX_FOLIAGE_BIT | Id.x;

    GPUSceneMeshCompact Mesh = (GPUSceneMeshCompact)0;
    MeshLOD LOD = (MeshLOD)0;
    uint LODIndex     = 0;
    uint Bin          = CLUSTER_BIN_NONE;
    uint ClusterCount = 0;
    if (Id.x < min(Instances[0], Parameters.MeshCount))
    {
        Mesh = GPUScene::LoadSceneMesh(MeshIndex);
        Bin  = MeshBin(Mesh, false);
        if (Mesh.Geometry != 0 && Bin != CLUSTER_BIN_NONE && SelectMeshLOD(View, Mesh, LODIndex, LOD))
            ClusterCount = LOD.ClusterCount;
    }

    // outside the branch: there only one lane is active
    const uint Drawn  = WaveActiveCountBits(ClusterCount > 0);
    const uint Tested = WaveActiveSum(ClusterCount);
    if (WaveIsFirstLane())
    {
        InterlockedAdd(Counters[View.CounterBase + COUNTER_INSTANCES], Drawn);
        InterlockedAdd(Counters[View.CounterBase + COUNTER_CLUSTERS], Tested);
    }

    if (ClusterCount == 0)
        return;

    // the mesh's draws: its LODs' clusters in order
    const GPUFoliagePrototype Prototype = GPUScene::LoadFoliagePrototype(MeshIndex & ~MESH_INDEX_FOLIAGE_BIT);
    uint LODDraw = 0;
    for (uint i = 0; i < LODIndex; i++)
        LODDraw += LoadMeshLOD(GPUScene::GetMeshGeometry(Mesh), i).ClusterCount;

    for (uint c = 0; c < ClusterCount; c++)
    {
        const uint ClusterId = (LODIndex << MESH_CLUSTER_LOD_SHIFT) | c;
        const MeshCluster Cluster = LoadMeshCluster(GPUScene::GPUSceneScene[0].GeometryPool, LOD, c);
        if (!ClusterDrawnPhaseOne(View, MeshIndex, Mesh, ClusterId, Cluster, (Bin & 2u) != 0))
            continue;

        const uint Draw      = Prototype.FirstDraw + LODDraw + c;
        const uint FirstSlot = Prototype.FirstSlot + (LODDraw + c) * Prototype.InstanceCapacity;
        uint Instance;
        InterlockedAdd(DrawArgs[Draw * 5 + 1], 1, Instance); // fits: an instance draws a cluster once
        DrawArgs[Draw * 5 + 0] = Cluster.TriangleCount * 3;  // the same from every instance
        DrawArgs[Draw * 5 + 2] = LOD.Triangles + Cluster.TriangleOffset * 3;
        DrawArgs[Draw * 5 + 3] = Cluster.VertexOffset;
        DrawArgs[Draw * 5 + 4] = FirstSlot;
        Records[FirstSlot + Instance] = uint2(MeshIndex, ClusterId);
        InterlockedAdd(Counters[View.CounterBase + COUNTER_FOLIAGE], 1);
    }
}

#endif
