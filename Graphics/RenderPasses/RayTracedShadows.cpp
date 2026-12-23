#include "Common/Image/Image.h"
#include "Core/CVar.h"
#include "Graphics/Core/Types.h"
#include "Graphics/ShaderCache.h"
#include "RenderPasses.h"

#include <memory>
#include <type_traits>
#include <utility>

namespace Columbus
{

	ConsoleVariable<bool> CVar_FuseRTShadows("r.RTShadows.Fuse", "Trace tiled RT shadows in one raygen dispatch; requires r.TiledLights.", true);

	ConsoleVariable<bool> CVar_PackRTShadows("r.RTShadows.DirectPacked", "Write denoised RT shadows directly to 8x4 bit masks with atomics, bypassing compaction.", false);

	ConsoleVariable<bool> CVar_SkipUnlitRTShadows("r.RTShadows.SkipUnlit", "Skip shadow rays for pixels the light cannot shade: facing away from it, or behind a one-sided area light.", true);

	ConsoleVariable<bool> CVar_SkipUntouchedRTShadowDenoise("r.RTShadows.SkipUntouchedDenoise", "Skip denoiser work for RT shadow lights that touch no screen tile (requires r.TiledLights).", true);

	ConsoleVariable<bool> CVar_CheckerboardRTShadows("r.RTShadows.Checkerboard", "Trace denoised lights at half the pixels per frame, alternating; untraced pixels take a neighbour's sample.", false);

	ConsoleVariable<bool> Cvar_Denoiser("r.RTShadows.Denoiser", "Controls whether shadow denoiser is active or not", true);

	DECLARE_GPU_PROFILING_COUNTER(GpuCounterRayTracedShadows);
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterRayTracedShadowsDenoise);

	IMPLEMENT_GPU_PROFILING_COUNTER("Raytraced Shadows", "RenderGraphGPU", GpuCounterRayTracedShadows);
	IMPLEMENT_GPU_PROFILING_COUNTER("Raytraced Shadows Denoise", "RenderGraphGPU", GpuCounterRayTracedShadowsDenoise);

	// Per-stage breakdown, nested inside the denoise total above.
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterRTShadowsDenoisePrepare);
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterRTShadowsDenoiseTileClassification);
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterRTShadowsDenoiseFilter);

	IMPLEMENT_GPU_PROFILING_COUNTER("RT Shadows Denoise Prepare", "RenderGraphGPU", GpuCounterRTShadowsDenoisePrepare);
	IMPLEMENT_GPU_PROFILING_COUNTER("RT Shadows Denoise Tile Classification", "RenderGraphGPU", GpuCounterRTShadowsDenoiseTileClassification);
	IMPLEMENT_GPU_PROFILING_COUNTER("RT Shadows Denoise Filter", "RenderGraphGPU", GpuCounterRTShadowsDenoiseFilter);

	struct RTShadowParams
	{
		u32 Random      = 0;
		u32 LightId     = 0;
		u32 ShadowCount = 0;
		u32 SkipUnlit   = 0;
		u32 CheckerboardFrame = ~0u; // ~0u: trace every pixel
		u32 HasWater    = 0;
	};

	// Matches the shader's two uint4[8] constant-buffer arrays; one bit per RT mask slot each.
	struct RTShadowOutputModes
	{
		u32 PackedBits[8][4]{};       // the mask is an 8x4 bitmask texture
		u32 CheckerboardBits[8][4]{}; // the mask is denoised, so half its pixels are traced

		bool IsPacked(u32 Index) const
		{
			return (PackedBits[Index / 128][(Index / 32) % 4] & (1u << (Index % 32))) != 0;
		}

		void SetPacked(u32 Index)
		{
			PackedBits[Index / 128][(Index / 32) % 4] |= 1u << (Index % 32);
		}

		void SetCheckerboard(u32 Index)
		{
			CheckerboardBits[Index / 128][(Index / 32) % 4] |= 1u << (Index % 32);
		}
	};

	static_assert(RTShadowMaskDescriptorCount <= 1024);
	static_assert(sizeof(RTShadowOutputModes) == 256);

	struct RTShadowDenoiserPrepareParams
	{
		iVector2 BufferDimensions{};
		iVector2 PackedBufferDimensions{};
		u32 RectRecord = ~0u; // see RTShadowDenoiserTouched
		u32 Indirect   = 0;
	};

	struct RTShadowDenoiserTileClassificationParams
	{
		Matrix InvViewProjectionMatrix = Matrix(1.0f);
		Matrix InvProjectionMatrix = Matrix(1.0f);
		Matrix ViewToPrevViewMatrix = Matrix(1.0f); // camera-relative current-view -> previous-view (precision-safe)
		Vector3 CameraPosition{};
		float _pad = 0.0f;
		iVector2 BufferDimensions{};
		iVector2 PackedBufferDimensions{};
		int FirstFrame = 0;
		u32 RectRecord     = ~0u;
		u32 Indirect       = 0;
		u32 PrevRectRecord = ~0u;
	};

	struct RTShadowDenoiserFilterParams
	{
		Matrix InvProjectionMatrix = Matrix(1.0f);
		iVector2 BufferDimensions{};
		u32 PassIndex = 0;
		u32 StepSize = 1;
		u32 RectRecord = ~0u;
		u32 Indirect   = 0;
	};

	struct RTShadowTraceShader
	{
		static constexpr const char* Path = "./PrecompiledShaders/RayTracedShadows/RayTraceShadows.csd";

		struct Permutation
		{
			int Fused  = 0;
			int Packed = 0;
		};

		static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder)
		{
			Builder.Axis("FUSED", &Permutation::Fused);
			Builder.Axis("PACKED", &Permutation::Packed);
		}

		struct PipelinePermutation
		{
			u32 MaxRecursionDepth = 1;
		};

		static RayTracingPipelineDesc BuildPipelineDesc(const PipelinePermutation& Permutation)
		{
			RayTracingPipelineDesc Desc {};
			Desc.Name = "RayTracedShadowsPass";
			Desc.MaxRecursionDepth = Permutation.MaxRecursionDepth;
			return Desc;
		}

		struct Parameters
		{
			ShaderGPUScene Scene;
			ShaderAccelerationStructure AccelerationStructure;
			ShaderSampledTexture InputDepth { TextureBindingFlags::AspectDepth };
			ShaderSampledTexture InputNormal;
			ShaderSampledTexture VisBuffer; // material lookup: transmissive pixels are lit from behind
			ShaderSampledTexture FrontDepth { TextureBindingFlags::AspectDepth };
			ShaderSampledTexture FrontWater;
			ShaderArray<ShaderStorageTexture> OutputShadows;
			ShaderReadBuffer LightTiles;
			ShaderConstants<RTShadowOutputModes> OutputModes{};
			bool DirectPacked = false;
			ShaderPushConstants<RTShadowParams> Constants { {}, ShaderType::Raygen };
		};

		static void Bind(ShaderBinder& Binder, const Parameters& Params)
		{
			Binder.Bind(Params.Scene);
			Binder.Bind(Params.AccelerationStructure, 2, 0);
			Binder.Bind(Params.InputDepth, 2, 1);
			Binder.Bind(Params.InputNormal, 2, 2);
			Binder.Bind(Params.OutputModes, 3, 0);

			for (u32 i = 0; i < Params.OutputShadows.Count; i++)
			{
				const auto& Output = Params.OutputShadows.Data[i];
				const bool Packed = Params.DirectPacked && Params.OutputModes.Value.IsPacked(i);

				if (Packed)
				{
					// Atomics read and write the cleared word.
					ShaderReadStorageTexture Read;
					Read = Output.Ref;
					Binder.Bind(Read, 3, 1, i);
					Binder.Bind(Output, 3, 1, i);
				}
				else
				{
					// Variable-count array: must be the highest binding of set 2.
					Binder.Bind(Output, 2, Params.LightTiles.Ref != -1 ? 7 : 6, i);
				}
			}

			if (Params.LightTiles.Ref != -1)
			{
				Binder.Bind(Params.LightTiles, 2, 3);
			}
			Binder.Bind(Params.VisBuffer, 2, Params.LightTiles.Ref != -1 ? 4 : 3);
			Binder.Bind(Params.FrontDepth, 2, Params.LightTiles.Ref != -1 ? 5 : 4);
			Binder.Bind(Params.FrontWater, 2, Params.LightTiles.Ref != -1 ? 6 : 5);

			Binder.Bind(Params.Constants);
		}
	};

	struct RTShadowDenoiserPrepareShader
	{
		static constexpr const char* Path = "./PrecompiledShaders/RayTracedShadows/DenoiserShadowsPrepare.csd";

		struct Permutation {};
		static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder) {}

		struct Parameters
		{
			ShaderReadStorageTexture InputBuffer;
			ShaderStorageTexture PackedOutputBuffer;
			ShaderReadBuffer LightTouched;
			ShaderPushConstants<RTShadowDenoiserPrepareParams> Constants { {}, ShaderType::Compute };
		};

		static void Bind(ShaderBinder& Binder, const Parameters& Params)
		{
			Binder.Bind(Params.InputBuffer, 0, 0);
			Binder.Bind(Params.PackedOutputBuffer, 0, 1);
			Binder.Bind(Params.LightTouched, 0, 2);
			Binder.Bind(Params.Constants);
		}
	};

	struct RTShadowDenoiserTileClassificationShader
	{
		static constexpr const char* Path = "./PrecompiledShaders/RayTracedShadows/DenoiserShadowsTileClassification.csd";

		struct Permutation {};
		static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder) {}

		struct Parameters
		{
			ShaderReadStorageTexture PackedTilesBuffer;
			ShaderSampledTexture Normals;
			ShaderSampledTexture Depth { TextureBindingFlags::AspectDepth };
			ShaderSampledTexture DepthHistory { TextureBindingFlags::AspectDepth };
			ShaderSampledTexture Velocity;
			ShaderStorageTexture ReprojectionResult;
			ShaderStorageTexture Moments;
			ShaderReadStorageTexture MomentsHistory;
			ShaderStorageTexture Metadata;
			ShaderSampledTexture History;
			ShaderStaticSampler HistorySampler { SamplerDesc::Create<TextureFilter2::Linear, TextureAddressMode::ClampToEdge>() };
			ShaderReadBuffer LightTouched;
			ShaderPushConstants<RTShadowDenoiserTileClassificationParams> Constants { {}, ShaderType::Compute };
		};

		static void Bind(ShaderBinder& Binder, const Parameters& Params)
		{
			Binder.Bind(Params.PackedTilesBuffer, 0, 0);
			Binder.Bind(Params.Normals, 0, 1);
			Binder.Bind(Params.Depth, 0, 2);
			Binder.Bind(Params.DepthHistory, 0, 3);
			Binder.Bind(Params.Velocity, 0, 4);
			Binder.Bind(Params.ReprojectionResult, 0, 5);
			Binder.Bind(Params.Moments, 0, 6);
			Binder.Bind(Params.MomentsHistory, 0, 7);
			Binder.Bind(Params.Metadata, 0, 8);
			Binder.Bind(Params.History, 0, 9);
			Binder.Bind(Params.HistorySampler, 0, 10);
			Binder.Bind(Params.LightTouched, 0, 11);
			Binder.Bind(Params.Constants);
		}
	};

	struct RTShadowDenoiserFilterShader
	{
		static constexpr const char* Path = "./PrecompiledShaders/RayTracedShadows/DenoiserShadowsFilter.csd";

		struct Permutation {};
		static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder) {}

		struct Parameters
		{
			ShaderSampledTexture Normals;
			ShaderSampledTexture Depth { TextureBindingFlags::AspectDepth };
			ShaderReadStorageTexture Input;
			ShaderReadStorageTexture Metadata;
			ShaderStorageTexture Output;
			ShaderStorageTexture History;
			ShaderReadBuffer LightTouched;
			ShaderPushConstants<RTShadowDenoiserFilterParams> Constants { {}, ShaderType::Compute };
		};

		static void Bind(ShaderBinder& Binder, const Parameters& Params)
		{
			Binder.Bind(Params.Normals, 0, 0);
			Binder.Bind(Params.Depth, 0, 1);
			Binder.Bind(Params.Input, 0, 2);
			Binder.Bind(Params.Metadata, 0, 3);
			Binder.Bind(Params.Output, 0, 4);
			Binder.Bind(Params.History, 0, 5);
			Binder.Bind(Params.LightTouched, 0, 6);
			Binder.Bind(Params.Constants);
		}
	};

	// Group counts of the denoiser dispatches at a render size, shared by direct and indirect paths.
	struct RTShadowDenoiserGroups
	{
		iVector2 Prepare; // prepare shader iterates over 4x4 tiles of 8x4 pixels
		iVector2 Tiles;   // tile classification and filter: 8x8 pixel groups
	};

	static RTShadowDenoiserGroups GetDenoiserGroups(iVector2 RenderSize)
	{
		const iVector2 PackedTiles = iVector2((RenderSize.X + 7) / 8, (RenderSize.Y + 3) / 4);
		return { (PackedTiles + 3) / 4, iVector2((RenderSize.X + 7) / 8, (RenderSize.Y + 7) / 8) };
	}

	// Two VkDispatchIndirectCommand records per dense light index; mirrored in DenoiserShadowsArgs.hlsl.
	static constexpr u32 RTShadowDenoiseArgsStride        = 6 * sizeof(u32);
	static constexpr u32 RTShadowDenoiseArgsPrepareOffset = 0;
	static constexpr u32 RTShadowDenoiseArgsTilesOffset   = 3 * sizeof(u32);

	struct RTShadowDenoiseArgsParams
	{
		u32 LightCount      = 0;
		u32 FirstRectRecord = 0;
		iVector2 RenderSize{};
	};

	struct RTShadowDenoiseArgsShader
	{
		static constexpr const char* Path = "./PrecompiledShaders/RayTracedShadows/DenoiserShadowsArgs.csd";

		struct Permutation {};
		static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder) {}

		struct Parameters
		{
			ShaderReadBuffer LightTouched;
			ShaderWriteBuffer Args;
			ShaderPushConstants<RTShadowDenoiseArgsParams> Constants { {}, ShaderType::Compute };
		};

		static void Bind(ShaderBinder& Binder, const Parameters& Params)
		{
			Binder.Bind(Params.LightTouched, 0, 0);
			Binder.Bind(Params.Args, 0, 1);
			Binder.Bind(Params.Constants);
		}
	};

	// Returns -1 when lights are denoised over the whole screen (skipping off, or no tile data this frame).
	static RenderGraphBufferRef BuildDenoiseIndirectArgs(RenderGraph& Graph, const RenderView& View, const DeferredRenderContext& Context)
	{
		const u32 LightCount = (u32)Graph.Scene->Lights.Size();
		const u32 FirstRect  = Context.GetLightRectRecord(0, false);

		if (!CVar_SkipUntouchedRTShadowDenoise.GetValue() || LightCount == 0 || FirstRect == ~0u)
		{
			return -1;
		}

		// The graph pools buffers by exact size. Round the capacity up so adding or removing lights
		// (or views with different light counts) reuses one buffer instead of reallocating.
		u64 Capacity = 64;
		while (Capacity < LightCount)
		{
			Capacity *= 2;
		}

		const RenderGraphBufferRef Args = Graph.CreateBuffer(BufferDesc(Capacity * RTShadowDenoiseArgsStride, BufferType::IndirectArgs), "RTShadowDenoiseIndirectArgs");

		RTShadowDenoiseArgsShader::Parameters ArgsParams;
		ArgsParams.LightTouched = Context.LightTouchedRef;
		ArgsParams.Args = Args;
		ArgsParams.Constants.Value = {
			.LightCount     = LightCount,
			.FirstRectRecord = FirstRect,
			.RenderSize      = View.RenderSize,
		};

		RenderPassParameters Parameters;
		RenderPassDependencies Dependencies(Graph.Allocator);
		Dependencies.Bind<RTShadowDenoiseArgsShader>(ArgsParams);

		Graph.AddPass("BuildRTShadowDenoiseArgs", RenderGraphPassType::Compute, Parameters, Dependencies, [ArgsParams, LightCount](RenderGraphContext& Context)
		{
			ComputePipeline* Pipeline = GetComputePipeline<RTShadowDenoiseArgsShader>(Context, {});
			Context.CommandBuffer->BindComputePipeline(Pipeline);
			Context.BindComputeParameters<RTShadowDenoiseArgsShader>(Pipeline, ArgsParams);
			Context.CommandBuffer->Dispatch((LightCount + 63) / 64, 1, 1);
		});

		return Args;
	}

	// Either an indirect record for this light or a direct group count.
	static void DispatchDenoise(RenderGraphContext& Context, RenderGraphBufferRef Args, u32 Offset, iVector2 Groups)
	{
		if (Args != -1)
		{
			Context.CommandBuffer->DispatchIndirect(Context.GetRenderGraphBuffer(Args).get(), Offset);
		}
		else
		{
			Context.CommandBuffer->Dispatch((u32)Groups.X, (u32)Groups.Y, 1);
		}
	}

	// implements AMD FidelityFX Shadow Denoiser
	// Which bits of DeferredRenderContext::LightTouched gate one light's denoiser work.
	struct RTShadowDenoiserTouched
	{
		RenderGraphBufferRef Buffer = -1;
		u32 LightIndex = ~0u;
		u32 RectRecord     = ~0u; // this frame's screen box in Buffer; ~0u denoises the whole screen
		u32 PrevRectRecord = ~0u; // box last frame's history is valid in; ~0u: whole screen
		RenderGraphBufferRef Args = -1; // indirect dispatch records, indexed by LightIndex
	};

	static RTShadowDenoiserTouched GetDenoiserTouched(const DeferredRenderContext& Context, const RTShadowDenoiserHistory& History, u32 LightIndex, RenderGraphBufferRef Args)
	{
		// Last frame's box limits the history whether or not this frame uses one.
		const u32 PrevRectRecord = History.Valid && History.LastPartial ? Context.GetLightRectRecord(History.LastLightIndex, true) : ~0u;

		if (!CVar_SkipUntouchedRTShadowDenoise.GetValue())
		{
			return RTShadowDenoiserTouched { .Buffer = Context.LightTouchedRef, .LightIndex = LightIndex, .PrevRectRecord = PrevRectRecord };
		}

		return RTShadowDenoiserTouched {
			.Buffer         = Context.LightTouchedRef,
			.LightIndex     = LightIndex,
			.RectRecord     = Context.GetLightRectRecord(LightIndex, false),
			.PrevRectRecord = PrevRectRecord,
			.Args           = Args,
		};
	}

	// One light's denoiser parameters for every stage. The lights are collected first and each
	// stage is then recorded as one pass over all of them (AddDenoisePasses), so the GPU waits at a
	// barrier once per stage rather than once per light and stage.
	struct RTShadowDenoiseLight
	{
		bool Packed = false; // the trace wrote packed masks; no prepare stage
		RenderGraphBufferRef Args = -1;
		u32 PrepareArgsOffset = 0;
		u32 TilesArgsOffset   = 0;
		RTShadowDenoiserPrepareShader::Parameters PrepareParams;
		RTShadowDenoiserTileClassificationShader::Parameters TileParams;
		RTShadowDenoiserFilterShader::Parameters FilterParams[3];
	};

	// Fixed-capacity array in graph frame memory, which lives until the graph has executed. It is
	// allocated once at its final size: the frame allocator never frees, so a growing container
	// would leave every outgrown copy behind.
	struct RTShadowDenoiseList
	{
		static_assert(std::is_trivially_destructible_v<RTShadowDenoiseLight>, "frame memory is released without destructors");

		RTShadowDenoiseLight* Data = nullptr;
		u32 Count    = 0;
		u32 Capacity = 0;

		RTShadowDenoiseList(RenderGraphAllocator& Allocator, u32 InCapacity) : Capacity(InCapacity)
		{
			if (Capacity > 0)
			{
				void* Raw = Allocator.Allocate(sizeof(RTShadowDenoiseLight) * Capacity + alignof(RTShadowDenoiseLight));
				Data = reinterpret_cast<RTShadowDenoiseLight*>((reinterpret_cast<uintptr_t>(Raw) + alignof(RTShadowDenoiseLight) - 1) & ~uintptr_t(alignof(RTShadowDenoiseLight) - 1));
			}
		}

		RTShadowDenoiseLight& Add()
		{
			COLUMBUS_ASSERT(Count < Capacity);
			return *new (&Data[Count++]) RTShadowDenoiseLight();
		}
	};

	// A view of lights in an RTShadowDenoiseList, cheap to capture in pass lambdas.
	struct RTShadowDenoiseSpan
	{
		const RTShadowDenoiseLight* Data = nullptr;
		u32 Count = 0;

		const RTShadowDenoiseLight* begin() const { return Data; }
		const RTShadowDenoiseLight* end() const { return Data + Count; }
		bool empty() const { return Count == 0; }
	};

	// Declares the light's denoiser resources and, when Render, adds its parameters to Lights.
	// Returns the texture deferred lighting reads, written by the light's final filter pass.
	RenderGraphTextureRef SetupRTShadowDenoise(RenderGraph& Graph, const RenderView& View, const SceneTextures& Textures, RenderGraphTextureRef Shadow, RTShadowDenoiserHistory& History, const RTShadowDenoiserTouched& Touched, bool Render, bool Packed, RTShadowDenoiseList& Lights)
	{
		iVector2 ShadowSize = View.RenderSize;

		// 8x4 tiles
		iVector2 TilesSize = iVector2((ShadowSize.X + 7) / 8, (ShadowSize.Y + 3) / 4);
		// 8x8 tiles
		iVector2 FilterTilesSize = iVector2((ShadowSize.X + 7) / 8, (ShadowSize.Y + 7) / 8);

		TextureDesc2 HistoryMomentsDesc { .Usage = TextureUsage::StorageSampled, .Width = (u32)ShadowSize.X, .Height = (u32)ShadowSize.Y, .Format = TextureFormat::R11G11B10F, };
		TextureDesc2 HistoryShadowDesc { .Usage = TextureUsage::StorageSampled, .Width = (u32)ShadowSize.X, .Height = (u32)ShadowSize.Y, .Format = TextureFormat::RG16F, };
		const bool bMomentsHistoryInvalidated = Graph.CreateHistoryTexture(&History.Moments, HistoryMomentsDesc, "RayTracedShadows Moments History");
		const bool bShadowHistoryInvalidated = Graph.CreateHistoryTexture(&History.Shadow, HistoryShadowDesc, "RayTracedShadows Shadow History");
		const bool bFirstFrame = !History.Valid || bMomentsHistoryInvalidated || bShadowHistoryInvalidated;

		TextureDesc2 TilesDesc { .Usage = TextureUsage::Storage, .Width = (u32)TilesSize.X, .Height = (u32)TilesSize.Y, .Format = TextureFormat::R32UInt, };
		TextureDesc2 MetadataDesc { .Usage = TextureUsage::Storage, .Width = (u32)FilterTilesSize.X, .Height = (u32)FilterTilesSize.Y, .Format = TextureFormat::R8UInt, };
		TextureDesc2 ReprojectionDesc { .Usage = TextureUsage::Storage, .Width = (u32)ShadowSize.X, .Height = (u32)ShadowSize.Y, .Format = TextureFormat::RG16F, };
		TextureDesc2 ResultDesc { .Usage = TextureUsage::StorageSampled, .Width = (u32)ShadowSize.X, .Height = (u32)ShadowSize.Y, .Format = TextureFormat::R8, };

		// Declare the workspace even for skipped lights. The graph reserves these pooled
		// textures without GPU work, so camera motion cannot evict and reallocate them.
		const auto RTShadowTiles      = Packed ? Shadow : Graph.CreateTexture(TilesDesc, "RayTracedShadowTiles (8x4)");
		const auto Moments            = Graph.CreateTexture(HistoryMomentsDesc, "RayTracedShadowsMoments");
		const auto Metadata           = Graph.CreateTexture(MetadataDesc, "RayTracedShadowsMetadata");
		const auto ReprojectionResult = Graph.CreateTexture(ReprojectionDesc, "RayTracedShadowsReprojectionResult");

		const auto DenoisedResult = Graph.CreateTexture(ResultDesc, "ShadowDenoised");
		const auto TmpHistory0    = Graph.CreateTexture(HistoryShadowDesc, "ShadowDenoiserFilterTmpHistory0");
		const auto TmpHistory1    = Graph.CreateTexture(HistoryShadowDesc, "ShadowDenoiserFilterTmpHistory1");

		// Each filter pass writes only one of its two outputs; the other is bound to a 1x1 dummy.
		// Per light, because one batched stage dispatches every light without barriers between.
		const auto DummyFinal   = Graph.CreateTexture(TextureDesc2 { .Usage = TextureUsage::Storage, .Width = 1, .Height = 1, .Format = TextureFormat::R8 }, "ShadowDenoiserDummyFinalOutput");
		const auto DummyHistory = Graph.CreateTexture(TextureDesc2 { .Usage = TextureUsage::Storage, .Width = 1, .Height = 1, .Format = TextureFormat::RG16F }, "ShadowDenoiserDummyHistoryOutput");

		// Read by GetDenoiserTouched for this light's next frame, so update after it ran.
		History.Valid = Render;
		History.LastLightIndex = Render ? Touched.LightIndex : ~0u;
		History.LastPartial    = Render && Touched.RectRecord != ~0u;

		if (!Render)
		{
			return Shadow;
		}

		RTShadowDenoiseLight& Light = Lights.Add();
		Light.Packed            = Packed;
		Light.Args              = Touched.Args;
		Light.PrepareArgsOffset = Touched.LightIndex * RTShadowDenoiseArgsStride + RTShadowDenoiseArgsPrepareOffset;
		Light.TilesArgsOffset   = Touched.LightIndex * RTShadowDenoiseArgsStride + RTShadowDenoiseArgsTilesOffset;

		const u32 Indirect = Touched.Args != -1;

		// Prepare
		Light.PrepareParams.InputBuffer = Shadow;
		Light.PrepareParams.PackedOutputBuffer = RTShadowTiles;
		Light.PrepareParams.LightTouched = Touched.Buffer;
		Light.PrepareParams.Constants.Value = {
			.BufferDimensions = ShadowSize,
			.PackedBufferDimensions = TilesSize,
			.RectRecord = Touched.RectRecord,
			.Indirect = Indirect,
		};

		// Tile classification
		{
			Matrix InvViewProjection = View.CameraCur.GetViewProjection().GetInverted();
			Matrix InvProjection = View.CameraCur.GetProjectionMatrix().GetInverted();

			// Camera-relative current-view -> previous-view transform.
			// M = R_prev * T(delta) * R_cur^-1, with delta = curPos - prevPos.
			// Jitter only affects the projection matrix (not view/pos), so CameraCur/Prev are safe here.
			// Keeping it camera-relative avoids the float32 precision loss of PrevVP*InvCurVP when the
			// camera is far from the world origin (the "fly around the level -> rejection" bug).
			Matrix Rcur = View.CameraCur.GetViewMatrix();
			Rcur.M[0][3] = Rcur.M[1][3] = Rcur.M[2][3] = 0.0f;
			Matrix Rprev = View.CameraPrev.GetViewMatrix();
			Rprev.M[0][3] = Rprev.M[1][3] = Rprev.M[2][3] = 0.0f;
			Matrix InvRcur = Rcur.GetInverted();

			Vector3 camDelta = View.CameraCur.Pos - View.CameraPrev.Pos;
			Matrix Tdelta; // identity
			Tdelta.M[0][3] = camDelta.X;
			Tdelta.M[1][3] = camDelta.Y;
			Tdelta.M[2][3] = camDelta.Z;

			Matrix ViewToPrevView = Rprev * Tdelta * InvRcur;

			RTShadowDenoiserTileClassificationShader::Parameters& TileParams = Light.TileParams;
			TileParams.PackedTilesBuffer = RTShadowTiles;
			TileParams.Normals = Textures.GBufferNormal;
			TileParams.Depth = Textures.GBufferDS;
			if (Textures.History.Depth)
			{
				TileParams.DepthHistory = Textures.History.Depth;
			}
			else
			{
				TileParams.DepthHistory = Textures.GBufferDS;
			}
			TileParams.Velocity = Textures.Velocity;
			TileParams.ReprojectionResult = ReprojectionResult;
			TileParams.Moments = Moments;
			TileParams.MomentsHistory = History.Moments;
			TileParams.Metadata = Metadata;
			TileParams.History = History.Shadow;
			TileParams.LightTouched = Touched.Buffer;
			TileParams.Constants.Value = {
				.InvViewProjectionMatrix = InvViewProjection,
				.InvProjectionMatrix = InvProjection,
				.ViewToPrevViewMatrix = ViewToPrevView,
				.CameraPosition = View.CameraCur.Pos,
				.BufferDimensions = ShadowSize,
				.PackedBufferDimensions = FilterTilesSize,
				.FirstFrame = bFirstFrame,
				.RectRecord = Touched.RectRecord,
				.Indirect = Indirect,
				.PrevRectRecord = Touched.PrevRectRecord,
			};
		}

		// Filter: pass 0's output is next frame's history (FFX SCRATCH1), pass 2's the result.
		const auto ShadowHistoryFeedback = TmpHistory0;
		{
			RenderGraphTextureRef CurrentFilterInput = ReprojectionResult;
			const u32 StepSizes[] = { 1, 2, 4 };

			for (int i = 0; i < 3; i++)
			{
				const bool bFinalPass = i == 2;
				const RenderGraphTextureRef FilterOutput = (i == 0) ? TmpHistory0 : (i == 1) ? TmpHistory1 : DenoisedResult;

				RTShadowDenoiserFilterShader::Parameters& FilterParams = Light.FilterParams[i];
				FilterParams.Normals = Textures.GBufferNormal;
				FilterParams.Depth = Textures.GBufferDS;
				FilterParams.Input = CurrentFilterInput;
				FilterParams.Metadata = Metadata;
				FilterParams.Output = bFinalPass ? DenoisedResult : DummyFinal;
				FilterParams.History = bFinalPass ? DummyHistory : FilterOutput;
				FilterParams.LightTouched = Touched.Buffer;
				FilterParams.Constants.Value = {
					.InvProjectionMatrix = View.CameraCur.GetProjectionMatrix().GetInverted(),
					.BufferDimensions = ShadowSize,
					.PassIndex = (u32)i,
					.StepSize = StepSizes[i],
					.RectRecord = Touched.RectRecord,
					.Indirect = Indirect,
				};

				CurrentFilterInput = FilterOutput;
			}
		}

		Graph.ExtractTexture(Moments, &History.Moments);
		// Persist filter pass 0's output (lightly filtered mean+variance), NOT the final pass-2 result.
		// This matches FFX: tile classification reads this as shadow_previous next frame.
		Graph.ExtractTexture(ShadowHistoryFeedback, &History.Shadow);

		return DenoisedResult;
	}

	// Records the denoiser for all jobs, one graph pass per stage. Barriers go before each pass,
	// so within a stage the lights' dispatches overlap freely.
	// Records the denoiser for Lights, one graph pass per stage. Barriers go before each pass, so
	// within a stage the lights' dispatches overlap freely. Lights must live in graph frame memory.
	static void AddDenoisePasses(RenderGraph& Graph, const SceneTextures& Textures, RTShadowDenoiseSpan Lights)
	{
		if (Lights.empty())
		{
			return;
		}

		RENDER_GRAPH_SCOPED_MARKER(Graph, "Raytraced Shadows Denoise", Shadows);

		const iVector2 RenderSize      = Lights.Data[0].TileParams.Constants.Value.BufferDimensions;
		const iVector2 PrepareGroups   = GetDenoiserGroups(RenderSize).Prepare;
		const iVector2 FilterTilesSize = GetDenoiserGroups(RenderSize).Tiles;

		const auto ReadArgs = [Lights](RenderPassDependencies& Dependencies)
		{
			// Every job shares the frame's args buffer, or none uses one.
			if (Lights.Data[0].Args != -1)
			{
				Dependencies.ReadBuffer(Lights.Data[0].Args, VK_ACCESS_INDIRECT_COMMAND_READ_BIT, VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT);
			}
		};

		// Prepare
		{
			RenderGraphDynamicArray<const RTShadowDenoiseLight*> PrepareLights(Graph.Allocator);
			PrepareLights.reserve(Lights.Count);
			RenderPassDependencies Dependencies(Graph.Allocator);

			for (const RTShadowDenoiseLight& Light : Lights)
			{
				if (!Light.Packed)
				{
					PrepareLights.push_back(&Light);
					Dependencies.Bind<RTShadowDenoiserPrepareShader>(Light.PrepareParams);
				}
			}

			if (!PrepareLights.empty())
			{
				ReadArgs(Dependencies);
				RenderPassParameters Parameters;

				Graph.AddPass("ShadowDenoisePrepare", RenderGraphPassType::Compute, Parameters, Dependencies, [PrepareLights, PrepareGroups](RenderGraphContext& Context)
				{
					RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterRayTracedShadowsDenoise, Context);
					RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterRTShadowsDenoisePrepare, Context);

					ComputePipeline* Pipeline = GetComputePipeline<RTShadowDenoiserPrepareShader>(Context, RTShadowDenoiserPrepareShader::Permutation {});
					Context.CommandBuffer->BindComputePipeline(Pipeline);

					for (const RTShadowDenoiseLight* Light : PrepareLights)
					{
						Context.BindComputeParameters<RTShadowDenoiserPrepareShader>(Pipeline, Light->PrepareParams);
						DispatchDenoise(Context, Light->Args, Light->PrepareArgsOffset, PrepareGroups);
					}
				});
			}
		}

		// Tile classification
		{
			RenderPassDependencies Dependencies(Graph.Allocator);
			for (const RTShadowDenoiseLight& Light : Lights)
			{
				Dependencies.Bind<RTShadowDenoiserTileClassificationShader>(Light.TileParams);
			}
			ReadArgs(Dependencies);
			RenderPassParameters Parameters;

			Graph.AddPass("ShadowDenoiseTileClassification", RenderGraphPassType::Compute, Parameters, Dependencies,
			[Lights, Textures, FilterTilesSize](RenderGraphContext& Context)
			{
				RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterRayTracedShadowsDenoise, Context);
				RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterRTShadowsDenoiseTileClassification, Context);

				if (Textures.History.Depth)
				{
					Context.CommandBuffer->TransitionImageLayout(Textures.History.Depth, VK_IMAGE_LAYOUT_GENERAL);
				}

				ComputePipeline* Pipeline = GetComputePipeline<RTShadowDenoiserTileClassificationShader>(Context, RTShadowDenoiserTileClassificationShader::Permutation {});
				Context.CommandBuffer->BindComputePipeline(Pipeline);

				for (const RTShadowDenoiseLight& Light : Lights)
				{
					Context.BindComputeParameters<RTShadowDenoiserTileClassificationShader>(Pipeline, Light.TileParams);
					DispatchDenoise(Context, Light.Args, Light.TilesArgsOffset, FilterTilesSize);
				}
			});
		}

		// Filter
		{
			RENDER_GRAPH_SCOPED_MARKER(Graph, "Raytraced Shadows Denoise Filter", Shadows);

			for (int i = 0; i < 3; i++)
			{
				RenderPassDependencies Dependencies(Graph.Allocator);
				for (const RTShadowDenoiseLight& Light : Lights)
				{
					Dependencies.Bind<RTShadowDenoiserFilterShader>(Light.FilterParams[i]);
				}
				ReadArgs(Dependencies);
				RenderPassParameters Parameters;

				Graph.AddPass("ShadowDenoiseFilter", RenderGraphPassType::Compute, Parameters, Dependencies,
				[Lights, i, FilterTilesSize](RenderGraphContext& Context)
				{
					RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterRayTracedShadowsDenoise, Context);
					RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterRTShadowsDenoiseFilter, Context);

					ComputePipeline* Pipeline = GetComputePipeline<RTShadowDenoiserFilterShader>(Context, RTShadowDenoiserFilterShader::Permutation {});
					Context.CommandBuffer->BindComputePipeline(Pipeline);

					for (const RTShadowDenoiseLight& Light : Lights)
					{
						Context.BindComputeParameters<RTShadowDenoiserFilterShader>(Pipeline, Light.FilterParams[i]);
						DispatchDenoise(Context, Light.Args, Light.TilesArgsOffset, FilterTilesSize);
					}
				});
			}
		}
	}

	static void ClearPackedShadowMasks(RenderGraph& Graph, const RenderGraphDynamicArray<ShaderStorageTexture>& Outputs, const RTShadowOutputModes& Modes)
	{
		RenderGraphDynamicArray<RenderGraphTextureRef> Masks(Graph.Allocator);
		RenderPassParameters Parameters;
		RenderPassDependencies Dependencies(Graph.Allocator);

		for (u32 i = 0; i < Outputs.size(); i++)
		{
			if (Modes.IsPacked(i))
			{
				Masks.push_back(Outputs[i].Ref);
				Dependencies.Write(Outputs[i].Ref, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
			}
		}

		if (Masks.empty())
		{
			return;
		}

		Graph.AddPass("ClearRTShadowMasks", RenderGraphPassType::Compute, Parameters, Dependencies,
			[Masks = std::move(Masks)](RenderGraphContext& Context)
			{
				RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterRayTracedShadows, Context);

				for (const auto Mask : Masks)
				{
					Context.CommandBuffer->MemsetTexture(Context.GetRenderGraphTexture(Mask).get(), Vector4(0));
				}
			}
		);
	}

	static void TraceRayTracedShadows(RenderGraph& Graph, const RenderView& View, const SceneTextures& Textures, RenderGraphBufferRef LightTiles, RenderGraphDynamicArray<ShaderStorageTexture> Outputs, bool DirectPacked, RTShadowOutputModes OutputModes, u32 CheckerboardFrame, u32 LightId = 0)
	{
		const bool Fused = LightTiles != -1;

		if (DirectPacked)
		{
			ClearPackedShadowMasks(Graph, Outputs, OutputModes);
		}

		RTShadowTraceShader::Parameters TraceParams;
		TraceParams.InputDepth = Textures.GBufferDS;
		TraceParams.InputNormal = Textures.GBufferNormal;
		TraceParams.VisBuffer   = Textures.VisBuffer;
		TraceParams.FrontDepth  = Textures.Front.HasWater() ? Textures.Front.Depth : Textures.GBufferDS;
		if (Textures.Front.HasWater())
			TraceParams.FrontWater = Textures.Front.Water;
		else
			TraceParams.FrontWater = Textures.VisBuffer; // not read
		TraceParams.LightTiles = LightTiles;
		TraceParams.DirectPacked = DirectPacked;
		TraceParams.OutputModes.Value = OutputModes;
		TraceParams.OutputShadows.Set(Outputs.data(), (u32)Outputs.size());
		TraceParams.Constants.Value = { .LightId = LightId, .ShadowCount = (u32)Outputs.size(), .SkipUnlit = CVar_SkipUnlitRTShadows.GetValue() ? 1u : 0u, .CheckerboardFrame = CheckerboardFrame, .HasWater = Textures.Front.HasWater() ? 1u : 0u };

		RenderPassParameters Parameters;
		RenderPassDependencies Dependencies(Graph.Allocator);
		Dependencies.Bind<RTShadowTraceShader>(TraceParams);

		Graph.AddPass(Fused ? "RayTraceShadowsFused" : "RayTraceShadow", RenderGraphPassType::Compute, Parameters, Dependencies,
			[TraceParams, View, Fused, DirectPacked, Outputs = std::move(Outputs)](RenderGraphContext& Context)
			{
				RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterRayTracedShadows, Context);

				GPUCamera UpdatedCamera = GPUCamera(View.CameraCur);
				Context.Scene->Dirty = Context.Scene->MainCamera != UpdatedCamera; // TODO: move to the main rendering system
				Context.Scene->MainCamera = UpdatedCamera;

				RTShadowTraceShader::Parameters Parameters = TraceParams;
				Parameters.OutputShadows.Set(Outputs.data(), (u32)Outputs.size());
				Parameters.AccelerationStructure = Context.Scene->TLAS;
				Parameters.Constants.Value.Random = (u32)(rand() % 2000);

				RayTracingPipeline* Pipeline = GetRayTracingPipeline<RTShadowTraceShader>(Context, { Fused ? 1 : 0, DirectPacked ? 1 : 0 }, {});
				Context.CommandBuffer->BindRayTracingPipeline(Pipeline);
				Context.BindRayTracingParameters<RTShadowTraceShader>(Pipeline, Parameters);

				iVector2 DispatchSize = DirectPacked ? (View.RenderSize + iVector2(7, 3)) / iVector2(8, 4) * iVector2(8, 4) : View.RenderSize;

				// One thread per checkerboard pair: half the columns, and whole 2x2 blocks vertically
				// so a partner below an odd last row is still reached.
				if (Parameters.Constants.Value.CheckerboardFrame != ~0u)
				{
					DispatchSize = iVector2((DispatchSize.X + 1) / 2, (DispatchSize.Y + 1) / 2 * 2);
				}
				Context.CommandBuffer->TraceRays(Pipeline, DispatchSize.X, DispatchSize.Y, 1);
			}
		);
	}

	void RayTracedShadowsPass(RenderGraph& Graph, const RenderView& View, const SceneTextures& Textures, DeferredRenderContext& DeferredContext)
	{
		RENDER_GRAPH_SCOPED_MARKER(Graph, "RayTracedShadows", Shadows);

		TextureDesc2 Desc {
			.Usage = TextureUsage::Storage,
			.Width = (u32)View.RenderSize.X,
			.Height = (u32)View.RenderSize.Y,
			.Format = TextureFormat::R8,
		};

		const bool Fused        = CVar_FuseRTShadows.GetValue() && DeferredContext.LightTiles != -1;
		const bool DirectPacked = CVar_PackRTShadows.GetValue() && Cvar_Denoiser.GetValue();
		RTShadowOutputModes OutputModes;

		// Alternates per view, so trace and prepare of one frame agree and frames alternate halves.
		const bool Checkerboard = CVar_CheckerboardRTShadows.GetValue() && Cvar_Denoiser.GetValue();
		const u32 CheckerboardFrame = Checkerboard ? (DeferredContext.RTShadowCheckerboardFrame++ & 1) : ~0u;

		// Lights denoised this frame, sizing the list once; the args are built only if there are any.
		u32 DenoisedLightCount = 0;
		if (Cvar_Denoiser.GetValue())
		{
			for (int i = 0; i < Graph.Scene->Lights.Size(); i++)
			{
				DenoisedLightCount += DeferredContext.Shadows.Frame.Lights[i].RTShadowMaskIndex != ~0u && Graph.Scene->Lights[i].NeedsRTShadowDenoiser();
			}
		}

		const RenderGraphBufferRef DenoiseArgs = DenoisedLightCount > 0 ? BuildDenoiseIndirectArgs(Graph, View, DeferredContext) : -1;
		RTShadowDenoiseList DenoiseLights(Graph.Allocator, DenoisedLightCount);

		RenderGraphDynamicArray<RenderGraphTextureRef> ShadowOutputs(Graph.Allocator);
		RenderGraphDynamicArray<ShaderStorageTexture> Outputs(Graph.Allocator);
		ShadowOutputs.resize(Graph.Scene->Lights.Size(), -1);
		Outputs.reserve(DeferredContext.Shadows.Frame.RTLightCount);

		// Reserve masks even for culled lights, preserving the existing resource working set.
		for (int i = 0; i < Graph.Scene->Lights.Size(); i++)
		{
			const auto& Light = DeferredContext.Shadows.Frame.Lights[i];
			const bool UsesRT = (Light.Flags & ELightFlags::Shadow) != 0 && (Light.Flags & ELightFlags::RayTracedShadow) != 0;

			if (!UsesRT)
			{
				continue;
			}

			const bool Packed = DirectPacked && Graph.Scene->Lights[i].NeedsRTShadowDenoiser();
			TextureDesc2 OutputDesc = Desc;

			if (Packed)
			{
				OutputDesc.Width  = (Desc.Width + 7) / 8;
				OutputDesc.Height = (Desc.Height + 3) / 4;
				OutputDesc.Format = TextureFormat::R32UInt;
			}

			ShadowOutputs[i] = Graph.CreateTexture(OutputDesc, Packed ? "RayTracedShadowTiles (8x4)" : "RayTracedShadow");

			if (Fused && Light.RTShadowMaskIndex != ~0u)
			{
				COLUMBUS_ASSERT(Light.RTShadowMaskIndex == Outputs.size());

				if (Packed)
				{
					OutputModes.SetPacked(Light.RTShadowMaskIndex);
				}

				// Only denoised masks: the rest are read by lighting as traced.
				if (Checkerboard && Graph.Scene->Lights[i].NeedsRTShadowDenoiser())
				{
					OutputModes.SetCheckerboard(Light.RTShadowMaskIndex);
				}

				ShaderStorageTexture Output;
				Output = ShadowOutputs[i];
				Outputs.push_back(Output);
			}
		}

		if (!Outputs.empty())
		{
			TraceRayTracedShadows(Graph, View, Textures, DeferredContext.LightTiles, std::move(Outputs), DirectPacked, OutputModes, CheckerboardFrame);
		}

		for (int i = 0; i < Graph.Scene->Lights.Size(); i++)
		{
			GPULight&   Light         = Graph.Scene->Lights[i];
			const auto& PreparedLight = DeferredContext.Shadows.Frame.Lights[i];
			const bool UsesRT  = ShadowOutputs[i] != -1;
			const bool Render  = PreparedLight.RTShadowMaskIndex != ~0u;
			const bool Denoise = Cvar_Denoiser.GetValue() && Light.NeedsRTShadowDenoiser();
			const bool Packed  = DirectPacked && Denoise;

			if (!UsesRT)
			{
				continue;
			}

			RenderGraphTextureRef RTShadow = ShadowOutputs[i];

			if (!Render)
			{
				if (Denoise)
				{
					auto& History = DeferredContext.Shadows.RTHistories[ShadowLightKey(*Graph.Scene, i)];
					SetupRTShadowDenoise(Graph, View, Textures, RTShadow, History, GetDenoiserTouched(DeferredContext, History, (u32)i, DenoiseArgs), false, Packed, DenoiseLights);
				}

				continue;
			}

			if (!Fused)
			{
				RenderGraphDynamicArray<ShaderStorageTexture> SingleOutput(Graph.Allocator);
				ShaderStorageTexture Output;
				Output = RTShadow;
				SingleOutput.push_back(Output);
				RTShadowOutputModes SingleModes;

				if (Packed)
				{
					SingleModes.SetPacked(0);
				}

				if (Checkerboard && Denoise)
				{
					SingleModes.SetCheckerboard(0);
				}

				TraceRayTracedShadows(Graph, View, Textures, -1, std::move(SingleOutput), DirectPacked, SingleModes, CheckerboardFrame, (u32)i);
			}

			if (Denoise)
			{
				auto& History = DeferredContext.Shadows.RTHistories[ShadowLightKey(*Graph.Scene, i)];
				RTShadow = SetupRTShadowDenoise(Graph, View, Textures, RTShadow, History, GetDenoiserTouched(DeferredContext, History, (u32)i, DenoiseArgs), true, Packed, DenoiseLights);
			}

			// TODO: improve that mechanism
			GPULightRenderInfo LightInfo {
				.RTShadow = RTShadow
			};
			DeferredContext.LightRenderInfos.push_back(LightInfo);
		}

		// After every trace, so each stage covers all lights.
		AddDenoisePasses(Graph, Textures, { DenoiseLights.Data, DenoiseLights.Count });
	}

}
