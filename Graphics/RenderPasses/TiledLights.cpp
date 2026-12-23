#include "Core/CVar.h"
#include "Graphics/ShaderCache.h"
#include "Profiling/Profiling.h"
#include "RenderPasses.h"

#include <algorithm>

namespace Columbus
{
	ConsoleVariable<bool> CVar_TiledLights("r.TiledLights", "Cull deferred lights per screen tile; disable for an all-lights reference.", true);

	DECLARE_CPU_PROFILING_COUNTER(CpuCounterPrepareTiledLights);
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterPrepareTiledLights);
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterWaterTiledLights);

	IMPLEMENT_CPU_PROFILING_COUNTER("Prepare tiled lights", "Render", CpuCounterPrepareTiledLights);
	IMPLEMENT_GPU_PROFILING_COUNTER("Prepare light and decal tiles", "RenderGraphGPU", GpuCounterPrepareTiledLights);
	IMPLEMENT_GPU_PROFILING_COUNTER("Water light tiles", "RenderGraphGPU", GpuCounterWaterTiledLights);

	// Mirrored in Shaders/TiledLightsCommon.hlsli. Each bit is one dense GPUScene light index.
	static constexpr u32 LightTileSize = 16;
	static constexpr u32 LightTileBits = 32;

	// DeferredRenderContext::LightTouched holds, per half (frame parity), a bit for every possible
	// GPU light, then after both bit halves, per half, a 4-word tile box for every possible light.
	static constexpr u32 LightTouchedWordsPerHalf = (GPUScene::MaxGPULights + LightTileBits - 1) / LightTileBits;
	static constexpr u32 LightRectWords           = 4; // see Shaders/RayTracedShadows/DenoiserShadowsRect.hlsli
	static constexpr u32 LightRectWordsPerHalf    = GPUScene::MaxGPULights * LightRectWords;
	static constexpr u32 LightTouchedTotalWords   = 2 * LightTouchedWordsPerHalf + 2 * LightRectWordsPerHalf;

	static u32 GetLightRectWordOffset(u32 Half)
	{
		return 2 * LightTouchedWordsPerHalf + Half * LightRectWordsPerHalf;
	}

	u32 DeferredRenderContext::GetLightTouchedBit(u32 LightIndex, bool PreviousFrame) const
	{
		const bool Valid = PreviousFrame ? LightTouchedPrevValid : LightTouchedValid;

		if (!Valid || LightIndex == ~0u || LightIndex >= (u32)GPUScene::MaxGPULights)
		{
			return ~0u;
		}

		const u32 Half = PreviousFrame ? (LightTouchedHalf ^ 1) : LightTouchedHalf;
		return Half * LightTouchedWordsPerHalf * LightTileBits + LightIndex;
	}

	u32 DeferredRenderContext::GetLightRectRecord(u32 LightIndex, bool PreviousFrame) const
	{
		const bool Valid = PreviousFrame ? LightTouchedPrevValid : LightTouchedValid;

		if (!Valid || LightIndex == ~0u || LightIndex >= (u32)GPUScene::MaxGPULights)
		{
			return ~0u;
		}

		const u32 Half = PreviousFrame ? (LightTouchedHalf ^ 1) : LightTouchedHalf;
		return GetLightRectWordOffset(Half) + LightIndex * LightRectWords;
	}

	struct TiledLightsPrepareParams
	{
		u32 TouchedWordOffset = 0;
		u32 RectWordOffset = 0;
		u32 BuildLightTiles = 1;
		u32 _Pad0 = 0;
		u32 FirstTile[2] {}; // of those dispatched
	};

	struct TiledLightsPrepareShader
	{
		static constexpr const char* Path = "./PrecompiledShaders/TiledLightsPrepare.csd";

		struct Permutation
		{
			int Water = 0; // see AddWaterToTiledLights
		};

		static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder)
		{
			Builder.Axis("WATER", &Permutation::Water);
		}

		struct Parameters
		{
			ShaderSampledTexture Depth{ TextureBindingFlags::AspectDepth };
			ShaderReadBuffer     Lights;
			ShaderReadBuffer     Scene;
			ShaderWriteBuffer    Tiles;
			ShaderWriteBuffer    Touched;
			ShaderReadBuffer     Decals;
			ShaderWriteBuffer    DecalTiles;
			ShaderPushConstants<TiledLightsPrepareParams> Constants { {}, ShaderType::Compute };
		};

		static void Bind(ShaderBinder& Binder, const Parameters& Params)
		{
			Binder.Bind(Params.Depth, 0, 0);
			Binder.Bind(Params.Lights, 0, 1);
			Binder.Bind(Params.Scene, 0, 2);
			Binder.Bind(Params.Tiles, 0, 3);
			Binder.Bind(Params.Touched, 0, 4);
			Binder.Bind(Params.Decals, 0, 5);
			Binder.Bind(Params.DecalTiles, 0, 6);
			Binder.Bind(Params.Constants);
		}

		struct WaterParameters
		{
			ShaderSampledTexture Depth{ TextureBindingFlags::AspectDepth };
			ShaderReadBuffer     Lights;
			ShaderReadBuffer     Scene;
			ShaderWriteBuffer    Tiles;
			ShaderWriteBuffer    Touched;
			ShaderSampledTexture FrontDepth{ TextureBindingFlags::AspectDepth };
			ShaderPushConstants<TiledLightsPrepareParams> Constants { {}, ShaderType::Compute };
		};

		static void Bind(ShaderBinder& Binder, const WaterParameters& Params)
		{
			Binder.Bind(Params.Depth, 0, 0);
			Binder.Bind(Params.Lights, 0, 1);
			Binder.Bind(Params.Scene, 0, 2);
			Binder.Bind(Params.Tiles, 0, 3);
			Binder.Bind(Params.Touched, 0, 4);
			Binder.Bind(Params.FrontDepth, 0, 7);
			Binder.Bind(Params.Constants);
		}
	};

	void PrepareTiledLights(RenderGraph& Graph, const RenderView& View, const SceneTextures& Textures, DeferredRenderContext& DeferredContext)
	{
		PROFILE_CPU(CpuCounterPrepareTiledLights, Shading);
		RENDER_GRAPH_SCOPED_MARKER(Graph, "Tiled lights", Shading);
		DeferredContext.LightTiles = -1;
		DeferredContext.DecalTiles = -1;

		// The touched bitmask exists and is bound every frame; it is only trusted while written.
		if (DeferredContext.LightTouched == nullptr)
		{
			BufferDesc TouchedDesc(LightTouchedTotalWords * sizeof(u32), BufferType::UAV);
			DeferredContext.LightTouched = Graph.Device->CreateBuffer(TouchedDesc, nullptr);
			DeferredContext.LightTouchedValid = false;
		}

		DeferredContext.LightTouchedPrevValid = DeferredContext.LightTouchedValid;
		DeferredContext.LightTouchedHalf     ^= 1;
		DeferredContext.LightTouchedValid     = CVar_TiledLights.GetValue();
		DeferredContext.LightTouchedRef       = Graph.RegisterExternalBuffer(DeferredContext.LightTouched, "TiledLightsTouched");

		// Decal tiles are built either way; light tiles only when tiled lights are on
		const bool BuildLightTiles = CVar_TiledLights.GetValue();

		const u32 TouchedWordOffset = DeferredContext.LightTouchedHalf * LightTouchedWordsPerHalf;
		const u32 RectWordOffset    = GetLightRectWordOffset(DeferredContext.LightTouchedHalf);
		const u32 RectWordsUsed     = std::min((u32)Graph.Scene->Lights.Size(), (u32)GPUScene::MaxGPULights) * LightRectWords;

		if (BuildLightTiles)
		{
			const RenderGraphBufferRef Touched = DeferredContext.LightTouchedRef;

			RenderPassParameters Parameters;
			RenderPassDependencies Dependencies(Graph.Allocator);
			Dependencies.WriteBuffer(Touched, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);

			// Only this frame's half; the other half keeps last frame's bits for history validation.
			Graph.AddPass("ClearTiledLightsTouched", RenderGraphPassType::Compute, Parameters, Dependencies,
				[Touched, TouchedWordOffset, RectWordOffset, RectWordsUsed](RenderGraphContext& Context)
				{
					const Buffer* TouchedBuffer = Context.GetRenderGraphBuffer(Touched).get();
					Context.CommandBuffer->MemsetBuffer(TouchedBuffer, u64(TouchedWordOffset) * sizeof(u32), u64(LightTouchedWordsPerHalf) * sizeof(u32), 0);

					// Boxes of lights past the scene's count are never read.
					if (RectWordsUsed > 0)
					{
						Context.CommandBuffer->MemsetBuffer(TouchedBuffer, u64(RectWordOffset) * sizeof(u32), u64(RectWordsUsed) * sizeof(u32), 0);
					}
				}
			);
		}

		const iVector2 TileCount    = (View.RenderSize + (LightTileSize - 1)) / LightTileSize;
		const u32      WordsPerTile = std::max((u32(Graph.Scene->Lights.Size()) + LightTileBits - 1) / LightTileBits, 1u);
		const u64      BufferSize   = BuildLightTiles ? u64(TileCount.X) * u64(TileCount.Y) * WordsPerTile * sizeof(u32) : 16;
		const RenderGraphBufferRef LightTiles = Graph.CreateBuffer(BufferDesc(BufferSize, BufferType::UAV), BuildLightTiles ? "TiledLights" : "TiledLightsUnused");
		DeferredContext.LightTiles = BuildLightTiles ? LightTiles : RenderGraphBufferRef(-1);

		// Mirrored in Decals.hlsli: a bit per visible decal (GatherVisibleDecals)
		const u32 DecalWordsPerTile = std::max((u32)(std::min<size_t>(Graph.Scene->Decals.Size(), GPUScene::MaxVisibleDecals) + 31) / 32, 1u);
		DeferredContext.DecalTiles = Graph.CreateBuffer(BufferDesc(u64(TileCount.X) * u64(TileCount.Y) * DecalWordsPerTile * sizeof(u32), BufferType::UAV), "DecalTiles");

		TiledLightsPrepareShader::Parameters ShaderParams;
		ShaderParams.Depth  = Textures.GBufferDS;
		ShaderParams.Lights = Graph.Scene->LightsBuffer;
		ShaderParams.Scene  = Graph.Scene->SceneBuffer;
		ShaderParams.Tiles  = LightTiles;
		ShaderParams.Touched = DeferredContext.LightTouchedRef;
		ShaderParams.Decals = Graph.Scene->DecalsBuffers;
		ShaderParams.DecalTiles = DeferredContext.DecalTiles;
		ShaderParams.Constants.Value = { .TouchedWordOffset = TouchedWordOffset, .RectWordOffset = RectWordOffset, .BuildLightTiles = BuildLightTiles ? 1u : 0u };

		RenderPassParameters Parameters;
		RenderPassDependencies Dependencies(Graph.Allocator);
		Dependencies.Bind<TiledLightsPrepareShader>(ShaderParams);

		Graph.AddPass("PrepareTiledLights", RenderGraphPassType::Compute, Parameters, Dependencies,
			[TileCount, ShaderParams](RenderGraphContext& Context)
			{
				RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterPrepareTiledLights, Context);

				ComputePipeline* Pipeline = GetComputePipeline<TiledLightsPrepareShader>(Context, {});
				Context.CommandBuffer->BindComputePipeline(Pipeline);
				Context.BindComputeParameters<TiledLightsPrepareShader>(Pipeline, ShaderParams);
				Context.CommandBuffer->Dispatch(u32(TileCount.X), u32(TileCount.Y), 1);
			}
		);
	}

	// The tiles are made before the water is drawn, for what lies under it. This does those with water again, with
	// all lights that reach from the bed up to the surface. Only where a lamp may light the water: nothing else on it asks
	void AddWaterToTiledLights(RenderGraph& Graph, const RenderView& View, const SceneTextures& Textures, DeferredRenderContext& DeferredContext)
	{
		if (!Textures.Front.HasWater() || !Textures.Front.HasLamps() || DeferredContext.LightTiles == -1)
			return;

		TiledLightsPrepareShader::WaterParameters ShaderParams;
		ShaderParams.Depth           = Textures.GBufferDS;
		ShaderParams.Lights          = Graph.Scene->LightsBuffer;
		ShaderParams.Scene           = Graph.Scene->SceneBuffer;
		ShaderParams.Tiles           = DeferredContext.LightTiles;
		ShaderParams.Touched         = DeferredContext.LightTouchedRef;
		ShaderParams.FrontDepth      = Textures.Front.Depth;
		const iVector4 Pixels = Textures.Front.LampPixels;
		const iVector2 First(Pixels.X / (int)LightTileSize, Pixels.Y / (int)LightTileSize);
		const iVector2 TileCount((Pixels.Z + (int)LightTileSize - 1) / (int)LightTileSize - First.X, (Pixels.W + (int)LightTileSize - 1) / (int)LightTileSize - First.Y);
		ShaderParams.Constants.Value = { .TouchedWordOffset = DeferredContext.LightTouchedHalf * LightTouchedWordsPerHalf, .RectWordOffset = GetLightRectWordOffset(DeferredContext.LightTouchedHalf), .BuildLightTiles = 1, .FirstTile = { (u32)First.X, (u32)First.Y } };

		RenderPassDependencies Dependencies(Graph.Allocator);
		Dependencies.Bind<TiledLightsPrepareShader>(ShaderParams);

		Graph.AddPass("AddWaterToTiledLights", RenderGraphPassType::Compute, {}, Dependencies, [TileCount, ShaderParams](RenderGraphContext& Context)
		{
			RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterWaterTiledLights, Context);

			ComputePipeline* Pipeline = GetComputePipeline<TiledLightsPrepareShader>(Context, { 1 });
			Context.CommandBuffer->BindComputePipeline(Pipeline);
			Context.BindComputeParameters<TiledLightsPrepareShader>(Pipeline, ShaderParams);
			Context.CommandBuffer->Dispatch(u32(TileCount.X), u32(TileCount.Y), 1);
		});
	}
}
