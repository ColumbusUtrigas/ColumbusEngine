#pragma pack_matrix(row_major)

#include "Common.hlsli"
#include "GPUScene.hlsli"

struct VS_TO_PS
{
	float4 Pos : SV_POSITION;
};

// sets 0 and 1 are the GPUScene's (bindless textures, scene buffers)
[[vk::push_constant]]
struct _Params {
	float4x4 Model;
	float4x4 ModelInverse;
	uint TextureId; // GPUScene::Textures slot
	uint3 _Pad;     // matches PerDecalParameters
} Params;

[[vk::binding(0, 2)]] Texture2D<float> GBufferDepth;

static const float3 pos[8] = {
	float3(-1, -1, -1),
	float3(+1, -1, -1),
	float3(+1, -1, +1),
	float3(-1, -1, +1),

	float3(-1, +1, -1),
	float3(+1, +1, -1),
	float3(+1, +1, +1),
	float3(-1, +1, +1),
};

static const int index[36] = {
	0, 1, 2,
	0, 2, 3,

	4, 5, 6,
	4, 6, 7,

	0, 4, 7,
	0, 3, 7,

	1, 5, 6,
	1, 2, 6,

	1, 5, 4,
	1, 0, 4,

	2, 6, 7,
	2, 3, 7,
};

VS_TO_PS Vertex(uint VertexID : SV_VertexID)
{
	VS_TO_PS Out;
    float4 World = mul(Params.Model, float4(pos[index[VertexID]] * 0.5f, 1));
    Out.Pos = mul(GPUScene::GPUSceneScene[0].CameraCur.ViewProjectionMatrix, World) * float4(1, -1, 1, 1);
	return Out;
}

float4 Pixel(VS_TO_PS In) : SV_TARGET
{
	uint2 Pixel = uint2(In.Pos.xy);
	float Depth = GBufferDepth[Pixel];
	clip(Depth - DEVICE_DEPTH_SKY_EPSILON);
	float4 WorldPos = float4(ReconstructWorldPositionFromDepth(Pixel, Depth, GPUScene::GPUSceneScene[0].RenderSize, GPUScene::GPUSceneScene[0].CameraCur.InverseViewProjectionMatrix), 1);

    float4 ObjectPos = mul(Params.ModelInverse, WorldPos);
	clip(0.5 - abs(ObjectPos.xyz));
	float2 UV = ObjectPos.xz + 0.5; // why do I have to use xz exactly?
	// return float4(UV, 0, 0);

	return GPUScene::Textures[Params.TextureId].Sample(GPUScene::GPUSceneSampler, UV);
}
