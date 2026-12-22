#pragma pack_matrix(row_major)

// Deformed (skinned, morphed) instances, see GPUMeshDeform. Encodings in MeshClusters.hlsli.
// Passes (PASS):
//   0 vertices: a thread per vertex of LOD 0, morphs and skins it into the instance's own
//     positions and normals. The other LODs use the same ones (MeshLOD::VertexRemap).
//   1 clusters: a thread per cluster of every LOD, copies it with the bounding sphere of its posed
//     vertices, so the culling treats the instance as any mesh. Their normal cones don't hold.
//     The first thread also writes the instance's bounds.

#include "MeshClusters.hlsli"

[[vk::push_constant]]
struct _Params
{
	uint64_t Geometry;     // the mesh's header: LOD 0 is the rest pose
	uint64_t GeometryPool;
	uint64_t BoneIndices;
	uint64_t BoneWeights;
	uint64_t SkinMatrices;
	uint64_t OutPositions; // float3 + packed tangent
	uint64_t OutPrevPositions;
	uint64_t OutNormals;
	uint64_t MorphDeltas;
	uint64_t MorphWeights;
	uint VertexCount;
	uint SkinMatrixCount;
	uint MorphWeightCount;
	uint ClusterCount;     // of all LODs
	uint64_t OutGeometry;  // the instance's header
	uint64_t _Pad;
	float4 BoundsSphere;   // the pose's, mesh space
} Params;

float4 LoadFloat4(uint64_t Address, uint Index)
{
	return vk::RawBufferLoad<float4>(Address + Index * 16);
}

float LoadFloat(uint64_t Address, uint Index)
{
	return vk::RawBufferLoad<float>(Address + Index * 4);
}

int4 LoadInt4(uint64_t Address, uint Index)
{
	return vk::RawBufferLoad<int4>(Address + Index * 16);
}

float4x4 LoadMatrix(uint64_t Address, uint Index)
{
	uint64_t MatrixAddress = Address + Index * 64;
	float4x4 Result = (float4x4)0;
	Result[0] = vk::RawBufferLoad<float4>(MatrixAddress + 0);
	Result[1] = vk::RawBufferLoad<float4>(MatrixAddress + 16);
	Result[2] = vk::RawBufferLoad<float4>(MatrixAddress + 32);
	Result[3] = vk::RawBufferLoad<float4>(MatrixAddress + 48);
	return Result;
}

void StoreVertex(uint Index, float3 Position, float3 Normal, float4 Tangent)
{
	const uint PackedNormal = EncodeMeshNormal(Normal);
	vk::RawBufferStore<uint4>(Params.OutPositions + uint64_t(Index) * 16, uint4(asuint(Position), EncodeMeshTangent(PackedNormal, Tangent)), 16);
	vk::RawBufferStore<uint>(Params.OutNormals + uint64_t(Index) * 4, PackedNormal);
}

void AccumulateSkin(
	int JointIndex,
	float Weight,
	float3 Position,
	float3 Normal,
	float3 Tangent,
	inout float4 SkinnedPosition,
	inout float3 SkinnedNormal,
	inout float3 SkinnedTangent,
	inout float AppliedWeight)
{
	if (Weight <= 0.0f || JointIndex < 0 || JointIndex >= (int)Params.SkinMatrixCount)
		return;

	float4x4 SkinMatrix = LoadMatrix(Params.SkinMatrices, (uint)JointIndex);
	SkinnedPosition += mul(SkinMatrix, float4(Position, 1.0f)) * Weight;
	SkinnedNormal += mul((float3x3)SkinMatrix, Normal) * Weight;
	SkinnedTangent += mul((float3x3)SkinMatrix, Tangent) * Weight;
	AppliedWeight += Weight;
}

void ApplyMorphs(uint VertexIndex, inout float3 Position, inout float3 Normal, inout float3 Tangent)
{
	if (Params.MorphDeltas == 0 || Params.MorphWeights == 0 || Params.MorphWeightCount == 0)
		return;

	for (uint MorphIndex = 0; MorphIndex < Params.MorphWeightCount; MorphIndex++)
	{
		const float Weight = LoadFloat(Params.MorphWeights, MorphIndex);
		if (abs(Weight) <= 0.000001f)
			continue;

		const uint DeltaIndex = MorphIndex * Params.VertexCount + VertexIndex;
		const uint64_t DeltaAddress = Params.MorphDeltas + DeltaIndex * 36;
		Position += vk::RawBufferLoad<float3>(DeltaAddress + 0) * Weight;
		Normal += vk::RawBufferLoad<float3>(DeltaAddress + 12) * Weight;
		Tangent += vk::RawBufferLoad<float3>(DeltaAddress + 24) * Weight;
	}
}

#if PASS == 0

[numthreads(64, 1, 1)]
void main(uint3 ThreadId : SV_DispatchThreadID)
{
	uint VertexIndex = ThreadId.x;
	if (VertexIndex >= Params.VertexCount)
		return;

	const uint4 Previous = vk::RawBufferLoad<uint4>(Params.OutPositions + uint64_t(VertexIndex) * 16, 16);
	vk::RawBufferStore<uint4>(Params.OutPrevPositions + uint64_t(VertexIndex) * 16, Previous, 16);

	const MeshGeometry Geometry = LoadMeshGeometry(Params.Geometry);
	const MeshLOD      LOD      = LoadMeshLOD(Params.Geometry, 0);
	uint   PackedTangent;
	float3 BasisX, BasisY;
	float3 Position       = LoadMeshPosition(Params.GeometryPool, Geometry, LOD, VertexIndex, PackedTangent);
	float3 Normal         = DecodeMeshNormal(vk::RawBufferLoad<uint>(Params.GeometryPool + LOD.Normals + uint64_t(VertexIndex) * 4), BasisX, BasisY);
	float4 TangentAndSign = DecodeMeshTangent(PackedTangent, BasisX, BasisY);
	float3 Tangent = TangentAndSign.xyz;

	ApplyMorphs(VertexIndex, Position, Normal, Tangent);

	const bool HasSkinning = Params.BoneIndices != 0 && Params.BoneWeights != 0 && Params.SkinMatrices != 0 && Params.SkinMatrixCount > 0;
	if (!HasSkinning)
	{
		StoreVertex(VertexIndex, Position, dot(Normal, Normal) > 0.000001f ? normalize(Normal) : Normal, float4(dot(Tangent, Tangent) > 0.000001f ? normalize(Tangent) : Tangent, TangentAndSign.w));
		return;
	}

	int4 BoneIndices = LoadInt4(Params.BoneIndices, VertexIndex);
	float4 BoneWeights = LoadFloat4(Params.BoneWeights, VertexIndex);
	float WeightSum = BoneWeights.x + BoneWeights.y + BoneWeights.z + BoneWeights.w;
	if (WeightSum <= 0.000001f)
	{
		StoreVertex(VertexIndex, Position, normalize(Normal), float4(normalize(Tangent), TangentAndSign.w));
		return;
	}

	BoneWeights /= WeightSum;

	float4 SkinnedPosition = float4(0, 0, 0, 0);
	float3 SkinnedNormal = float3(0, 0, 0);
	float3 SkinnedTangent = float3(0, 0, 0);
	float AppliedWeight = 0.0f;

	AccumulateSkin(BoneIndices.x, BoneWeights.x, Position, Normal, Tangent, SkinnedPosition, SkinnedNormal, SkinnedTangent, AppliedWeight);
	AccumulateSkin(BoneIndices.y, BoneWeights.y, Position, Normal, Tangent, SkinnedPosition, SkinnedNormal, SkinnedTangent, AppliedWeight);
	AccumulateSkin(BoneIndices.z, BoneWeights.z, Position, Normal, Tangent, SkinnedPosition, SkinnedNormal, SkinnedTangent, AppliedWeight);
	AccumulateSkin(BoneIndices.w, BoneWeights.w, Position, Normal, Tangent, SkinnedPosition, SkinnedNormal, SkinnedTangent, AppliedWeight);

	if (AppliedWeight <= 0.000001f)
	{
		StoreVertex(VertexIndex, Position, normalize(Normal), float4(normalize(Tangent), TangentAndSign.w));
		return;
	}

	const float InvAppliedWeight = 1.0f / AppliedWeight;
	SkinnedPosition *= InvAppliedWeight;
	SkinnedNormal *= InvAppliedWeight;
	SkinnedTangent *= InvAppliedWeight;

	float3 OutNormal = dot(SkinnedNormal, SkinnedNormal) > 0.000001f ? normalize(SkinnedNormal) : normalize(Normal);
	float3 OutTangent = dot(SkinnedTangent, SkinnedTangent) > 0.000001f ? normalize(SkinnedTangent) : normalize(Tangent);

	StoreVertex(VertexIndex, SkinnedPosition.xyz, OutNormal, float4(OutTangent, TangentAndSign.w));
}

#else

[numthreads(64, 1, 1)]
void main(uint3 ThreadId : SV_DispatchThreadID)
{
	uint Index = ThreadId.x;
	if (Index >= Params.ClusterCount)
		return;
	if (Index == 0)
		vk::RawBufferStore<float4>(Params.OutGeometry, Params.BoundsSphere, 16);

	uint    LODIndex = 0;
	MeshLOD LOD      = LoadMeshLOD(Params.Geometry, 0);
	while (Index >= LOD.ClusterCount)
	{
		Index -= LOD.ClusterCount;
		LOD = LoadMeshLOD(Params.Geometry, ++LODIndex);
	}

	const uint64_t Source = Params.GeometryPool + LOD.Clusters + uint64_t(Index) * 48;
	const uint4    W0     = vk::RawBufferLoad<uint4>(Source, 16);
	const uint4    W2     = vk::RawBufferLoad<uint4>(Source + 32, 16);
	const uint     First  = W0.x;
	const uint     Count  = W0.z & 0xFF;

	const MeshLOD OutLOD = LoadMeshLOD(Params.OutGeometry, LODIndex);
	float3 Min = 1e30, Max = -1e30;
	for (uint i = 0; i < Count; i++)
	{
		const float3 P = vk::RawBufferLoad<float3>(Params.OutPositions + uint64_t(LoadMeshVertexRemap(Params.GeometryPool, OutLOD, First + i)) * 16, 16);
		Min = min(Min, P);
		Max = max(Max, P);
	}
	const float3 Center = (Min + Max) * 0.5;
	float RadiusSquared = 0;
	for (uint j = 0; j < Count; j++)
	{
		const float3 P = vk::RawBufferLoad<float3>(Params.OutPositions + uint64_t(LoadMeshVertexRemap(Params.GeometryPool, OutLOD, First + j)) * 16, 16);
		RadiusSquared = max(RadiusSquared, dot(P - Center, P - Center));
	}

	const uint64_t Out = Params.GeometryPool + OutLOD.Clusters + uint64_t(Index) * 48;
	vk::RawBufferStore<uint4>(Out, uint4(W0.xyz, 127u << 24), 16); // cutoff 1: no cone
	vk::RawBufferStore<float4>(Out + 16, float4(Center, sqrt(RadiusSquared) * 1.0001), 16);
	vk::RawBufferStore<uint4>(Out + 32, W2, 16);
}

#endif
