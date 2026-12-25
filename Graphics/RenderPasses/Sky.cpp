#include "RenderPasses.h"
#include "Graphics/ShaderCache.h"
#include "Core/CVar.h"
#include "Graphics/GPUResources.h"
#include "Profiling/Profiling.h"

namespace Columbus
{

DECLARE_GPU_PROFILING_COUNTER(GpuCounterSky);
IMPLEMENT_GPU_PROFILING_COUNTER("Sky", "RenderGraphGPU", GpuCounterSky);
DECLARE_GPU_PROFILING_COUNTER(GpuCounterClouds);
IMPLEMENT_GPU_PROFILING_COUNTER("Clouds", "RenderGraphGPU", GpuCounterClouds);

// The sky is a model that is worked out per pixel or ray (SkyCommon.hlsli). With clouds (HCloudSettings) it is drawn into
// a map of the upper half of what is around the camera instead, with them in it and without the sun's disc and the stars,
// which are too small for it. All that sees the sky reads that: GPUScene::SkyRadiance.
//
// Clouds are slow, so a map takes many frames, a few rows each (Clouds.hlsl). Meanwhile the last two are seen, one fading
// into the other, each moved by how far the camera and the clouds have gone since: they lie over each other.
//
// Each has a second, small map drawn along with it: what of the sun gets through the clouds, for the ground and the air
// below them. It is of the plane of their flat bottom around the camera; a place finds itself in it along the way to the
// sun, whatever its height. All that the sun lights reads it: GPUScene::CloudShadow.
ConsoleVariable<int> CVar_CloudMapSize("r.Clouds.MapSize", "Pixels along each side of the sky's map, 256 to 4096", 2048);
ConsoleVariable<int> CVar_CloudFrames("r.Clouds.Frames", "Frames a map of the sky takes: fewer cost more and follow the sun and the weather sooner", 128);
ConsoleVariable<int> CVar_CloudSteps("r.Clouds.Steps", "Steps through the clouds, 8 to 128", 12);
ConsoleVariable<int> CVar_CloudLightSteps("r.Clouds.LightSteps", "Steps from there towards the sun, 1 to 16", 4);

struct SkyLutShader
{
	static constexpr const char* Path = "./PrecompiledShaders/SkyLut.csd";

	struct Permutation
	{
	};

	static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder)
	{
	}

	struct Parameters
	{
		ShaderGPUScene    Scene;
		ShaderWriteBuffer SceneBuffer;
	};

	static void Bind(ShaderBinder& Binder, const Parameters& Params)
	{
		Binder.Bind(Params.Scene);
		Binder.Bind(Params.SceneBuffer, 2, 0);
	}
};

struct SkyShader
{
	static constexpr const char* Path = "./PrecompiledShaders/Sky.csd";

	struct Permutation
	{
	};

	static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder)
	{
	}

	struct PipelinePermutation
	{
	};

	static GraphicsPipelineDesc BuildPipelineDesc(const PipelinePermutation& Permutation)
	{
		GraphicsPipelineDesc Desc;
		Desc.Name = "Sky";
		Desc.rasterizerState.Cull = CullMode::No;
		Desc.blendState.RenderTargets = {
			RenderTargetBlendDesc(),
		};
		Desc.depthStencilState.DepthEnable = true;
		Desc.depthStencilState.DepthWriteMask = false;
		Desc.depthStencilState.DepthFunc = ComparisonFunc::GEqual;
		return Desc;
	}

	struct Parameters
	{
		ShaderGPUScene Scene;
	};

	static void Bind(ShaderBinder& Binder, const Parameters& Params)
	{
		Binder.Bind(Params.Scene);
	}
};

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// Clouds

struct CloudParameters
{
	Vector3 Origin;
	u32     FirstRow = 0;
	Vector3 Sun;
	u32     Steps = 1;
	Vector2 Travel;
	u32     LightSteps = 1;
	u32     Frame = 0;
};

struct CloudShader
{
	static constexpr const char* Path = "./PrecompiledShaders/Clouds.csd";

	struct Permutation
	{
		int Pass = 0;
	};

	static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder)
	{
		Builder.Axis("CLOUD_PASS", &Permutation::Pass);
	}

	struct Parameters
	{
		int                  Pass = 0; // CLOUD_PASS: 0 the noise, 1 the map, 2 their shadow
		ShaderGPUScene       Scene;
		ShaderStorageTexture Output;
		ShaderSampledTexture Noise;
		ShaderStaticSampler  Repeat { SamplerDesc::Create<TextureFilter2::Linear, TextureAddressMode::Repeat>() };
		ShaderPushConstants<CloudParameters> Constants { {}, ShaderType::Compute };
	};

	static void Bind(ShaderBinder& Binder, const Parameters& Params)
	{
		Binder.Bind(Params.Scene);
		Binder.Bind(Params.Output, 2, 0);
		if (Params.Pass != 0)
		{
			Binder.Bind(Params.Noise, 2, 1);
			Binder.Bind(Params.Repeat, 2, 2);
			Binder.Bind(Params.Constants);
		}
	}
};

static constexpr u32   CloudNoiseSize   = 128;
static constexpr u32   CloudShadowSize  = 512;
static constexpr float CloudShadowRange = 16000; // metres the map is wide. A pixel is 31: the sun is as wide as 15 at a kilometre and a half
static constexpr float CloudShadowLow   = 0.05f; // the sun is taken to be at least this high, as in Clouds.hlsl

static bool HasClouds(const RenderView& View)
{
	const HCloudSettings& Settings = View.EffectsSettings.Clouds;
	return Settings.EnableClouds && (Settings.Coverage > 0 || Settings.HighClouds > 0);
}

void CreateSkyMaps(RenderGraph& Graph, const RenderView& View)
{
	GPUScene& Scene = *Graph.Scene;
	HSkyMaps& Sky   = Scene.SkyMaps;

	const u32 Size = (u32)Math::Clamp(CVar_CloudMapSize.GetValue(), 256, 4096) & ~7u;
	if (Sky.Noise != nullptr && (!View.EffectsSettings.Clouds.EnableClouds || Sky.Maps[0].Texture->GetDesc().Width != Size))
	{
		Scene.ReleaseSkyMaps(true);
	}
	if (Sky.Noise != nullptr || !HasClouds(View))
	{
		return;
	}

	TextureDesc2 Desc;
	Desc.Usage  = TextureUsage::StorageSampled;
	Desc.Width  = Desc.Height = Size;
	Desc.Format = TextureFormat::RGBA16F;
	for (HSkyMaps::HMap& Map : Sky.Maps)
	{
		Map.Texture = Graph.Device->CreateTexture(Desc);
		Map.Texture->ImportSettings.AddressMode = TextureAddressMode::ClampToEdge;
		Map.Id      = Graph.Device->Resources->AddTexture(Map.Texture);
		Graph.Device->SetDebugName(Map.Texture, "Sky Map");
	}

	Desc.Width  = Desc.Height = CloudShadowSize;
	Desc.Format = TextureFormat::R16F;
	for (HSkyMaps::HMap& Map : Sky.Maps)
	{
		Map.Shadow   = Graph.Device->CreateTexture(Desc);
		Map.Shadow->ImportSettings.AddressMode = TextureAddressMode::ClampToEdge;
		Map.ShadowId = Graph.Device->Resources->AddTexture(Map.Shadow);
		Graph.Device->SetDebugName(Map.Shadow, "Cloud Shadow");
	}

	Desc.Type   = TextureType::Texture3D;
	Desc.Width  = Desc.Height = Desc.Depth = CloudNoiseSize;
	Desc.Format = TextureFormat::RGBA8;
	Sky.Noise = Graph.Device->CreateTexture(Desc);
	Graph.Device->SetDebugName(Sky.Noise, "Cloud Noise");
}

void PrepareClouds(RenderGraph& Graph, const RenderView& View, GPUCloudsCompact& Clouds)
{
	GPUScene& Scene = *Graph.Scene;
	HSkyMaps& Sky   = Scene.SkyMaps;
	Sky.Rows = 0;
	if (Sky.Noise == nullptr || !HasClouds(View))
	{
		Sky.HasMap = false;
		return;
	}

	const HCloudSettings& Settings = View.EffectsSettings.Clouds;
	const float Passed = Sky.Time >= 0 ? Math::Clamp(Scene.Time - Sky.Time, 0.0f, 1.0f) : 0.0f;
	const Vector2 Wind = Scene.Wind.Direction.Length() > 0.5f ? Scene.Wind.Direction : Vector2(1, 0);
	Sky.Time    = Scene.Time;
	Sky.Travel += Wind * (Math::Max(Settings.Speed, 0.0f) * Passed);
	Sky.Churn  += Math::Max(Settings.Churn, 0.0f) * Passed;

	Clouds.Coverage  = Math::Clamp(Settings.Coverage, 0.0f, 1.0f);
	Clouds.Density   = Math::Max(Settings.Density, 0.0f);
	Clouds.Bottom    = Math::Max(Settings.Height, 100.0f);
	Clouds.Thickness = Math::Max(Settings.Thickness, 50.0f);
	Clouds.Size      = Math::Max(Settings.Size, 100.0f);
	Clouds.Detail    = Math::Clamp(Settings.Detail, 0.0f, 1.0f);
	Clouds.High      = Math::Clamp(Settings.HighClouds, 0.0f, 1.0f);
	Clouds.Churn     = Sky.Churn;

	const Vector3 Eye  = View.CameraCur.Pos;
	const Vector3 Sun  = Scene.SunDirection.XYZ().Normalized();
	const int     Size = (int)Sky.Maps[0].Texture->GetDesc().Height;

	// Other views of the frame share what the first one draws
	if (Sky.LastFrame != GFrameNumber || !Sky.HasMap)
	{
		Sky.LastFrame = GFrameNumber;

		// All of it at once when what there is shows somewhere or some time else
		const HSkyMaps::HMap& Last = Sky.Maps[Sky.Newer];
		const bool bAll = !Sky.HasMap || (Eye - Last.Eye).Length() > 2000.0f || Sun.Dot(Last.Sun) < 0.9994f;
		if (bAll)
		{
			Sky.Drawn = (Sky.Newer + 1) % HSkyMaps::Count;
			Sky.Row   = 0;
		}
		else if (Sky.Row >= Size) // done last frame
		{
			Sky.Older = Sky.Newer;
			Sky.Newer = Sky.Drawn;
			Sky.Drawn = 3 - Sky.Older - Sky.Newer;
			Sky.Row   = 0;
		}

		HSkyMaps::HMap& Map = Sky.Maps[Sky.Drawn];
		if (Sky.Row == 0)
		{
			Map.Eye    = Eye;
			Map.Sun    = Sun;
			Map.Travel = Sky.Travel;
		}
		const int Frames = Math::Clamp(CVar_CloudFrames.GetValue(), 1, 512);
		Sky.FirstRow = Sky.Row;
		Sky.Rows     = bAll ? Size : Math::Min(((Size + Frames - 1) / Frames + 7) & ~7, Size - Sky.Row);
		Sky.Row     += Sky.Rows;
		if (bAll)
		{
			Sky.Older  = Sky.Newer = Sky.Drawn;
			Sky.Drawn  = (Sky.Newer + 1) % HSkyMaps::Count;
			Sky.Row    = 0;
			Sky.HasMap = true;
		}
	}

	const auto Shift = [&](const HSkyMaps::HMap& Map) { return Vector2(Eye.X - Map.Eye.X, Eye.Z - Map.Eye.Z) - (Sky.Travel - Map.Travel); };
	const Vector2 Older = Shift(Sky.Maps[Sky.Older]), Newer = Shift(Sky.Maps[Sky.Newer]);
	Clouds.MapShift  = Vector4(Older.X, Older.Y, Newer.X, Newer.Y);
	Clouds.MapHeight = Math::Max(Clouds.Bottom + Clouds.Thickness * 0.3f - Eye.Y, 100.0f);
	Clouds.MapBlend  = Sky.Older == Sky.Newer ? 1.0f : Math::Min((float)Sky.Row / Size, 1.0f);
	Clouds.OlderMap  = Graph.Device->Resources->Slot(Sky.Maps[Sky.Older].Id);
	Clouds.NewerMap  = Graph.Device->Resources->Slot(Sky.Maps[Sky.Newer].Id);

	// Of the sun as it was then: near the horizon the shadows of today's would be somewhere else entirely
	const auto Slope  = [](const HSkyMaps::HMap& Map) { return Vector2(Map.Sun.X, Map.Sun.Z) / Math::Max(Map.Sun.Y, CloudShadowLow); };
	const auto Offset = [&](const HSkyMaps::HMap& Map) { return Vector2(Map.Eye.X, Map.Eye.Z) - Slope(Map) * Map.Eye.Y + (Sky.Travel - Map.Travel); };
	const Vector2 OlderSlope  = Slope(Sky.Maps[Sky.Older]),  NewerSlope  = Slope(Sky.Maps[Sky.Newer]);
	const Vector2 OlderOffset = Offset(Sky.Maps[Sky.Older]), NewerOffset = Offset(Sky.Maps[Sky.Newer]);
	Clouds.ShadowStrength = Math::Clamp(Settings.ShadowStrength, 0.0f, 1.0f);
	Clouds.ShadowRange    = CloudShadowRange;
	Clouds.ShadowSlope    = Vector4(OlderSlope.X, OlderSlope.Y, NewerSlope.X, NewerSlope.Y);
	Clouds.ShadowOffset   = Vector4(OlderOffset.X, OlderOffset.Y, NewerOffset.X, NewerOffset.Y);
	Clouds.OlderShadow    = Graph.Device->Resources->Slot(Sky.Maps[Sky.Older].ShadowId);
	Clouds.NewerShadow    = Graph.Device->Resources->Slot(Sky.Maps[Sky.Newer].ShadowId);
}

void DrawClouds(RenderGraph& Graph)
{
	HSkyMaps& Sky = Graph.Scene->SkyMaps;
	if (Sky.Rows == 0)
	{
		return;
	}
	RENDER_GRAPH_SCOPED_COLOUR(Graph, Atmosphere);

	const auto AddPass = [&](const char* Name, const CloudShader::Parameters& Params, iVector3 GroupSize, iVector3 Size)
	{
		RenderPassDependencies Dependencies(Graph.Allocator);
		Dependencies.Bind<CloudShader>(Params);
		Graph.AddPass(Name, RenderGraphPassType::Compute, {}, Dependencies, [Params, GroupSize, Size](RenderGraphContext& Context)
		{
			RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterClouds, Context);

			ComputePipeline* Pipeline = GetComputePipeline<CloudShader>(Context, { Params.Pass });
			Context.CommandBuffer->BindComputePipeline(Pipeline);
			Context.BindComputeParameters<CloudShader>(Pipeline, Params);
			Context.DispatchComputePixels(Pipeline, GroupSize, Size);

			// The graph doesn't know of these textures: all that sees the sky reads them
			VkMemoryBarrier Barrier{ VK_STRUCTURE_TYPE_MEMORY_BARRIER };
			Barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
			Barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
			vkCmdPipelineBarrier(Context.CommandBuffer->_CmdBuf, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &Barrier, 0, nullptr, 0, nullptr);
		});
	};

	CloudShader::Parameters Params;
	if (!Sky.HasNoise)
	{
		Params.Pass   = 0;
		Params.Output = Sky.Noise;
		AddPass("CloudNoise", Params, iVector3(4, 4, 4), iVector3(CloudNoiseSize, CloudNoiseSize, CloudNoiseSize));
		Sky.HasNoise = true;
	}

	const bool            bAll   = Sky.Row == 0; // drawn at once, and seen already
	const HSkyMaps::HMap& Map    = Sky.Maps[bAll ? Sky.Newer : Sky.Drawn];
	const int             Width  = (int)Map.Texture->GetDesc().Width;
	Params.Pass   = 1;
	Params.Output = Map.Texture;
	Params.Noise  = Sky.Noise;
	Params.Constants.Value = {
		.Origin = Map.Eye, .FirstRow = (u32)Sky.FirstRow, .Sun = Map.Sun, .Steps = (u32)Math::Clamp(CVar_CloudSteps.GetValue(), 8, 128),
		.Travel = Map.Travel, .LightSteps = (u32)Math::Clamp(CVar_CloudLightSteps.GetValue(), 1, 16), .Frame = 0,
	};
	AddPass("Clouds", Params, iVector3(8, 8, 1), iVector3(Width, Sky.Rows, 1));

	// The same part of the shadow's rows
	const int First = Sky.FirstRow * (int)CloudShadowSize / Width;
	const int Last  = ((Sky.FirstRow + Sky.Rows) * (int)CloudShadowSize + Width - 1) / Width;
	Params.Pass   = 2;
	Params.Output = Map.Shadow;
	Params.Constants.Value.FirstRow = (u32)First;
	AddPass("CloudShadow", Params, iVector3(8, 4, 1), iVector3((int)CloudShadowSize, Last - First, 1));
}

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

void RenderPrepareSkyLut(RenderGraph& Graph, RenderView& View, SceneTextures& Textures, DeferredRenderContext& Context)
{
	RENDER_GRAPH_SCOPED_COLOUR(Graph, Atmosphere);
	// essentially a preparation step that just creates a spherical harmonic of the sky for diffuse lookups

	RenderPassParameters Parameters;
	RenderPassDependencies Dependencies(Graph.Allocator);

	SkyLutShader::Parameters SkyParams;
	SkyParams.SceneBuffer = Graph.Scene->SceneBuffer;
	Dependencies.Bind<SkyLutShader>(SkyParams);

	Graph.AddPass("SkyLut", RenderGraphPassType::Compute, Parameters, Dependencies, [SkyParams](RenderGraphContext& Context)
	{
		RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterSky, Context);

		ComputePipeline* Pipeline = GetComputePipeline<SkyLutShader>(Context, SkyLutShader::Permutation {});
		Context.CommandBuffer->BindComputePipeline(Pipeline);
		Context.BindComputeParameters<SkyLutShader>(Pipeline, SkyParams);
		Context.CommandBuffer->Dispatch(1, 1, 1);
	});
}

void RenderDeferredSky(RenderGraph& Graph, RenderView& View, SceneTextures& Textures, DeferredRenderContext& DeferredContext, RenderGraphTextureRef OverTexture)
{
	RENDER_GRAPH_SCOPED_COLOUR(Graph, Atmosphere);
	RenderPassParameters Parameters;
	Parameters.ColorAttachments[0] = RenderPassAttachment{ AttachmentLoadOp::Load, OverTexture };
	Parameters.DepthStencilAttachment = RenderPassAttachment{ AttachmentLoadOp::Load, Textures.GBufferDS, AttachmentClearValue{ {}, 0.0f, 0 } };
	Parameters.ViewportSize = View.RenderSize;

	RenderPassDependencies Dependencies(Graph.Allocator);

	SkyShader::Parameters SkyParams;
	Dependencies.Bind<SkyShader>(SkyParams);

	Graph.AddPass("Sky", RenderGraphPassType::Raster, Parameters, Dependencies, [SkyParams](RenderGraphContext& Context)
	{
		RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterSky, Context);

		GraphicsPipeline* Pipeline = GetGraphicsPipeline<SkyShader>(Context, SkyShader::Permutation {}, SkyShader::PipelinePermutation {});
		Context.CommandBuffer->BindGraphicsPipeline(Pipeline);
		Context.BindGraphicsParameters<SkyShader>(Pipeline, SkyParams);
		Context.CommandBuffer->Draw(3, 1, 0, 0);
	});
}

}
