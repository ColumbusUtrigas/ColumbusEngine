#pragma once

// Requires Common.hlsli (included by the including shader: DXC keys #pragma once on the
// spelled path, so "../Common.hlsli" from here would be a second copy).

// Lightmap lighting basis: L1 spherical harmonics of the incident radiance in world space,
// stored the way Unreal's high-quality lightmaps are: band 0 in RGB, band 1 as a single
// luminance direction relative to band 0. 2 bytes per texel after BC6H.
//
//   Tile 0 (rgb): D = c0 * Y0, the band 0 term of irradiance / pi
//   Tile 1 (rgb): R * 0.25 + 0.5, where R = (2/3) * Y1 * luminance(c1) / luminance(D)
//   irradiance / pi at a normal N = D * max(0, 1 + dot(R, N))
//
// With c0 and c1 the SH projections of radiance (c0 = integral of L * Y00, c1 the vector of the
// three band 1 coefficients, so that L ~ c0 * Y00 + Y1 * dot(c1, w)). The (2/3) is the clamped
// cosine convolution of band 1 relative to band 0 (2pi/3 vs pi). Radiance limited to one
// hemisphere keeps |R| <= 2; band 1 colour is assumed to follow band 0. The bake rescales band 0
// so that evaluating at the texel's vertex normal gives the exact (not L1-truncated) irradiance.
//
// Atlas texture: AtlasSize x AtlasSize tiles side by side (2 AtlasSize x AtlasSize).

#define LIGHTMAP_SH_TILES 2

static const float LightmapSHY0 = 0.282094792; // 1 / (2 sqrt(pi))
static const float LightmapSHY1 = 0.488602512; // sqrt(3) / (2 sqrt(pi))
static const float LightmapSHMaxDirection = 2.0;

uint2 LightmapSHTileOffset(uint Tile, uint AtlasSize)
{
	return uint2(Tile * AtlasSize, 0);
}

// The integrand weight of irradiance / pi at the texel normal, reconstructed from L1: incoming
// radiance from angle theta to the normal counts (1/2 + cos theta) / (2 pi). Sampling directions
// with exactly this density makes the estimate at the normal depend only on how radiance varies.
float LightmapSHSamplePdf(float CosTheta)
{
	return (0.5 + CosTheta) / TWO_PI;
}

// Local direction (z = normal) with pdf LightmapSHSamplePdf, from a uniform 2D point.
float3 LightmapSHSampleDirection(float2 U)
{
	// CDF over z = cos theta: (z^2 + z) / 2 = u.
	const float CosTheta = 0.5 * (sqrt(1.0 + 8.0 * U.x) - 1.0);
	const float SinTheta = sqrt(saturate(1.0 - CosTheta * CosTheta));
	const float Phi = TWO_PI * U.y;
	return float3(cos(Phi) * SinTheta, sin(Phi) * SinTheta, CosTheta);
}

float3 LightmapSHEncodeDirection(float3 Direction)
{
	return saturate(Direction / (2.0 * LightmapSHMaxDirection) + 0.5);
}

float3 LightmapSHDecodeDirection(float3 Encoded)
{
	return (Encoded - 0.5) * (2.0 * LightmapSHMaxDirection);
}

// Irradiance / pi: Lambertian outgoing radiance is Albedo times this.
float3 EvaluateLightmapSH(float3 Band0, float3 Direction, float3 Normal)
{
	return Band0 * max(0.0, 1.0 + dot(Direction, Normal));
}
