#pragma pack_matrix(row_major)

// Visibility buffer raster pass: depth and (visible cluster, triangle) ids, see VisibilityBuffer.hlsli.
// Meshes and foliage are drawn as visible clusters (MeshClusters.hlsli), a multi-draw command each: the
// instance is the cluster's slot, SV_VertexID the vertex in the LOD's streams.
// OVERDRAW_STATS is a debug replay of the same draws that counts shading work per pixel instead.

#include "GPUScene.hlsli"
#include "Common.hlsli"
#include "BRDF.hlsli"
#include "SH.hlsli"
#include "Lightmaps/LightmapSH.hlsli"
#include "VisibilityBuffer.hlsli"

#if OVERDRAW_STATS
// Counted per pixel over all draws, in submission order:
// Depth     - nearest depth so far (asuint, reverse Z), emulates the early depth test
// Shaded    - fragments that passed that test: what a full material pixel shader would run for
// QuadLanes - 4 for every 2x2 quad with any shaded fragment, stored at its first shaded lane;
//             QuadLanes / Shaded is the helper lane overhead (quad overdraw)
// Written   - shaded fragments that also passed the alpha test
[[vk::binding(0, 2)]] [[vk::image_format("r32ui")]] RWTexture2D<uint> StatsDepth;
[[vk::binding(1, 2)]] [[vk::image_format("r32ui")]] RWTexture2D<uint> StatsShaded;
[[vk::binding(2, 2)]] [[vk::image_format("r32ui")]] RWTexture2D<uint> StatsQuadLanes;
[[vk::binding(3, 2)]] [[vk::image_format("r32ui")]] RWTexture2D<uint> StatsWritten;
#endif

struct VS_TO_PS
{
    float4 Pos : SV_POSITION;
    nointerpolation uint Slot : COLOR2; // of the cluster
#if ALPHA_MASKED
    float2 Uv1 : TEXCOORD0;
    nointerpolation uint MaterialId : COLOR0;
#endif
};

VS_TO_PS VSMain(uint VertexId : SV_VertexID, uint InstanceId : SV_InstanceID)
{
    VS_TO_PS Out;

    const uint2 Record = LoadVisibleCluster(GPUScene::GPUSceneScene[0].VisibleClusters, InstanceId);
    const GPUSceneMeshCompact Mesh = GPUScene::LoadSceneMesh(Record.x);
    Out.Slot = InstanceId;
    const GPUScene::ClusterVertexSource Source = GPUScene::LoadClusterVertexSource(Mesh, Record.y);
    const float3 Position = mul(Mesh.Transform, float4(GPUScene::FetchClusterPosition(Source, VertexId), 1));

    Out.Pos = mul(GPUScene::GPUSceneScene[0].CameraCur.ViewProjectionMatrix, float4(Position, 1)) * float4(1, -1, 1, 1);

#if ALPHA_MASKED
    Out.Uv1        = GPUScene::FetchClusterUV(Source, VertexId);
    Out.MaterialId = Mesh.MaterialId();
#endif

    return Out;
}

#if ALPHA_MASKED
float SampleAlphaCoverage(VS_TO_PS In)
{
    const GPUSceneMaterialCompact Material = GPUScene::GPUSceneMaterials[In.MaterialId];
    const float4 AlbedoSample = GPUScene::SampleTextureWithDefault(Material.AlbedoId(), In.Uv1, float4(1, 1, 1, 1));
    return AlbedoSample.a * Material.AlphaFactor() - Material.AlphaCutoff();
}
#endif

#if OVERDRAW_STATS

// Helper lanes have no coverage. Quad operations run before anything is discarded.
void PSMain(VS_TO_PS In, uint Coverage : SV_Coverage)
{
    const uint2 Pixel     = uint2(In.Pos.xy);
    const uint  DepthBits = asuint(In.Pos.z);
    const bool  Shaded    = Coverage != 0 && DepthBits >= StatsDepth[Pixel];

#if ALPHA_MASKED
    const bool Written = Shaded && SampleAlphaCoverage(In) >= 0;
#else
    const bool Written = Shaded;
#endif

    const uint QuadLane = (Pixel.x & 1u) | ((Pixel.y & 1u) << 1); // quads are 2x2 pixel aligned
    const uint Mask     = (Shaded ? 1u : 0u) << QuadLane;
    const uint QuadMask = Mask | QuadReadAcrossX(Mask) | QuadReadAcrossY(Mask) | QuadReadAcrossDiagonal(Mask);

    if (Shaded)
    {
        InterlockedAdd(StatsShaded[Pixel], 1u);

        if (firstbitlow(QuadMask) == QuadLane)
        {
            InterlockedAdd(StatsQuadLanes[Pixel], 4u);
        }
    }

    if (Written)
    {
        InterlockedAdd(StatsWritten[Pixel], 1u);
        InterlockedMax(StatsDepth[Pixel], DepthBits);
    }
}

#else

uint PSMain(VS_TO_PS In, uint PrimitiveId : SV_PrimitiveID) : SV_Target0
{
#if ALPHA_MASKED
    clip(SampleAlphaCoverage(In));
#endif

    return EncodeVisBuffer(In.Slot, PrimitiveId);
}

#endif
