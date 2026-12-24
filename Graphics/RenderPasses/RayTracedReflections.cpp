#include "RenderPasses.h"
#include "Core/Core.h"
#include "Core/CVar.h"
#include "Graphics/ShaderCache.h"

namespace Columbus
{

	DECLARE_GPU_PROFILING_COUNTER(GpuCounterRayTracedReflections);

	IMPLEMENT_GPU_PROFILING_COUNTER("Raytraced Reflections", "RenderGraphGPU", GpuCounterRayTracedReflections);

	DECLARE_GPU_PROFILING_COUNTER(GpuCounterScreenReflectionsDepth);
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterScreenReflectionsTrace);
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterScreenReflectionsMisses);
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterScreenReflectionsCopy);
	IMPLEMENT_GPU_PROFILING_COUNTER("Screen Reflections Depth", "RenderGraphGPU", GpuCounterScreenReflectionsDepth);
	IMPLEMENT_GPU_PROFILING_COUNTER("Screen Reflections Trace", "RenderGraphGPU", GpuCounterScreenReflectionsTrace);
	IMPLEMENT_GPU_PROFILING_COUNTER("Screen Reflections Misses", "RenderGraphGPU", GpuCounterScreenReflectionsMisses);
	IMPLEMENT_GPU_PROFILING_COUNTER("Screen Reflections Copy", "RenderGraphGPU", GpuCounterScreenReflectionsCopy);

	DECLARE_GPU_PROFILING_COUNTER(GpuCounterReflectionsCombine);
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterReflectionsBlend);
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterReflectionsBlur);
	IMPLEMENT_GPU_PROFILING_COUNTER("Reflections Combine", "RenderGraphGPU", GpuCounterReflectionsCombine);
	IMPLEMENT_GPU_PROFILING_COUNTER("Reflections Blend", "RenderGraphGPU", GpuCounterReflectionsBlend);
	IMPLEMENT_GPU_PROFILING_COUNTER("Reflections Blur", "RenderGraphGPU", GpuCounterReflectionsBlur);

	ConsoleVariable<int> CVar_ReflectionsMode("r.Reflections.Mode", "Where reflections come from: 0 captures only, 1 the screen, and captures where that misses, 2 the screen, and ray tracing where that misses, 3 ray tracing only, slow. Without ray tracing hardware 2 and 3 are 1", 2);
	ConsoleVariable<int> CVar_ReflectionsResolution("r.Reflections.Resolution", "-1 by the mode: full for 3, else half. 0 full: a ray for each pixel. 1 half: one for 2x2 pixels, another of them each frame. Frames are always blended for each pixel", -1);
	ConsoleVariable<float> CVar_CombineRadius("r.Reflections.CombineRadius", "How far away they may be at roughness 0.5, in pixels. More is calmer, on water at night above all", 32.0f);
	ConsoleVariable<int> CVar_BlendFrames("r.Reflections.Frames", "Most frames blended where the picture stands", 32);
	ConsoleVariable<int> CVar_BlendFramesMoving("r.Reflections.FramesMoving", "Most frames blended where the picture moves. More smears, fewer is noisier", 8);
	ConsoleVariable<float> CVar_BlurRadius("r.Reflections.BlurRadius", "The last blur, only where there is still noise: how far, in pixels. 0 off", 8.0f);
	ConsoleVariable<float> CVar_MaxRoughness("r.RTReflection.MaxRoughness", "Max roughness to trace, default - 0.5", 0.5f);
	ConsoleVariable<bool> CVar_Reference("r.RTReflection.Reference", "Average the rays of up to 1024 frames without a denoiser, to compare with. For a scene that stands still, begins again when the camera moves", false);
	ConsoleVariable<bool> CVar_RayTracingIrradianceVolumes("r.RayTracing.IrradianceVolumes", "Sample baked irradiance volumes from ray traced GI/reflections", true);

	// Light, after exposure
	static constexpr float ReflectionsBrightest = 40.0f; // most that a single ray may bring
	static constexpr float ReflectionsRange     = 40.0f; // halved while rays and frames are averaged, see CompressReflection
	static constexpr float ReflectionsDark      = 0.1f;  // differences darker than this are none
	static constexpr float ReflectionsLobeBias  = 0.1f;  // no light: the part of rough lobes that is left out, their faint rim

	struct RayTracedReflectionPassParameters
	{
		Vector4 CameraPosition{};
		iVector2 Size{};
		float MaxRoughness = 0.5f;
		u32 Random = 0;
		u32 UseRadianceCache = 0;
		u32 HasWater = 0;
		u32 Scale = 1;
		u32 OnlyMisses = 0;
		float LobeBias = 0;
	};

	struct ScreenTracedReflectionsParameters
	{
		iVector2 Size{};
		u32 Frame = 0;
		u32 HasWater = 0;
		u32 HasLast = 0;
		float MaxRoughness = 0.5f;
		u32 Scale = 1;
		float LobeBias = 0;
		u32 Sure = 0;
	};

	struct ReflectionsCombineParameters
	{
		iVector2 Size{};
		u32 Scale = 1;
		u32 Frame = 0;
		float Radius = 0;
		float MaxRoughness = 0.5f;
		float Brightest = 0;
		float Range = 0;
	};

	struct ReflectionsBlendParameters
	{
		iVector2 Size{};
		u32 Scale = 1;
		u32 HasHistory = 0;
		float Frames = 0;
		float FramesMoving = 0;
		float Range = 0;
		float Dark = 0;
		u32 Frame = 0;
		float MaxRoughness = 0.5f;
	};

	struct ReflectionsBlurParameters
	{
		iVector2 Size{};
		u32 Frame = 0;
		float Radius = 0;
		float Range = 0;
		float Dark = 0;
	};

	struct ReflectionsAverageParameters
	{
		iVector2 Size{};
		u32 Begin = 0;
	};

	// Last frame's front surface: the scene's own when there was no water in view
	static Texture2* FrontHistory(const HistorySceneTextures& History, Texture2* Front, Texture2* Scene, const RenderView& View)
	{
		return Front != nullptr && History.FrontSize == View.RenderSize ? Front : Scene;
	}

	struct RayTracedReflectionsShader
	{
		static constexpr const char* Path = "./PrecompiledShaders/RayTracedReflections/RayTraceReflections.csd";

		struct Permutation
		{
			int UseSharc = 0;
		};

		static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder)
		{
			Builder.Axis("USE_SHARC", &Permutation::UseSharc);
		}

		struct PipelinePermutation
		{
			u32 MaxRecursionDepth = 1;
		};

		static RayTracingPipelineDesc BuildPipelineDesc(const PipelinePermutation& Permutation)
		{
			RayTracingPipelineDesc Desc {};
			Desc.Name = "RayTracedReflectionsPass";
			Desc.MaxRecursionDepth = Permutation.MaxRecursionDepth;
			return Desc;
		}

		struct Parameters
		{
			ShaderGPUScene Scene;
			RadianceCache::QueryParameters Cache;
			ShaderAccelerationStructure AccelerationStructure;
			ShaderStorageTexture Output;
			ShaderStorageTexture ResultDirectionDistance;
			ShaderStorageTexture ResultRayPdf;
			ShaderSampledTexture GBufferNormals;
			ShaderSampledTexture GBufferRoughness;
			ShaderSampledTexture GBufferDepth { TextureBindingFlags::AspectDepth };
			ShaderSampledTexture FrontWater;
			ShaderConstants<IrradianceVolumes::Constants> IrradianceVolumeConstants;
			std::array<ShaderReadBuffer, IrradianceVolumes::MaxVolumes> IrradianceProbeBuffers;
			ShaderPushConstants<RayTracedReflectionPassParameters> Constants { {}, ShaderType::Raygen };
		};

		static void Bind(ShaderBinder& Binder, const Parameters& Params)
		{
			Binder.Bind(Params.Scene);
			Params.Cache.Bind(Binder);
			Binder.Bind(Params.AccelerationStructure, 2, 0);
			Binder.Bind(Params.Output, 2, 1);
			Binder.Bind(Params.ResultDirectionDistance, 2, 2);
			Binder.Bind(Params.ResultRayPdf, 2, 3);
			Binder.Bind(Params.GBufferNormals, 2, 5);
			Binder.Bind(Params.GBufferRoughness, 2, 6);
			Binder.Bind(Params.GBufferDepth, 2, 7);
			Binder.Bind(Params.FrontWater, 2, 8);
			Binder.Bind(Params.IrradianceVolumeConstants, 2, 9);
			ShaderArray<ShaderReadBuffer> IrradianceProbeBuffers;
			IrradianceProbeBuffers.Set(Params.IrradianceProbeBuffers.data(), IrradianceVolumes::MaxVolumes);
			Binder.Bind(IrradianceProbeBuffers, 2, 10);
			Binder.Bind(Params.Constants);
		}
	};

	struct ScreenTraceDepthShader
	{
		static constexpr const char* Path = "./PrecompiledShaders/RayTracedReflections/ScreenTraceDepth.csd";

		struct Permutation
		{
			int FromDepth = 0;
		};
		static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder)
		{
			Builder.Axis("FROM_DEPTH", &Permutation::FromDepth);
		}

		struct Parameters
		{
			ShaderSampledTexture Source;
			ShaderStorageTexture Output;
			ShaderStaticSampler Sampler { SamplerDesc::Create<TextureFilter2::Nearest, TextureAddressMode::ClampToEdge>() };
			ShaderPushConstants<Vector2> InvSourceSize { {}, ShaderType::Compute };
		};

		static void Bind(ShaderBinder& Binder, const Parameters& Params)
		{
			Binder.Bind(Params.Source, 0, 0);
			Binder.Bind(Params.Output, 0, 1);
			Binder.Bind(Params.Sampler, 0, 2);
			Binder.Bind(Params.InvSourceSize);
		}
	};

	struct ScreenTracedReflectionsShader
	{
		static constexpr const char* Path = "./PrecompiledShaders/RayTracedReflections/ScreenTraceReflections.csd";

		struct Permutation {};
		static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder) {}

		struct Parameters
		{
			ShaderGPUScene Scene;
			ShaderSampledTexture Depth { TextureBindingFlags::AspectDepth };
			ShaderSampledTexture Normal;
			ShaderSampledTexture Roughness;
			ShaderSampledTexture Water;
			ShaderSampledTexture Blocks;
			ShaderSampledTexture LastColour;
			ShaderStaticSampler LinearSampler { SamplerDesc::Create<TextureFilter2::Linear, TextureAddressMode::ClampToEdge>() };
			ShaderStorageTexture Output;
			ShaderStorageTexture ResultDirectionDistance;
			ShaderStorageTexture ResultRayPdf;
			ShaderSampledTexture SceneDepth { TextureBindingFlags::AspectDepth };
			ShaderPushConstants<ScreenTracedReflectionsParameters> Constants { {}, ShaderType::Compute };
		};

		static void Bind(ShaderBinder& Binder, const Parameters& Params)
		{
			Binder.Bind(Params.Scene);
			Binder.Bind(Params.Depth, 2, 0);
			Binder.Bind(Params.Normal, 2, 1);
			Binder.Bind(Params.Roughness, 2, 2);
			Binder.Bind(Params.Water, 2, 3);
			Binder.Bind(Params.Blocks, 2, 4);
			Binder.Bind(Params.LastColour, 2, 5);
			Binder.Bind(Params.LinearSampler, 2, 6);
			Binder.Bind(Params.Output, 2, 7);
			Binder.Bind(Params.ResultDirectionDistance, 2, 8);
			Binder.Bind(Params.ResultRayPdf, 2, 9);
			Binder.Bind(Params.SceneDepth, 2, 10);
			Binder.Bind(Params.Constants);
		}
	};

	struct ScreenTraceMissesParameters
	{
		iVector2 Size{};
		u32 HasWater = 0;
		u32 Scale = 1;
		u32 Frame = 0;
	};

	struct ScreenTraceMissesShader
	{
		static constexpr const char* Path = "./PrecompiledShaders/RayTracedReflections/ScreenTraceMisses.csd";

		struct Permutation {};
		static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder) {}

		struct Parameters
		{
			ShaderGPUScene Scene;
			ShaderSampledTexture Depth { TextureBindingFlags::AspectDepth };
			ShaderSampledTexture Normal;
			ShaderSampledTexture Roughness;
			ShaderSampledTexture Water;
			ShaderSampledTexture Rays;
			ShaderStorageTexture Output;
			ReflectionCaptures::ShaderResources ReflectionCaptures;
			ShaderPushConstants<ScreenTraceMissesParameters> Constants { {}, ShaderType::Compute };
		};

		static void Bind(ShaderBinder& Binder, const Parameters& Params)
		{
			Binder.Bind(Params.Scene);
			Binder.Bind(Params.Depth, 2, 0);
			Binder.Bind(Params.Normal, 2, 1);
			Binder.Bind(Params.Roughness, 2, 2);
			Binder.Bind(Params.Water, 2, 3);
			Binder.Bind(Params.Rays, 2, 4);
			Binder.Bind(Params.Output, 2, 5);
			ReflectionCaptures::BindReflectionCaptureResources(Binder, Params.ReflectionCaptures, 3);
			Binder.Bind(Params.Constants);
		}
	};

	struct ReflectionsCombineShader
	{
		static constexpr const char* Path = "./PrecompiledShaders/RayTracedReflections/ReflectionsCombine.csd";

		struct Permutation {};
		static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder) {}

		struct Parameters
		{
			ShaderGPUScene Scene;
			ShaderSampledTexture Depth { TextureBindingFlags::AspectDepth };
			ShaderSampledTexture Normal;
			ShaderSampledTexture Roughness;
			ShaderSampledTexture RayLight;
			ShaderSampledTexture Rays;
			ShaderSampledTexture RayPdf;
			ShaderStorageTexture Output;
			ShaderPushConstants<ReflectionsCombineParameters> Constants { {}, ShaderType::Compute };
		};

		static void Bind(ShaderBinder& Binder, const Parameters& Params)
		{
			Binder.Bind(Params.Scene);
			Binder.Bind(Params.Depth, 2, 0);
			Binder.Bind(Params.Normal, 2, 1);
			Binder.Bind(Params.Roughness, 2, 2);
			Binder.Bind(Params.RayLight, 2, 3);
			Binder.Bind(Params.Rays, 2, 4);
			Binder.Bind(Params.RayPdf, 2, 5);
			Binder.Bind(Params.Output, 2, 6);
			Binder.Bind(Params.Constants);
		}
	};

	struct ReflectionsBlendShader
	{
		static constexpr const char* Path = "./PrecompiledShaders/RayTracedReflections/ReflectionsBlend.csd";

		struct Permutation {};
		static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder) {}

		struct Parameters
		{
			ShaderGPUScene Scene;
			ShaderSampledTexture Current;
			ShaderSampledTexture History;
			ShaderSampledTexture Velocity;
			ShaderSampledTexture Depth { TextureBindingFlags::AspectDepth };
			ShaderSampledTexture Normal;
			ShaderSampledTexture Roughness;
			ShaderSampledTexture LastDepth { TextureBindingFlags::AspectDepth };
			ShaderSampledTexture LastNormal;
			ShaderSampledTexture LastRoughness;
			ShaderStaticSampler LinearSampler { SamplerDesc::Create<TextureFilter2::Linear, TextureAddressMode::ClampToEdge>() };
			ShaderStorageTexture Output;
			ShaderPushConstants<ReflectionsBlendParameters> Constants { {}, ShaderType::Compute };
		};

		static void Bind(ShaderBinder& Binder, const Parameters& Params)
		{
			Binder.Bind(Params.Scene);
			Binder.Bind(Params.Current, 2, 0);
			Binder.Bind(Params.History, 2, 1);
			Binder.Bind(Params.Velocity, 2, 2);
			Binder.Bind(Params.Depth, 2, 3);
			Binder.Bind(Params.Normal, 2, 4);
			Binder.Bind(Params.Roughness, 2, 5);
			Binder.Bind(Params.LastDepth, 2, 6);
			Binder.Bind(Params.LastNormal, 2, 7);
			Binder.Bind(Params.LastRoughness, 2, 8);
			Binder.Bind(Params.LinearSampler, 2, 9);
			Binder.Bind(Params.Output, 2, 10);
			Binder.Bind(Params.Constants);
		}
	};

	struct ReflectionsBlurShader
	{
		static constexpr const char* Path = "./PrecompiledShaders/RayTracedReflections/ReflectionsBlur.csd";

		struct Permutation {};
		static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder) {}

		struct Parameters
		{
			ShaderGPUScene Scene;
			ShaderSampledTexture Depth { TextureBindingFlags::AspectDepth };
			ShaderSampledTexture Normal;
			ShaderSampledTexture Roughness;
			ShaderSampledTexture Input;
			ShaderStorageTexture Output;
			ShaderPushConstants<ReflectionsBlurParameters> Constants { {}, ShaderType::Compute };
		};

		static void Bind(ShaderBinder& Binder, const Parameters& Params)
		{
			Binder.Bind(Params.Scene);
			Binder.Bind(Params.Depth, 2, 0);
			Binder.Bind(Params.Normal, 2, 1);
			Binder.Bind(Params.Roughness, 2, 2);
			Binder.Bind(Params.Input, 2, 3);
			Binder.Bind(Params.Output, 2, 4);
			Binder.Bind(Params.Constants);
		}
	};

	struct ReflectionsAverageShader
	{
		static constexpr const char* Path = "./PrecompiledShaders/RayTracedReflections/ReflectionsAverage.csd";

		struct Permutation {};
		static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder) {}

		struct Parameters
		{
			ShaderSampledTexture Current;
			ShaderSampledTexture Last;
			ShaderStorageTexture Output;
			ShaderPushConstants<ReflectionsAverageParameters> Constants { {}, ShaderType::Compute };
		};

		static void Bind(ShaderBinder& Binder, const Parameters& Params)
		{
			Binder.Bind(Params.Current, 0, 0);
			Binder.Bind(Params.Last, 0, 1);
			Binder.Bind(Params.Output, 0, 2);
			Binder.Bind(Params.Constants);
		}
	};

	EReflectionSource GetReflectionSource(const DeviceVulkan* Device)
	{
		const int Mode = CVar_ReflectionsMode.GetValue();
		return Mode <= 0 ? EReflectionSource::Captures : Mode == 1 || !Device->SupportsRayTracing() ? EReflectionSource::Screen : Mode == 2 ? EReflectionSource::ScreenAndRays : EReflectionSource::Rays;
	}

	void KeepSceneForReflections(RenderGraph& Graph, SceneTextures& Textures, EReflectionSource Source)
	{
		Texture2*& Kept = Textures.History.SceneColour;
		if (Source != EReflectionSource::Screen && Source != EReflectionSource::ScreenAndRays)
		{
			if (Kept != nullptr)
				Graph.Device->DestroyTextureDeferred(Kept);
			Kept = nullptr;
			return;
		}

		// Copied right here and not extracted: that is at the end of the frame, with glass drawn over it
		const TextureDesc2 Desc = Graph.GetTextureDesc(Textures.FinalBeforeTonemap);
		Graph.CreateHistoryTexture(&Kept, Desc, "Scene For Reflections");

		RenderPassDependencies Dependencies(Graph.Allocator);
		Dependencies.Read(Textures.FinalBeforeTonemap, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
		Graph.AddPass("Scene For Reflections", RenderGraphPassType::Compute, {}, Dependencies, [From = Textures.FinalBeforeTonemap, To = Kept, Size = iVector3((int)Desc.Width, (int)Desc.Height, 1)](RenderGraphContext& Context)
		{
			RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterScreenReflectionsCopy, Context);
			Context.CommandBuffer->TransitionImageLayout(To, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
			Context.CommandBuffer->CopyImage(Context.GetRenderGraphTexture(From).get(), To, {}, {}, Size);
			Context.CommandBuffer->TransitionImageLayout(To, VK_IMAGE_LAYOUT_GENERAL);
		});
	}

	// The farthest depth of 4x4 pixels, and two mips
	static RenderGraphTextureRef BuildScreenTraceDepth(RenderGraph& Graph, RenderGraphTextureRef Depth, iVector2 Size)
	{
		TextureDesc2 Desc{
			.Usage  = TextureUsage::StorageSampled,
			.Width  = (u32)((Size.X + 15) / 16 * 4),
			.Height = (u32)((Size.Y + 15) / 16 * 4),
			.Mips   = 3,
			.Format = TextureFormat::R32F,
		};
		const RenderGraphTextureRef Blocks = Graph.CreateTexture(Desc, "Screen Trace Depth");

		iVector2 SourceSize = Size;
		for (u32 Mip = 0; Mip < Desc.Mips; Mip++)
		{
			const iVector2 OutputSize((int)Desc.Width >> Mip, (int)Desc.Height >> Mip);
			ScreenTraceDepthShader::Parameters Params;
			if (Mip == 0)
				Params.Source = Depth;
			else
				Params.Source = Graph.CreateTextureView(Blocks, { .BaseMip = Mip - 1, .MipCount = 1 });
			Params.Source.Aspect       = Mip == 0 ? TextureBindingFlags::AspectDepth : TextureBindingFlags::AspectColour;
			Params.Output              = Graph.CreateTextureView(Blocks, { .BaseMip = Mip, .MipCount = 1 });
			Params.InvSourceSize.Value = Vector2(1.0f / (float)SourceSize.X, 1.0f / (float)SourceSize.Y);

			RenderPassDependencies Dependencies(Graph.Allocator);
			Dependencies.Bind<ScreenTraceDepthShader>(Params);
			Graph.AddPass("Screen Trace Depth", RenderGraphPassType::Compute, {}, Dependencies, [Params, OutputSize, Mip](RenderGraphContext& Context)
			{
				RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterScreenReflectionsDepth, Context);
				ComputePipeline* Pipeline = GetComputePipeline<ScreenTraceDepthShader>(Context, { Mip == 0 ? 1 : 0 });
				Context.CommandBuffer->BindComputePipeline(Pipeline);
				Context.BindComputeParameters<ScreenTraceDepthShader>(Pipeline, Params);
				Context.DispatchComputePixels(Pipeline, { 8, 8, 1 }, { OutputSize, 1 });
			});
			SourceSize = OutputSize;
		}
		return Blocks;
	}

	static void TraceScreenReflections(RenderGraph& Graph, const RenderView& View, SceneTextures& Textures, DeferredRenderContext& DeferredContext, RenderGraphTextureRef Radiance, RenderGraphTextureRef Rays, RenderGraphTextureRef RayPdf, u32 Scale, float LobeBias, bool CapturesForMisses)
	{
		const iVector2 TraceSize = (View.RenderSize + (int)Scale - 1) / (int)Scale;
		Texture2* const LastColour = Textures.History.SceneColour;
		const bool HasLast = LastColour != nullptr && LastColour->GetDesc().Width == (u32)View.RenderSize.X && LastColour->GetDesc().Height == (u32)View.RenderSize.Y;
		const RenderGraphTextureRef Water = Textures.Front.HasWater() ? Textures.Front.Water : Textures.VisBuffer; // not read without

		{
			ScreenTracedReflectionsShader::Parameters Params;
			Params.Depth                   = Textures.Front.Depth;
			Params.Normal                  = Textures.Front.Normal;
			Params.Roughness               = Textures.Front.Roughness;
			Params.Water                   = Water;
			Params.Blocks                  = BuildScreenTraceDepth(Graph, Textures.GBufferDS, View.RenderSize);
			Params.LastColour              = HasLast ? LastColour : Graph.Device->DefaultTextures.Black;
			Params.Output                  = Radiance;
			Params.ResultDirectionDistance = Rays;
			Params.ResultRayPdf            = RayPdf;
			Params.SceneDepth              = Textures.GBufferDS;
			Params.Constants.Value = {
				.Size         = View.RenderSize,
				.Frame        = (u32)GFrameNumber,
				.HasWater     = Textures.Front.HasWater() ? 1u : 0u,
				.HasLast      = HasLast ? 1u : 0u,
				.MaxRoughness = CVar_MaxRoughness.GetValue(),
				.Scale        = Scale,
				.LobeBias     = LobeBias,
				.Sure         = CapturesForMisses ? 0u : 1u,
			};

			RenderPassDependencies Dependencies(Graph.Allocator);
			Dependencies.Bind<ScreenTracedReflectionsShader>(Params);
			Graph.AddPass("Screen Traced Reflections", RenderGraphPassType::Compute, {}, Dependencies, [Params, Size = TraceSize](RenderGraphContext& Context)
			{
				RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterScreenReflectionsTrace, Context);
				ComputePipeline* Pipeline = GetComputePipeline<ScreenTracedReflectionsShader>(Context, ScreenTracedReflectionsShader::Permutation {});
				Context.CommandBuffer->BindComputePipeline(Pipeline);
				Context.BindComputeParameters<ScreenTracedReflectionsShader>(Pipeline, Params);
				Context.DispatchComputePixels(Pipeline, { 8, 8, 1 }, { Size, 1 });
			});
		}

		if (CapturesForMisses)
		{
			struct HPassData
			{
				ScreenTraceMissesShader::Parameters Params;
				ReflectionCaptures::Prepared        ReflectionCaptures;
			};

			HPassData PassData;
			PassData.ReflectionCaptures = DeferredContext.BakedLighting.ReflectionCaptures;

			ScreenTraceMissesShader::Parameters& Params = PassData.Params;
			Params.Depth           = Textures.Front.Depth;
			Params.Normal          = Textures.Front.Normal;
			Params.Roughness       = Textures.Front.Roughness;
			Params.Water           = Water;
			Params.Rays            = Rays;
			Params.Output          = Radiance;
			Params.Constants.Value = { .Size = View.RenderSize, .HasWater = Textures.Front.HasWater() ? 1u : 0u, .Scale = Scale, .Frame = (u32)GFrameNumber };
			ReflectionCaptures::SetShaderResources(Params.ReflectionCaptures, PassData.ReflectionCaptures, Graph.Scene->BRDF_LUT);

			RenderPassDependencies Dependencies(Graph.Allocator);
			Dependencies.Bind<ScreenTraceMissesShader>(Params);
			Graph.AddPass("Screen Trace Misses", RenderGraphPassType::Compute, {}, Dependencies, [PassData, Size = TraceSize](RenderGraphContext& Context) mutable
			{
				RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterScreenReflectionsMisses, Context);

				// the copy's own captures: the array points into them
				ReflectionCaptures::SetShaderResources(PassData.Params.ReflectionCaptures, PassData.ReflectionCaptures, Context.Scene->BRDF_LUT);
				ComputePipeline* Pipeline = GetComputePipeline<ScreenTraceMissesShader>(Context, ScreenTraceMissesShader::Permutation {});
				Context.CommandBuffer->BindComputePipeline(Pipeline);
				Context.BindComputeParameters<ScreenTraceMissesShader>(Pipeline, PassData.Params);
				Context.DispatchComputePixels(Pipeline, { 8, 8, 1 }, { Size, 1 });
			});
		}
	}

	template <typename Shader>
	static void AddReflectionsPass(RenderGraph& Graph, const char* Name, const typename Shader::Parameters& Params, iVector2 Size, ProfileCounterGPU& Counter)
	{
		RenderPassDependencies Dependencies(Graph.Allocator);
		Dependencies.Bind<Shader>(Params);
		Graph.AddPass(Name, RenderGraphPassType::Compute, {}, Dependencies, [Params, Size, &Counter](RenderGraphContext& Context)
		{
			RENDER_GRAPH_PROFILE_GPU_SCOPED(Counter, Context);
			ComputePipeline* Pipeline = GetComputePipeline<Shader>(Context, typename Shader::Permutation {});
			Context.CommandBuffer->BindComputePipeline(Pipeline);
			Context.BindComputeParameters<Shader>(Pipeline, Params);
			Context.DispatchComputePixels(Pipeline, { 8, 8, 1 }, { Size, 1 });
		});
	}

	// Rays shared by neighbours, then over frames, then what noise is left blurred. A ray is for Scale pixels each way
	static RenderGraphTextureRef CombineReflections(RenderGraph& Graph, const RenderView& View, SceneTextures& Textures, RenderGraphTextureRef Radiance, RenderGraphTextureRef Rays, RenderGraphTextureRef RayPdf, u32 Scale, bool HasHistory)
	{
		RENDER_GRAPH_SCOPED_MARKER(Graph, "Combine Reflections", Reflections);

		const TextureDesc2 Desc{
			.Usage  = TextureUsage::StorageSampled,
			.Width  = (u32)View.RenderSize.X,
			.Height = (u32)View.RenderSize.Y,
			.Format = TextureFormat::RGBA16F,
		};
		const iVector2 CombinedSize = (View.RenderSize + (int)Scale - 1) / (int)Scale;
		TextureDesc2 CombinedDesc = Desc;
		CombinedDesc.Width  = (u32)CombinedSize.X;
		CombinedDesc.Height = (u32)CombinedSize.Y;

		const float Unexposed = exp2f(-View.EffectsSettings.ColourCorrection.Exposure);
		const float Range     = ReflectionsRange * Unexposed;
		const float Dark      = ReflectionsDark * Unexposed;
		const bool  Blur      = CVar_BlurRadius.GetValue() >= 1.0f;

		const RenderGraphTextureRef Combined = Graph.CreateTexture(CombinedDesc, "Reflections Combined");
		const RenderGraphTextureRef Blended  = Graph.CreateTexture(Desc, Blur ? "Reflections Blended" : "Reflections");

		{
			ReflectionsCombineShader::Parameters Params;
			Params.Depth           = Textures.Front.Depth;
			Params.Normal          = Textures.Front.Normal;
			Params.Roughness       = Textures.Front.Roughness;
			Params.RayLight        = Radiance;
			Params.Rays            = Rays;
			Params.RayPdf          = RayPdf;
			Params.Output          = Combined;
			Params.Constants.Value = {
				.Size         = View.RenderSize,
				.Scale        = Scale,
				.Frame        = (u32)GFrameNumber,
				.Radius       = Math::Max(CVar_CombineRadius.GetValue(), 0.0f),
				.MaxRoughness = CVar_MaxRoughness.GetValue(),
				.Brightest    = ReflectionsBrightest * Unexposed,
				.Range        = Range,
			};
			AddReflectionsPass<ReflectionsCombineShader>(Graph, "Reflections Combine", Params, CombinedSize, GpuCounterReflectionsCombine);
		}

		{
			const bool Begun = Graph.CreateHistoryTexture(&Textures.History.RTReflectionsRadiance, Desc, "Reflections History");

			ReflectionsBlendShader::Parameters Params;
			Params.Current         = Combined;
			Params.History         = Textures.History.RTReflectionsRadiance;
			Params.Velocity        = Textures.Front.Velocity;
			Params.Depth           = Textures.Front.Depth;
			Params.Normal          = Textures.Front.Normal;
			Params.Roughness       = Textures.Front.Roughness;
			Params.LastDepth       = FrontHistory(Textures.History, Textures.History.FrontDepth, Textures.History.Depth, View);
			Params.LastNormal      = FrontHistory(Textures.History, Textures.History.FrontNormals, Textures.History.Normals, View);
			Params.LastRoughness   = FrontHistory(Textures.History, Textures.History.FrontRoughness, Textures.History.Roughness, View);
			Params.Output          = Blended;
			Params.Constants.Value = {
				.Size         = View.RenderSize,
				.Scale        = Scale,
				.HasHistory   = HasHistory && !Begun ? 1u : 0u,
				.Frames       = (float)Math::Clamp(CVar_BlendFrames.GetValue(), 1, 60),
				.FramesMoving = (float)Math::Clamp(CVar_BlendFramesMoving.GetValue(), 1, 60),
				.Range        = Range,
				.Dark         = Dark,
				.Frame        = (u32)GFrameNumber,
				.MaxRoughness = CVar_MaxRoughness.GetValue(),
			};
			AddReflectionsPass<ReflectionsBlendShader>(Graph, "Reflections Blend", Params, View.RenderSize, GpuCounterReflectionsBlend);
			Graph.ExtractTexture(Blended, &Textures.History.RTReflectionsRadiance);
		}

		if (!Blur)
		{
			return Blended;
		}

		const RenderGraphTextureRef Blurred = Graph.CreateTexture(Desc, "Reflections");
		ReflectionsBlurShader::Parameters Params;
		Params.Depth           = Textures.Front.Depth;
		Params.Normal          = Textures.Front.Normal;
		Params.Roughness       = Textures.Front.Roughness;
		Params.Input           = Blended;
		Params.Output          = Blurred;
		Params.Constants.Value = {
			.Size   = View.RenderSize,
			.Frame  = (u32)GFrameNumber,
			.Radius = CVar_BlurRadius.GetValue(),
			.Range  = Range,
			.Dark   = Dark,
		};
		AddReflectionsPass<ReflectionsBlurShader>(Graph, "Reflections Blur", Params, View.RenderSize, GpuCounterReflectionsBlur);
		return Blurred;
	}

	// To compare with: no denoiser, the average of all frames since the camera stopped
	static RenderGraphTextureRef AverageReflections(RenderGraph& Graph, const RenderView& View, SceneTextures& Textures, RenderGraphTextureRef Radiance, bool HasHistory)
	{
		const TextureDesc2 Desc{
			.Usage  = TextureUsage::StorageSampled,
			.Width  = (u32)View.RenderSize.X,
			.Height = (u32)View.RenderSize.Y,
			.Format = TextureFormat::RGBA16F,
		};
		const bool Stands = (View.CameraCur.Pos - View.CameraPrev.Pos).Length() == 0.0f && (View.CameraCur.Direction() - View.CameraPrev.Direction()).Length() == 0.0f;
		const bool Begun  = Graph.CreateHistoryTexture(&Textures.History.RTReflectionsRadiance, Desc, "Reflections History");
		const RenderGraphTextureRef Average = Graph.CreateTexture(Desc, "Reflections");

		ReflectionsAverageShader::Parameters Params;
		Params.Current         = Radiance;
		Params.Last            = Textures.History.RTReflectionsRadiance;
		Params.Output          = Average;
		Params.Constants.Value = { .Size = View.RenderSize, .Begin = HasHistory && !Begun && Stands ? 0u : 1u };
		AddReflectionsPass<ReflectionsAverageShader>(Graph, "Reflections Average", Params, View.RenderSize, GpuCounterReflectionsBlend);
		Graph.ExtractTexture(Average, &Textures.History.RTReflectionsRadiance);
		return Average;
	}

	// TODO: sample lighting in reflection (requires volumetric GI)
	void RenderReflections(RenderGraph& Graph, const RenderView& View, SceneTextures& Textures, DeferredRenderContext& DeferredContext, EReflectionSource Source)
	{
		RENDER_GRAPH_SCOPED_MARKER(Graph, "Reflections", Reflections);

		const bool Reference = CVar_Reference.GetValue();

		// Fewer rays than pixels only where they are shared out again
		const int      Resolution = CVar_ReflectionsResolution.GetValue();
		const bool     Half       = !Reference && (Resolution < 0 ? Source != EReflectionSource::Rays : Resolution > 0);
		const u32      Scale      = Half ? 2 : 1;
		const float    LobeBias   = Reference ? 0.0f : ReflectionsLobeBias;
		const iVector2 TraceSize  = (View.RenderSize + (int)Scale - 1) / (int)Scale;

		TextureDesc2 Desc{
			.Usage = TextureUsage::StorageSampled,
			.Width = (u32)TraceSize.X,
			.Height = (u32)TraceSize.Y,
			.Format = TextureFormat::RGBA16F,
		};

		TextureDesc2 SingleChannelDesc = Desc;
		SingleChannelDesc.Format = TextureFormat::R16F;

		const bool UseRadianceCache = RadianceCache::IsReflectionCacheRequested() && Textures.RadianceCache.Query.Enabled;

		RenderGraphTextureRef RTReflectionRadiance = Graph.CreateTexture(Desc, "RTReflRadiance");
		RenderGraphTextureRef RTReflectionRays = Graph.CreateTexture(Desc, "RTReflRays");
		Textures.RTReflectionRays = RTReflectionRays;
		RenderGraphTextureRef RTReflectionRayPdf = Graph.CreateTexture(SingleChannelDesc, "RTReflRayPdf");

		if (Source != EReflectionSource::Rays)
		{
			TraceScreenReflections(Graph, View, Textures, DeferredContext, RTReflectionRadiance, RTReflectionRays, RTReflectionRayPdf, Scale, LobeBias, Source == EReflectionSource::Screen);
		}

		if (Source != EReflectionSource::Screen)
		{
			RenderPassParameters Parameters;

			RayTracedReflectionsShader::Parameters TraceParams;
			TraceParams.Cache = Textures.RadianceCache.Query;
			TraceParams.Cache.Enabled = UseRadianceCache;
			TraceParams.Output = RTReflectionRadiance;
			TraceParams.ResultDirectionDistance = RTReflectionRays;
			TraceParams.ResultRayPdf = RTReflectionRayPdf;
			TraceParams.GBufferNormals = Textures.Front.Normal;
			TraceParams.GBufferRoughness = Textures.Front.Roughness;
			TraceParams.GBufferDepth = Textures.Front.Depth;
			TraceParams.IrradianceVolumeConstants = DeferredContext.BakedLighting.IrradianceVolumes.Constants;
			TraceParams.IrradianceProbeBuffers = DeferredContext.BakedLighting.IrradianceVolumes.ProbeBuffers;
			TraceParams.Constants.Value = {
				.CameraPosition = Vector4(View.CameraCur.Pos, 1),
				.Size = View.RenderSize,
				.MaxRoughness = CVar_MaxRoughness.GetValue(),
				.Random = (u32)GFrameNumber,
				.UseRadianceCache = (u32)UseRadianceCache,
				.HasWater = Textures.Front.HasWater() ? 1u : 0u,
				.Scale = Scale,
				.OnlyMisses = Source == EReflectionSource::ScreenAndRays ? 1u : 0u,
				.LobeBias = LobeBias,
			};
			if (Textures.Front.HasWater())
				TraceParams.FrontWater = Textures.Front.Water;
			else
				TraceParams.FrontWater = Textures.VisBuffer; // not read

			RenderPassDependencies Dependencies(Graph.Allocator);
			Dependencies.Bind<RayTracedReflectionsShader>(TraceParams);

			Graph.AddPass("RayTraceReflections", RenderGraphPassType::Compute, Parameters, Dependencies, [TraceParams, TraceSize](RenderGraphContext& Context)
			{
				RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterRayTracedReflections, Context);

				RayTracedReflectionsShader::Parameters Parameters = TraceParams;
				Parameters.AccelerationStructure = Context.Scene->TLAS;

				RayTracingPipeline* Pipeline = GetRayTracingPipeline<RayTracedReflectionsShader>(Context, { TraceParams.Cache.Enabled ? 1 : 0 }, RayTracedReflectionsShader::PipelinePermutation {});
				Context.CommandBuffer->BindRayTracingPipeline(Pipeline);
				Context.BindRayTracingParameters<RayTracedReflectionsShader>(Pipeline, Parameters);
				Context.CommandBuffer->TraceRays(Pipeline, TraceSize.X, TraceSize.Y, 1);
			});
		}

		// Kept from frame to frame in the same texture, either of them can't go on from the other's
		const bool HasHistory = Textures.History.RTReflectionsReference == Reference;
		Textures.History.RTReflectionsReference = Reference;

		Textures.RTReflections = Reference
			? AverageReflections(Graph, View, Textures, RTReflectionRadiance, HasHistory)
			: CombineReflections(Graph, View, Textures, RTReflectionRadiance, RTReflectionRays, RTReflectionRayPdf, Scale, HasHistory);
	}

}
