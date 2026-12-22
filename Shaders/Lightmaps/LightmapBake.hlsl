#pragma pack_matrix(row_major)

// Lightmap bake compute passes, one per MODE:
//   0 clear texels
//   1 rasterise UV2 triangles conservatively: texels within ~half a texel of a triangle
//     take its closest point, so bilinear samples at chart edges read lit texels
//   2 rasterise UV2 triangles exactly (texel centre inside); runs after 1 and wins
//   3 resolve accumulated amplitudes into the atlas texture (alpha 1 = valid texel)
//   4 dilate valid texels into their empty neighbours (alpha 0.5 = filled)
//   5 denoise valid texels: one edge-aware a-trous step, guided by texel normal and position
//   6 emissive triangles: world area and the luminance of their mean emission times it, from
//     which the bake builds the distributions it samples emitters with

// Every mode includes GPUScene (sets 0 and 1): pipeline layouts come from reflection, which
// packs the used sets from 0, so set 2 alone would be bound as set 0.
#include "../GPUScene.hlsli"
#include "../Common.hlsli"
#include "LightmapBakeCommon.hlsli"

#define SET 2

[[vk::push_constant]]
struct _Params
{
	uint  AtlasSize;
	uint  Count;     // triangles (modes 1, 2)
	uint  Step;      // a-trous step in texels (mode 5)
	float BackfaceThreshold; // mode 3: texels with more backface hits are invalid
} Params;

#if MODE == 0 || MODE == 1 || MODE == 2
[[vk::binding(0, SET)]] RWStructuredBuffer<LightmapTexel> Texels;
#else
[[vk::binding(0, SET)]] StructuredBuffer<LightmapTexel> Texels;
#endif

#if MODE == 1 || MODE == 2
[[vk::binding(1, SET)]] StructuredBuffer<uint2> Triangles; // x: GPUScene object id, LOD << 28; y: triangle index in the LOD
#endif

#if MODE == 3
[[vk::binding(1, SET)]] StructuredBuffer<float4> Accumulation;
#endif

#if MODE == 4 || MODE == 5
[[vk::binding(1, SET)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> Input;
#endif

#if MODE >= 3
[[vk::binding(2, SET)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> Output;
#endif

#if MODE == 0

[numthreads(64, 1, 1)]
void main(uint3 Id : SV_DispatchThreadID)
{
	if (Id.x < Params.AtlasSize * Params.AtlasSize)
		Texels[Id.x] = (LightmapTexel)0;
}

#elif MODE == 1 || MODE == 2

float Cross2(float2 A, float2 B)
{
	return A.x * B.y - A.y * B.x;
}

// Barycentrics of the point of triangle P closest to C (clamped onto the triangle).
float3 ClosestPointBarycentrics(float2 C, float2 P0, float2 P1, float2 P2, out float Distance)
{
	const float Area = Cross2(P1 - P0, P2 - P0);
	float3 Bary = float3(Cross2(P1 - C, P2 - C), Cross2(P2 - C, P0 - C), Cross2(P0 - C, P1 - C)) / Area;
	if (all(Bary >= 0.0))
	{
		Distance = 0.0;
		return Bary;
	}

	// Closest point over the three edges.
	Distance = 1e30;
	float3 Best = Bary;
	const float2 P[3] = { P0, P1, P2 };
	[unroll]
	for (int Edge = 0; Edge < 3; Edge++)
	{
		const float2 A = P[Edge];
		const float2 B = P[(Edge + 1) % 3];
		const float2 AB = B - A;
		const float T = saturate(dot(C - A, AB) / max(dot(AB, AB), 1e-12));
		const float D = length(A + AB * T - C);
		if (D < Distance)
		{
			Distance = D;
			Best = 0.0;
			Best[Edge] = 1.0 - T;
			Best[(Edge + 1) % 3] = T;
		}
	}
	return Best;
}

[numthreads(64, 1, 1)]
void main(uint3 Id : SV_DispatchThreadID)
{
	if (Id.x >= Params.Count)
		return;

	const uint ObjectId = Triangles[Id.x].x & 0x0FFFFFFF;
	const uint Triangle = Triangles[Id.x].y;
	const GPUSceneMeshCompact Mesh = GPUScene::GPUSceneMeshes[ObjectId];

	float3x3 NormalMatrix = (float3x3)0;
	NormalMatrix[0] = Mesh.NormalMatrix[0].xyz;
	NormalMatrix[1] = Mesh.NormalMatrix[1].xyz;
	NormalMatrix[2] = Mesh.NormalMatrix[2].xyz;

	float2 P[3];
	float3 World[3];
	float3 Normal[3];
	float3 Tangent[3];
	float TangentSign = 1.0;
	const MeshTriangle MeshTri = LoadMeshTriangle(GPUScene::GPUSceneScene[0].GeometryPool, Mesh.Geometry, Triangles[Id.x].x >> 28, Triangle);
	[unroll]
	for (int k = 0; k < 3; k++)
	{
		const GPUScene::Vertex V = GPUScene::FetchVertex(MeshTri, k);
		P[k]       = (V.UV2 * Mesh.LightmapScaleOffset.xy + Mesh.LightmapScaleOffset.zw) * Params.AtlasSize;
		World[k]   = mul(Mesh.Transform, float4(V.Position, 1)).xyz;
		// Same transforms as the GBuffer vertex shader, so the sampling frame matches its normal.
		Normal[k]  = normalize(mul(NormalMatrix, V.Normal));
		Tangent[k] = normalize(mul(NormalMatrix, V.TangentAndSign.xyz));
		if (k == 0)
			TangentSign = V.TangentAndSign.w >= 0.0 ? 1.0 : -1.0;
	}

	const float UVArea = abs(Cross2(P[1] - P[0], P[2] - P[0])) * 0.5;
	const float3 Cross = cross(World[1] - World[0], World[2] - World[0]);
	const float WorldArea = length(Cross) * 0.5;
	if (UVArea < 1e-8 || WorldArea < 1e-12)
		return;

	float3 GeometricNormal = Cross / (2.0 * WorldArea);
	if (dot(GeometricNormal, Normal[0] + Normal[1] + Normal[2]) < 0.0)
		GeometricNormal = -GeometricNormal;
	const float TexelWorldSize = sqrt(WorldArea / UVArea);

	const float Margin = MODE == 1 ? 1.0 : 0.0;
	const int2 Lo = clamp(int2(floor(min(P[0], min(P[1], P[2])) - Margin)), 0, int(Params.AtlasSize) - 1);
	const int2 Hi = clamp(int2(ceil(max(P[0], max(P[1], P[2])) + Margin)), 0, int(Params.AtlasSize) - 1);

	for (int Y = Lo.y; Y <= Hi.y; Y++)
	{
		for (int X = Lo.x; X <= Hi.x; X++)
		{
			const float2 Centre = float2(X, Y) + 0.5;
			float Distance;
			const float3 Bary = ClosestPointBarycentrics(Centre, P[0], P[1], P[2], Distance);

#if MODE == 1
			if (Distance > 0.75)
				continue;
#else
			if (Distance > 0.0)
				continue;
#endif

			LightmapTexel Out;
			Out.PositionValid   = float4(World[0] * Bary.x + World[1] * Bary.y + World[2] * Bary.z, 1.0);
			Out.Normal          = float4(normalize(Normal[0] * Bary.x + Normal[1] * Bary.y + Normal[2] * Bary.z), 0.0);
			Out.TangentSign     = float4(Tangent[0] * Bary.x + Tangent[1] * Bary.y + Tangent[2] * Bary.z, TangentSign);
			Out.GeometricNormal = float4(GeometricNormal, TexelWorldSize);
			Texels[Y * Params.AtlasSize + X] = Out;
		}
	}
}

#elif MODE == 3

[numthreads(8, 8, 1)]
void main(uint3 Id : SV_DispatchThreadID)
{
	if (any(Id.xy >= Params.AtlasSize))
		return;

	const uint TexelIndex = Id.y * Params.AtlasSize + Id.x;
	const LightmapAccum Accum = LightmapAccumLoad(Accumulation, TexelIndex);
	const bool Valid = Texels[TexelIndex].PositionValid.w > 0.5 && Accum.Backface <= Params.BackfaceThreshold;

	// Band 0 of irradiance / pi, and the luminance band 1 direction relative to it.
	float3 Band0 = Accum.C0 * LightmapSHY0;
	Band0 = all(isfinite(Band0)) ? max(Band0, 0.0) : 0.0;
	const float3 Luma = float3(0.2126, 0.7152, 0.0722);
	float3 Band1 = float3(dot(Accum.C1[0], Luma), dot(Accum.C1[1], Luma), dot(Accum.C1[2], Luma));
	const float Band0Luma = dot(Band0, Luma);
	float3 Direction = Band0Luma > 1e-8 ? Band1 * ((2.0 / 3.0) * LightmapSHY1 / Band0Luma) : 0.0;
	Direction = all(isfinite(Direction)) ? Direction : 0.0;
	const float Length = length(Direction);
	if (Length > LightmapSHMaxDirection)
		Direction *= LightmapSHMaxDirection / Length;

	// L1 truncation loses up to ~20% at the normal for peaked lighting (a bright zenith, one
	// strong light). The bake also measured the exact irradiance there, so rescale band 0 to
	// reproduce it at the vertex normal; band 1 then only carries the change for normal maps.
	const float NormalScale = 1.0 + dot(Direction, normalize(Texels[TexelIndex].Normal.xyz));
	if (NormalScale > 0.05)
	{
		const float3 Exact = Accum.NormalIrradiance;
		if (all(isfinite(Exact)))
			Band0 = max(Exact, 0.0) / NormalScale;
	}

	Output[LightmapSHTileOffset(0, Params.AtlasSize) + Id.xy] = Valid ? float4(Band0, 1.0) : 0.0;
	Output[LightmapSHTileOffset(1, Params.AtlasSize) + Id.xy] = Valid ? float4(LightmapSHEncodeDirection(Direction), 1.0) : 0.0;
}

#elif MODE == 4

[numthreads(8, 8, 1)]
void main(uint3 Id : SV_DispatchThreadID)
{
	if (any(Id.xy >= Params.AtlasSize))
		return;

	if (Input[Id.xy].a > 0.0)
	{
		[unroll]
		for (uint Tile = 0; Tile < LIGHTMAP_SH_TILES; Tile++)
		{
			const uint2 Offset = LightmapSHTileOffset(Tile, Params.AtlasSize);
			Output[Offset + Id.xy] = Input[Offset + Id.xy];
		}
		return;
	}

	float3 Sum[LIGHTMAP_SH_TILES];
	[unroll]
	for (uint Tile = 0; Tile < LIGHTMAP_SH_TILES; Tile++)
		Sum[Tile] = 0.0;

	float Count = 0.0;
	for (int Y = -1; Y <= 1; Y++)
	{
		for (int X = -1; X <= 1; X++)
		{
			const int2 Neighbour = int2(Id.xy) + int2(X, Y);
			if (any(Neighbour < 0) || any(Neighbour >= int(Params.AtlasSize)) || Input[Neighbour].a <= 0.0)
				continue;

			[unroll]
			for (uint Tile = 0; Tile < LIGHTMAP_SH_TILES; Tile++)
				Sum[Tile] += Input[LightmapSHTileOffset(Tile, Params.AtlasSize) + uint2(Neighbour)].rgb;
			Count += 1.0;
		}
	}

	[unroll]
	for (uint Tile = 0; Tile < LIGHTMAP_SH_TILES; Tile++)
	{
		Output[LightmapSHTileOffset(Tile, Params.AtlasSize) + Id.xy] = Count > 0.0 ? float4(Sum[Tile] / Count, 0.5) : 0.0;
	}
}

#elif MODE == 5

[numthreads(8, 8, 1)]
void main(uint3 Id : SV_DispatchThreadID)
{
	if (any(Id.xy >= Params.AtlasSize))
		return;

	const LightmapTexel Centre = Texels[Id.y * Params.AtlasSize + Id.x];
	if (Input[Id.xy].a < 1.0)
	{
		[unroll]
		for (uint Tile = 0; Tile < LIGHTMAP_SH_TILES; Tile++)
		{
			const uint2 Offset = LightmapSHTileOffset(Tile, Params.AtlasSize);
			Output[Offset + Id.xy] = Input[Offset + Id.xy];
		}
		return;
	}

	// B3-spline a-trous kernel; neighbours must face the same way and lie on the surface
	// near the centre, which also keeps unrelated charts that are adjacent in the atlas apart.
	const float Kernel[3] = { 3.0 / 8.0, 1.0 / 4.0, 1.0 / 16.0 };
	const float Sigma = max(Centre.GeometricNormal.w, 1e-4) * Params.Step * 1.5;

	float3 Sum[LIGHTMAP_SH_TILES];
	[unroll]
	for (uint Tile = 0; Tile < LIGHTMAP_SH_TILES; Tile++)
		Sum[Tile] = 0.0;
	float WeightSum = 0.0;

	for (int Y = -2; Y <= 2; Y++)
	{
		for (int X = -2; X <= 2; X++)
		{
			const int2 Neighbour = int2(Id.xy) + int2(X, Y) * int(Params.Step);
			if (any(Neighbour < 0) || any(Neighbour >= int(Params.AtlasSize)) || Input[Neighbour].a < 1.0)
				continue;

			const LightmapTexel Other = Texels[Neighbour.y * Params.AtlasSize + Neighbour.x];
			const float NormalWeight = pow(saturate(dot(Centre.Normal.xyz, Other.Normal.xyz)), 32.0);
			const float3 Offset = Other.PositionValid.xyz - Centre.PositionValid.xyz;
			const float PlaneDistance = abs(dot(Offset, Centre.GeometricNormal.xyz));
			const float PositionWeight = exp(-dot(Offset, Offset) / (2.0 * Sigma * Sigma)) * exp(-PlaneDistance / (0.25 * Sigma));
			const float Weight = Kernel[abs(X)] * Kernel[abs(Y)] * NormalWeight * PositionWeight;
			if (Weight <= 1e-6)
				continue;

			[unroll]
			for (uint Tile = 0; Tile < LIGHTMAP_SH_TILES; Tile++)
				Sum[Tile] += Input[LightmapSHTileOffset(Tile, Params.AtlasSize) + uint2(Neighbour)].rgb * Weight;
			WeightSum += Weight;
		}
	}

	[unroll]
	for (uint Tile = 0; Tile < LIGHTMAP_SH_TILES; Tile++)
	{
		const uint2 Offset = LightmapSHTileOffset(Tile, Params.AtlasSize);
		Output[Offset + Id.xy] = WeightSum > 0.0 ? float4(Sum[Tile] / WeightSum, 1.0) : Input[Offset + Id.xy];
	}
}

#endif
