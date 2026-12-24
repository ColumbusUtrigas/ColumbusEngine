#pragma pack_matrix(row_major)

// Rays of the water bake, see Graphics/WaterMap.h.
// Mode 0: a WaterTexel each.
//         Depths below 0: WATER_NONE where there is no water, WATER_INSIDE in a rock or a pillar, else the
//         ground is above the water by as much.  WATER_BOTTOMLESS without a bed.
// Mode 1: float, how far it is over the water to land, the mean of all ways, metres; -1 where it isn't wet.
// Leaves and other cut out things are no land: these rays skip what isn't opaque.

struct WaterTexel
{
	float  Level;
	float  Depth;
	float2 Flow; // where the mesh says that it flows: x and z, m/s
	float  Own;  // 1: it is Params.Object, 0: another piece
};

struct RayPayload
{
	float  Distance; // -1: nothing hit
	bool   Front;
	bool   FindFlow;
	float2 Flow;
	uint   Object;
};

#include "GPUScene.hlsli"

#define WATER_INSIDE     -2000.0
#define WATER_NONE       -3000.0
#define WATER_BOTTOMLESS 10000.0

#ifdef RAYGEN_SHADER

[[vk::binding(0, 2)]] RaytracingAccelerationStructure SceneTLAS;

[[vk::push_constant]]
struct _Params
{
	uint64_t Output;
	float2   Origin;  // of the first texel's middle, x and z
	float    Spacing;
	uint     Width;
	float    Top;     // above all of the water
	float    Height;  // from there down past it
	float    Level;   // of flat water
	uint     Flat;    // the water is at Level everywhere: an ocean
	uint     Mode;
	uint     Object;  // the water's
} Params;

RayPayload Trace(float3 Origin, float3 Direction, float Distance, uint Mask, bool FindFlow = false)
{
	RayDesc Ray;
	Ray.Origin    = Origin;
	Ray.Direction = Direction;
	Ray.TMin      = 0;
	Ray.TMax      = Distance;
	RayPayload Payload;
	Payload.Distance = -1;
	Payload.Front    = true;
	Payload.FindFlow = FindFlow;
	Payload.Flow     = 0;
	Payload.Object   = 0;
	TraceRay(SceneTLAS, RAY_FLAG_CULL_NON_OPAQUE, Mask, 0, 0, 0, Ray, Payload);
	return Payload;
}

float3 Around(int Index, int Count)
{
	float Sin, Cos;
	sincos((Index + 0.37) * 6.2831853 / Count, Sin, Cos);
	return float3(Cos, 0, Sin);
}

WaterTexel MakeWaterTexel(float Level, float Depth, float2 Flow, float Own)
{
	WaterTexel Result;
	Result.Level = Level;
	Result.Depth = Depth;
	Result.Flow  = Flow;
	Result.Own   = Own;
	return Result;
}

WaterTexel FindWater(float2 Position)
{
	float  Level = Params.Level;
	float2 Flow  = 0;
	float  Own   = 1;
	if (!Params.Flat)
	{
		const RayPayload Water = Trace(float3(Position.x, Params.Top, Position.y), float3(0, -1, 0), Params.Height, RT_INSTANCE_MASK_WATER, true);
		if (Water.Distance < 0)
		{
			return MakeWaterTexel(0, WATER_NONE, 0, 0);
		}
		Level = Params.Top - Water.Distance;
		Flow  = Water.Flow;
		Own   = Water.Object == Params.Object ? 1 : 0;
	}

	// What is seen from behind is around us: the ground above, or a rock, or a pillar open at the top
	const float3     At = float3(Position.x, Level, Position.y);
	const RayPayload Up = Trace(At, float3(0, 1, 0), 1000, RT_INSTANCE_MASK_VISIBLE);
	if (Up.Distance >= 0 && !Up.Front)
	{
		return MakeWaterTexel(Level, -max(Up.Distance, 0.001), Flow, Own);
	}
	const RayPayload Down = Trace(At, float3(0, -1, 0), 2000, RT_INSTANCE_MASK_VISIBLE);
	if (Down.Distance >= 0 && !Down.Front)
	{
		return MakeWaterTexel(Level, WATER_INSIDE, Flow, Own);
	}
	int Behind = 0;
	for (int i = 0; i < 8; i++)
	{
		const RayPayload Side = Trace(At, Around(i, 8), 40, RT_INSTANCE_MASK_VISIBLE);
		Behind += Side.Distance >= 0 && !Side.Front ? 1 : 0;
	}
	if (Behind >= 5)
	{
		return MakeWaterTexel(Level, WATER_INSIDE, Flow, Own);
	}
	return MakeWaterTexel(Level, Down.Distance < 0 ? WATER_BOTTOMLESS : Down.Distance, Flow, Own);
}

[shader("raygeneration")]
void RayGen()
{
	const uint2  Texel    = DispatchRaysIndex().xy;
	const uint   Index    = Texel.y * Params.Width + Texel.x;
	const float2 Position = Params.Origin + Texel * Params.Spacing;
	const WaterTexel Water = FindWater(Position);
	if (Params.Mode == 0)
	{
		vk::RawBufferStore<WaterTexel>(Params.Output + Index * 20, Water, 4);
		return;
	}

	float Open = -1;
	if (Water.Depth >= 0)
	{
		const int Ways = 32;
		Open = 0;
		for (int i = 0; i < Ways; i++)
		{
			// further than this is the sky's dome, or as good as open sea
			const RayPayload Side = Trace(float3(Position.x, Water.Level + 0.5, Position.y), Around(i, Ways), 10000, RT_INSTANCE_MASK_VISIBLE);
			Open += (Side.Distance < 0 ? 300000.0 : Side.Distance) / Ways;
		}
	}
	vk::RawBufferStore<float>(Params.Output + Index * 4, Open, 4);
}

#endif

[shader("miss")]
void Miss(inout RayPayload Payload)
{
	Payload.Distance = -1;
}

[shader("closesthit")]
void ClosestHit(inout RayPayload Payload, BuiltInTriangleIntersectionAttributes Attributes)
{
	Payload.Distance = RayTCurrent();
	Payload.Front    = HitKind() == HIT_KIND_TRIANGLE_FRONT_FACE;
	Payload.Object   = InstanceID();
	if (!Payload.FindFlow)
	{
		return;
	}

	// Downstream is where U grows
	const GPUSceneMeshCompact Mesh = GPUScene::GPUSceneMeshes[NonUniformResourceIndex(InstanceID())];
	const MeshTriangle        Triangle = GPUScene::LoadHitTriangle(Mesh, PrimitiveIndex());
	const GPUScene::Vertex    A = GPUScene::FetchVertex(Triangle, 0), B = GPUScene::FetchVertex(Triangle, 1), C = GPUScene::FetchVertex(Triangle, 2);
	const float3 AB = mul((float3x3)Mesh.Transform, B.Position - A.Position), AC = mul((float3x3)Mesh.Transform, C.Position - A.Position);
	const float2 UvAB = B.UV - A.UV, UvAC = C.UV - A.UV;
	const float  Area = UvAB.x * UvAC.y - UvAC.x * UvAB.y;
	const float3 Along = (AB * UvAC.y - AC * UvAB.y) * (Area < 0 ? -1 : 1);
	if (dot(Along.xz, Along.xz) > 1e-12)
	{
		Payload.Flow = normalize(Along.xz) * GPUScene::LoadWater(Mesh).Flow;
	}
}
