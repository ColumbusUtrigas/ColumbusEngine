#pragma once

#include "EnvBRDF.hlsli"
// Needs BRDF.hlsli included first (not included here: DXC #pragma once goes by the path as written)

#ifndef REFLECTION_CAPTURES_SET
#error REFLECTION_CAPTURES_SET must be defined before including ReflectionCapturesCommon.hlsli
#endif

#ifndef REFLECTION_CAPTURE_MAX_CAPTURES
#define REFLECTION_CAPTURE_MAX_CAPTURES 32
#endif

struct ReflectionCaptureDesc
{
	float4 PositionIntensity;
	float4 ExtentBlendDistance; // xyz: full box size, w: blend distance.
	float4 PriorityMipEnabled;
};

struct ReflectionCaptureConstants
{
	int4 CountAndFlags;
	float4 Params;
	ReflectionCaptureDesc Captures[REFLECTION_CAPTURE_MAX_CAPTURES];
};

struct ReflectionCaptureSelection
{
	int Index0;
	int Index1;
	float Weight0;
	float Weight1;
};

[[vk::binding(0, REFLECTION_CAPTURES_SET)]] ConstantBuffer<ReflectionCaptureConstants> ReflectionCaptures;
[[vk::binding(1, REFLECTION_CAPTURES_SET)]] SamplerState ReflectionCaptureSampler;
[[vk::binding(2, REFLECTION_CAPTURES_SET)]] Texture2D<float2> ReflectionCaptureBRDFLUT;
[[vk::binding(3, REFLECTION_CAPTURES_SET)]] TextureCube<float4> ReflectionCaptureRadiance[REFLECTION_CAPTURE_MAX_CAPTURES];

bool ReflectionCapturesEnabled()
{
	return ReflectionCaptures.CountAndFlags.y != 0 && ReflectionCaptures.CountAndFlags.x > 0;
}

bool ReflectionCapturesRuntimeRTAvailable()
{
	return ReflectionCaptures.Params.z > 0.5;
}

float ReflectionCaptureInfluence(ReflectionCaptureDesc Capture, float3 Position)
{
	float3 HalfExtent = max(Capture.ExtentBlendDistance.xyz * 0.5, float3(0.001, 0.001, 0.001));
	float3 EdgeDistance = HalfExtent - abs(Position - Capture.PositionIntensity.xyz);

	if (any(EdgeDistance < 0.0))
	{
		return 0.0;
	}

	if (Capture.ExtentBlendDistance.w <= 0.0)
	{
		return 1.0;
	}

	float MinEdgeDistance = min(EdgeDistance.x, min(EdgeDistance.y, EdgeDistance.z));
	return saturate(MinEdgeDistance / max(Capture.ExtentBlendDistance.w, 0.001));
}

void ConsiderReflectionCapture(int Index, float Priority, float Weight, inout float BestPriority, inout ReflectionCaptureSelection Selection)
{
	if (Priority > BestPriority)
	{
		BestPriority = Priority;
		Selection.Index0 = Index;
		Selection.Index1 = -1;
		Selection.Weight0 = Weight;
		Selection.Weight1 = 0.0;
		return;
	}

	if (Priority != BestPriority)
	{
		return;
	}

	if (Weight > Selection.Weight0)
	{
		Selection.Index1 = Selection.Index0;
		Selection.Weight1 = Selection.Weight0;
		Selection.Index0 = Index;
		Selection.Weight0 = Weight;
	}
	else if (Weight > Selection.Weight1)
	{
		Selection.Index1 = Index;
		Selection.Weight1 = Weight;
	}
}

ReflectionCaptureSelection SelectReflectionCaptures(float3 Position)
{
	ReflectionCaptureSelection Selection;
	Selection.Index0 = -1;
	Selection.Index1 = -1;
	Selection.Weight0 = 0.0;
	Selection.Weight1 = 0.0;

	float BestPriority = -1.0;

	[loop]
	for (int i = 0; i < ReflectionCaptures.CountAndFlags.x; i++)
	{
		ReflectionCaptureDesc Capture = ReflectionCaptures.Captures[i];
		if (Capture.PriorityMipEnabled.z <= 0.0 || Capture.PositionIntensity.w <= 0.0)
			continue;

		float Weight = ReflectionCaptureInfluence(Capture, Position);
		if (Weight <= 0.0)
			continue;

		ConsiderReflectionCapture(i, Capture.PriorityMipEnabled.x, Weight, BestPriority, Selection);
	}

	float WeightSum = Selection.Weight0 + Selection.Weight1;
	if (WeightSum > 0.0)
	{
		Selection.Weight0 /= WeightSum;
		Selection.Weight1 /= WeightSum;
	}

	return Selection;
}

float3 ParallaxCorrectBoxDirection(ReflectionCaptureDesc Capture, float3 Position, float3 Direction)
{
	float3 HalfExtent = max(Capture.ExtentBlendDistance.xyz * 0.5, float3(0.001, 0.001, 0.001));
	float3 BoxMin = Capture.PositionIntensity.xyz - HalfExtent;
	float3 BoxMax = Capture.PositionIntensity.xyz + HalfExtent;

	float3 DirectionSign = float3(Direction.x >= 0.0 ? 1.0 : -1.0, Direction.y >= 0.0 ? 1.0 : -1.0, Direction.z >= 0.0 ? 1.0 : -1.0);
	float3 SafeDirection = DirectionSign * max(abs(Direction), float3(0.0001, 0.0001, 0.0001));
	float3 InvDirection = 1.0 / SafeDirection;
	float3 T0 = (BoxMin - Position) * InvDirection;
	float3 T1 = (BoxMax - Position) * InvDirection;
	float3 TFar = max(T0, T1);
	float HitT = min(TFar.x, min(TFar.y, TFar.z));

	if (HitT <= 0.0)
		return Direction;

	float3 HitPosition = Position + Direction * HitT;
	return normalize(HitPosition - Capture.PositionIntensity.xyz);
}

float3 SampleReflectionCaptureRadiance(int CaptureIndex, float3 Position, float3 ReflectionDirection, float Roughness)
{
	ReflectionCaptureDesc Capture = ReflectionCaptures.Captures[CaptureIndex];
	float3 CorrectedDirection = ParallaxCorrectBoxDirection(Capture, Position, ReflectionDirection);
	float Mip = EnvPrefilteredMip(Roughness, Capture.PriorityMipEnabled.y);
	return ReflectionCaptureRadiance[NonUniformResourceIndex(CaptureIndex)].SampleLevel(ReflectionCaptureSampler, CorrectedDirection, Mip).rgb * Capture.PositionIntensity.w;
}

// Prefiltered incoming radiance from the captures around Position, along the reflection of View
float3 EvaluateReflectionCaptureRadiance(float3 Position, float3 Normal, float3 View, float Roughness, out bool HasCapture)
{
	HasCapture = false;
	if (!ReflectionCapturesEnabled())
	{
		return 0.0.xxx;
	}

	ReflectionCaptureSelection Selection = SelectReflectionCaptures(Position);
	if (Selection.Index0 < 0)
	{
		return 0.0.xxx;
	}

	HasCapture = true;
	float3 ReflectionDirection = reflect(-View, Normal);
	float3 PrefilteredRadiance = SampleReflectionCaptureRadiance(Selection.Index0, Position, ReflectionDirection, Roughness) * Selection.Weight0;
	if (Selection.Index1 >= 0)
	{
		PrefilteredRadiance += SampleReflectionCaptureRadiance(Selection.Index1, Position, ReflectionDirection, Roughness) * Selection.Weight1;
	}

	return PrefilteredRadiance;
}

float3 EvaluateReflectionCaptures(float3 Position, float3 Normal, float3 View, float3 F0, float Roughness, out bool HasCapture)
{
	const float3 PrefilteredRadiance = EvaluateReflectionCaptureRadiance(Position, Normal, View, Roughness, HasCapture);
	float NoV = saturate(dot(Normal, View));
	return ApplyEnvBRDF(ReflectionCaptureBRDFLUT, ReflectionCaptureSampler, PrefilteredRadiance, F0, Roughness, NoV);
}

float3 EvaluateReflectionCaptures(float3 Position, float3 Normal, float3 View, float3 F0, float Roughness)
{
	bool HasCapture = false;
	return EvaluateReflectionCaptures(Position, Normal, View, F0, Roughness, HasCapture);
}

float ReflectionCaptureRTBlend(float Roughness, bool RTReflectionsAvailable)
{
	if (!RTReflectionsAvailable)
	{
		return 1.0;
	}

	float MaxRTRoughness = saturate(ReflectionCaptures.Params.x);
	float FadeWidth = max(ReflectionCaptures.Params.y, 0.0001);
	return smoothstep(MaxRTRoughness - FadeWidth, MaxRTRoughness, saturate(Roughness)); // rougher surfaces are not traced
}

// Incoming reflected radiance: the denoised ray traced radiance of the traced lobe (ray traced
// reflections return radiance only), blended towards the captures as the lobe gets rough, or where
// there are none to Around, what is known of the surroundings otherwise
float3 BlendReflectionRadiance(float3 RTRadiance, float3 Around, float3 Position, float3 Normal, float3 View, float Roughness, bool RTReflectionsAvailable)
{
	float ProbeBlend = ReflectionCaptureRTBlend(Roughness, RTReflectionsAvailable);
	if (ProbeBlend <= 0.0)
	{
		return RTRadiance;
	}

	bool HasCapture = false;
	float3 CaptureRadiance = EvaluateReflectionCaptureRadiance(Position, Normal, View, Roughness, HasCapture);
	return lerp(RTRadiance, HasCapture ? CaptureRadiance : Around, ProbeBlend);
}

float3 ApplyReflectionCaptures(float3 RTRadiance, float3 Around, float3 Position, float3 Normal, float3 View, float3 F0, float Roughness, bool RTReflectionsAvailable)
{
	return BlendReflectionRadiance(RTRadiance, Around, Position, Normal, View, Roughness, RTReflectionsAvailable) *
		SampleEnvBRDF(ReflectionCaptureBRDFLUT, ReflectionCaptureSampler, F0, Roughness, saturate(dot(Normal, View)));
}

// Split-sum reflectance of the base specular, through the thin film when there is one: the
// film's reflectance at N.V stands in for F0 over the whole lobe
float3 BaseSpecularEnvBRDF(BRDFData Surface, float NoV)
{
	const float2 ScaleBias = SampleEnvBRDFScaleBias(ReflectionCaptureBRDFLUT, ReflectionCaptureSampler, Surface.Roughness, NoV);
	const float3 F0        = BRDFF0(Surface);
	float3 Result = F0 * ScaleBias.x + ScaleBias.y;

	[branch] if (Surface.ThinFilmWeight > 0.0f)
	{
		const float3 Film = Surface.ThinFilmFresnelNV.x >= 0.0f ? Surface.ThinFilmFresnelNV : ThinFilmFresnel(Surface, NoV);
		Result = lerp(Result, Film * (ScaleBias.x + ScaleBias.y), Surface.ThinFilmWeight);
	}

	return Result;
}

// Whether something of the surface isn't traced: it is rough, or its base is under a coat
bool ReflectsSurroundings(BRDFData Surface, bool RTReflectionsAvailable)
{
	return HasCoat(Surface) || ReflectionCaptureRTBlend(Surface.Roughness, RTReflectionsAvailable) > 0.0;
}

// Indirect specular of a surface with any layers. RTRadiance is the traced radiance of
// GetReflectionLobe(Surface), or zero without ray tracing. DiffuseScale gets what is left of the
// base's indirect diffuse: what the coat lets through. Around is for what is neither traced nor
// in a capture, see ReflectsSurroundings.
float3 ApplyReflectionCapturesToSurface(float3 RTRadiance, float3 Around, float3 Position, BRDFData Surface, bool RTReflectionsAvailable, out float3 DiffuseScale)
{
	DiffuseScale = 1.0f;

	const bool   Coat  = HasCoat(Surface);
	const float  NoV   = saturate(dot(Surface.N, Surface.V));
	const float3 BaseN = AnisotropicBentNormal(Surface);

	// The base takes the traced lobe unless a coat does
	bool HasCapture = false;
	const float3 BaseRadiance = Coat
		? BlendReflectionRadiance(0.0, Around, Position, BaseN, Surface.V, Surface.Roughness, false)
		: BlendReflectionRadiance(RTRadiance, Around, Position, BaseN, Surface.V, Surface.Roughness, RTReflectionsAvailable);
	const float3 BaseEnvBRDF = BaseSpecularEnvBRDF(Surface, NoV);
	float3 Base = BaseRadiance * BaseEnvBRDF;

	// MRM: the mirrored view reflects back along V, towards the viewer, which only captures see
	if (Surface.Retroreflectivity > 0.0f)
	{
		const float3 RetroView     = RetroreflectedView(Surface.N, Surface.V);
		const float3 RetroSpecular = EvaluateReflectionCaptureRadiance(Position, Surface.N, RetroView, Surface.Roughness, HasCapture) * BaseEnvBRDF;

		Base = lerp(Base, RetroSpecular, Surface.Retroreflectivity);
	}

	if (!Coat)
	{
		return Base;
	}

	const float  CoatNoV      = saturate(dot(Surface.CoatN, Surface.V));
	const float3 CoatSpecular = ApplyReflectionCaptures(RTRadiance, Around, Position, Surface.CoatN, Surface.V, COAT_F0.xxx, Surface.CoatRoughness, RTReflectionsAvailable) * Surface.CoatWeight;

	DiffuseScale = CoatTransmittance(Surface, CoatNoV);
	return CoatSpecular + Base * DiffuseScale;
}
