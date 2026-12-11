#pragma once

#include "LightmapSH.hlsli"

// One atlas texel as rasterised from the lightmapped meshes' UV2. Texels no triangle covers
// keep PositionValid.w == 0.
struct LightmapTexel
{
	float4 PositionValid;   // xyz world position, w 1 when covered
	float4 Normal;          // xyz interpolated vertex normal (world)
	float4 TangentSign;     // xyz interpolated vertex tangent (world), w bitangent sign
	float4 GeometricNormal; // xyz triangle normal facing the vertex normal, w world size of a texel
};

// Accumulation per texel, running means packed into 4 float4:
//   [0]  rgb c0, w backface fraction of first hits
//   [1]  rgb c1.x   [2] rgb c1.y   [3] rgb c1.z   (w of 1..3: rgb irradiance / pi at the normal)
// (c0, c1: SH projections of radiance, see LightmapSH.hlsli; full RGB band 1 is kept so the
// stored basis can change without changing the bake. The exact irradiance at the texel normal
// lets the resolve remove L1's truncation error there.)
#define LIGHTMAP_ACCUM_STRIDE 4

struct LightmapAccum
{
	float3 C0;
	float3 C1[3];
	float3 NormalIrradiance; // irradiance / pi at the texel normal
	float  Backface;
};

LightmapAccum LightmapAccumUnpack(float4 V0, float4 V1, float4 V2, float4 V3)
{
	LightmapAccum Accum;
	Accum.C0 = V0.xyz;
	Accum.Backface = V0.w;
	Accum.C1[0] = V1.xyz;
	Accum.C1[1] = V2.xyz;
	Accum.C1[2] = V3.xyz;
	Accum.NormalIrradiance = float3(V1.w, V2.w, V3.w);
	return Accum;
}

LightmapAccum LightmapAccumLoad(StructuredBuffer<float4> Buffer, uint TexelIndex)
{
	const uint Base = TexelIndex * LIGHTMAP_ACCUM_STRIDE;
	return LightmapAccumUnpack(Buffer[Base], Buffer[Base + 1], Buffer[Base + 2], Buffer[Base + 3]);
}

LightmapAccum LightmapAccumLoadRW(RWStructuredBuffer<float4> Buffer, uint TexelIndex)
{
	const uint Base = TexelIndex * LIGHTMAP_ACCUM_STRIDE;
	return LightmapAccumUnpack(Buffer[Base], Buffer[Base + 1], Buffer[Base + 2], Buffer[Base + 3]);
}

void LightmapAccumStore(RWStructuredBuffer<float4> Buffer, uint TexelIndex, LightmapAccum Accum)
{
	const uint Base = TexelIndex * LIGHTMAP_ACCUM_STRIDE;
	Buffer[Base]     = float4(Accum.C0, Accum.Backface);
	Buffer[Base + 1] = float4(Accum.C1[0], Accum.NormalIrradiance.x);
	Buffer[Base + 2] = float4(Accum.C1[1], Accum.NormalIrradiance.y);
	Buffer[Base + 3] = float4(Accum.C1[2], Accum.NormalIrradiance.z);
}
