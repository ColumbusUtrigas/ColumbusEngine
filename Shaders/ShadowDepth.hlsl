// Shadow depth. CLUSTERS draws a shadow view's visible clusters (MeshClusters.hlsli): the
// instance is the cluster's slot. Without, one mesh (ObjectId) drawn by GPUResources::DrawMesh,
// the instance is the cluster id (the foliage ground capture). SV_VertexID is the vertex in the
// LOD's streams.
// No texture streaming feedback: it costs the depth test, see the geometry rework notes.
#include "GPUScene.hlsli"

[[vk::push_constant]]
struct ShadowDrawConstants
{
	float4x4 WorldToClip;
	uint     ObjectId;
} Parameters;

struct VertexOutput
{
	float4 Position : SV_POSITION;
#if ALPHA_MASKED
	float2               UV         : TEXCOORD0;
	nointerpolation uint MaterialId : COLOR0;
#endif
};

VertexOutput VSMain(uint VertexId : SV_VertexID, uint InstanceId : SV_InstanceID)
{
#if CLUSTERS
	const uint2               Record = LoadVisibleCluster(GPUScene::GPUSceneScene[0].VisibleClusters, InstanceId);
	const GPUSceneMeshCompact Mesh   = GPUScene::GPUSceneMeshes[Record.x];
	const uint                ClusterId = Record.y;
#else
	const GPUSceneMeshCompact Mesh  = GPUScene::GPUSceneMeshes[Parameters.ObjectId];
	const uint                ClusterId = InstanceId;
#endif
	const GPUScene::ClusterVertexSource Source = GPUScene::LoadClusterVertexSource(Mesh, ClusterId);
	const float3 Position = GPUScene::FetchClusterPosition(Source, VertexId);
	VertexOutput Output;
	Output.Position = mul(Parameters.WorldToClip, float4(mul(Mesh.Transform, float4(Position, 1)), 1)) * float4(1, -1, 1, 1);
#if ALPHA_MASKED
	Output.UV         = GPUScene::FetchClusterUV(Source, VertexId);
	Output.MaterialId = Mesh.MaterialId();
#endif
	return Output;
}

#if ALPHA_MASKED
void PSMain(VertexOutput Input)
{
	GPUSceneMaterialCompact Material = GPUScene::GPUSceneMaterials[Input.MaterialId];
	clip(GPUScene::SampleMaterialAlpha(Material, Input.UV) - Material.AlphaCutoff());
}
#endif
