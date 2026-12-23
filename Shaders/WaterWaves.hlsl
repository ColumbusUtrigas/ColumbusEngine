#pragma pack_matrix(row_major)

// The waves of all water, see Graphics/RenderPasses/Water.cpp: every frame a sum of WAVE_SIZE^2 waves per band,
// each at its own speed, from the spectrum in Water.hlsli. Nothing is kept from frame to frame.
// WAVES_PASS 0: the waves at this time, summed along X. 1: along Z, into the first mip. 2: the next mip.
// 3 to 5: caustics, see SampleCaustics in Water.hlsli. 5 clears the counts, 3 sends light through the waves down to the bed
// at each of CAUSTIC_LEVELS distances and counts where it lands, 4 makes that how bright it is.
// WAVES_SHAPE 0 makes the slopes that all water is shaded with, 1 what the ocean is moved by, of the first
// WAVE_SHAPE_BANDS bands: a layer each of offsets (x, z, height), then a layer each of how those stretch
// the surface (dx/dx, dz/dz, dx/dz) with in W how far it was pressed together lately: there waves break.

#include "GPUScene.hlsli"
#include "Water.hlsli"

#if WAVES_PASS == 2

[[vk::binding(0, 2)]] Texture2DArray<float4> Finer;
[[vk::binding(1, 2)]] [[vk::image_format("rgba16f")]] RWTexture2DArray<float4> Output;

[numthreads(8, 8, 1)]
void main(uint3 Id : SV_DispatchThreadID)
{
	const int3 Texel = int3(Id.xy * 2, Id.z);
	Output[Id] = 0.25 * (Finer.Load(int4(Texel, 0)) + Finer.Load(int4(Texel + int3(1, 0, 0), 0)) +
		Finer.Load(int4(Texel + int3(0, 1, 0), 0)) + Finer.Load(int4(Texel + int3(1, 1, 0), 0)));
}

#elif WAVES_PASS == 3

[[vk::binding(0, 2)]] Texture2DArray<float4> Waves;
[[vk::binding(1, 2)]] [[vk::image_format("r32ui")]] RWTexture2DArray<uint> Output;

// A ray a texel, shared out over the four texels around where it lands
[numthreads(8, 8, 1)]
void main(uint3 Id : SV_DispatchThreadID)
{
	const int    Band  = CAUSTIC_BAND + Id.z / CAUSTIC_LEVELS;
	const int    Last  = WAVE_SIZE - 1;
	const float2 Slope = Waves.Load(int4(Id.xy, Band, 0)).xy;
	const float2 At     = Id.xy + Slope * CausticFocus(Band, Id.z % CAUSTIC_LEVELS) * WAVE_SIZE / WaveTile(Band);
	const int2   Texel  = (int2)floor(At);
	const uint2  Part   = (uint2)((At - Texel) * 16 + 0.5);
	const uint2  Before = 16 - Part;
	InterlockedAdd(Output[uint3(Texel & Last, Id.z)], Before.x * Before.y);
	InterlockedAdd(Output[uint3((Texel + int2(1, 0)) & Last, Id.z)], Part.x * Before.y);
	InterlockedAdd(Output[uint3((Texel + int2(0, 1)) & Last, Id.z)], Before.x * Part.y);
	InterlockedAdd(Output[uint3((Texel + 1) & Last, Id.z)], Part.x * Part.y);
}

#elif WAVES_PASS == 4

[[vk::binding(0, 2)]] Texture2DArray<uint> Counts;
[[vk::binding(1, 2)]] [[vk::image_format("rgba16f")]] RWTexture2DArray<float4> Output;

[numthreads(8, 8, 1)]
void main(uint3 Id : SV_DispatchThreadID)
{
	const uint First = Id.z / 2 * CAUSTIC_LEVELS + Id.z % 2 * 3; // as SampleCausticLevel reads them
	float4 Light;
	for (uint i = 0; i < 4; i++)
	{
		Light[i] = Counts.Load(int4(Id.xy, First + i, 0)) / 256.0;
	}
	Output[Id] = Light;
}

#elif WAVES_PASS == 5

[[vk::binding(1, 2)]] [[vk::image_format("r32ui")]] RWTexture2DArray<uint> Output;

[numthreads(8, 8, 1)]
void main(uint3 Id : SV_DispatchThreadID)
{
	Output[Id] = 0;
}

#else

[[vk::push_constant]]
struct _Params
{
	float TimeOffset;  // seconds from now
	float Keep;        // of the last crests
	uint  HasPrevious; // Previous is this texture a moment ago
} Parameters;

#if WAVES_PASS == 0
[[vk::binding(1, 2)]] [[vk::image_format("rgba32f")]] RWTexture2DArray<float4> Output;
#else
[[vk::binding(0, 2)]] Texture2DArray<float4> Rows;
[[vk::binding(1, 2)]] [[vk::image_format("rgba16f")]] RWTexture2DArray<float4> Output;
#if WAVES_SHAPE
[[vk::binding(2, 2)]] Texture2DArray<float4> Previous;
#endif
#endif

// Two complex numbers each: slope along X + i slope along Z, and height. Stockham needs no reordering.
#define BREAKING_WAVE 5.0 // metres; shorter ones make less and less foam

groupshared float4 Values[2][WAVE_SIZE];

float2 Multiply(float2 A, float2 B)
{
	return float2(A.x * B.x - A.y * B.y, A.x * B.y + A.y * B.x);
}

#if WAVES_PASS == 0
// Half of a wave: its random height and phase. The other half comes from the wave the other way.
float2 WaveAmplitude(WaveSpectrum Spectrum, float4 Steepness, int2 Cycles, int Band)
{
	const float2 K      = Cycles * (2 * PI / WaveTile(Band));
	const float  Length = length(K);
	const float2 Range  = WaveRange(Band);
	if (Length < Range.x || Length >= Range.y)
	{
		return 0;
	}

	const uint  Hash  = HashRipples(int3(Cycles, Band + 40));
	const uint  Other = HashRipples(int3(Cycles.yx, Band + 80));
	const float Size  = sqrt(-2 * log((Hash + 1.0) / 4294967808.0));
	float Sin, Cos;
	sincos(Other / 4294967296.0 * 2 * PI, Sin, Cos);

	// the mean square slope of the band is 1
	const float Step     = 2 * PI / WaveTile(Band);
	const float Variance = WaveDensity(Spectrum, K) * Step * Step / max(Steepness[Band], 1e-9);
	return float2(Cos, Sin) * Size * 0.5 * sqrt(Variance) / Length;
}

float4 WaveAt(WaveSpectrum Spectrum, float4 Steepness, int2 Texel, int Layer)
{
	const int    Band   = WAVES_SHAPE ? Layer % WAVE_SHAPE_BANDS : Layer;
	const int2   Cycles = select(Texel < WAVE_SIZE / 2, Texel, Texel - WAVE_SIZE);
	const float2 K      = Cycles * (2 * PI / WaveTile(Band));
	const float  Length = length(K);

	// All waves come round again after WavePeriod, or a long run would lose the short ones' phase
	const float WavePeriod = 1000;
	const float Rounds     = floor(sqrt(9.81 * Length * (1 + pow(Length / 370, 2))) * WavePeriod / (2 * PI));
	float Sin, Cos;
	sincos(-frac(Rounds * frac((GPUScene::GPUSceneScene[0].Time + Parameters.TimeOffset) / WavePeriod)) * 2 * PI, Sin, Cos);

	const float2 There = WaveAmplitude(Spectrum, Steepness, Cycles, Band);
	const float2 Back  = WaveAmplitude(Spectrum, Steepness, -Cycles, Band);
	const float2 H     = Multiply(There, float2(Cos, Sin)) + Multiply(float2(Back.x, -Back.y), float2(Cos, -Sin));
#if WAVES_SHAPE
	// Water goes round as a wave passes: sideways it moves by i K H / |K|. Two of these share a number, the second times i
	const float2 Way = Length > 0 ? K / Length : 0;
	if (Layer < WAVE_SHAPE_BANDS)
	{
		return float4(float2(-H.y, H.x) * Way.x - H * Way.y, H);
	}
	// with the last goes how far the waves that break press it together, |K| H: not those of a step or two
	const float2 Pressed = H * Length * exp(-pow(Length / (2 * PI / BREAKING_WAVE), 2));
	return -float4(H * K.x * Way.x + float2(-H.y, H.x) * K.y * Way.y, H * K.x * Way.y) + float4(0, 0, -Pressed.y, Pressed.x);
#endif
	// slope is i K H; the one along Z once more by i, to share a number
	return float4(float2(-H.y, H.x) * K.x - H * K.y, H);
}
#endif

[numthreads(WAVE_SIZE / 2, 1, 1)]
void main(uint3 Group : SV_GroupID, uint Thread : SV_GroupIndex)
{
	const int Line = Group.y, Band = Group.z;

#if WAVES_PASS == 0
	const WaveSpectrum Spectrum  = SimulatedWaveSpectrum();
	const float4       Steepness = WaveSteepness(Spectrum);
#endif
	for (uint Half = 0; Half < 2; Half++)
	{
		const uint i = Thread + Half * WAVE_SIZE / 2;
#if WAVES_PASS == 0
		Values[0][i] = WaveAt(Spectrum, Steepness, int2(i, Line), Band);
#else
		Values[0][i] = Rows.Load(int4(Line, i, Band, 0));
#endif
	}
	GroupMemoryBarrierWithGroupSync();

	uint From = 0;
	for (uint Done = 1; Done < WAVE_SIZE; Done *= 2)
	{
		float Sin, Cos;
		sincos(PI * (Thread % Done) / Done, Sin, Cos);
		const float4 A = Values[From][Thread];
		const float4 B = Values[From][Thread + WAVE_SIZE / 2];
		const float4 C = float4(Multiply(B.xy, float2(Cos, Sin)), Multiply(B.zw, float2(Cos, Sin)));
		const uint   To = (Thread / Done) * Done * 2 + Thread % Done;
		Values[1 - From][To]        = A + C;
		Values[1 - From][To + Done] = A - C;
		From = 1 - From;
		GroupMemoryBarrierWithGroupSync();
	}

	for (uint Side = 0; Side < 2; Side++)
	{
		const uint   i     = Thread + Side * WAVE_SIZE / 2;
		const float4 Value = Values[From][i];
#if WAVES_PASS == 0
		Output[uint3(i, Line, Band)] = Value;
#else
#if WAVES_SHAPE
		const float Last = Parameters.HasPrevious && Band >= WAVE_SHAPE_BANDS ? Previous.Load(int4(Line, i, Band, 0)).w * Parameters.Keep : 0;
		Output[uint3(Line, i, Band)] = float4(Value.xyz, Band >= WAVE_SHAPE_BANDS ? max(max(Value.w, Last), 0) : 0);
#else
		Output[uint3(Line, i, Band)] = float4(Value.xy, Value.z, dot(Value.xy, Value.xy));
#endif
#endif
	}
}

#endif
