#include "RenderPasses.h"
#include "Core/Core.h"
#include "Core/CVar.h"
#include "Graphics/ShaderCache.h"

namespace Columbus
{

	DECLARE_GPU_PROFILING_COUNTER(GpuCounterRayTracedReflections);
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterRayTracedReflectionsDenoise);

	IMPLEMENT_GPU_PROFILING_COUNTER("Raytraced Reflections", "RenderGraphGPU", GpuCounterRayTracedReflections);
	IMPLEMENT_GPU_PROFILING_COUNTER("Raytraced Reflections Denoise", "RenderGraphGPU", GpuCounterRayTracedReflectionsDenoise);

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

	ConsoleVariable<int> CVar_ReflectionsMode("r.Reflections.Mode", "Where reflections come from: 0 captures only, 1 fast: the screen, and captures where that misses, 2 middle: the screen, and ray tracing where that misses, 3 slow: ray tracing only. Without ray tracing hardware 2 and 3 are 1. With r.RTReflection.Denoiser 2 modes 1 and 2 have a ray for 2x2 pixels", 3);
	ConsoleVariable<int> CVar_ReflectionsResolution("r.Reflections.Resolution", "With r.RTReflection.Denoiser 2: -1 by the mode, 0 a ray for each pixel, 1 for 2x2 pixels, another of them each frame, combined for each pixel, 2 the same but combined for 2x2 pixels too, cheaper. Frames are always blended for each pixel", -1);
	ConsoleVariable<int> CVar_CombineRays("r.Reflections.CombineRays", "Rays of the neighbourhood combined for a pixel", 8);
	ConsoleVariable<float> CVar_CombineRadius("r.Reflections.CombineRadius", "How far away they may be at roughness 0.5, in pixels. More is calmer, on water at night above all", 32.0f);
	ConsoleVariable<int> CVar_BlendFrames("r.Reflections.Frames", "Most frames blended where the picture stands", 32);
	ConsoleVariable<int> CVar_BlendFramesMoving("r.Reflections.FramesMoving", "Most frames blended where the picture moves. More smears, fewer is noisier", 8);
	ConsoleVariable<float> CVar_HistoryClamp("r.Reflections.HistoryClamp", "How far last frame's reflections may be off this frame's neighbourhood where nothing moves, in standard deviations. Lower follows changes faster and loses small bright lights", 4.0f);
	ConsoleVariable<float> CVar_HistoryClampMoving("r.Reflections.HistoryClampMoving", "The same where the picture moves", 1.5f);
	ConsoleVariable<float> CVar_HistoryAround("r.Reflections.HistoryAround", "How far around a pixel this frame's reflections are looked at for that, in rays", 5.0f);
	ConsoleVariable<bool> CVar_HistoryForget("r.Reflections.HistoryForget", "Last frame's reflections that are off by more count as fewer frames: new light takes over sooner", true);
	ConsoleVariable<float> CVar_BetweenRays("r.Reflections.BetweenRays", "With a ray for 2x2 pixels: how much the frames count in which a pixel had none of its own, only those around it. Lower is sharper. Where the picture moves they always count in full", 0.25f);
	ConsoleVariable<float> CVar_Brightest("r.Reflections.Brightest", "Most light a single ray may bring, after exposure. 0 any", 40.0f);
	ConsoleVariable<float> CVar_CompressRange("r.Reflections.CompressRange", "Rays and frames are averaged with light of this brightness halved, after exposure: lower has fewer bright specks and dims small lights in rough reflections. 0 off", 40.0f);
	ConsoleVariable<float> CVar_LobeBias("r.Reflections.LobeBias", "Leaves out this part of the rays of rough reflections, the widest ones. 0 none", 0.1f);
	ConsoleVariable<float> CVar_BlurRadius("r.Reflections.BlurRadius", "The last blur, only where there is still noise: how far, in pixels. 0 off", 8.0f);
	ConsoleVariable<float> CVar_BlurNoisy("r.Reflections.BlurNoisy", "The last blur: how much noise is left alone, a share of the brightness", 0.15f);
	ConsoleVariable<int> CVar_ScreenSteps("r.Reflections.ScreenSteps", "Screen traced reflections: steps of a ray across the screen, in fours", 16);
	ConsoleVariable<float> CVar_ScreenThickness("r.Reflections.ScreenThickness", "Screen traced reflections: how thick things on screen are taken to be, a share of their distance, about", 0.1f);
	ConsoleVariable<float> CVar_MaxRoughness("r.RTReflection.MaxRoughness", "Max roughness to trace, default - 0.5", 0.5f);
	ConsoleVariable<int> CVar_Denoiser("r.RTReflection.Denoiser", "Reflection denoiser: 0 custom, 1 FFX-style, 2 combines the rays of neighbours and frames (r.Reflections.*)", 1);
	ConsoleVariable<float> CVar_Brightness("r.RTReflection.Brightness", "FFX denoiser: scales the light while it filters, with the exposure. It takes light much brighter than its surroundings for noise, by the difference: higher is calmer and loses small bright lights", 0.05f);
	ConsoleVariable<float> CVar_VarianceFloor("r.RTReflection.VarianceFloor", "FFX denoiser: scaled light darker than this counts as less noisy. Lower blurs dark reflections more and flickers less, try 0.005", 0.5f);
	ConsoleVariable<int> CVar_Frames("r.RTReflection.Frames", "FFX denoiser: most frames accumulated where the picture stands, at least 8", 32);
	ConsoleVariable<int> CVar_FramesMoving("r.RTReflection.FramesMoving", "FFX denoiser: most frames accumulated where the picture moves, at least 8. More smears, fewer is noisier", 12);
	ConsoleVariable<bool> CVar_SharpHistory("r.RTReflection.SharpHistory", "FFX denoiser: read last frame with a sharp filter, so that it doesn't get softer with every frame of motion", true);
	ConsoleVariable<bool> CVar_BlueNoise("r.RTReflection.BlueNoise", "Spread the rays of neighbouring pixels evenly", true);
	ConsoleVariable<bool> CVar_Resolve("r.RTReflection.Resolve", "Custom denoiser: reuse the rays of neighbours", true);
	ConsoleVariable<bool> CVar_Temporal("r.RTReflection.Temporal", "Custom denoiser: accumulate over frames", true);
	ConsoleVariable<int> CVar_MaxSamples("r.RTReflection.MaxSamples", "Custom denoiser: most frames accumulated", 16);
	ConsoleVariable<bool> CVar_Reference("r.RTReflection.Reference", "Average the rays of up to 1024 frames without a denoiser, to compare with. For a scene that stands still, begins again when the camera moves", false);
	ConsoleVariable<bool> CVar_RayTracingIrradianceVolumes("r.RayTracing.IrradianceVolumes", "Sample baked irradiance volumes from ray traced GI/reflections", true);

	struct RayTracedReflectionPassParameters
	{
		Vector4 CameraPosition{};
		float MaxRoughness = 0.5f;
		u32 Random = 0;
		u32 UseRadianceCache = 0;
		u32 HasWater = 0;
		u32 BlueNoise = 0;
		u32 Scale = 1;
		iVector2 Size{};
		u32 OnlyMisses = 0;
		float LobeBias = 0;
	};

	struct ScreenTracedReflectionsParameters
	{
		iVector2 Size{};
		u32 Frame = 0;
		u32 BlueNoise = 0;
		u32 HasWater = 0;
		u32 HasLast = 0;
		u32 Steps = 0;
		float MaxRoughness = 0.5f;
		float Thickness = 0;
		u32 Scale = 1;
		float LobeBias = 0;
		u32 Sure = 0;
	};

	struct ReflectionsCombineParameters
	{
		iVector2 Size{};
		u32 TraceScale = 1;
		u32 OutScale = 1;
		u32 Frame = 0;
		u32 Rays = 0;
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
		float Clamp = 0;
		float ClampMoving = 0;
		float Range = 0;
		float Dark = 0;
		u32 Frame = 0;
		u32 Forget = 0;
		float MaxRoughness = 0.5f;
		float Around = 0;
		float Between = 1;
	};

	struct ReflectionsBlurParameters
	{
		iVector2 Size{};
		u32 Frame = 0;
		float Radius = 0;
		float Noisy = 0;
		float Range = 0;
		float Dark = 0;
	};

	struct RayTracedReflectionsResolveParameters
	{
		iVector2 ImageSize{};
		iVector2 _Padding{};
	};

	struct RayTracedReflectionsTemporalParameters
	{
		iVector2 Size{};
		int MaxSamples = 0;
		int Reference = 0; // 1 add to the average, 2 begin it
	};

	// Last frame's front surface: the scene's own when there was no water in view
	static Texture2* FrontHistory(const HistorySceneTextures& History, Texture2* Front, Texture2* Scene, const RenderView& View)
	{
		return Front != nullptr && History.FrontSize == View.RenderSize ? Front : Scene;
	}

	struct RTReflectionDenoiserConstants
	{
		Matrix InvViewProjection;
		Matrix Projection;
		Matrix InvProjection;
		Matrix View;
		Matrix InvView;
		Matrix PrevViewProjection;
		u32 BufferDimensions[2];
		float InvBufferDimensions[2];
		float TemporalStabilityFactor;
		float Brightness;
		float RoughnessThreshold;
		float VarianceFloor;
		u32 FrameIndex;
		u32 MaxFrames;
		u32 MaxFramesMoving;
		u32 SharpHistory;
		u32 SamplesPerQuad;
		u32 TemporalVarianceGuidedTracingEnabled;
	};

	struct ReflectionDenoiserReprojectShader
	{
		static constexpr const char* Path = "./PrecompiledShaders/DenoiserReflection/Reproject.csd";

		struct Permutation {};
		static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder) {}

		struct Parameters
		{
			ShaderReadBuffer Constants;
			ShaderSampledTexture Depth { TextureBindingFlags::AspectDepth };
			ShaderSampledTexture Roughness;
			ShaderSampledTexture Normal;
			ShaderSampledTexture DepthHistory { TextureBindingFlags::AspectDepth };
			ShaderSampledTexture RoughnessHistory;
			ShaderSampledTexture NormalHistory;
			ShaderSampledTexture InputRadiance;
			ShaderSampledTexture RadianceHistory;
			ShaderSampledTexture Velocity;
			ShaderSampledTexture AverageRadianceHistory;
			ShaderSampledTexture VarianceHistory;
			ShaderSampledTexture SampleCountHistory;
			ShaderStaticSampler LinearSampler { SamplerDesc::Create<TextureFilter2::Linear, TextureAddressMode::ClampToEdge>() };
			ShaderStorageTexture ReprojectedRadiance;
			ShaderStorageTexture AverageRadiance;
			ShaderStorageTexture Variance;
			ShaderStorageTexture SampleCount;
		};

		static void Bind(ShaderBinder& Binder, const Parameters& Params)
		{
			Binder.Bind(Params.Constants, 0, 0);
			Binder.Bind(Params.Depth, 1, 0);
			Binder.Bind(Params.Roughness, 1, 1);
			Binder.Bind(Params.Normal, 1, 2);
			Binder.Bind(Params.DepthHistory, 1, 3);
			Binder.Bind(Params.RoughnessHistory, 1, 4);
			Binder.Bind(Params.NormalHistory, 1, 5);
			Binder.Bind(Params.InputRadiance, 1, 6);
			Binder.Bind(Params.RadianceHistory, 1, 7);
			Binder.Bind(Params.Velocity, 1, 8);
			Binder.Bind(Params.AverageRadianceHistory, 1, 9);
			Binder.Bind(Params.VarianceHistory, 1, 10);
			Binder.Bind(Params.SampleCountHistory, 1, 11);
			Binder.Bind(Params.LinearSampler, 1, 12);
			Binder.Bind(Params.ReprojectedRadiance, 1, 13);
			Binder.Bind(Params.AverageRadiance, 1, 14);
			Binder.Bind(Params.Variance, 1, 15);
			Binder.Bind(Params.SampleCount, 1, 16);
		}
	};

	struct ReflectionDenoiserPrefilterShader
	{
		static constexpr const char* Path = "./PrecompiledShaders/DenoiserReflection/Prefilter.csd";

		struct Permutation {};
		static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder) {}

		struct Parameters
		{
			ShaderReadBuffer Constants;
			ShaderSampledTexture Depth { TextureBindingFlags::AspectDepth };
			ShaderSampledTexture Roughness;
			ShaderSampledTexture Normal;
			ShaderSampledTexture AverageRadiance;
			ShaderSampledTexture InputRadiance;
			ShaderSampledTexture Variance;
			ShaderSampledTexture SampleCount;
			ShaderStaticSampler LinearSampler { SamplerDesc::Create<TextureFilter2::Linear, TextureAddressMode::ClampToEdge>() };
			ShaderStorageTexture OutputRadiance;
			ShaderStorageTexture OutputVariance;
			ShaderStorageTexture OutputSampleCount;
		};

		static void Bind(ShaderBinder& Binder, const Parameters& Params)
		{
			Binder.Bind(Params.Constants, 0, 0);
			Binder.Bind(Params.Depth, 1, 0);
			Binder.Bind(Params.Roughness, 1, 1);
			Binder.Bind(Params.Normal, 1, 2);
			Binder.Bind(Params.AverageRadiance, 1, 3);
			Binder.Bind(Params.InputRadiance, 1, 4);
			Binder.Bind(Params.Variance, 1, 5);
			Binder.Bind(Params.SampleCount, 1, 6);
			Binder.Bind(Params.LinearSampler, 1, 7);
			Binder.Bind(Params.OutputRadiance, 1, 8);
			Binder.Bind(Params.OutputVariance, 1, 9);
			Binder.Bind(Params.OutputSampleCount, 1, 10);
		}
	};

	struct ReflectionDenoiserResolveTemporalShader
	{
		static constexpr const char* Path = "./PrecompiledShaders/DenoiserReflection/ResolveTemporal.csd";

		struct Permutation {};
		static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder) {}

		struct Parameters
		{
			ShaderReadBuffer Constants;
			ShaderSampledTexture Roughness;
			ShaderSampledTexture AverageRadiance;
			ShaderSampledTexture InputRadiance;
			ShaderSampledTexture ReprojectedRadiance;
			ShaderSampledTexture Variance;
			ShaderSampledTexture SampleCount;
			ShaderStaticSampler LinearSampler { SamplerDesc::Create<TextureFilter2::Linear, TextureAddressMode::ClampToEdge>() };
			ShaderStorageTexture OutputRadiance;
			ShaderStorageTexture OutputVariance;
			ShaderStorageTexture OutputSampleCount;
		};

		static void Bind(ShaderBinder& Binder, const Parameters& Params)
		{
			Binder.Bind(Params.Constants, 0, 0);
			Binder.Bind(Params.Roughness, 1, 0);
			Binder.Bind(Params.AverageRadiance, 1, 1);
			Binder.Bind(Params.InputRadiance, 1, 2);
			Binder.Bind(Params.ReprojectedRadiance, 1, 3);
			Binder.Bind(Params.Variance, 1, 4);
			Binder.Bind(Params.SampleCount, 1, 5);
			Binder.Bind(Params.LinearSampler, 1, 6);
			Binder.Bind(Params.OutputRadiance, 1, 7);
			Binder.Bind(Params.OutputVariance, 1, 8);
			Binder.Bind(Params.OutputSampleCount, 1, 9);
		}
	};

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

	struct ReflectionsResolveShader
	{
		static constexpr const char* Path = "./PrecompiledShaders/RayTracedReflections/ReflectionsResolve.csd";

		struct Permutation {};
		static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder) {}

		struct Parameters
		{
			ShaderSampledTexture Radiance;
			ShaderSampledTexture Rays;
			ShaderSampledTexture RayPdf;
			ShaderSampledTexture GBufferNormal;
			ShaderSampledTexture GBufferRoughness;
			ShaderSampledTexture GBufferDepth { TextureBindingFlags::AspectDepth };
			ShaderStorageTexture Output;
			ShaderStorageTexture OutputHitDistance;
			ShaderReadBuffer GPUSceneScene;
			ShaderPushConstants<RayTracedReflectionsResolveParameters> Constants { {}, ShaderType::Compute };
		};

		static void Bind(ShaderBinder& Binder, const Parameters& Params)
		{
			Binder.Bind(Params.Radiance, 0, 0);
			Binder.Bind(Params.Rays, 0, 1);
			Binder.Bind(Params.RayPdf, 0, 2);
			Binder.Bind(Params.GBufferNormal, 0, 4);
			Binder.Bind(Params.GBufferRoughness, 0, 5);
			Binder.Bind(Params.GBufferDepth, 0, 6);
			Binder.Bind(Params.Output, 0, 7);
			Binder.Bind(Params.OutputHitDistance, 0, 8);
			Binder.Bind(Params.GPUSceneScene, 0, 9);
			Binder.Bind(Params.Constants);
		}
	};

	struct ReflectionsTemporalShader
	{
		static constexpr const char* Path = "./PrecompiledShaders/RayTracedReflections/ReflectionsTemporal.csd";

		struct Permutation {};
		static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder) {}

		struct Parameters
		{
			ShaderSampledTexture Current;
			ShaderSampledTexture History;
			ShaderSampledTexture Velocity;
			ShaderSampledTexture Depth { TextureBindingFlags::AspectDepth };
			ShaderSampledTexture DepthHistory { TextureBindingFlags::AspectDepth };
			ShaderSampledTexture HistorySampleCount;
			ShaderSampledTexture Rays;
			ShaderSampledTexture ResolvedHitDistance;
			ShaderSampledTexture Normal;
			ShaderSampledTexture Roughness;
			ShaderSampledTexture NormalHistory;
			ShaderSampledTexture RoughnessHistory;
			ShaderStorageTexture OutputRadiance;
			ShaderStorageTexture OutputSampleCount;
			ShaderStaticSampler LinearSampler { SamplerDesc::Create<TextureFilter2::Linear, TextureAddressMode::ClampToEdge>() };
			ShaderReadBuffer GPUSceneScene;
			ShaderPushConstants<RayTracedReflectionsTemporalParameters> Constants { {}, ShaderType::Compute };
		};

		static void Bind(ShaderBinder& Binder, const Parameters& Params)
		{
			Binder.Bind(Params.Current, 0, 0);
			Binder.Bind(Params.History, 0, 1);
			Binder.Bind(Params.Velocity, 0, 2);
			Binder.Bind(Params.Depth, 0, 3);
			Binder.Bind(Params.DepthHistory, 0, 4);
			Binder.Bind(Params.HistorySampleCount, 0, 5);
			Binder.Bind(Params.Rays, 0, 6);
			Binder.Bind(Params.ResolvedHitDistance, 0, 7);
			Binder.Bind(Params.Normal, 0, 8);
			Binder.Bind(Params.Roughness, 0, 9);
			Binder.Bind(Params.NormalHistory, 0, 10);
			Binder.Bind(Params.RoughnessHistory, 0, 11);
			Binder.Bind(Params.OutputRadiance, 0, 12);
			Binder.Bind(Params.OutputSampleCount, 0, 13);
			Binder.Bind(Params.LinearSampler, 0, 14);
			Binder.Bind(Params.GPUSceneScene, 0, 15);
			Binder.Bind(Params.Constants);
		}
	};

	// The denoiser looks up last frame's pixels by where the reflected point was. With the jitter of TAA
	// left in, that is up to half a pixel off even when nothing moves, and blurs the history every frame.
	static Matrix WithoutJitter(const Camera& Camera)
	{
		Matrix Back(1);
		Back.Translate(Vector3(-Camera.GetJittering().X, -Camera.GetJittering().Y, 0));
		return Back * Camera.GetProjectionMatrix();
	}

	static Buffer* GetReflectionDenoiserConstantsBuffer(RenderGraph& Graph, const RenderView& View)
	{
		RTReflectionDenoiserConstants Constants{};
		const Matrix Projection = WithoutJitter(View.CameraCur);
		Constants.InvViewProjection = (Projection * View.CameraCur.GetViewMatrix()).GetInverted();
		Constants.Projection = Projection;
		Constants.InvProjection = Projection.GetInverted();
		Constants.View = View.CameraCur.GetViewMatrix();
		Constants.InvView = View.CameraCur.GetViewMatrix().GetInverted();
		Constants.PrevViewProjection = WithoutJitter(View.CameraPrev) * View.CameraPrev.GetViewMatrix();
		Constants.BufferDimensions[0] = (u32)View.RenderSize.X;
		Constants.BufferDimensions[1] = (u32)View.RenderSize.Y;
		Constants.InvBufferDimensions[0] = 1.0f / (float)View.RenderSize.X;
		Constants.InvBufferDimensions[1] = 1.0f / (float)View.RenderSize.Y;
		Constants.TemporalStabilityFactor = 0.7f;
		Constants.Brightness = Math::Max(CVar_Brightness.GetValue() * exp2f(View.EffectsSettings.ColourCorrection.Exposure), 1e-4f);
		const float PerceptualRoughnessThreshold = CVar_MaxRoughness.GetValue();
		Constants.RoughnessThreshold = PerceptualRoughnessThreshold * PerceptualRoughnessThreshold;
		Constants.VarianceFloor = Math::Max(CVar_VarianceFloor.GetValue(), 1e-4f);
		Constants.FrameIndex = (u32)GFrameNumber;
		Constants.MaxFrames = (u32)Math::Max(CVar_Frames.GetValue(), 1);
		Constants.MaxFramesMoving = (u32)Math::Max(CVar_FramesMoving.GetValue(), 1);
		Constants.SharpHistory = CVar_SharpHistory.GetValue();
		Constants.SamplesPerQuad = 1;
		Constants.TemporalVarianceGuidedTracingEnabled = 1;


		// Use the device-owned per-frame pool so CLI teardown and multiple worlds are safe.
		return Graph.Device->GetConstantBufferPrepared(sizeof(Constants), &Constants);
	}

	static RenderGraphTextureRef DenoiseReflectionsFFX(RenderGraph& Graph, const RenderView& View, SceneTextures& Textures, RenderGraphTextureRef InputRadiance)
	{
		RENDER_GRAPH_SCOPED_MARKER(Graph, "RayTracedReflections FFX Denoise", Reflections);

		const iVector2 Size = View.RenderSize;
		Buffer* ConstantsBuffer = GetReflectionDenoiserConstantsBuffer(Graph, View);

		TextureDesc2 RadianceDesc{
			.Usage = TextureUsage::StorageSampled,
			.Width = (u32)Size.X,
			.Height = (u32)Size.Y,
			.Format = TextureFormat::RGBA16F,
		};

		TextureDesc2 SingleChannelDesc = RadianceDesc;
		SingleChannelDesc.Format = TextureFormat::R16F;

		TextureDesc2 AverageRadianceDesc = RadianceDesc;
		AverageRadianceDesc.Width = (u32)((Size.X + 7) / 8);
		AverageRadianceDesc.Height = (u32)((Size.Y + 7) / 8);

		Graph.CreateHistoryTexture(&Textures.History.RTReflectionsRadiance, RadianceDesc, "RTRefl FFX Radiance History");
		Graph.CreateHistoryTexture(&Textures.History.RTReflectionsAverageRadiance, AverageRadianceDesc, "RTRefl FFX AverageRadiance History");
		Graph.CreateHistoryTexture(&Textures.History.RTReflectionsVariance, SingleChannelDesc, "RTRefl FFX Variance History");
		Graph.CreateHistoryTexture(&Textures.History.RTReflectionsSampleCount, SingleChannelDesc, "RTRefl FFX SampleCount History");

		RenderGraphTextureRef ReprojectedRadiance = Graph.CreateTexture(RadianceDesc, "RTRefl FFX ReprojectedRadiance");
		RenderGraphTextureRef AverageRadiance = Graph.CreateTexture(AverageRadianceDesc, "RTRefl FFX AverageRadiance");
		RenderGraphTextureRef Radiance1 = Graph.CreateTexture(RadianceDesc, "RTRefl FFX Radiance1");
		RenderGraphTextureRef Radiance2 = Graph.CreateTexture(RadianceDesc, "Reflections");
		RenderGraphTextureRef Variance1 = Graph.CreateTexture(SingleChannelDesc, "RTRefl FFX Variance1");
		RenderGraphTextureRef Variance2 = Graph.CreateTexture(SingleChannelDesc, "RTRefl FFX Variance2");
		RenderGraphTextureRef SampleCount1 = Graph.CreateTexture(SingleChannelDesc, "RTRefl FFX SampleCount1");
		RenderGraphTextureRef SampleCount2 = Graph.CreateTexture(SingleChannelDesc, "RTRefl FFX SampleCount2");

		// Reproject history and estimate variance / average radiance.
		{
			ReflectionDenoiserReprojectShader::Parameters ReprojectParams;
			ReprojectParams.Constants = ConstantsBuffer;
			ReprojectParams.Depth = Textures.Front.Depth;
			ReprojectParams.Roughness = Textures.Front.Roughness;
			ReprojectParams.Normal = Textures.Front.Normal;
			ReprojectParams.DepthHistory = FrontHistory(Textures.History, Textures.History.FrontDepth, Textures.History.Depth, View);
			ReprojectParams.RoughnessHistory = FrontHistory(Textures.History, Textures.History.FrontRoughness, Textures.History.Roughness, View);
			ReprojectParams.NormalHistory = FrontHistory(Textures.History, Textures.History.FrontNormals, Textures.History.Normals, View);
			ReprojectParams.InputRadiance = InputRadiance;
			ReprojectParams.RadianceHistory = Textures.History.RTReflectionsRadiance;
			ReprojectParams.Velocity = Textures.Front.Velocity;
			ReprojectParams.AverageRadianceHistory = Textures.History.RTReflectionsAverageRadiance;
			ReprojectParams.VarianceHistory = Textures.History.RTReflectionsVariance;
			ReprojectParams.SampleCountHistory = Textures.History.RTReflectionsSampleCount;
			ReprojectParams.ReprojectedRadiance = ReprojectedRadiance;
			ReprojectParams.AverageRadiance = AverageRadiance;
			ReprojectParams.Variance = Variance1;
			ReprojectParams.SampleCount = SampleCount1;

			RenderPassParameters Parameters;
			RenderPassDependencies Dependencies(Graph.Allocator);
			Dependencies.Bind<ReflectionDenoiserReprojectShader>(ReprojectParams);

			Graph.AddPass("RTRefl FFX Reproject", RenderGraphPassType::Compute, Parameters, Dependencies, [ReprojectParams, Size](RenderGraphContext& Context)
			{
				RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterRayTracedReflectionsDenoise, Context);

				ComputePipeline* Pipeline = GetComputePipeline<ReflectionDenoiserReprojectShader>(Context, ReflectionDenoiserReprojectShader::Permutation {});
				Context.CommandBuffer->BindComputePipeline(Pipeline);
			Context.BindComputeParameters<ReflectionDenoiserReprojectShader>(Pipeline, ReprojectParams);
				Context.DispatchComputePixels(Pipeline, { 8, 8, 1 }, { Size, 1 });
			});
		}

		// Variance-guided spatial prefilter.
		{
			ReflectionDenoiserPrefilterShader::Parameters PrefilterParams;
			PrefilterParams.Constants = ConstantsBuffer;
			PrefilterParams.Depth = Textures.Front.Depth;
			PrefilterParams.Roughness = Textures.Front.Roughness;
			PrefilterParams.Normal = Textures.Front.Normal;
			PrefilterParams.AverageRadiance = AverageRadiance;
			PrefilterParams.InputRadiance = InputRadiance;
			PrefilterParams.Variance = Variance1;
			PrefilterParams.SampleCount = SampleCount1;
			PrefilterParams.OutputRadiance = Radiance1;
			PrefilterParams.OutputVariance = Variance2;
			PrefilterParams.OutputSampleCount = SampleCount2;

			RenderPassParameters Parameters;
			RenderPassDependencies Dependencies(Graph.Allocator);
			Dependencies.Bind<ReflectionDenoiserPrefilterShader>(PrefilterParams);

			Graph.AddPass("RTRefl FFX Prefilter", RenderGraphPassType::Compute, Parameters, Dependencies, [PrefilterParams, Size](RenderGraphContext& Context)
			{
				RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterRayTracedReflectionsDenoise, Context);

				ComputePipeline* Pipeline = GetComputePipeline<ReflectionDenoiserPrefilterShader>(Context, ReflectionDenoiserPrefilterShader::Permutation {});
				Context.CommandBuffer->BindComputePipeline(Pipeline);
			Context.BindComputeParameters<ReflectionDenoiserPrefilterShader>(Pipeline, PrefilterParams);
				Context.DispatchComputePixels(Pipeline, { 8, 8, 1 }, { Size, 1 });
			});
		}

		// Temporal resolve and history output.
		{
			ReflectionDenoiserResolveTemporalShader::Parameters ResolveParams;
			ResolveParams.Constants = ConstantsBuffer;
			ResolveParams.Roughness = Textures.Front.Roughness;
			ResolveParams.AverageRadiance = AverageRadiance;
			ResolveParams.InputRadiance = Radiance1;
			ResolveParams.ReprojectedRadiance = ReprojectedRadiance;
			ResolveParams.Variance = Variance2;
			ResolveParams.SampleCount = SampleCount2;
			ResolveParams.OutputRadiance = Radiance2;
			ResolveParams.OutputVariance = Variance1;
			ResolveParams.OutputSampleCount = SampleCount1;

			RenderPassParameters Parameters;
			RenderPassDependencies Dependencies(Graph.Allocator);
			Dependencies.Bind<ReflectionDenoiserResolveTemporalShader>(ResolveParams);

			Graph.AddPass("RTRefl FFX ResolveTemporal", RenderGraphPassType::Compute, Parameters, Dependencies, [ResolveParams, Size](RenderGraphContext& Context)
			{
				RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterRayTracedReflectionsDenoise, Context);

				ComputePipeline* Pipeline = GetComputePipeline<ReflectionDenoiserResolveTemporalShader>(Context, ReflectionDenoiserResolveTemporalShader::Permutation {});
				Context.CommandBuffer->BindComputePipeline(Pipeline);
			Context.BindComputeParameters<ReflectionDenoiserResolveTemporalShader>(Pipeline, ResolveParams);
				Context.DispatchComputePixels(Pipeline, { 8, 8, 1 }, { Size, 1 });
			});
		}

		Graph.ExtractTexture(Radiance2, &Textures.History.RTReflectionsRadiance);
		Graph.ExtractTexture(AverageRadiance, &Textures.History.RTReflectionsAverageRadiance);
		Graph.ExtractTexture(Variance1, &Textures.History.RTReflectionsVariance);
		Graph.ExtractTexture(SampleCount1, &Textures.History.RTReflectionsSampleCount);

		return Radiance2;
	}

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
				.BlueNoise    = CVar_BlueNoise.GetValue(),
				.HasWater     = Textures.Front.HasWater() ? 1u : 0u,
				.HasLast      = HasLast ? 1u : 0u,
				.Steps        = ((u32)Math::Clamp(CVar_ScreenSteps.GetValue(), 1, 256) + 3) / 4 * 4,
				.MaxRoughness = CVar_MaxRoughness.GetValue(),
				.Thickness    = Math::Max(CVar_ScreenThickness.GetValue(), 0.0f),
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

	// Rays shared by neighbours, then over frames, then what noise is left blurred. A ray is for TraceScale pixels each way, CombineScale of them get one combined
	static RenderGraphTextureRef CombineReflections(RenderGraph& Graph, const RenderView& View, SceneTextures& Textures, RenderGraphTextureRef Radiance, RenderGraphTextureRef Rays, RenderGraphTextureRef RayPdf, u32 TraceScale, u32 CombineScale)
	{
		RENDER_GRAPH_SCOPED_MARKER(Graph, "Combine Reflections", Reflections);

		const TextureDesc2 Desc{
			.Usage  = TextureUsage::StorageSampled,
			.Width  = (u32)View.RenderSize.X,
			.Height = (u32)View.RenderSize.Y,
			.Format = TextureFormat::RGBA16F,
		};
		const iVector2 CombinedSize = (View.RenderSize + (int)CombineScale - 1) / (int)CombineScale;
		TextureDesc2 CombinedDesc = Desc;
		CombinedDesc.Width  = (u32)CombinedSize.X;
		CombinedDesc.Height = (u32)CombinedSize.Y;

		const float Unexposed = exp2f(-View.EffectsSettings.ColourCorrection.Exposure);
		const float Range     = Math::Max(CVar_CompressRange.GetValue(), 0.0f) * Unexposed;
		const float Dark      = 0.1f * Unexposed;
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
				.TraceScale   = TraceScale,
				.OutScale     = CombineScale,
				.Frame        = (u32)GFrameNumber,
				.Rays         = (u32)Math::Clamp(CVar_CombineRays.GetValue(), 1, 64),
				.Radius       = Math::Max(CVar_CombineRadius.GetValue(), 0.0f),
				.MaxRoughness = CVar_MaxRoughness.GetValue(),
				.Brightest    = Math::Max(CVar_Brightest.GetValue(), 0.0f) * Unexposed,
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
				.Scale        = CombineScale,
				.HasHistory   = !Begun && Textures.History.RTReflectionsCombined ? 1u : 0u,
				.Frames       = (float)Math::Clamp(CVar_BlendFrames.GetValue(), 1, 60),
				.FramesMoving = (float)Math::Clamp(CVar_BlendFramesMoving.GetValue(), 1, 60),
				.Clamp        = Math::Max(CVar_HistoryClamp.GetValue(), 0.0f),
				.ClampMoving  = Math::Max(CVar_HistoryClampMoving.GetValue(), 0.0f),
				.Range        = Range,
				.Dark         = Dark,
				.Frame        = (u32)GFrameNumber,
				.Forget       = CVar_HistoryForget.GetValue() ? 1u : 0u,
				.MaxRoughness = CVar_MaxRoughness.GetValue(),
				.Around       = Math::Clamp(CVar_HistoryAround.GetValue(), 1.0f, 32.0f),
				.Between      = Math::Clamp(CVar_BetweenRays.GetValue(), 0.0f, 1.0f),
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
			.Noisy  = Math::Max(CVar_BlurNoisy.GetValue(), 0.001f),
			.Range  = Range,
			.Dark   = Dark,
		};
		AddReflectionsPass<ReflectionsBlurShader>(Graph, "Reflections Blur", Params, View.RenderSize, GpuCounterReflectionsBlur);
		return Blurred;
	}

	// TODO: sample lighting in reflection (requires volumetric GI)
	void RenderReflections(RenderGraph& Graph, const RenderView& View, SceneTextures& Textures, DeferredRenderContext& DeferredContext, EReflectionSource Source)
	{
		RENDER_GRAPH_SCOPED_MARKER(Graph, "Reflections", Reflections);

		const bool Reference = CVar_Reference.GetValue();
		const bool Combine   = CVar_Denoiser.GetValue() == 2 && !Reference;

		// Fewer rays than pixels only where they are shared out again
		const int  Resolution = !Combine ? 0 : CVar_ReflectionsResolution.GetValue() >= 0 ? CVar_ReflectionsResolution.GetValue() : Source == EReflectionSource::Rays ? 0 : 2;
		const u32  TraceScale   = Resolution > 0 ? 2 : 1;
		const u32  CombineScale = Resolution > 1 ? 2 : 1;
		const float LobeBias    = Combine ? Math::Clamp(CVar_LobeBias.GetValue(), 0.0f, 0.9f) : 0.0f;

		const iVector2 TraceSize = (View.RenderSize + (int)TraceScale - 1) / (int)TraceScale;

		TextureDesc2 Desc{
			.Usage = TextureUsage::StorageSampled,
			.Width = (u32)TraceSize.X,
			.Height = (u32)TraceSize.Y,
			.Format = TextureFormat::RGBA16F,
		};

		TextureDesc2 SingleChannelDesc = Desc;
		SingleChannelDesc.Format = TextureFormat::R16F;

		const bool Resolve = CVar_Resolve.GetValue() && !Reference;
		const bool Temporal = CVar_Temporal.GetValue() || Reference;
		const bool UseRadianceCache = RadianceCache::IsReflectionCacheRequested() && Textures.RadianceCache.Query.Enabled;
		const int TemporalMaxSamples = Reference ? 1024 : Math::Max(CVar_MaxSamples.GetValue(), 1);

		RenderGraphTextureRef RTReflectionRadiance = Graph.CreateTexture(Desc, "RTReflRadiance");
		RenderGraphTextureRef RTReflectionRays = Graph.CreateTexture(Desc, "RTReflRays");
		Textures.RTReflectionRays = RTReflectionRays;
		RenderGraphTextureRef RTReflectionRayPdf = Graph.CreateTexture(SingleChannelDesc, "RTReflRayPdf");

		if (Source != EReflectionSource::Rays)
		{
			TraceScreenReflections(Graph, View, Textures, DeferredContext, RTReflectionRadiance, RTReflectionRays, RTReflectionRayPdf, TraceScale, LobeBias, Source == EReflectionSource::Screen);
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
				.MaxRoughness = CVar_MaxRoughness.GetValue(),
				.Random = (u32)GFrameNumber,
				.UseRadianceCache = (u32)UseRadianceCache,
				.HasWater = Textures.Front.HasWater() ? 1u : 0u,
				.BlueNoise = CVar_BlueNoise.GetValue(),
				.Scale = TraceScale,
				.Size = View.RenderSize,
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

		const bool Averaged = Textures.History.RTReflectionsReference && (View.CameraCur.Pos - View.CameraPrev.Pos).Length() == 0.0f && (View.CameraCur.Direction() - View.CameraPrev.Direction()).Length() == 0.0f;
		Textures.History.RTReflectionsReference = Reference;

		if (Combine)
		{
			Textures.RTReflections = CombineReflections(Graph, View, Textures, RTReflectionRadiance, RTReflectionRays, RTReflectionRayPdf, TraceScale, CombineScale);
			Textures.History.RTReflectionsCombined = true;
			return;
		}
		Textures.History.RTReflectionsCombined = false;

		if (CVar_Denoiser.GetValue() == 1 && !Reference)
		{
			Textures.RTReflections = DenoiseReflectionsFFX(Graph, View, Textures, RTReflectionRadiance);
			return;
		}

		RenderGraphTextureRef ReflectionsResult = RTReflectionRadiance;
		RenderGraphTextureRef ReflectionsHitDistance = -1;

		// BRDF/PDF-based spatial reuse pass. Temporal also needs the resolved hit distance for hit-point reprojection.
		if (Resolve || Temporal)
		{
			RenderGraphTextureRef RTResolveResult = Graph.CreateTexture(Desc, "RTReflResolved");
			RenderGraphTextureRef RTResolveHitDistance = Graph.CreateTexture(SingleChannelDesc, "RTReflResolvedHitDistance");

			ReflectionsResolveShader::Parameters ResolveParams;
			ResolveParams.Radiance = RTReflectionRadiance;
			ResolveParams.Rays = RTReflectionRays;
			ResolveParams.RayPdf = RTReflectionRayPdf;
			ResolveParams.GBufferNormal = Textures.Front.Normal;
			ResolveParams.GBufferRoughness = Textures.Front.Roughness;
			ResolveParams.GBufferDepth = Textures.Front.Depth;
			ResolveParams.Output = RTResolveResult;
			ResolveParams.OutputHitDistance = RTResolveHitDistance;
			ResolveParams.Constants.Value = {
				.ImageSize = TraceSize,
				._Padding = iVector2(0, 0),
			};

			RenderPassParameters Parameters;

			RenderPassDependencies Dependencies(Graph.Allocator);
			Dependencies.Bind<ReflectionsResolveShader>(ResolveParams);

			Graph.AddPass("RTReflResolve", RenderGraphPassType::Compute, Parameters, Dependencies, [ResolveParams, TraceSize](RenderGraphContext& Context)
			{
				RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterRayTracedReflectionsDenoise, Context);

				ReflectionsResolveShader::Parameters Parameters = ResolveParams;
				Parameters.GPUSceneScene = Context.Scene->SceneBuffer;

				ComputePipeline* Pipeline = GetComputePipeline<ReflectionsResolveShader>(Context, ReflectionsResolveShader::Permutation {});
				Context.CommandBuffer->BindComputePipeline(Pipeline);
			Context.BindComputeParameters<ReflectionsResolveShader>(Pipeline, Parameters);
				Context.DispatchComputePixels(Pipeline, { 8,8,1 }, { TraceSize, 1 });
			});

			if (Resolve)
			{
				ReflectionsResult = RTResolveResult;
			}
			ReflectionsHitDistance = RTResolveHitDistance;
		}

		// Minimal temporal resolve (history + reprojection + neighborhood clamp + sample count)
		if (Temporal)
		{
			Graph.CreateHistoryTexture(&Textures.History.RTReflectionsRadiance, Desc, "RTReflTemporalHistory");
			Graph.CreateHistoryTexture(&Textures.History.RTReflectionsSampleCount, SingleChannelDesc, "RTReflTemporalSampleCountHistory");

			RenderGraphTextureRef RTTemporalResult = Graph.CreateTexture(Desc, "Reflections");
			RenderGraphTextureRef RTTemporalSampleCount = Graph.CreateTexture(SingleChannelDesc, "RTReflTemporalSampleCount");

			Texture2* ReflectionHistory = Textures.History.RTReflectionsRadiance;
			Texture2* ReflectionSampleCountHistory = Textures.History.RTReflectionsSampleCount;

			ReflectionsTemporalShader::Parameters TemporalParams;
			TemporalParams.Current = ReflectionsResult;
			TemporalParams.History = ReflectionHistory;
			TemporalParams.Velocity = Textures.Front.Velocity;
			TemporalParams.Depth = Textures.Front.Depth;
			TemporalParams.DepthHistory = FrontHistory(Textures.History, Textures.History.FrontDepth, Textures.History.Depth, View);
			TemporalParams.HistorySampleCount = ReflectionSampleCountHistory;
			TemporalParams.Rays = RTReflectionRays;
			TemporalParams.ResolvedHitDistance = ReflectionsHitDistance;
			TemporalParams.Normal = Textures.Front.Normal;
			TemporalParams.Roughness = Textures.Front.Roughness;
			TemporalParams.NormalHistory = FrontHistory(Textures.History, Textures.History.FrontNormals, Textures.History.Normals, View);
			TemporalParams.RoughnessHistory = FrontHistory(Textures.History, Textures.History.FrontRoughness, Textures.History.Roughness, View);
			TemporalParams.OutputRadiance = RTTemporalResult;
			TemporalParams.OutputSampleCount = RTTemporalSampleCount;
			TemporalParams.Constants.Value = {
				.Size = TraceSize,
				.MaxSamples = TemporalMaxSamples,
				.Reference = !Reference ? 0 : Averaged ? 1 : 2,
			};

			RenderPassParameters Parameters;
			RenderPassDependencies Dependencies(Graph.Allocator);
			Dependencies.Bind<ReflectionsTemporalShader>(TemporalParams);

			Graph.AddPass("RTReflTemporal", RenderGraphPassType::Compute, Parameters, Dependencies, [TemporalParams, TraceSize](RenderGraphContext& Context)
			{
				RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterRayTracedReflectionsDenoise, Context);

				ReflectionsTemporalShader::Parameters Parameters = TemporalParams;
				Parameters.GPUSceneScene = Context.Scene->SceneBuffer;

				ComputePipeline* Pipeline = GetComputePipeline<ReflectionsTemporalShader>(Context, ReflectionsTemporalShader::Permutation {});
				Context.CommandBuffer->BindComputePipeline(Pipeline);
			Context.BindComputeParameters<ReflectionsTemporalShader>(Pipeline, Parameters);
				Context.DispatchComputePixels(Pipeline, { 8,8,1 }, { TraceSize, 1 });
			});

			Graph.ExtractTexture(RTTemporalResult, &Textures.History.RTReflectionsRadiance);
			Graph.ExtractTexture(RTTemporalSampleCount, &Textures.History.RTReflectionsSampleCount);
			ReflectionsResult = RTTemporalResult;
		}

		Textures.RTReflections = ReflectionsResult;
	}

}
