#pragma once

#ifndef PAYLOAD_TYPE
#define PAYLOAD_TYPE RayPayload
#endif

#include "BRDF.hlsli"
#include "Common.hlsli"
#include "GPUScene.hlsli"
#include "RayTracingLightSampling.hlsli"

#ifdef PAYLOAD_HAS_ALPHA_MASK
#include "RayTracingAlphaMask.hlsli"
#endif

float3 SanitizeRadiance(float3 Value)
{
	if (any(isnan(Value)) || any(isinf(Value)))
		return float3(0, 0, 0);

	return max(Value, 0.0.xxx);
}

float3 ClampPathWeight(float3 Weight, float MaxComponent)
{
	Weight = SanitizeRadiance(Weight);
	float Peak = max(Weight.x, max(Weight.y, Weight.z));
	if (Peak > MaxComponent)
	{
		Weight *= MaxComponent / Peak;
	}
	return Weight;
}

float Luminance(float3 Value)
{
	return dot(Value, float3(0.2126, 0.7152, 0.0722));
}

float3 SampleConeRay(float3 Direction, float BaseRadius, float2 Random)
{
	// generate points in circle
	float theta = Random.x * 2 * PI;
	float radius = Random.y * 0.5 * BaseRadius;
	float2 circle = float2(cos(theta) * radius, sin(theta) * radius);

	// generate cone basis
	// TODO: verify handinness
	float3 up = Direction.y < 0.999 ? float3(0, 1, 0) : float3(0, 0, 1);
	float3 right = normalize(cross(up, Direction));
	float3 forward = normalize(cross(right, up));

	// use basis to transform points
	return Direction + circle.x * right + circle.y * forward;
}

// returns 0 if occluded, 1 if not
float TraceShadowRayWithFlags(const in RaytracingAccelerationStructure AS, float3 Origin, float3 Direction, float MaxDist, uint RayFlags)
{
	PAYLOAD_TYPE payload;
	RayDesc Ray;
	Ray.Origin = Origin;
	Ray.TMin = 0;
	Ray.Direction = Direction;
	Ray.TMax = MaxDist;
	TraceRay(AS, RayFlags | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH, RT_INSTANCE_MASK_SHADOW_CASTER, 0, 0, 0, Ray, payload);
	
	return payload.HitDistance > 0 ? 0.0f : 1.0f;
}

float TraceShadowRay(const in RaytracingAccelerationStructure AS, float3 Origin, float3 Direction, float MaxDist)
{
	return TraceShadowRayWithFlags(AS, Origin, Direction, MaxDist, RAY_FLAG_FORCE_OPAQUE);
}

// The continuation of a path through a thin surface: mirror the front offset to the back
float3 PathOriginBehind(float3 HitPoint, float3 FrontOrigin, float3 Direction)
{
	const float3 Offset = FrontOrigin - HitPoint;
	return dot(Offset, Direction) < 0.0f ? FrontOrigin : HitPoint - Offset;
}

// Shadow rays towards lights behind a transmissive surface start behind it
float3 ShadowRayOrigin(BRDFData BRDF, float3 Origin, float3 LightDirection)
{
	if (BRDF.Transmission > 0.0f && dot(BRDF.N, LightDirection) < 0.0f)
	{
		return Origin - BRDF.N * 0.002f;
	}
	return Origin;
}

float3 EvaluateRayTracedLightSample(BRDFData BRDF, RayTracedLightSample LightSample, float Visibility)
{
	if (!LightSample.Valid || Visibility <= 0.0f)
	{
		return float3(0, 0, 0);
	}

	BRDF.L = LightSample.Direction;
	return SanitizeRadiance(EvaluateBRDFCos(BRDF) * LightSample.Radiance * Visibility);
}

float3 RayTraceEvaluateDirectLightingWithFlags(const in RaytracingAccelerationStructure AS, float3 Origin, uint RngState, BRDFData BRDF, uint ShadowRayFlags)
{
	float3 Result = float3(0, 0, 0);
	
	// TODO: sample from a grid
	for (uint l = 0; l < GPUScene::GetLightsCount(); l++)
	{
		float2 Xi = Random::UniformDistrubition2d(RngState);
        GPULight Light = GPUScene::GPUSceneLights[l];
		RayTracedLightSample LightSample = SampleRayTracedLight(Light, Origin, Xi);
		if (!LightSample.Valid)
		{
			continue;
		}

		float Occlusion = TraceShadowRayWithFlags(AS, ShadowRayOrigin(BRDF, Origin, LightSample.Direction), LightSample.Direction, LightSample.Distance, ShadowRayFlags);
        Result += EvaluateRayTracedLightSample(BRDF, LightSample, Occlusion);
    }
	
	return SanitizeRadiance(Result);
}

float3 RayTraceEvaluateDirectLighting(const in RaytracingAccelerationStructure AS, float3 Origin, uint RngState, BRDFData BRDF)
{
	return RayTraceEvaluateDirectLightingWithFlags(AS, Origin, RngState, BRDF, RAY_FLAG_FORCE_OPAQUE);
}

#ifdef PAYLOAD_HAS_ALPHA_MASK
float3 RayTraceEvaluateDirectLightingWithAlphaMask(const in RaytracingAccelerationStructure AS, float3 Origin, uint RngState, BRDFData BRDF, bool UseAlphaMask)
{
	float3 Result = float3(0, 0, 0);

	for (uint l = 0; l < GPUScene::GetLightsCount(); l++)
	{
		float2 Xi = Random::UniformDistrubition2d(RngState);
		GPULight Light = GPUScene::GPUSceneLights[l];
		RayTracedLightSample LightSample = SampleRayTracedLight(Light, Origin, Xi);
		if (!LightSample.Valid)
		{
			continue;
		}

		float Occlusion = TraceShadowRayWithAlphaMask(AS, ShadowRayOrigin(BRDF, Origin, LightSample.Direction), LightSample.Direction, LightSample.Distance, RAY_FLAG_FORCE_OPAQUE, UseAlphaMask);
		Result += EvaluateRayTracedLightSample(BRDF, LightSample, Occlusion);
	}

	return SanitizeRadiance(Result);
}
#endif

///////////////////////////////////////////////////////////////////////////////////////////////
// Path BRDF

BRDFData GetPayloadBRDF(PAYLOAD_TYPE Payload, float3 RayDirection)
{
	BRDFData BRDF = (BRDFData)0;
	BRDF.Albedo    = Payload.Colour;
	BRDF.N         = Payload.Normal;
	BRDF.V         = -RayDirection;
	BRDF.Roughness = Payload.RoughnessMetallic.x;
	BRDF.Metallic  = Payload.RoughnessMetallic.y;

#ifdef PAYLOAD_HAS_LAYERS
	SetBRDFLayers(BRDF, Payload.Layers, float3x3(Payload.Tangent, Payload.Bitangent, Payload.VertexNormal));
#endif

	return BRDF;
}

// Picks one lobe (diffuse, transmission, specular or coat) and samples it. Pdf is the pdf of the
// direction over all lobes (one-sample MIS), to divide EvaluateBRDFCos by. The retroreflective
// part of the specular lobe is sampled with the mirrored view (MRM), in proportion to
// Retroreflectivity.
BRDFSample SamplePathBRDF(BRDFData BRDF, inout uint RngState)
{
	const float Dielectric         = 1.0 - BRDF.Metallic;
	const float SpecularWeight     = max(Luminance(BRDFF0(BRDF)), 0.05f);
	const float DiffuseWeight      = max(Dielectric * (1.0 - BRDF.Transmission) * Luminance(BRDF.Albedo), 0.05f);
	const float TransmissionWeight = BRDF.Transmission > 0.0f ? max(Dielectric * BRDF.Transmission * Luminance(BRDF.TransmissionColour), 0.05f) : 0.0f;
	const float CoatLobeWeight     = 0.25f * BRDF.CoatWeight;
	const float WeightSum          = SpecularWeight + DiffuseWeight + TransmissionWeight + CoatLobeWeight;

	const float DiffuseProb      = DiffuseWeight / WeightSum;
	const float TransmissionProb = TransmissionWeight / WeightSum;
	const float SpecularProb     = SpecularWeight / WeightSum;
	const float CoatProb         = CoatLobeWeight / WeightSum;

	BRDFData Retro = BRDF;
	Retro.V = RetroreflectedView(BRDF.N, BRDF.V);

	BRDFData Coat = BRDF;
	Coat.N         = BRDF.CoatN;
	Coat.Roughness = BRDF.CoatRoughness;
	Coat.Anisotropy = 0.0f;

	const float Selector     = Random::StepAndOutputRNGFloat(RngState);
	const float LobeSelector = Random::StepAndOutputRNGFloat(RngState);
	const float2 Xi          = Random::UniformDistrubition2d(RngState);

	BRDFSample Sample;
	if (Selector < DiffuseProb)
	{
		Sample = SampleDiffuseBRDF(BRDF, Xi);
	}
	else if (Selector < DiffuseProb + TransmissionProb)
	{
		Sample = SampleTransmission(BRDF, Xi);
	}
	else if (Selector < DiffuseProb + TransmissionProb + SpecularProb)
	{
		if (LobeSelector < BRDF.Retroreflectivity)
		{
			Sample = SampleBaseSpecular(Retro, Xi);
		}
		else
		{
			Sample = SampleBaseSpecular(BRDF, Xi);
		}
	}
	else
	{
		Sample = SampleBRDF_GGX(Coat, Xi);
	}

	if (!isfinite(Sample.Pdf) || Sample.Pdf <= 1e-5)
	{
		Sample.Pdf = 0.0f;
		return Sample;
	}

	BRDF.L  = Sample.Dir;
	Retro.L = Sample.Dir;
	Coat.L  = Sample.Dir;

	// directions through the surface come only from the transmission lobe
	if (dot(BRDF.N, BRDF.L) < 0.0f)
	{
		Sample.Pdf = TransmissionProb * TransmissionPdf(BRDF, BRDF.L);
		return Sample;
	}

	float SpecularPdf = BaseSpecularPdf(BRDF);
	if (BRDF.Retroreflectivity > 0.0f)
	{
		SpecularPdf = lerp(SpecularPdf, BaseSpecularPdf(Retro), BRDF.Retroreflectivity);
	}

	Sample.Pdf = DiffuseProb * DiffusePDF(BRDF, BRDF.L) + SpecularProb * SpecularPdf;
	if (CoatProb > 0.0f)
	{
		Sample.Pdf += CoatProb * BRDFCalcPDF(Coat);
	}

	return Sample;
}

// performs multi-bounce raytracing and path accumulation
float3 RayTraceAccumulateWithFlags(const in RaytracingAccelerationStructure AS,
	float3 Origin, float3 Direction, int MaxBounces, inout uint RngState, uint PathRayFlags, uint ShadowRayFlags
)
{
	float3 PathRadiance = float3(0, 0, 0);
	float3 PathAttenuation = float3(1, 1, 1);
	BRDFData BRDF = (BRDFData)0;
	
	PAYLOAD_TYPE payload;

	// always at least one ray
	for (int i = 0; i <= MaxBounces; i++)
	{
		RayDesc Ray;
		Ray.Origin = Origin;
		Ray.TMin = 0;
		Ray.Direction = Direction;
		Ray.TMax = 5000;
		TraceRay(AS, PathRayFlags, RT_INSTANCE_MASK_VISIBLE, 0, 0, 0, Ray, payload);

		if (payload.HitDistance > 0)
		{
			BRDF = GetPayloadBRDF(payload, Direction);

			float3 HitPoint = payload.HitDistance * Direction + Origin;
#ifdef PAYLOAD_HAS_GEOMETRIC_NORMAL
			Origin = HitPoint + payload.GeometricNormal * 0.001;
#else
			Origin = HitPoint + BRDF.N * 0.001;
#endif

			PathRadiance += SanitizeRadiance(payload.Emissive * PathAttenuation);

			// NEE
			PathRadiance += SanitizeRadiance(RayTraceEvaluateDirectLightingWithFlags(AS, Origin, RngState, BRDF, ShadowRayFlags) * PathAttenuation);

			// generate new ray and apply BRDF to the segment
			{
				BRDFSample Sample = SamplePathBRDF(BRDF, RngState);

				BRDF.L = Sample.Dir;
				Direction = Sample.Dir;

				// below the surface only through thin transmission, continuing from the back
				float NdotL = dot(BRDF.N, BRDF.L);
				if ((NdotL <= 0.0 && BRDF.Transmission <= 0.0) || !isfinite(Sample.Pdf) || Sample.Pdf <= 1e-5 || any(isnan(Direction)) || any(isinf(Direction)))
					break;
				if (NdotL < 0.0)
					Origin = PathOriginBehind(HitPoint, Origin, Direction);

				float3 Weight = EvaluateBRDFCos(BRDF) / Sample.Pdf;
				PathAttenuation *= ClampPathWeight(Weight, 8.0);
				PathAttenuation = ClampPathWeight(PathAttenuation, 16.0);
            }
		}
		else // sky
		{
			PathRadiance += SanitizeRadiance(payload.Colour.rgb * PathAttenuation);
			break;
		}
	}
	
	return SanitizeRadiance(PathRadiance);
}

#ifdef PAYLOAD_HAS_ALPHA_MASK
float3 RayTraceAccumulateWithAlphaMask(const in RaytracingAccelerationStructure AS,
	float3 Origin, float3 Direction, int MaxBounces, inout uint RngState, bool UseAlphaMask
)
{
	float3 PathRadiance = float3(0, 0, 0);
	float3 PathAttenuation = float3(1, 1, 1);
	BRDFData BRDF = (BRDFData)0;
	PAYLOAD_TYPE payload;

	for (int i = 0; i <= MaxBounces; i++)
	{
		TraceClosestHitSkippingAlphaMask(AS, payload, Origin, Direction, 5000.0f, RAY_FLAG_FORCE_OPAQUE, UseAlphaMask);

		if (payload.HitDistance > 0)
		{
			BRDF = GetPayloadBRDF(payload, Direction);

			float3 HitPoint = payload.HitDistance * Direction + Origin;
#ifdef PAYLOAD_HAS_GEOMETRIC_NORMAL
			Origin = HitPoint + payload.GeometricNormal * 0.001;
#else
			Origin = HitPoint + BRDF.N * 0.001;
#endif

			PathRadiance += SanitizeRadiance(payload.Emissive * PathAttenuation);
			PathRadiance += SanitizeRadiance(RayTraceEvaluateDirectLightingWithAlphaMask(AS, Origin, RngState, BRDF, UseAlphaMask) * PathAttenuation);

			BRDFSample Sample = SamplePathBRDF(BRDF, RngState);

			BRDF.L = Sample.Dir;
			Direction = Sample.Dir;

			// below the surface only through thin transmission, continuing from the back
			float NdotL = dot(BRDF.N, BRDF.L);
			if ((NdotL <= 0.0 && BRDF.Transmission <= 0.0) || !isfinite(Sample.Pdf) || Sample.Pdf <= 1e-5 || any(isnan(Direction)) || any(isinf(Direction)))
				break;
			if (NdotL < 0.0)
				Origin = PathOriginBehind(HitPoint, Origin, Direction);

			float3 Weight = EvaluateBRDFCos(BRDF) / Sample.Pdf;
			PathAttenuation *= ClampPathWeight(Weight, 8.0);
			PathAttenuation = ClampPathWeight(PathAttenuation, 16.0);
		}
		else
		{
			PathRadiance += SanitizeRadiance(payload.Colour.rgb * PathAttenuation);
			break;
		}
	}

	return SanitizeRadiance(PathRadiance);
}
#endif

float3 RayTraceAccumulate(const in RaytracingAccelerationStructure AS,
	float3 Origin, float3 Direction, int MaxBounces, inout uint RngState
)
{
	return RayTraceAccumulateWithFlags(AS, Origin, Direction, MaxBounces, RngState, RAY_FLAG_NONE, RAY_FLAG_FORCE_OPAQUE);
}
