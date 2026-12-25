#pragma pack_matrix(row_major)
#define BAKES_CLEAR_SKY

// Progressive lightmap bake: every covered atlas texel traces SampleCount hemisphere paths
// (stratified, with density (1/2 + cos) / 2pi, plus next-event estimation of Baked lights at
// the texel) and folds them into running-mean L1 SH projections in the accumulation buffer.
//
// Every surface a path hits is treated as Lambertian with its base colour as albedo: the
// lightmap stores diffuse light, and glossy bounces are a source of fireflies out of
// proportion to what they add to it. Emissive surfaces count when a path hits them.
//
// Light contributions follow ELightBakeMode: Baked lights are traced directly from the
// texel and at every bounce, Mixed lights only at bounces (their direct light is realtime),
// Realtime lights not at all. The sky is gathered without its sun disc: the sun is a
// directional light, and the disc would count it twice.

struct RayPayload
{
	float3 Colour;
	float3 Emissive;
	float  HitDistance;
	float3 Normal;
	float3 GeometricNormal;
	uint   ObjectId;
	float2 RoughnessMetallic;
	float  Alpha;
	int    ShadingMode;
	float  AlphaCutoff;
	bool   IsFrontFace;
};

#define PAYLOAD_HAS_GEOMETRIC_NORMAL 1
#define PAYLOAD_HAS_ALPHA_MASK 1
#define CLOSEST_HIT_REPORT_FACE 1

#include "../GPUScene.hlsli"
#include "../RayTracingShadowVisibility.hlsli"
#include "../Common.hlsli"
#include "../SkyCommon.hlsli"

#ifdef RAYGEN_SHADER

#include "../CommonRayTracing.hlsli"
#include "LightmapBakeCommon.hlsli"

#define SET 2

[[vk::binding(0, SET)]] RaytracingAccelerationStructure SceneTLAS;
[[vk::binding(1, SET)]] StructuredBuffer<LightmapTexel> Texels;
[[vk::binding(2, SET)]] RWStructuredBuffer<float4> Accumulation;

[[vk::push_constant]]
struct _Params
{
	uint AtlasSize;
	uint SampleOffset; // samples already accumulated per texel
	uint SampleCount;  // samples added by this dispatch
	uint Bounces;
	uint Random;
	float IndirectClamp; // maximum luminance of a path's radiance after its first hit; 0: off
	uint Pad0;
	uint Pad1;
} Params;

// Diffuse light at a path vertex from Mixed and Baked lights (their direct light at the
// vertex, which is indirect light for the texel): every light, one shadow ray each.
float3 BakeDirectLighting(float3 Origin, float3 Normal, float3 Albedo, inout uint Rng)
{
	const uint LightMask = GPULIGHT_FLAG_BAKE_MIXED | GPULIGHT_FLAG_BAKE_BAKED;
	float3 Result = 0.0;
	for (uint LightIndex = 0; LightIndex < GPUScene::GetLightsCount(); LightIndex++)
	{
		const GPULight Light = GPUScene::GPUSceneLights[LightIndex];
		if ((Light.Flags & LightMask) == 0)
			continue;

		const RayTracedLightSample Sample = SampleRayTracedLight(Light, Origin, Random::UniformDistrubition2d(Rng));
		if (!Sample.Valid)
			continue;
		const float CosTheta = dot(Normal, Sample.Direction);
		if (CosTheta <= 0.0)
			continue;

		const float Visibility = TraceShadowRayWithAlphaMask(SceneTLAS, Origin, Sample.Direction, Sample.Distance, RAY_FLAG_FORCE_OPAQUE, true);
		Result += Sample.Radiance * (Visibility * CosTheta);
	}
	return SanitizeRadiance(Result * Albedo * ONE_OVER_PI);
}

// Radiance arriving along Direction. Backface reports a first hit on the back of a surface:
// texels seeing many of those are inside or behind geometry and get dilated over instead.
float3 TraceBakePath(float3 Origin, float3 Direction, inout uint Rng, out bool Backface)
{
	Backface = false;

	float3 Direct     = 0.0; // what the texel sees along Direction: sky, or emission of the first hit
	float3 Indirect   = 0.0; // light reaching the first hit and reflected by it
	float3 Throughput = 1.0;
	const float3 Sun  = normalize(GPUScene::GPUSceneScene[0].SunDirection.xyz);

	RayPayload Payload = (RayPayload)0;

	for (uint Bounce = 0; Bounce <= Params.Bounces; Bounce++)
	{
		TraceClosestHitSkippingAlphaMask(SceneTLAS, Payload, Origin, Direction, 5000.0f, RAY_FLAG_FORCE_OPAQUE, true);

		if (Payload.HitDistance <= 0.0)
		{
			const float3 Sky = Throughput * Sky::Atmosphere(Origin, Direction, Sun, GPUScene::GPUSceneScene[0].Sky, false);
			if (Bounce == 0)
				Direct += Sky;
			else
				Indirect += Sky;
			break;
		}

		if (Bounce == 0 && !Payload.IsFrontFace)
		{
			Backface = true;
			break;
		}

		if (Bounce == 0)
			Direct += Payload.Emissive;
		else
			Indirect += Throughput * Payload.Emissive;

		const float3 Albedo = saturate(Payload.Colour);
		const float3 Normal = Payload.Normal;
		const float3 GeometricNormal = Payload.GeometricNormal;
		Origin = Origin + Direction * Payload.HitDistance + GeometricNormal * 0.001;

		Indirect += Throughput * BakeDirectLighting(Origin, Normal, Albedo, Rng);

		if (Bounce == Params.Bounces)
			break;

		// Cosine-weighted continuation: the Lambertian BRDF times cos over the pdf is the albedo.
		const float2 U = Random::UniformDistrubition2d(Rng);
		const float Radius = sqrt(U.x);
		const float Phi = TWO_PI * U.y;
		const float3 Local = float3(Radius * cos(Phi), Radius * sin(Phi), sqrt(saturate(1.0 - U.x)));
		Direction = normalize(mul(Local, ComputeTangentsFromVector(Normal)));
		if (dot(Direction, GeometricNormal) <= 0.0 || any(isnan(Direction)))
			break;

		Throughput *= Albedo;
		if (Luminance(Throughput) <= 1e-4)
			break;
	}

	// Firefly clamp: rare paths that reach a bright light through the scene (a wall right next
	// to a point light, a small emitter hit by chance) dominate their texel's estimate. Scaling
	// them down loses a little energy and removes the outliers a denoiser can't.
	Indirect = SanitizeRadiance(Indirect);
	const float IndirectLuminance = Luminance(Indirect);
	if (Params.IndirectClamp > 0.0 && IndirectLuminance > Params.IndirectClamp)
		Indirect *= Params.IndirectClamp / IndirectLuminance;

	return SanitizeRadiance(Direct) + Indirect;
}

// R2 low-discrepancy sequence (Roberts): sample N of a texel, shifted by a per-texel offset so
// neighbouring texels don't share a pattern. Stratifies the hemisphere far better than
// independent random numbers at the sample counts lightmaps use.
float2 LightmapBakeSequence(uint SampleIndex, float2 Offset)
{
	return frac(Offset + float(SampleIndex) * float2(0.7548776662466927, 0.5698402909980532));
}

// A light arriving from one direction (its irradiance at a surface facing it): projects onto
// SH as the irradiance times the basis functions.
void AddLightToSH(float3 Irradiance, float3 Direction, float3 Normal, inout float3 C0, inout float3 C1[3], inout float3 NormalIrradiance)
{
	C0 += Irradiance * LightmapSHY0;
	C1[0] += Irradiance * (LightmapSHY1 * Direction.x);
	C1[1] += Irradiance * (LightmapSHY1 * Direction.y);
	C1[2] += Irradiance * (LightmapSHY1 * Direction.z);
	NormalIrradiance += Irradiance * (dot(Direction, Normal) * ONE_OVER_PI);
}

[shader("raygeneration")]
void RayGen()
{
	const uint2 Texel = DispatchRaysIndex().xy;
	if (any(Texel >= Params.AtlasSize))
		return;

	const uint TexelIndex = Texel.y * Params.AtlasSize + Texel.x;
	const LightmapTexel Data = Texels[TexelIndex];
	if (Data.PositionValid.w < 0.5)
		return;

	const float3 Normal = normalize(Data.Normal.xyz);
	const float3x3 Frame = ComputeTangentsFromVector(Normal); // rows: tangent, bitangent, normal
	const float3 GeometricNormal = Data.GeometricNormal.xyz;
	const float3 Origin = Data.PositionValid.xyz + GeometricNormal * max(0.002, 0.05 * Data.GeometricNormal.w);

	uint Rng = Random::Hash(TexelIndex * 9781u + Random::Hash(Params.Random + Params.SampleOffset * 6271u));
	uint TexelRng = Random::Hash(TexelIndex * 7919u + 17u); // fixed per texel: the sequence offset
	const float2 SequenceOffset = Random::UniformDistrubition2d(TexelRng);

	float3 C0 = 0.0;
	float3 C1[3] = { float3(0.0, 0.0, 0.0), float3(0.0, 0.0, 0.0), float3(0.0, 0.0, 0.0) };
	float3 NormalIrradiance = 0.0;
	float BackfaceHits = 0.0;

	for (uint SampleIndex = 0; SampleIndex < Params.SampleCount; SampleIndex++)
	{
		// Directions with density (1/2 + cos) / 2pi: the weight irradiance at the normal gives
		// radiance in L1, with bounded 1 / pdf even at the horizon (plain cosine sampling would
		// make the band 0 and sideways band 1 estimates unbounded there).
		const float3 Local = LightmapSHSampleDirection(LightmapBakeSequence(Params.SampleOffset + SampleIndex, SequenceOffset));
		const float3 Direction = mul(Local, Frame);

		if (dot(Direction, GeometricNormal) > 0.0)
		{
			bool Backface;
			const float3 Radiance = TraceBakePath(Origin, Direction, Rng, Backface) / LightmapSHSamplePdf(Local.z);
			BackfaceHits += Backface ? 1.0 : 0.0;

			C0 += Radiance * LightmapSHY0;
			C1[0] += Radiance * (LightmapSHY1 * Direction.x);
			C1[1] += Radiance * (LightmapSHY1 * Direction.y);
			C1[2] += Radiance * (LightmapSHY1 * Direction.z);
			NormalIrradiance += Radiance * (Local.z * ONE_OVER_PI);
		}

		// Direct light of Baked lights at the texel. Punctual lights are never hit by the
		// hemisphere rays, so this is their only path into the texel; a delta direction projects
		// onto SH as its irradiance times the basis functions.
		for (uint LightIndex = 0; LightIndex < GPUScene::GetLightsCount(); LightIndex++)
		{
			const GPULight Light = GPUScene::GPUSceneLights[LightIndex];
			if ((Light.Flags & GPULIGHT_FLAG_BAKE_BAKED) == 0)
				continue;

			const RayTracedLightSample LightSample = SampleRayTracedLight(Light, Origin, Random::UniformDistrubition2d(Rng));
			if (!LightSample.Valid || dot(LightSample.Direction, Normal) <= 0.0 || dot(LightSample.Direction, GeometricNormal) <= 0.0)
				continue;

			const float Visibility = TraceShadowRayWithAlphaMask(SceneTLAS, Origin, LightSample.Direction, LightSample.Distance, RAY_FLAG_FORCE_OPAQUE, true);
			if (Visibility <= 0.0)
				continue;

			AddLightToSH(SanitizeRadiance(LightSample.Radiance * Visibility), normalize(LightSample.Direction), Normal, C0, C1, NormalIrradiance);
		}
	}

	const float InvCount = 1.0 / max(Params.SampleCount, 1u);
	const float Blend = Params.SampleOffset == 0 ? 1.0 : float(Params.SampleCount) / float(Params.SampleOffset + Params.SampleCount);

	LightmapAccum Accum = LightmapAccumLoadRW(Accumulation, TexelIndex);
	if (Params.SampleOffset == 0)
		Accum = (LightmapAccum)0;
	Accum.C0 = lerp(Accum.C0, C0 * InvCount, Blend);
	[unroll]
	for (int Axis = 0; Axis < 3; Axis++)
		Accum.C1[Axis] = lerp(Accum.C1[Axis], C1[Axis] * InvCount, Blend);
	Accum.NormalIrradiance = lerp(Accum.NormalIrradiance, NormalIrradiance * InvCount, Blend);
	Accum.Backface = lerp(Accum.Backface, BackfaceHits * InvCount, Blend);
	LightmapAccumStore(Accumulation, TexelIndex, Accum);
}

#endif

[shader("miss")]
void Miss(inout RayPayload payload)
{
	if (IsOpaqueShadowRay())
	{
		payload.HitDistance = -1.0f;
		return;
	}

	// TraceBakePath evaluates the sky itself (without the sun disc); only the miss matters here.
	payload.Colour = 0.0.xxx;
	payload.Emissive = 0.0.xxx;
	payload.HitDistance = -1.0;
}

#include "../RayTracingClosestHit.hlsli"
