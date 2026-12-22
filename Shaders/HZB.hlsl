// Hierarchical Z for occlusion culling (ClusterCulling.hlsl), in one buffer: mip 0 is half the
// depth buffer's size rounded up, each next mip half the previous one rounded up, down to 1x1.
// A texel holds the farthest depth under it (reverse Z: the smallest). Texels past the screen's
// edge count as the far plane, so they never occlude. A texel of mip k covers 2^(k+1) pixels
// from the origin, whatever the sizes.
//   PASS 0: mip 0 from the depth buffer
//   PASS 1: mip k from mip k - 1

[[vk::push_constant]]
struct _Params
{
    uint2 SrcSize;
    uint2 DstSize;
    uint  SrcOffset; // PASS 1, in the buffer
    uint  DstOffset;
} Parameters;

#if PASS == 0
[[vk::binding(0, 0)]] Texture2D<float> Depth;
#endif
[[vk::binding(1, 0)]] RWStructuredBuffer<float> HZB; // PASS 1 reads its source mip from here too

float LoadSource(uint2 P)
{
    if (any(P >= Parameters.SrcSize))
        return 0.0;
#if PASS == 0
    return Depth.Load(int3(P, 0));
#else
    return HZB[Parameters.SrcOffset + P.y * Parameters.SrcSize.x + P.x];
#endif
}

[numthreads(8, 8, 1)]
void main(uint3 Id : SV_DispatchThreadID)
{
    if (any(Id.xy >= Parameters.DstSize))
        return;

    const uint2 P = Id.xy * 2;
    const float Farthest = min(min(LoadSource(P), LoadSource(P + uint2(1, 0))), min(LoadSource(P + uint2(0, 1)), LoadSource(P + uint2(1, 1))));
    HZB[Parameters.DstOffset + Id.y * Parameters.DstSize.x + Id.x] = Farthest;
}
