struct RayPayload
{
	float3 Colour;
	float3 Emissive;
	float  HitDistance;
	float3 Normal;
	uint   ObjectId;
	float2 RoughnessMetallic;
	// Ray cone for the hit's texture detail and streaming feedback, see GPUScene.hlsli
	// MaterialCoordsRayCone. The spread is the pixel's: roughness and curvature would widen it.
	float ConeWidth;
	float ConeSpread;
	uint  Feedback; // bit 0; bit 1: the sky without the sun's disc
};
#define PAYLOAD_HAS_RAY_CONE 1
#define TEXTURE_FEEDBACK 1

#if USE_SHARC
#define SHARC_UPDATE 0
#define SHARC_QUERY 1
#include "../RadianceCache/RadianceCache.hlsli"
#endif

#include "../GPUScene.hlsli"
#define LIGHTWEIGHT_SHADOW_HITS 1
#include "../RayTracingShadowVisibility.hlsli"
#include "../Common.hlsli"
#include "../SkyCommon.hlsli"

#ifdef RAYGEN_SHADER

#include "../CommonRayTracing.hlsli"

#define SET 2

#include "../RayTracingIrradianceVolumes.hlsli"

[[vk::binding(0, SET)]] RaytracingAccelerationStructure                     AccelerationStructure;
[[vk::binding(1, SET)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> Output;
[[vk::binding(2, SET)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> ResultDirectionDistance;
[[vk::binding(3, SET)]] [[vk::image_format("r16f")]]    RWTexture2D<float>  ResultRayPdf;
[[vk::binding(5, SET)]] Texture2D<float2>   GBufferNormals;
[[vk::binding(6, SET)]] Texture2D<float>    GBufferRoughness; // of the traced lobe, see GetReflectionLobe
[[vk::binding(7, SET)]] Texture2D<float>    GBufferDepth;
[[vk::binding(8, SET)]] Texture2D<uint>     FrontWater; // see Water.cpp

[[vk::push_constant]]
struct _Params
{
	float4 CameraPosition;
	float  MaxRoughness;
	uint   Random;
	uint   UseRadianceCache;
	uint   HasWater; // FrontWater is the frame's
} Params;

float RadicalInverseVdC(uint bits)
{
	bits = (bits << 16u) | (bits >> 16u);
	bits = ((bits & 0x55555555u) << 1u) | ((bits & 0xAAAAAAAAu) >> 1u);
	bits = ((bits & 0x33333333u) << 2u) | ((bits & 0xCCCCCCCCu) >> 2u);
	bits = ((bits & 0x0F0F0F0Fu) << 4u) | ((bits & 0xF0F0F0F0u) >> 4u);
	bits = ((bits & 0x00FF00FFu) << 8u) | ((bits & 0xFF00FF00u) >> 8u);
	return float(bits) * 2.3283064365386963e-10;
}

float2 ReflectionSampleSequence(uint2 pixel, uint frameIndex)
{
	uint pixelSeed = Random::Hash(pixel.x ^ Random::Hash(pixel.y));
	float2 sequence = float2(frac((frameIndex & 1023u) / 1024.0 + Random::FloatConstruct(pixelSeed)), RadicalInverseVdC(frameIndex ^ pixelSeed));
	return clamp(sequence, 1e-4, 0.9999);
}

[shader("raygeneration")]
void RayGen()
{
	const uint2 pixel = DispatchRaysIndex().xy;
	const uint2 launchDim = DispatchRaysDimensions().xy;

	float depth = GBufferDepth[pixel].x;
	// do not trace from sky, early exit
	if (IsSkyDepth(depth))
	{
		Output[pixel] = float4(0,0,0,-1);
		ResultDirectionDistance[pixel] = float4(0,0,0,-1);
		ResultRayPdf[pixel] = 0;
		return;
	}

	const float Roughness = GBufferRoughness[pixel];

	// roughness cut, early exit
	if (Roughness > Params.MaxRoughness)
	{
		Output[pixel] = float4(0,0,0,-1);
		ResultDirectionDistance[pixel] = float4(0,0,0,-1);
		ResultRayPdf[pixel] = 0;
		return;
	}

	float3 Normal = NormalDecode(GBufferNormals[pixel]);
	float3 WP     = ReconstructWorldPositionFromDepth(pixel, depth, launchDim, GPUScene::GPUSceneScene[0].CameraCur.InverseViewProjectionMatrix);

	float3 Direction = normalize(WP - GPUScene::GPUSceneScene[0].CameraCur.CameraPosition.xyz);

	// Only the lobe's shape is needed: the output is incoming radiance, the shading pass applies
	// the surface's Fresnel (ApplyReflectionCaptures)
	BRDFData BRDF  = (BRDFData)0;
	BRDF.N         = Normal;
	BRDF.V         = -Direction;
	BRDF.Roughness = max(Roughness, 0.001);

	uint RngState = Random::Hash(Random::Hash(pixel.x) + Random::Hash(pixel.y) + Params.Random);
	BRDFSample Sample = SampleBRDF_GGX(BRDF, ReflectionSampleSequence(pixel, Params.Random));
	Direction = Sample.Dir;
	BRDF.L = Direction;
	float RayPdf = max(Sample.Pdf, 1e-6);
	
	const float MaxDistance = 100000.0f; // as far as anything is drawn: water mirrors the whole sky, clouds with it

	RayPayload payload;
	GPUScene::TextureFeedbackBegin(pixel);
	payload.ConeWidth  = GPUScene::PixelFootprint(WP, (float)launchDim.y);
	payload.ConeSpread = GPUScene::PixelSpreadAngle((float)launchDim.y);
	payload.Feedback   = GPUScene::TextureFeedbackActive() ? 1u : 0u;

	// Water adds the sun's glint itself, and is about level: no ray goes down into it
	uint Mask = RT_INSTANCE_MASK_VISIBLE | RT_INSTANCE_MASK_WATER;
	if (Params.HasWater != 0 && FrontWater[pixel] != 0)
	{
		if (FrontWaterIsMoved(FrontWater[pixel]))
		{
			Mask = RT_INSTANCE_MASK_VISIBLE; // by waves, but to rays it is flat: from a trough they would see it from below
		}
		payload.Feedback |= 2u;
		Direction = normalize(float3(Direction.x, max(abs(Direction.y), 0.005), Direction.z));
	}
	
	const float3 RayOrigin = WP + Normal * 0.03f;

	// ray trace
	{
		RayDesc Ray;
		Ray.Origin = RayOrigin;
		Ray.TMin = 0.0;
		Ray.Direction = Direction;
		Ray.TMax = MaxDistance;

		TraceRay(AccelerationStructure, RAY_FLAG_FORCE_OPAQUE,
			Mask, 0, 0, 0, Ray, payload);
	}

	float3 ColourResult = float3(0,0,0);

	// miss sky lighting
	if (payload.HitDistance < 0)
	{
		ColourResult = payload.Colour;
	}

	// Geometry and material are evaluated in both modes.
	if (payload.HitDistance > 0)
	{
#if USE_SHARC
		ColourResult = payload.Emissive + payload.Colour;
#else
		BRDF.Albedo    = payload.Colour;
		BRDF.N         = payload.Normal;
		BRDF.V         = -Direction;
		BRDF.Roughness = payload.RoughnessMetallic.x;
		BRDF.Metallic  = payload.RoughnessMetallic.y;

		float3 HitPoint = RayOrigin + Direction * payload.HitDistance;
		HitPoint += BRDF.N * 0.01;
		const float3 IndirectDiffuse = SampleRuntimeIrradianceVolumes(HitPoint, BRDF.N) * BRDF.Albedo;
		ColourResult = payload.Emissive + RayTraceEvaluateDirectLighting(AccelerationStructure, HitPoint, RngState, BRDF) + IndirectDiffuse;
#endif
	}

	// write results
	{
		float denoiserRayLength        = max(payload.HitDistance, 0.0);
		Output[pixel]                  = float4(ColourResult, denoiserRayLength);
		ResultDirectionDistance[pixel] = float4(Direction, payload.HitDistance);
		ResultRayPdf[pixel]            = RayPdf;
	}
}

#endif // RAYGEN_SHADER

[shader("miss")]
void Miss(inout RayPayload payload)
{
	if (IsOpaqueShadowRay())
	{
		payload.HitDistance = -1.0f;
		return;
	}

	float3 Sun = normalize(GPUScene::GPUSceneScene[0].SunDirection.xyz);
	
	payload.Colour = Sky::Atmosphere(WorldRayOrigin(), WorldRayDirection(), Sun, GPUScene::GPUSceneScene[0].Sky, (payload.Feedback & 2u) == 0);
	payload.Emissive = 0.0.xxx;
	payload.HitDistance = -1.0;
}

#include "../RayTracingClosestHit.hlsli"
