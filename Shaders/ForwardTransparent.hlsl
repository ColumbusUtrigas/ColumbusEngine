#pragma pack_matrix(row_major)

#define TEXTURE_FEEDBACK 1 // reports what detail the sampled textures need, see GPUScene.hlsli

#include "BRDF.hlsli"
#include "GPUScene.hlsli"
#include "VolumetricFog/Fog.hlsli"

#define REFLECTION_CAPTURES_SET 3
#include "ReflectionCaptures/ReflectionCapturesCommon.hlsli"

[[vk::push_constant]]
struct _Params
{
    uint ObjectId;
} Parameters;

[[vk::binding(0, 2)]] Texture2D RefractionPyramid;
[[vk::binding(1, 2)]] SamplerState RefractionSampler;
[[vk::binding(2, 2)]] Texture3D<float4> Fogged;
[[vk::binding(3, 2)]] Texture3D<float4> Air;

struct VS_TO_PS
{
    float4 Pos      : SV_POSITION;
    float3 Normal   : NORMAL0;
    float3 Tangent  : NORMAL1;
    float3 Bitangent: NORMAL2;
    float2 Uv       : TEXCOORD0;
    float3 WorldPos : POSITION0;

    nointerpolation uint MaterialId : COLOR0;
};

// Drawn by GPUResources::DrawMesh: the instance is the cluster id
VS_TO_PS VSMain(uint VertexId : SV_VertexID, uint ClusterId : SV_InstanceID)
{
    VS_TO_PS Out;

    GPUSceneMeshCompact Mesh = GPUScene::GPUSceneMeshes[Parameters.ObjectId];
    GPUScene::Vertex Vertex = GPUScene::FetchClusterVertex(GPUScene::LoadClusterVertexSource(Mesh, ClusterId), VertexId);

    const float3x3 NormalMatrix = MeshNormalMatrix(Mesh.Transform);

    Out.Normal = normalize(mul(NormalMatrix, Vertex.Normal));
    Out.Tangent = normalize(mul(NormalMatrix, Vertex.TangentAndSign.xyz));
    Out.Bitangent = cross(Out.Normal, Out.Tangent) * Vertex.TangentAndSign.w;

    float4 TransformedPos = float4(mul(Mesh.Transform, float4(Vertex.Position, 1)), 1);
    Out.WorldPos = TransformedPos.xyz;
    Out.Pos = mul(GPUScene::GPUSceneScene[0].CameraCur.ViewProjectionMatrix, TransformedPos) * float4(1, -1, 1, 1);
    Out.Uv = Vertex.UV;
    Out.MaterialId = Mesh.MaterialId();

    return Out;
}

float3 EvaluateUnshadowedDirectLighting(BRDFData BRDF, float3 WorldPos)
{
    float3 LightingSum = 0;

    for (uint i = 0; i < GPUScene::GPUSceneScene[0].LightsCount; i++)
    {
        GPULight Light = GPUScene::GPUSceneLights[i];

        float3 LightDir = Light.Direction.xyz;
        float Distance = distance(WorldPos, Light.Position.xyz);
        float Attenuation = 0;
        float3 LightValue = 0;

        switch (Light.Type)
        {
        case GPULIGHT_DIRECTIONAL:
            BRDF.L = LightDir;
            LightingSum += EvaluateBRDFCos(BRDF) * Light.Color.rgb * GPUScene::CloudShadow(WorldPos);
            break;

        case GPULIGHT_POINT:
            Attenuation = clamp(1.0 - Distance * Distance / (Light.Range * Light.Range), 0.0, 1.0);
            Attenuation *= Attenuation;
            BRDF.L = -normalize(WorldPos - Light.Position.xyz);
            LightValue = Attenuation * Light.Color.rgb;
            LightingSum += EvaluateBRDFCos(BRDF) * LightValue;
            break;

        case GPULIGHT_SPOT:
        {
            Attenuation = clamp(1.0 - Distance * Distance / (Light.Range * Light.Range), 0.0, 1.0);
            Attenuation *= Attenuation;
            BRDF.L = -normalize(WorldPos - Light.Position.xyz);

            float Angle = saturate(dot(BRDF.L, Light.Direction.xyz));
            Attenuation *= smoothstep(Light.SizeOrSpotAngles.y, Light.SizeOrSpotAngles.x, Angle);

            LightValue = Attenuation * Light.Color.rgb;
            LightingSum += EvaluateBRDFCos(BRDF) * LightValue;
        }
        break;

        case GPULIGHT_RECTANGLE:
        case GPULIGHT_DISC:
        case GPULIGHT_LINE:
            // Keep transparent forward lean for now; proper area LTC can be shared later.
            Attenuation = clamp(1.0 - Distance * Distance / (Light.Range * Light.Range), 0.0, 1.0);
            Attenuation *= Attenuation;
            BRDF.L = -normalize(WorldPos - Light.Position.xyz);
            LightValue = Attenuation * Light.Color.rgb;
            LightingSum += EvaluateBRDFCos(BRDF) * LightValue;
            break;

        default:
            break;
        }
    }

    return LightingSum;
}

float CubicWeight(float x)
{
    x = abs(x);

    if (x <= 1.0)
    {
        return ((1.5 * x - 2.5) * x) * x + 1.0;
    }

    if (x < 2.0)
    {
        return (((-0.5 * x + 2.5) * x - 4.0) * x) + 2.0;
    }

    return 0.0;
}

float3 SampleBicubic(Texture2D Texture, float2 UV, uint Mip)
{
    uint Width;
    uint Height;
    uint MipCount;
    Texture.GetDimensions(Mip, Width, Height, MipCount);

    float2 Size = float2(Width, Height);
    float2 InvSize = rcp(Size);
    float2 Pixel = saturate(UV) * Size - 0.5;
    float2 Base = floor(Pixel);
    float2 Frac = Pixel - Base;

    float4 Sum = 0;
    float WeightSum = 0;

    [unroll]
    for (int y = -1; y <= 2; y++)
    {
        float WeightY = CubicWeight((float)y - Frac.y);

        [unroll]
        for (int x = -1; x <= 2; x++)
        {
            float WeightX = CubicWeight((float)x - Frac.x);
            float Weight = WeightX * WeightY;
            float2 SampleUV = (Base + float2(x, y) + 0.5) * InvSize;
            SampleUV = clamp(SampleUV, 0.5 * InvSize, 1.0 - 0.5 * InvSize);
            Sum += Texture.SampleLevel(RefractionSampler, SampleUV, Mip) * Weight;
            WeightSum += Weight;
        }
    }

    return Sum.rgb / max(WeightSum, 0.0001);
}

float3 SampleRoughRefraction(float2 ScreenUV, float3 TangentNormal, float Roughness, float Alpha)
{
    float DistortionStrength = lerp(0.02, 0.10, 1.0 - saturate(Roughness));
    float2 RefractedUV = ScreenUV + TangentNormal.xy * DistortionStrength;

    uint Width;
    uint Height;
    uint MipCount;
    RefractionPyramid.GetDimensions(0, Width, Height, MipCount);
    MipCount = min(MipCount, 4u); // the others are for the glow of fog

    float Level  = saturate(Roughness) * 3.0;
    uint  Level0 = min((uint)floor(Level), MipCount - 1);
    uint  Level1 = min(Level0 + 1, MipCount - 1);
    float T      = frac(Level);

    return lerp(SampleBicubic(RefractionPyramid, RefractedUV, Level0), SampleBicubic(RefractionPyramid, RefractedUV, Level1), T);
}

float4 PSMain(VS_TO_PS In) : SV_Target
{
    GPUScene::TextureFeedbackBegin((uint2)In.Pos.xy);
    GPUMaterialSampledData Material = GPUScene::SampleMaterial(In.MaterialId, In.Uv);

    float3x3 TBN = float3x3(normalize(In.Tangent), normalize(In.Bitangent), normalize(In.Normal));
    float3 Normal = normalize(mul(Material.Normal, TBN));

    BRDFData BRDF = (BRDFData)0;
    BRDF.N = Normal;
    BRDF.V = -normalize(In.WorldPos - GPUScene::GPUSceneScene[0].CameraCur.CameraPosition.xyz);
    BRDF.Albedo = Material.Albedo;
    BRDF.Roughness = Material.Roughness;
    BRDF.Metallic = Material.Metallic;
    SetBRDFLayers(BRDF, Material.Layers, TBN);

    float3 DiffuseScale;
    float3 Lighting = EvaluateUnshadowedDirectLighting(BRDF, In.WorldPos);
    Lighting += ApplyReflectionCapturesToSurface(0.0.xxx, 0.0.xxx, In.WorldPos, BRDF, false, DiffuseScale) * SpecularOcclusion(saturate(dot(BRDF.N, BRDF.V)), Material.Occlusion, BRDF.Roughness);
    Lighting += Material.Emissive;

    // The fog in front of it; what is behind it has its own already
    const GPUFog Fog = GPUScene::GPUSceneScene[0].VolumetricFog;
    [branch] if (Fog.Enabled != 0)
    {
        const float4 Over = FogOver(Fogged, Air, RefractionSampler, Fog, In.Pos.xy / float2(GPUScene::GPUSceneScene[0].RenderSize), distance(In.WorldPos, GPUScene::GPUSceneScene[0].CameraCur.CameraPosition.xyz));
        Lighting = Lighting * Over.a + Over.rgb;
    }

    if (Material.ShadingMode == MATERIAL_SHADING_REFRACTIVE)
    {
        uint Width;
        uint Height;
        RefractionPyramid.GetDimensions(Width, Height);

        float2 ScreenUV = In.Pos.xy / float2(Width, Height);
        float3 Refracted = SampleRoughRefraction(ScreenUV, Material.Normal, Material.Roughness, Material.Alpha);
        float SurfaceAmount = saturate(Material.Alpha);
        float3 Transmitted = Refracted * lerp(float3(1, 1, 1), Material.Albedo, SurfaceAmount);
        return float4(Transmitted + Lighting * SurfaceAmount, 1.0);
    }

    return float4(Lighting, saturate(Material.Alpha));
}
