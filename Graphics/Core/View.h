#pragma once

#include "Math/Vector2.h"
#include "Math/Vector4.h"
#include "Math/Matrix.h"
#include "Core/Reflection.h"
#include "Graphics/Camera.h"
#include "Graphics/Core/DebugRender.h"
#include "Graphics/Vulkan/SwapchainVulkan.h"
#include "UI/UISystem.h"

namespace Columbus
{

	struct HSkySettings
	{
		// scaterring coefficients: w parameter unused for GPU alignments
		Vector4 BetaRayleigh = Vector4(3.8e-6f, 13.5e-6f, 33.1e-6f, 0);
		Vector4 BetaMie      = Vector4(21e-6f, 21e-6f, 21e-6f, 0);
		Vector4 BetaOzone    = Vector4(2.04e-5f, 4.97e-5f, 1.95e-6f, 0);

		// samples
		int Samples = 8;
		int LightSamples = 1; // Set to more than 1 for a realistic, less vibrant sunset

		// scattering distributions, dimensions
		float PlanetRadiusKm     = 6371;
		float AtmosphereHeightKm = 100;
		float RayleightHeightKm  = 8;
		float MieHeight    = 1.2f;
		float OzonePeak    = 30;
		float OzoneFalloff = 3;

		// illuminance
		float SunIlluminance   = 128000;
		float MoonIlluminance  = 0.32f;
		float SpaceIlluminance = 0.01f;
		float Exposure = 16.0f;

		// sun disc
		Vector4 SunDiscColour = Vector4(1.0f, 0.95f, 0.85f, 0.0f) * 16;
		float SunAngularRadius = 0.267f; // degrees on a CPU, radians on a GPU
		float SunDiscSoftness = 0.5f; // divided by 1000 for a GPU

		// stars
		float StarsBrightness = 0.0f;
		float StarsDensity = 500.0f;

		// 128
	};

	// A layer of clouds, see Clouds.hlsl. The same weather all over the sky: changing the numbers slowly changes it
	struct HCloudSettings
	{
		bool  EnableClouds = false;
		float Coverage   = 0.5f;    // 0 clear to 1 overcast
		float Density    = 0.03f;   // extinction per metre inside
		float Height     = 1500.0f; // metres to their flat bottom
		float Thickness  = 1200.0f; // metres from there to the highest tops
		float Size       = 2200.0f; // metres across a cloud
		float Detail     = 0.6f;    // how much lumps and wisps eat into their edges
		float HighClouds = 0.25f;   // thin ice clouds far above
		float Speed      = 12.0f;   // m/s they move, where AWind blows
		float Churn      = 2.0f;    // m/s they change their shape
		float ShadowStrength = 1.0f; // of their shadows, 0 none
	};

	struct HDepthOfFieldSettings
	{
		bool  EnableDoF = false;
		float FStop = 1.4f;
		float FocusDistance = 10.0f;
		float SensorSize = 0.1f;
	};

	struct HFilmGrainSettings
	{
		bool  EnableGrain = false;
		float GrainScale = 0.01f;
		float GrainAmount = 0.0f;
	};

	struct HChromaticAberrationSettings
	{
		bool  EnableChromaticAberration = false;
		float ChromaticAberrationAmount = 0.0f;
	};

	struct HVignetteSettings
	{
		bool  EnableVignette = false;
		float Vignette = 0.5f;
	};

	struct HColourCorrectionSettings
	{
		Vector4 Lift   = Vector4(0, 0, 0, 0);
		Vector4 Gamma  = Vector4(1, 1, 1, 0);
		Vector4 Gain   = Vector4(1, 1, 1, 0);
		Vector4 Offset = Vector4(0, 0, 0, 0);
		float Exposure    = 0.0f;
		float Contrast    = 1.0f;
		float Saturation  = 1.0f;
		float HueShift    = 0.0f;
		float Temperature = 6500.0f;
		float Tint        = 0.0f;
		int _pad[10]; // 128
	};

	struct HVolumetricFogSettings
	{
		bool EnableVolumetricFog = false;

		// The fog that lies over the level and thins out upwards
		float   Density       = 0.02f;  // extinction per metre at HeightOffset
		float   HeightFalloff = 0.1f;   // 1 / metres in which it gets e times thinner
		float   HeightOffset  = 0.0f;
		Vector4 Albedo        = Vector4(0.95f, 0.97f, 1.0f, 0.0f);

		// Its shape. The wind (AWind) blows it along
		float NoiseSize    = 40.0f; // metres across a wisp
		float NoiseAmount  = 0.25f; // 0 even, 1 with clear gaps
		float TopVariation = 0.0f;  // metres its top rises and falls by, in swathes four wisps wide
		float Churn        = 0.3f;  // m/s its wisps move against each other, also without wind

		// How light goes through it and AFogVolumes
		float Anisotropy     = 0.2f;
		float ShadowStrength = 1.0f;
		float SkyLight       = 1.0f;
		float Glow           = 0.5f; // how much of the scene behind is blurred, 0 to 1

		float MaxDistance = 4000.0f; // metres; nearer in rooms makes finer cells
		float AirHaze     = 1.0f;    // how much air of the sky's model lies in front of far things
	};

	struct HEffectsSettings
	{
		HSkySettings                 Sky;
		HColourCorrectionSettings    ColourCorrection;
		HVolumetricFogSettings       VolumetricFog;
		HCloudSettings               Clouds;
		HDepthOfFieldSettings        DepthOfField;
		HFilmGrainSettings           FilmGrain;
		HChromaticAberrationSettings ChromaticAberration;
		HVignetteSettings            Vignette;

		void BlendWith(const HEffectsSettings& Other, float Weight);
	};

	enum class EDeferredRenderVisualisationMode
	{
		Final,
		GBufferOverview,
		GBufferAlbedo,
		GBufferNormal,
		GBufferRoughness,
		GBufferMetallic,
		GBufferDepth,
		Velocity,
		LightingOnly,
		Shadows,
		Reflections,
		RTGI,
		RadianceCache,
		VolumetricFog,
		TiledLights,
		LightmapDensity,
		LightmapDiffuse,  // baked irradiance / pi on lightmapped surfaces
		MaterialAO,       // material occlusion (ORM red), applied to indirect light
		ShadingTiles,     // shading pass version per 8x8 tile, see ShadingClassify.hlsl
		MeshLODs,         // the LOD each mesh is drawn at, see VisBufferLODColour
		MeshClusters,     // a colour per drawn cluster
		RTGIReflection,   // what rough surfaces reflect, see SceneTextures::RTGIReflection
	};

	enum class EDeferredGlobalIlluminationMode
	{
		None,
		RTGI,
		IV,
	};

	struct HDeferredRenderSettings
	{
		bool ApplyTAA = true;
		bool ApplyFSR1 = false;
		bool ApplyFSR1Sharpening = false;
		float FSR1Sharpening = 0.0f;
		float RenderResolution = 1.0f;

		EDeferredGlobalIlluminationMode GlobalIlluminationMode = EDeferredGlobalIlluminationMode::RTGI;
		EDeferredRenderVisualisationMode VisualisationMode = EDeferredRenderVisualisationMode::Final;
		int ForceMeshLOD = -1; // draw every mesh at this LOD, clamped to its last; -1 picks by error. r.Mesh.ForceLOD goes first

		bool RTGIUseDenoiser = true;
		bool RTGIUseRadianceCache = true;
		float RTGIDiffuseBoost = 1.0f;
		int RTGIDownsampleFactor = 4;
	};


	struct RenderView
	{
		iVector2 OutputSize;
		iVector2 RenderSize; // internal resolution
		Camera CameraCur;
		Camera CameraPrev;
		Camera CameraCurUnjittered;
		Camera CameraPrevUnjittered;
		DebugRender DebugRender;
		UISystem* UI = nullptr;

		HEffectsSettings EffectsSettings;
		HDeferredRenderSettings DeferredSettings;

		bool ScreenshotHDR = false; // if true, screenshot is done before tonemapping
		char* ScreenshotPath = nullptr; // when is not nullptr, saves a screenshot on disk
	};

}

CREFLECT_DECLARE_STRUCT(Columbus::HSkySettings,                 1, "C8CD8A8A-05D2-4428-B6C5-324C0333964F");
CREFLECT_DECLARE_STRUCT(Columbus::HColourCorrectionSettings,    1, "2AB3A87D-9012-4627-8F00-4634A5614EC0");
CREFLECT_DECLARE_STRUCT(Columbus::HVolumetricFogSettings,       1, "D8EE08F3-4CB4-4E1B-8D2B-FD2EC2D3EE1B");
CREFLECT_DECLARE_STRUCT(Columbus::HCloudSettings,               1, "6B0F3C51-92E7-4D1A-8A35-7C41D9E2B608");
CREFLECT_DECLARE_STRUCT(Columbus::HDepthOfFieldSettings,        1, "C222F247-7DF5-4CD9-B515-DA23DC1CD9EB");
CREFLECT_DECLARE_STRUCT(Columbus::HFilmGrainSettings,           1, "9B03BC30-0A0B-4AED-96A8-278DEFDB81F0");
CREFLECT_DECLARE_STRUCT(Columbus::HChromaticAberrationSettings, 1, "98F10CDD-9535-4138-9F9A-5A0414B805F4");
CREFLECT_DECLARE_STRUCT(Columbus::HVignetteSettings,            1, "3DC8377D-265B-40BA-BAF6-CE24A45A3637");
CREFLECT_DECLARE_STRUCT(Columbus::HEffectsSettings,             1, "5DB245D6-0D72-4A63-ACA1-BFC883E64B80");

CREFLECT_DECLARE_ENUM(Columbus::EDeferredRenderVisualisationMode, "FD4D0B77-2C24-4919-9E96-B6325B34A1E5");
CREFLECT_DECLARE_ENUM(Columbus::EDeferredGlobalIlluminationMode, "886FA1A4-5236-40AB-9B89-95406C3467AE");
CREFLECT_DECLARE_STRUCT(Columbus::HDeferredRenderSettings, 1, "2EB10862-BBBB-4851-AF89-571492E52F21");
