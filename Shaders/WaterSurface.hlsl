#pragma pack_matrix(row_major)

// The front surface, see Graphics/RenderPasses/Water.cpp: the scene's depth, reflection normal,
// roughness and motion with the nearest water drawn over them.
// FRONT_PASS 0 draws a water mesh, 1 an ocean (WaterOcean.hlsl) and 2 the film
// that its waves leave on the beach: water without depth, on the ground.

#include "GPUScene.hlsli"
#include "Common.hlsli"

struct FrontSurface
{
	float2 Normal    : SV_Target0;
	float  Roughness : SV_Target1;
	float4 Velocity  : SV_Target2;
	uint   Water     : SV_Target3; // PackFrontWater
};

#include "Water.hlsli"

[[vk::binding(4, 2)]] Texture2DArray<float4> Waves;
[[vk::binding(5, 2)]] SamplerState           WaveSampler;
#if FRONT_PASS == 1
[[vk::binding(6, 2)]] Texture2DArray<float4> Shape;
#endif
[[vk::binding(7, 2)]] Texture2D<float>       BubblePattern;
[[vk::binding(8, 2)]] Texture2D<float>       BedDepth; // the scene's
#if FRONT_PASS != 2
[[vk::binding(9, 2)]] Texture2DArray<float4> Caustics;
#endif
[[vk::binding(10, 2)]] SamplerState          FoamSampler;

[[vk::push_constant]]
struct _Params
{
	uint     ObjectId;
	uint     OceanVertexCount;
	uint64_t OceanSlot;
	float    PreviousTime; // of the last frame, for pass 0
	float    Level;        // of the ocean at rest, for pass 2
	uint     Caustics;     // 0: none
} Parameters;

#if FRONT_PASS == 2

float4 VSMain(uint VertexId : SV_VertexID) : SV_POSITION
{
	return float4(VertexId == 1 ? 3 : -1, VertexId == 2 ? 3 : -1, 0, 1);
}

FrontSurface PSMain(float4 Pos : SV_POSITION)
{
	const float          Depth  = BedDepth.Load(int3(Pos.xy, 0));
	const GPUSceneStruct Scene  = GPUScene::GPUSceneScene[0];
	const float3         Ground = ReconstructWorldPositionFromDepth(uint2(Pos.xy), Depth, (uint2)Scene.RenderSize, Scene.CameraCur.InverseViewProjectionMatrix);
	const float          Height = Ground.y - Parameters.Level;
	const SeaState       Sea    = LoadSeaState(Parameters.OceanSlot);
	if (!IsSceneDepth(Depth) || Height < -0.5 || Height > min(0.3 * Sea.Height, 1)) // no wave gets higher
	{
		discard;
	}

	const GPUSceneMeshCompact Mesh  = GPUScene::GPUSceneMeshes[Parameters.ObjectId];
	const WaterPlace          Place = FindWaterPlace(Mesh, Ground.xz, 1e6);
	const ShoreWave           Shore = EvaluateShoreWave(Place, Sea, Ground.xz, Scene.Time, 0);
	if (Height >= Shore.RunHeight || Shore.RunHeight < 0.005)
	{
		discard;
	}

	// It sinks into the sand within seconds, not everywhere alike
	const float Since = SinceShoreWave(Shore, Height);
	const float Holds = 3.2 + 1.3 * WaterNoise(float3(Ground.xz / 2.7, 450)) + 0.6 * WaterNoise(float3(Ground.xz / 0.6, 460));
	const float Left  = 1 - Since / max(Holds, 0.5);
	const float Edge  = smoothstep(0, 0.45, Left) * smoothstep(0, 0.12, 1 - Height / Shore.RunHeight);
	if (Edge <= 0.03)
	{
		discard;
	}

	const float2 Slope  = -Place.ToBeach * 0.045 + 0.02 * float2(WaterNoise(float3(Ground.xz / 0.35, Scene.Time * 0.8 + 470)), WaterNoise(float3(Ground.xz / 0.35, Scene.Time * 0.8 + 480))) * saturate(Left);
	const float  Dither = frac(52.9829189 * frac(dot(Pos.xy, float2(0.06711056, 0.00583715))));
	const float4 Clip     = mul(Scene.CameraCur.ViewProjectionMatrix, float4(Ground, 1)) * float4(1, -1, 1, 1);
	const float4 ClipPrev = mul(Scene.CameraPrev.ViewProjectionMatrix, float4(Ground, 1)) * float4(1, -1, 1, 1);

	FrontSurface Result;
	Result.Normal    = NormalEncode(normalize(float3(-Slope.x, 1, -Slope.y)));
	Result.Roughness = lerp(0.3, 0.06, saturate(Left * 1.5)) * LoadWaterMaterial(Mesh.MaterialId()).Smoother;
	Result.Velocity  = float4(Clip.xy / Clip.w - Scene.CameraCur.Jittering * float2(1, -1) - ClipPrev.xy / ClipPrev.w + Scene.CameraPrev.Jittering * float2(1, -1), clamp(ClipPrev.w - Clip.w, -MOTION_DEPTH_INVALID, MOTION_DEPTH_INVALID), 0);
	Result.Water     = PackFrontWater(Mesh.MaterialId(), 0, true, Edge, 1, Dither);
	return Result;
}

#else

struct VS_TO_PS
{
	float4 Pos      : SV_POSITION;
	float3 Normal   : NORMAL0;
	float3 Tangent  : NORMAL1;
	float3 WorldPos : POSITION0;
#if FRONT_PASS == 1
	float2 Rest     : POSITION4; // where this water is without waves
#endif
	float4 Clip     : POSITION1;
	float4 ClipPrev : POSITION2;
	nointerpolation float4 Steepness : POSITION3; // SeaState
	nointerpolation float2 PeakHeight : POSITION5;
};

#if FRONT_PASS == 1

VS_TO_PS VSMain(uint VertexId : SV_VertexID)
{
	const OceanVertex Vertex = LoadOceanVertex(Parameters.OceanSlot, Parameters.OceanVertexCount, VertexId);

	VS_TO_PS Out;
	Out.WorldPos = Vertex.Position;
	Out.Rest     = Vertex.Rest;
	Out.Normal   = float3(0, 1, 0);
	Out.Tangent  = 0;
	Out.Clip     = mul(GPUScene::GPUSceneScene[0].CameraCur.ViewProjectionMatrix, float4(Vertex.Position, 1)) * float4(1, -1, 1, 1);
	Out.ClipPrev = mul(GPUScene::GPUSceneScene[0].CameraPrev.ViewProjectionMatrix, float4(Vertex.Position - Vertex.Motion, 1)) * float4(1, -1, 1, 1);
	Out.Pos      = Out.Clip;
	const SeaState Sea = LoadSeaState(Parameters.OceanSlot);
	Out.Steepness  = Sea.Steepness;
	Out.PeakHeight = float2(Sea.Peak, Sea.Height);
	return Out;
}

#else

// Drawn by GPUResources::DrawMesh: the instance is the cluster id
VS_TO_PS VSMain(uint VertexId : SV_VertexID, uint ClusterId : SV_InstanceID)
{
	const GPUSceneMeshCompact Mesh   = GPUScene::GPUSceneMeshes[Parameters.ObjectId];
	const GPUScene::Vertex    Vertex = GPUScene::FetchClusterVertex(GPUScene::LoadClusterVertexSource(Mesh, ClusterId), VertexId);
	float4 World     = float4(mul(Mesh.Transform, float4(Vertex.Position, 1)), 1);
	float4 WorldPrev = float4(mul(GPUScene::LoadPreviousTransform(Parameters.ObjectId, Mesh), float4(Vertex.Position, 1)), 1);
	if (GPUScene::LoadWater(Mesh).Flow != 0)
	{
		const float2     Rest  = World.xz;
		const WaterPlace Place = FindWaterPlace(Mesh, Rest, 0);
		World.y     += abs(Place.Raised) * RaisedNow(Rest, GPUScene::GPUSceneScene[0].Time);
		WorldPrev.y += abs(Place.Raised) * RaisedNow(Rest, Parameters.PreviousTime);
	}

	VS_TO_PS Out;
	Out.WorldPos = World.xyz;
	Out.Normal   = mul(MeshNormalMatrix(Mesh.Transform), Vertex.Normal);
	Out.Tangent  = mul((float3x3)Mesh.Transform, Vertex.TangentAndSign.xyz);
	// Y down, as on the screen: motion and jitter are in that space (VisBufferVelocity)
	Out.Clip     = mul(GPUScene::GPUSceneScene[0].CameraCur.ViewProjectionMatrix, World) * float4(1, -1, 1, 1);
	Out.ClipPrev = mul(GPUScene::GPUSceneScene[0].CameraPrev.ViewProjectionMatrix, WorldPrev) * float4(1, -1, 1, 1);
	Out.Pos      = Out.Clip;
	const SeaState Sea = FindSeaState(Mesh);
	Out.Steepness  = Sea.Steepness;
	Out.PeakHeight = float2(Sea.Peak, Sea.Height);
	return Out;
}

#endif

FrontSurface PSMain(VS_TO_PS In)
{
	const GPUSceneMeshCompact Mesh     = GPUScene::GPUSceneMeshes[Parameters.ObjectId];
	const WaterMaterial       Material = LoadWaterMaterial(Mesh.MaterialId());
	const GPUViewCamera       Camera   = GPUScene::GPUSceneScene[0].CameraCur;
	const float               Time     = GPUScene::GPUSceneScene[0].Time;
	const float3 V = normalize(Camera.CameraPosition.xyz - In.WorldPos);
	const float3 WorldDx = ddx(In.WorldPos), WorldDy = ddy(In.WorldPos);

#if FRONT_PASS == 1
	const float2 Position = In.Rest;
#else
	const float2 Position = In.WorldPos.xz;
#endif
	const float2 Dx = ddx(Position), Dy = ddy(Position);

	const float  BedDevice = BedDepth.Load(int3(In.Pos.xy, 0));
	const float3 Bed       = ReconstructWorldPositionFromDepth(uint2(In.Pos.xy), BedDevice, (uint2)GPUScene::GPUSceneScene[0].RenderSize, Camera.InverseViewProjectionMatrix);
	const float3 BedDx     = ddx(Bed), BedDy = ddy(Bed);

	// Under the ground. The depth test says the same, but only after all of this: a shader that discards is tested last.
	// No derivatives after here
	if (In.Pos.z < BedDevice)
	{
		discard;
	}

	const SeaState   Sea   = { In.Steepness, In.PeakHeight.x, In.PeakHeight.y };
	const WaterPlace Place = FindWaterPlace(Mesh, Position, FRONT_PASS == 1 ? 1e6 : LAP_REACH);

	float3 Up = normalize(In.Normal);
	Up = Up.y < 0 ? -Up : Up;

	const float  Flow    = GPUScene::LoadWater(Mesh).Flow;
	const float  Usual   = abs(Flow);
	const float2 Along   = In.Tangent.xz;
	const float2 Current = Place.Flows ? Place.Current : Usual != 0 && dot(Along, Along) > 1e-8 ? normalize(Along) * Flow : 0;

	// How deep it is right here. The bed is seen further out than the water over it: the ground is taken to go on as it does
	// there, which holds for less than a metre and not where a rock ends in front of the bed
	const float3 BedNormal = normalize(cross(BedDx, BedDy) + float3(0, 1e-12, 0));
	const float  BedHere   = abs(dot(BedNormal, In.WorldPos - Bed)) / max(abs(BedNormal.y), 0.3);
	const float  Behind    = distance(In.WorldPos, Bed);
	const float  Broken    = saturate(4 * max(length(BedDx), length(BedDy)) / max(Behind, 1e-4) - 1);
	float        BedBelow  = IsSceneDepth(BedDevice) ? lerp(BedHere, SeenWaterDepth(In.WorldPos, Bed), max(Broken, smoothstep(0.3, 0.8, Behind))) : 1e3;

	const float4 Steepness = LocalSteepness(Material, Sea, Place, Position, Current, Time);
	const FlowCorners Corners = FindFlowCorners(Mesh, FRONT_PASS != 1 && Place.Flows, Place, Position);
	RippleSample Ripple    = EvaluateWaterWaves(Waves, WaveSampler, Steepness, Position, Dx, Dy, Current, Usual, Corners, FRONT_PASS == 1);
	float        Foam      = 0;
	float        Fall      = 0;
#if FRONT_PASS == 1
	const ShoreWave Shore = EvaluateShoreWave(Place, Sea, Position, Time, min(length(Dx), length(Dy)));
	Ripple.Slope += Shore.Slope;
	const OceanSurface Ocean = EvaluateOceanSurface(Shape, WaveSampler, Steepness, Position, Dx, Dy, Ripple);
	// where it runs up the beach the edge is white, and lace is left behind it
	const float Rim = Shore.Run * smoothstep(0.1, 0.4, Sea.Height) * (0.55 * exp(-BedBelow / 0.05) + 0.4 * exp(-BedBelow / 0.35));
	Foam = FoamPattern(BubblePattern, FoamSampler, saturate(max(Ocean.Foam, Shore.Foam) + Rim), Position, Dx, Dy);
	float3 N = Ocean.Normal;
#else
	const float Texels = max(length(Dx), length(Dy)) / 0.5;
	const float Shown  = saturate(1.5 - Texels * 0.5); // the map has no mips
	if (dot(Place.RaisedSlope, Place.RaisedSlope) > 1e-6)
	{
		Ripple.Slope += RaisedSlopeNow(Place, Position, Time) * Shown;
		Ripple.Lost  += dot(Place.RaisedSlope, Place.RaisedSlope) * (1 - Shown);
	}
	if (BedBelow < 0.1 || Place.Shore < LAP_REACH)
	{
		const LapWave Lap = EvaluateLapWave(Place, Sea, Position, Time);
		Ripple.Slope += Lap.Slope * saturate(1.5 - Texels);
		BedBelow     -= Lap.Lowered;
	}

	const float Speed = length(Current);
	if (Place.Flows)
	{
		// fast water is white where it meets a rock or a bank
		const float Rim = saturate(1 - BedBelow / 0.12) * saturate(Speed * 0.5 - 0.4) * 0.7;
		Foam = FlowFoamPattern(BubblePattern, FoamSampler, Corners, saturate(Place.Foam * 0.95 + Rim), Position, Dx, Dy, Time);
	}
	Fall = Usual > 0 ? FallShare(Place, Up, normalize(cross(WorldDx, WorldDy))) : 0;
	if (Fall > 0)
	{
		Foam = lerp(Foam, FallFoam(BubblePattern, FoamSampler, Place, In.WorldPos, Up, Time, WorldDx, WorldDy), Fall);
	}
	float3 N = normalize(Up - float3(Ripple.Slope.x, 0, Ripple.Slope.y));
#endif

	// It comes in over some depth, and not as straight as the ground's triangles are. Foam ends where it ends
	float Edge = 1;
	if (BedBelow < Material.ShoreFade * 2.5)
	{
		const float Uneven = 1 + 0.5 * WaterNoise(float3(Position * 1.1, 390)) + 0.35 * WaterNoise(float3(Position * 5, 410));
		Edge = smoothstep(0, 1, BedBelow / max(Material.ShoreFade * clamp(Uneven, 0.3, 2.4) * (1 - 0.85 * Foam), 0.01));
	}
	if (Edge <= 0)
	{
		discard;
	}

	// A wave turned so far that it mirrors what is below the water is hidden behind another one:
	// it is turned back until its reflection leaves the surface
	const float3 R     = reflect(-V, N);
	const float  Below = 0.02 - dot(R, Up);
	if (Below > 0)
	{
		N = normalize(V + normalize(R + Up * Below));
	}

	// The sun on the bed: its light came in through the surface further towards the sun
	float Bright = 1;
	const float3 Sun = normalize(GPUScene::GPUSceneScene[0].SunDirection.xyz);
	if (Parameters.Caustics != 0 && Sun.y > 0.02 && BedBelow > 0.01 && Foam < 0.95 && min(Material.Extinction.g, Material.Extinction.b) * BedBelow < 1.7) // else it is hardly seen
	{
		const float2 Aside = Sun.xz / WATER_IOR;
		const float  Down  = sqrt(1 - dot(Aside, Aside));
		const float2 Under = Behind * abs(V.y) < 0.2 ? Position : Bed.xz; // Bed is another place where a rock ends
		const float  Seen  = SampleCaustics(Caustics, WaveSampler, Steepness, Under + Aside / Down * BedBelow, sqrt(length(Dx) * length(Dy)), BedBelow / Down, Current, Usual, Corners, Time);
		Bright = lerp(Seen, 1, max(Foam, Fall));
	}

	FrontSurface Result;
	Result.Normal    = NormalEncode(N);
	Result.Roughness = clamp(pow(Ripple.Lost, 0.25), 0.03, WATER_ROUGHEST); // alpha squared is the mean square slope
	Result.Velocity  = float4(0, 0, MOTION_DEPTH_INVALID, 0);
	Result.Roughness = lerp(Result.Roughness, WATER_ROUGHEST, Foam) * Material.Smoother; // what reflections see, WaterShading.hlsl gets the real one back
	const float Dither = frac(52.9829189 * frac(dot(In.Pos.xy, float2(0.06711056, 0.00583715))));
	// Rays may find an ocean flat: from a surface that is above or below that they would see it
	Result.Water     = PackFrontWater(Mesh.MaterialId(), Foam, FRONT_PASS == 1, Edge, Bright, Dither);

	// as VisBufferVelocity
	if ((FRONT_PASS == 1 || (Mesh.Flags() & GPUSCENE_MESH_FLAG_MOTION_VALID) != 0) && In.ClipPrev.w > 0)
	{
		const float2 Current2 = In.Clip.xy / In.Clip.w - GPUScene::GPUSceneScene[0].CameraCur.Jittering * float2(1, -1);
		const float2 Previous = In.ClipPrev.xy / In.ClipPrev.w - GPUScene::GPUSceneScene[0].CameraPrev.Jittering * float2(1, -1);
		Result.Velocity = float4(Current2 - Previous, clamp(In.ClipPrev.w - In.Clip.w, -MOTION_DEPTH_INVALID, MOTION_DEPTH_INVALID), 0);
	}
	return Result;
}

#endif
