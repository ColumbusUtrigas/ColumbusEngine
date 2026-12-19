#pragma pack_matrix(row_major)

// Procedural foliage placement, see Graphics/Foliage.h.
//
// Generate (FINALIZE 0): one dispatch per layer, one thread per cell of a world-aligned grid around the
// camera (cell size 1 / sqrt(density)). Each cell holds one candidate, jittered inside it and seeded
// from the cell's world coordinates, so the same spot always grows the same clump. A candidate lives
// when it lies on captured ground inside the volume, the slope allows it, it is within its own fade
// distance and in the view frustum; it is appended to its layer's slice of the instance buffer.
//
// Finalize (FINALIZE 1): one thread per prototype (a primitive of a layer's mesh) writes its indexed
// indirect draw: all of its layer's instances.

#include "../GPUScene.hlsli"

[[vk::binding(0, 2)]] RWByteAddressBuffer Counters; // u32 per layer: candidates that lived

#if FINALIZE

[[vk::binding(1, 2)]] RWByteAddressBuffer Args; // VkDrawIndexedIndirectCommand per prototype

[[vk::push_constant]]
struct _Params
{
	uint     DrawCount;
	uint     _Pad;
	uint64_t Prototypes;
} Parameters;

[numthreads(64, 1, 1)]
void main(uint3 dtid : SV_DispatchThreadID)
{
	const uint Draw = dtid.x;
	if (Draw >= Parameters.DrawCount)
		return;

	const uint64_t Prototype = Parameters.Prototypes + uint64_t(Draw) * 64;
	const uint IndexCount = vk::RawBufferLoad<uint>(Prototype + 44);
	const uint Layer      = vk::RawBufferLoad<uint>(Prototype + 48);
	const uint Capacity   = vk::RawBufferLoad<uint>(Prototype + 52);

	const uint Lived = Counters.Load(Layer * 4);
	Args.Store(Draw * 20 + 0,  IndexCount);
	Args.Store(Draw * 20 + 4,  min(Lived, Capacity));
	Args.Store(Draw * 20 + 8,  0); // first index
	Args.Store(Draw * 20 + 12, 0); // vertex offset
	Args.Store(Draw * 20 + 16, 0); // first instance: the vertex shader adds the slice's base
}

#else

[[vk::push_constant]]
struct _Params
{
	int2     CellOrigin;
	uint2    CellCount;
	float    CellSize;
	uint     Seed;
	uint     Volume;
	uint     Layer;
	float    ScaleMin, ScaleMax, CosMaxSlope, AlignToGround;
	float    FadeStart, FadeEnd, ShrinkDistance, Keep;
	float4   Bounds; // mesh bounding sphere at scale 1: xyz centre, w radius
	uint     InstanceBase;
	uint     InstanceCapacity;
	uint     GroupsX;
	uint     _Pad;
	uint64_t Instances;
	uint64_t Volumes;
} Parameters;

uint HashPCG(uint V)
{
	const uint State = V * 747796405u + 2891336453u;
	const uint Word  = ((State >> ((State >> 28u) + 4u)) ^ State) * 277803737u;
	return (Word >> 22u) ^ Word;
}

float HashToFloat(uint H)
{
	return float(H >> 8) * (1.0 / 16777216.0);
}

struct FoliageVolume
{
	float4x4 LocalToWorld;
	float4x4 WorldToLocal;
	uint64_t Heights;
	uint2    Size;
	float3   BoxSize;
};

FoliageVolume LoadVolume(uint Index)
{
	const uint64_t A = Parameters.Volumes + uint64_t(Index) * 160;
	FoliageVolume V;
	V.LocalToWorld = float4x4(vk::RawBufferLoad<float4>(A + 0, 16), vk::RawBufferLoad<float4>(A + 16, 16), vk::RawBufferLoad<float4>(A + 32, 16), vk::RawBufferLoad<float4>(A + 48, 16));
	V.WorldToLocal = float4x4(vk::RawBufferLoad<float4>(A + 64, 16), vk::RawBufferLoad<float4>(A + 80, 16), vk::RawBufferLoad<float4>(A + 96, 16), vk::RawBufferLoad<float4>(A + 112, 16));
	V.Heights      = vk::RawBufferLoad<uint64_t>(A + 128, 8);
	V.Size         = vk::RawBufferLoad<uint2>(A + 136, 8);
	V.BoxSize      = vk::RawBufferLoad<float4>(A + 144, 16).xyz;
	return V;
}

// u16 height of a texel, 0 where there is no ground
uint LoadHeight(FoliageVolume V, uint2 Texel)
{
	const uint Byte = (Texel.y * V.Size.x + Texel.x) * 2u;
	const uint Pair = vk::RawBufferLoad<uint>(V.Heights + (Byte & ~3u), 4);
	return (Byte & 2u) ? (Pair >> 16) : (Pair & 0xFFFFu);
}

float4 QuatMul(float4 A, float4 B)
{
	return float4(A.w * B.xyz + B.w * A.xyz + cross(A.xyz, B.xyz), A.w * B.w - dot(A.xyz, B.xyz));
}

uint PackSnorm16x2(float2 V)
{
	const int2 I = int2(round(clamp(V, -1.0, 1.0) * 32767.0));
	return (uint(I.x) & 0xFFFFu) | (uint(I.y) << 16);
}

[numthreads(64, 1, 1)]
void main(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID)
{
	const uint Index = (gid.y * Parameters.GroupsX + gid.x) * 64u + gtid.x;
	if (Index >= Parameters.CellCount.x * Parameters.CellCount.y)
		return;

	const int2 Cell = Parameters.CellOrigin + int2(Index % Parameters.CellCount.x, Index / Parameters.CellCount.x);

	uint H = HashPCG(uint(Cell.x) * 73856093u ^ HashPCG(uint(Cell.y) * 19349663u ^ Parameters.Seed));
	const float JitterX = HashToFloat(H); H = HashPCG(H);
	const float JitterZ = HashToFloat(H); H = HashPCG(H);
	const float Yaw     = HashToFloat(H) * 6.28318530718; H = HashPCG(H);
	const float ScaleR  = HashToFloat(H); H = HashPCG(H);
	const float FadeR   = HashToFloat(H); H = HashPCG(H);
	const float KeepR   = HashToFloat(H);

	if (KeepR >= Parameters.Keep)
		return;

	const FoliageVolume V = LoadVolume(Parameters.Volume);

	// The world XZ point, at the volume's centre height, in the volume: the box is expected to be
	// upright (yaw only), so local X/Z don't depend on the height used.
	const float2 WorldXZ = (float2(Cell) + float2(JitterX, JitterZ)) * Parameters.CellSize;
	const float3 Centre  = float3(V.LocalToWorld[0].w, V.LocalToWorld[1].w, V.LocalToWorld[2].w);
	const float3 Local   = mul(V.WorldToLocal, float4(WorldXZ.x, Centre.y, WorldXZ.y, 1)).xyz;
	if (abs(Local.x) > 0.5 || abs(Local.z) > 0.5)
		return;

	// Bilinear height: every tap must be ground
	const float2 TexelPos = (Local.xz + 0.5) * float2(V.Size) - 0.5;
	const int2   Base     = clamp(int2(floor(TexelPos)), 0, int2(V.Size) - 2);
	const float2 F        = saturate(TexelPos - float2(Base));
	const uint H00 = LoadHeight(V, uint2(Base));
	const uint H10 = LoadHeight(V, uint2(Base) + uint2(1, 0));
	const uint H01 = LoadHeight(V, uint2(Base) + uint2(0, 1));
	const uint H11 = LoadHeight(V, uint2(Base) + uint2(1, 1));
	if (H00 == 0 || H10 == 0 || H01 == 0 || H11 == 0)
		return;

	const float4 Hs = float4(H00, H10, H01, H11) * (1.0 / 65535.0); // 0 bottom face .. 1 top face
	const float  LocalHeight = lerp(lerp(Hs.x, Hs.y, F.x), lerp(Hs.z, Hs.w, F.x), F.y);

	// Ground normal in the box's metric frame (metres along its axes)
	const float2 Texel = V.BoxSize.xz / float2(V.Size);
	const float  DhDx  = ((Hs.y - Hs.x) + (Hs.w - Hs.z)) * 0.5 * V.BoxSize.y / Texel.x;
	const float  DhDz  = ((Hs.z - Hs.x) + (Hs.w - Hs.y)) * 0.5 * V.BoxSize.y / Texel.y;
	const float3 GroundLocal = normalize(float3(-DhDx, 1, -DhDz));
	if (GroundLocal.y < Parameters.CosMaxSlope)
		return;

	const float3 Position = mul(V.LocalToWorld, float4(Local.x, LocalHeight - 0.5, Local.z, 1)).xyz;

	// Fade: each clump has its own distance between FadeStart and FadeEnd, and shrinks before it
	const float3 Camera   = GPUScene::GPUSceneScene[0].CameraCur.CameraPosition.xyz;
	const float  Distance = length(Position - Camera);
	const float  Limit    = lerp(Parameters.FadeStart, Parameters.FadeEnd, FadeR);
	if (Distance >= Limit)
		return;
	const float Scale = lerp(Parameters.ScaleMin, Parameters.ScaleMax, ScaleR) * saturate((Limit - Distance) / Parameters.ShrinkDistance);
	if (Scale <= 0.0)
		return;

	// Up: the box's up, leaning to the ground normal by AlignToGround
	const float3 AxisX    = normalize(float3(V.LocalToWorld[0].x, V.LocalToWorld[1].x, V.LocalToWorld[2].x));
	const float3 AxisY    = normalize(float3(V.LocalToWorld[0].y, V.LocalToWorld[1].y, V.LocalToWorld[2].y));
	const float3 AxisZ    = normalize(float3(V.LocalToWorld[0].z, V.LocalToWorld[1].z, V.LocalToWorld[2].z));
	const float3 Ground   = normalize(AxisX * GroundLocal.x + AxisY * GroundLocal.y + AxisZ * GroundLocal.z);
	const float3 Up       = normalize(lerp(AxisY, Ground, Parameters.AlignToGround));

	// Rotation: yaw about Y, then Y onto Up
	const float4 YawQ  = float4(0, sin(Yaw * 0.5), 0, cos(Yaw * 0.5));
	const float4 TiltQ = Up.y > -0.9999 ? normalize(float4(Up.z, 0, -Up.x, 1 + Up.y)) : float4(1, 0, 0, 0);
	const float4 Q     = QuatMul(TiltQ, YawQ);

	// Frustum: the bounding sphere against the side and near planes
	const float3 SphereCentre = Position + Up * (Parameters.Bounds.y * Scale);
	const float  SphereRadius = Parameters.Bounds.w * Scale + length(Parameters.Bounds.xz) * Scale;
	const float4x4 VP = GPUScene::GPUSceneScene[0].CameraCur.ViewProjectionMatrix;
	const float4 Planes[5] = { VP[3] + VP[0], VP[3] - VP[0], VP[3] + VP[1], VP[3] - VP[1], VP[3] - VP[2] };
	[unroll]
	for (uint P = 0; P < 5; P++)
	{
		if (dot(Planes[P], float4(SphereCentre, 1)) < -SphereRadius * length(Planes[P].xyz))
			return;
	}

	uint Slot;
	Counters.InterlockedAdd(Parameters.Layer * 4, 1u, Slot);
	if (Slot >= Parameters.InstanceCapacity)
		return;

	const uint64_t Address = Parameters.Instances + uint64_t(Parameters.InstanceBase + Slot) * 32;
	vk::RawBufferStore<float4>(Address, float4(Position, Scale), 16);
	vk::RawBufferStore<uint4>(Address + 16, uint4(PackSnorm16x2(Q.xy), PackSnorm16x2(Q.zw), 0, 0), 16);
}

#endif
