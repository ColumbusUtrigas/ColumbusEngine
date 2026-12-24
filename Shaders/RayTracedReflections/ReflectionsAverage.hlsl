#pragma pack_matrix(row_major)

// r.RTReflection.Reference: the rays of all frames averaged where they are, nothing moves

[[vk::binding(0, 0)]] Texture2D<float4> Current;
[[vk::binding(1, 0)]] Texture2D<float4> Last; // as Output
[[vk::binding(2, 0)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> Output; // light, and its frames

[[vk::push_constant]]
struct _Params
{
	uint2 Size;
	uint  Begin; // Last is of something else
} Parameters;

#define MOST_FRAMES 1024.0

[numthreads(8, 8, 1)]
void main(uint3 Id : SV_DispatchThreadID)
{
	if (any(Id.xy >= Parameters.Size))
	{
		return;
	}

	const float3 Now    = Current[Id.xy].rgb;
	const float4 Before = Last[Id.xy];
	const float  Frames = Parameters.Begin == 0 ? min(Before.a + 1, MOST_FRAMES) : 1;
	Output[Id.xy] = float4(Frames > 1 ? lerp(Before.rgb, Now, 1 / Frames) : Now, Frames);
}
