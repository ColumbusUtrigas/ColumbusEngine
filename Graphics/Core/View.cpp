#include "View.h"

namespace Columbus
{

#define BLEND_SCALAR(field) field = Math::Mix(field, Other.field, Weight)
#define BLEND_VECTOR(field)   field = Math::Mix(field, Other.field, Weight)
#define BLEND_IF_ENABLED(flag, field) if (Other.flag || flag) { flag = true; BLEND_SCALAR(field); }
#define BLEND_IF_ENABLED_VECTOR(flag, field) if (Other.flag || flag) { flag = true; BLEND_VECTOR(field); }

	void HEffectsSettings::BlendWith(const HEffectsSettings& Other, float Weight)
	{
		// Sky
		BLEND_VECTOR(Sky.BetaRayleigh);
		BLEND_VECTOR(Sky.BetaMie);
		BLEND_VECTOR(Sky.BetaOzone);

		BLEND_SCALAR(Sky.PlanetRadiusKm);
		BLEND_SCALAR(Sky.AtmosphereHeightKm);
		BLEND_SCALAR(Sky.RayleightHeightKm);
		BLEND_SCALAR(Sky.MieHeight);
		BLEND_SCALAR(Sky.OzonePeak);
		BLEND_SCALAR(Sky.OzoneFalloff);
		BLEND_SCALAR(Sky.SunIlluminance);
		BLEND_SCALAR(Sky.MoonIlluminance);
		BLEND_SCALAR(Sky.SpaceIlluminance);
		BLEND_SCALAR(Sky.Exposure);

		BLEND_VECTOR(Sky.SunDiscColour);
		BLEND_SCALAR(Sky.SunAngularRadius);
		BLEND_SCALAR(Sky.SunDiscSoftness);

		BLEND_SCALAR(Sky.StarsBrightness);
		BLEND_SCALAR(Sky.StarsDensity);

		// Note: don't blend sample counts - usually discrete/static
		// Keep higher one?
		Sky.Samples = Math::Max(Sky.Samples, Other.Sky.Samples);
		Sky.LightSamples = Math::Max(Sky.LightSamples, Other.Sky.LightSamples);

		// Colour Correction
		BLEND_VECTOR(ColourCorrection.Lift);
		BLEND_VECTOR(ColourCorrection.Gamma);
		BLEND_VECTOR(ColourCorrection.Gain);
		BLEND_VECTOR(ColourCorrection.Offset);
		BLEND_SCALAR(ColourCorrection.Exposure);
		BLEND_SCALAR(ColourCorrection.Contrast);
		BLEND_SCALAR(ColourCorrection.Saturation);
		BLEND_SCALAR(ColourCorrection.HueShift);
		BLEND_SCALAR(ColourCorrection.Temperature);
		BLEND_SCALAR(ColourCorrection.Tint);

		// Volumetric Fog
		BLEND_IF_ENABLED_VECTOR(VolumetricFog.EnableVolumetricFog, VolumetricFog.Albedo);
		BLEND_IF_ENABLED(VolumetricFog.EnableVolumetricFog, VolumetricFog.Density);
		BLEND_IF_ENABLED(VolumetricFog.EnableVolumetricFog, VolumetricFog.HeightFalloff);
		BLEND_IF_ENABLED(VolumetricFog.EnableVolumetricFog, VolumetricFog.HeightOffset);
		BLEND_IF_ENABLED(VolumetricFog.EnableVolumetricFog, VolumetricFog.NoiseSize);
		BLEND_IF_ENABLED(VolumetricFog.EnableVolumetricFog, VolumetricFog.NoiseAmount);
		BLEND_IF_ENABLED(VolumetricFog.EnableVolumetricFog, VolumetricFog.TopVariation);
		BLEND_IF_ENABLED(VolumetricFog.EnableVolumetricFog, VolumetricFog.Churn);
		BLEND_IF_ENABLED(VolumetricFog.EnableVolumetricFog, VolumetricFog.Anisotropy);
		BLEND_IF_ENABLED(VolumetricFog.EnableVolumetricFog, VolumetricFog.ShadowStrength);
		BLEND_IF_ENABLED(VolumetricFog.EnableVolumetricFog, VolumetricFog.SkyLight);
		BLEND_IF_ENABLED(VolumetricFog.EnableVolumetricFog, VolumetricFog.Glow);
		BLEND_IF_ENABLED(VolumetricFog.EnableVolumetricFog, VolumetricFog.MaxDistance);
		BLEND_IF_ENABLED(VolumetricFog.EnableVolumetricFog, VolumetricFog.AirHaze);

		// Clouds
		BLEND_IF_ENABLED(Clouds.EnableClouds, Clouds.Coverage);
		BLEND_IF_ENABLED(Clouds.EnableClouds, Clouds.Density);
		BLEND_IF_ENABLED(Clouds.EnableClouds, Clouds.Height);
		BLEND_IF_ENABLED(Clouds.EnableClouds, Clouds.Thickness);
		BLEND_IF_ENABLED(Clouds.EnableClouds, Clouds.Size);
		BLEND_IF_ENABLED(Clouds.EnableClouds, Clouds.Detail);
		BLEND_IF_ENABLED(Clouds.EnableClouds, Clouds.HighClouds);
		BLEND_IF_ENABLED(Clouds.EnableClouds, Clouds.Speed);
		BLEND_IF_ENABLED(Clouds.EnableClouds, Clouds.Churn);
		BLEND_IF_ENABLED(Clouds.EnableClouds, Clouds.ShadowStrength);

		// Depth of Field
		BLEND_IF_ENABLED(DepthOfField.EnableDoF, DepthOfField.FStop);
		BLEND_IF_ENABLED(DepthOfField.EnableDoF, DepthOfField.FocusDistance);
		BLEND_IF_ENABLED(DepthOfField.EnableDoF, DepthOfField.SensorSize);

		// Film Grain
		BLEND_IF_ENABLED(FilmGrain.EnableGrain, FilmGrain.GrainScale);
		BLEND_IF_ENABLED(FilmGrain.EnableGrain, FilmGrain.GrainAmount);

		// Chromatic Aberration
		BLEND_IF_ENABLED(ChromaticAberration.EnableChromaticAberration, ChromaticAberration.ChromaticAberrationAmount);

		// Vignette
		BLEND_IF_ENABLED(Vignette.EnableVignette, Vignette.Vignette);
	}

}


///////////////////////////////////////////////////////////////////////////////////////////////////
// Reflection type definitions

using namespace Columbus;

CREFLECT_STRUCT_BEGIN(HSkySettings)
	CREFLECT_STRUCT_FIELD(Vector4, BetaRayleigh, "")
	CREFLECT_STRUCT_FIELD(Vector4, BetaMie, "")
	CREFLECT_STRUCT_FIELD(Vector4, BetaOzone, "")

	CREFLECT_STRUCT_FIELD(int, Samples, "")
	CREFLECT_STRUCT_FIELD(int, LightSamples, "")

	CREFLECT_STRUCT_FIELD(float, PlanetRadiusKm, "")
	CREFLECT_STRUCT_FIELD(float, AtmosphereHeightKm, "")
	CREFLECT_STRUCT_FIELD(float, RayleightHeightKm, "")
	CREFLECT_STRUCT_FIELD(float, MieHeight, "")
	CREFLECT_STRUCT_FIELD(float, OzonePeak, "")
	CREFLECT_STRUCT_FIELD(float, OzoneFalloff, "")

	CREFLECT_STRUCT_FIELD(float, SunIlluminance, "")
	CREFLECT_STRUCT_FIELD(float, MoonIlluminance, "")
	CREFLECT_STRUCT_FIELD(float, SpaceIlluminance, "")
	CREFLECT_STRUCT_FIELD(float, Exposure, "")

	CREFLECT_STRUCT_FIELD(Vector4, SunDiscColour, "Colour,HDR")
	CREFLECT_STRUCT_FIELD(float, SunAngularRadius, "")
	CREFLECT_STRUCT_FIELD(float, SunDiscSoftness, "")

	CREFLECT_STRUCT_FIELD(float, StarsBrightness, "")
	CREFLECT_STRUCT_FIELD(float, StarsDensity, "")
CREFLECT_STRUCT_END()

CREFLECT_STRUCT_BEGIN(HDepthOfFieldSettings)
	CREFLECT_STRUCT_FIELD(bool, EnableDoF, "")
	CREFLECT_STRUCT_FIELD(float, FStop, "")
	CREFLECT_STRUCT_FIELD(float, FocusDistance, "")
	CREFLECT_STRUCT_FIELD(float, SensorSize, "")
CREFLECT_STRUCT_END()

CREFLECT_STRUCT_BEGIN(HFilmGrainSettings)
	CREFLECT_STRUCT_FIELD(bool, EnableGrain, "")
	CREFLECT_STRUCT_FIELD(float, GrainScale, "")
	CREFLECT_STRUCT_FIELD(float, GrainAmount, "")
CREFLECT_STRUCT_END()

CREFLECT_STRUCT_BEGIN(HChromaticAberrationSettings)
	CREFLECT_STRUCT_FIELD(bool, EnableChromaticAberration, "")
	CREFLECT_STRUCT_FIELD(float, ChromaticAberrationAmount, "")
CREFLECT_STRUCT_END()

CREFLECT_STRUCT_BEGIN(HVignetteSettings)
	CREFLECT_STRUCT_FIELD(bool, EnableVignette, "")
	CREFLECT_STRUCT_FIELD(float, Vignette, "")
CREFLECT_STRUCT_END()

CREFLECT_STRUCT_BEGIN(HColourCorrectionSettings)
	CREFLECT_STRUCT_FIELD(Vector4, Lift, "Colour,HDR")
	CREFLECT_STRUCT_FIELD(Vector4, Gamma, "Colour,HDR")
	CREFLECT_STRUCT_FIELD(Vector4, Gain, "Colour,HDR")
	CREFLECT_STRUCT_FIELD(Vector4, Offset, "Colour,HDR")

	CREFLECT_STRUCT_FIELD(float, Exposure, "")
	CREFLECT_STRUCT_FIELD(float, Contrast, "")
	CREFLECT_STRUCT_FIELD(float, Saturation, "")
	CREFLECT_STRUCT_FIELD(float, HueShift, "")
	CREFLECT_STRUCT_FIELD(float, Temperature, "")
	CREFLECT_STRUCT_FIELD(float, Tint, "")
CREFLECT_STRUCT_END()

CREFLECT_STRUCT_BEGIN(HVolumetricFogSettings)
	CREFLECT_STRUCT_FIELD(bool, EnableVolumetricFog, "")

	CREFLECT_STRUCT_FIELD(float,   Density,       "Min(0) SliderMin(0.0) SliderMax(0.1) Logarithmic Units(1/m) Tooltip(Light lost per metre at Height Offset: 0.0005 haze, 0.005 mist, 0.05 thick fog)")
	CREFLECT_STRUCT_FIELD(float,   HeightFalloff, "Min(0) SliderMin(0.0) SliderMax(0.5) Logarithmic Tooltip(How fast it thins out upwards: 0.1 is e times thinner every 10 m)")
	CREFLECT_STRUCT_FIELD(float,   HeightOffset,  "Units(m) Tooltip(The height where it has its Density)")
	CREFLECT_STRUCT_FIELD(Vector4, Albedo,        "Colour,HDR")

	CREFLECT_STRUCT_FIELD(float, NoiseSize,    "Min(0.1) SliderMin(1.0) SliderMax(200.0) Units(m) Tooltip(Across a wisp)")
	CREFLECT_STRUCT_FIELD(float, NoiseAmount,  "SliderMin(0.0) SliderMax(1.0) Tooltip(0 even, 1 with clear gaps)")
	CREFLECT_STRUCT_FIELD(float, TopVariation, "Min(0) SliderMin(0.0) SliderMax(50.0) Units(m) Tooltip(How far its top rises and falls, in swathes four wisps wide)")
	CREFLECT_STRUCT_FIELD(float, Churn,        "Min(0) SliderMin(0.0) SliderMax(3.0) Units(m/s) Tooltip(Wisps move against each other, also without wind)")

	CREFLECT_STRUCT_FIELD(float, Anisotropy,     "SliderMin(-0.9) SliderMax(0.9) Tooltip(Higher: brighter towards a light, darker away from it)")
	CREFLECT_STRUCT_FIELD(float, ShadowStrength, "SliderMin(0.0) SliderMax(1.0)")
	CREFLECT_STRUCT_FIELD(float, SkyLight,       "Min(0) SliderMin(0.0) SliderMax(2.0) Tooltip(How much of the sky the fog sees: 1 open land, 0.7 valleys and forest, 0.5 narrow streets, 0 indoors. AFogVolumes change it where they are)")
	CREFLECT_STRUCT_FIELD(float, Glow,           "SliderMin(0.0) SliderMax(1.0) Tooltip(How much of what is behind fog is blurred: light that is scattered on its way)")

	CREFLECT_STRUCT_FIELD(float, MaxDistance, "Min(1.0) SliderMin(20.0) SliderMax(8000.0) Units(m) Tooltip(Where the fog ends. Shorter makes finer cells: 100 for closed rooms)")
	CREFLECT_STRUCT_FIELD(float, AirHaze,     "Min(0) SliderMin(0.0) SliderMax(5.0) Tooltip(The air that makes far mountains blue: 1 as in the sky, 0 none)")
CREFLECT_STRUCT_END()

CREFLECT_STRUCT_BEGIN(HCloudSettings)
	CREFLECT_STRUCT_FIELD(bool,  EnableClouds, "")
	CREFLECT_STRUCT_FIELD(float, Coverage,   "SliderMin(0.0) SliderMax(1.0) Tooltip(0 clear, 0.3 a few clouds, 0.5 half the sky, 1 overcast)")
	CREFLECT_STRUCT_FIELD(float, Density,    "Min(0) SliderMin(0.0) SliderMax(0.1) Logarithmic Units(1/m) Tooltip(Light lost per metre inside: 0.01 thin and soft, 0.03 white with grey bottoms, 0.08 dark and heavy)")
	CREFLECT_STRUCT_FIELD(float, Height,     "Min(100) SliderMin(300.0) SliderMax(5000.0) Units(m) Tooltip(To their flat bottom)")
	CREFLECT_STRUCT_FIELD(float, Thickness,  "Min(50) SliderMin(100.0) SliderMax(5000.0) Units(m) Tooltip(From their bottom to the highest tops: 300 flat, 1200 heaps, 4000 towers)")
	CREFLECT_STRUCT_FIELD(float, Size,       "Min(100) SliderMin(500.0) SliderMax(8000.0) Units(m) Tooltip(Across a cloud)")
	CREFLECT_STRUCT_FIELD(float, Detail,     "SliderMin(0.0) SliderMax(1.0) Tooltip(How much lumps and wisps eat into their edges)")
	CREFLECT_STRUCT_FIELD(float, HighClouds, "SliderMin(0.0) SliderMax(1.0) Tooltip(Thin ice clouds far above)")
	CREFLECT_STRUCT_FIELD(float, Speed,      "Min(0) SliderMin(0.0) SliderMax(60.0) Units(m/s) Tooltip(They go where AWind blows)")
	CREFLECT_STRUCT_FIELD(float, Churn,      "Min(0) SliderMin(0.0) SliderMax(20.0) Units(m/s) Tooltip(How fast they change their shape)")
	CREFLECT_STRUCT_FIELD(float, ShadowStrength, "SliderMin(0.0) SliderMax(1.0) Tooltip(How dark their shadows are on all that the sun lights: 1 as in nature, 0 none)")
CREFLECT_STRUCT_END()

CREFLECT_STRUCT_BEGIN(HEffectsSettings)
	CREFLECT_STRUCT_FIELD(HSkySettings, Sky, "")
	CREFLECT_STRUCT_FIELD(HColourCorrectionSettings, ColourCorrection, "")
	CREFLECT_STRUCT_FIELD(HVolumetricFogSettings, VolumetricFog, "")
	CREFLECT_STRUCT_FIELD(HCloudSettings, Clouds, "")
	CREFLECT_STRUCT_FIELD(HDepthOfFieldSettings, DepthOfField, "")
	CREFLECT_STRUCT_FIELD(HFilmGrainSettings, FilmGrain, "")
	CREFLECT_STRUCT_FIELD(HChromaticAberrationSettings, ChromaticAberration, "")
	CREFLECT_STRUCT_FIELD(HVignetteSettings, Vignette, "")
CREFLECT_STRUCT_END()

CREFLECT_ENUM_BEGIN(EDeferredRenderVisualisationMode, "")
    CREFLECT_ENUM_FIELD(EDeferredRenderVisualisationMode::Final, 0)
    CREFLECT_ENUM_FIELD(EDeferredRenderVisualisationMode::GBufferOverview, 1)
    CREFLECT_ENUM_FIELD(EDeferredRenderVisualisationMode::GBufferAlbedo, 2)
    CREFLECT_ENUM_FIELD(EDeferredRenderVisualisationMode::GBufferNormal, 3)
    CREFLECT_ENUM_FIELD(EDeferredRenderVisualisationMode::GBufferRoughness, 4)
    CREFLECT_ENUM_FIELD(EDeferredRenderVisualisationMode::GBufferMetallic, 5)
    CREFLECT_ENUM_FIELD(EDeferredRenderVisualisationMode::GBufferDepth, 6)
    CREFLECT_ENUM_FIELD(EDeferredRenderVisualisationMode::Velocity, 7)
    CREFLECT_ENUM_FIELD(EDeferredRenderVisualisationMode::LightingOnly, 8)
    CREFLECT_ENUM_FIELD(EDeferredRenderVisualisationMode::Shadows, 9)
    CREFLECT_ENUM_FIELD(EDeferredRenderVisualisationMode::Reflections, 10)
    CREFLECT_ENUM_FIELD(EDeferredRenderVisualisationMode::RTGI, 11)
    CREFLECT_ENUM_FIELD(EDeferredRenderVisualisationMode::RadianceCache, 12)
    CREFLECT_ENUM_FIELD(EDeferredRenderVisualisationMode::VolumetricFog, 13)
    CREFLECT_ENUM_FIELD(EDeferredRenderVisualisationMode::TiledLights, 14)
    CREFLECT_ENUM_FIELD(EDeferredRenderVisualisationMode::LightmapDensity, 15)
    CREFLECT_ENUM_FIELD(EDeferredRenderVisualisationMode::LightmapDiffuse, 16)
    CREFLECT_ENUM_FIELD(EDeferredRenderVisualisationMode::MaterialAO, 17)
    CREFLECT_ENUM_FIELD(EDeferredRenderVisualisationMode::ShadingTiles, 18)
    CREFLECT_ENUM_FIELD(EDeferredRenderVisualisationMode::MeshLODs, 19)
    CREFLECT_ENUM_FIELD(EDeferredRenderVisualisationMode::MeshClusters, 20)
    CREFLECT_ENUM_FIELD(EDeferredRenderVisualisationMode::RTGIReflection, 21)
CREFLECT_ENUM_END()
CREFLECT_ENUM_BEGIN(EDeferredGlobalIlluminationMode, "")
    CREFLECT_ENUM_FIELD(EDeferredGlobalIlluminationMode::None, 0)
    CREFLECT_ENUM_FIELD(EDeferredGlobalIlluminationMode::RTGI, 1)
    CREFLECT_ENUM_FIELD(EDeferredGlobalIlluminationMode::IV, 2)
CREFLECT_ENUM_END()
CREFLECT_STRUCT_BEGIN(HDeferredRenderSettings, "")
    CREFLECT_STRUCT_FIELD(bool, ApplyTAA, "")
    CREFLECT_STRUCT_FIELD(bool, ApplyFSR1, "")
    CREFLECT_STRUCT_FIELD(bool, ApplyFSR1Sharpening, "")
    CREFLECT_STRUCT_FIELD(bool, RTGIUseDenoiser, "")
    CREFLECT_STRUCT_FIELD(bool, RTGIUseRadianceCache, "")
    CREFLECT_STRUCT_FIELD(float, FSR1Sharpening, "")
    CREFLECT_STRUCT_FIELD(float, RenderResolution, "")
    CREFLECT_STRUCT_FIELD(float, RTGIDiffuseBoost, "")
    CREFLECT_STRUCT_FIELD(int, RTGIDownsampleFactor, "")
    CREFLECT_STRUCT_FIELD(EDeferredGlobalIlluminationMode, GlobalIlluminationMode, "")
    CREFLECT_STRUCT_FIELD(EDeferredRenderVisualisationMode, VisualisationMode, "")
    CREFLECT_STRUCT_FIELD(int, ForceMeshLOD, "")
CREFLECT_STRUCT_END()
