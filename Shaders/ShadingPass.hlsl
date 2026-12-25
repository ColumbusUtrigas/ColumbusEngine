#pragma pack_matrix(row_major)

// The shading pass: everything a pixel's look depends on, in one place. The surface is rebuilt
// from the visibility buffer (VisibilityBuffer.hlsli), its material sampled in full, decals
// applied, then direct light, indirect light (lightmaps or GI, reflections and captures) and
// emission are summed. Material features live here, not in GBuffer targets: the thin GBuffer
// only holds what other passes read before this one.

#define MATERIAL_SAMPLE_EXPLICIT_ONLY 1

// Versions per tile bin, see ShadingClassify.hlsl and ShadingTiles.hlsli. SHADING_TIER 0: base and
// transmission, 1: + coat, thin film, anisotropy, 2: + glints, retroreflection (everything).
// HEAVY_LIGHTS 0 compiles out rectangle and disc lights and the inline contact shadows of local
// lights (ContactShadowMarch). DECALS 0 compiles out decals: they cost 14-17 registers in the
// light versions, a step of occupancy. Tier 2 with heavy lights and decals is also the
// unclassified version, dispatched over the whole screen.
#ifndef SHADING_TIER
#define SHADING_TIER 2
#endif
#ifndef HEAVY_LIGHTS
#define HEAVY_LIGHTS 1
#endif
#ifndef DECALS
#define DECALS 1
#endif
#define BRDF_NO_LAYERS       (SHADING_TIER < 1)
#define BRDF_NO_GLINTS_RETRO (SHADING_TIER < 2)

// Glints need the pixel footprint, which only this pass has, and the noise map, see Glints.hlsli
#define BRDF_GLINTS (SHADING_TIER >= 2)
[[vk::binding(11, 2)]] Texture2D<float4> GlintNoiseMap;

#include "GPUScene.hlsli"
#include "Common.hlsli"
#include "BRDF.hlsli"
#include "SkyLight.hlsli"
#include "Lightmaps/LightmapSH.hlsli"
#include "VisibilityBuffer.hlsli"
#include "TiledLightsCommon.hlsli"
#include "ShadingTiles.hlsli"
#define DECALS_BINDING      9
#define DECAL_TILES_BINDING 14
#include "Decals.hlsli"

// sets 0 and 1 are the GPUScene's, 2 the pass's own, 3 RT shadow masks, 4 captures, 5 shadow maps
#define REFLECTION_CAPTURES_SET 4
#include "ReflectionCaptures/ReflectionCapturesCommon.hlsli"
#define SHADOW_MAP_SET 5
#include "ShadowMaps.hlsli"

[[vk::binding(0, 2)]] Texture2D<uint> VisBuffer;
[[vk::binding(1, 2)]] Texture2D<float> GBufferDepth;
[[vk::binding(2, 2)]] Texture2D        GBufferReflections; // incoming radiance of the reflection lobe
[[vk::binding(3, 2)]] Texture2D        GBufferGI;
[[vk::binding(4, 2)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> LightingOutput;
[[vk::binding(5, 2)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> MaterialDebugOutput;
[[vk::binding(6, 2)]] Texture2D LTC_1;
[[vk::binding(7, 2)]] Texture2D LTC_2;
[[vk::binding(8, 2)]] SamplerState LTC_Sampler;
#if USE_TILED_LIGHTS
[[vk::binding(10, 2)]] StructuredBuffer<uint> LightTiles;
#endif
[[vk::binding(12, 2)]] StructuredBuffer<uint> ShadingTiles; // this version's tile list, see ShadingTiles.hlsli
[[vk::binding(13, 2)]] Texture2D<float> ContactShadowsSun;   // see ContactShadowsSun.hlsl, read for the directional light with GPULIGHT_FLAG_CONTACT_SHADOW

[[vk::binding(15, 2)]] Texture2D<uint> FrontWater;          // not 0 where water covers the pixel, see Water.cpp

[[vk::binding(16, 2)]] Texture2D<float3> GIReflection;       // what rough surfaces reflect as RTGI sees it, with HasGIReflection

[[vk::binding(0, 3)]] RWTexture2D<float> ShadowTextures[1000];

// Values match EShadingPassDebug in GBuffer.cpp
#define SHADING_DEBUG_NONE             0
#define SHADING_DEBUG_ALBEDO           1
#define SHADING_DEBUG_METALLIC         2
#define SHADING_DEBUG_LIGHTMAP_DENSITY 3
#define SHADING_DEBUG_LIGHTMAP_DIFFUSE 4
#define SHADING_DEBUG_MATERIAL_AO      5
#define SHADING_DEBUG_SHADING_TILES    6
#define SHADING_DEBUG_MESH_LODS        7
#define SHADING_DEBUG_MESH_CLUSTERS    8

[[vk::push_constant]]
struct _Params
{
	uint DebugMode;
	uint TileListOffset; // first entry of this version's list in ShadingTiles, ~0u: whole screen
	uint Bin;            // of this version, for the tiles view; ~0u when not classified
	uint HasWater;       // FrontWater is the frame's
	uint HasGIReflection;
} Parameters;

static const float LTC_LUT_SIZE = 64.0;
static const float LTC_LUT_SCALE = (LTC_LUT_SIZE - 1.0) / LTC_LUT_SIZE;
static const float LTC_LUT_BIAS = 0.5 / LTC_LUT_SIZE;



// LTC CODE

// Vector form without project to the plane (dot with the normal)
// Use for proxy sphere clipping
float3 IntegrateEdgeVec(float3 v1, float3 v2)
{
	// Using built-in acos() function will result flaws
	// Using fitting result for calculating acos()
	float x = dot(v1, v2);
	float y = abs(x);

	float a = 0.8543985 + (0.4965155 + 0.0145206 * y) * y;
	float b = 3.4175940 + (4.1616724 + y) * y;
	float v = a / b;

	float theta_sintheta = (x > 0.0) ? v : 0.5 * rsqrt(max(1.0 - x * x, 1e-7)) - v;

	return cross(v1, v2) * theta_sintheta;
}

float3 LTC_Evaluate_Rect(float3 N, float3 V, float3 P, float3x3 Minv, float3 points[4], bool twoSided)
{
	// construct orthonormal basis around N
	float3 T1, T2;
	T1 = normalize(V - N * dot(V, N));
	T2 = cross(N, T1);

	// rotate area light in (T1, T2, N) basis
	Minv = mul(transpose(Minv), float3x3(T1, T2, N)); // me: rearranged some transpositions
	// Minv = mul(Minv, transpose(float3x3(N, T2, T1)) );

	// polygon (allocate 4 vertices for clipping)
	float3 L[4];
	// transform polygon from LTC back to origin Do (cosine weighted)
	L[0] = mul(Minv, (points[0] - P));
	L[1] = mul(Minv, (points[1] - P));
	L[2] = mul(Minv, (points[2] - P));
	L[3] = mul(Minv, (points[3] - P));

	// use tabulated horizon-clipped sphere
	// check if the shading point is behind the light
	float3 dir = points[0] - P; // LTC space
	float3 lightNormal = cross(points[1] - points[0], points[3] - points[0]);
	bool behind = (dot(dir, lightNormal) < 0.0);

	// cos weighted space
	L[0] = normalize(L[0]);
	L[1] = normalize(L[1]);
	L[2] = normalize(L[2]);
	L[3] = normalize(L[3]);

	// integrate
	float3 vsum = float3(0,0,0);
	vsum += IntegrateEdgeVec(L[0], L[1]);
	vsum += IntegrateEdgeVec(L[1], L[2]);
	vsum += IntegrateEdgeVec(L[2], L[3]);
	vsum += IntegrateEdgeVec(L[3], L[0]);

	// form factor of the polygon in direction vsum
	float len = length(vsum);

	float z = vsum.z / len;
	if (behind)
		z = -z;

	float2 uv = float2(z * 0.5f + 0.5f, len); // range [0, 1]
	uv = uv * LTC_LUT_SCALE + LTC_LUT_BIAS;

	// Fetch the form factor for horizon clipping
	float scale = LTC_2.SampleLevel(LTC_Sampler, uv, 0).w;

	float sum = len * scale;
	if (!behind && !twoSided)
		sum = 0.0;

	// Outgoing radiance (solid angle) for the entire polygon
	float3 Lo_i = float3(sum, sum, sum);
	return Lo_i;
}

// LTC CODE


// LTC DISC CODE

// An extended version of the implementation from
// "How to solve a cubic equation, revisited"
// http://momentsingraphics.de/?p=105
float3 SolveCubic(float4 Coefficient)
{
    // Normalize the polynomial
    Coefficient.xyz /= Coefficient.w;
    // Divide middle coefficients by three
    Coefficient.yz /= 3.0;

    float A = Coefficient.w;
    float B = Coefficient.z;
    float C = Coefficient.y;
    float D = Coefficient.x;

    // Compute the Hessian and the discriminant
    float3 Delta = float3(
        -Coefficient.z*Coefficient.z + Coefficient.y,
        -Coefficient.y*Coefficient.z + Coefficient.x,
        dot(float2(Coefficient.z, -Coefficient.y), Coefficient.xy)
    );

    float Discriminant = dot(float2(4.0*Delta.x, -Delta.y), Delta.zy);

    float3 RootsA, RootsD;

    float2 xlc, xsc;

    // Algorithm A
    {
        float A_a = 1.0;
        float C_a = Delta.x;
        float D_a = -2.0*B*Delta.x + Delta.y;

        // Take the cubic root of a normalized complex number
        float Theta = atan2(sqrt(Discriminant), -D_a)/3.0;

        float x_1a = 2.0*sqrt(-C_a)*cos(Theta);
        float x_3a = 2.0*sqrt(-C_a)*cos(Theta + (2.0/3.0)*PI);

        float xl;
        if ((x_1a + x_3a) > 2.0*B)
            xl = x_1a;
        else
            xl = x_3a;

        xlc = float2(xl - B, A);
    }

    // Algorithm D
    {
        float A_d = D;
        float C_d = Delta.z;
        float D_d = -D*Delta.y + 2.0*C*Delta.z;

        // Take the cubic root of a normalized complex number
        float Theta = atan2(D*sqrt(Discriminant), -D_d)/3.0;

        float x_1d = 2.0*sqrt(-C_d)*cos(Theta);
        float x_3d = 2.0*sqrt(-C_d)*cos(Theta + (2.0/3.0)*PI);

        float xs;
        if (x_1d + x_3d < 2.0*C)
            xs = x_1d;
        else
            xs = x_3d;

        xsc = float2(-D, xs + C);
    }

    float E =  xlc.y*xsc.y;
    float F = -xlc.x*xsc.y - xlc.y*xsc.x;
    float G =  xlc.x*xsc.x;

    float2 xmc = float2(C*F - B*G, -B*F + C*E);

    float3 Root = float3(xsc.x/xsc.y, xmc.x/xmc.y, xlc.x/xlc.y);

    if (Root.x < Root.y && Root.x < Root.z)
        Root.xyz = Root.yxz;
    else if (Root.z < Root.x && Root.z < Root.y)
        Root.xyz = Root.xzy;

    return Root;
}

float sqr(float x) { return x*x; }

float3 LTC_Evaluate_Disc(float3 N, float3 V, float3 P, float3x3 Minv, float3 points[4], bool twoSided)
{
    // construct orthonormal basis around N
    float3 T1, T2;
    T1 = normalize(V - N*dot(V, N));
    T2 = cross(N, T1);

	Minv = transpose(Minv);

    // rotate area light in (T1, T2, N) basis
    float3x3 R = float3x3(T1, T2, N);
    // float3x3 R = transpose(float3x3(T1, T2, N));

    // polygon (allocate 5 vertices for clipping)
    float3 L_[3];
    L_[0] = mul(R, points[0] - P);
    L_[1] = mul(R, points[1] - P);
    L_[2] = mul(R, points[2] - P);

    float3 Lo_i = float3(0,0,0);

    // init ellipse
    float3 C  = 0.5 * (L_[0] + L_[2]);
    float3 V1 = 0.5 * (L_[1] - L_[2]);
    float3 V2 = 0.5 * (L_[1] - L_[0]);

    C  = mul(Minv, C);
    V1 = mul(Minv, V1);
    V2 = mul(Minv, V2);

	if (!twoSided && dot(cross(V1, V2), C) > 0.0)
	{
		return float3(0, 0, 0);
	}

    // compute eigenvectors of ellipse
    float a, b;
    float d11 = dot(V1, V1);
    float d22 = dot(V2, V2);
    float d12 = dot(V1, V2);
    if (abs(d12)/sqrt(d11*d22) > 0.0001)
    {
        float tr = d11 + d22;
        float det = -d12*d12 + d11*d22;

        // use sqrt matrix to solve for eigenvalues
        det = sqrt(det);
        float u = 0.5*sqrt(tr - 2.0*det);
        float v = 0.5*sqrt(tr + 2.0*det);
        float e_max = sqr(u + v);
        float e_min = sqr(u - v);

        float3 V1_, V2_;

        if (d11 > d22)
        {
            V1_ = d12*V1 + (e_max - d11)*V2;
            V2_ = d12*V1 + (e_min - d11)*V2;
        }
        else
        {
            V1_ = d12*V2 + (e_max - d22)*V1;
            V2_ = d12*V2 + (e_min - d22)*V1;
        }

        a = 1.0 / e_max;
        b = 1.0 / e_min;
        V1 = normalize(V1_);
        V2 = normalize(V2_);
    }
    else
    {
        a = 1.0 / dot(V1, V1);
        b = 1.0 / dot(V2, V2);
        V1 *= sqrt(a);
        V2 *= sqrt(b);
    }

    float3 V3 = cross(V1, V2);
    if (dot(C, V3) < 0.0)
        V3 *= -1.0;

    float L  = dot(V3, C);
    float x0 = dot(V1, C) / L;
    float y0 = dot(V2, C) / L;

    float E1 = rsqrt(a);
    float E2 = rsqrt(b);

    a *= L*L;
    b *= L*L;

    float c0 = a*b;
    float c1 = a*b*(1.0 + x0*x0 + y0*y0) - a - b;
    float c2 = 1.0 - a*(1.0 + x0*x0) - b*(1.0 + y0*y0);
    float c3 = 1.0;

    float3 roots = SolveCubic(float4(c0, c1, c2, c3));
    float e1 = roots.x;
    float e2 = roots.y;
    float e3 = roots.z;

    float3 avgDir = float3(a*x0/(a - e2), b*y0/(b - e2), 1.0);

    float3x3 rotate = float3x3(V1, V2, V3);

    avgDir = mul(rotate, avgDir);
    avgDir = normalize(avgDir);

    float L1 = sqrt(-e2/e3);
    float L2 = sqrt(-e2/e1);

    float formFactor = L1*L2*rsqrt((1.0 + L1*L1)*(1.0 + L2*L2));

    // use tabulated horizon-clipped sphere
    float2 uv = float2(avgDir.z*0.5 + 0.5, formFactor);
    uv = uv * LTC_LUT_SCALE + LTC_LUT_BIAS;
	float scale = LTC_2.SampleLevel(LTC_Sampler, uv, 0).w;

    float spec = formFactor*scale;

    Lo_i = float3(spec, spec, spec);

    return float3(Lo_i);
}

// LTC DISC CODE



// Inverse LTC matrix for a GGX lobe; T2 gets the Fresnel scale and bias
float3x3 LTC_InverseMatrix(float Roughness, float NdotV, out float4 T2)
{
	// use roughness and sqrt(1-cos_theta) to sample M_texture
	float2 UV = float2(Roughness, sqrt(1.0f - NdotV));
	UV = UV * LTC_LUT_SCALE + LTC_LUT_BIAS;

	const float4 T1 = LTC_1.SampleLevel(LTC_Sampler, UV, 0); // 4 parameters for inverse_M
	T2              = LTC_2.SampleLevel(LTC_Sampler, UV, 0); // 2 parameters for Fresnel

	return float3x3(
		float3(T1.x, 0, T1.y),
		float3(0,    1,    0),
		float3(T1.z, 0, T1.w)
	);
}

#if HEAVY_LIGHTS
// Inline contact shadow of a local light, as in Unreal's deferred lights: a few dithered depth
// buffer reads along the ray toward the light over Length world units; a hit is a depth in front
// of the ray by less than one step's depth (the assumed thickness). Returns 0 in shadow, 1 lit.
// The dither varies per frame with the TAA jitter, which then resolves the noise.
static const uint  ContactShadowSteps        = 8;
static const float ContactShadowNormalOffset = 0.003; // of the view depth

float ContactShadowMarch(float3 WP, float3 N, float3 L, float Length, uint2 Pixel, uint2 RenderSize)
{
	const GPUViewCamera Camera = GPUScene::GPUSceneScene[0].CameraCur;

	// Start a few pixels off the surface: a light grazing a flat surface would otherwise march along
	// it and hit its own depth. The pixel footprint grows with view depth (~0.001 per metre at 1080p).
	const float ViewDepth = dot(WP - Camera.CameraPosition.xyz, Camera.CameraForward.xyz);
	WP += N * (ViewDepth * ContactShadowNormalOffset);

	const float4 StartClip = mul(Camera.ViewProjectionMatrix, float4(WP, 1));
	const float4 EndClip   = mul(Camera.ViewProjectionMatrix, float4(WP + L * Length, 1));
	const float4 DepthClip = mul(Camera.ViewProjectionMatrix, float4(WP + Camera.CameraForward.xyz * Length, 1));
	if (EndClip.w <= 1e-4 || DepthClip.w <= 1e-4)
	{
		return 1; // ray toward the camera through the near plane: leave to the shadow maps
	}

	const float3 Start = StartClip.xyz / StartClip.w;
	const float3 Step  = (EndClip.xyz / EndClip.w - Start) / ContactShadowSteps;
	const float  Tolerance = abs(DepthClip.z / DepthClip.w - Start.z) / ContactShadowSteps * 2.0;

	const float2 Seed   = float2(Pixel) + frac(Camera.Jittering * 4096.0) * 64.0;
	const float  Dither = frac(52.9829189 * frac(dot(Seed, float2(0.06711056, 0.00583715)))); // interleaved gradient noise

	[loop]
	for (uint i = 0; i < ContactShadowSteps; i++)
	{
		const float3 P  = Start + Step * (i + Dither);
		const float2 UV = NDCToScreenUV(P.xy);
		if (any(UV <= 0) || any(UV >= 1))
		{
			break;
		}

		const float SceneDepth = GBufferDepth[uint2(UV * RenderSize)];
		const float Delta      = SceneDepth - P.z; // reverse Z: positive when the scene is in front
		if (Delta > 0 && Delta < Tolerance)
		{
			return 0;
		}
	}
	return 1;
}
#endif

[numthreads(ShadingTileSize, ShadingTileSize, 1)]
void main(uint3 dtid : SV_DispatchThreadID, uint3 Group : SV_GroupID, uint3 GroupThread : SV_GroupThreadID)
{
	const uint2 RenderSize = GPUScene::GPUSceneScene[0].RenderSize;

	// Every version keeps the same bindings, so the pass binds its descriptor sets once for all of
	// them (GBuffer.cpp); this never runs and only stops the compiler dropping unused resources.
	// TODO: build one pipeline layout per shader file from all its permutations' reflection (or
	// from the C++ Bind description) instead of per permutation, then remove this.
	if (Parameters.DebugMode == ~0u)
	{
		LightingOutput[dtid.xy] = LTC_1.Load(0) + LTC_2.SampleLevel(LTC_Sampler, 0, 0) + GlintNoiseMap.Load(0) + ContactShadowsSun.Load(0) + FrontWater.Load(0) + GIReflection.Load(0).x;
	}

	// Classified: a group per tile of this version's list. Otherwise the groups cover the screen.
	uint2 Pixel = dtid.xy;
	if (Parameters.TileListOffset != ~0u)
	{
		const uint2 Tile = UnpackShadingTile(ShadingTiles[Parameters.TileListOffset + Group.x]);
		Pixel = Tile * ShadingTileSize + GroupThread.xy;
	}

	if (any(Pixel >= RenderSize))
		return;

	// the sky is drawn over empty pixels later
	const uint Id = VisBuffer[Pixel];
	if (Id == VISBUFFER_EMPTY)
	{
		LightingOutput[Pixel] = float4(0, 0, 0, 1);
		if (Parameters.DebugMode != SHADING_DEBUG_NONE)
		{
			MaterialDebugOutput[Pixel] = 0;
		}
		return;
	}

	VisBufferSurface       Surface  = LoadVisBufferSurface(Id, Pixel, float2(RenderSize));
	GPUMaterialSampledData Material = GPUScene::SampleMaterial(Surface.MaterialId, Surface.Uv1);

	// the depth buffer's position, so lighting matches the passes that reconstruct it
	const float3 WP = ReconstructWorldPositionFromDepth(Pixel, GBufferDepth[Pixel], RenderSize, GPUScene::GPUSceneScene[0].CameraCur.InverseViewProjectionMatrix);

	BRDFData BRDF  = (BRDFData)0;
	BRDF.V         = -normalize(WP - GPUScene::GPUSceneScene[0].CameraCur.CameraPosition.xyz);

	// decals over the sampled material; the tier without layers has no use for theirs
	BRDF.N = VisBufferShadingNormal(Surface, Material.Normal, Material.Flags, BRDF.V);
#if DECALS
	{
		DecalSurface Decaled = MakeDecalSurface(Material, BRDF.N);
		ApplyDecals(Decaled, Surface, Surface.Normal, Pixel, BRDF_NO_LAYERS ? (DECAL_CHANNEL_ALL & ~DECAL_CHANNEL_LAYERS) : DECAL_CHANNEL_ALL);
		Material.Albedo    = Decaled.Albedo;
		Material.Roughness = Decaled.Roughness;
		Material.Metallic  = Decaled.Metallic;
		Material.Occlusion = Decaled.Occlusion;
		Material.Emissive  = Decaled.Emissive;
		Material.Layers    = Decaled.Layers;
		BRDF.N             = Decaled.Normal;
	}
#endif

	BRDF.Albedo    = Material.Albedo;
	BRDF.Roughness = Material.Roughness;
	BRDF.Metallic  = Material.Metallic;
	SetBRDFLayers(BRDF, Material.Layers, VisBufferTBN(Surface));

	// Under water almost nothing is mirrored (rock in water 0.2%, not 4%), and the pixel's traced
	// reflection is the water's: only the broadest highlight is left
	const bool UnderWater = Parameters.HasWater != 0 && FrontWater[Pixel] != 0;
	const float WaterShare = UnderWater ? FrontWaterEdge(FrontWater[Pixel]) : 0; // less where it fades in
	if (UnderWater)
	{
		BRDF.Roughness     = lerp(BRDF.Roughness, 1, WaterShare);
		BRDF.CoatRoughness = lerp(BRDF.CoatRoughness, 1, WaterShare);
	}
	PrecomputeThinFilm(BRDF);
	SetBRDFGlintFootprint(BRDF, Surface.Uv1.UV, Surface.Uv1.Ddx, Surface.Uv1.Ddy);
	const bool Transmissive = BRDF.Transmission > 0.0f;

	// Lightmapped pixels take indirect light from the lightmap instead of GI, and skip the
	// direct light of Baked lights, which the lightmap already contains.
	float3 LightmapIrradiance, LightmapBackIrradiance;
	const bool Lightmapped = SampleVisBufferLightmap(Surface, BRDF.N, LightmapIrradiance, LightmapBackIrradiance);

	if (Parameters.DebugMode != SHADING_DEBUG_NONE)
	{
		float3 Debug = 0;
		switch (Parameters.DebugMode)
		{
		case SHADING_DEBUG_ALBEDO:           Debug = BRDF.Albedo; break;
		case SHADING_DEBUG_METALLIC:         Debug = BRDF.Metallic.xxx; break;
		case SHADING_DEBUG_LIGHTMAP_DENSITY: Debug = VisBufferLightmapDensity(Surface); break;
		case SHADING_DEBUG_LIGHTMAP_DIFFUSE: Debug = LightmapIrradiance; break;
		case SHADING_DEBUG_MATERIAL_AO:      Debug = Material.Occlusion.xxx; break;
		case SHADING_DEBUG_MESH_LODS:        Debug = ShadeDebugColour(VisBufferLODColour(Id), Surface.FaceNormal, BRDF.V); break;
		case SHADING_DEBUG_MESH_CLUSTERS:    Debug = ShadeDebugColour(VisBufferClusterColour(Id), Surface.FaceNormal, BRDF.V); break;
		case SHADING_DEBUG_SHADING_TILES:
		{
			// tier 0 green, 1 yellow, 2 red, magenta when not classified; heavy light tiles hatched,
			// decal tiles with a blue dot in the middle
			const float3 TierColours[3] = { float3(0.1, 0.8, 0.1), float3(0.9, 0.8, 0.1), float3(0.9, 0.1, 0.1) };
			const bool   Binned = Parameters.Bin != ~0u;
			const float3 Colour = !Binned ? float3(0.9, 0.1, 0.9) : TierColours[min(ShadingBinTier(Parameters.Bin), 2u)];
			const bool   Hatch  = Binned && ShadingBinHeavy(Parameters.Bin) != 0 && ((Pixel.x + Pixel.y) & 4) != 0;
			const uint2  InTile = Pixel % ShadingTileSize;
			const bool   Dot    = Binned && ShadingBinDecals(Parameters.Bin) != 0 && all(and(InTile >= 3, InTile <= 4));
			const float  Shade  = 0.35 + 0.65 * dot(Material.Albedo, float3(0.3, 0.59, 0.11));
			const bool   Edge   = any(InTile == 0);
			Debug = Dot ? float3(0.1, 0.3, 1.0) : Colour * Shade * (Hatch ? 0.5 : 1.0) * (Edge ? 0.6 : 1.0);
			break;
		}
		}
		MaterialDebugOutput[Pixel] = float4(Debug, 1);
	}

	float MetalFactor = 1 - BRDF.Metallic;
	float NdotV = saturate(dot(BRDF.N, BRDF.V));

	float3 LightingSum = float3(0, 0, 0);

	// Emissive and indirect light go first: nothing they need stays live through the light loop,
	// which holds the register peak (rga: T0 108 -> 102 VGPR, T1 143 -> 136)
	LightingSum += Material.Emissive;

	// apply indirect: the lightmap replaces GI on lightmapped pixels; specular comes from
	// reflections and captures either way
	{
		// Material AO is texture-scale cavity: only indirect light, which neither GI nor lightmaps
		// resolve at that scale, is occluded by it. Direct light has its shadows.
		const float AO = Material.Occlusion;
		float3 DiffuseScale;
		const float3 Reflected = UnderWater ? GBufferGI[Pixel].rgb * (1 - WaterShare) : GBufferReflections[Pixel].rgb;
		float3 Around = Reflected;
		[branch] if (!UnderWater && ReflectsSurroundings(BRDF, ReflectionCapturesRuntimeRTAvailable()))
		{
			Around = Parameters.HasGIReflection != 0 ? GIReflection[Pixel] : SkyReflection(BRDF.N, BRDF.V, max(BRDF.Roughness, 0.4));
		}
		LightingSum += ApplyReflectionCapturesToSurface(Reflected, Around, WP, BRDF, ReflectionCapturesRuntimeRTAvailable(), DiffuseScale) * SpecularOcclusion(NdotV, AO, BRDF.Roughness);

		const float3 Irradiance = Lightmapped ? LightmapIrradiance : GBufferGI[Pixel].rgb;
		LightingSum += BRDF.Albedo * Irradiance * (MetalFactor * (1.0 - BRDF.Transmission)) * DiffuseScale * AO;

		// Transmitted indirect light arrives at the back: lightmaps store it (their SH at -N);
		// GI only has the front, which stands in for it.
		[branch] if (Transmissive)
		{
			const float3 BackIrradiance = Lightmapped ? LightmapBackIrradiance : Irradiance;
			LightingSum += EvaluateTransmissionBTDF(BRDF) * PI * BackIrradiance * DiffuseScale * AO;
		}
	}

	// CoatViewTransmittance: what the coat lets through to the base, for lighting without a half vector
	const bool   Coat            = HasCoat(BRDF);
	const bool   Retro           = BRDF.Retroreflectivity > 0.0f;
	const float3 RetroView       = RetroreflectedView(BRDF.N, BRDF.V);
	const float3 CoatViewTransmittance = CoatTransmittance(BRDF, saturate(dot(BRDF.CoatN, BRDF.V)));

	// LTC initialisation
	float4 t2;
	float3x3 Minv = LTC_InverseMatrix(BRDF.Roughness, NdotV, t2);
	float4 t2Coat = 0;
	float3x3 MinvCoat = Coat ? LTC_InverseMatrix(BRDF.CoatRoughness, saturate(dot(BRDF.CoatN, BRDF.V)), t2Coat) : Minv;
	float3x3 LTC_identity = float3x3(1, 0, 0, 0, 1, 0, 0, 0, 1);

	const uint  LightsCount = GPUScene::GPUSceneScene[0].LightsCount;
	const uint  WordCount   = GetLightTileWordCount(LightsCount);
	const uint2 Tile        = Pixel / LightTileSize;
	const uint  TileOffset  = (Tile.x + Tile.y * GetLightTileCount(GPUScene::GPUSceneScene[0].RenderSize).x) * WordCount;

	// Enumerate set bits in light-index order, preserving the original accumulation order.
	for (uint WordIndex = 0; WordIndex < WordCount; ++WordIndex)
	{
#if USE_TILED_LIGHTS
		uint LightMask = LightTiles[TileOffset + WordIndex];
#else
		const uint ValidBits = min(LightTileBits, LightsCount - WordIndex * LightTileBits);
		uint LightMask = ValidBits == LightTileBits ? 0xffffffffu : (1u << ValidBits) - 1;
#endif

		while (LightMask != 0)
		{
			const uint i = WordIndex * LightTileBits + firstbitlow(LightMask);
			LightMask &= LightMask - 1;
			GPULight Light = GPUScene::GPUSceneLights[i];

			if (Lightmapped && (Light.Flags & GPULIGHT_FLAG_BAKE_BAKED) != 0)
			{
				continue;
			}

			float Shadow = 1.0f;

			// Reject noncontributing local lights before performing PCF or loading an RT mask.
			if ((Light.Type == GPULIGHT_POINT || Light.Type == GPULIGHT_SPOT) &&
			    distance(WP, Light.Position.xyz) >= Light.Range)
			{
				continue;
			}

			if (Light.Type == GPULIGHT_SPOT &&
			    dot(normalize(Light.Position.xyz - WP), Light.Direction.xyz) <= Light.SizeOrSpotAngles.y)
			{
				continue;
			}

			// lights behind the surface only reach it through thin transmission
			const float LightNdotL = dot(BRDF.N, Light.Type == GPULIGHT_DIRECTIONAL ? Light.Direction.xyz : normalize(Light.Position.xyz - WP));
			if ((Light.Type == GPULIGHT_DIRECTIONAL || Light.Type == GPULIGHT_POINT || Light.Type == GPULIGHT_SPOT) &&
			    LightNdotL <= 0 && !Transmissive)
			{
				continue;
			}
			if ((Light.Flags & GPULIGHT_FLAG_SHADOW) != 0)
			{
				if ((Light.Flags & GPULIGHT_FLAG_RAYTRACED_SHADOW) != 0)
				{
					if (Light.RTShadowMaskIndex != 0xffffffffu)
					{
						Shadow = ShadowTextures[NonUniformResourceIndex(Light.RTShadowMaskIndex)][Pixel].r;
					}
				}
				else
				{
					float CameraDepth = -mul(GPUScene::GPUSceneScene[0].CameraCur.ViewMatrix, float4(WP, 1)).z;
					// the normal offset goes to the lit side, the back for transmitted light
					Shadow            = EvaluateRasterShadow(Light, WP, LightNdotL < 0 ? -BRDF.N : BRDF.N, CameraDepth);
				}
			}

			if ((Light.Flags & GPULIGHT_FLAG_CONTACT_SHADOW) != 0)
			{
				if (Light.Type == GPULIGHT_DIRECTIONAL)
				{
					Shadow *= ContactShadowsSun[Pixel];
				}
#if HEAVY_LIGHTS
				else if (Shadow > 0)
				{
					const float3 ToLight = Light.Position.xyz - WP;
					const float  LightDistance = length(ToLight);
					Shadow *= ContactShadowMarch(WP, LightNdotL < 0 ? -BRDF.N : BRDF.N, ToLight / LightDistance, min(Light.ContactShadowLength, LightDistance), Pixel, RenderSize);
				}
#endif
			}

			float3 LightDir = Light.Direction.xyz;

			float Attenuation = 0;
			float Distance    = distance(WP, Light.Position.xyz);
			float LightRange  = Light.Range;

			float3 LightValue = float3(0, 0, 0);

			switch (Light.Type)
			{
			case GPULIGHT_DIRECTIONAL:
				Attenuation = 1; // directional light doesn't attenuate

				LightValue = Shadow * Attenuation * GPUScene::CloudShadow(WP) * Light.Color.rgb;
				BRDF.L = LightDir;
				LightingSum += EvaluateBRDFCos(BRDF) * LightValue;
				break;
			case GPULIGHT_POINT:
				Attenuation  = clamp(1.0 - Distance * Distance / (LightRange * LightRange), 0.0, 1.0);
				Attenuation *= Attenuation;
				LightDir     = -normalize(WP - Light.Position.xyz);

				LightValue = Shadow * Attenuation * Light.Color.rgb;
				BRDF.L = LightDir;
				LightingSum += EvaluateBRDFCos(BRDF) * LightValue;
				break;
			case GPULIGHT_SPOT:
			{
				Attenuation  = clamp(1.0 - Distance * Distance / (LightRange * LightRange), 0.0, 1.0);
				Attenuation *= Attenuation;
				LightDir     = -normalize(WP - Light.Position.xyz);

				float angle = saturate(dot(LightDir, Light.Direction.xyz));
				float2 angles = Light.SizeOrSpotAngles;

				Attenuation *= smoothstep(angles.y, angles.x, angle);

				LightValue = Shadow * Attenuation * Light.Color.rgb;
				BRDF.L = LightDir;
				LightingSum += EvaluateBRDFCos(BRDF) * LightValue;
			}
			break;
#if HEAVY_LIGHTS
			case GPULIGHT_RECTANGLE:
				{
					// TODO: make it more stable
					float3x3 LTC_Axis = AreaLightBasis(Light);

					float3 points[4];
					float2 halfSize = Light.SizeOrSpotAngles;
					float3 ex = LTC_Axis[0] * halfSize.x;
					float3 ey = LTC_Axis[1] * halfSize.y;

					points[0] = Light.Position.xyz - ex - ey;
					points[1] = Light.Position.xyz + ex - ey;
					points[2] = Light.Position.xyz + ex + ey;
					points[3] = Light.Position.xyz - ex + ey;

					bool twoSided = (Light.Flags & GPULIGHT_FLAG_TWOSIDED) != 0;

					float3 diffuse = LTC_Evaluate_Rect(BRDF.N, BRDF.V, WP, LTC_identity, points, twoSided) * BRDF.Albedo * MetalFactor;
					float3 specular = LTC_Evaluate_Rect(BRDF.N, BRDF.V, WP, Minv, points, twoSided);

					// MRM: the same LTC (N.V' = N.V) evaluated with the mirrored view
					if (Retro)
					{
						specular = lerp(specular, LTC_Evaluate_Rect(BRDF.N, RetroView, WP, Minv, points, twoSided), BRDF.Retroreflectivity);
					}

					// LTC Fresnel: F0 scale and bias from the table (the thin film and anisotropy are
					// approximated by the isotropic lobe here)
					const float3 F0 = BRDFF0(BRDF);
					specular *= F0*t2.x + (1.0 - F0)*t2.y;

					diffuse *= 1.0 - BRDF.Transmission;
					if (Transmissive)
					{
						// lit from behind: the same polygon seen from the other side
						diffuse += LTC_Evaluate_Rect(-BRDF.N, BRDF.V, WP, LTC_identity, points, twoSided) * EvaluateTransmissionBTDF(BRDF) * PI;
					}

					float3 rectLight = diffuse + specular;

					if (Coat)
					{
						float3 coat = LTC_Evaluate_Rect(BRDF.CoatN, BRDF.V, WP, MinvCoat, points, twoSided);
						coat *= (COAT_F0*t2Coat.x + (1.0 - COAT_F0)*t2Coat.y) * BRDF.CoatWeight;
						rectLight = rectLight * CoatViewTransmittance + coat;
					}

					LightingSum += rectLight * Light.Color.rgb * Shadow;
				}
				break;

			case GPULIGHT_DISC:
				{
					float3x3 LTC_Axis = AreaLightBasis(Light);

					float3 points[4];
					float2 halfSize = Light.SizeOrSpotAngles;
					float3 ex = LTC_Axis[0] * halfSize.x;
					float3 ey = LTC_Axis[1] * halfSize.y;

					points[0] = Light.Position.xyz - ex - ey;
					points[1] = Light.Position.xyz + ex - ey;
					points[2] = Light.Position.xyz + ex + ey;
					points[3] = Light.Position.xyz - ex + ey;

					bool twoSided = (Light.Flags & 1) != 0;

					float3 diffuse = LTC_Evaluate_Disc(BRDF.N, BRDF.V, WP, LTC_identity, points, twoSided) * BRDF.Albedo * MetalFactor * (1.0 - BRDF.Transmission);
					//float3 specular = LTC_Evaluate_Disc(BRDF.N, BRDF.V, WP, Minv, points, twoSided);
					float3 specularColor = float3(0.4, 0.4, 0.4);
					// specular *= specularColor*t2.x + (1.0 - specularColor)*t2.y;

					LightingSum += (diffuse) * CoatViewTransmittance * Light.Color.rgb * Shadow;
				}
				break;
#endif // HEAVY_LIGHTS
			default:
				break;
			}
		}
	}


	LightingOutput[Pixel] = float4(LightingSum, 1);
}
