#pragma pack_matrix(row_major)

// Thin GBuffer: what the passes before shading read per pixel and across neighbourhoods (ray
// traced shadows, reflections, GI and their denoisers, TAA). Everything else the shading pass
// rebuilds from the visibility buffer itself.
//   Normal    RG16F  shading normal of the reflection lobe
//   Roughness R8     roughness of the reflection lobe, see GetReflectionLobe
//   Velocity  RGBA16F, see VisBufferVelocity
//   GeometricNormal RG16F face normal, for RTGI (GEOMETRIC_NORMALS)
// With water in view (FRONT_SURFACE) the first three once more, for the water to be drawn over, see Water.cpp

#define MATERIAL_SAMPLE_EXPLICIT_ONLY 1

#include "GPUScene.hlsli"
#include "Common.hlsli"
#include "BRDF.hlsli"
#include "SH.hlsli"
#include "Lightmaps/LightmapSH.hlsli"
#include "VisibilityBuffer.hlsli"
#define DECALS_BINDING      5
#define DECAL_TILES_BINDING 6
#include "Decals.hlsli"

[[vk::push_constant]]
struct _Params
{
    uint2 Size;
} Parameters;

[[vk::binding(0, 2)]] Texture2D<uint> VisBuffer;
[[vk::binding(1, 2)]] [[vk::image_format("rg16f")]]   RWTexture2D<float2> OutNormal;
[[vk::binding(2, 2)]] [[vk::image_format("r8")]]      RWTexture2D<float>  OutRoughness;
[[vk::binding(3, 2)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> OutVelocity;
#if GEOMETRIC_NORMALS
[[vk::binding(4, 2)]] [[vk::image_format("rg16f")]]   RWTexture2D<float2> OutGeometricNormal;
#endif
#if FRONT_SURFACE
[[vk::binding(7, 2)]] [[vk::image_format("rg16f")]]   RWTexture2D<float2> OutFrontNormal;
[[vk::binding(8, 2)]] [[vk::image_format("r8")]]      RWTexture2D<float>  OutFrontRoughness;
[[vk::binding(9, 2)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> OutFrontVelocity;
#endif

void Write(uint2 Pixel, float2 Normal, float Roughness, float4 Velocity)
{
    OutNormal[Pixel]    = Normal;
    OutRoughness[Pixel] = Roughness;
    OutVelocity[Pixel]  = Velocity;
#if FRONT_SURFACE
    OutFrontNormal[Pixel]    = Normal;
    OutFrontRoughness[Pixel] = Roughness;
    OutFrontVelocity[Pixel]  = Velocity;
#endif
}

[numthreads(8, 8, 1)]
void main(uint3 DispatchId : SV_DispatchThreadID)
{
    const uint2 Pixel = DispatchId.xy;
    if (any(Pixel >= Parameters.Size))
    {
        return;
    }

    const uint Id = VisBuffer[Pixel];
    if (Id == VISBUFFER_EMPTY)
    {
        // not glossy: the FFX reflection denoiser passes test roughness, not depth
        // (sky pixels read as mirrors used stale reproject outputs and fed NaNs into the history)
        Write(Pixel, 0, 1, 0);
#if GEOMETRIC_NORMALS
        OutGeometricNormal[Pixel] = 0;
#endif
        return;
    }

    VisBufferSurface             Surface  = LoadVisBufferSurface(Id, Pixel, float2(Parameters.Size));
    const GPUMaterialSampledData Material = GPUScene::SampleMaterial(Surface.MaterialId, Surface.Uv1);

    BRDFData BRDF  = (BRDFData)0;
    BRDF.V         = normalize(GPUScene::GPUSceneScene[0].CameraCur.CameraPosition.xyz - Surface.Position);

    // decals change the reflection lobe as the shading pass sees it (puddles, wet marks)
    DecalSurface Decaled = MakeDecalSurface(Material, VisBufferShadingNormal(Surface, Material.Normal, Material.Flags, BRDF.V));
    ApplyDecals(Decaled, Surface, Surface.Normal, Pixel, DECAL_CHANNEL_NORMAL | DECAL_CHANNEL_ROUGHNESS | DECAL_CHANNEL_LAYERS);

    BRDF.N         = Decaled.Normal;
    BRDF.Roughness = Decaled.Roughness;
    SetBRDFLayers(BRDF, Decaled.Layers, VisBufferTBN(Surface));

    // the reflection lobe's normal: the coat's, or bent by anisotropy, see GetReflectionLobe
    const BRDFData Lobe = GetReflectionLobe(BRDF);
    Write(Pixel, NormalEncode(Lobe.N), Lobe.Roughness, VisBufferVelocity(Surface));
#if GEOMETRIC_NORMALS
    OutGeometricNormal[Pixel] = NormalEncode(Surface.FaceNormal);
#endif
}
