#pragma pack_matrix(row_major)

#include "GPUScene.hlsli"
#include "Common.hlsli"
#include "SH.hlsli"
#include "Lightmaps/LightmapSH.hlsli"

[[vk::push_constant]]
struct _Params
{
    uint ObjectId;
} Parameters;

struct VS_TO_PS
{
    float4 Pos              : SV_POSITION;
    float3 Normal           : NORMAL0;
    float2 Uv1              : TEXCOORD0;
    float2 Uv2              : TEXCOORD1;
    float4 ClipspacePos     : POSITION0;
    float4 ClipspacePosPrev : POSITION1;
    float  ViewDepthMotion  : TEXCOORD2;
#if GEOMETRIC_NORMALS
    float3 WorldPosition    : TEXCOORD3;
#endif
    float3 Tangent          : NORMAL1;
    float3 Bitangent        : NORMAL2;
    
    nointerpolation uint MaterialId : COLOR0;
    nointerpolation uint MotionHistoryValid : COLOR1;
    nointerpolation uint LightmapAtlasSize : COLOR2; // 0 without a lightmap
    nointerpolation float3 LightmapTint : COLOR3;
    nointerpolation int LightmapTexture : COLOR4; // bindless atlas texture, -1 when not baked
};

struct PS_Out
{
    float3 Albedo   : SV_Target0;
    float2 Normal   : SV_Target1;
    float2 RM       : SV_Target2;
    float3 Emissive : SV_Target3;
    float4 Velocity : SV_Target4;
    float4 Lightmap : SV_Target5; // rgb baked irradiance / pi, a 1 on baked surfaces
#if GEOMETRIC_NORMALS
    float2 GeometricNormal : SV_Target6;
#endif
};

// Cubic B-spline filtered lightmap tiles, from four bilinear taps per tile (Sigg and Hadwiger,
// GPU Gems 2 ch. 20). Smoother than bilinear: no visible texel grid or diamond pattern at low
// lightmap density. Taps stay inside the tile so neighbouring tiles never bleed in.
void SampleLightmapSH(int Texture, uint AtlasSize, float2 AtlasUV, out float3 Band0, out float3 Direction)
{
    const float2 InvTextureSize = 1.0 / float2(AtlasSize * LIGHTMAP_SH_TILES, AtlasSize);

    const float2 Position = AtlasUV * AtlasSize - 0.5;
    const float2 Base = floor(Position);
    const float2 F = Position - Base;
    const float2 F2 = F * F;
    const float2 F3 = F2 * F;
    const float2 W0 = (1.0 - 3.0 * F + 3.0 * F2 - F3) / 6.0;
    const float2 W1 = (4.0 - 6.0 * F2 + 3.0 * F3) / 6.0;
    const float2 W2 = (1.0 + 3.0 * F + 3.0 * F2 - 3.0 * F3) / 6.0;
    const float2 W3 = F3 / 6.0;
    const float2 G0 = W0 + W1;
    const float2 G1 = W2 + W3;
    // Texel-space tap centres (texel i spans [i, i + 1]).
    const float2 H0 = clamp(Base - 0.5 + W1 / G0, 0.5, AtlasSize - 0.5);
    const float2 H1 = clamp(Base + 1.5 + W3 / G1, 0.5, AtlasSize - 0.5);

    float3 Result[LIGHTMAP_SH_TILES];
    [unroll]
    for (uint Tile = 0; Tile < LIGHTMAP_SH_TILES; Tile++)
    {
        const float2 Offset = LightmapSHTileOffset(Tile, AtlasSize);
        Texture2D Atlas = GPUScene::Textures[NonUniformResourceIndex(Texture)];
        const float3 S00 = Atlas.SampleLevel(GPUScene::GPUSceneSampler, (Offset + float2(H0.x, H0.y)) * InvTextureSize, 0).rgb;
        const float3 S10 = Atlas.SampleLevel(GPUScene::GPUSceneSampler, (Offset + float2(H1.x, H0.y)) * InvTextureSize, 0).rgb;
        const float3 S01 = Atlas.SampleLevel(GPUScene::GPUSceneSampler, (Offset + float2(H0.x, H1.y)) * InvTextureSize, 0).rgb;
        const float3 S11 = Atlas.SampleLevel(GPUScene::GPUSceneSampler, (Offset + float2(H1.x, H1.y)) * InvTextureSize, 0).rgb;
        Result[Tile] = G0.y * (G0.x * S00 + G1.x * S10) + G1.y * (G0.x * S01 + G1.x * S11);
    }

    Band0 = Result[0];
    Direction = LightmapSHDecodeDirection(Result[1]);
}

VS_TO_PS VSMain(uint VertexId : SV_VertexID)
{
    VS_TO_PS Out;
    
    GPUSceneMeshCompact Mesh = GPUScene::GPUSceneMeshes[Parameters.ObjectId];

	// index is being read from index buffer by gl_VertexIndex
    GPUScene::Vertex Vertex = GPUScene::FetchVertex(Parameters.ObjectId, VertexId);
    
    float3x3 NormalMatrix = (float3x3) 0;
    NormalMatrix[0] = Mesh.NormalMatrix[0].xyz;
    NormalMatrix[1] = Mesh.NormalMatrix[1].xyz;
    NormalMatrix[2] = Mesh.NormalMatrix[2].xyz;
    
    Out.Normal = normalize(mul(NormalMatrix, Vertex.Normal));
    Out.Tangent = normalize(mul(NormalMatrix, Vertex.TangentAndSign.xyz));
    Out.Bitangent = cross(Out.Normal, Out.Tangent) * Vertex.TangentAndSign.w;

    float4 TransformedPos = mul(Mesh.Transform, float4(Vertex.Position, 1));
    float4 TransformedPosPrev = mul(Mesh.PrevTransform, float4(Vertex.PrevPosition, 1));

    float4 ClipspacePos = mul(GPUScene::GPUSceneScene[0].CameraCur.ViewProjectionMatrix, TransformedPos) * float4(1, -1, 1, 1);
    float4 ClipspacePosPrev = mul(GPUScene::GPUSceneScene[0].CameraPrev.ViewProjectionMatrix, TransformedPosPrev) * float4(1, -1, 1, 1);
    Out.ClipspacePos     = ClipspacePos;
    Out.ClipspacePosPrev = ClipspacePosPrev;
#if GEOMETRIC_NORMALS
    Out.WorldPosition = TransformedPos.xyz;
#endif
    Out.LightmapTexture = Mesh.LightmapAtlasSize != 0 ? Mesh.LightmapId : -1;

    // Compute the difference before interpolation: equal positions produce an
    // exact zero even on thin triangles where raster/interpolated depth differs.
    const float CurrentViewZ  = -mul(GPUScene::GPUSceneScene[0].CameraCur.ViewMatrix, TransformedPos).z;
    const float PreviousViewZ = -mul(GPUScene::GPUSceneScene[0].CameraPrev.ViewMatrix, TransformedPosPrev).z;
    Out.ViewDepthMotion = PreviousViewZ - CurrentViewZ;

    Out.Pos    = ClipspacePos;
    Out.Uv1 = Vertex.UV;
    Out.Uv2 = Vertex.UV2 * Mesh.LightmapScaleOffset.xy + Mesh.LightmapScaleOffset.zw; // atlas UV
    Out.MaterialId = Mesh.MaterialId;
    Out.MotionHistoryValid = Mesh.MotionHistoryValid;
    Out.LightmapAtlasSize = Mesh.LightmapAtlasSize;
    // Instances get distinct tints from their square's position in the atlas.
    const uint2 Square = uint2(Mesh.LightmapScaleOffset.zw * Mesh.LightmapAtlasSize);
    const uint Hash = Random::Hash(Square.x * 7919u + Square.y * 104729u + Mesh.LightmapId * 15485863u);
    Out.LightmapTint = 0.35 + 0.65 * float3(Hash & 255u, (Hash >> 8) & 255u, (Hash >> 16) & 255u) / 255.0;

    return Out;
}

PS_Out PSMain(VS_TO_PS In)
{
    PS_Out Out;

#if GEOMETRIC_NORMALS
    float3 GeometricNormal = cross(ddy(In.WorldPosition), ddx(In.WorldPosition));
    const float NormalLengthSquared = dot(GeometricNormal, GeometricNormal);
    GeometricNormal = NormalLengthSquared > 1e-20 ? GeometricNormal * rsqrt(NormalLengthSquared) : normalize(In.Normal);

    if (dot(GeometricNormal, GPUScene::GPUSceneScene[0].CameraCur.CameraPosition.xyz - In.WorldPosition) < 0)
    {
        GeometricNormal = -GeometricNormal;
    }

    Out.GeometricNormal = NormalEncode(GeometricNormal);
#endif
    

#if ALPHA_MASKED
    GPUSceneMaterialCompact SourceMaterial = GPUScene::GPUSceneMaterials[In.MaterialId];
    float4                  AlbedoSample   = GPUScene::SampleTextureWithDefault(SourceMaterial.AlbedoId, In.Uv1, float4(1, 1, 1, 1));
    clip(AlbedoSample.a * SourceMaterial.AlbedoFactor.a - SourceMaterial.AlphaCutoff);
    GPUMaterialSampledData Material = GPUScene::SampleMaterial(SourceMaterial, In.Uv1, AlbedoSample);
#else
    GPUMaterialSampledData Material = GPUScene::SampleMaterial(In.MaterialId, In.Uv1);
#endif

    const bool PreviousValid = In.MotionHistoryValid != 0 && In.ClipspacePosPrev.w > 0;
    float2 Velocity = 0;

    if (PreviousValid)
    {
        float2 NdcCurrent = In.ClipspacePos.xy / In.ClipspacePos.w;
        float2 NdcPrev    = In.ClipspacePosPrev.xy / In.ClipspacePosPrev.w;

		// remove jitter
        NdcCurrent -= GPUScene::GPUSceneScene[0].CameraCur.Jittering  * float2(1, -1);
        NdcPrev    -= GPUScene::GPUSceneScene[0].CameraPrev.Jittering * float2(1, -1);

        Velocity = NdcCurrent - NdcPrev;
    }
    
    float3x3 TBN = float3x3(normalize(In.Tangent), normalize(In.Bitangent), normalize(In.Normal));


    Out.Albedo = Material.Albedo;
    Out.Normal = NormalEncode(normalize(mul(Material.Normal, TBN)));
    Out.RM = float2(Material.Roughness, Material.Metallic);
    Out.Emissive = Material.Emissive;

    // XY is unjittered NDC motion; Z is previous minus current linear view
    // depth. Invalid previous geometry has a finite FP16 sentinel. W is unused.
    const float DepthMotion = PreviousValid && abs(In.ViewDepthMotion) < MOTION_DEPTH_INVALID ? In.ViewDepthMotion : MOTION_DEPTH_INVALID;
    Out.Velocity = float4(Velocity, DepthMotion, 0);

    Out.Lightmap = 0.0;
    if (In.LightmapTexture >= 0)
    {
        float3 Band0, Direction;
        SampleLightmapSH(In.LightmapTexture, In.LightmapAtlasSize, In.Uv2, Band0, Direction);
        Out.Lightmap = float4(EvaluateLightmapSH(Band0, Direction, normalize(mul(Material.Normal, TBN))), 1.0);
    }

    // Lightmap density view (EDeferredRenderVisualisationMode::LightmapDensity): a checker of
    // lightmap texels, tinted per instance. Surfaces without a lightmap are dark grey.
    if ((GPUScene::GPUSceneScene[0].DebugFlags & GPUSCENE_DEBUG_LIGHTMAP_DENSITY) != 0)
    {
        float3 LightmapColor = float3(0.03, 0.03, 0.03);
        if (In.LightmapAtlasSize != 0)
        {
            const uint2 Texel = uint2(max(In.Uv2 * In.LightmapAtlasSize, 0));
            LightmapColor = In.LightmapTint * (((Texel.x + Texel.y) & 1u) != 0 ? 1.0 : 0.55);
        }
        Out.Lightmap.rgb = LightmapColor;
    }
    
    return Out;
}
