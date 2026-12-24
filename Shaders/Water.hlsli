#ifndef WATER_HLSLI
#define WATER_HLSLI

// Water, see Graphics/RenderPasses/Water.cpp. Needs GPUScene.hlsli with its bindings.

#define WATER_IOR 1.33
#define WATER_F0  0.02
#define WATER_ROUGHEST 0.45 // MaterialWaterSettings::Roughest

struct WaterMaterial // MaterialWaterSettings
{
	float3 Colour;     // of deep water
	float3 Extinction; // of light per metre
	float  Ripples;
	float  ShoreFade; // metres of depth
	float  Smoother;  // the roughness that reflections see, a share of the real one
};

// Water keeps its settings in layer fields, see GPUMaterialCompact
WaterMaterial LoadWaterMaterial(uint MaterialId)
{
	const GPUSceneMaterialCompact Material = GPUScene::GPUSceneMaterials[NonUniformResourceIndex(MaterialId)];
	WaterMaterial Result;
	Result.Colour     = Material.AlbedoFactor.rgb;
	Result.Extinction = -log(clamp(Material.TransmissionColour, 0.001, 0.999)) / Material.ThinFilmThicknessMin;
	Result.Ripples    = Material.ThinFilmThicknessMax;
	Result.ShoreFade  = Material.GlintDensity;
	Result.Smoother   = Material.GlintRoughness;
	return Result;
}

// How much of the light lost per metre is scattered and not absorbed, for the path tracer: what makes deep
// water look its colour. One that scatters 1 - s^2 of it sends back R = (1 - s)(1 - 0.139s) / (1 + 1.17s) of the light
// (van de Hulst 1980, isotropic), and the surface lets 0.528R / (1 - 0.48R) of that out again.
float3 WaterScattering(WaterMaterial Material)
{
	const float3 R = Material.Colour / (0.528 + 0.48 * Material.Colour);
	const float3 B = 1.139 + 1.17 * R;
	const float3 s = (B - sqrt(max(B * B - 0.556 * (1 - R), 0))) / 0.278;
	return saturate(1 - s * s);
}

// Waves: WaterWaves.hlsl simulates the open sea of the world's wind in four bands of wavelengths, a tile
// each, every one with a mean square slope of 1. How steep a band is on a water, where, and what the current
// adds is decided where it is drawn.

#define WAVE_SIZE  256 // texels of a tile, in Graphics/RenderPasses/Water.cpp too
#define WAVE_BANDS 4
#define WAVE_SHAPE_BANDS 2 // those that move the ocean's surface; the shorter ones are only shaded

float WaveTile(int Band)
{
	const float Tiles[WAVE_BANDS] = { 640, 75, 9, 1.1 }; // metres, no small multiples of each other
	return Tiles[Band];
}

// The wave numbers (radians per metre) of a band: from about 5 waves in its tile, where the band before
// has 6 texels for one, or all there are
float2 WaveRange(int Band)
{
	const float Longest[WAVE_BANDS + 1] = { 640, 14, 1.7, 0.21, 0.02 };
	return 2 * PI / float2(Longest[Band], Longest[Band + 1]);
}

struct WaveSpectrum
{
	float  Peak;  // wave number of the most energetic wind waves
	float  Level; // the mean square slope per e-fold of wave number past the peak
	float  Short; // added to it for the short waves
	float  Swell; // its mean square slope
	float  Depth;
	float2 Wind;
};

static const float SWELL_PEAK = 2 * PI / 150;

float WindSteepness(float Speed)
{
	// Mean square slope of open water by wind speed (Cox and Munk 1954), but a wind under 1 to 3 m/s
	// doesn't raise ripples: the calm places of a light breeze are mirrors, a strong wind has none
	return 0.00512 * Speed * smoothstep(0.6, 3.6, Speed);
}

// How steep the waves of each wave number are (per e-fold of it): x the wind's, y the part that is
// steepened to match the total, z the swell's
float3 WaveLevels(WaveSpectrum Spectrum, float K)
{
	// JONSWAP (Hasselmann 1973) in terms of the slope, and what shallow water leaves of it (TMA, Bouws 1985)
	const float Below = exp(-1.25 * pow(Spectrum.Peak / K, 2));
	const float Off   = (sqrt(K / Spectrum.Peak) - 1) / 0.08;
	const float Deep  = sqrt(K * Spectrum.Depth);
	const float Left  = Deep < 1 ? 0.5 * Deep * Deep : 1 - 0.5 * pow(max(2 - Deep, 0), 2);
	const float Fine  = exp(-pow(K / 370, 2)); // viscosity
	const float Away  = log(K / SWELL_PEAK) / 0.15;
	return float3(Below * pow(3.3, exp(-0.5 * Off * Off)) * Left * Fine,
		Below * Fine * smoothstep(-0.5, 2.2, log(K)),
		exp(-0.5 * Away * Away) / (0.15 * sqrt(2 * PI)) * Left);
}

// The sums of WaveLevels over each band
void SumWaveLevels(WaveSpectrum Spectrum, out float4 Wind, out float4 Short, out float4 Swell)
{
	const int Steps = 10;
	for (int Band = 0; Band < WAVE_BANDS; Band++)
	{
		const float2 Range = log(WaveRange(Band));
		const float  Step  = (Range.y - Range.x) / Steps;
		float3 Sum = 0;
		for (int i = 0; i < Steps; i++)
		{
			Sum += WaveLevels(Spectrum, exp(Range.x + (i + 0.5) * Step)) * Step;
		}
		Wind[Band]  = Sum.x;
		Short[Band] = Sum.y;
		Swell[Band] = Sum.z;
	}
}

// Speed and direction of the wind, metres of open water it blows over and metres of depth
WaveSpectrum MakeWaveSpectrum(float Speed, float2 Direction, float OpenDistance, float Depth, float SwellHeight)
{
	const float G    = 9.81;
	const float U    = max(Speed, 0.5);
	const float Open = max(OpenDistance, 1);
	const float Frequency = max(22 * pow(G * G / (U * Open), 1.0 / 3.0), 0.855 * G / U); // young or fully grown

	WaveSpectrum Result;
	Result.Peak  = Frequency * Frequency / G;
	Result.Level = 0.5 * max(0.076 * pow(U * U / (G * Open), 0.22), 0.0081);
	Result.Short = 0;
	Result.Swell = pow(SWELL_PEAK * SwellHeight / 4, 2) * smoothstep(20000, 100000, OpenDistance);
	Result.Depth = max(Depth, 0.05);
	Result.Wind  = Direction;

	// The wind's total is known: short waves make up for what the long ones lack
	float4 Wind, Short, Swell;
	SumWaveLevels(Result, Wind, Short, Swell);
	const float Total = WindSteepness(Speed);
	const float Sum   = dot(Wind, 1) * Result.Level;
	Result.Level *= min(1, Total / max(Sum, 1e-9));
	Result.Short  = max(Total - Sum, 0) / max(dot(Short, 1), 0.5);
	return Result;
}

// The mean square slope of each band
float4 WaveSteepness(WaveSpectrum Spectrum)
{
	float4 Wind, Short, Swell;
	SumWaveLevels(Spectrum, Wind, Short, Swell);
	return Wind * Spectrum.Level + Short * Spectrum.Short + Swell * Spectrum.Swell;
}

// The mean square slope of the waves around K, per area of K
float WaveDensity(WaveSpectrum Spectrum, float2 K)
{
	const float  Length = length(K);
	const float3 Levels = WaveLevels(Spectrum, Length);

	// Long waves go with the wind, short ones all ways but against it: cos^2s of half the angle
	const float  Spread = clamp(12 * pow(max(Length / Spectrum.Peak, 1), -0.6), 1.2, 12);
	const float  Cos    = dot(K, Spectrum.Wind) / Length;
	const float  Wind   = pow(saturate(0.5 + 0.5 * Cos), Spread) * 0.282 * sqrt(Spread + 0.5);
	// the swell comes from elsewhere, half a radian off
	const float2 From   = float2(Spectrum.Wind.x * 0.878 - Spectrum.Wind.y * 0.479, Spectrum.Wind.x * 0.479 + Spectrum.Wind.y * 0.878);
	const float  Swell  = pow(saturate(0.5 + 0.5 * dot(K, From) / Length), 60) * 0.282 * sqrt(60.5);
	return ((Levels.x * Spectrum.Level + Levels.y * Spectrum.Short) * Wind + Levels.z * Spectrum.Swell * Swell) / (Length * Length);
}

// The waves that are simulated: of a sea open for 300 km, and of a light wind when there is less
WaveSpectrum SimulatedWaveSpectrum()
{
	const GPUSceneStruct Scene = GPUScene::GPUSceneScene[0];
	return MakeWaveSpectrum(max(Scene.WindSpeed, 2), Scene.WindDirection, 300000, 1000, Scene.WindSwell);
}

// Kilometres open to the wind, metres deep, see AWater
float2 WaterExtent(GPUSceneMeshCompact Mesh)
{
	return f16tof32(uint2(Mesh.WaterExtent & 0xFFFF, Mesh.WaterExtent >> 16));
}

// The waves of a water, away from its shores
struct SeaState
{
	float4 Steepness; // the mean square slope of each band
	float  Peak;      // wave number of the highest waves
	float  Height;    // of the waves, crest to trough, the mean of the highest third
};

SeaState FindSeaState(GPUSceneMeshCompact Mesh)
{
	const GPUSceneStruct Scene    = GPUScene::GPUSceneScene[0];
	const float2         Extent   = WaterExtent(Mesh);
	const WaveSpectrum   Spectrum = MakeWaveSpectrum(Scene.WindSpeed, Scene.WindDirection, Extent.x * 1000, Extent.y, Scene.WindSwell);
	const float WindHeight  = Spectrum.Level / (Spectrum.Peak * Spectrum.Peak) * 0.65; // squared, of the slope's integral over the wave number squared
	const float SwellHeight = Spectrum.Swell / (SWELL_PEAK * SWELL_PEAK);
	SeaState Result;
	Result.Steepness = WaveSteepness(Spectrum);
	Result.Peak      = SwellHeight > WindHeight ? SWELL_PEAK : Spectrum.Peak;
	Result.Height    = 4 * sqrt(WindHeight + SwellHeight);
	return Result;
}

///////////////////////////////////////////////////////////////////////////////////////////////
// Shores: the baked map of a water, see Graphics/WaterMap.h

#define WATER_MAP_TILE 128 // texels, stored with one more around

struct WaterMapHeader // GPUWaterMapHeader, the index of its tiles after it
{
	float2 Origin; // from the water's position
	float  TexelSize;
	float  Reach;  // metres from the shore that it knows
	uint2  Tiles;
	int    Texture;
	uint   Columns;
	float2 TextureTexel;
	int    Flow;   // the texture of water that flows, else -1
	uint   Unused;
};

// What is around a place on the water
struct WaterPlace
{
	bool   Mapped;  // else the rest is what the water has everywhere
	float  Depth;   // metres, 0 on land
	float  Usual;   // AWater::Depth
	float  Shore;   // metres to it, any rock too
	float  Beach;   // metres to larger land
	float  Reach;   // the most those two can be
	float  Open;    // 0 to 1: how much of the wind's way over the water there is, half of it being all that a straight shore leaves
	float2 ToBeach; // the way there; shorter where two shores meet
	float  Inland;  // metres from the water, on land
	float2 Uv;      // in the map's textures

	// Water that was baked with a FlowSpeed:
	bool   Flows;
	float2 Current;     // m/s along x and z
	float  Foam;        // 0 to 1
	float  Raised;      // metres that it stands above the authored mesh: over rocks, behind jumps. The shaped mesh has it, but not in its normals
	float2 RaisedSlope;
};

uint64_t WaterMapAddress(GPUSceneMeshCompact Mesh)
{
	const uint2 Address = asuint(Mesh.LightmapScaleOffset.xy);
	return (uint64_t)Address.x | ((uint64_t)Address.y << 32);
}

// Where a place is in the textures. False where there is no shore near
bool FindWaterTexel(WaterMapHeader Map, uint64_t Address, float2 Position, out float2 Uv)
{
	Uv = 0;
	const float2 Texel = Position / Map.TexelSize;
	const int2   Tile  = (int2)floor(Texel / WATER_MAP_TILE);
	if (any(Tile < 0) || any(Tile >= (int2)Map.Tiles))
	{
		return false;
	}
	const uint Entry = Tile.y * Map.Tiles.x + Tile.x;
	const uint Pair  = vk::RawBufferLoad<uint>(Address + 48 + (Entry / 2) * 4, 4);
	const uint Index = (Entry & 1) != 0 ? Pair >> 16 : Pair & 0xFFFF;
	if (Index < 2)
	{
		return false;
	}
	const float2 First = float2((Index - 2) % Map.Columns, (Index - 2) / Map.Columns) * (WATER_MAP_TILE + 2) + 1;
	Uv = (First + Texel - Tile * (float)WATER_MAP_TILE) * Map.TextureTexel;
	return true;
}

float4 SampleWaterMap(int Texture, float2 Uv)
{
	return GPUScene::Textures[NonUniformResourceIndex(Texture)].SampleLevel(GPUScene::TextureSamplers[2], Uv, 0);
}

// Position, which is at Uv, moved by Texels along x and z each way, in one channel: what it changes by per metre, or 0 at the map's end
float2 SampleWaterSlope(WaterMapHeader Map, uint64_t Address, float2 Position, float2 Uv, int Texture, float4 Channel, float Texels)
{
	const float  Step   = Map.TexelSize * Texels;
	const float2 Texel  = Position / Map.TexelSize;
	const float2 InTile = Texel - floor(Texel / WATER_MAP_TILE) * WATER_MAP_TILE;
	const float2 Move   = Map.TextureTexel * Texels;
	float2 X0 = Uv - float2(Move.x, 0), X1 = Uv + float2(Move.x, 0), Z0 = Uv - float2(0, Move.y), Z1 = Uv + float2(0, Move.y);
	// The tile's border has half a texel more to filter; past that it is another tile
	const bool Leaves = any(InTile < Texels - 0.5) || any(InTile > WATER_MAP_TILE + 0.5 - Texels);
	if (Leaves && (!FindWaterTexel(Map, Address, Position - float2(Step, 0), X0) || !FindWaterTexel(Map, Address, Position + float2(Step, 0), X1) ||
		!FindWaterTexel(Map, Address, Position - float2(0, Step), Z0) || !FindWaterTexel(Map, Address, Position + float2(0, Step), Z1)))
	{
		return 0;
	}
	return float2(dot(SampleWaterMap(Texture, X1) - SampleWaterMap(Texture, X0), Channel), dot(SampleWaterMap(Texture, Z1) - SampleWaterMap(Texture, Z0), Channel)) / (2 * Step);
}

// FindBeach: how far from the shore ToBeach is wanted, metres
WaterPlace FindWaterPlace(GPUSceneMeshCompact Mesh, float2 Position, float FindBeach)
{
	const float2 Extent = WaterExtent(Mesh);
	WaterPlace Result = (WaterPlace)0;
	Result.Depth   = Extent.y;
	Result.Usual   = Extent.y;
	Result.Shore   = 1e6;
	Result.Beach   = 1e6;
	Result.Reach   = 1e6;
	Result.Open    = 1;

	const uint64_t Address = WaterMapAddress(Mesh);
	if (Address == 0)
	{
		return Result;
	}
	const WaterMapHeader Map = vk::RawBufferLoad<WaterMapHeader>(Address, 8);
	const float2         At  = Position - float2(Mesh.Transform[0][3], Mesh.Transform[2][3]) - Map.Origin;
	float2 Uv;
	if (Map.Texture < 0 || !FindWaterTexel(Map, Address, At, Uv))
	{
		return Result;
	}

	const float4 Here = SampleWaterMap(Map.Texture, Uv);
	const float  Far  = smoothstep(0.6, 0.95, Here.y / Map.Reach); // the map ends there
	Result.Mapped = true;
	Result.Uv     = Uv;
	Result.Depth  = lerp(max(Here.x, 0), Extent.y, Far);
	Result.Shore  = max(Here.y, 0);
	Result.Beach  = max(Here.z, 0);
	Result.Inland = max(-Here.z, 0);
	Result.Reach  = Map.Reach;
	Result.Open   = lerp(saturate(2 * Here.w / Extent.x), 1, Far);
	if (Here.z < min(FindBeach, Map.Reach * 0.95))
	{
		Result.ToBeach = -SampleWaterSlope(Map, Address, At, Uv, Map.Texture, float4(0, 0, 1, 0), 1.5);
	}
	if (Map.Flow >= 0)
	{
		const float4 Flow  = SampleWaterMap(Map.Flow, Uv);
		Result.Flows       = true;
		Result.Current     = Flow.xy;
		Result.Raised      = Flow.z;
		Result.Foam        = Flow.w;
		Result.RaisedSlope = SampleWaterSlope(Map, Address, At, Uv, Map.Flow, float4(0, 0, 1, 0), 1);
	}
	return Result;
}

// What a depth leaves of waves (TMA, Bouws 1985), as in WaveLevels
float4 DepthLeaves(float4 K, float Depth)
{
	const float4 Deep = sqrt(K * Depth);
	const float4 Miss = max(2 - Deep, 0);
	return select(Deep < 1, 0.5 * Deep * Deep, 1 - 0.5 * Miss * Miss);
}

// How much of each band's mean square slope a place leaves
float4 PlaceLeaves(WaterPlace Place, SeaState Sea)
{
	if (!Place.Mapped)
	{
		return 1;
	}
	const float4 K = float4(clamp(Sea.Peak * 1.2, 0.02, 0.45), clamp(Sea.Peak * 1.2, 0.9, 3.5), 7, 60);
	float4 Result = min(DepthLeaves(K, max(Place.Depth, 1e-3)) / max(DepthLeaves(K, Place.Usual), 1e-3), 1);

	// Behind land waves have had less way to grow: those as long as the highest suffer first
	const float Open = max(Place.Open, 0.001);
	Result *= float4(Open, sqrt(Open), lerp(0.45, 1, sqrt(Open)), lerp(0.6, 1, sqrt(Open)));

	// No higher than breaking leaves them. The chop on top of the long waves has its own limit: it is as rough as ever
	const float2 Heights = Sea.Steepness.xy * Result.xy / (K.xy * K.xy); // mean squares
	const float2 Most    = float2(0.17, 0.1) * Place.Depth;
	Result.xy *= min(1, Most * Most / max(Heights, 1e-9));
	return Result;
}

// Areas about a tile across that each take another part of it, one fading into the next
struct WaveAreas
{
	int   Index;
	float Next; // how far into the one after Index
};

struct RippleSample
{
	float2 Slope;
	float  Lost; // mean square of the slope that is too fine for the pixel
	WaveAreas Long[WAVE_SHAPE_BANDS]; // of an ocean, for EvaluateOceanSurface
};

uint HashRipples(int3 Cell)
{
	uint3 V = uint3(Cell) * 1664525u + 1013904223u; // pcg3d
	V.x += V.y * V.z; V.y += V.z * V.x; V.z += V.x * V.y;
	V ^= V >> 16u;
	V.x += V.y * V.z; V.y += V.z * V.x; V.z += V.x * V.y;
	return V.x;
}

// Where in a pattern a copy of it starts, 0 to 1: far from where its neighbours do, which is all it takes. Asked for so
// often in a pixel that the integer hash above took a tenth of the water's time
float2 PatternStart(int A, int B)
{
	return frac(A * float2(0.7548777, 0.5698403) + B * float2(0.3819660, 0.2360680));
}

// Smooth noise, -1 to 1, one bump a unit. Z is its time. It repeats after 512 units.
// The texture (CreateWaterNoise in GPUScene.cpp) has the numbers at whole units, the next slice of time in its second
// channel: moved in by the weights of a smooth mix, the sampler's own mix is that one
// Two of them: at the whole Slice of time, and the next. The numbers are exact in 32 bits: 512 is a power of two
float2 WaterNoisePair(float2 Position, float Slice)
{
	const float2 Cell = floor(Position);
	const float2 F    = Position - Cell;
	const float2 T    = F * F * F * (F * (F * 6 - 15) + 10);
	const float2 Uv   = (Cell + T + 0.5) / 512 + frac(Slice * (float2(37, 17) / 512));
	return GPUScene::Textures[GPUScene::GPUSceneScene[0].WaterNoiseTexture].SampleLevel(GPUScene::TextureSamplers[0], Uv, 0).rg * 2 - 1;
}

float WaterNoise(float3 Position)
{
	const float  Slice = floor(Position.z);
	const float  F     = Position.z - Slice;
	const float2 Both  = WaterNoisePair(Position.xy, Slice);
	return lerp(Both.x, Both.y, F * F * F * (F * (F * 6 - 15) + 10));
}

WaveAreas FindWaveAreas(int Band, float2 Position)
{
	const float Area = (WaterNoise(float3(Position / WaveTile(Band) * 0.45, frac(0.13 + Band * 0.34) * 100)) + 1) * 4;
	WaveAreas Result;
	Result.Index = (int)floor(Area);
	Result.Next  = smoothstep(0.15, 0.85, Area - Result.Index);
	return Result;
}

// What a mapped current carries. One pattern moved by a current that changes from place to place is torn into streaks, so
// each corner of a grid of triangles carries its own by the current it has: always whole. A place mixes the three around it
struct FlowCorners
{
	bool   Any;
	float2 Current[3];
	float2 Start[3];  // 0 to 1, where in the pattern each is
	float  Weight[3]; // their squares add up to 1; 0 for those not worth a sample, about one of the three
};

// Place is what is at Position
FlowCorners FindFlowCorners(GPUSceneMeshCompact Mesh, bool Flows, WaterPlace Place, float2 Position)
{
	FlowCorners Result = (FlowCorners)0;
	const uint64_t Address = WaterMapAddress(Mesh);
	if (!Flows || Address == 0)
	{
		return Result;
	}
	const WaterMapHeader Map    = vk::RawBufferLoad<WaterMapHeader>(Address, 8);
	const float2         Origin = float2(Mesh.Transform[0][3], Mesh.Transform[2][3]) + Map.Origin;

	const float  Side   = 1.8; // metres between corners
	const float2 Placed = Position / Side + 0.25 * float2(WaterNoise(float3(Position / 1.3, 370)), WaterNoise(float3(Position / 1.3, 380)));
	const float2 Skewed = Placed + (Placed.x + Placed.y) * 0.36602540;
	const int2   Cell   = (int2)floor(Skewed);
	const float2 In     = Skewed - Cell;
	const int2   Middle = In.x > In.y ? int2(1, 0) : int2(0, 1);
	const float3 Near   = float3(1 - max(In.x, In.y), abs(In.x - In.y), min(In.x, In.y));

	const float2 Texel  = (Position - Origin) / Map.TexelSize;
	const float2 InTile = Texel - floor(Texel / WATER_MAP_TILE) * WATER_MAP_TILE;

	Result.Any = true;
	float Sum = 0;
	for (int i = 0; i < 3; i++)
	{
		const int2   Corner = Cell + (i == 0 ? int2(0, 0) : i == 1 ? Middle : int2(1, 1));
		const float2 At     = (Corner - (Corner.x + Corner.y) * 0.21132487) * Side;
		// most are in the same tile as Position, with the half texel more that its border has
		const float2 Move = (At - Position) / Map.TexelSize;
		float2 Uv    = Place.Uv + Move * Map.TextureTexel;
		bool   Known = all(InTile + Move > -0.5) && all(InTile + Move < WATER_MAP_TILE + 0.5);
		[branch] if (!Known)
		{
			Known = FindWaterTexel(Map, Address, At - Origin, Uv);
		}
		Result.Current[i] = Known ? SampleWaterMap(Map.Flow, Uv).xy : 0;
		Result.Start[i]   = PatternStart(Corner.x, Corner.y);
		// a corner on land or in a rock has no current, and what it carries would stand still
		Result.Weight[i]  = Near[i] * Near[i] * (0.01 + saturate(length(Result.Current[i]) * 2)) + 1e-6;
		Sum              += Result.Weight[i];
	}
	// What would hardly be seen fades out before it is left out. More than this and the seams between the others show
	float Squares = 0;
	for (int k = 0; k < 3; k++)
	{
		Result.Weight[k] = max(Result.Weight[k] - 0.08 * Sum, 0);
		Squares         += Result.Weight[k] * Result.Weight[k];
	}
	const float Scale = rcp(sqrt(Squares));
	for (int j = 0; j < 3; j++)
	{
		Result.Weight[j] *= Scale;
	}
	return Result;
}

// Usual: how fast the water flows overall, Current may differ from place to place.
// The slope of a band. Waves are as good as random numbers around 0: two copies mixed by A and B are waves
// again, and as steep when divided by sqrt(A^2 + B^2). That hides the tile (every area takes another part
// of it) and lets the current carry them.
RippleSample SampleWaveBand(Texture2DArray<float4> Waves, SamplerState WaveSampler, int Band, WaveAreas Areas, float2 Position, float2 Dx, float2 Dy, float2 Current, float Usual, float Time)
{
	const float  Tile   = WaveTile(Band);
	const float2 Uv     = Position / Tile;
	const float2 GradX  = Dx / Tile;
	const float2 GradY  = Dy / Tile;
	const float2 Stream = Current / Tile;
	const float  Phase  = frac(0.13 + Band * 0.34);

	// The current turns along a river, so carrying the waves all the way would shear them apart: two
	// copies are carried for a cycle each, half a cycle apart, and each starts again, elsewhere in the tile, while it can't be seen
	const int   Copies  = Usual > 0 ? 2 : 1;
	const float Period  = clamp(Tile / max(Usual, 0.01), 2.0, 8.0);

	float2 Slope = 0;
	float  Lost = 0, Weights = 0;
	for (int Copy = 0; Copy < Copies; Copy++)
	{
		const float  Cycle  = Copies == 2 ? Time / Period + Phase + Copy * 0.5 : 0;
		const float  Part   = Cycle - floor(Cycle);
		const float  Shown  = Copies == 2 ? 1 - abs(Part * 2 - 1) : 1;
		const float2 Moved  = Uv - Stream * ((Part - 0.5) * Period * (Copies - 1));
		for (int Side = 0; Side < 2; Side++)
		{
			const float Weight = Shown * (Side == 0 ? 1 - Areas.Next : Areas.Next);
			[branch] if (Weight <= 0) // a third of all places have only one
			{
				continue;
			}
			const float4 Value  = Waves.SampleGrad(WaveSampler, float3(Moved + PatternStart(Areas.Index + Side, (int)floor(Cycle) * 2 + Copy), Band), GradX, GradY);
			Slope   += Value.xy * Weight;
			Lost    += max(Value.w - dot(Value.xy, Value.xy), 0) * Weight * Weight;
			Weights += Weight * Weight;
		}
	}

	RippleSample Result;
	Result.Slope = Slope / sqrt(Weights);
	Result.Lost  = Lost / Weights;
	return Result;
}

float2 RotateWaves(float2 V, float Angle)
{
	float Sin, Cos;
	sincos(Angle, Sin, Cos);
	return float2(V.x * Cos - V.y * Sin, V.x * Sin + V.y * Cos);
}

// Shore waves: near a beach the shallow water has turned the long waves towards it, one line of crests after the
// other, shorter, steeper and slower as they come in. The map knows how far the beach is, so they follow it.

// How much of the ocean's long waves they are here
float ShoreWaveShare(WaterPlace Place, SeaState Sea)
{
	if (!Place.Mapped || dot(Place.ToBeach, Place.ToBeach) == 0)
	{
		return 0;
	}
	const float From = min(Place.Reach * 0.9, 60 + 25 * Sea.Height);
	return smoothstep(From, From * 0.4, Place.Beach) * smoothstep(0.4, 0.8, length(Place.ToBeach));
}

struct ShoreWave
{
	float3 Offset; // of the water that is at Position at rest
	float2 Slope;  // of the surface
	float  Foam;   // 0 to 1, where it breaks
	float  Run;    // 0 to 1: this is where waves run up the beach
	float  RunHeight; // metres, the most they run up here
	float  Arrived;   // 0 to 1, how far the one there now is in running up and back
	float  Period;    // seconds from one to the next
};

// Cell: metres to the next vertex or pixel, which leave out what they can't show
ShoreWave EvaluateShoreWave(WaterPlace Place, SeaState Sea, float2 Position, float Time, float Cell)
{
	ShoreWave Result = (ShoreWave)0;
	const float Share = ShoreWaveShare(Place, Sea);
	if (Share <= 0)
	{
		return Result;
	}

	// The way in over an even beach takes 2 sqrt(d / g slope); the first metres would take no time at all
	const float Beach = 0.03, G = 9.81, First = 4;
	const float Turn  = clamp(sqrt(G * Sea.Peak), 2 * PI / 9, 2 * PI / 5); // radians a second
	const float Away  = Place.Beach + First;
	const float K     = Turn / sqrt(G * Beach * Away); // radians a metre

	// No line is as straight, as high or as long as the next. The noise is wide, so that crests stay lines
	const float Bend   = WaterNoise(float3(Position / 110, Time * 0.013 + 200)) * 2.2 + WaterNoise(float3(Position / 41, Time * 0.02 + 240)) * 0.7;
	const float Phase  = Turn * Time + 2 * Turn * sqrt(Away / (G * Beach)) + Bend;
	const float Set    = WaterNoise(float3(Position / float2(75, 75), Time * 0.045 + 280));
	const float Grown  = Sea.Height * sqrt(Place.Open) * saturate(0.75 + 0.6 * Set) * Share;
	const float Height = min(Grown * 0.9, Place.Depth * 0.78 * saturate(0.75 + 0.6 * Set) * Share) * saturate(2.6 - Cell * K);

	// Crests get narrow and lean to the beach in shallow water
	const float Shallow = saturate(1 - Place.Depth / max(Sea.Height * 2.5, 0.3));
	const float Lean    = 0.45 * Shallow;
	float Sin, Cos;
	sincos(Phase, Sin, Cos);
	const float Turned = Phase - Lean * (1 - Cos);
	const float Sharp  = lerp(1, 3, Shallow);
	const float Part   = max(0.5 + 0.5 * cos(Turned), 1e-4);
	const float Mean   = 0.5 * pow(Sharp, -0.43);
	const float Rise   = Height * (pow(Part, Sharp) - Mean);
	const float Steep  = -0.5 * Height * Sharp * pow(Part, Sharp - 1) * sin(Turned) * (1 - Lean * Sin) * K; // per metre from the beach

	const float2 In = normalize(Place.ToBeach);
	Result.Offset = float3(In.x * Rise, Rise, In.y * Rise) * float3(0.35, 1, 0.35);
	Result.Slope  = -In * Steep;

	// White where it is too high for the depth, on the front and for a while behind
	const float Behind = frac(Turned / (2 * PI)); // 0 as the crest passes
	const float Breaks = smoothstep(0.9, 1.7, Grown / max(Place.Depth * 0.78, 0.05)) * smoothstep(0.12, 0.4, Sea.Height);
	Result.Foam = Breaks * max(smoothstep(0.9, 0.98, Behind), exp(-3.5 * Behind));

	// Up the beach: the last of each wave runs up quickly and back slowly
	const float Arrived = frac((Turn * Time + 2 * Turn * sqrt(First / (G * Beach)) + Bend) / (2 * PI));
	const float Up      = smoothstep(0, 0.35, Arrived) * (1 - smoothstep(0.3, 1, Arrived));
	Result.Run       = exp(-Place.Beach / 6) * smoothstep(40, 25, Place.Inland);
	Result.RunHeight = min(0.3 * Grown, 1) * Result.Run;
	Result.Arrived   = Arrived;
	Result.Period    = 2 * PI / Turn;
	Result.Offset.y += Result.RunHeight * Up;
	return Result;
}

// Seconds since the last wave drew back from ground this high above the water at rest: its Up undone
float SinceShoreWave(ShoreWave Shore, float Height)
{
	const float Lower = 1 - saturate(Height / max(Shore.RunHeight, 1e-4));
	const float Left  = 0.3 + 0.7 * (0.5 - sin(asin(1 - 2 * Lower) / 3));
	return (Shore.Arrived >= Left ? Shore.Arrived - Left : Shore.Arrived + 1 - Left) * Shore.Period;
}

// Ponds, lakes and rivers lap at their shores: waves a metre and a half long and at most centimetres high
#define LAP_REACH 5 // metres

struct LapWave
{
	float  Lowered; // metres: how much the edge draws back
	float2 Slope;
};

LapWave EvaluateLapWave(WaterPlace Place, SeaState Sea, float2 Position, float Time)
{
	LapWave Result;
	const float Shown  = saturate(1 - min(Place.Shore, 1e3) / LAP_REACH);
	const float Height = clamp(Sea.Height * sqrt(Place.Open) * 0.3, 0.004, 0.05) * (0.7 + 0.5 * WaterNoise(float3(Position / 9, Time * 0.1 + 330)));
	const float K      = 2 * PI / 1.5;
	const float Phase  = sqrt(9.81 * K) * 0.6 * Time + K * min(Place.Shore, LAP_REACH) + 5 * WaterNoise(float3(Position / 4.5, Time * 0.06 + 350));
	Result.Lowered = Height * (0.5 - 0.5 * cos(Phase));
	Result.Slope   = normalize(Place.ToBeach + 1e-6) * saturate(length(Place.ToBeach)) * 0.5 * Height * K * sin(Phase) * Shown;
	return Result;
}

// How much further a standing wave of a river is up right now, as a part of Raised: they never quite stand.
// Never lower than the mesh, which is what rays see: from below it they would hit its underside
float RaisedNow(float2 Position, float Time)
{
	return 0.2 * saturate(0.5 + 0.7 * WaterNoise(float3(Position / 2.5, Time * 0.9 + 310)));
}

float2 RaisedSlopeNow(WaterPlace Place, float2 Position, float Time)
{
	return Place.RaisedSlope * (1 + sign(Place.Raised) * RaisedNow(Position, Time));
}

// How steep the bands are right here
float4 LocalSteepness(WaterMaterial Material, SeaState Sea, WaterPlace Place, float2 Position, float2 Current, float Time)
{
	float4 Steepness = Sea.Steepness * PlaceLeaves(Place, Sea);
	Steepness.xy *= 1 - ShoreWaveShare(Place, Sea) * float2(0.8, 0.15);
	const float2 Wind      = GPUScene::GPUSceneScene[0].WindDirection;
	const float  WindSpeed = GPUScene::GPUSceneScene[0].WindSpeed;

	// The wind over the water: gusts of a hundred metres and the cat's paws in them, longer along the wind
	// than across. They drift with it and change as they go.
	const float2 Across  = float2(-Wind.y, Wind.x);
	const float2 Drifted = float2(dot(Position, Wind) - WindSpeed * Time * 0.6, dot(Position, Across));
	const float  Gust    = WaterNoise(float3(Drifted / float2(190, 95), Time * 0.03));
	const float  Paws    = WaterNoise(float3((Drifted + Gust * 14) / float2(58, 23), Time * 0.07 + 40));
	const float  Streaks = WaterNoise(float3((Drifted + Paws * 5) / float2(21, 6.5), Time * 0.11 + 80));
	const float  Speed   = WindSpeed * max(1 + GPUScene::GPUSceneScene[0].WindGusts * (Gust * 1.8 + Paws * 1.8 + Streaks * 0.8), 0);

	// The short waves are the wind's right here; the long ones come from further away and don't know it
	const float Local = WindSteepness(Speed) / max(WindSteepness(WindSpeed), 1e-6);
	Steepness *= float4(1, lerp(1, Local, 0.4), Local, Local);

	// Where the current wells up it ruffles the surface, and smooths it in between. How much is a guess
	float Boil = 0;
	[branch] if (any(Current != 0))
	{
		Boil = WaterNoise(float3(Position / 17, Time * 0.09 + 120)) + 0.5 * WaterNoise(float3(Position / 7, Time * 0.16 + 160));
	}
	const float Turbulent = 0.0022 * min(length(Current), 4.0) * saturate(0.35 + Boil * 0.9);
	Steepness += float4(0, 0.1, 0.55, 0.35) * (Turbulent + 0.02 * Place.Foam);
	Steepness += float4(0, 0.0001, 0.00005, 0.00001); // the calmest water isn't quite flat
	return Steepness * Material.Ripples * Material.Ripples;
}

#define WATER_ANISOTROPY 4 // of the sampler of the waves, in Graphics/RenderPasses/Water.cpp too

// The slope of the surface at Position (x and z, metres) and the mean square of what the pixel can't show.
// Dx and Dy are how far Position moves from a pixel to the next, Steepness is LocalSteepness.
RippleSample EvaluateWaterWaves(Texture2DArray<float4> Waves, SamplerState WaveSampler, float4 Steepness, float2 Position, float2 Dx, float2 Dy, float2 Current, float Usual, FlowCorners Corners, bool Ocean)
{
	const float Time = GPUScene::GPUSceneScene[0].Time;
	RippleSample Result = (RippleSample)0;
	const float Longer = max(dot(Dx, Dx), dot(Dy, Dy)), Shorter = min(dot(Dx, Dx), dot(Dy, Dy));
	for (int Band = 0; Band < WAVE_BANDS; Band++)
	{
		const float Tile = WaveTile(Band);
		WaveAreas Areas = (WaveAreas)0;
		if (Ocean && Band < WAVE_SHAPE_BANDS)
		{
			Areas = Result.Long[Band] = FindWaveAreas(Band, Position);
		}
		if (Steepness[Band] < 1e-7)
		{
			continue;
		}
		if (max(Shorter, Longer / (WATER_ANISOTROPY * WATER_ANISOTROPY)) > Tile * Tile * 0.04) // the sampler sees an even grey
		{
			Result.Lost += Steepness[Band];
			continue;
		}
		RippleSample Wave = (RippleSample)0;
		if (Corners.Any && Band >= 2) // the longer ones are longer than the corners are apart
		{
			for (int i = 0; i < 3; i++)
			{
				[branch] if (Corners.Weight[i] <= 0)
				{
					continue;
				}
				const float2 Moved = (Position - Corners.Current[i] * Time) / Tile + Corners.Start[i] + Band * 0.37;
				const float4 Value = Waves.SampleGrad(WaveSampler, float3(Moved, Band), Dx / Tile, Dy / Tile);
				Wave.Slope += Value.xy * Corners.Weight[i];
				Wave.Lost  += max(Value.w - dot(Value.xy, Value.xy), 0) * Corners.Weight[i] * Corners.Weight[i];
			}
		}
		else
		{
			if (!Ocean || Band >= WAVE_SHAPE_BANDS)
			{
				Areas = FindWaveAreas(Band, Position);
			}
			Wave = SampleWaveBand(Waves, WaveSampler, Band, Areas, Position, Dx, Dy, Current, Usual, Time);
		}
		Result.Slope += Wave.Slope * sqrt(Steepness[Band]);
		Result.Lost  += Wave.Lost * Steepness[Band];
	}
	return Result;
}

///////////////////////////////////////////////////////////////////////////////////////////////
// Caustics: waves bend the sun's light, which draws bright lines on the bed. WaterWaves.hlsl sends light through three of the
// bands, once a frame for all water. A wave twice as steep does at half the depth what the other does at all of it: so a
// texture for a number of products of the two serves every water at any depth.

#define CAUSTIC_BAND   1 // the first of them
#define CAUSTIC_BANDS  3
#define CAUSTIC_LEVELS 7 // four to a layer of the texture, the last of one again the first of the next: any two neighbours are in one sample
#define CAUSTIC_STEP   1.85

// Metres that light is moved by a slope of 1, at a level
float CausticFocus(int Band, float Level)
{
	return WaveTile(Band) * 0.0012 * pow(CAUSTIC_STEP, Level);
}

float SampleCausticLevel(Texture2DArray<float4> Caustics, SamplerState WaveSampler, int Band, float Level, float2 Uv, float Mip)
{
	const int    Layer  = Level > 3 ? 1 : 0;
	const float4 Weight = saturate(1 - abs(Level - Layer * 3 - float4(0, 1, 2, 3)));
	return dot(Caustics.SampleLevel(WaveSampler, float3(Uv, (Band - CAUSTIC_BAND) * 2 + Layer), Mip), Weight) - 1;
}

// How bright the sun is on a bed that is Way metres along its light below the surface at Position, 1 on average.
// Pixel: metres to the next one
float SampleCaustics(Texture2DArray<float4> Caustics, SamplerState WaveSampler, float4 Steepness, float2 Position, float Pixel, float Way, float2 Current, float Usual, FlowCorners Corners, float Time)
{
	// Lines are as wide as the sun is seen, and what a wave gathers the shorter ones on it scatter again: those come first
	float Result = 1, Spread = 0.007 * Way * 0.007 * Way;
	for (int Band = CAUSTIC_BAND + CAUSTIC_BANDS - 1; Band >= CAUSTIC_BAND; Band--)
	{
		const float Tile  = WaveTile(Band);
		const float Moved = 0.25 * Way * sqrt(Steepness[Band]); // a slope turns light by about a quarter of itself
		const float First = CausticFocus(Band, 0);
		const float Level = clamp(log2(max(Moved / First, 1)) / log2(CAUSTIC_STEP), 0, CAUSTIC_LEVELS - 1);
		const float Shown = saturate(Moved / First) * saturate(2 - Moved / CausticFocus(Band, CAUSTIC_LEVELS - 1));
		const float Width = sqrt(Spread + Pixel * Pixel);
		Spread += Moved * Moved;
		if (Shown < 0.02 || Width > Tile * 0.1)
		{
			continue;
		}

		// as EvaluateWaterWaves and SampleWaveBand carry the waves
		const float Mip = log2(max(Width * WAVE_SIZE / Tile, 1));
		float Sum = 0, Squares = 0;
		if (Corners.Any && Band >= 2)
		{
			for (int i = 0; i < 3; i++)
			{
				[branch] if (Corners.Weight[i] > 0)
				{
					Sum += SampleCausticLevel(Caustics, WaveSampler, Band, Level, (Position - Corners.Current[i] * Time) / Tile + Corners.Start[i] + Band * 0.37, Mip) * Corners.Weight[i];
				}
			}
			Squares = 1;
		}
		else
		{
			const WaveAreas Areas  = FindWaveAreas(Band, Position);
			const float     Phase  = frac(0.13 + Band * 0.34);
			const int       Copies = Usual > 0 ? 2 : 1;
			const float     Period = clamp(Tile / max(Usual, 0.01), 2.0, 8.0);
			for (int Copy = 0; Copy < Copies; Copy++)
			{
				const float  Cycle = Copies == 2 ? Time / Period + Phase + Copy * 0.5 : 0;
				const float  Part  = Cycle - floor(Cycle);
				const float  Seen  = Copies == 2 ? 1 - abs(Part * 2 - 1) : 1;
				const float2 Uv    = (Position - Current * ((Part - 0.5) * Period * (Copies - 1))) / Tile;
				for (int Side = 0; Side < 2; Side++)
				{
					const float Weight = Seen * (Side == 0 ? 1 - Areas.Next : Areas.Next);
					if (Weight > 0.01)
					{
						Sum     += SampleCausticLevel(Caustics, WaveSampler, Band, Level, Uv + PatternStart(Areas.Index + Side, (int)floor(Cycle) * 2 + Copy), Mip) * Weight;
						Squares += Weight * Weight;
					}
				}
			}
		}
		Result *= max(1 + Shown * Sum / sqrt(max(Squares, 1e-6)), 0.15);
	}
	return Result;
}

///////////////////////////////////////////////////////////////////////////////////////////////
// Ocean: water whose surface moves (AWater::Ocean). WaterOcean.hlsl puts a grid of vertices around the
// camera where the waves have taken the water; everything is looked up by where that water was at rest.

#define OCEAN_RINGS       10   // of twice the cells each, all in Graphics/RenderPasses/Water.cpp too
#define OCEAN_CELL        0.25 // metres, of the innermost
#define OCEAN_SLOT_HEADER 32   // bytes: SeaState

#define FOAM_ALBEDO       0.8
#define OCEAN_BREAKS      0.19 // waves break where the surface is pressed together by this part: foam covers about 10% in a gale and 0.3% in a breeze, as at sea (Monahan 1980)

#define OCEAN_SLOT(MeshFlags) (((MeshFlags) >> GPUSCENE_MESH_OCEAN_SLOT_SHIFT) & 7u) // 1 + its place in the ocean buffer, 0 for other meshes

struct OceanBufferHeader
{
	uint VertexCount; // of a slot: float4 positions, then as many OceanVertexRest
	uint Indices;     // bytes from the header, u32 triangle list
	uint Slots;       // bytes from the header
	uint SlotSize;
};

struct OceanVertex
{
	float3 Position; // in the world
	float2 Rest;     // x and z of that water without waves
	float3 Motion;   // since the last frame
};

SeaState LoadSeaState(uint64_t Slot)
{
	const float2 Rest = vk::RawBufferLoad<float2>(Slot + 16, 8);
	SeaState Result;
	Result.Steepness = vk::RawBufferLoad<float4>(Slot, 16);
	Result.Peak      = Rest.x;
	Result.Height    = Rest.y;
	return Result;
}

OceanVertex LoadOceanVertex(uint64_t Slot, uint VertexCount, uint Index)
{
	const uint4 Rest = vk::RawBufferLoad<uint4>(Slot + OCEAN_SLOT_HEADER + (uint64_t)(VertexCount + Index) * 16, 16);
	OceanVertex Result;
	Result.Position = vk::RawBufferLoad<float4>(Slot + OCEAN_SLOT_HEADER + (uint64_t)Index * 16, 16).xyz;
	Result.Rest     = asfloat(Rest.xy);
	Result.Motion   = f16tof32(uint3(Rest.z & 0xFFFF, Rest.z >> 16, Rest.w));
	return Result;
}

// For rays: the corners of a triangle, with the place at rest as UV
void LoadOceanTriangle(uint64_t Buffer, uint SlotIndex, uint Triangle, out GPUScene::Vertex A, out GPUScene::Vertex B, out GPUScene::Vertex C)
{
	const OceanBufferHeader Header = vk::RawBufferLoad<OceanBufferHeader>(Buffer, 16);
	const uint3    Indices = vk::RawBufferLoad<uint3>(Buffer + Header.Indices + (uint64_t)Triangle * 12, 4);
	const uint64_t Slot    = Buffer + Header.Slots + (uint64_t)(SlotIndex - 1) * Header.SlotSize;
	GPUScene::Vertex Corners[3];
	for (int i = 0; i < 3; i++)
	{
		const OceanVertex Vertex = LoadOceanVertex(Slot, Header.VertexCount, Indices[i]);
		Corners[i] = (GPUScene::Vertex)0;
		Corners[i].Position       = Vertex.Position;
		Corners[i].Normal         = float3(0, 1, 0);
		Corners[i].TangentAndSign = float4(1, 0, 0, 1);
		Corners[i].UV             = Vertex.Rest;
	}
	A = Corners[0];
	B = Corners[1];
	C = Corners[2];
}

// How far the waves take the water at rest at Position. Cell: the size of the vertex grid there
float3 EvaluateOceanOffset(Texture2DArray<float4> Shape, SamplerState WaveSampler, float4 Steepness, float2 Position, float Cell)
{
	float3 Result = 0;
	for (int Band = 0; Band < WAVE_SHAPE_BANDS; Band++)
	{
		const float     Tile  = WaveTile(Band);
		const float     Mip   = max(log2(Cell * WAVE_SIZE / Tile) + 0.5, 0);
		const WaveAreas Areas = FindWaveAreas(Band, Position);
		const float3    A     = Shape.SampleLevel(WaveSampler, float3(Position / Tile + PatternStart(Areas.Index, 0), Band), Mip).xyz;
		const float3    B     = Shape.SampleLevel(WaveSampler, float3(Position / Tile + PatternStart(Areas.Index + 1, 0), Band), Mip).xyz;
		Result += (A * (1 - Areas.Next) + B * Areas.Next) / length(float2(1 - Areas.Next, Areas.Next)) * sqrt(Steepness[Band]);
	}
	return Result;
}

struct OceanSurface
{
	float3 Normal;
	float  Foam; // how much of it is covered
};

// Ripple is that of all bands, by Position at rest
OceanSurface EvaluateOceanSurface(Texture2DArray<float4> Shape, SamplerState WaveSampler, float4 Steepness, float2 Position, float2 Dx, float2 Dy, RippleSample Ripple)
{
	const float2 Slope = Ripple.Slope;
	float3 Stretch = 0;
	float  Pressed = 0;
	for (int Band = 0; Band < WAVE_SHAPE_BANDS; Band++)
	{
		const float     Tile  = WaveTile(Band);
		const WaveAreas Areas = Ripple.Long[Band];
		float4 A = 0, B = 0;
		[branch] if (Areas.Next < 1)
		{
			A = Shape.SampleGrad(WaveSampler, float3(Position / Tile + PatternStart(Areas.Index, 0), Band + WAVE_SHAPE_BANDS), Dx / Tile, Dy / Tile);
		}
		[branch] if (Areas.Next > 0)
		{
			B = Shape.SampleGrad(WaveSampler, float3(Position / Tile + PatternStart(Areas.Index + 1, 0), Band + WAVE_SHAPE_BANDS), Dx / Tile, Dy / Tile);
		}
		const float     Size  = sqrt(Steepness[Band]);
		Stretch += (A.xyz * (1 - Areas.Next) + B.xyz * Areas.Next) / length(float2(1 - Areas.Next, Areas.Next)) * Size;
		Pressed += lerp(A.w, B.w, Areas.Next) * Size;
	}

	// Across the two ways the surface goes from here, now that the water has moved
	const float2 AlongX = float2(1 + Stretch.x, Stretch.z);
	const float2 AlongZ = float2(Stretch.z, 1 + Stretch.y);
	const float  Area   = max(AlongX.x * AlongZ.y - AlongX.y * AlongZ.x, 0.15); // not folded over
	OceanSurface Result;
	Result.Normal = normalize(float3(Slope.y * AlongX.y - Slope.x * AlongZ.y, Area, Slope.x * AlongZ.x - Slope.y * AlongX.x));
	// A breaking crest is white, what it leaves behind is lace that thins out
	const float Now  = smoothstep(OCEAN_BREAKS * 1.2, OCEAN_BREAKS * 2.5, -(Stretch.x + Stretch.y)) * smoothstep(OCEAN_BREAKS * 0.7, OCEAN_BREAKS * 1.2, Pressed);
	const float Left = smoothstep(OCEAN_BREAKS * 0.7, OCEAN_BREAKS * 2, Pressed);
	Result.Foam   = saturate(Left * 0.6 + Now * 0.6);
	return Result;
}

// Foam is a lace of bubbles that closes as there is more. x: its large pattern, y: its fine one, 0 to 1
float2 SampleFoam(Texture2D<float> Pattern, SamplerState WaveSampler, float2 Position, float2 Dx, float2 Dy)
{
	const float2 Turned = RotateWaves(Position, 0.7), TurnedDx = RotateWaves(Dx, 0.7), TurnedDy = RotateWaves(Dy, 0.7);
	return float2(0.5 * (Pattern.SampleGrad(WaveSampler, Position / 2.3, Dx / 2.3, Dy / 2.3) + Pattern.SampleGrad(WaveSampler, Turned / 9.7, TurnedDx / 9.7, TurnedDy / 9.7)),
		Pattern.SampleGrad(WaveSampler, Turned / 0.83, TurnedDx / 0.83, TurnedDy / 0.83));
}

// The part of Foam that shows. Any value of the pattern is as frequent as any other, so the covered part is Foam.
// Footprint: metres to the next pixel
float ShowFoam(float2 Pattern, float Foam, float Footprint)
{
	const float Sum   = saturate(Pattern.x);
	const float Rank  = Sum < 0.5 ? 2 * Sum * Sum : 1 - 2 * (1 - Sum) * (1 - Sum);
	const float Shown = smoothstep(-0.25, 0.35, Rank - (1 - Foam)) * saturate(Foam * 8) * lerp(0.5 + 0.5 * saturate(Pattern.y), 1, Foam);
	return lerp(Shown, Foam * 0.8, smoothstep(0.1, 0.8, Footprint));
}

float FoamPattern(Texture2D<float> Pattern, SamplerState WaveSampler, float Foam, float2 Position, float2 Dx, float2 Dy)
{
	return ShowFoam(SampleFoam(Pattern, WaveSampler, Position, Dx, Dy), Foam, max(length(Dx), length(Dy)));
}

// Foam that the current carries: a place mixes what the corners around it carry as patterns, with the contrast that one
// has, and only then cuts them at Foam
float FlowFoamPattern(Texture2D<float> Pattern, SamplerState WaveSampler, FlowCorners Corners, float Foam, float2 Position, float2 Dx, float2 Dy, float Time)
{
	if (Foam < 0.01)
	{
		return 0;
	}
	float2 Sum = 0;
	for (int i = 0; i < 3; i++)
	{
		[branch] if (Corners.Weight[i] > 0)
		{
			Sum += (SampleFoam(Pattern, WaveSampler, Position - Corners.Current[i] * Time + Corners.Start[i] * 40, Dx, Dy) - 0.5) * Corners.Weight[i];
		}
	}
	return ShowFoam(0.5 + Sum, Foam, max(length(Dx), length(Dy)));
}

// How deep the water is where Bed is seen behind Surface: straight down to it. Seen from low down that is a hill
// far behind or above the water, which says nothing of the depth: then what the distance to it allows for
float SeenWaterDepth(float3 Surface, float3 Bed)
{
	const float Down   = Surface.y - Bed.y;
	const float Behind = distance(Surface, Bed);
	return max(Down, Behind * 0.15 * saturate(1 - Down / max(Behind * 0.1, 1e-4)));
}

// 0 to 1, steeper than any rapids. The normals are smoothed over the edge of a fall: without a map, which knows where
// the water starts to foam, the face has a say too
float FallShare(WaterPlace Place, float3 Up, float3 Face)
{
	return smoothstep(0.95, 0.75, Up.y) * (Place.Flows ? 1 : smoothstep(0.93, 0.8, abs(Face.y)));
}

// Falling water: white streaks that run down it, few where it goes over the lip and all of it further down.
// Position is in the world, Up the surface's normal
float FallFoam(Texture2D<float> Pattern, SamplerState WaveSampler, WaterPlace Place, float3 Position, float3 Up, float Time, float3 Dx, float3 Dy)
{
	// Seen along x and along z, as it faces more. By its own way down, which turns from pixel to pixel, they would swirl
	const float2 Facing = pow(abs(Up.xz) + 1e-3, 4);
	const float2 Fine   = float2(0.6, 8), Wide = float2(1.5, 19); // metres of a tile across and down
	float Streaks = 0;
	for (int Axis = 0; Axis < 2; Axis++)
	{
		const float2 At   = float2(Axis == 0 ? Position.z : Position.x, -Position.y);
		const float2 AtDx = float2(Axis == 0 ? Dx.z : Dx.x, -Dx.y), AtDy = float2(Axis == 0 ? Dy.z : Dy.x, -Dy.y);
		const float  Slow = Pattern.SampleGrad(WaveSampler, (At - float2(0, Time * 4.0)) / Wide, AtDx / Wide, AtDy / Wide);
		const float  Fast = Pattern.SampleGrad(WaveSampler, (At - float2(0, Time * 5.5)) / Fine + 0.37, AtDx / Fine, AtDy / Fine);
		const float  Thick = WaterNoise(float3((At - float2(0, Time * 3.5)) / float2(0.9, 9), 430 + Axis * 20)); // it comes in strands
		Streaks += (0.55 * Slow + 0.45 * Fast + 0.18 * Thick) * Facing[Axis] / (Facing.x + Facing.y);
	}
	const float Most = Place.Flows ? saturate(Place.Foam * 1.6) : 1;
	return smoothstep(-0.1, 0.45, Streaks - 1.05 + 0.85 * Most) * 0.95 * saturate(Most * 6);
}

#endif
