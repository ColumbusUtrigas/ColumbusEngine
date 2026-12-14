#pragma once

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
	};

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
		int _pad[3];
	};

	static constexpr int GPUMATERIAL_FLAG_NORMAL_RG = 1 << 0;

	// Slot of a material in the shared material table, see GPUResources.
	using HGPUMaterial = TStableSparseArray<GPUMaterialCompact>::Handle;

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

		// Slot in GPUResources, owned by whoever added it (the asset loader for assets).
		// After changing the fields above, call GPUResources::UpdateMaterial.
		HGPUMaterial GPU;
	};

}

CREFLECT_DECLARE_ENUM(Columbus::MaterialShadingMode, "7CD59391-C096-4B81-8282-A88D5A2E3C0B");
CREFLECT_DECLARE_STRUCT(Columbus::Material, 3, "F83F16E6-9E7E-4A8A-B2DC-C11216858BE7");
