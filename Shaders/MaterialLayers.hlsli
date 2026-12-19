#pragma once

// Layers of a material over its base, in the spirit of OpenPBR: each has a weight, any
// combination is valid, and a layer at weight 0 is absent and skipped. Directions are in the
// surface's tangent space; SetBRDFLayers (BRDF.hlsli) moves them to world space.
// See Material in Material.h for what each parameter means.
struct MaterialLayers
{
	float  CoatWeight;
	float  CoatRoughness;
	float3 CoatColour;
	float3 CoatNormal;          // tangent space, (0, 0, 1) is the geometry normal

	float  Retroreflectivity;

	float  Anisotropy;
	float2 AnisotropyDirection; // tangent space, unit

	float  Transmission;
	float3 TransmissionColour;

	float  ThinFilmWeight;
	float  ThinFilmThickness;   // nm
	float  ThinFilmIOR;

	float  GlintWeight;
	float  GlintDensity;        // log flakes per unit UV area
	float  GlintRoughness;
};

MaterialLayers DefaultMaterialLayers()
{
	MaterialLayers Result      = (MaterialLayers)0;
	Result.CoatColour          = 1;
	Result.CoatNormal          = float3(0, 0, 1);
	Result.AnisotropyDirection = float2(1, 0);
	Result.TransmissionColour  = 1;
	Result.ThinFilmIOR         = 1.3;
	return Result;
}
