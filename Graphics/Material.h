#pragma once

#include <span>
#include <cstddef>

#include <Math/Vector3.h>
#include <Math/Vector4.h>
#include <Core/Asset.h>
#include <Core/StableSparseArray.h>
#include <Core/Reflection.h>
#include <Graphics/Core/Texture.h>

namespace Columbus
{
	enum class MaterialShadingMode
	{
		Opaque = 0,
		Transparent = 1,
		Refractive = 2,
		Masked = 3,
		Water = 4, // drawn by its own pass over the lit scene, see RenderPasses/Water.cpp and Material::Water
	};

	// Not part of the opaque scene: drawn after it is lit, and casts no shadows
	inline bool IsDrawnOverScene(MaterialShadingMode Mode)
	{
		return Mode == MaterialShadingMode::Transparent || Mode == MaterialShadingMode::Refractive || Mode == MaterialShadingMode::Water;
	}

	// Shader-visible packed material, see GPUScene.hlsli. Texture ids are bindless slots.
	struct GPUMaterialCompact
	{
		Vector4 AlbedoFactor;
		Vector4 EmissiveFactor;

		int AlbedoId;
		int NormalId;
		int OrmID;
		int EmissiveId;

		float Roughness;
		float Metallic;

		int Flags;
		int ShadingMode;
		float AlphaCutoff;

		// Layer parameters, 0 when the layer is absent, see Material
		float CoatWeight;
		float CoatRoughness;
		float Retroreflectivity;

		Vector3 CoatColour;         // 80
		float   OcclusionStrength;
		Vector3 TransmissionColour; // 96
		float   Transmission;
		float   Anisotropy;         // 112
		float   AnisotropyRotation; // radians
		float   ThinFilmWeight;
		float   ThinFilmIOR;
		float   ThinFilmThicknessMin; // 128, nm
		float   ThinFilmThicknessMax;
		float   GlintWeight;
		float   GlintDensity;
		float   GlintRoughness;     // 144
		int     AnisotropyId;
		int     TransmissionColourId;
		int     ThinFilmId;
		int     CoatNormalId;       // 160
		u32     DecalStrengths[2];  // MaterialDecalSettings as bytes: albedo, normal, roughness, metallic | occlusion, emissive, layers
		int     _Pad;

		// Water materials have no layers, their weights stay 0 and these fields hold MaterialWaterSettings
		// instead: AlbedoFactor Colour, TransmissionColour Tint, ThinFilmThicknessMin Clarity,
		// ThinFilmThicknessMax Ripples, GlintDensity ShoreFade, GlintRoughness the scale of MaxRoughness. See LoadWaterMaterial in Water.hlsli.
	};

	static_assert(sizeof(GPUMaterialCompact) == 176, "GPUMaterialCompact must match GPUSceneMaterialCompact in GPUScene.hlsli");
	static_assert(offsetof(GPUMaterialCompact, CoatColour) == 80 && offsetof(GPUMaterialCompact, TransmissionColour) == 96 &&
		offsetof(GPUMaterialCompact, Anisotropy) == 112 && offsetof(GPUMaterialCompact, ThinFilmThicknessMin) == 128 &&
		offsetof(GPUMaterialCompact, GlintRoughness) == 144 && offsetof(GPUMaterialCompact, CoatNormalId) == 160,
		"GPUMaterialCompact float3 members must sit on 16 byte boundaries, as in GPUScene.hlsli");

	// bits 0 and 2 are free (two channel normals moved to the texture info, see GPUResources)
	static constexpr int GPUMATERIAL_FLAG_TWO_SIDED      = 1 << 1; // back faces are drawn, with flipped normals
	static constexpr int GPUMATERIAL_FLAG_TRANSMISSION   = 1 << 3; // lit from behind too, see Material::Transmission
	// Shading tiers, see ShadingClassify.hlsl: tier 0 is the base and transmission, these raise it
	static constexpr int GPUMATERIAL_FLAG_LAYERS         = 1 << 4; // coat, thin film or anisotropy: tier 1
	static constexpr int GPUMATERIAL_FLAG_GLINTS_RETRO   = 1 << 5; // glints or retroreflection: tier 2

	// Slot of a material in the shared material table, see GPUResources.
	using HGPUMaterial = TStableSparseArray<GPUMaterialCompact>::Handle;

	// How the material blends when a decal (ADecal) projects it: how much of each channel replaces
	// the surface's, times the decal's coverage (its alpha by the shading mode: Transparent blends
	// by the albedo alpha, Masked cuts at AlphaCutoff, Opaque covers the whole box; then the decal's
	// opacity and fades). 0 leaves the channel untouched: a puddle keeps the ground's albedo, paint
	// keeps its bumps. Ignored when the material is on a mesh.
	struct MaterialDecalSettings
	{
		float Albedo    = 1.0f;
		float Normal    = 1.0f;
		float Roughness = 1.0f;
		float Metallic  = 1.0f;
		float Occlusion = 1.0f;
		float Emissive  = 0.0f;
		float Layers    = 0.0f; // coat, thin film and retroreflection
	};

	// Water (MaterialShadingMode::Water). The textures and layers of the material are not used.
	struct MaterialWaterSettings
	{
		Vector3 Colour  = Vector3(0.012f, 0.035f, 0.033f); // of deep water: the light it scatters back
		Vector3 Tint    = Vector3(0.10f, 0.45f, 0.42f);    // what is left of white light after Clarity metres
		float   Clarity = 3.0f;

		// The waves themselves come from the wind (AWind) and the flow (AWater::FlowSpeed)
		float Ripples    = 1.0f; // scales them, 1 is what the wind and flow make on open water

		float ShoreFade  = 0.2f; // metres of depth over which it comes in at the shore

		// Ripples finer than a pixel make water rough, up to Roughest. Its reflections see all of that scaled
		// down, so that it is at most this. Glints and how much it reflects keep the real one.
		static constexpr float Roughest = 0.45f;
		float MaxRoughness = Roughest;

		// The colours of water that absorbs and scatters this much of red, green and blue light per metre
		void SetColour(const Vector3& Absorption, const Vector3& Scattering);
	};

	// Waters to start from, for SetColour: pure water and what is dissolved and afloat in it
	struct WaterPreset
	{
		const char* Name;
		Vector3     Absorption;
		Vector3     Scattering;
	};
	std::span<const WaterPreset> GetWaterPresets();

	struct Material
	{
		Vector4 AlbedoFactor;
		Vector4 EmissiveFactor;
		MaterialShadingMode ShadingMode = MaterialShadingMode::Opaque;
		float AlphaCutoff = 0.5f;

		// textures
		AssetRef<Texture2> Albedo;
		AssetRef<Texture2> Normal;
		AssetRef<Texture2> Orm; // r - occlusion, g - roughness, b - metallic, a - unused
		AssetRef<Texture2> Emissive;

		// used when no Orm
		float Roughness = 1;
		float Metallic = 0;

		// How much of the Orm red channel darkens indirect light (glTF occlusion strength).
		// 0 for textures whose red channel is not occlusion.
		float OcclusionStrength = 1.0f;

		// Draw back faces too, lit with flipped normals: leaves, cloth, paper (glTF doubleSided)
		bool TwoSided = false;

		// Layers, in the spirit of OpenPBR: every layer has a weight and any combination is valid.
		// A layer at weight 0 costs nothing; the shading pass skips it.

		// Coat: a dielectric layer (IOR 1.5) over the base surface, such as car paint or varnish
		float   CoatWeight    = 0.0f;
		float   CoatRoughness = 0.05f;
		Vector3 CoatColour    = Vector3(1, 1, 1); // tints everything seen through the coat
		AssetRef<Texture2> CoatNormal;            // the coat's own normal map; flat (geometry) without one

		// Anisotropic specular, brushed metal (glTF KHR_materials_anisotropy, Blender Anisotropic):
		// the highlight stretches along the brushing direction, the tangent rotated by AnisotropyRotation
		// (radians). The texture holds a tangent-space direction in RG and a strength multiplier in B.
		float Anisotropy         = 0.0f;
		float AnisotropyRotation = 0.0f;
		AssetRef<Texture2> AnisotropyTexture;

		// Thin diffuse transmission, leaves and paper lit from behind (glTF KHR_materials_diffuse_transmission):
		// this fraction of the diffuse goes through the surface, tinted by TransmissionColour (and its texture).
		// Usually wants TwoSided.
		float   Transmission       = 0.0f;
		Vector3 TransmissionColour = Vector3(1, 1, 1);
		AssetRef<Texture2> TransmissionColourTexture;

		// Thin film interference over the base, iridescence (glTF KHR_materials_iridescence, Blender Thin Film):
		// soap bubbles, oil, heat tint, chameleon paint. Thickness in nm; the texture's green channel picks
		// between the minimum and maximum, without it the thickness is the maximum.
		float ThinFilmWeight       = 0.0f;
		float ThinFilmIOR          = 1.3f;
		float ThinFilmThicknessMin = 100.0f;
		float ThinFilmThicknessMax = 400.0f;
		AssetRef<Texture2> ThinFilmTexture;

		// Glints, sparkling metallic flakes (Deliot and Belcour 2023): the base specular breaks into
		// individual flakes up close and averages back to the smooth highlight from afar.
		// Density is log flakes per unit UV area, Roughness the spread of one flake's reflection.
		float GlintWeight    = 0.0f;
		float GlintDensity   = 20.0f;
		float GlintRoughness = 0.02f;

		// Retroreflection of the base specular: 1 sends it back towards the light (signs, road markings).
		// The Minimal Retroreflective Microfacet model, see RetroreflectedView in BRDF.hlsli
		float Retroreflectivity = 0.0f;

		// Used when a decal projects the material
		MaterialDecalSettings Decal;

		// Used in the Water mode
		MaterialWaterSettings Water;

		// Slot in GPUResources, owned by whoever added it (the asset loader for assets).
		// After changing the fields above, call GPUResources::UpdateMaterial.
		HGPUMaterial GPU;
	};

}

CREFLECT_DECLARE_ENUM(Columbus::MaterialShadingMode, "7CD59391-C096-4B81-8282-A88D5A2E3C0B");
CREFLECT_DECLARE_STRUCT(Columbus::MaterialDecalSettings, 1, "5D2B8E41-7C3A-4F96-A1E8-9B0C4D6F2A73");
CREFLECT_DECLARE_STRUCT(Columbus::MaterialWaterSettings, 1, "0B5E7C1D-93A4-4E3F-8D26-5AF17C0E9B48");
CREFLECT_DECLARE_STRUCT(Columbus::Material, 3, "F83F16E6-9E7E-4A8A-B2DC-C11216858BE7");
