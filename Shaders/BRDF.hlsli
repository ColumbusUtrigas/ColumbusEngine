#pragma once

#include "Common.hlsli"

// references
// [0] https://boksajak.github.io/files/CrashCourseBRDF.pdf
// https://github.com/boksajak/brdf/blob/master/brdf.h
// https://agraphicsguynotes.com/posts/sample_microfacet_brdf/
// https://www.reedbeta.com/blog/hows-the-ndf-really-defined/
// https://graphicrants.blogspot.com/2013/08/specular-brdf-reference.html
// https://computergraphics.stackexchange.com/questions/4979/what-is-importance-sampling

#include "MaterialLayers.hlsli"

static const float COAT_F0  = 0.04f; // IOR 1.5
static const float COAT_IOR = 1.5f;

// Zero-initialise ((BRDFData)0) and fill what is known: zeroed layers are absent.
struct BRDFData
{
	float3 N; // normal
	float3 V; // view, dir_to_camera
	float3 L; // light direction

	float3 Albedo;
	float  Roughness;
	float  Metallic;

	// Layers, OpenPBR style: each has a weight, any combination is valid, 0 is absent.
	// See MaterialLayers and Material in Material.h.
	float  CoatWeight;        // dielectric coat over the base
	float  CoatRoughness;
	float3 CoatColour;        // tints what is seen through the coat
	float3 CoatN;             // the coat's own normal

	float  Retroreflectivity; // blend of the base specular towards its retroreflected (MRM) form

	float  Anisotropy;        // base specular, rougher along T (KHR_materials_anisotropy)
	float3 T;                 // anisotropy direction, orthogonal to N
	float3 B;

	float  Transmission;      // thin diffuse transmission, lit from behind
	float3 TransmissionColour;

	float  ThinFilmWeight;    // thin film interference over the base specular
	float  ThinFilmThickness; // nm
	float  ThinFilmIOR;
	float3 ThinFilmFresnelNV; // the film's reflectance at N.V, shared by every light, see PrecomputeThinFilm; negative until then

	// Glints replace the base specular distribution where the pixel footprint is known,
	// see SetBRDFGlintFootprint; without one (ray tracing) the smooth distribution stays.
	float  GlintWeight;
	float  GlintDensity;
	float  GlintRoughness;
	float2 GlintUV;
	float2 GlintUVDx;
	float2 GlintUVDy;
};

// Moves the material's layers to world space. N must already be the shading normal; TBN is the
// interpolated surface frame (tangent, bitangent, geometry normal) the material's tangent-space
// directions are in.
void SetBRDFLayers(inout BRDFData Data, MaterialLayers Layers, float3x3 TBN)
{
	Data.CoatWeight        = Layers.CoatWeight;
	Data.CoatRoughness     = Layers.CoatRoughness;
	Data.CoatColour        = Layers.CoatColour;
	Data.CoatN             = Data.N;
	if (Layers.CoatWeight > 0.0f)
	{
		Data.CoatN = normalize(mul(Layers.CoatNormal, TBN));
	}

	Data.Retroreflectivity = Layers.Retroreflectivity;

	// tangent frame around the shading normal, turned to the anisotropy direction
	const float3 Direction = mul(float3(Layers.AnisotropyDirection, 0), TBN);
	const float3 T         = Direction - Data.N * dot(Data.N, Direction);
	Data.T          = dot(T, T) > 1e-8f ? normalize(T) : ComputeTangentsFromVector(Data.N)[0];
	Data.B          = cross(Data.N, Data.T);
	Data.Anisotropy = Layers.Anisotropy;

	Data.Transmission       = Layers.Transmission;
	Data.TransmissionColour = Layers.TransmissionColour;

	Data.ThinFilmWeight    = Layers.ThinFilmWeight;
	Data.ThinFilmThickness = Layers.ThinFilmThickness;
	Data.ThinFilmIOR       = Layers.ThinFilmIOR;
	Data.ThinFilmFresnelNV = -1.0f;

	Data.GlintWeight    = Layers.GlintWeight;
	Data.GlintDensity   = Layers.GlintDensity;
	Data.GlintRoughness = Layers.GlintRoughness;
	Data.GlintUV        = 0;
	Data.GlintUVDx      = 0;
	Data.GlintUVDy      = 0;

	// Shading tiers compile the features a tile has none of out of the shading pass: with their
	// weights constant 0 the compiler drops their code and registers, see ShadingPass.hlsl
#if BRDF_NO_LAYERS
	Data.CoatWeight     = 0.0f;
	Data.ThinFilmWeight = 0.0f;
	Data.Anisotropy     = 0.0f;
#endif
#if BRDF_NO_GLINTS_RETRO
	Data.GlintWeight       = 0.0f;
	Data.Retroreflectivity = 0.0f;
#endif
}

// Material UV and its screen-space gradients: lets glints count the flakes under the pixel
void SetBRDFGlintFootprint(inout BRDFData Data, float2 UV, float2 Ddx, float2 Ddy)
{
	Data.GlintUV   = UV;
	Data.GlintUVDx = Ddx;
	Data.GlintUVDy = Ddy;
}

bool HasCoat(BRDFData Data)
{
	return Data.CoatWeight > 0.0f;
}

bool HasGlints(BRDFData Data)
{
	return Data.GlintWeight > 0.0f && (any(Data.GlintUVDx != 0.0f) || any(Data.GlintUVDy != 0.0f));
}

// What the coat leaves of the light passing through it, both ways
float3 CoatTint(BRDFData Data)
{
	return lerp(1.0f.xxx, Data.CoatColour, Data.CoatWeight);
}

// The normal an isotropic lobe reflects about to stand in for the anisotropic one: bent towards
// the brushing so reflections stretch along it (glTF sample viewer, after Revie 2011).
float3 AnisotropicBentNormal(BRDFData Data)
{
	if (Data.Anisotropy <= 0.0f)
	{
		return Data.N;
	}

	const float3 Tangent    = cross(Data.B, Data.V);
	const float3 Normal     = cross(Tangent, Data.B);
	const float  Bend       = 1.0f - Data.Anisotropy * (1.0f - saturate(Data.Roughness));
	const float  Bend2      = Bend * Bend;
	return normalize(lerp(Normal, Data.N, Bend2 * Bend2));
}

// The single lobe that ray traced reflections trace and denoise: the coat when there is one
// (the base then reflects its surroundings only blurred, see ReflectsSurroundings), the base specular otherwise. Anisotropy is
// approximated by an isotropic lobe about the bent normal.
BRDFData GetReflectionLobe(BRDFData Data)
{
	if (HasCoat(Data))
	{
		Data.N         = Data.CoatN;
		Data.Roughness = Data.CoatRoughness;
		Data.Metallic  = 0.0f;
		Data.Albedo    = 0.0f; // F0 = COAT_F0
	}
	else
	{
		Data.N = AnisotropicBentNormal(Data);
	}

	Data.CoatWeight        = 0.0f;
	Data.Retroreflectivity = 0.0f;
	Data.Anisotropy        = 0.0f;
	Data.Transmission      = 0.0f;
	Data.ThinFilmWeight    = 0.0f;
	Data.GlintWeight       = 0.0f;
	return Data;
}

// The Minimal Retroreflective Microfacet model (Portsmouth, Raab, Belcour, Liu, JCGT 2026):
// any microfacet BRDF becomes retroreflective by evaluating it with the view direction mirrored
// about the normal. N.V' = N.V, so albedo, the split-sum LUT and pdfs carry over unchanged.
float3 RetroreflectedView(float3 N, float3 V)
{
	return 2.0f * dot(N, V) * N - V;
}

struct BRDFSample
{
	float3 Dir;
	float  Pdf;
};

static const float GGX_MIN_ROUGHNESS = 0.02f;

float ClampGGXRoughness(float Roughness)
{
	return max(saturate(Roughness), GGX_MIN_ROUGHNESS);
}

float3 LambertDiffuseBRDF(float3 Albedo)
{
	return Albedo * ONE_OVER_PI;
}

#define USE_EON_DIFFUSE_BRDF 1

BRDFSample SampleBRDF_Lambert(float3 Normal, float2 Xi)
{
	float pdf;

	BRDFSample Sample;
	// uniform hemisphere, pdf = 1
	// Sample.Dir = RandomDirectionHemisphere(Xi, Normal);
	// Sample.Pdf = 1;

	// cosine weighted
	Sample.Dir = Random::RandomDirectionHemisphereCosine(Xi, Normal, pdf);
	Sample.Pdf = pdf;
	return Sample;
}

float LambertDiffusePDF(float3 Normal, float3 L)
{
	return saturate(dot(Normal, L)) * ONE_OVER_PI;
}

// EON diffuse BRDF
// from "EON: A Practical Energy-Preserving Rough Diffuse BRDF" 2025 by Portsmouth, Kutz, Hill

static const float RCP_PI = 1.0f / PI;
static const float CONSTANT_1_FON = 0.5f - 2.0f / (3.0f * PI);
static const float CONSTANT_2_FON = 2.0f / 3.0f - 28.0f / (15.0f * PI);

float E_FON_Exact(float mu, float r)
{
    float AF = 1.0f / (1.0f + CONSTANT_1_FON * r); // FON A coefficient
    float BF = r * AF; // FON B coefficient

    float Si = sqrt(1.0f - mu * mu);
    float G = Si * (acos(mu) - Si * mu)
             + (2.0f / 3.0f) * ((Si / mu) * (1.0f - Si * Si * Si) - Si);

    return AF + BF * RCP_PI * G;
}

float E_FON_Approx(float mu, float r)
{
    float mucomp = 1.0f - mu;

    static const float g1 = 0.057108529f;
    static const float g2 = 0.491881867f;
    static const float g3 = -0.332181442f;
    static const float g4 = 0.0714429953f;

    float GoverPi = mucomp * (g1 + mucomp * (g2 + mucomp * (g3 + mucomp * g4)));

    return (1.0f + r * GoverPi) / (1.0f + CONSTANT_1_FON * r);
}

// Evaluates EON BRDF value, given inputs:
// rho = single-scattering albedo parameter
// r   = roughness in [0, 1]
// exact = flag to select exact or fast approximate version
//
// Assumes directions are in local space where z aligns with the surface normal.
float3 F_EON(float3 rho, float r, float3 wi_local, float3 wo_local, bool exact)
{
    float mu_i = wi_local.z; // input angle cos
    float mu_o = wo_local.z; // output angle cos

    float s = dot(wi_local, wo_local) - mu_i * mu_o; // QON s term
    float sovert = (s > 0.0f) ? s / max(mu_i, mu_o) : s; // FON s/t

    float AF = 1.0f / (1.0f + CONSTANT_1_FON * r); // FON A coefficient

    float3 f_ss = rho * RCP_PI * AF * (1.0f + r * sovert); // single-scatter lobe

    float EFo = exact ? E_FON_Exact(mu_o, r) : E_FON_Approx(mu_o, r); // FON wo albedo
    float EFi = exact ? E_FON_Exact(mu_i, r) : E_FON_Approx(mu_i, r); // FON wi albedo

    float avgEF = AF * (1.0f + CONSTANT_2_FON * r); // average albedo

    float3 rho_ms = (rho * rho) * avgEF / (float3(1.0f, 1.0f, 1.0f) - rho * (1.0f - avgEF));

    static const float eps = 1.0e-7f;

    float3 f_ms = (rho_ms * RCP_PI)
                * max(eps, 1.0f - EFo)
                * max(eps, 1.0f - EFi)
                / max(eps, 1.0f - avgEF);

    return f_ss + f_ms;
}

// Computes EON directional albedo.
float3 E_EON(float3 rho, float r, float3 wi_local, bool exact)
{
    float mu_i = wi_local.z; // input angle cos
    float AF = 1.0f / (1.0f + CONSTANT_1_FON * r); // FON A coefficient
    float EF = exact ? E_FON_Exact(mu_i, r) : E_FON_Approx(mu_i, r); // FON wi albedo
    float avgEF = AF * (1.0f + CONSTANT_2_FON * r); // average albedo
    float3 rho_ms = (rho * rho) * avgEF / (float3(1.0f, 1.0f, 1.0f) - rho * (1.0f - avgEF));
    return rho * EF + rho_ms * (1.0f - EF);
}

void EON_LTC_Coeffs(float mu, float r, out float a, out float b, out float c, out float d)
{
    a = 1.0f + r * (0.303392f + (-0.518982f + 0.111709f * mu) * mu + (-0.276266f + 0.335918f * mu) * r);
    b = r * (-1.16407f + 1.15859f * mu + (0.150815f - 0.150105f * mu) * r) / (mu * mu * mu - 1.43545f);
    c = 1.0f + r * (0.20013f + (-0.506373f + 0.261777f * mu) * mu);
    d = r * (0.540852f + (-1.01625f + 0.475392f * mu) * mu) / (-1.0743f + (0.0725628f + mu) * mu);
}

float3x3 OrthonormalBasisLTC(float3 wo_local)
{
	float3 X = float3(wo_local.x, wo_local.y, 0.0f);
	if (dot(X, X) < 1.0e-5f)
	{
		X = float3(1.0f, 0.0f, 0.0f);
	}
	else
	{
		X = normalize(X);
	}

	float3 Y = float3(-X.y, X.x, 0.0f);
	float3 Z = float3(0.0f, 0.0f, 1.0f);

	return float3x3(X, Y, Z);
}

float3 EON_UniformLobeSample(float u1, float u2)
{
	float SinTheta = sqrt(max(1.0f - u1 * u1, 0.0f));
	float Phi = TWO_PI * u2;
	return float3(SinTheta * cos(Phi), SinTheta * sin(Phi), u1);
}

float4 EON_LTC_Sample(float3 wo_local, float r, float u1, float u2)
{
    float a, b, c, d;
    EON_LTC_Coeffs(wo_local.z, r, a, b, c, d); // Coeffs of LTC M

    // CLTC sampling
    float R = sqrt(u1);
    float phi = 2.0f * PI * u2;

    float x = R * cos(phi);
    float y = R * sin(phi);

    // CLTC sampling factors
    float vz = 1.0f / sqrt(d * d + 1.0f);
    float s = 0.5f * (1.0f + vz);

    x = -lerp(sqrt(1.0f - y * y), x, s);

    // omega_H sample via CLTC
    float3 wh = float3(
        x,
        y,
        sqrt(max(1.0f - (x * x + y * y), 0.0f))
    );

    // PDF of omega_H sample
    float pdf_wh = wh.z / (PI * s);

    // M * omega_H, unnormalized
    float3 wi = float3(
        a * wh.x + b * wh.z,
        c * wh.y,
        d * wh.x + wh.z
    );

    float len = max(length(wi), 1.0e-7f);

    // |M|
    float detM = max(c * (a - b * d), 1.0e-7f);

    // omega_i sample PDF
    float pdf_wi = pdf_wh * len * len * len / detM;

    // omega_i -> local space
    float3x3 fromLTC = ComputeTangentsFromVector(wo_local);
    wi = normalize(mul(wi, fromLTC));

    return float4(wi, pdf_wi);
}

float EON_LTC_PDF(float3 wo_local, float3 wi_local, float r)
{
    // omega_i -> LTC space
    float3x3 toLTC = ComputeTangentsFromVector(wo_local);
    float3 wi = mul(toLTC, wi_local);

    float a, b, c, d;
    EON_LTC_Coeffs(wo_local.z, r, a, b, c, d); // Coeffs of LTC M

    // |M|
    float detM = max(c * (a - b * d), 1.0e-7f);

    // adj(M) * omega_i
    float3 wh = float3(
        c * (wi.x - b * wi.z),
        (a - b * d) * wi.y,
        -c * (d * wi.x - a * wi.z)
    );

    // ||M||M^-1 omega_i||
    float lenSqr = max(dot(wh, wh), 1.0e-7f);

    // CLTC sampling factors
    float vz = 1.0f / sqrt(d * d + 1.0f);
    float s = 0.5f * (1.0f + vz);

    // omega_i sample PDF
    float pdf = detM * detM / (lenSqr * lenSqr)
              * max(wh.z, 0.0f)
              / (PI * s);

    return pdf;
}

float EON_UniformLobeProbability(float3 wo_local, float r)
{
	float mu = saturate(wo_local.z);
	float Pu = pow(saturate(r), 0.1f) * (0.162925f + (-0.372058f + (0.538233f - 0.290822f * mu) * mu) * mu);
	return saturate(Pu);
}

float4 EON_Sample(float3 wo_local, float r, float u1, float u2)
{
	float Pu = EON_UniformLobeProbability(wo_local, r);
	float Pc = 1.0f - Pu;

	float3 wi;
	float pdf_c;
	if (u1 <= Pu && Pu > 1.0e-5f)
	{
		u1 /= Pu;
		wi = EON_UniformLobeSample(u1, u2);
		pdf_c = EON_LTC_PDF(wo_local, wi, r);
	}
	else
	{
		u1 = Pc > 1.0e-5f ? (u1 - Pu) / Pc : u1;
		float4 CltcSample = EON_LTC_Sample(wo_local, r, u1, u2);
		wi = CltcSample.xyz;
		pdf_c = CltcSample.w;
	}

	float pdf_u = 0.5f * ONE_OVER_PI;
	float pdf = Pu * pdf_u + Pc * pdf_c;
	return float4(wi, max(pdf, 1.0e-7f));
}

float EON_PDF(float3 wo_local, float3 wi_local, float r)
{
	float Pu = EON_UniformLobeProbability(wo_local, r);
	float Pc = 1.0f - Pu;
	float pdf_u = 0.5f * ONE_OVER_PI;
	float pdf_c = EON_LTC_PDF(wo_local, wi_local, r);
	return max(Pu * pdf_u + Pc * pdf_c, 1.0e-7f);
}

///////////////////////////////////////////////////////////////////////////////

BRDFSample SampleDiffuseBRDF(BRDFData Data, float2 Xi)
{
#if USE_EON_DIFFUSE_BRDF
	float3x3 LocalTransform = ComputeTangentsFromVector(Data.N);
	float3 WoLocal = mul(LocalTransform, Data.V);
	WoLocal.z = max(WoLocal.z, 1.0e-4f);

	float4 EonSample = EON_Sample(normalize(WoLocal), saturate(Data.Roughness), Xi.x, Xi.y);

	BRDFSample Sample;
	Sample.Dir = normalize(mul(EonSample.xyz, LocalTransform));
	Sample.Pdf = EonSample.w;
	return Sample;
#else
	return SampleBRDF_Lambert(Data.N, Xi);
#endif
}

float DiffuseBRDFPDF(BRDFData Data, float3 L)
{
#if USE_EON_DIFFUSE_BRDF
	float3x3 LocalTransform = ComputeTangentsFromVector(Data.N);
	float3 WiLocal = mul(LocalTransform, L);
	float3 WoLocal = mul(LocalTransform, Data.V);
	WiLocal.z = max(WiLocal.z, 1.0e-4f);
	WoLocal.z = max(WoLocal.z, 1.0e-4f);
	return EON_PDF(normalize(WoLocal), normalize(WiLocal), saturate(Data.Roughness));
#else
	return LambertDiffusePDF(Data.N, L);
#endif
}

float3 EvaluateDiffuseBRDF(BRDFData Data)
{
	float NdotL = saturate(dot(Data.N, Data.L));
	float NdotV = saturate(dot(Data.N, Data.V));
	if (NdotL <= 0.0f || NdotV <= 0.0f)
	{
		return 0.0.xxx;
	}

#if USE_EON_DIFFUSE_BRDF
	float3x3 LocalTransform = ComputeTangentsFromVector(Data.N);
	float3 WiLocal = mul(LocalTransform, Data.L);
	float3 WoLocal = mul(LocalTransform, Data.V);
	WiLocal.z = max(WiLocal.z, 1.0e-4f);
	WoLocal.z = max(WoLocal.z, 1.0e-4f);

	return F_EON(saturate(Data.Albedo), saturate(Data.Roughness), normalize(WiLocal), normalize(WoLocal), false);
#else
	return LambertDiffuseBRDF(Data.Albedo);
#endif
}

// D_GGX
// https://boksajak.github.io/files/CrashCourseBRDF.pdf
float DistributionGGX(float3 N, float3 H, float roughness)
{
	roughness = ClampGGXRoughness(roughness);
	float a = roughness * roughness;
	float a2 = a * a;
	float NdotH = max(dot(N, H), 0.0);
	float NdotH2 = NdotH * NdotH;

	float num = a2;
	float denom = (NdotH2 * (a2 - 1.0) + 1.0);
	denom = PI * denom * denom;

	return num / denom;
}

float GeometryGGX(float a, float ndotl, float ndotv)
{
	float a2 = max(a * a, 0.001f);

	float gv = ndotl * sqrt(a2 + (1.0f - a2) * ndotv * ndotv);
	float gl = ndotv * sqrt(a2 + (1.0f - a2) * ndotl * ndotl);

	return 0.5f / max(gv + gl, 0.001f);
}

// Specular occlusion from material AO (Lagarde and de Rousiers 2014, Moving Frostbite to PBR):
// a cavity hides less of a sharp lobe seen head-on than of a rough one seen at grazing angles.
float SpecularOcclusion(float NdotV, float AO, float Roughness)
{
	return saturate(pow(NdotV + AO, exp2(-16.0 * Roughness - 1.0)) - 1.0 + AO);
}

float3 BRDFF0(BRDFData Data)
{
    return lerp(float3(0.04, 0.04, 0.04), Data.Albedo, Data.Metallic);
}

float3 FresnelSchlick(float CosTheta, float3 F0)
{
    return F0 + (1.0.xxx - F0) * pow(1.0 - saturate(CosTheta), 5.0);
}

///////////////////////////////////////////////////////////////////////////////
// Thin film interference (Belcour and Barla 2017, A Practical Extension to Microfacet Theory for
// the Modeling of Varying Iridescence), as in KHR_materials_iridescence and its sample viewer.

float3 ThinFilmIorToFresnel0(float3 TransmittedIor, float IncidentIor)
{
	const float3 R = (TransmittedIor - IncidentIor) / (TransmittedIor + IncidentIor);
	return R * R;
}

float ThinFilmIorToFresnel0(float TransmittedIor, float IncidentIor)
{
	const float R = (TransmittedIor - IncidentIor) / (TransmittedIor + IncidentIor);
	return R * R;
}

float3 ThinFilmFresnel0ToIor(float3 F0)
{
	const float3 SqrtF0 = sqrt(F0);
	return (1.0f + SqrtF0) / (1.0f - SqrtF0);
}

// Fourier transform of the CIE 1931 colour matching functions, evaluated at an optical path
// difference (nm) and phase shift, to linear Rec.709 (Belcour and Barla, supplemental)
float3 ThinFilmSensitivity(float OPD, float3 Shift)
{
	const float  Phase = 2.0f * PI * OPD * 1.0e-9f;
	const float3 Val   = float3(5.4856e-13f, 4.4201e-13f, 5.2481e-13f);
	const float3 Pos   = float3(1.6810e+06f, 1.7953e+06f, 2.2084e+06f);
	const float3 Var   = float3(4.3278e+09f, 9.3046e+09f, 6.6121e+09f);

	float3 XYZ = Val * sqrt(2.0f * PI * Var) * cos(Pos * Phase + Shift) * exp(-Phase * Phase * Var);
	XYZ.x += 9.7470e-14f * sqrt(2.0f * PI * 4.5282e+09f) * cos(2.2399e+06f * Phase + Shift.x) * exp(-4.5282e+09f * Phase * Phase);
	XYZ /= 1.0685e-7f;

	return float3(
		 3.2404542f * XYZ.x - 1.5371385f * XYZ.y - 0.4985314f * XYZ.z,
		-0.9692660f * XYZ.x + 1.8760108f * XYZ.y + 0.0415560f * XYZ.z,
		 0.0556434f * XYZ.x - 0.2040259f * XYZ.y + 1.0572252f * XYZ.z);
}

// Reflectance of a film of FilmIor and Thickness (nm) over a base of reflectance BaseF0, seen
// from a medium of OutsideIor at CosTheta1
float3 ThinFilmFresnel(float OutsideIor, float FilmIor, float CosTheta1, float Thickness, float3 BaseF0)
{
	// the film fades out as it gets thinner than visible wavelengths can resolve
	const float Ior = lerp(OutsideIor, FilmIor, smoothstep(0.0f, 0.03f, Thickness));

	// cosine inside the film (Snell), total internal reflection reflects everything
	const float SinTheta2Sq = (OutsideIor / Ior) * (OutsideIor / Ior) * (1.0f - CosTheta1 * CosTheta1);
	const float CosTheta2Sq = 1.0f - SinTheta2Sq;
	if (CosTheta2Sq < 0.0f)
	{
		return 1.0f.xxx;
	}
	const float CosTheta2 = sqrt(CosTheta2Sq);

	// first interface
	const float R0   = ThinFilmIorToFresnel0(Ior, OutsideIor);
	const float R12  = FresnelSchlick(CosTheta1, R0.xxx).x;
	const float T121 = 1.0f - R12;
	const float Phi12 = Ior < OutsideIor ? PI : 0.0f;
	const float Phi21 = PI - Phi12;

	// second interface
	const float3 BaseIor = ThinFilmFresnel0ToIor(clamp(BaseF0, 0.0f, 0.9999f));
	const float3 R1      = ThinFilmIorToFresnel0(BaseIor, Ior);
	const float3 R23     = FresnelSchlick(CosTheta2, R1);
	const float3 Phi23   = float3(BaseIor.x < Ior ? PI : 0.0f, BaseIor.y < Ior ? PI : 0.0f, BaseIor.z < Ior ? PI : 0.0f);

	// phase shift
	const float  OPD = 2.0f * Ior * Thickness * CosTheta2;
	const float3 Phi = Phi21 + Phi23;

	// compound terms
	const float3 R123 = clamp(R12 * R23, 1e-5f, 0.9999f);
	const float3 r123 = sqrt(R123);
	const float3 Rs   = T121 * T121 * R23 / (1.0f - R123);

	// m = 0, then pairs of diracs for m > 0
	float3 Result = R12 + Rs;
	float3 Cm     = Rs - T121;
	[unroll] for (int m = 1; m <= 2; m++)
	{
		Cm *= r123;
		Result += Cm * 2.0f * ThinFilmSensitivity(m * OPD, m * Phi);
	}

	return max(Result, 0.0f);
}

float3 ThinFilmFresnel(BRDFData Data, float CosTheta)
{
	const float OutsideIor = HasCoat(Data) ? COAT_IOR : 1.0f;
	return ThinFilmFresnel(OutsideIor, Data.ThinFilmIOR, CosTheta, Data.ThinFilmThickness, BRDFF0(Data));
}

// The film's reflectance once per pixel at N.V instead of per light at V.H, as the glTF sample
// viewer does: the film costs the same with any number of lights. Needs N and V; without this
// call (the path tracer) every light evaluates the film exactly.
void PrecomputeThinFilm(inout BRDFData Data)
{
	[branch] if (Data.ThinFilmWeight > 0.0f)
	{
		Data.ThinFilmFresnelNV = ThinFilmFresnel(Data, saturate(dot(Data.N, Data.V)));
	}
}

// Fresnel of the base specular, through the thin film when there is one
float3 BaseSpecularFresnel(BRDFData Data, float CosTheta)
{
	const float3 F0 = BRDFF0(Data);
	float3 F = FresnelSchlick(CosTheta, F0);

	[branch] if (Data.ThinFilmWeight > 0.0f)
	{
		const float3 Film = Data.ThinFilmFresnelNV.x >= 0.0f ? Data.ThinFilmFresnelNV : ThinFilmFresnel(Data, CosTheta);
		F = lerp(F, Film, Data.ThinFilmWeight);
	}

	return F;
}

///////////////////////////////////////////////////////////////////////////////
// Anisotropic GGX (Burley 2012; KHR_materials_anisotropy parameterisation)

// (alpha along T, alpha along B)
float2 AnisotropicAlpha(float Roughness, float Anisotropy)
{
	const float R = ClampGGXRoughness(Roughness);
	const float A = R * R;
	return float2(lerp(A, 1.0f, Anisotropy * Anisotropy), A);
}

float DistributionGGXAnisotropic(float ToH, float BoH, float NoH, float2 Alpha)
{
	const float3 V  = float3(Alpha.y * ToH, Alpha.x * BoH, Alpha.x * Alpha.y * NoH);
	const float  V2 = dot(V, V);
	const float  W2 = Alpha.x * Alpha.y / V2;
	return Alpha.x * Alpha.y * W2 * W2 * ONE_OVER_PI;
}

// Height-correlated Smith visibility, G / (4 N.L N.V)
float VisibilityGGXAnisotropic(float ToV, float BoV, float ToL, float BoL, float NoV, float NoL, float2 Alpha)
{
	const float LambdaV = NoL * length(float3(Alpha.x * ToV, Alpha.y * BoV, NoV));
	const float LambdaL = NoV * length(float3(Alpha.x * ToL, Alpha.y * BoL, NoL));
	return 0.5f / max(LambdaV + LambdaL, 1e-5f);
}

///////////////////////////////////////////////////////////////////////////////
// Glints: the shading pass defines BRDF_GLINTS and binds the noise texture, see Glints.hlsli

#if BRDF_GLINTS
#include "Glints.hlsli"
#endif

// The base specular distribution D(H), through glints where they apply
float BaseSpecularDistribution(BRDFData Data, float3 H, float NoH)
{
	float D;
	float MaxD;
	if (Data.Anisotropy > 0.0f)
	{
		const float2 Alpha = AnisotropicAlpha(Data.Roughness, Data.Anisotropy);
		D    = DistributionGGXAnisotropic(dot(Data.T, H), dot(Data.B, H), NoH, Alpha);
		MaxD = ONE_OVER_PI / (Alpha.x * Alpha.y);
	}
	else
	{
		const float R = ClampGGXRoughness(Data.Roughness);
		D    = DistributionGGX(Data.N, H, R);
		MaxD = ONE_OVER_PI / (R * R * R * R);
	}

#if BRDF_GLINTS
	[branch] if (HasGlints(Data))
	{
		const float3 LocalH = float3(dot(Data.T, H), dot(Data.B, H), NoH);
		const float  Glints = SampleGlints2023NDF(LocalH, D, MaxD, Data.GlintUV, Data.GlintUVDx, Data.GlintUVDy, Data.GlintDensity, Data.GlintRoughness);
		D = lerp(D, Glints, Data.GlintWeight);
	}
#endif

	return D;
}

// The base GGX lobe, D * F * Vis, anisotropic and through the thin film as the surface is
float3 EvaluateBaseSpecularLobe(BRDFData Data, float3 V, float3 L)
{
	const float3 H = normalize(V + L);

	const float NdotV = saturate(dot(Data.N, V));
	const float NdotL = saturate(dot(Data.N, L));
	const float NdotH = saturate(dot(Data.N, H));
	const float VdotH = saturate(dot(V, H));

	if (NdotV <= 0.0 || NdotL <= 0.0)
		return 0.0.xxx;

	float Vis;
	if (Data.Anisotropy > 0.0f)
	{
		const float2 Alpha = AnisotropicAlpha(Data.Roughness, Data.Anisotropy);
		Vis = VisibilityGGXAnisotropic(dot(Data.T, V), dot(Data.B, V), dot(Data.T, L), dot(Data.B, L), NdotV, NdotL, Alpha);
	}
	else
	{
		const float R = ClampGGXRoughness(Data.Roughness);
		Vis = GeometryGGX(R * R, NdotL, NdotV);
	}

	return BaseSpecularDistribution(Data, H, NdotH) * Vis * BaseSpecularFresnel(Data, VdotH);
}

// GGX D * F * Vis for one isotropic lobe
float3 EvaluateGGXLobe(float3 N, float3 V, float3 L, float3 F0, float Roughness)
{
	float3 H = normalize(V + L);

	float NdotV = saturate(dot(N, V));
	float NdotL = saturate(dot(N, L));
	float VdotH = saturate(dot(V, H));

	if (NdotV <= 0.0 || NdotL <= 0.0)
		return 0.0.xxx;

	Roughness = ClampGGXRoughness(Roughness);
	float3 F   = FresnelSchlick(VdotH, F0);
	float  D   = DistributionGGX(N, H, Roughness);
	float  Vis = GeometryGGX(Roughness * Roughness, NdotL, NdotV);

	return D * F * Vis;
}

// Base specular, blended towards its retroreflective (MRM) form on retroreflective surfaces
float3 EvaluateSpecularBRDF(BRDFData Data)
{
	const float3 Specular = EvaluateBaseSpecularLobe(Data, Data.V, Data.L);

	if (Data.Retroreflectivity <= 0.0f)
		return Specular;

	const float3 Retro = EvaluateBaseSpecularLobe(Data, RetroreflectedView(Data.N, Data.V), Data.L);
	return lerp(Specular, Retro, Data.Retroreflectivity);
}

// Fraction of light the coat reflects at the given cosine: what it takes away from the base
float CoatFresnel(BRDFData Data, float CosTheta)
{
	if (!HasCoat(Data))
		return 0.0f;

	return FresnelSchlick(CosTheta, COAT_F0.xxx).x * Data.CoatWeight;
}

// What reaches the base through the coat, seen at CosTheta: the coat's Fresnel and its colour
float3 CoatTransmittance(BRDFData Data, float CosTheta)
{
	return (1.0f - CoatFresnel(Data, CosTheta)) * CoatTint(Data);
}

// Thin diffuse transmission (KHR_materials_diffuse_transmission): Lambertian, from behind
float3 EvaluateTransmissionBTDF(BRDFData Data)
{
	return Data.TransmissionColour * (Data.Transmission * (1.0f - Data.Metallic) * ONE_OVER_PI);
}

float3 EvaluateBRDF(BRDFData Data)
{
	float3 H = normalize(Data.V + Data.L);
	float NdotV = saturate(dot(Data.N, Data.V));
	float NdotL = saturate(dot(Data.N, Data.L));
	float VdotH = saturate(dot(Data.V, H));

	if (NdotV <= 0.0 || NdotL <= 0.0)
		return 0.0.xxx;

	float3 F = BaseSpecularFresnel(Data, VdotH);
	float3 DiffuseFactor = (1.0.xxx - F) * ((1.0 - Data.Metallic) * (1.0 - Data.Transmission));

	float3 Result = DiffuseFactor * EvaluateDiffuseBRDF(Data) + EvaluateSpecularBRDF(Data);

	// Coat: the layer reflects Fc and passes the rest, tinted, to the base (Filament's approximation)
	if (HasCoat(Data))
	{
		const float3 Coat = EvaluateGGXLobe(Data.CoatN, Data.V, Data.L, COAT_F0.xxx, Data.CoatRoughness) * Data.CoatWeight;
		Result = Result * CoatTransmittance(Data, VdotH) + Coat;
	}

	return Result;
}

// BRDF * |N.L|: lights behind the surface reach it only through thin transmission
float3 EvaluateBRDFCos(BRDFData Data)
{
	const float NdotL = dot(Data.N, Data.L);
	if (NdotL < 0.0f)
	{
		if (Data.Transmission <= 0.0f || dot(Data.N, Data.V) <= 0.0f)
			return 0.0.xxx;

		return EvaluateTransmissionBTDF(Data) * CoatTransmittance(Data, saturate(dot(Data.N, Data.V))) * -NdotL;
	}

	return EvaluateBRDF(Data) * NdotL;
}

float DiffusePDF(BRDFData Data, float3 L)
{
	return DiffuseBRDFPDF(Data, L);
}

// https://github.com/boksajak/brdf/blob/master/brdf.h#L758
// Samples a microfacet normal for the GGX distribution using VNDF method.
// Source: "Sampling the GGX Distribution of Visible Normals" by Heitz
// Source: "Sampling Visible GGX Normals with Spherical Caps" by Dupuy & Benyoub
// Random variables 'u' must be in <0;1) interval
// PDF is 'G1(NdotV) * D'
// Vlocal is a View direction transformed into local space
float3 VDNF_GGX(float3 Vlocal, float alpha, float2 u)
{
	// Source: "Sampling the GGX Distribution of Visible Normals" by Heitz
	// See also https://hal.inria.fr/hal-00996995v1/document and http://jcgt.org/published/0007/04/01/

	// Section 3.2: transforming the view direction to the hemisphere configuration
	float3 Vh = normalize(float3(alpha * Vlocal.x, alpha * Vlocal.y, Vlocal.z));

	// Section 4.1: orthonormal basis (with special case if cross product is zero)
	float lensq = Vh.x * Vh.x + Vh.y * Vh.y;
	float3 T1 = lensq > 0.0f ? (float3(-Vh.y, Vh.x, 0.0f) / sqrt(lensq)) : float3(1.0f, 0.0f, 0.0f);
	float3 T2 = cross(Vh, T1);

	// Section 4.2: parameterization of the projected area
	float r = sqrt(u.x);
	float phi = TWO_PI * u.y;
	float t1 = r * cos(phi);
	float t2 = r * sin(phi);
	float s = 0.5f * (1.0f + Vh.z);
	t2 = lerp(sqrt(1.0f - t1 * t1), t2, s);

	// Section 4.3: reprojection onto hemisphere
	float3 Nh = t1 * T1 + t2 * T2 + sqrt(max(0.0f, 1.0f - t1 * t1 - t2 * t2)) * Vh;

	// Section 3.4: transforming the normal back to the ellipsoid configuration
	return normalize(float3(alpha * Nh.x, alpha * Nh.y, max(0.0f, Nh.z)));
}

// https://github.com/boksajak/brdf/blob/master/brdf.h#L807
// PDF of sampling a reflection vector L using 'VDNF_GGX'.
// Note that PDF of sampling given microfacet normal is (G1 * D) when vectors are in local space (in the hemisphere around shading normal). 
// Remaining terms (1.0f / (4.0f * NdotV)) are specific for reflection case, and come from multiplying PDF by jacobian of reflection operator
// float VDNF_GGX_PDF(float alpha, float alphaSquared, float NdotH, float NdotV, float LdotH)
float VDNF_GGX_PDF(float alpha, float3 V, float3 N, float3 H, float3 L)
{
	float NdotH = max(0.00001f, dot(N, H));
	float NdotV = max(0.00001f, dot(N, V));
	float NdotL = max(0.00001f, dot(N, L));
	float a2    = max(0.00001f, alpha * alpha);

	return DistributionGGX(N, H, alpha) * GeometryGGX(alpha, NdotL, NdotV);
	// return DistributionGGX(N, H, alpha) * GeometryGGX(alpha, NdotL, NdotV) / (4 * NdotV);
	// return (GGX_D(max(0.00001f, alphaSquared), NdotH) * Smith_G1_GGX(alpha, NdotV, alphaSquared, NdotV * NdotV)) / (4.0f * NdotV);
}

float3 ComputeLocalDirectionGGX(float a, float2 xi)
{
	a = max(0.0001, a);
	const float phi = 2.0 * PI * xi.x;

	// Only near the specular direction according to the roughness for importance sampling
	const float cosTheta = sqrt((1.0 - xi.y) / (1.0 + (a * a - 1.0) * xi.y));
	const float sinTheta = sqrt(1.0 - cosTheta * cosTheta);

	return float3(cos(phi) * sinTheta, sin(phi) * sinTheta, cosTheta);
}

#define USE_VNDF_GGX 0

BRDFSample SampleBRDF_GGX(BRDFData Data, float2 Xi)
{
	float3x3 LocalTransform = ComputeTangentsFromVector(Data.N);
	float Roughness = ClampGGXRoughness(Data.Roughness);

	float3 Hlocal; // microfacet normal (H) in local space
    float3 Vlocal = mul(LocalTransform, Data.V); // world to local

	//Data.Roughness = max(Data.Roughness, 0.001);
	
	if (Data.Roughness <= 0.01)
	{
		Hlocal = float3(0, 0, 1);
	}
	else
	{
#if USE_VNDF_GGX
		Hlocal = VDNF_GGX(Vlocal, Roughness, Xi);
#else
		Hlocal = ComputeLocalDirectionGGX(Roughness * Roughness, Xi);
#endif
	}

	// reflect incident ray from the microfacet
	float3 Llocal = reflect(-Vlocal, Hlocal);

#if USE_VNDF_GGX
	// PDF is 'G1(NdotV) * D'
	float3 Nlocal = Data.N * LocalTransform;
	float Pdf = VDNF_GGX_PDF(Roughness, Vlocal, Nlocal, Hlocal, Llocal);
	// float Pdf = DistributionGGX(Nlocal, Hlocal, Data.Roughness);
#else
	// Pdf = D * NoH / (4 * VoH);
    float3 Nlocal = mul(LocalTransform, Data.N);
	float NdotH   = max(0.01, dot(Nlocal, Hlocal));
	float VdotH   = max(0.01, dot(Vlocal, Hlocal));
	float Pdf     = DistributionGGX(Nlocal, Hlocal, Roughness) * NdotH / (4 * VdotH);
#endif

	BRDFSample Sample;
    Sample.Dir = mul(Llocal, LocalTransform); // local to world
	Sample.Pdf = Pdf;
	// Sample.Dir = Hlocal;
	return Sample;
}

// Calculates (SpecularBRDF * NdotL) / PDF without evaluating D (Distribution).
// This cancels out the unstable terms at low roughness.
// Formula derived from: (D * F * Vis * NdotL) / (D * NdotH / (4 * VdotH))
float3 EvaluateReflectionBRDF(BRDFData Data)
{
    float3 H = normalize(Data.V + Data.L);
    float3 N = Data.N;
    float3 V = Data.V;
    float3 L = Data.L;
    float Roughness = ClampGGXRoughness(Data.Roughness);

    float NdotL = saturate(dot(N, L));
    float NdotV = saturate(dot(N, V));
    float NdotH = saturate(dot(N, H));
    float VdotH = saturate(dot(V, H));

	// FRESNEL
    float3 F0 = float3(0.04, 0.04, 0.04);
    F0 = lerp(F0, Data.Albedo, Data.Metallic);
    float3 F = FresnelSchlick(VdotH, F0);

	// GEOMETRY (VISIBILITY)
	// GeometryGGX function actually calculates the Visibility term (G / (4 * NdotL * NdotV))
    float Vis = GeometryGGX(Roughness * Roughness, NdotL, NdotV);

	// COMBINE
	// The D term cancels out
	// We are left with: F * Vis * NdotL * (4 * VdotH / NdotH)
	
	// Safety to prevent division by zero
    if (NdotH <= 0.0001)
        return float3(0, 0, 0);

    return F * Vis * NdotL * (4.0 * VdotH / NdotH);
}

// Anisotropic GGX visible normals (Heitz 2018, Sampling the GGX Distribution of Visible Normals),
// in the local frame (T, B, N)
float3 SampleGGXVNDFAnisotropic(float3 Ve, float2 Alpha, float2 U)
{
	const float3 Vh    = normalize(float3(Alpha.x * Ve.x, Alpha.y * Ve.y, Ve.z));
	const float  LenSq = Vh.x * Vh.x + Vh.y * Vh.y;
	const float3 T1    = LenSq > 0.0f ? float3(-Vh.y, Vh.x, 0.0f) * rsqrt(LenSq) : float3(1.0f, 0.0f, 0.0f);
	const float3 T2    = cross(Vh, T1);

	const float R   = sqrt(U.x);
	const float Phi = TWO_PI * U.y;
	const float P1  = R * cos(Phi);
	const float S   = 0.5f * (1.0f + Vh.z);
	const float P2  = lerp(sqrt(max(0.0f, 1.0f - P1 * P1)), R * sin(Phi), S);

	const float3 Nh = P1 * T1 + P2 * T2 + sqrt(max(0.0f, 1.0f - P1 * P1 - P2 * P2)) * Vh;
	return normalize(float3(Alpha.x * Nh.x, Alpha.y * Nh.y, max(0.0f, Nh.z)));
}

// pdf of a reflected direction: G1(V) D(H) / (4 N.V)
float AnisotropicGGXPdf(BRDFData Data, float3 V, float3 L)
{
	const float3 H     = normalize(V + L);
	const float  NoV   = max(dot(Data.N, V), 1e-5f);
	const float2 Alpha = AnisotropicAlpha(Data.Roughness, Data.Anisotropy);
	const float  D     = DistributionGGXAnisotropic(dot(Data.T, H), dot(Data.B, H), max(dot(Data.N, H), 0.0f), Alpha);
	const float  Root  = length(float3(Alpha.x * dot(Data.T, V), Alpha.y * dot(Data.B, V), NoV));
	return D / (2.0f * (NoV + Root));
}

// Samples the base specular lobe of Data (V as given), anisotropic or not
BRDFSample SampleBaseSpecular(BRDFData Data, float2 Xi)
{
	if (Data.Anisotropy <= 0.0f)
	{
		return SampleBRDF_GGX(Data, Xi);
	}

	const float3 Ve = float3(dot(Data.V, Data.T), dot(Data.V, Data.B), dot(Data.V, Data.N));
	const float3 Hl = SampleGGXVNDFAnisotropic(Ve, AnisotropicAlpha(Data.Roughness, Data.Anisotropy), Xi);
	const float3 H  = Hl.x * Data.T + Hl.y * Data.B + Hl.z * Data.N;

	BRDFSample Sample;
	Sample.Dir = reflect(-Data.V, H);
	Sample.Pdf = AnisotropicGGXPdf(Data, Data.V, Sample.Dir);
	return Sample;
}

// Cosine-weighted about -N: thin diffuse transmission
BRDFSample SampleTransmission(BRDFData Data, float2 Xi)
{
	float Pdf;
	BRDFSample Sample;
	Sample.Dir = Random::RandomDirectionHemisphereCosine(Xi, -Data.N, Pdf);
	Sample.Pdf = Pdf;
	return Sample;
}

float TransmissionPdf(BRDFData Data, float3 L)
{
	return saturate(-dot(Data.N, L)) * ONE_OVER_PI;
}


float BRDFCalcPDF(BRDFData Data);

// pdf of the base specular lobe for Data.L
float BaseSpecularPdf(BRDFData Data)
{
	if (Data.Anisotropy > 0.0f)
	{
		return AnisotropicGGXPdf(Data, Data.V, Data.L);
	}
	return BRDFCalcPDF(Data);
}

float BRDFCalcPDF(BRDFData Data)
{
	float3 N = Data.N;
	float3 V = Data.V;
	float3 L = Data.L;
	float3 H = normalize(V + L);
	float Roughness = ClampGGXRoughness(Data.Roughness);

	float NdotH = max(dot(N, H), 0.0);
	float VdotH = max(dot(V, H), 0.0001);

	float D = DistributionGGX(N, H, Roughness);

	return D * NdotH / (4.0 * VdotH);
}
