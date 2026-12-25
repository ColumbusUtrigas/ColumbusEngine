#pragma once

#include "Common.hlsli"
#include "GPUScene.hlsli"

struct RayTracedLightSample
{
	bool Valid;
	float3 Direction;
	float Distance;
	float3 Radiance;
};

RayTracedLightSample InvalidRayTracedLightSample()
{
	RayTracedLightSample Sample;
	Sample.Valid = false;
	Sample.Direction = float3(0, 0, 0);
	Sample.Distance = 0.0f;
	Sample.Radiance = float3(0, 0, 0);
	return Sample;
}

float RayTracedLightRangeAttenuation(float Distance, float Range)
{
	float SafeRange = max(Range, EPSILON);
	float Attenuation = saturate(1.0f - Distance * Distance / (SafeRange * SafeRange));
	return Attenuation * Attenuation;
}

float3 RayTracedLightConeDirection(float3 Direction, float ConeRadius, float2 Xi)
{
	Direction = normalize(Direction);

	if (ConeRadius <= 0.0f)
	{
		return Direction;
	}

	return normalize(Random::RandomDirectionCone(Direction, ConeRadius, Xi));
}

RayTracedLightSample MakeRayTracedLightSample(float3 Direction, float Distance, float3 Radiance)
{
	if (Distance <= EPSILON || any(isnan(Direction)) || any(isinf(Direction)))
	{
		return InvalidRayTracedLightSample();
	}

	RayTracedLightSample Sample;
	Sample.Valid = true;
	Sample.Direction = normalize(Direction);
	Sample.Distance = Distance;
	Sample.Radiance = Radiance;
	return Sample;
}

// Planar area light sampled uniformly over its area: radiance times the solid angle the
// sample stands for (Area * cos / d^2), so the estimate matches the deferred LTC integral.
// Emits along +Direction; one-sided lights are dark behind.
RayTracedLightSample MakeAreaLightSample(GPULight Light, float3 SamplePoint, float3 Origin, float Area)
{
	const float3 ToLight = SamplePoint - Origin;
	const float DistanceSq = dot(ToLight, ToLight);
	if (DistanceSq <= EPSILON)
	{
		return InvalidRayTracedLightSample();
	}

	const float Distance = sqrt(DistanceSq);
	float CosLight = dot(normalize(Light.Direction.xyz), -ToLight / Distance);
	if ((Light.Flags & GPULIGHT_FLAG_TWOSIDED) != 0)
	{
		CosLight = abs(CosLight);
	}
	if (CosLight <= 0.0f)
	{
		return InvalidRayTracedLightSample();
	}

	return MakeRayTracedLightSample(ToLight, Distance, Light.Color.rgb * (Area * CosLight / DistanceSq));
}

RayTracedLightSample SampleRayTracedLight(GPULight Light, float3 Origin, float2 Xi)
{
	switch (Light.Type)
	{
	case GPULIGHT_DIRECTIONAL:
	{
		float3 Direction = RayTracedLightConeDirection(Light.Direction.xyz, Light.SourceRadius, Xi);
		return MakeRayTracedLightSample(Direction, 5000.0f, Light.Color.rgb * GPUScene::CloudShadow(Origin));
	}
	case GPULIGHT_POINT:
	case GPULIGHT_SPOT:
	{
		float3 ToLight = Light.Position.xyz - Origin;
		float Distance = length(ToLight);
		if (Distance <= EPSILON || Distance > Light.Range)
		{
			return InvalidRayTracedLightSample();
		}

		float3 CenterDirection = ToLight / Distance;
		float Attenuation = RayTracedLightRangeAttenuation(Distance, Light.Range);

		if (Light.Type == GPULIGHT_SPOT)
		{
			float Angle = saturate(dot(CenterDirection, Light.Direction.xyz));
			Attenuation *= smoothstep(Light.SizeOrSpotAngles.y, Light.SizeOrSpotAngles.x, Angle);
		}

		if (Attenuation <= 0.0f)
		{
			return InvalidRayTracedLightSample();
		}

		float ConeRadius = Light.SourceRadius / max(Distance, EPSILON);
		float3 Direction = RayTracedLightConeDirection(CenterDirection, ConeRadius, Xi);
		return MakeRayTracedLightSample(Direction, Distance, Light.Color.rgb * Attenuation);
	}
	case GPULIGHT_RECTANGLE:
	{
		float3x3 LightAxis = AreaLightBasis(Light);
		float2 HalfSize = Light.SizeOrSpotAngles;
		float3 Ex = LightAxis[0] * HalfSize.x;
		float3 Ey = LightAxis[1] * HalfSize.y;
		float2 Offset = Xi * 2.0f - 1.0f;
		float3 SamplePoint = Light.Position.xyz + Offset.x * Ex + Offset.y * Ey;
		return MakeAreaLightSample(Light, SamplePoint, Origin, 4.0f * HalfSize.x * HalfSize.y);
	}
	case GPULIGHT_DISC:
	{
		float3x3 LightAxis = AreaLightBasis(Light);
		float Radius = sqrt(Xi.x);
		float Phi = TWO_PI * Xi.y;
		float2 Disk = float2(cos(Phi), sin(Phi)) * Radius;
		float2 HalfSize = Light.SizeOrSpotAngles;
		float3 SamplePoint = Light.Position.xyz + LightAxis[0] * (Disk.x * HalfSize.x) + LightAxis[1] * (Disk.y * HalfSize.y);
		return MakeAreaLightSample(Light, SamplePoint, Origin, PI * HalfSize.x * HalfSize.y);
	}
	default:
		return InvalidRayTracedLightSample();
	}
}
