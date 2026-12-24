// The farthest depth of blocks of pixels, for ScreenTraceReflections.hlsl: 4x4 pixels in mip 0, twice as many each
// way in each next one. The texture is a whole number of its last mip's texels: no mip rounds down.

[[vk::binding(0, 0)]] Texture2D<float> Source; // the depth, or the mip before
[[vk::binding(1, 0)]] [[vk::image_format("r32f")]] RWTexture2D<float> Output;
[[vk::binding(2, 0)]] SamplerState Sampler;

[[vk::push_constant]]
struct _Params
{
	float2 InvSourceSize;
} Parameters;

// Of four texels, At the first. Reverse Z
float Farthest(uint2 At)
{
	const float4 Four = Source.GatherRed(Sampler, (At + 1) * Parameters.InvSourceSize);
	return min(min(Four.x, Four.y), min(Four.z, Four.w));
}

[numthreads(8, 8, 1)]
void main(uint3 Id : SV_DispatchThreadID)
{
#if FROM_DEPTH
	const uint2 At = Id.xy * 4;
	Output[Id.xy] = min(min(Farthest(At), Farthest(At + uint2(2, 0))), min(Farthest(At + uint2(0, 2)), Farthest(At + uint2(2, 2))));
#else
	Output[Id.xy] = Farthest(Id.xy * 2);
#endif
}
