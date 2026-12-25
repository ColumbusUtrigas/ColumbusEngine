#include "Core/Core.h"
#include "Core/CVar.h"
#include "Graphics/Core/Texture.h"
#include "Graphics/ShaderCache.h"
#include "Math/Frustum.h"
#include "RenderPasses.h"
#include "Profiling/Profiling.h"

// Volumetric fog. One grid of cells in front of the camera, over the screen and out to HVolumetricFogSettings::MaxDistance,
// each slice thicker than the one before: centimetres near the camera, a hundred metres kilometres away. A frame:
//   1. depth     the farthest thing in each column: cells behind it are skipped
//   2. blocks    which fog volumes and lights reach each block of cells
//   3. density   the level's fog, its wisps, and the volumes (AFogVolume). Never blended, so what moves doesn't smear
//   4. light     a shadow ray to each light that reaches a cell. Blended over frames
//   5. sky       light from all around: the sky's average, by how much of it the level and volumes say is seen. Or, with
//                r.Fog.SkyRays, traced on a coarser grid: a ray in one direction a frame. Blended
//   6. sum       from the camera to each cell
//   7. apply     one read for a pixel; glass and particles read it too (FogOver in Fog.hlsli)
//   8. glow      the scene behind fog gets blurred, from the refraction pyramid (Transparency.cpp)
// The air is a small table of its own, of the sky's model, for what is far: haze. Rays find what mountains shade of it.

namespace Columbus
{
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterFogTotal);
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterFogDepth);
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterFogCells);
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterFogDensity);
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterFogLight);
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterFogSky);
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterFogSum);
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterFogAir);
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterFogApply);
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterFogGlow);

	IMPLEMENT_GPU_PROFILING_COUNTER("Fog Total",     "RenderGraphGPU", GpuCounterFogTotal); // of all below
	IMPLEMENT_GPU_PROFILING_COUNTER("Fog Depth",     "RenderGraphGPU", GpuCounterFogDepth);
	IMPLEMENT_GPU_PROFILING_COUNTER("Fog Cells",     "RenderGraphGPU", GpuCounterFogCells);
	IMPLEMENT_GPU_PROFILING_COUNTER("Fog Density",   "RenderGraphGPU", GpuCounterFogDensity);
	IMPLEMENT_GPU_PROFILING_COUNTER("Fog Light",     "RenderGraphGPU", GpuCounterFogLight);
	IMPLEMENT_GPU_PROFILING_COUNTER("Fog Sky Light", "RenderGraphGPU", GpuCounterFogSky);
	IMPLEMENT_GPU_PROFILING_COUNTER("Fog Sum",       "RenderGraphGPU", GpuCounterFogSum);
	IMPLEMENT_GPU_PROFILING_COUNTER("Fog Air",       "RenderGraphGPU", GpuCounterFogAir);
	IMPLEMENT_GPU_PROFILING_COUNTER("Fog Apply",     "RenderGraphGPU", GpuCounterFogApply);
	IMPLEMENT_GPU_PROFILING_COUNTER("Fog Glow",      "RenderGraphGPU", GpuCounterFogGlow);

	ConsoleVariable<int>   CVar_FogCellPixels("r.Fog.CellPixels", "Pixels along the side of a cell of the fog's grid, 6 to 64. 8 for thin shafts of light, at four times the cost", 16);
	ConsoleVariable<int>   CVar_FogSlices("r.Fog.Slices", "Slices of the fog's grid from the camera to its end, 16 to 256", 96);
	ConsoleVariable<int>   CVar_FogMaxLights("r.Fog.MaxLights", "Lights that light the fog, 0 to 128: the nearest", 64);
	ConsoleVariable<int>   CVar_FogHistory("r.Fog.History", "Over how many frames light in the fog is blended, 1 for none", 16);
	ConsoleVariable<int>   CVar_FogSkyHistory("r.Fog.SkyHistory", "The same of the light from all around", 40);
	ConsoleVariable<int>   CVar_FogSunSteps("r.Fog.SunSteps", "Steps through fog volumes towards the sun, 0 to 16: their wisps shade each other. 0: the sun fades by the shape of the volume alone", 4);
	ConsoleVariable<bool>  CVar_FogSmooth("r.Fog.Smooth", "Fog is read smoothly over the screen, in four samples instead of one", true);
	ConsoleVariable<bool>  CVar_FogSkyRays("r.Fog.SkyRays", "Rays find how much of the sky and of lit surfaces the fog sees: right in forests and rooms, but dearer and noisier. Off: the fog's and its volumes' SkyLight say it", false);
	ConsoleVariable<bool>  CVar_FogGlow("r.Fog.Glow", "What is behind fog is blurred, by how thick it is", true);
	ConsoleVariable<bool>  CVar_FogAir("r.Fog.Air", "The air of the sky's model in front of far things", true);

	static constexpr int FogBlockSize = 8; // FOG_BLOCK
	static constexpr int FogSkyScale  = 2; // FOG_SKY_SCALE
	static const     iVector3 FogAirSize(64, 36, 24); // FOG_AIR_SLICES

	enum EFogPass
	{
		FogPassDepth,
		FogPassWiden,
		FogPassBlocks,
		FogPassDensity,
		FogPassIntegrate,
		FogPassAir,
	};

	////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
	// Shaders

	// All passes of FogGrid.hlsl: each binds what it has, numbered in order
	struct FogGridShader
	{
		static constexpr const char* Path = "./PrecompiledShaders/VolumetricFog/FogGrid.csd";

		struct Permutation
		{
			int Pass = 0;
		};

		static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder)
		{
			Builder.Axis("FOG_PASS", &Permutation::Pass);
		}

		struct Parameters
		{
			int                  Pass = 0;
			ShaderGPUScene       Scene;
			ShaderReadBuffer     Volumes;
			ShaderReadBuffer     Lights;
			ShaderReadBuffer     Blocks;
			ShaderWriteBuffer    OutputBlocks;
			ShaderSampledTexture Depth { TextureBindingFlags::AspectDepth };
			ShaderSampledTexture Farthest;
			ShaderSampledTexture Noise;
			ShaderSampledTexture Density;
			ShaderSampledTexture Light;
			ShaderSampledTexture Sky;
			ShaderSampledTexture Ambient;
			ShaderSampledTexture SunVisible;
			ShaderStorageTexture OutputAmbient;
			ShaderStorageTexture Output;
			ShaderStaticSampler  Point  { SamplerDesc::Create<TextureFilter2::Nearest, TextureAddressMode::ClampToEdge>() };
			ShaderStaticSampler  Linear { SamplerDesc::Create<TextureFilter2::Linear, TextureAddressMode::ClampToEdge>() };
			ShaderStaticSampler  Repeat { SamplerDesc::Create<TextureFilter2::Linear, TextureAddressMode::Repeat>() };
		};

		static void Bind(ShaderBinder& Binder, const Parameters& Params)
		{
			Binder.Bind(Params.Scene);
			switch (Params.Pass)
			{
			case FogPassDepth:
				Binder.Bind(Params.Depth, 2, 0);
				Binder.Bind(Params.Point, 2, 1);
				Binder.Bind(Params.Output, 2, 2);
				break;
			case FogPassWiden:
				Binder.Bind(Params.Farthest, 2, 0);
				Binder.Bind(Params.Output, 2, 1);
				break;
			case FogPassBlocks:
				Binder.Bind(Params.Volumes, 2, 0);
				Binder.Bind(Params.Lights, 2, 1);
				Binder.Bind(Params.OutputBlocks, 2, 2);
				break;
			case FogPassDensity:
				Binder.Bind(Params.Volumes, 2, 0);
				Binder.Bind(Params.Blocks, 2, 1);
				Binder.Bind(Params.Farthest, 2, 2);
				Binder.Bind(Params.Noise, 2, 3);
				Binder.Bind(Params.Repeat, 2, 4);
				Binder.Bind(Params.Output, 2, 5);
				Binder.Bind(Params.OutputAmbient, 2, 6);
				break;
			case FogPassIntegrate:
				Binder.Bind(Params.Density, 2, 0);
				Binder.Bind(Params.Light, 2, 1);
				Binder.Bind(Params.Sky, 2, 2);
				Binder.Bind(Params.Linear, 2, 3);
				Binder.Bind(Params.Output, 2, 4);
				Binder.Bind(Params.Ambient, 2, 5);
				break;
			case FogPassAir:
				Binder.Bind(Params.Output, 2, 0);
				Binder.Bind(Params.SunVisible, 2, 1);
				break;
			}
		}
	};

	struct FogLightParameters
	{
		u32   FrameIndex         = 0;
		float HistoryWeight      = 0;
		float PreviousSliceStart = 1;
		float PreviousSliceScale = 1;
	};

	struct FogLightShader
	{
		static constexpr const char* Path = "./PrecompiledShaders/VolumetricFog/FogLight.csd";

		struct Permutation
		{
		};

		static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder)
		{
		}

		struct PipelinePermutation
		{
		};

		static RayTracingPipelineDesc BuildPipelineDesc(const PipelinePermutation& Permutation)
		{
			RayTracingPipelineDesc Desc {};
			Desc.Name = "FogLight";
			Desc.MaxRecursionDepth = 1;
			return Desc;
		}

		struct Parameters
		{
			ShaderGPUScene Scene;
			ShaderAccelerationStructure AccelerationStructure;
			ShaderReadBuffer     Volumes;
			ShaderReadBuffer     Lights;
			ShaderReadBuffer     Blocks;
			ShaderSampledTexture Farthest;
			ShaderSampledTexture Density;
			ShaderSampledTexture History;
			ShaderSampledTexture Noise;
			ShaderStaticSampler  Linear { SamplerDesc::Create<TextureFilter2::Linear, TextureAddressMode::ClampToEdge>() };
			ShaderStaticSampler  Repeat { SamplerDesc::Create<TextureFilter2::Linear, TextureAddressMode::Repeat>() };
			ShaderStorageTexture Output;
			ShaderPushConstants<FogLightParameters> Constants { {}, ShaderType::Raygen };
		};

		static void Bind(ShaderBinder& Binder, const Parameters& Params)
		{
			Binder.Bind(Params.Scene);
			Binder.Bind(Params.Noise, 2, 9);
			Binder.Bind(Params.Repeat, 2, 10);
			Binder.Bind(Params.AccelerationStructure, 2, 0);
			Binder.Bind(Params.Volumes, 2, 1);
			Binder.Bind(Params.Lights, 2, 2);
			Binder.Bind(Params.Blocks, 2, 3);
			Binder.Bind(Params.Farthest, 2, 4);
			Binder.Bind(Params.Density, 2, 5);
			Binder.Bind(Params.History, 2, 6);
			Binder.Bind(Params.Linear, 2, 7);
			Binder.Bind(Params.Output, 2, 8);
			Binder.Bind(Params.Constants);
		}
	};

	struct FogSkyShader
	{
		static constexpr const char* Path = "./PrecompiledShaders/VolumetricFog/FogSky.csd";

		struct Permutation
		{
			int Cache = 0;
		};

		static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder)
		{
			Builder.Axis("USE_SHARC", &Permutation::Cache);
		}

		struct PipelinePermutation
		{
		};

		static RayTracingPipelineDesc BuildPipelineDesc(const PipelinePermutation& Permutation)
		{
			RayTracingPipelineDesc Desc {};
			Desc.Name = "FogSky";
			Desc.MaxRecursionDepth = 1;
			return Desc;
		}

		struct Parameters
		{
			ShaderGPUScene Scene;
			RadianceCache::QueryParameters Cache;
			ShaderAccelerationStructure AccelerationStructure;
			ShaderSampledTexture Farthest;
			ShaderSampledTexture History;
			ShaderStaticSampler  Linear { SamplerDesc::Create<TextureFilter2::Linear, TextureAddressMode::ClampToEdge>() };
			ShaderStorageTexture Output;
			ShaderPushConstants<FogLightParameters> Constants { {}, ShaderType::Raygen };
		};

		static void Bind(ShaderBinder& Binder, const Parameters& Params)
		{
			Binder.Bind(Params.Scene);
			Params.Cache.Bind(Binder);
			Binder.Bind(Params.AccelerationStructure, 2, 0);
			Binder.Bind(Params.Farthest, 2, 1);
			Binder.Bind(Params.History, 2, 2);
			Binder.Bind(Params.Linear, 2, 3);
			Binder.Bind(Params.Output, 2, 4);
			Binder.Bind(Params.Constants);
		}
	};

	struct FogAirSunShader
	{
		static constexpr const char* Path = "./PrecompiledShaders/VolumetricFog/FogAirSun.csd";

		struct Permutation
		{
		};

		static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder)
		{
		}

		struct PipelinePermutation
		{
		};

		static RayTracingPipelineDesc BuildPipelineDesc(const PipelinePermutation& Permutation)
		{
			RayTracingPipelineDesc Desc {};
			Desc.Name = "FogAirSun";
			Desc.MaxRecursionDepth = 1;
			return Desc;
		}

		struct Parameters
		{
			ShaderGPUScene Scene;
			ShaderAccelerationStructure AccelerationStructure;
			ShaderSampledTexture Farthest;
			ShaderSampledTexture History;
			ShaderStaticSampler  Linear { SamplerDesc::Create<TextureFilter2::Linear, TextureAddressMode::ClampToEdge>() };
			ShaderStorageTexture Output;
			ShaderPushConstants<FogLightParameters> Constants { {}, ShaderType::Raygen };
		};

		static void Bind(ShaderBinder& Binder, const Parameters& Params)
		{
			Binder.Bind(Params.Scene);
			Binder.Bind(Params.AccelerationStructure, 2, 0);
			Binder.Bind(Params.Farthest, 2, 1);
			Binder.Bind(Params.History, 2, 2);
			Binder.Bind(Params.Linear, 2, 3);
			Binder.Bind(Params.Output, 2, 4);
			Binder.Bind(Params.Constants);
		}
	};

	struct FogApplyShader
	{
		static constexpr const char* Path = "./PrecompiledShaders/VolumetricFog/FogApply.csd";

		struct Permutation
		{
			int Glow = 0;
		};

		static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder)
		{
			Builder.Axis("GLOW", &Permutation::Glow);
		}

		struct PipelinePermutation
		{
			int Glow = 0;
		};

		static GraphicsPipelineDesc BuildPipelineDesc(const PipelinePermutation& Permutation)
		{
			RenderTargetBlendDesc Blending;
			Blending.BlendEnable = true;
			Blending.SrcBlend    = Permutation.Glow ? Blend::SrcAlpha : Blend::One;
			Blending.DestBlend   = Permutation.Glow ? Blend::InvSrcAlpha : Blend::SrcAlpha;

			GraphicsPipelineDesc Desc;
			Desc.Name = Permutation.Glow ? "FogGlow" : "FogApply";
			Desc.rasterizerState.Cull = CullMode::No;
			Desc.blendState.RenderTargets = { Blending };
			Desc.depthStencilState.DepthEnable = false;
			Desc.depthStencilState.DepthWriteMask = false;
			return Desc;
		}

		struct Parameters
		{
			int                  Glow = 0;
			ShaderGPUScene       Scene;
			ShaderSampledTexture Depth { TextureBindingFlags::AspectDepth };
			ShaderSampledTexture Fogged;
			ShaderSampledTexture Air;
			ShaderSampledTexture Blurred;
			ShaderStaticSampler  Linear { SamplerDesc::Create<TextureFilter2::Linear, TextureAddressMode::ClampToEdge>() };
		};

		static void Bind(ShaderBinder& Binder, const Parameters& Params)
		{
			Binder.Bind(Params.Scene);
			if (Params.Glow)
			{
				Binder.Bind(Params.Blurred, 2, 0);
				Binder.Bind(Params.Linear, 2, 1);
				return;
			}
			Binder.Bind(Params.Depth, 2, 0);
			Binder.Bind(Params.Fogged, 2, 1);
			Binder.Bind(Params.Air, 2, 2);
			Binder.Bind(Params.Linear, 2, 3);
		}
	};

	////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
	// The frame

	static bool HasFog(const RenderGraph& Graph, const RenderView& View)
	{
		return View.EffectsSettings.VolumetricFog.EnableVolumetricFog && Graph.Device->SupportsRayTracing();
	}

	static void SetFogGrid(const RenderView& View, GPUFogCompact& Fog)
	{
		const int Pixels = Math::Clamp(CVar_FogCellPixels.GetValue(), 6, 64);
		Fog.Grid[0] = (View.RenderSize.X + Pixels - 1) / Pixels;
		Fog.Grid[1] = (View.RenderSize.Y + Pixels - 1) / Pixels;
		Fog.Grid[2] = Math::Clamp(CVar_FogSlices.GetValue(), 16, 256);

		Fog.Range      = Math::Max(View.EffectsSettings.VolumetricFog.MaxDistance, 1.0f);
		Fog.SliceStart = Math::Min(0.5f, Fog.Range * 0.05f); // slices grow evenly in proportion beyond it
		Fog.SliceScale = logf(1.0f + Fog.Range / Fog.SliceStart) / Fog.Grid[2];
	}

	void PrepareFog(RenderGraph& Graph, const RenderView& View, GPUFogCompact& Fog)
	{
		const HVolumetricFogSettings& Settings = View.EffectsSettings.VolumetricFog;
		if (!HasFog(Graph, View))
		{
			return;
		}

		GPUScene& Scene = *Graph.Scene;
		PROFILE_SCOPE("Prepare fog", Atmosphere);

		SetFogGrid(View, Fog);
		const float Range = Fog.Range;

		Fog.AlbedoDensity  = Vector4(Settings.Albedo.XYZ(), Math::Max(Settings.Density, 0.0f));
		Fog.HeightFalloff  = Math::Max(Settings.HeightFalloff, 0.0f);
		Fog.HeightOffset   = Settings.HeightOffset;
		Fog.TopVariation   = Math::Max(Settings.TopVariation, 0.0f);
		Fog.Anisotropy     = Math::Clamp(Settings.Anisotropy, -0.95f, 0.95f);
		Fog.NoiseSize      = Math::Max(Settings.NoiseSize, 0.05f);
		Fog.NoiseAmount    = Math::Clamp(Settings.NoiseAmount, 0.0f, 1.0f);
		Fog.ShadowStrength = Math::Clamp(Settings.ShadowStrength, 0.0f, 1.0f);
		Fog.SkyLight       = Math::Max(Settings.SkyLight, 0.0f);
		Fog.SunSteps       = (u32)Math::Clamp(CVar_FogSunSteps.GetValue(), 0, 16);
		Fog.SkyRays        = CVar_FogSkyRays.GetValue() ? 1 : 0;
		Fog.Travel         = Vector3(Scene.WindTravel.X, 0, Scene.WindTravel.Y);
		Fog.GlowStrength   = CVar_FogGlow.GetValue() ? Math::Clamp(Settings.Glow, 0.0f, 1.0f) : 0.0f;
		Fog.AirHaze        = CVar_FogAir.GetValue() ? Math::Max(Settings.AirHaze, 0.0f) : 0.0f;
		Fog.Enabled        = 1;
		Fog.Smooth         = CVar_FogSmooth.GetValue() ? 1 : 0;
		Fog.Churn          = Math::Max(Settings.Churn, 0.0f);

		const Vector3 Eye = View.CameraCur.Pos;
		const Frustum ViewFrustum(View.CameraCur.GetViewProjection(), Frustum::DepthRange::ZeroToOne);

		// The nearest things reach the most cells
		struct HInView
		{
			u32   Index;
			float Distance;
		};
		static std::vector<HInView> InView;
		const auto KeepNearest = [&](size_t Most)
		{
			if (InView.size() > Most)
			{
				std::nth_element(InView.begin(), InView.begin() + Most, InView.end(), [](const HInView& A, const HInView& B) { return A.Distance < B.Distance; });
				InView.resize(Most);
			}
			std::sort(InView.begin(), InView.end(), [](const HInView& A, const HInView& B) { return A.Index < B.Index; });
		};

		const auto ChangesLight = [](const GPUFogVolumeCompact& Volume) { return Volume.SkyLight != 1 || Volume.Ambient.X > 0 || Volume.Ambient.Y > 0 || Volume.Ambient.Z > 0; };

		// Volumes, in the order they apply
		InView.clear();
		for (u32 i = 0; i < (u32)Scene.FogVolumes.Size(); i++)
		{
			const GPUFogVolume& Volume = Scene.FogVolumes.Data()[i];
			const float Distance = Geometry::PointBoxDistance(Eye, Volume.WorldBounds);
			if (Distance < Range && (Volume.Compact.Density > 0 || Volume.Compact.Replace > 0 || ChangesLight(Volume.Compact)) && ViewFrustum.Intersects(Volume.WorldBounds))
				InView.push_back({ i, Distance });
		}
		KeepNearest(GPUScene::MaxFogVolumes);
		std::stable_sort(InView.begin(), InView.end(), [&](const HInView& A, const HInView& B) { return Scene.FogVolumes.Data()[A.Index].Priority < Scene.FogVolumes.Data()[B.Index].Priority; });

		Fog.VolumeCount = (u32)InView.size();
		if (!InView.empty())
		{
			GPUFogVolumeCompact* Volumes = (GPUFogVolumeCompact*)Graph.Device->Uploads.MapBuffer(Scene.FogVolumesBuffer, 0, InView.size() * sizeof(GPUFogVolumeCompact));
			for (size_t i = 0; i < InView.size(); i++)
			{
				const GPUFogVolumeCompact& Volume = Scene.FogVolumes.Data()[InView[i].Index].Compact;
				Volumes[i] = Volume;
				Fog.VolumesLit |= ChangesLight(Volume) ? 1 : 0;
			}
		}

		// Lights
		InView.clear();
		for (u32 i = 0; i < (u32)Scene.Lights.Size(); i++)
		{
			const GPULight& Light = Scene.Lights.Data()[i];
			if (Light.VolumetricIntensity <= 0 || Math::Max(Light.Color.X, Math::Max(Light.Color.Y, Light.Color.Z)) <= 0)
				continue;

			float Distance = -1;
			if (Light.Type != LightType::Directional)
			{
				const Vector3 Position = Light.Position.XYZ();
				Distance = Math::Max((Position - Eye).Length() - Light.Range, 0.0f);
				if (Distance > Range || !ViewFrustum.Intersects(Box(Position - Vector3(Light.Range), Position + Vector3(Light.Range))))
					continue;
			}
			InView.push_back({ i, Distance });
		}
		KeepNearest((size_t)Math::Clamp(CVar_FogMaxLights.GetValue(), 0, GPUScene::MaxFogVolumes));

		Fog.LightCount = (u32)InView.size();
		if (!InView.empty())
		{
			u32* Lights = (u32*)Graph.Device->Uploads.MapBuffer(Scene.FogLightsBuffer, 0, InView.size() * sizeof(u32));
			for (size_t i = 0; i < InView.size(); i++)
				Lights[i] = InView[i].Index;
		}
	}

	static void AddFogGridPass(RenderGraph& Graph, const char* Name, ProfileCounterGPU& Counter, EFogPass Pass, FogGridShader::Parameters Params, iVector3 Size, iVector3 GroupSize)
	{
		Params.Pass = Pass;
		RenderPassDependencies Dependencies(Graph.Allocator);
		Dependencies.Bind<FogGridShader>(Params);

		Graph.AddPass(Name, RenderGraphPassType::Compute, {}, Dependencies, [Params, Size, GroupSize, &Counter](RenderGraphContext& Context)
		{
			RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterFogTotal, Context);
			RENDER_GRAPH_PROFILE_GPU_SCOPED(Counter, Context);

			ComputePipeline* Pipeline = GetComputePipeline<FogGridShader>(Context, { Params.Pass });
			Context.CommandBuffer->BindComputePipeline(Pipeline);
			Context.BindComputeParameters<FogGridShader>(Pipeline, Params);
			Context.DispatchComputePixels(Pipeline, GroupSize, Size);
		});
	}

	template <typename Shader>
	static void AddFogRayPass(RenderGraph& Graph, const char* Name, ProfileCounterGPU& Counter, const typename Shader::Permutation& Permutation, const typename Shader::Parameters& Params, iVector3 Size)
	{
		RenderPassDependencies Dependencies(Graph.Allocator);
		Dependencies.Bind<Shader>(Params);

		Graph.AddPass(Name, RenderGraphPassType::Compute, {}, Dependencies, [Params, Permutation, Size, &Counter](RenderGraphContext& Context)
		{
			RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterFogTotal, Context);
			RENDER_GRAPH_PROFILE_GPU_SCOPED(Counter, Context);

			typename Shader::Parameters Bound = Params;
			Bound.AccelerationStructure = Context.Scene->TLAS;

			RayTracingPipeline* Pipeline = GetRayTracingPipeline<Shader>(Context, Permutation, typename Shader::PipelinePermutation {});
			Context.CommandBuffer->BindRayTracingPipeline(Pipeline);
			Context.BindRayTracingParameters<Shader>(Pipeline, Bound);
			Context.CommandBuffer->TraceRays(Pipeline, Size.X, Size.Y, Size.Z);
		});
	}

	static void AddFogScreenPass(RenderGraph& Graph, const char* Name, ProfileCounterGPU& Counter, const RenderView& View, RenderGraphTextureRef Target, FogApplyShader::Parameters Params)
	{
		RenderPassParameters Parameters;
		Parameters.ColorAttachments[0] = RenderPassAttachment{ AttachmentLoadOp::Load, Target };
		Parameters.ViewportSize = View.RenderSize;

		RenderPassDependencies Dependencies(Graph.Allocator);
		Dependencies.Bind<FogApplyShader>(Params);

		Graph.AddPass(Name, RenderGraphPassType::Raster, Parameters, Dependencies, [Params, &Counter](RenderGraphContext& Context)
		{
			RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterFogTotal, Context);
			RENDER_GRAPH_PROFILE_GPU_SCOPED(Counter, Context);

			GraphicsPipeline* Pipeline = GetGraphicsPipeline<FogApplyShader>(Context, { Params.Glow }, { Params.Glow });
			Context.CommandBuffer->BindGraphicsPipeline(Pipeline);
			Context.BindGraphicsParameters<FogApplyShader>(Pipeline, Params);
			Context.CommandBuffer->Draw(3, 1, 0, 0);
		});
	}

	void RenderVolumetricFog(RenderGraph& Graph, const RenderView& View, SceneTextures& Textures)
	{
		RENDER_GRAPH_SCOPED_MARKER(Graph, "VolumetricFog", Atmosphere);

		const bool bShown = View.DeferredSettings.VisualisationMode == EDeferredRenderVisualisationMode::VolumetricFog;
		if (bShown)
		{
			TextureDesc2 Desc = Graph.GetTextureDesc(Textures.FinalBeforeTonemap);
			Textures.VolumetricFog = Graph.CreateTexture(Desc, "VolumetricFog");
			ShaderMemsetTexture(Graph, Textures.VolumetricFog, Vector4(0, 0, 0, 0));
		}

		HistorySceneTextures& History = Textures.History;
		if (!HasFog(Graph, View))
		{
			History.FogLight = {};
			History.FogSky   = {};
			History.FogAirSun = {};
			History.FogSliceStart = 0;
			return;
		}

		GPUScene& Scene = *Graph.Scene;
		GPUFogCompact Fog;
		SetFogGrid(View, Fog);
		const iVector3 Grid(Fog.Grid[0], Fog.Grid[1], Fog.Grid[2]);

		const auto MakeTexture = [&](const char* Name, iVector3 Size, TextureFormat Format)
		{
			TextureDesc2 Desc;
			Desc.Type   = Size.Z > 1 ? TextureType::Texture3D : TextureType::Texture2D;
			Desc.Usage  = TextureUsage::StorageSampled;
			Desc.Width  = (u32)Size.X;
			Desc.Height = (u32)Size.Y;
			Desc.Depth  = (u32)Size.Z;
			Desc.Format = Format;
			return Graph.CreateTexture(Desc, Name);
		};

		FogGridShader::Parameters Params;
		Params.Volumes = Scene.FogVolumesBuffer;
		Params.Lights  = Scene.FogLightsBuffer;
		Params.Noise   = Scene.FogNoise;

		// What is seen of the grid
		const RenderGraphTextureRef Farthest = MakeTexture("Fog Farthest", iVector3(Grid.X, Grid.Y, 1), TextureFormat::R32F);
		const RenderGraphTextureRef Widened  = MakeTexture("Fog Farthest Widened", iVector3(Grid.X, Grid.Y, 1), TextureFormat::R32F);

		Params.Depth  = Textures.Front.Depth;
		Params.Output = Farthest;
		AddFogGridPass(Graph, "FogDepth", GpuCounterFogDepth, FogPassDepth, Params, iVector3(Grid.X, Grid.Y, 1), iVector3(1, 1, 1));
		Params.Farthest = Farthest;
		Params.Output   = Widened;
		AddFogGridPass(Graph, "FogDepthWiden", GpuCounterFogDepth, FogPassWiden, Params, iVector3(Grid.X, Grid.Y, 1), iVector3(8, 8, 1));
		Params.Farthest = Widened;

		// What reaches its blocks
		const iVector3 BlockCount = (Grid + iVector3(FogBlockSize - 1)) / FogBlockSize;
		const RenderGraphBufferRef Blocks = Graph.CreateBuffer(BufferDesc(u64(BlockCount.X) * BlockCount.Y * BlockCount.Z * 32, BufferType::UAV), "Fog Blocks");
		Params.OutputBlocks = Blocks;
		AddFogGridPass(Graph, "FogBlocks", GpuCounterFogCells, FogPassBlocks, Params, BlockCount, iVector3(4, 4, 4));
		Params.Blocks = Blocks;

		const RenderGraphTextureRef Density = MakeTexture("Fog Density", Grid, TextureFormat::RGBA16F);
		const RenderGraphTextureRef Ambient = MakeTexture("Fog Ambient", Grid, TextureFormat::RGBA16F);
		Params.OutputAmbient = Ambient;
		Params.Output = Density;
		AddFogGridPass(Graph, "FogDensity", GpuCounterFogDensity, FogPassDensity, Params, Grid, iVector3(4, 4, 4));
		Params.Density = Density;
		Params.Ambient = Ambient;

		// Light, with what is known of the last frames
		const RenderGraphTextureRef Light   = MakeTexture("Fog Light", Grid, TextureFormat::RGBA16F);
		const iVector3              SkyGrid = (Grid + iVector3(FogSkyScale - 1)) / FogSkyScale;

		const bool bNewLight = Graph.CreateHistoryTexture(History.FogLight, Graph.GetTextureDesc(Light), "Fog Light History");
		const bool bHistory  = History.FogSliceStart > 0;
		const auto Weight    = [&](int Frames, bool bNew) { return bHistory && !bNew ? 1.0f - 1.0f / Math::Clamp(Frames, 1, 1000) : 0.0f; };

		FogLightParameters Constants;
		Constants.FrameIndex         = (u32)GFrameNumber;
		Constants.PreviousSliceStart = bHistory ? History.FogSliceStart : Fog.SliceStart;
		Constants.PreviousSliceScale = bHistory ? History.FogSliceScale : Fog.SliceScale;
		{
			FogLightShader::Parameters LightParams;
			LightParams.Volumes  = Scene.FogVolumesBuffer;
			LightParams.Lights   = Scene.FogLightsBuffer;
			LightParams.Blocks   = Blocks;
			LightParams.Farthest = Widened;
			LightParams.Density  = Density;
			LightParams.Noise    = Scene.FogNoise;
			LightParams.History  = History.FogLight;
			LightParams.Output   = Light;
			LightParams.Constants.Value = Constants;
			LightParams.Constants.Value.HistoryWeight = Weight(CVar_FogHistory.GetValue(), bNewLight);
			AddFogRayPass<FogLightShader>(Graph, "FogLight", GpuCounterFogLight, {}, LightParams, Grid);
		}

		Params.Sky = Scene.FogNoise; // not read without rays
		if (CVar_FogSkyRays.GetValue())
		{
			const RenderGraphTextureRef Sky = MakeTexture("Fog Sky", SkyGrid, TextureFormat::RGBA16F);
			const bool bNewSky = Graph.CreateHistoryTexture(History.FogSky, Graph.GetTextureDesc(Sky), "Fog Sky History");

			FogSkyShader::Parameters SkyParams;
			SkyParams.Cache    = Textures.RadianceCache.Query;
			SkyParams.Farthest = Widened;
			SkyParams.History  = History.FogSky;
			SkyParams.Output   = Sky;
			SkyParams.Constants.Value = Constants;
			SkyParams.Constants.Value.HistoryWeight = Weight(CVar_FogSkyHistory.GetValue(), bNewSky);
			AddFogRayPass<FogSkyShader>(Graph, "FogSky", GpuCounterFogSky, { SkyParams.Cache.Enabled ? 1 : 0 }, SkyParams, SkyGrid);
			Graph.ExtractTexture(Sky, History.FogSky);
			Params.Sky = Sky;
		}
		else
		{
			History.FogSky = {};
		}

		// Summed up
		Textures.Fogged = MakeTexture("Fogged", Grid, TextureFormat::RGBA16F);
		Params.Light  = Light;
		Params.Output = Textures.Fogged;
		AddFogGridPass(Graph, "FogSum", GpuCounterFogSum, FogPassIntegrate, Params, iVector3(Grid.X, Grid.Y, 1), iVector3(8, 8, 1));

		// The air, and what of it the sun reaches
		const RenderGraphTextureRef SunVisible = MakeTexture("Fog Air Sun", FogAirSize, TextureFormat::R16F);
		bool bSunShadows = false;
		for (u32 i = 0; i < (u32)Scene.Lights.Size(); i++)
		{
			const GPULight& Sun = Scene.Lights.Data()[i];
			bSunShadows |= Sun.Type == LightType::Directional && (Sun.Flags & ELightFlags::Shadow) == ELightFlags::Shadow;
		}
		if (CVar_FogAir.GetValue() && View.EffectsSettings.VolumetricFog.AirHaze > 0 && bSunShadows)
		{
			const bool bNewSun = Graph.CreateHistoryTexture(History.FogAirSun, Graph.GetTextureDesc(SunVisible), "Fog Air Sun History");
			FogAirSunShader::Parameters SunParams;
			SunParams.Farthest = Widened;
			SunParams.History  = History.FogAirSun;
			SunParams.Output   = SunVisible;
			SunParams.Constants.Value = Constants;
			SunParams.Constants.Value.HistoryWeight = Weight(CVar_FogHistory.GetValue() * 2, bNewSun);
			AddFogRayPass<FogAirSunShader>(Graph, "FogAirSun", GpuCounterFogAir, {}, SunParams, FogAirSize);
			Graph.ExtractTexture(SunVisible, History.FogAirSun);
		}
		else
		{
			ShaderMemsetTexture(Graph, SunVisible, Vector4(1, 1, 1, 1));
			History.FogAirSun = {};
		}
		Params.SunVisible = SunVisible;
		Textures.Air  = MakeTexture("Fog Air", FogAirSize, TextureFormat::RGBA16F);
		Params.Output = Textures.Air;
		AddFogGridPass(Graph, "FogAir", GpuCounterFogAir, FogPassAir, Params, iVector3(FogAirSize.X, FogAirSize.Y, 1), iVector3(8, 8, 1));

		FogApplyShader::Parameters Apply;
		Apply.Depth  = Textures.Front.Depth;
		Apply.Fogged = Textures.Fogged;
		Apply.Air    = Textures.Air;
		AddFogScreenPass(Graph, "FogApply", GpuCounterFogApply, View, Textures.FinalBeforeTonemap, Apply);
		if (bShown)
		{
			AddFogScreenPass(Graph, "FogShow", GpuCounterFogApply, View, Textures.VolumetricFog, Apply);
		}

		Graph.ExtractTexture(Light, History.FogLight);
		History.FogSliceStart = Fog.SliceStart;
		History.FogSliceScale = Fog.SliceScale;
	}

	bool HasFogGlow(const SceneTextures& Textures, const RenderView& View)
	{
		return Textures.Fogged != -1 && CVar_FogGlow.GetValue() && View.EffectsSettings.VolumetricFog.Glow > 0;
	}

	void RenderFogGlow(RenderGraph& Graph, const RenderView& View, SceneTextures& Textures, RenderGraphTextureRef Pyramid)
	{
		FogApplyShader::Parameters Params;
		Params.Glow    = 1;
		Params.Blurred = Pyramid;
		AddFogScreenPass(Graph, "FogGlow", GpuCounterFogGlow, View, Textures.FinalBeforeTonemap, Params);
	}
}
