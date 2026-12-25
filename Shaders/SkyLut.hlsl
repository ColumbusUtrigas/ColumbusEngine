#include "SH.hlsli"
#include "Common.hlsli"
#include "SkyCommon.hlsli"

#include "GPUScene.hlsli"

[[vk::binding(0, 2)]] RWStructuredBuffer<GPUSceneStruct> GPUSceneScene;

groupshared float4 Moments[8][8][3]; // of the sky's half, per colour: xyz: times the direction, w: alone
groupshared float4 Average[8][8]; // a: weight

// The closest a + dot(b, Direction) over the sky's half, the ground's half does not count.
// Keeps what level ground gets as it is
sh2 FitSky(float4 Moment)
{
    const float  a = 4 * Moment.w - 6 * Moment.y;
    const float3 b = float3(3 * Moment.x, 12 * Moment.y - 6 * Moment.w, 3 * Moment.z);
    return sh2(a / 0.28209479177387814, -b.y / 0.48860251190291992, b.z / 0.48860251190291992, -b.x / 0.48860251190291992);
}

[numthreads(8, 8, 1)]
void main(uint3 dtid : SV_DispatchThreadID)
{
    // initialise groupshared
    Moments[dtid.x][dtid.y][0] = 0;
    Moments[dtid.x][dtid.y][1] = 0;
    Moments[dtid.x][dtid.y][2] = 0;
    Average[dtid.x][dtid.y] = 0;

    GroupMemoryBarrierWithGroupSync();
    
    const int SamplesPerThread = 8;
    const int SampleCount      = SamplesPerThread * 8 * 8;

    const float3 CameraPosition = GPUSceneScene[0].CameraCur.CameraPosition.xyz;
    const float3 SunDirection = GPUSceneScene[0].SunDirection.xyz;
    
    for (int i = 0; i < SamplesPerThread; i++)
    {
        // Evenly over the sky, a spiral from the zenith to the horizon
        const uint   Index              = (dtid.x + dtid.y * 8) * SamplesPerThread + i;
        const float  Height             = 1 - (Index + 0.5) / SampleCount;
        const float  Angle              = Index * 2.39996323;
        const float3 SampleRayDirection = float3(float2(cos(Angle), sin(Angle)) * sqrt(1 - Height * Height), Height).xzy;
        const float3 Sample             = GPUScene::SkyRadiance(CameraPosition, SampleRayDirection, false); // the sun's disc is not the sky's light

        const float Weight = 1 - smoothstep(0.5, 0.85, dot(SampleRayDirection, normalize(SunDirection)));
        if (Weight > 0) // what is next to the sun may be endless
        {
            Average[dtid.x][dtid.y] += float4(Sample, 1) * Weight;
        }

        Moments[dtid.x][dtid.y][0] += float4(SampleRayDirection, 1) * Sample.r / SampleCount;
        Moments[dtid.x][dtid.y][1] += float4(SampleRayDirection, 1) * Sample.g / SampleCount;
        Moments[dtid.x][dtid.y][2] += float4(SampleRayDirection, 1) * Sample.b / SampleCount;
    }
    
    GroupMemoryBarrierWithGroupSync();
    
    // only one threads writes to global memory
    if (dtid.x == 0 && dtid.y == 0)
    {
        float4 MomentR = 0;
        float4 MomentG = 0;
        float4 MomentB = 0;
        float4 Sum = 0;
        for (int i = 0; i < 8; i++)
        {
            for (int j = 0; j < 8; j++)
            {
                MomentR += Moments[i][j][0];
                MomentG += Moments[i][j][1];
                MomentB += Moments[i][j][2];
                Sum += Average[i][j];
            }
        }
        
        GPUSceneScene[0].SkySHR = FitSky(MomentR);
        GPUSceneScene[0].SkySHG = FitSky(MomentG);
        GPUSceneScene[0].SkySHB = FitSky(MomentB);
        GPUSceneScene[0].SkyAverage = float4(Sum.rgb / max(Sum.a, 1), 0);
    }
}