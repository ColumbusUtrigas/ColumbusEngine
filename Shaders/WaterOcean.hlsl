#pragma pack_matrix(row_major)

// The ocean's vertices, see Graphics/RenderPasses/Water.cpp: rings of a square grid around the camera, each with
// cells twice as big as the last, moved by the waves. Triangles never change, only where the vertices are.
// OCEAN_PASS 0: how steep its waves are, for all of them. 1: the vertices.
//
// A ring is centred on the camera in steps of two of its cells, so a vertex stays on the same water while
// the camera moves. The hole for the ring inside is one cell wider than that ring, which sits in either
// corner of it; two strips fill the rest. Towards its edge every other vertex slides onto the next one,
// so that a ring ends with the vertices the next one has.

#include "GPUScene.hlsli"
#include "Water.hlsli"

[[vk::binding(0, 2)]] Texture2DArray<float4> Shape;
[[vk::binding(1, 2)]] Texture2DArray<float4> PreviousShape;
[[vk::binding(2, 2)]] SamplerState           WaveSampler;

[[vk::push_constant]]
struct _Params
{
	uint64_t Slot;
	uint   ObjectId;
	uint   Grid; // cells along a ring's side
	float4 Bounds; // of the ocean: least x and z, greatest x and z
	float  Level;
	uint   VertexCount;
	float  PreviousTime;
	uint   HasPrevious;
} Parameters;

#if OCEAN_PASS == 0

[numthreads(1, 1, 1)]
void main()
{
	const SeaState Sea = FindSeaState(GPUScene::GPUSceneMeshes[Parameters.ObjectId]);
	vk::RawBufferStore<float4>(Parameters.Slot, Sea.Steepness, 16);
	vk::RawBufferStore<float4>(Parameters.Slot + 16, float4(Sea.Peak, Sea.Height, 0, 0), 16);
}

#else

// Where a ring is centred, in its cells
int2 RingCentre(int Ring, float2 Camera)
{
	return (int2)floor(Camera / (OCEAN_CELL * 2 * (1u << Ring))) * 2;
}

float2 VertexAtRest(uint Index, float2 Camera)
{
	const int  Grid    = Parameters.Grid;
	const int  Half    = Grid / 2;
	const int  Hole    = Grid / 4;
	const uint Squares = (Grid + 1) * (Grid + 1);
	const uint PerRing = Parameters.VertexCount / OCEAN_RINGS;
	const int  Ring    = Index / PerRing;
	const uint Local   = Index % PerRing;
	const float Size   = OCEAN_CELL * (1u << Ring);
	const int2 Centre  = RingCentre(Ring, Camera);

	int2 At;
	if (Local < Squares)
	{
		At = int2(Local % (Grid + 1), Local / (Grid + 1)) - Half;
		if (Ring == OCEAN_RINGS - 1 && any(abs(At) == Half))
		{
			return Camera + select(abs(At) == Half, sign(At) * 300000.0, 0) + select(abs(At) == Half, 0, (Centre + At) * Size - Camera); // to the horizon
		}
	}
	else
	{
		const int2 Inner = Ring > 0 ? RingCentre(Ring - 1, Camera) / 2 - Centre : 0; // 0 or 1
		const int  Strip = Local - Squares;
		const int  Long  = 2 * Hole + 2;
		if (Strip < 2 * Long)
		{
			At = int2((Inner.x == 0 ? Hole : -Hole) + Strip / Long, Strip % Long - Hole);
		}
		else
		{
			const int Short = 2 * Hole + 1;
			At = int2((Strip - 2 * Long) % Short - Hole + Inner.x, (Inner.y == 0 ? Hole : -Hole) + (Strip - 2 * Long) / Short);
		}
	}

	const int2   Cell  = Centre + At;
	const float2 Away  = abs(Cell * Size - Camera) / Size;
	const float  Slide = smoothstep(Half * 0.75, Half - 2, max(Away.x, Away.y));
	return (Cell - (Cell & 1) * Slide) * Size;
}

[numthreads(64, 1, 1)]
void main(uint3 Id : SV_DispatchThreadID)
{
	const uint Index = Id.x;
	if (Index >= Parameters.VertexCount)
	{
		return;
	}

	const GPUSceneStruct Scene  = GPUScene::GPUSceneScene[0];
	const float2         Camera = Scene.CameraCur.CameraPosition.xz;
	const float2         Rest   = clamp(VertexAtRest(Index, Camera), Parameters.Bounds.xy, Parameters.Bounds.zw);

	// By the place, not the ring: where two meet both must find the same
	const float2 Away = abs(Rest - Camera);
	const float  Cell = max(OCEAN_CELL, max(Away.x, Away.y) * 4 / Parameters.Grid);

	const GPUSceneMeshCompact Mesh = GPUScene::GPUSceneMeshes[Parameters.ObjectId];
	const WaterMaterial Material = LoadWaterMaterial(Mesh.MaterialId());
	const SeaState      Sea      = LoadSeaState(Parameters.Slot);
	const WaterPlace    Place    = FindWaterPlace(Mesh, Rest, 1e6);
	const float3        Offset   = EvaluateOceanOffset(Shape, WaveSampler, LocalSteepness(Material, Sea, Place, Rest, 0, Scene.Time), Rest, Cell) + EvaluateShoreWave(Place, Sea, Rest, Scene.Time, Cell).Offset;
	float3 Motion = 0;
	if (Parameters.HasPrevious)
	{
		Motion = Offset - EvaluateOceanOffset(PreviousShape, WaveSampler, LocalSteepness(Material, Sea, Place, Rest, 0, Parameters.PreviousTime), Rest, Cell) - EvaluateShoreWave(Place, Sea, Rest, Parameters.PreviousTime, Cell).Offset;
	}
	const float Level = Parameters.Level;

	const uint64_t Vertices = Parameters.Slot + OCEAN_SLOT_HEADER;
	const uint3    Halves   = f32tof16(Motion);
	vk::RawBufferStore<float4>(Vertices + (uint64_t)Index * 16, float4(float3(Rest.x, Level, Rest.y) + Offset, 1), 16);
	vk::RawBufferStore<uint4>(Vertices + (uint64_t)(Parameters.VertexCount + Index) * 16, uint4(asuint(Rest), Halves.x | (Halves.y << 16), Halves.z), 16);
}

#endif
