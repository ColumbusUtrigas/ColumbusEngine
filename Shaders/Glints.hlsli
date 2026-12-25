#pragma once

// Glinty NDF: "Real-Time Rendering of Glinty Appearances using Distributed Binomial Laws on
// Anisotropic Grids", Thomas Deliot and Laurent Belcour, HPG 2023 (Computer Graphics Forum 42(8)).
// Ported from the authors' standalone source (Glints2023.hlsl, supplemental material of the
// paper, https://ggx-research.github.io/publication/2023/06/09/publication-glints.html).
// The archive carries no licence file; check with the authors before shipping.
//
// Engine changes: wrapped in a namespace, the shader globals became arguments (density,
// microfacet roughness) or constants below, array indices cast to int, float result, the footprint's
// ellipse and the binomial's numbers stay finite for any footprint.
// SampleGlints2023NDF replaces D(h) in the light loop; BaseSpecularDistribution in BRDF.hlsli
// calls it. The includer declares GlintNoiseMap: GLINT_NOISE_MAP_SIZE^2 packed uniform and
// gaussian random numbers, see CreateGlintNoiseMap in GPUScene.cpp.

namespace Glints2023
{

static const float m_pi       = 3.141592;
static const float m_i_pi     = 0.318309;
static const float m_i_sqrt_2 = 0.707106;
static const float DEG2RAD    = 0.01745329251;
static const float RAD2DEG    = 57.2957795131;

static const int   GLINT_NOISE_MAP_SIZE        = 512;
static const float GLINT_SCREEN_SPACE_SCALE    = 1.5; // smallest glint in pixels; the authors' recommendation
static const float GLINT_MAX_STRETCH           = 512;  // of a pixel's footprint: its long axis over its short one
static const float GLINT_DENSITY_RANDOMIZATION = 2.0; // spread of flake density across the surface

//=======================================================================================
// TOOLS
//=======================================================================================
float erfinv(float x)
{
	float w, p;
	w = -log((1.0 - x) * (1.0 + x));
	if (w < 5.000000)
	{
		w = w - 2.500000;
		p = 2.81022636e-08;
		p = 3.43273939e-07 + p * w;
		p = -3.5233877e-06 + p * w;
		p = -4.39150654e-06 + p * w;
		p = 0.00021858087 + p * w;
		p = -0.00125372503 + p * w;
		p = -0.00417768164 + p * w;
		p = 0.246640727 + p * w;
		p = 1.50140941 + p * w;
	}
	else
	{
		w = sqrt(w) - 3.000000;
		p = -0.000200214257;
		p = 0.000100950558 + p * w;
		p = 0.00134934322 + p * w;
		p = -0.00367342844 + p * w;
		p = 0.00573950773 + p * w;
		p = -0.0076224613 + p * w;
		p = 0.00943887047 + p * w;
		p = 1.00167406 + p * w;
		p = 2.83297682 + p * w;
	}
	return p * x;
}

float3 sampleNormalDistribution(float3 u, float mu, float sigma)
{
	//return mu + sigma * (sqrt(-2.0 * log(u.x))* cos(2.0 * pi * u.y));
	float x0 = sigma * 1.414213f * erfinv(2.0 * u.x - 1.0) + mu;
	float x1 = sigma * 1.414213f * erfinv(2.0 * u.y - 1.0) + mu;
	float x2 = sigma * 1.414213f * erfinv(2.0 * u.z - 1.0) + mu;
	return float3(x0, x1, x2);
}

float4 sampleNormalDistribution(float4 u, float mu, float sigma)
{
	//return mu + sigma * (sqrt(-2.0 * log(u.x))* cos(2.0 * pi * u.y));
	float x0 = sigma * 1.414213f * erfinv(2.0 * u.x - 1.0) + mu;
	float x1 = sigma * 1.414213f * erfinv(2.0 * u.y - 1.0) + mu;
	float x2 = sigma * 1.414213f * erfinv(2.0 * u.z - 1.0) + mu;
	float x3 = sigma * 1.414213f * erfinv(2.0 * u.w - 1.0) + mu;
	return float4(x0, x1, x2, x3);
}

float3 Pcg3dFloat(uint3 v)
{
	v = v * 1664525u + 1013904223u;

	v.x += v.y * v.z;
	v.y += v.z * v.x;
	v.z += v.x * v.y;

	v ^= v >> 16u;

	v.x += v.y * v.z;
	v.y += v.z * v.x;
	v.z += v.x * v.y;

	return v * (1.0 / 4294967296.0);
}

float HashWithoutSine13(float3 p3)
{
	p3 = frac(p3 * .1031);
	p3 += dot(p3, p3.yzx + 33.33);
	return frac((p3.x + p3.y) * p3.z);
}

// The ellipse of a pixel's footprint on the texture: the way of its long axis and the length of both
void GetGradientEllipse(float2 duvdx, float2 duvdy, out float2 majorDirection, out float majorLength, out float minorLength)
{
	// Eigenvalues of J^T * J, without the difference of large numbers: that went below 0 where the texture is
	// stretched a thousand times, and the pixel was lost
	const float a = duvdx.x * duvdx.x + duvdy.x * duvdy.x;
	const float b = duvdx.x * duvdx.y + duvdy.x * duvdy.y;
	const float d = duvdx.y * duvdx.y + duvdy.y * duvdy.y;

	const float Half  = (a - d) * 0.5;
	const float Root  = sqrt(Half * Half + b * b);
	const float Major = (a + d) * 0.5 + Root;

	majorLength = max(sqrt(Major), 1e-12);
	minorLength = max(abs(duvdx.x * duvdy.y - duvdx.y * duvdy.x) / majorLength, majorLength / GLINT_MAX_STRETCH);

	// Of its two forms the one that doesn't vanish; it points to -x
	const float2 Axis = Half >= 0 ? float2(-Half - Root, -b) : float2(-abs(b), (b < 0 ? 1 : -1) * (Root - Half));
	majorDirection = Root > 0 ? normalize(Axis) : float2(-1, 0);
}

float2 VectorToSlope(float3 v)
{
	return float2(-v.x / v.z, -v.y / v.z);
}

float3 SlopeToVector(float2 s)
{
	float z = 1 / sqrt(s.x * s.x + s.y * s.y + 1);
	float x = s.x * z;
	float y = s.y * z;
	return float3(x, y, z);
}

float2 RotateUV(float2 uv, float rotation, float2 mid)
{
	return float2(
		cos(rotation) * (uv.x - mid.x) + sin(rotation) * (uv.y - mid.y) + mid.x,
		cos(rotation) * (uv.y - mid.y) - sin(rotation) * (uv.x - mid.x) + mid.y
		);
}

float BilinearLerp(float4 values, float2 valuesLerp)
{
	// Values XY = float4(00, 01, 10, 11)
	float resultX = lerp(values.x, values.z, valuesLerp.x);
	float resultY = lerp(values.y, values.w, valuesLerp.x);
	float result = lerp(resultX, resultY, valuesLerp.y);
	return result;
}

float4 BilinearLerpParallel4(float4 values00, float4 values01, float4 values10, float4 values11, float4 valuesLerpX, float4 valuesLerpY)
{
	// Values XY = float4(00, 01, 10, 11)
	float4 resultX = lerp(values00, values10, valuesLerpX);
	float4 resultY = lerp(values01, values11, valuesLerpX);
	float4 result = lerp(resultX, resultY, valuesLerpY);
	return result;
}

float Remap(float s, float a1, float a2, float b1, float b2)
{
	return b1 + (s - a1) * (b2 - b1) / (a2 - a1);
}

float Remap01To(float s, float b1, float b2)
{
	return b1 + s * (b2 - b1);
}

float RemapTo01(float s, float a1, float a2)
{
	return (s - a1) / (a2 - a1);
}

float4 RemapTo01(float4 s, float4 a1, float4 a2)
{
	return (s - a1) / (a2 - a1);
}

float3 GetBarycentricWeights(float2 p, float2 a, float2 b, float2 c)
{
	/*float2 v0 = b - a;
	float2 v1 = c - a;
	float2 v2 = p - a;
	float d00 = dot(v0, v0);
	float d01 = dot(v0, v1);
	float d11 = dot(v1, v1);
	float d20 = dot(v2, v0);
	float d21 = dot(v2, v1);
	float denom = d00 * d11 - d01 * d01;
	float v = (d11 * d20 - d01 * d21) / denom;
	float w = (d00 * d21 - d01 * d20) / denom;
	float u = 1.0 - v - w;
	return float3(u, v, w);*/

	float2 v0 = b - a;
	float2 v1 = c - a;
	float2 v2 = p - a;
	float den = v0.x * v1.y - v1.x * v0.y;
	float v = (v2.x * v1.y - v1.x * v2.y) / den;
	float w = (v0.x * v2.y - v2.x * v0.y) / den;
	float u = 1.0f - v - w;
	return float3(u, v, w);
}

float4 GetBarycentricWeightsTetrahedron(float3 p, float3 v1, float3 v2, float3 v3, float3 v4)
{
	float3 c11 = v1 - v4, c21 = v2 - v4, c31 = v3 - v4, c41 = v4 - p;

	float2 m1 = c31.yz / c31.x;
	float2 c12 = c11.yz - c11.x * m1, c22 = c21.yz - c21.x * m1, c32 = c41.yz - c41.x * m1;

	float4 uvwk = 0.0.rrrr;
	float m2 = c22.y / c22.x;
	uvwk.x = (c32.x * m2 - c32.y) / (c12.y - c12.x * m2);
	uvwk.y = -(c32.x + c12.x * uvwk.x) / c22.x;
	uvwk.z = -(c41.x + c21.x * uvwk.y + c11.x * uvwk.x) / c31.x;
	uvwk.w = 1.0 - uvwk.z - uvwk.y - uvwk.x;

	return uvwk;
}

void UnpackFloat(float input, out float a, out float b)
{
	uint uintInput = asuint(input);
	a = f16tof32(uintInput >> 16);
	b = f16tof32(uintInput);
}

void UnpackFloatParallel4(float4 input, out float4 a, out float4 b)
{
	uint4 uintInput = asuint(input);
	a = f16tof32(uintInput >> 16);
	b = f16tof32(uintInput);
}


//=======================================================================================
// GLINTS TEST NOVEMBER 2022
//=======================================================================================
void CustomRand4Texture(float2 slope, float2 slopeRandOffset, float MicrofacetRoughness, out float4 outUniform, out float4 outGaussian, out float2 slopeLerp)
{
	int2 size = GLINT_NOISE_MAP_SIZE.rr;
	float2 slope2 = abs(slope) / MicrofacetRoughness;
	slope2 = slope2 + (slopeRandOffset * size);
	slopeLerp = frac(slope2);
	int2 slopeCoord = int2(floor(slope2)) % size;

	float4 packedRead = GlintNoiseMap[slopeCoord];
	UnpackFloatParallel4(packedRead, outUniform, outGaussian);
}

float GenerateAngularBinomialValueForSurfaceCell(float4 randB, float4 randG, float2 slopeLerp, float footprintOneHitProba, float binomialSmoothWidth, float footprintMean, float footprintSTD, float microfacetCount)
{
	float4 gating;
	if (binomialSmoothWidth > 0.0000001)
		gating = saturate(RemapTo01(randB, footprintOneHitProba + binomialSmoothWidth, footprintOneHitProba - binomialSmoothWidth));
	else
		gating = randB < footprintOneHitProba;

	float4 gauss = randG * footprintSTD + footprintMean;
	gauss = clamp(floor(gauss), 0, microfacetCount);
	float4 results = gating * (1.0 + gauss);
	float result = BilinearLerp(results, slopeLerp);
	return result;
}

float SampleGlintGridSimplex(float2 uv, uint gridSeed, float2 slope, float footprintArea, float targetNDF, float gridWeight, float LogMicrofacetDensity, float MicrofacetRoughness)
{
	// Get surface space glint simplex grid cell
	const float2x2 gridToSkewedGrid = float2x2(1.0, -0.57735027, 0.0, 1.15470054);
	float2 skewedCoord = mul(gridToSkewedGrid, uv);
	int2 baseId = int2(floor(skewedCoord));
	float3 temp = float3(frac(skewedCoord), 0.0);
	temp.z = 1.0 - temp.x - temp.y;
	float s = step(0.0, -temp.z);
	float s2 = 2.0 * s - 1.0;
	int2 glint0 = baseId + int2(s, s);
	int2 glint1 = baseId + int2(s, 1.0 - s);
	int2 glint2 = baseId + int2(1.0 - s, s);
	float3 barycentrics = float3(-temp.z * s2, s - temp.y * s2, s - temp.x * s2);

	// Generate per surface cell random numbers
	float3 rand0 = Pcg3dFloat(uint3(glint0 + 2147483648, gridSeed)); // TODO : optimize away manual seeds
	float3 rand1 = Pcg3dFloat(uint3(glint1 + 2147483648, gridSeed));
	float3 rand2 = Pcg3dFloat(uint3(glint2 + 2147483648, gridSeed));

	// Get per surface cell per slope cell random numbers
	float4 rand0SlopesB, rand1SlopesB, rand2SlopesB, rand0SlopesG, rand1SlopesG, rand2SlopesG;
	float2 slopeLerp0, slopeLerp1, slopeLerp2;
	CustomRand4Texture(slope, rand0.yz, MicrofacetRoughness, rand0SlopesB, rand0SlopesG, slopeLerp0);
	CustomRand4Texture(slope, rand1.yz, MicrofacetRoughness, rand1SlopesB, rand1SlopesG, slopeLerp1);
	CustomRand4Texture(slope, rand2.yz, MicrofacetRoughness, rand2SlopesB, rand2SlopesG, slopeLerp2);

	// Compute microfacet count with randomization
	float3 logDensityRand = clamp(sampleNormalDistribution(float3(rand0.x, rand1.x, rand2.x), LogMicrofacetDensity.rrr, GLINT_DENSITY_RANDOMIZATION), 0.0, 50.0); // TODO : optimize sampleNormalDist
	float3 microfacetCount = max(0.0.rrr, footprintArea.rrr * exp(logDensityRand));
	float3 microfacetCountBlended = microfacetCount * gridWeight;

	// Compute binomial properties
	float hitProba = min(MicrofacetRoughness * targetNDF, 0.9999); // probability of hitting desired half vector in NDF distribution
	float3 footprintOneHitProba = (1.0 - pow(1.0 - hitProba.rrr, microfacetCountBlended)); // probability of hitting at least one microfacet in footprint
	float3 footprintMean = (microfacetCountBlended - 1.0) * hitProba.rrr; // Expected value of number of hits in the footprint given already one hit
	float3 footprintSTD = sqrt(max(microfacetCountBlended - 1.0, 0.0) * hitProba.rrr * (1.0 - hitProba.rrr)); // Standard deviation of number of hits in the footprint given already one hit
	float3 binomialSmoothWidth = 0.1 * clamp(footprintOneHitProba * 10, 0.0, 1.0) * clamp((1.0 - footprintOneHitProba) * 10, 0.0, 1.0);

	// Generate numbers of reflecting microfacets
	float result0, result1, result2;
	result0 = GenerateAngularBinomialValueForSurfaceCell(rand0SlopesB, rand0SlopesG, slopeLerp0, footprintOneHitProba.x, binomialSmoothWidth.x, footprintMean.x, footprintSTD.x, microfacetCountBlended.x);
	result1 = GenerateAngularBinomialValueForSurfaceCell(rand1SlopesB, rand1SlopesG, slopeLerp1, footprintOneHitProba.y, binomialSmoothWidth.y, footprintMean.y, footprintSTD.y, microfacetCountBlended.y);
	result2 = GenerateAngularBinomialValueForSurfaceCell(rand2SlopesB, rand2SlopesG, slopeLerp2, footprintOneHitProba.z, binomialSmoothWidth.z, footprintMean.z, footprintSTD.z, microfacetCountBlended.z);

	// Interpolate result for glint grid cell
	float3 results = float3(result0, result1, result2) / microfacetCount.xyz;
	float result = dot(results, barycentrics);
	return result;
}

void GetAnisoCorrectingGridTetrahedron(bool centerSpecialCase, inout float thetaBinLerp, float ratioLerp, float lodLerp, out float3 p0, out float3 p1, out float3 p2, out float3 p3)
{
	[branch] if (centerSpecialCase == true) // SPECIAL CASE (no anisotropy, center of blending pattern, different triangulation)
	{
		float3 a = float3(0, 1, 0);
		float3 b = float3(0, 0, 0);
		float3 c = float3(1, 1, 0);
		float3 d = float3(0, 1, 1);
		float3 e = float3(0, 0, 1);
		float3 f = float3(1, 1, 1);
		[branch] if (lodLerp > 1.0 - ratioLerp) // Upper pyramid
		{
			[branch] if (RemapTo01(lodLerp, 1.0 - ratioLerp, 1.0) > thetaBinLerp) // Left-up tetrahedron (a, e, d, f)
			{
				p0 = a; p1 = e; p2 = d; p3 = f;
			}
			else // Right-down tetrahedron (f, e, c, a)
			{
				p0 = f; p1 = e; p2 = c; p3 = a;
			}
		}
		else // Lower tetrahedron (b, a, c, e)
		{
			p0 = b; p1 = a; p2 = c; p3 = e;
		}
	}
	else // NORMAL CASE
	{
		float3 a = float3(0, 1, 0);
		float3 b = float3(0, 0, 0);
		float3 c = float3(0.5, 1, 0);
		float3 d = float3(1, 0, 0);
		float3 e = float3(1, 1, 0);
		float3 f = float3(0, 1, 1);
		float3 g = float3(0, 0, 1);
		float3 h = float3(0.5, 1, 1);
		float3 i = float3(1, 0, 1);
		float3 j = float3(1, 1, 1);
		[branch] if (thetaBinLerp < 0.5 && thetaBinLerp * 2.0 < ratioLerp) // Prism A
		{
			[branch] if (lodLerp > 1.0 - ratioLerp) // Upper pyramid
			{
				[branch] if (RemapTo01(lodLerp, 1.0 - ratioLerp, 1.0) > RemapTo01(thetaBinLerp * 2.0, 0.0, ratioLerp)) // Left-up tetrahedron (a, f, h, g)
				{
					p0 = a; p1 = f; p2 = h; p3 = g;
				}
				else // Right-down tetrahedron (c, a, h, g)
				{
					p0 = c; p1 = a; p2 = h; p3 = g;
				}
			}
			else // Lower tetrahedron (b, a, c, g)
			{
				p0 = b; p1 = a; p2 = c; p3 = g;
			}
		}
		else if (1.0 - ((thetaBinLerp - 0.5) * 2.0) > ratioLerp) // Prism B
		{
			[branch] if (lodLerp < 1.0 - ratioLerp) // Lower pyramid
			{
				[branch] if (RemapTo01(lodLerp, 0.0, 1.0 - ratioLerp) > RemapTo01(thetaBinLerp, 0.5 - (1.0 - ratioLerp) * 0.5, 0.5 + (1.0 - ratioLerp) * 0.5)) // Left-up tetrahedron (b, g, i, c)
				{
					p0 = b; p1 = g; p2 = i; p3 = c;
				}
				else // Right-down tetrahedron (d, b, c, i)
				{
					p0 = d; p1 = b; p2 = c; p3 = i;
				}
			}
			else // Upper tetrahedron (c, g, h, i)
			{
				p0 = c; p1 = g; p2 = h; p3 = i;
			}
		}
		else // Prism C
		{
			[branch] if (lodLerp > 1.0 - ratioLerp) // Upper pyramid
			{
				[branch] if (RemapTo01(lodLerp, 1.0 - ratioLerp, 1.0) > RemapTo01((thetaBinLerp - 0.5) * 2.0, 1.0 - ratioLerp, 1.0)) // Left-up tetrahedron (c, j, h, i)
				{
					p0 = c; p1 = j; p2 = h; p3 = i;
				}
				else // Right-down tetrahedron (e, i, c, j)
				{
					p0 = e; p1 = i; p2 = c; p3 = j;
				}
			}
			else // Lower tetrahedron (d, e, c, i)
			{
				p0 = d; p1 = e; p2 = c; p3 = i;
			}
		}
	}

	return;
}

float SampleGlints2023NDF(float3 localHalfVector, float targetNDF, float maxNDF, float2 uv, float2 duvdx, float2 duvdy, float LogMicrofacetDensity, float MicrofacetRoughness)
{
	// ACCURATE PIXEL FOOTPRINT ELLIPSE
	float2 majorDirection;
	float majorLength, minorLength;
	GetGradientEllipse(duvdx, duvdy, majorDirection, majorLength, minorLength);
	float ellipseRatio = majorLength / minorLength;

	// SHARED GLINT NDF VALUES
	float halfScreenSpaceScaler = GLINT_SCREEN_SPACE_SCALE * 0.5;
	float footprintArea = majorLength * halfScreenSpaceScaler * minorLength * halfScreenSpaceScaler * 4.0;
	float2 slope = localHalfVector.xy; // Orthogrtaphic slope projected grid
	float rescaledTargetNDF = targetNDF / maxNDF;

	// MANUAL LOD COMPENSATION
	float lod = log2(minorLength * halfScreenSpaceScaler);
	float lod0 = (int)lod; //lod >= 0.0 ? (int)(lod) : (int)(lod - 1.0);
	float lod1 = lod0 + 1;
	float divLod0 = pow(2.0, lod0);
	float divLod1 = pow(2.0, lod1);
	float lodLerp = frac(lod);
	float footprintAreaLOD0 = pow(exp2(lod0), 2.0);
	float footprintAreaLOD1 = pow(exp2(lod1), 2.0);

	// MANUAL ANISOTROPY RATIO COMPENSATION
	float ratio0 = max(pow(2.0, (int)log2(ellipseRatio)), 1.0);
	float ratio1 = ratio0 * 2.0;
	float ratioLerp = clamp(Remap(ellipseRatio, ratio0, ratio1, 0.0, 1.0), 0.0, 1.0);

	// MANUAL ANISOTROPY ROTATION COMPENSATION
	float2 v1 = float2(0.0, 1.0);
	float2 v2 = majorDirection;
	float theta = atan2(v1.x * v2.y - v1.y * v2.x, v1.x * v2.x + v1.y * v2.y) * RAD2DEG;
	float thetaGrid = 90.0 / max(ratio0, 2.0);
	float thetaBin = (int)(theta / thetaGrid) * thetaGrid;
	thetaBin = thetaBin + (thetaGrid / 2.0);
	float thetaBin0 = theta < thetaBin ? thetaBin - thetaGrid / 2.0 : thetaBin;
	float thetaBinH = thetaBin0 + thetaGrid / 4.0;
	float thetaBin1 = thetaBin0 + thetaGrid / 2.0;
	float thetaBinLerp = Remap(theta, thetaBin0, thetaBin1, 0.0, 1.0);
	thetaBin0 = thetaBin0 <= 0.0 ? 180.0 + thetaBin0 : thetaBin0;

	// TETRAHEDRONIZATION OF ROTATION + RATIO + LOD GRID
	bool centerSpecialCase = (ratio0.x == 1.0);
	float2 divLods = float2(divLod0, divLod1);
	float2 footprintAreas = float2(footprintAreaLOD0, footprintAreaLOD1);
	float2 ratios = float2(ratio0, ratio1);
	float4 thetaBins = float4(thetaBin0, thetaBinH, thetaBin1, 0.0); // added 0.0 for center singularity case
	float3 tetraA, tetraB, tetraC, tetraD;
	GetAnisoCorrectingGridTetrahedron(centerSpecialCase, thetaBinLerp, ratioLerp, lodLerp, tetraA, tetraB, tetraC, tetraD);
	if (centerSpecialCase == true) // Account for center singularity in barycentric computation
		thetaBinLerp = Remap01To(thetaBinLerp, 0.0, ratioLerp);
	float4 tetraBarycentricWeights = GetBarycentricWeightsTetrahedron(float3(thetaBinLerp, ratioLerp, lodLerp), tetraA, tetraB, tetraC, tetraD); // Compute barycentric coordinates within chosen tetrahedron

	// PREPARE NEEDED ROTATIONS
	tetraA.x *= 2; tetraB.x *= 2; tetraC.x *= 2; tetraD.x *= 2;
	if (centerSpecialCase == true) // Account for center singularity (if center vertex => no rotation)
	{
		tetraA.x = (tetraA.y == 0) ? 3 : tetraA.x;
		tetraB.x = (tetraB.y == 0) ? 3 : tetraB.x;
		tetraC.x = (tetraC.y == 0) ? 3 : tetraC.x;
		tetraD.x = (tetraD.y == 0) ? 3 : tetraD.x;
	}
	// SAMPLE GLINT GRIDS: a real loop, so only one grid's texture fetches are in flight at a time
	// (unrolled, the four grids held the shading pass at its register limit and spilled)
	float3 tetras[4] = { tetraA, tetraB, tetraC, tetraD };
	float sum = 0.0;
	[loop] for (int t = 0; t < 4; t++)
	{
		const float3 tetra = tetras[t];
		const float2 uvRot = RotateUV(uv, thetaBins[(int)tetra.x] * DEG2RAD, 0.0.rr);
		const uint gridSeed = HashWithoutSine13(float3(log2(divLods[(int)tetra.z]), thetaBins[(int)tetra.x] % 360, ratios[(int)tetra.y])) * 4294967296.0;
		sum += SampleGlintGridSimplex(uvRot / divLods[(int)tetra.z] / float2(1.0, ratios[(int)tetra.y]), gridSeed, slope, ratios[(int)tetra.y] * footprintAreas[(int)tetra.z], rescaledTargetNDF, tetraBarycentricWeights[t], LogMicrofacetDensity, MicrofacetRoughness);
	}
	return sum * (1.0 / MicrofacetRoughness) * maxNDF;
}

} // namespace Glints2023

float SampleGlints2023NDF(float3 LocalHalfVector, float TargetNDF, float MaxNDF, float2 UV, float2 Ddx, float2 Ddy, float LogMicrofacetDensity, float MicrofacetRoughness)
{
	return Glints2023::SampleGlints2023NDF(LocalHalfVector, TargetNDF, MaxNDF, UV, Ddx, Ddy, LogMicrofacetDensity, MicrofacetRoughness);
}
