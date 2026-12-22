#include "Core/CVar.h"
#include "Graphics/ShaderCache.h"
#include "Profiling/Profiling.h"
#include "RenderPasses.h"

#include <Lib/BendSSS/bend_sss_cpu.h>

// Screen space contact shadows. A light opts in with ELightFlags::ContactShadow, and keeps it only
// without ray traced shadows (those trace the real geometry already):
//  - one directional light (the sun) gets Bend Studio's screen space shadows: a pass of up to 8
//    dispatches into an R8 mask that the shading pass multiplies its shadow by, see
//    ContactShadowsSun.hlsl;
//  - local lights march the depth buffer inline in the shading pass, only in its "heavy lights"
//    versions (tiles with them are classified there, see ShadingClassify.hlsl).

namespace Columbus
{
	ConsoleVariable<bool>  CVar_ContactShadows("r.ContactShadows", "Screen space contact shadows of the lights that enable them", true);
	ConsoleVariable<bool>  CVar_ContactShadowsForce("r.ContactShadows.Force",
		"Debug: contact shadows on every light, whatever its setting (still not with ray traced shadows)", false);
	ConsoleVariable<float> CVar_ContactShadowsSunThickness("r.ContactShadows.Sun.SurfaceThickness",
		"Assumed thickness of a depth pixel, as a fraction of its distance to the far plane in device depth (Bend SurfaceThickness)", 0.005f);
	ConsoleVariable<float> CVar_ContactShadowsSunBilinearThreshold("r.ContactShadows.Sun.BilinearThreshold",
		"Depth difference, relative like the thickness, past which two depth pixels are an edge and not interpolated", 0.02f);
	ConsoleVariable<float> CVar_ContactShadowsSunContrast("r.ContactShadows.Sun.Contrast", "Contrast of the shadow edge, >= 1", 4.0f);

	DECLARE_GPU_PROFILING_COUNTER(GpuCounterContactShadowsSun);
	IMPLEMENT_GPU_PROFILING_COUNTER("Contact Shadows Sun", "RenderGraphGPU", GpuCounterContactShadowsSun);

	void ResolveContactShadowLights(std::vector<GPULightCompact>& Lights)
	{
		const bool Enabled = CVar_ContactShadows.GetValue();
		const bool Force   = CVar_ContactShadowsForce.GetValue();

		for (GPULightCompact& Light : Lights)
		{
			if (Force)
			{
				Light.Flags = Light.Flags | ELightFlags::ContactShadow;
			}

			const bool RayTraced = (Light.Flags & ELightFlags::Shadow) != 0 && (Light.Flags & ELightFlags::RayTracedShadow) != 0;
			if (!Enabled || RayTraced || Light.ContactShadowLength <= 0.0f)
			{
				Light.Flags = ELightFlags(u32(Light.Flags) & ~u32(ELightFlags::ContactShadow));
			}
		}

		// One directional light keeps them: the brightest, so fill lights don't take the sun's pass
		GPULightCompact* Sun = nullptr;
		for (GPULightCompact& Light : Lights)
		{
			if (Light.Type == LightType::Directional && (Light.Flags & ELightFlags::ContactShadow) != 0)
			{
				const auto Intensity = [](const GPULightCompact& L) { return L.Color.X + L.Color.Y + L.Color.Z; };
				if (Sun == nullptr || Intensity(Light) > Intensity(*Sun))
				{
					Sun = &Light;
				}
			}
		}
		for (GPULightCompact& Light : Lights)
		{
			if (Light.Type == LightType::Directional && &Light != Sun)
			{
				Light.Flags = ELightFlags(u32(Light.Flags) & ~u32(ELightFlags::ContactShadow));
			}
		}
	}

	struct ContactShadowsSunParameters
	{
		Vector4  LightCoordinate;
		iVector2 WaveOffset;
		float    SurfaceThickness;
		float    BilinearThreshold;
		Vector4  LightDirection; // xyz toward the light, w length in world units
		float    ShadowContrast;
	};

	struct ContactShadowsSunShader
	{
		static constexpr const char* Path = "./PrecompiledShaders/ContactShadows/ContactShadowsSun.csd";

		struct Permutation {};
		static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder) {}

		struct Parameters
		{
			ShaderGPUScene       Scene;
			ShaderSampledTexture Depth { TextureBindingFlags::AspectDepth };
			ShaderStorageTexture Output;
			ShaderPushConstants<ContactShadowsSunParameters> Constants { {}, ShaderType::Compute };
		};

		static void Bind(ShaderBinder& Binder, const Parameters& Params)
		{
			Binder.Bind(Params.Scene);
			Binder.Bind(Params.Depth, 2, 0);
			Binder.Bind(Params.Output, 2, 1);
			Binder.Bind(Params.Constants);
		}
	};

	RenderGraphTextureRef RenderContactShadowsSun(RenderGraph& Graph, const RenderView& View, const SceneTextures& Textures, const DeferredRenderContext& DeferredContext)
	{
		RENDER_GRAPH_SCOPED_COLOUR(Graph, Shadows);
		const GPULightCompact* Sun = nullptr;
		for (const GPULightCompact& Light : DeferredContext.Shadows.Frame.Lights)
		{
			if (Light.Type == LightType::Directional && (Light.Flags & ELightFlags::ContactShadow) != 0)
			{
				Sun = &Light;
				break;
			}
		}

		if (Sun == nullptr)
		{
			return -1;
		}

		const Vector4 LightProjection = View.CameraCur.GetViewProjection() * Vector4(Sun->Direction.XYZ(), 0.0f);

		float LightProjectionArray[4] = { LightProjection.X, LightProjection.Y, LightProjection.Z, LightProjection.W };
		int   ViewportSize[2]         = { View.RenderSize.X, View.RenderSize.Y };
		int   MinBounds[2]            = { 0, 0 };
		int   MaxBounds[2]            = { View.RenderSize.X, View.RenderSize.Y };
		const Bend::DispatchList Dispatches = Bend::BuildDispatchList(LightProjectionArray, ViewportSize, MinBounds, MaxBounds);

		TextureDesc2 Desc{
			.Usage  = TextureUsage::StorageSampled,
			.Width  = (u32)View.RenderSize.X,
			.Height = (u32)View.RenderSize.Y,
			.Format = TextureFormat::R8,
		};
		const RenderGraphTextureRef Mask = Graph.CreateTexture(Desc, "ContactShadowsSun");

		ContactShadowsSunShader::Parameters Params;
		Params.Depth  = Textures.GBufferDS;
		Params.Output = Mask;
		Params.Constants.Value = {
			.LightCoordinate   = Vector4(Dispatches.LightCoordinate_Shader[0], Dispatches.LightCoordinate_Shader[1], Dispatches.LightCoordinate_Shader[2], Dispatches.LightCoordinate_Shader[3]),
			.SurfaceThickness  = std::max(CVar_ContactShadowsSunThickness.GetValue(), 1e-5f),
			.BilinearThreshold = std::max(CVar_ContactShadowsSunBilinearThreshold.GetValue(), 0.0f),
			.LightDirection    = Vector4(Sun->Direction.XYZ(), Sun->ContactShadowLength),
			.ShadowContrast    = std::max(CVar_ContactShadowsSunContrast.GetValue(), 1.0f),
		};

		RenderPassParameters Parameters;
		RenderPassDependencies Dependencies(Graph.Allocator);
		Dependencies.Bind<ContactShadowsSunShader>(Params);

		Graph.AddPass("ContactShadowsSun", RenderGraphPassType::Compute, Parameters, Dependencies, [Params, Dispatches](RenderGraphContext& Context) mutable
		{
			RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterContactShadowsSun, Context);

			ComputePipeline* Pipeline = GetComputePipeline<ContactShadowsSunShader>(Context, {});
			Context.CommandBuffer->BindComputePipeline(Pipeline);

			// the dispatches write different pixels, and differ only by their wave offset
			for (int i = 0; i < Dispatches.DispatchCount; i++)
			{
				const Bend::DispatchData& Dispatch = Dispatches.Dispatch[i];
				Params.Constants.Value.WaveOffset = iVector2(Dispatch.WaveOffset_Shader[0], Dispatch.WaveOffset_Shader[1]);

				if (i == 0)
				{
					Context.BindComputeParameters<ContactShadowsSunShader>(Pipeline, Params);
				}
				else
				{
					Context.CommandBuffer->PushConstantsCompute(Pipeline, ShaderType::Compute, 0, sizeof(Params.Constants.Value), &Params.Constants.Value);
				}
				Context.CommandBuffer->Dispatch((u32)Dispatch.WaveCount[0], (u32)Dispatch.WaveCount[1], (u32)Dispatch.WaveCount[2]);
			}
		});

		return Mask;
	}
}
