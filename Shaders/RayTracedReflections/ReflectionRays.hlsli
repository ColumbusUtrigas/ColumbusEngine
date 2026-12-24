#pragma once

// The reflected ray of a pixel, shared by ray and screen tracing.
// Needs BRDF.hlsli included first (not included here: DXC #pragma once goes by the path as written)

#include "../BlueNoise.hlsli"

// R2 (Roberts 2018), from another start in each pixel: the samples of any few frames in a row are
// spread evenly over the lobe, so accumulating them converges. With blue noise those of neighbours are too
float2 ReflectionSampleSequence(uint2 Pixel, uint Frame, bool BlueNoise)
{
	const uint   Seed  = Random::Hash(Pixel.x ^ Random::Hash(Pixel.y));
	const float2 Start = BlueNoise ? BlueNoise2(Pixel) : float2(Random::FloatConstruct(Seed), Random::FloatConstruct(Random::Hash(Seed)));
	return clamp(frac(Start + float2(Frame * uint2(3242174889u, 2447445414u)) * 2.3283064365386963e-10), 1e-4, 0.9999);
}

// A direction of the GGX lobe among the normals seen from V, the pdf with it. The few that would go
// under the surface are mirrored back above it.
BRDFSample SampleReflection(BRDFData BRDF, float2 Xi)
{
	BRDFSample Sample;
	if (BRDF.Roughness <= 0.01)
	{
		Sample.Dir = reflect(-BRDF.V, BRDF.N);
		Sample.Pdf = 1;
	}
	else
	{
		const float3x3 Frame = ComputeTangentsFromVector(BRDF.N);
		BRDF.T = Frame[0];
		BRDF.B = Frame[1];
		const float3 V = mul(Frame, BRDF.V);
		const float3 H = SampleGGXVNDFAnisotropic(float3(V.xy, max(V.z, 1e-3)), AnisotropicAlpha(BRDF.Roughness, 0), Xi);
		Sample.Dir = reflect(-BRDF.V, mul(H, Frame));
		Sample.Pdf = AnisotropicGGXPdf(BRDF, BRDF.V, Sample.Dir);
	}
	Sample.Dir = normalize(Sample.Dir + BRDF.N * (2 * max(0.001 - dot(Sample.Dir, BRDF.N), 0)));
	return Sample;
}

// Water is about level: no ray goes down into it
float3 ReflectionOffWater(float3 Direction)
{
	return normalize(float3(Direction.x, max(abs(Direction.y), 0.005), Direction.z));
}

// The sky is as far as half floats go: it moves as what is behind the mirror, not as the mirror does
#define REFLECTION_SKY_DISTANCE 60000.0

#define REFLECTION_MISSED -2.0 // instead of a distance, until ScreenTraceMisses.hlsl

// The pixel a ray is for, where there is one for Scale x Scale: another in each frame, so that all have had
// their own after four. Neighbours are out of step, the picture never moves as a whole
uint2 ReflectionPixel(uint2 Ray, uint Scale, uint Frame, uint2 Size)
{
	const uint  Turn   = (Ray.x + Ray.y * 2 + Frame) & 3;
	const uint2 Offset = Scale > 1 ? uint2((Turn + 1) >> 1 & 1, Turn & 1) : 0;
	return min(Ray * Scale + Offset, Size - 1);
}

// Averages are taken of light in this form: a ray much brighter than the rest no longer stands out as a speck.
// Range: the brightness that is halved, 0 leaves it
float ReflectionLuminance(float3 Light)              { return dot(Light, float3(0.2126, 0.7152, 0.0722)); }
float3 CompressReflection(float3 Light, float Range) { return Range > 0 ? Light / (1 + ReflectionLuminance(Light) / Range) : Light; }
float3 ExpandReflection(float3 Light, float Range)   { return Range > 0 ? Light / max(1 - ReflectionLuminance(Light) / Range, 1e-3) : Light; }
