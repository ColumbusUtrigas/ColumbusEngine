#include "Common/Image/Image.h"
#include "Core/Core.h"
#include "Core/CVar.h"
#include "Graphics/Core/Pipelines.h"
#include "Graphics/Core/Texture.h"
#include "Graphics/Core/Types.h"
#include "Graphics/Core/View.h"
#include "Graphics/GPUResources.h"
#include "Graphics/GPUScene.h"
#include "Graphics/RenderGraph.h"
#include "Graphics/ShaderCache.h"
#include "Graphics/Vulkan/TypeConversions.h"
#include "Profiling/Profiling.h"
#include "RenderPasses.h"
#include "ShaderBytecode/ShaderBytecode.h"

#include <algorithm>
#include <utility>

namespace Columbus
{

	DECLARE_GPU_PROFILING_COUNTER(GpuCounterGBufferPass);
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterThinGBuffer);
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterShadingPass);
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterGBufferOverdrawStats);
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterShadingClassify);
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterTextureFeedback);
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterVBufferMeshes);
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterVBufferFoliage);
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterShadingT0);
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterShadingT0Decals);
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterShadingT0Heavy);
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterShadingT0HeavyDecals);
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterShadingT1);
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterShadingT1Decals);
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterShadingT1Heavy);
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterShadingT1HeavyDecals);
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterShadingT2);
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterShadingT2Decals);
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterShadingT2Heavy);
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterShadingT2HeavyDecals);

	IMPLEMENT_GPU_PROFILING_COUNTER("VBuffer", "RenderGraphGPU", GpuCounterGBufferPass);
	IMPLEMENT_GPU_PROFILING_COUNTER("GBuffer", "RenderGraphGPU", GpuCounterThinGBuffer);
	IMPLEMENT_GPU_PROFILING_COUNTER("Shading pass", "RenderGraphGPU", GpuCounterShadingPass);
	IMPLEMENT_GPU_PROFILING_COUNTER("VBuffer Overdraw Stats", "RenderGraphGPU", GpuCounterGBufferOverdrawStats);
	IMPLEMENT_GPU_PROFILING_COUNTER("Shading Classify", "RenderGraphGPU", GpuCounterShadingClassify);
	IMPLEMENT_GPU_PROFILING_COUNTER("Texture Feedback", "RenderGraphGPU", GpuCounterTextureFeedback);
	IMPLEMENT_GPU_PROFILING_COUNTER("VBuffer Meshes", "RenderGraphGPU", GpuCounterVBufferMeshes);   // within VBuffer
	IMPLEMENT_GPU_PROFILING_COUNTER("VBuffer Foliage", "RenderGraphGPU", GpuCounterVBufferFoliage); // within VBuffer
	// the tier dispatches may overlap on the GPU, so their times can add up to more than the pass
	IMPLEMENT_GPU_PROFILING_COUNTER("Shading T0", "Shading Tiers", GpuCounterShadingT0);
	IMPLEMENT_GPU_PROFILING_COUNTER("Shading T0 Decals", "Shading Tiers", GpuCounterShadingT0Decals);
	IMPLEMENT_GPU_PROFILING_COUNTER("Shading T0 Heavy", "Shading Tiers", GpuCounterShadingT0Heavy);
	IMPLEMENT_GPU_PROFILING_COUNTER("Shading T0 Heavy Decals", "Shading Tiers", GpuCounterShadingT0HeavyDecals);
	IMPLEMENT_GPU_PROFILING_COUNTER("Shading T1", "Shading Tiers", GpuCounterShadingT1);
	IMPLEMENT_GPU_PROFILING_COUNTER("Shading T1 Decals", "Shading Tiers", GpuCounterShadingT1Decals);
	IMPLEMENT_GPU_PROFILING_COUNTER("Shading T1 Heavy", "Shading Tiers", GpuCounterShadingT1Heavy);
	IMPLEMENT_GPU_PROFILING_COUNTER("Shading T1 Heavy Decals", "Shading Tiers", GpuCounterShadingT1HeavyDecals);
	IMPLEMENT_GPU_PROFILING_COUNTER("Shading T2", "Shading Tiers", GpuCounterShadingT2);
	IMPLEMENT_GPU_PROFILING_COUNTER("Shading T2 Decals", "Shading Tiers", GpuCounterShadingT2Decals);
	IMPLEMENT_GPU_PROFILING_COUNTER("Shading T2 Heavy", "Shading Tiers", GpuCounterShadingT2Heavy);
	IMPLEMENT_GPU_PROFILING_COUNTER("Shading T2 Heavy Decals", "Shading Tiers", GpuCounterShadingT2HeavyDecals);

	IMPLEMENT_COUNTING_PROFILING_COUNTER("VBuffer Draws", "VBuffer", CounterGBufferDraws, true);
	IMPLEMENT_COUNTING_PROFILING_COUNTER("VBuffer Triangles", "VBuffer", CounterGBufferTriangles, true);

	extern ConsoleVariable<bool> CVar_RayTracingIrradianceVolumes;

	ConsoleVariable<bool> CVar_GBufferOverdrawStats("r.GBuffer.OverdrawStats",
		"Replay the GBuffer draws counting shaded fragments and quad lanes per pixel (GBufferStats* textures)", false);

	ConsoleVariable<bool> CVar_ShadingClassify("r.Shading.Classify",
		"Sort 8x8 tiles by material tier and heavy lights (area, contact shadowed) and shade each with its own version of the shading pass "
		"(ShadingClassify.hlsl). Off shades the whole screen with the full version", true);

	struct PerObjectParameters
	{
		u32 ObjectId;
	};

	struct FoliageDrawParameters // FOLIAGE in VisibilityBufferPass.hlsl
	{
		u32 Prototype;
		u32 InstanceBase;
	};

	IMPLEMENT_COUNTING_PROFILING_COUNTER("VBuffer Foliage Draws", "VBuffer", CounterGBufferFoliageDraws, true);

	static bool IsTransparentMesh(const SPtr<GPUScene>& Scene, const GPUSceneMesh& Mesh)
	{
		const MaterialShadingMode Mode = Scene->GetShadingMode(Mesh);
		return Mode == MaterialShadingMode::Transparent || Mode == MaterialShadingMode::Refractive;
	}

	// Geometry pass: depth and (instance, triangle) ids, see VisibilityBufferPass.hlsl
	struct VisibilityBufferPassShader
	{
		static constexpr const char* Path = "./PrecompiledShaders/VisibilityBufferPass.csd";

		struct Permutation
		{
			int AlphaMasked   = 0;
			int OverdrawStats = 0;
			int Foliage       = 0;
		};

		static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder)
		{
			Builder.Axis("ALPHA_MASKED", &Permutation::AlphaMasked);
			Builder.Axis("OVERDRAW_STATS", &Permutation::OverdrawStats);
			Builder.Axis("FOLIAGE", &Permutation::Foliage);
		}

		struct PipelinePermutation
		{
			int OverdrawStats = 0;
			int TwoSided      = 0; // Material::TwoSided: no culling
		};

		static GraphicsPipelineDesc BuildPipelineDesc(const PipelinePermutation& Permutation)
		{
			GraphicsPipelineDesc Desc;
			Desc.Name = Permutation.TwoSided ? "VisibilityBufferPassTwoSided" : "VisibilityBufferPass";
			Desc.rasterizerState.Cull = Permutation.TwoSided ? CullMode::No : CullMode::Front;

			if (Permutation.OverdrawStats != 0)
			{
				// Counts into storage textures; the one colour target only sizes the pass.
				Desc.blendState.RenderTargets = { RenderTargetBlendDesc { .RenderTargetWriteMask = 0 } };
				Desc.depthStencilState.DepthEnable    = false;
				Desc.depthStencilState.DepthWriteMask = false;
				return Desc;
			}

			Desc.blendState.RenderTargets = { RenderTargetBlendDesc() };
			return Desc;
		}

		struct Parameters
		{
			ShaderGPUScene       Scene;
			ShaderStorageTexture StatsDepth;
			ShaderStorageTexture StatsShaded;
			ShaderStorageTexture StatsQuadLanes;
			ShaderStorageTexture StatsWritten;
		};

		static void Bind(ShaderBinder& Binder, const Parameters& Params)
		{
			Binder.Bind(Params.Scene);
			if (Params.StatsDepth.Ref != -1)
			{
				Binder.Bind(Params.StatsDepth, 2, 0);
				Binder.Bind(Params.StatsShaded, 2, 1);
				Binder.Bind(Params.StatsQuadLanes, 2, 2);
				Binder.Bind(Params.StatsWritten, 2, 3);
			}
		}
	}; // VisibilityBufferPassShader

	struct ThinGBufferConstants
	{
		u32 Size[2];
	};

	// Thin GBuffer resolve, see ThinGBuffer.hlsl
	struct ThinGBufferShader
	{
		static constexpr const char* Path = "./PrecompiledShaders/ThinGBuffer.csd";

		struct Permutation
		{
			int GeometricNormals = 0;
		};

		static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder)
		{
			Builder.Axis("GEOMETRIC_NORMALS", &Permutation::GeometricNormals);
		}

		struct Parameters
		{
			ShaderGPUScene       Scene;
			ShaderSampledTexture VisBuffer;
			ShaderStorageTexture Normal;
			ShaderStorageTexture Roughness;
			ShaderStorageTexture Velocity;
			ShaderStorageTexture GeometricNormal; // bound with GEOMETRIC_NORMALS
			ShaderReadBuffer     Decals;
			ShaderReadBuffer     DecalTiles;
			ShaderPushConstants<ThinGBufferConstants> Constants { {}, ShaderType::Compute };
		};

		static void Bind(ShaderBinder& Binder, const Parameters& Params)
		{
			Binder.Bind(Params.Scene);
			Binder.Bind(Params.VisBuffer, 2, 0);
			Binder.Bind(Params.Normal, 2, 1);
			Binder.Bind(Params.Roughness, 2, 2);
			Binder.Bind(Params.Velocity, 2, 3);
			if (Params.GeometricNormal.Ref != -1)
			{
				Binder.Bind(Params.GeometricNormal, 2, 4);
			}
			Binder.Bind(Params.Decals, 2, 5);
			Binder.Bind(Params.DecalTiles, 2, 6);
			Binder.Bind(Params.Constants);
		}
	}; // ThinGBufferShader

	// Matches SHADING_DEBUG_* in ShadingPass.hlsl
	enum class EShadingPassDebug : u32
	{
		None            = 0,
		Albedo          = 1,
		Metallic        = 2,
		LightmapDensity = 3,
		LightmapDiffuse = 4,
		MaterialAO      = 5,
		ShadingTiles    = 6,
	};

	static EShadingPassDebug GetShadingPassDebug(EDeferredRenderVisualisationMode Mode)
	{
		switch (Mode)
		{
		case EDeferredRenderVisualisationMode::GBufferOverview:
		case EDeferredRenderVisualisationMode::GBufferAlbedo:   return EShadingPassDebug::Albedo;
		case EDeferredRenderVisualisationMode::GBufferMetallic: return EShadingPassDebug::Metallic;
		case EDeferredRenderVisualisationMode::LightmapDensity: return EShadingPassDebug::LightmapDensity;
		case EDeferredRenderVisualisationMode::LightmapDiffuse: return EShadingPassDebug::LightmapDiffuse;
		case EDeferredRenderVisualisationMode::MaterialAO:      return EShadingPassDebug::MaterialAO;
		case EDeferredRenderVisualisationMode::ShadingTiles:    return EShadingPassDebug::ShadingTiles;
		default:                                                return EShadingPassDebug::None;
		}
	}

	struct ShadingPassConstants
	{
		u32 DebugMode; // EShadingPassDebug
		u32 TileListOffset = ~0u; // in ShadingTiles; ~0u: the dispatch covers the screen
		u32 Bin = ~0u;            // for the ShadingTiles view
	};

	// Tile classification, mirrored in ShadingTiles.hlsli
	static constexpr u32 ShadingTileSize   = 8;
	static constexpr u32 ShadingBinCount   = 12; // 3 tiers, with and without heavy lights, with and without decals
	static constexpr u32 ShadingArgsStride = 3 * sizeof(u32);

	// Texture streaming feedback of the visible surfaces, see TextureFeedback.hlsl
	struct TextureFeedbackShader
	{
		static constexpr const char* Path = "./PrecompiledShaders/TextureFeedback.csd";

		struct Permutation {};
		static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder) {}

		struct Parameters
		{
			ShaderGPUScene       Scene;
			ShaderSampledTexture VisBuffer;
			ShaderReadBuffer     Decals;
			ShaderReadBuffer     DecalTiles;
		};

		static void Bind(ShaderBinder& Binder, const Parameters& Params)
		{
			Binder.Bind(Params.Scene);
			Binder.Bind(Params.VisBuffer, 2, 0);
			Binder.Bind(Params.Decals, 2, 1);
			Binder.Bind(Params.DecalTiles, 2, 2);
		}
	};

	struct ShadingClassifyShader
	{
		static constexpr const char* Path = "./PrecompiledShaders/ShadingClassify.csd";

		struct Permutation
		{
			int UseTiledLights = 1;
		};

		static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder)
		{
			Builder.Axis("USE_TILED_LIGHTS", &Permutation::UseTiledLights);
		}

		struct Parameters
		{
			ShaderGPUScene       Scene;
			ShaderSampledTexture VisBuffer;
			ShaderReadBuffer     LightTiles;
			ShaderWriteBuffer    Tiles;
			ShaderWriteBuffer    Args;
			ShaderReadBuffer     Decals;
			ShaderReadBuffer     DecalTiles;
		};

		static void Bind(ShaderBinder& Binder, const Parameters& Params)
		{
			Binder.Bind(Params.Scene);
			Binder.Bind(Params.VisBuffer, 2, 0);
			if (Params.LightTiles.Ref != -1)
			{
				Binder.Bind(Params.LightTiles, 2, 1);
			}
			Binder.Bind(Params.Tiles, 2, 2);
			Binder.Bind(Params.Args, 2, 3);
			Binder.Bind(Params.Decals, 2, 4);
			Binder.Bind(Params.DecalTiles, 2, 5);
		}
	};

	// The shading pass, see ShadingPass.hlsl
	struct ShadingPassShader
	{
		static constexpr const char* Path = "./PrecompiledShaders/ShadingPass.csd";

		struct Permutation
		{
			int UseTiledLights = 1;
			int ShadingTier    = 2; // features compiled in, see ShadingPass.hlsl
			int HeavyLights    = 1; // area lights and local contact shadows
			int Decals         = 1;
		};

		static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder)
		{
			Builder.Axis("USE_TILED_LIGHTS", &Permutation::UseTiledLights);
			Builder.Axis("SHADING_TIER", &Permutation::ShadingTier);
			Builder.Axis("HEAVY_LIGHTS", &Permutation::HeavyLights);
			Builder.Axis("DECALS", &Permutation::Decals);
		}

		struct Parameters
		{
			ShaderGPUScene       Scene;
			ShaderSampledTexture VisBuffer;
			ShaderSampledTexture GBufferDepth { TextureBindingFlags::AspectDepth };
			ShaderSampledTexture GBufferReflections;
			ShaderSampledTexture GBufferGI;
			ShaderStorageTexture LightingOutput;
			ShaderStorageTexture MaterialDebugOutput;

			ShaderSampledTexture LTC1;
			ShaderSampledTexture LTC2;
			ShaderStaticSampler  LTCSampler;
			ShaderReadBuffer     Decals;
			ShaderReadBuffer     DecalTiles;
			ShaderReadBuffer     LightTiles;
			ShaderSampledTexture GlintNoise;
			ShaderReadBuffer     ShadingTiles;
			ShaderSampledTexture ContactShadowsSun;

			ReflectionCaptures::ShaderResources ReflectionCaptures;

			ShaderArray<ShaderReadStorageTexture> ShadowTextures;
			ShaderReadBuffer                      ShadowViews;
			ShaderStaticSampler                   ShadowSampler;
			ShaderArray<ShaderSampledTexture>     ShadowAtlases;

			ShaderPushConstants<ShadingPassConstants> Constants { {}, ShaderType::Compute };
		};

		static void Bind(ShaderBinder& Binder, const Parameters& Params)
		{
			Binder.Bind(Params.Scene);
			Binder.Bind(Params.VisBuffer, 2, 0);
			Binder.Bind(Params.GBufferDepth, 2, 1);
			Binder.Bind(Params.GBufferReflections, 2, 2);
			Binder.Bind(Params.GBufferGI, 2, 3);
			Binder.Bind(Params.LightingOutput, 2, 4);
			Binder.Bind(Params.MaterialDebugOutput, 2, 5);
			Binder.Bind(Params.LTC1, 2, 6);
			Binder.Bind(Params.LTC2, 2, 7);
			Binder.Bind(Params.LTCSampler, 2, 8);
			Binder.Bind(Params.Decals, 2, 9);
			Binder.Bind(Params.DecalTiles, 2, 14);

			if (Params.LightTiles.Ref != -1)
			{
				Binder.Bind(Params.LightTiles, 2, 10);
			}
			Binder.Bind(Params.GlintNoise, 2, 11);
			Binder.Bind(Params.ShadingTiles, 2, 12);
			Binder.Bind(Params.ContactShadowsSun, 2, 13);

			Binder.Bind(Params.ShadowTextures, 3, 0);
			ReflectionCaptures::BindReflectionCaptureResources(Binder, Params.ReflectionCaptures, 4);
			Binder.Bind(Params.ShadowViews, 5, 0);
			Binder.Bind(Params.ShadowSampler, 5, 1);
			Binder.Bind(Params.ShadowAtlases, 5, 2);
			Binder.Bind(Params.Constants);
		}
	}; // ShadingPassShader

	SceneTextures CreateSceneTextures(RenderGraph& Graph, const RenderView& View, HistorySceneTextures& History)
	{
		TextureDesc2 CommonDesc;
		CommonDesc.Usage  = TextureUsage::StorageSampled; // thin GBuffer, written by its compute resolve
		CommonDesc.Width  = View.RenderSize.X;
		CommonDesc.Height = View.RenderSize.Y;

		TextureDesc2 VisBufferDesc = CommonDesc;
		TextureDesc2 DSDesc        = CommonDesc;
		TextureDesc2 NormalDesc    = CommonDesc;
		TextureDesc2 RoughnessDesc = CommonDesc;
		TextureDesc2 VelocityDesc  = CommonDesc;

		VisBufferDesc.Usage   = TextureUsage::RenderTargetColor;
		VisBufferDesc.Format  = TextureFormat::RG32UInt;
		DSDesc.Usage          = TextureUsage::RenderTargetDepth;
		DSDesc.Format         = TextureFormat::Depth32F;
		NormalDesc.Format     = TextureFormat::RG16F;
		RoughnessDesc.Format  = TextureFormat::R8;
		VelocityDesc.Format   = TextureFormat::RGBA16F;

		SceneTextures Result { .History = History };
		Result.VisBuffer        = Graph.CreateTexture(VisBufferDesc, "VisBuffer");
		Result.GBufferDS        = Graph.CreateTexture(DSDesc, "GBufferDS");
		Result.GBufferNormal    = Graph.CreateTexture(NormalDesc, "GBufferNormal");
		Result.GBufferRoughness = Graph.CreateTexture(RoughnessDesc, "GBufferRoughness");
		Result.Velocity         = Graph.CreateTexture(VelocityDesc, "Velocity");

		// Written by the shading pass only for the material debug views, see GetShadingPassDebug
		TextureDesc2 MaterialDebugDesc = CommonDesc;
		MaterialDebugDesc.Format = TextureFormat::RGBA16F;
		if (GetShadingPassDebug(View.DeferredSettings.VisualisationMode) == EShadingPassDebug::None)
		{
			MaterialDebugDesc.Width = MaterialDebugDesc.Height = 1;
		}
		Result.MaterialDebug = Graph.CreateTexture(MaterialDebugDesc, "MaterialDebug");

		if (View.DeferredSettings.GlobalIlluminationMode == EDeferredGlobalIlluminationMode::RTGI)
		{
			Result.GBufferGeometricNormal = History.RTGI_History.PrepareGeometryTarget(Graph, View.RenderSize, View.DeferredSettings.RTGIUseDenoiser);
		}

		// history textures
		Graph.CreateHistoryTexture(&Result.History.Depth, DSDesc, "GBufferDS History");
		Graph.CreateHistoryTexture(&Result.History.Normals, NormalDesc, "GBufferNormal History");
		Graph.CreateHistoryTexture(&Result.History.Roughness, RoughnessDesc, "GBufferRoughness History");

		return Result;
	}

	void ExtractHistorySceneTextures(RenderGraph& Graph, const RenderView& View, const SceneTextures& Textures, HistorySceneTextures& HistoryTextures)
	{
		Graph.ExtractTexture(Textures.GBufferDS, &HistoryTextures.Depth);
		Graph.ExtractTexture(Textures.GBufferRoughness, &HistoryTextures.Roughness);
		Graph.ExtractTexture(Textures.GBufferNormal, &HistoryTextures.Normals);
	}

	void HistorySceneTextures::Destroy(SPtr<DeviceVulkan> Device)
	{
		Device->DestroyTexture(Depth);
		Device->DestroyTexture(Roughness);
		Device->DestroyTexture(Normals);
		Device->DestroyTexture(VolumetricFogFroxels);
		Device->DestroyTexture(TAAHistory);
		Device->DestroyTexture(RTReflectionsRadiance);
		Device->DestroyTexture(RTReflectionsAverageRadiance);
		Device->DestroyTexture(RTReflectionsVariance);
		Device->DestroyTexture(RTReflectionsSampleCount);
		RTGI_History.Destroy(Device);
		Depth = nullptr;
		Roughness = nullptr;
		Normals = nullptr;
		VolumetricFogFroxels = nullptr;
		TAAHistory = nullptr;
		RTReflectionsRadiance = nullptr;
		RTReflectionsAverageRadiance = nullptr;
		RTReflectionsVariance = nullptr;
		RTReflectionsSampleCount = nullptr;
	}

	// Draws the opaque and masked meshes in scene order, indexed, switching pipeline only when coverage changes.
	template <typename GetPipelineFn, typename BindPipelineFn>
	static void DrawGBufferMeshes(RenderGraphContext& Context, GetPipelineFn&& GetPipeline, BindPipelineFn&& BindPipeline)
	{
		GraphicsPipeline* Pipelines[2][2] = {}; // [alpha masked][two-sided]
		GraphicsPipeline* BoundPipeline = nullptr;

		u64 Draws     = 0;
		u64 Triangles = 0;

		for (int i = 0; i < Context.Scene->Meshes.Size(); i++)
		{
			const GPUSceneMesh& Mesh = Context.Scene->Meshes.Data()[i];

			if (IsTransparentMesh(Context.Scene, Mesh))
			{
				continue;
			}

			const GPUMaterialCompact* Material = Context.Device->Resources->GetMaterial(Mesh.MaterialId);
			const int          AlphaMasked = Context.Scene->GetShadingMode(Mesh) == MaterialShadingMode::Masked ? 1 : 0;
			const int          TwoSided    = Material != nullptr && (Material->Flags & GPUMATERIAL_FLAG_TWO_SIDED) != 0 ? 1 : 0;
			GraphicsPipeline*& Pipeline    = Pipelines[AlphaMasked][TwoSided];
			if (!Pipeline)
			{
				Pipeline = GetPipeline(AlphaMasked, TwoSided);
			}
			if (Pipeline != BoundPipeline)
			{
				BindPipeline(Pipeline);
				BoundPipeline = Pipeline;
			}

			PerObjectParameters Parameters;
			Parameters.ObjectId = (u32)i;
			Context.CommandBuffer->PushConstantsGraphics(Pipeline, ShaderType::Vertex, 0, sizeof(Parameters), &Parameters);

			Context.CommandBuffer->BindIndexBuffer(Mesh.MeshResource->Indices, 0);
			Context.CommandBuffer->DrawIndexed(Mesh.MeshResource->IndicesCount, 1, 0, 0, 0);

			Draws++;
			Triangles += Mesh.MeshResource->IndicesCount / 3;
		}

		SetProfilingCount(CounterGBufferDraws, Draws);
		SetProfilingCount(CounterGBufferTriangles, Triangles);
	}

	// Procedural foliage, after the meshes: one indexed indirect instanced draw per prototype, see RenderFoliage
	template <typename GetPipelineFn, typename BindPipelineFn>
	static void DrawFoliage(RenderGraphContext& Context, const FoliageFrameRG& Foliage, GetPipelineFn&& GetPipeline, BindPipelineFn&& BindPipeline)
	{
		if (Foliage.Args == -1)
		{
			SetProfilingCount(CounterGBufferFoliageDraws, 0);
			return;
		}

		const GPUFoliageFrame& Frame = Context.Scene->FoliageFrame;
		const Buffer* Args = Context.GetRenderGraphBuffer(Foliage.Args).get();
		GraphicsPipeline* Pipelines[2][2] = {};
		GraphicsPipeline* BoundPipeline = nullptr;

		for (size_t i = 0; i < Frame.Draws.size(); i++)
		{
			const GPUFoliageDraw& Draw = Frame.Draws[i];
			GraphicsPipeline*& Pipeline = Pipelines[Draw.AlphaMasked][Draw.TwoSided];
			if (!Pipeline)
				Pipeline = GetPipeline(Draw.AlphaMasked, Draw.TwoSided);
			if (Pipeline != BoundPipeline)
			{
				BindPipeline(Pipeline);
				BoundPipeline = Pipeline;
			}

			const FoliageDrawParameters Parameters{ Draw.Prototype, Draw.InstanceBase };
			Context.CommandBuffer->PushConstantsGraphics(Pipeline, ShaderType::Vertex, 0, sizeof(Parameters), &Parameters);
			Context.CommandBuffer->BindIndexBuffer(Draw.Resource->Indices, 0);
			Context.CommandBuffer->DrawIndexedIndirect(Args, i * 20, 1, 20);
		}

		SetProfilingCount(CounterGBufferFoliageDraws, Frame.Draws.size());
	}

	// What reads the foliage instances (vertex here, surface rebuilds in later compute passes) waits
	// for the generate pass at this pass's barrier
	static void AddFoliageDependencies(RenderPassDependencies& Dependencies, const FoliageFrameRG& Foliage)
	{
		if (Foliage.Args == -1)
			return;
		Dependencies.ReadBuffer(Foliage.Args, VK_ACCESS_INDIRECT_COMMAND_READ_BIT, VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT);
		Dependencies.ReadBuffer(Foliage.Instances, VK_ACCESS_SHADER_READ_BIT,
			VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
	}

	static void RenderVisibilityBufferPass(RenderGraph& Graph, const RenderView& View, SceneTextures& Textures, const FoliageFrameRG& Foliage)
	{
		RenderPassParameters Parameters;
		Parameters.ColorAttachments[0]    = RenderPassAttachment{ AttachmentLoadOp::Clear, Textures.VisBuffer };
		Parameters.DepthStencilAttachment = RenderPassAttachment{ AttachmentLoadOp::Clear, Textures.GBufferDS, AttachmentClearValue{ {}, 0.0f, 0 } };
		Parameters.ViewportSize           = View.RenderSize;

		RenderPassDependencies Dependencies(Graph.Allocator);

		AddFoliageDependencies(Dependencies, Foliage);

		Graph.AddPass("VisibilityBufferPass", RenderGraphPassType::Raster, Parameters, Dependencies, [Foliage](RenderGraphContext& Context)
		{
			RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterGBufferPass, Context);

			VisibilityBufferPassShader::Parameters PassParams;
			auto Bind = [&](GraphicsPipeline* Pipeline)
			{
				Context.CommandBuffer->BindGraphicsPipeline(Pipeline);
				Context.BindGraphicsParameters<VisibilityBufferPassShader>(Pipeline, PassParams);
			};

			{
				RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterVBufferMeshes, Context);
				DrawGBufferMeshes(Context,
					[&](int AlphaMasked, int TwoSided)
					{
						return GetGraphicsPipeline<VisibilityBufferPassShader>(Context, { AlphaMasked, 0, 0 }, { 0, TwoSided });
					}, Bind);
			}

			if (Foliage.Args != -1)
			{
				RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterVBufferFoliage, Context);
				DrawFoliage(Context, Foliage,
					[&](int AlphaMasked, int TwoSided)
					{
						return GetGraphicsPipeline<VisibilityBufferPassShader>(Context, { AlphaMasked, 0, 1 }, { 0, TwoSided });
					}, Bind);
			}
			else
			{
				SetProfilingCount(CounterGBufferFoliageDraws, 0);
			}
		});
	}

	// After the decal tiles (PrepareTiledLights): decals change the reflection lobe
	void RenderThinGBuffer(RenderGraph& Graph, const RenderView& View, SceneTextures& Textures, const DeferredRenderContext& DeferredContext)
	{
		ThinGBufferShader::Parameters Params;
		Params.VisBuffer = Textures.VisBuffer;
		Params.Decals     = Graph.Scene->DecalsBuffers;
		Params.DecalTiles = DeferredContext.DecalTiles;
		Params.Normal    = Textures.GBufferNormal;
		Params.Roughness = Textures.GBufferRoughness;
		Params.Velocity  = Textures.Velocity;
		if (Textures.GBufferGeometricNormal >= 0)
		{
			Params.GeometricNormal = Textures.GBufferGeometricNormal;
		}
		Params.Constants.Value.Size[0] = (u32)View.RenderSize.X;
		Params.Constants.Value.Size[1] = (u32)View.RenderSize.Y;

		RenderPassDependencies Dependencies(Graph.Allocator);
		Dependencies.Bind<ThinGBufferShader>(Params);

		Graph.AddPass("ThinGBuffer", RenderGraphPassType::Compute, {}, Dependencies, [View, Params](RenderGraphContext& Context)
		{
			RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterThinGBuffer, Context);

			ComputePipeline* Pipeline = GetComputePipeline<ThinGBufferShader>(Context, { Params.GeometricNormal.Ref != -1 ? 1 : 0 });
			Context.CommandBuffer->BindComputePipeline(Pipeline);
			Context.BindComputeParameters<ThinGBufferShader>(Pipeline, Params);

			const iVector2 GroupCount = (View.RenderSize + iVector2(7)) / iVector2(8);
			Context.CommandBuffer->Dispatch((u32)GroupCount.X, (u32)GroupCount.Y, 1);
		});
	}

	// Debug replay of the GBuffer draws, see OVERDRAW_STATS in VisibilityBufferPass.hlsl
	static void RenderGBufferOverdrawStats(RenderGraph& Graph, const RenderView& View, const FoliageFrameRG& Foliage)
	{
		TextureDesc2 StatsDesc {
			.Usage  = TextureUsage::StorageSampled,
			.Width  = (u32)View.RenderSize.X,
			.Height = (u32)View.RenderSize.Y,
			.Format = TextureFormat::R32UInt,
		};

		VisibilityBufferPassShader::Parameters PassParams;
		PassParams.StatsDepth     = Graph.CreateTexture(StatsDesc, "GBufferStatsDepth");
		PassParams.StatsShaded    = Graph.CreateTexture(StatsDesc, "GBufferStatsShaded");
		PassParams.StatsQuadLanes = Graph.CreateTexture(StatsDesc, "GBufferStatsQuadLanes");
		PassParams.StatsWritten   = Graph.CreateTexture(StatsDesc, "GBufferStatsWritten");

		ShaderMemsetTexture(Graph, PassParams.StatsDepth.Ref, Vector4(0));
		ShaderMemsetTexture(Graph, PassParams.StatsShaded.Ref, Vector4(0));
		ShaderMemsetTexture(Graph, PassParams.StatsQuadLanes.Ref, Vector4(0));
		ShaderMemsetTexture(Graph, PassParams.StatsWritten.Ref, Vector4(0));

		TextureDesc2 DummyDesc {
			.Usage  = TextureUsage::RenderTargetColor,
			.Width  = (u32)View.RenderSize.X,
			.Height = (u32)View.RenderSize.Y,
			.Format = TextureFormat::R8,
		};

		RenderPassParameters Parameters;
		Parameters.ColorAttachments[0] = RenderPassAttachment{ AttachmentLoadOp::DontCare, Graph.CreateTexture(DummyDesc, "GBufferStatsTarget") };
		Parameters.ViewportSize = View.RenderSize;

		RenderPassDependencies Dependencies(Graph.Allocator);
		Dependencies.Bind<VisibilityBufferPassShader>(PassParams);
		AddFoliageDependencies(Dependencies, Foliage);

		Graph.AddPass("GBufferOverdrawStats", RenderGraphPassType::Raster, Parameters, Dependencies, [PassParams, Foliage](RenderGraphContext& Context)
		{
			RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterGBufferOverdrawStats, Context);

			// Allocate the stats set once per pipeline, not on every opaque/masked switch: the
			// pipelines have the same layout, so a set bound with one stays valid for the others.
			GraphicsPipeline* ParametersBound[4] = {};
			auto Bind = [&](GraphicsPipeline* Pipeline)
			{
				Context.CommandBuffer->BindGraphicsPipeline(Pipeline);
				for (GraphicsPipeline*& Bound : ParametersBound)
				{
					if (Bound == Pipeline)
						return;
					if (Bound == nullptr)
					{
						Context.BindGraphicsParameters<VisibilityBufferPassShader>(Pipeline, PassParams);
						Bound = Pipeline;
						return;
					}
				}
				Context.BindGraphicsParameters<VisibilityBufferPassShader>(Pipeline, PassParams);
			};

			DrawGBufferMeshes(Context,
				[&](int AlphaMasked, int TwoSided)
				{
					return GetGraphicsPipeline<VisibilityBufferPassShader>(Context, { AlphaMasked, 1, 0 }, { 1, TwoSided });
				}, Bind);

			DrawFoliage(Context, Foliage,
				[&](int AlphaMasked, int TwoSided)
				{
					return GetGraphicsPipeline<VisibilityBufferPassShader>(Context, { AlphaMasked, 1, 1 }, { 1, TwoSided });
				}, Bind);
		});
	}

	void RenderGBufferPass(RenderGraph& Graph, const RenderView& View, SceneTextures& Textures)
	{
		const FoliageFrameRG Foliage = RenderFoliage(Graph, View);

		RenderVisibilityBufferPass(Graph, View, Textures, Foliage);

		if (CVar_GBufferOverdrawStats.GetValue())
		{
			RenderGBufferOverdrawStats(Graph, View, Foliage);
		}
	}

	struct ShadingTileLists
	{
		RenderGraphBufferRef Tiles = -1; // ShadingBinCount lists of Capacity packed tiles
		RenderGraphBufferRef Args  = -1; // a VkDispatchIndirectCommand per bin; -1 when not classified
		u32 Capacity = 0;
	};

	// Sorts the screen's tiles into the shading pass versions, see ShadingClassify.hlsl. When off,
	// returns a placeholder list (the shading pass declares it either way) and no arguments.
	static ShadingTileLists ClassifyShadingTiles(RenderGraph& Graph, const RenderView& View, const SceneTextures& Textures, const DeferredRenderContext& DeferredContext)
	{
		ShadingTileLists Lists;

		if (!CVar_ShadingClassify.GetValue())
		{
			Lists.Tiles = Graph.CreateBuffer(BufferDesc(16, BufferType::UAV), "ShadingTilesUnused");

			RenderPassDependencies Dependencies(Graph.Allocator);
			Dependencies.WriteBuffer(Lists.Tiles, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
			Graph.AddPass("ClearShadingTilesUnused", RenderGraphPassType::Compute, {}, Dependencies, [Tiles = Lists.Tiles](RenderGraphContext& Context)
			{
				Context.CommandBuffer->MemsetBuffer(Context.GetRenderGraphBuffer(Tiles).get(), 0, 16, 0);
			});
			return Lists;
		}

		const iVector2 TileCount = (View.RenderSize + int(ShadingTileSize - 1)) / int(ShadingTileSize);
		Lists.Capacity = u32(TileCount.X) * u32(TileCount.Y);
		Lists.Tiles    = Graph.CreateBuffer(BufferDesc(u64(Lists.Capacity) * ShadingBinCount * sizeof(u32), BufferType::UAV), "ShadingTiles");
		Lists.Args     = Graph.CreateBuffer(BufferDesc(ShadingBinCount * ShadingArgsStride, BufferType::IndirectArgs), "ShadingArgs");

		{
			RenderPassDependencies Dependencies(Graph.Allocator);
			Dependencies.WriteBuffer(Lists.Args, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);

			Graph.AddPass("ClearShadingArgs", RenderGraphPassType::Compute, {}, Dependencies, [Args = Lists.Args](RenderGraphContext& Context)
			{
				Context.CommandBuffer->MemsetBuffer(Context.GetRenderGraphBuffer(Args).get(), 0, ShadingBinCount * ShadingArgsStride, 0);
			});
		}

		ShadingClassifyShader::Parameters Params;
		Params.VisBuffer  = Textures.VisBuffer;
		Params.LightTiles = DeferredContext.LightTiles;
		Params.Tiles      = Lists.Tiles;
		Params.Args       = Lists.Args;
		Params.Decals     = Graph.Scene->DecalsBuffers;
		Params.DecalTiles = DeferredContext.DecalTiles;

		RenderPassDependencies Dependencies(Graph.Allocator);
		Dependencies.Bind<ShadingClassifyShader>(Params);

		Graph.AddPass("ShadingClassify", RenderGraphPassType::Compute, {}, Dependencies, [Params, TileCount](RenderGraphContext& Context)
		{
			RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterShadingClassify, Context);

			ComputePipeline* Pipeline = GetComputePipeline<ShadingClassifyShader>(Context, { Params.LightTiles.Ref != -1 ? 1 : 0 });
			Context.CommandBuffer->BindComputePipeline(Pipeline);
			Context.BindComputeParameters<ShadingClassifyShader>(Pipeline, Params);
			Context.CommandBuffer->Dispatch(u32(TileCount.X), u32(TileCount.Y), 1);
		});

		return Lists;
	}

	// A thread per 4x4 block, for the block's pixel of this frame's feedback rotation; the shader
	// returns at once when the feedback is off (GPUSceneCompact.TextureFeedbackAnisotropy == 0).
	static void RenderTextureFeedback(RenderGraph& Graph, const RenderView& View, const SceneTextures& Textures, const DeferredRenderContext& DeferredContext)
	{
		TextureFeedbackShader::Parameters Params;
		Params.VisBuffer  = Textures.VisBuffer;
		Params.Decals     = Graph.Scene->DecalsBuffers;
		Params.DecalTiles = DeferredContext.DecalTiles;

		RenderPassDependencies Dependencies(Graph.Allocator);
		Dependencies.Bind<TextureFeedbackShader>(Params);

		const iVector2 Groups = (View.RenderSize + 31) / 32;
		Graph.AddPass("TextureFeedback", RenderGraphPassType::Compute, {}, Dependencies, [Params, Groups](RenderGraphContext& Context)
		{
			RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterTextureFeedback, Context);

			ComputePipeline* Pipeline = GetComputePipeline<TextureFeedbackShader>(Context, {});
			Context.CommandBuffer->BindComputePipeline(Pipeline);
			Context.BindComputeParameters<TextureFeedbackShader>(Pipeline, Params);
			Context.CommandBuffer->Dispatch(u32(Groups.X), u32(Groups.Y), 1);
		});
	}

	RenderGraphTextureRef RenderShadingPass(RenderGraph& Graph, const RenderView& View, const SceneTextures& Textures, DeferredRenderContext& DeferredContext)
	{
		static constexpr uint32_t MaxShadowTextures = RTShadowMaskDescriptorCount;

		TextureDesc2 Desc {
			.Usage = TextureUsage::StorageSampled | TextureUsage::RenderTargetColor,
			.Width = (uint32)View.RenderSize.X,
			.Height = (uint32)View.RenderSize.Y,
			.Format = TextureFormat::RGBA16F,
		};

		static const iVector2 GroupSize { 8, 8 };

		RenderGraphTextureRef LightingTexture = Graph.CreateTexture(Desc, "Lighting");


		RenderPassParameters Parameters;

		RenderPassDependencies Dependencies(Graph.Allocator);

		struct DeferredLightingPassData
		{
			DeferredLightingPassData(RenderGraphAllocator& Allocator) : ShadowTextures(Allocator), ShadowAtlases(Allocator)
			{
			}

			ShadingPassShader::Parameters Params;
			ReflectionCaptures::Prepared       ReflectionCaptures;

			RenderGraphDynamicArray<ShaderReadStorageTexture> ShadowTextures;
			RenderGraphDynamicArray<ShaderSampledTexture>     ShadowAtlases;

			uint32_t ShadowTextureCount = 0;
		};

		DeferredLightingPassData PassData(Graph.Allocator);
		PassData.ReflectionCaptures = DeferredContext.BakedLighting.ReflectionCaptures;
		PassData.Params.VisBuffer                = Textures.VisBuffer;
		PassData.Params.GBufferDepth             = Textures.GBufferDS;
		PassData.Params.GBufferReflections       = Textures.RTReflections;
		PassData.Params.GBufferGI                = Textures.RTGI;
		PassData.Params.LightingOutput           = LightingTexture;
		PassData.Params.MaterialDebugOutput      = Textures.MaterialDebug;
		PassData.Params.Decals                   = Graph.Scene->DecalsBuffers;
		PassData.Params.DecalTiles               = DeferredContext.DecalTiles;
		PassData.Params.LightTiles               = DeferredContext.LightTiles;
		PassData.Params.Constants.Value          = {
			.DebugMode  = (u32)GetShadingPassDebug(View.DeferredSettings.VisualisationMode),
		};
		PassData.Params.LTC1                     = Graph.Scene->LTC_1;
		PassData.Params.LTC2                     = Graph.Scene->LTC_2;
		PassData.Params.GlintNoise               = Graph.Scene->GlintNoise;
		if (Textures.ContactShadowsSun != -1)
		{
			PassData.Params.ContactShadowsSun = Textures.ContactShadowsSun;
		}
		else
		{
			// without a contact shadowed sun no light has the flag set and this is never read
			TextureDesc2 NoMaskDesc{ .Usage = TextureUsage::StorageSampled, .Width = 1, .Height = 1, .Format = TextureFormat::R8 };
			const RenderGraphTextureRef NoMask = Graph.CreateTexture(NoMaskDesc, "NoContactShadowsSun");
			ShaderMemsetTexture(Graph, NoMask, Vector4(1));
			PassData.Params.ContactShadowsSun = NoMask;
		}
		ReflectionCaptures::SetShaderResources(PassData.Params.ReflectionCaptures, PassData.ReflectionCaptures, Graph.Scene->BRDF_LUT);

		const size_t ShadowTextureCount = std::min<size_t>(DeferredContext.LightRenderInfos.size(), MaxShadowTextures);
		if (DeferredContext.LightRenderInfos.size() > MaxShadowTextures)
		{
			Log::Warning("The shading pass supports at most %u shadow textures; %llu were provided",
				MaxShadowTextures, (u64)DeferredContext.LightRenderInfos.size());
		}

		PassData.ShadowTextures.reserve(ShadowTextureCount);
		for (size_t i = 0; i < ShadowTextureCount; i++)
		{
			ShaderReadStorageTexture ShadowTexture;
			ShadowTexture = DeferredContext.LightRenderInfos[i].RTShadow;
			PassData.ShadowTextures.push_back(ShadowTexture);
		}
		PassData.ShadowTextureCount = (uint32_t)ShadowTextureCount;
		PassData.Params.ShadowTextures.Set(PassData.ShadowTextures.data(), PassData.ShadowTextureCount);

		// Keep the fallback reserved when RT masks are present too. Culling the last
		// visible RT light must not introduce a fresh GPU allocation.
		TextureDesc2 FallbackDesc;
		FallbackDesc.Width = FallbackDesc.Height = 1;
		FallbackDesc.Format = TextureFormat::R8;
		FallbackDesc.Usage  = TextureUsage::Storage;
		const auto Fallback = Graph.CreateTexture(FallbackDesc, "FullyLitShadow");

		if (PassData.ShadowTextures.empty())
		{
			ShaderMemsetTexture(Graph, Fallback, Vector4(1));
			ShaderReadStorageTexture Texture;
			Texture = Fallback;
			PassData.ShadowTextures.push_back(Texture);
			PassData.ShadowTextureCount = 1;
			PassData.Params.ShadowTextures.Set(PassData.ShadowTextures.data(), 1);
		}
		PassData.Params.ShadowViews                      = DeferredContext.Shadows.Frame.ViewBuffer;
		PassData.Params.ShadowSampler.Desc               = SamplerDesc::Create<TextureFilter2::Linear, TextureAddressMode::ClampToEdge>();
		PassData.Params.ShadowSampler.Desc.CompareEnable = true;
		PassData.Params.ShadowSampler.Desc.CompareOp     = ComparisonFunc::GEqual;

		for (const auto Atlas : DeferredContext.Shadows.Frame.Atlases)
		{
			ShaderSampledTexture Texture{ TextureBindingFlags::AspectDepth };
			Texture = Atlas;
			PassData.ShadowAtlases.push_back(Texture);
		}

		// Allocate the descriptor set even when the current scene has no raster shadows.
		if (PassData.ShadowAtlases.empty())
		{
			ShaderSampledTexture Fallback{ TextureBindingFlags::AspectDepth };
			Fallback = Textures.GBufferDS;
			PassData.ShadowAtlases.push_back(Fallback);
		}
		PassData.Params.ShadowAtlases.Set(PassData.ShadowAtlases.data(), (u32)PassData.ShadowAtlases.size());

		const ShadingTileLists TileLists = ClassifyShadingTiles(Graph, View, Textures, DeferredContext);
		RenderTextureFeedback(Graph, View, Textures, DeferredContext);
		PassData.Params.ShadingTiles = TileLists.Tiles;
		if (TileLists.Args != -1)
		{
			Dependencies.ReadBuffer(TileLists.Args, VK_ACCESS_INDIRECT_COMMAND_READ_BIT, VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT);

			// Tiles of only sky are shaded by no version, and the debug views write every pixel
			if (PassData.Params.Constants.Value.DebugMode != (u32)EShadingPassDebug::None)
			{
				ShaderMemsetTexture(Graph, Textures.MaterialDebug, Vector4(0));
			}
		}
		Dependencies.Bind<ShadingPassShader>(PassData.Params);

		Graph.AddPass("ShadingPass", RenderGraphPassType::Compute, Parameters, Dependencies, [View, TileLists, PassData = std::move(PassData)](RenderGraphContext& Context) mutable
		{
			RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterShadingPass, Context);

			const int TiledLights = PassData.Params.LightTiles.Ref != -1 ? 1 : 0;
			ReflectionCaptures::SetShaderResources(PassData.Params.ReflectionCaptures, PassData.ReflectionCaptures, Context.Scene->BRDF_LUT);
			PassData.Params.ShadowTextures.Set(PassData.ShadowTextures.data(), PassData.ShadowTextureCount);
			PassData.Params.ShadowAtlases.Set(PassData.ShadowAtlases.data(), (u32)PassData.ShadowAtlases.size());

			if (TileLists.Args == -1)
			{
				ComputePipeline* Pipeline = GetComputePipeline<ShadingPassShader>(Context, { TiledLights, 2, 1, 1 });
				Context.CommandBuffer->BindComputePipeline(Pipeline);
				Context.BindComputeParameters<ShadingPassShader>(Pipeline, PassData.Params);

				const iVector2 GroupCount = (View.RenderSize + (GroupSize - 1)) / GroupSize;
				Context.CommandBuffer->Dispatch((u32)GroupCount.X, (u32)GroupCount.Y, 1);
				return;
			}

			// One version per bin. They shade different tiles, so they need no barriers between them.
			// Their layouts match (see ShadingPass.hlsl), so the sets are bound once, with bin 0's
			// pipeline, and stay bound across the pipeline switches: binding per version would take
			// twelve times the descriptor sets, per viewport.
			ProfileCounterGPU* const BinCounters[ShadingBinCount] = {
				&GpuCounterShadingT0, &GpuCounterShadingT0Decals, &GpuCounterShadingT0Heavy, &GpuCounterShadingT0HeavyDecals,
				&GpuCounterShadingT1, &GpuCounterShadingT1Decals, &GpuCounterShadingT1Heavy, &GpuCounterShadingT1HeavyDecals,
				&GpuCounterShadingT2, &GpuCounterShadingT2Decals, &GpuCounterShadingT2Heavy, &GpuCounterShadingT2HeavyDecals,
			};
			const SPtr<Buffer> Args = Context.GetRenderGraphBuffer(TileLists.Args);

			for (u32 Bin = 0; Bin < ShadingBinCount; Bin++)
			{
				RENDER_GRAPH_PROFILE_GPU_SCOPED(*BinCounters[Bin], Context);

				ComputePipeline* Pipeline = GetComputePipeline<ShadingPassShader>(Context, { TiledLights, int(Bin / 4), int((Bin >> 1) & 1), int(Bin & 1) });
				Context.CommandBuffer->BindComputePipeline(Pipeline);

				ShadingPassConstants& Constants = PassData.Params.Constants.Value;
				Constants.TileListOffset = Bin * TileLists.Capacity;
				Constants.Bin            = Bin;
				if (Bin == 0)
				{
					Context.BindComputeParameters<ShadingPassShader>(Pipeline, PassData.Params);
				}
				else
				{
					Context.CommandBuffer->PushConstantsCompute(Pipeline, ShaderType::Compute, 0, sizeof(Constants), &Constants);
				}
				Context.CommandBuffer->DispatchIndirect(Args.get(), Bin * ShadingArgsStride);
			}
		});

		return LightingTexture;
	}

	struct MemsetTextureParameters
	{
		Vector4  Value;
		iVector2 TextureSize;
	};

	void ShaderMemsetTexture(RenderGraph& Graph, RenderGraphTextureRef Texture, Vector4 Value)
	{
		RenderPassParameters Parameters;
		RenderPassDependencies Dependencies(Graph.Allocator);
		Dependencies.Write(Texture, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

		Graph.AddPass("MemsetTexture", RenderGraphPassType::Compute, Parameters, Dependencies, [Texture, Value](RenderGraphContext& Context)
		{
			SPtr<Texture2> Tex = Context.GetRenderGraphTexture(Texture);
			Context.CommandBuffer->MemsetTexture(Tex.get(), Value);
		});
	}

	// TODO: find a way to do it without this pass
	static void TransitionImagePass(RenderGraph& Graph, RenderGraphTextureRef Texture)
	{
		RenderPassParameters Parameters;
		RenderPassDependencies Dependencies(Graph.Allocator);
		Dependencies.Read(Texture, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);

		Graph.AddPass("TransitionImage", RenderGraphPassType::Compute, Parameters, Dependencies, [Texture](RenderGraphContext& Context)
		{
			Context.CommandBuffer->TransitionImageLayout(Context.GetRenderGraphTexture(Texture).get(), VK_IMAGE_LAYOUT_GENERAL);
		});
	}

	void PrepareDeferredView(RenderView& View)
	{
		View.CameraCurUnjittered = View.CameraCur;
		View.CameraPrevUnjittered = View.CameraPrev;

		if (View.DeferredSettings.ApplyFSR1)
		{
			View.RenderSize = iVector2((int)(View.OutputSize.X * View.DeferredSettings.RenderResolution), (int)(View.OutputSize.Y * View.DeferredSettings.RenderResolution));
		}
		else
		{
			View.RenderSize = View.OutputSize;
		}

		if (View.DeferredSettings.ApplyTAA)
		{
			Antialiasing::ApplyJitter(View);
		}
	}

	RenderGraphTextureRef RenderDeferred(RenderGraph& Graph, RenderView& View, DeferredRenderContext& DeferredContext)
	{
		if (Graph.Scene->ResetHistory)
		{
			DeferredContext.History.RTGI_History.Valid    = false;
			DeferredContext.RadianceCache.ActiveLastFrame = false;

			Graph.Scene->ResetHistory = false;
		}

		DeferredContext.VisualisationMode = View.DeferredSettings.VisualisationMode;

		SceneTextures Textures = CreateSceneTextures(Graph, View, DeferredContext.History);

		DeferredContext.LightRenderInfos.clear();

		RenderPrepareSkyLut(Graph, View, Textures, DeferredContext);
		RenderShadowMaps(Graph, DeferredContext.Shadows.Frame);
		RenderGBufferPass(Graph, View, Textures);
		PrepareTiledLights(Graph, View, Textures, DeferredContext);
		RenderThinGBuffer(Graph, View, Textures, DeferredContext);
		Textures.ContactShadowsSun = RenderContactShadowsSun(Graph, View, Textures, DeferredContext);

		RadianceCache::Prepare(Graph, View, Textures, DeferredContext);

		// TODO: use dummy structured buffer instead
		const bool bRTReflectionsAvailable = Graph.Device->SupportsRayTracing();
		DeferredContext.BakedLighting.IrradianceVolumes = IrradianceVolumes::Prepare(Graph, Textures.RadianceCache.DataBuffer, CVar_RayTracingIrradianceVolumes.GetValue());
		DeferredContext.BakedLighting.ReflectionCaptures = ReflectionCaptures::Prepare(Graph, View, true, bRTReflectionsAvailable);

		RayTracedShadowsPass(Graph, View, Textures, DeferredContext);
		if (bRTReflectionsAvailable)
		{
			RayTracedReflectionsPass(Graph, View, Textures, DeferredContext);
		}
		else
		{
			TextureDesc2 Desc{
				.Usage = TextureUsage::Storage | TextureUsage::Sampled,
				.Width = (u32)View.RenderSize.X,
				.Height = (u32)View.RenderSize.Y,
				.Format = TextureFormat::RGBA16F,
			};

			Textures.RTReflections = Graph.CreateTexture(Desc, "EmptyReflections");
			ShaderMemsetTexture(Graph, Textures.RTReflections, {});
		}

		if (View.DeferredSettings.GlobalIlluminationMode != EDeferredGlobalIlluminationMode::RTGI)
		{
			Textures.History.RTGI_History.Valid = false;
		}

		switch (View.DeferredSettings.GlobalIlluminationMode)
		{
		case EDeferredGlobalIlluminationMode::RTGI:
			RayTracedGlobalIlluminationPass(Graph, View, Textures, DeferredContext);
			break;

		case EDeferredGlobalIlluminationMode::IV:
			RenderApplyIrradianceProbes(Graph, View, Textures, DeferredContext);
			break;
		case EDeferredGlobalIlluminationMode::None:
		{
			TextureDesc2 Desc{
				.Usage = TextureUsage::Storage | TextureUsage::Sampled,
				.Width = (u32)View.RenderSize.X,
				.Height = (u32)View.RenderSize.Y,
				.Format = TextureFormat::RGBA16F,
			};

			Textures.RTGI = Graph.CreateTexture(Desc, "EmptyGI");
			ShaderMemsetTexture(Graph, Textures.RTGI, {});
		}
		}

		Textures.FinalBeforeTonemap = RenderShadingPass(Graph, View, Textures, DeferredContext);
		RenderDeferredSky(Graph, View, Textures, DeferredContext, Textures.FinalBeforeTonemap);
		Textures.FinalBeforeTonemap = RenderVolumetricFog(Graph, View, Textures, Textures.FinalBeforeTonemap);
		RenderDeferredTransparency(Graph, View, Textures, DeferredContext);

		// TODO: find a way to apply DoF after TAA
		Textures.FinalBeforeTonemap = FFX::DispatchDepthOfFieldRG(Graph, View, Textures, DeferredContext.FFX);

		if (View.DeferredSettings.ApplyTAA)
		{
			Textures.FinalBeforeTonemap = Antialiasing::RenderTAA(Graph, View, Textures);
		}

		RenderGraphTextureRef TonemappedImage = TonemapPass(Graph, View, Textures.FinalBeforeTonemap);
		Textures.FinalAfterTonemap = TonemappedImage;
		ScreenshotPass(Graph, View, View.ScreenshotHDR ? Textures.FinalBeforeTonemap : TonemappedImage);

		// debug visualisation modes
		if (DeferredContext.VisualisationMode != EDeferredRenderVisualisationMode::Final)
		{
			if (DeferredContext.VisualisationMode == EDeferredRenderVisualisationMode::RadianceCache)
			{
				TonemappedImage = RadianceCache::VisualiseRadianceCache(Graph, View, Textures);
			}
			else
			{
				TonemappedImage = DebugVisualisationPass(Graph, View, Textures, DeferredContext);
			}
		}

		DebugOverlayPass(Graph, View, Textures, TonemappedImage);

		if (View.DeferredSettings.ApplyFSR1)
		{
			TextureDesc2 FsrUpscaleDesc = Graph.GetTextureDesc(TonemappedImage);
			//FsrUpscaleDesc.Usage = TextureUsage::StorageSampled;
			FsrUpscaleDesc.Width = View.OutputSize.X;
			FsrUpscaleDesc.Height = View.OutputSize.Y;

			const iVector2 UpscaleTo = View.OutputSize;
			const float UpscaleFactor = 1.0f / View.DeferredSettings.RenderResolution;
			const bool IsHdr = true;

			TonemappedImage = ApplyFSR1(Graph, TonemappedImage, FsrUpscaleDesc, UpscaleTo, IsHdr, View.DeferredSettings.ApplyFSR1Sharpening, View.DeferredSettings.FSR1Sharpening);
		}

		RenderUIPass(Graph, View, TonemappedImage);

		TransitionImagePass(Graph, TonemappedImage);
		ExtractHistorySceneTextures(Graph, View, Textures, DeferredContext.History);

		return TonemappedImage;
	}

}
