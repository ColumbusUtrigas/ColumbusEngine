#include "Common/Image/Image.h"
#include "Core/CVar.h"
#include "Graphics/Core/Types.h"
#include "Graphics/ShaderCache.h"
#include "RenderPasses.h"

#include <utility>

namespace Columbus
{

	ConsoleVariable<bool> CVar_FuseRTShadows("r.RTShadows.Fuse", "Trace tiled RT shadows in one raygen dispatch; requires r.TiledLights.", true);

	ConsoleVariable<bool> CVar_PackRTShadows("r.RTShadows.DirectPacked", "Write denoised RT shadows directly to 8x4 bit masks with atomics, bypassing compaction.", false);

	ConsoleVariable<bool> Cvar_Denoiser("r.RTShadows.Denoiser", "Controls whether shadow denoiser is active or not", true);

	DECLARE_GPU_PROFILING_COUNTER(GpuCounterRayTracedShadows);
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterRayTracedShadowsDenoise);

	IMPLEMENT_GPU_PROFILING_COUNTER("Raytraced Shadows", "RenderGraphGPU", GpuCounterRayTracedShadows);
	IMPLEMENT_GPU_PROFILING_COUNTER("Raytraced Shadows Denoise", "RenderGraphGPU", GpuCounterRayTracedShadowsDenoise);

	struct RTShadowParams
	{
		u32 Random      = 0;
		u32 LightId     = 0;
		u32 ShadowCount = 0;
	};

	// Matches the shader's uint4[8] constant-buffer layout; one bit per RT mask slot.
	struct RTShadowOutputModes
	{
		u32 PackedBits[8][4]{};

		bool IsPacked(u32 Index) const
		{
			return (PackedBits[Index / 128][(Index / 32) % 4] & (1u << (Index % 32))) != 0;
		}

		void SetPacked(u32 Index)
		{
			PackedBits[Index / 128][(Index / 32) % 4] |= 1u << (Index % 32);
		}
	};

	static_assert(RTShadowMaskDescriptorCount <= 1024);
	static_assert(sizeof(RTShadowOutputModes) == 128);

	struct RTShadowDenoiserPrepareParams
	{
		iVector2 BufferDimensions{};
		iVector2 PackedBufferDimensions{};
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
	};

	struct RTShadowDenoiserFilterParams
	{
		Matrix InvProjectionMatrix = Matrix(1.0f);
		iVector2 BufferDimensions{};
		u32 PassIndex = 0;
		u32 StepSize = 1;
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
			if (Params.DirectPacked)
			{
				Binder.Bind(Params.OutputModes, 3, 0);
			}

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
					Binder.Bind(Output, 2, Params.LightTiles.Ref != -1 ? 3 : 2, i);
				}
			}

			if (Params.LightTiles.Ref != -1)
			{
				Binder.Bind(Params.LightTiles, 2, 2);
			}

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
			ShaderPushConstants<RTShadowDenoiserPrepareParams> Constants { {}, ShaderType::Compute };
		};

		static void Bind(ShaderBinder& Binder, const Parameters& Params)
		{
			Binder.Bind(Params.InputBuffer, 0, 0);
			Binder.Bind(Params.PackedOutputBuffer, 0, 1);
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
			Binder.Bind(Params.Constants);
		}
	};

	struct RTShadowDenoiserDummies
	{
		RenderGraphTextureRef Final   = -1;
		RenderGraphTextureRef History = -1;
	};

	// implements AMD FidelityFX Shadow Denoiser
	RenderGraphTextureRef DenoiseRayTracedShadow(RenderGraph& Graph, const RenderView& View, const SceneTextures& Textures, RenderGraphTextureRef Shadow, RTShadowDenoiserHistory& History, RTShadowDenoiserDummies& Dummies, bool Render, bool Packed = false)
	{
		RENDER_GRAPH_SCOPED_MARKER(Graph, "Raytraced Shadows Denoise");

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

		if (Dummies.Final == -1)
		{
			// Only the active output is written; share format-correct bindings for the inactive slots.
			TextureDesc2 DummyDesc { .Usage = TextureUsage::Storage, .Width = 1, .Height = 1, .Format = TextureFormat::R8 };
			Dummies.Final = Graph.CreateTexture(DummyDesc, "ShadowDenoiserDummyFinalOutput");

			DummyDesc.Format = TextureFormat::RG16F;
			Dummies.History = Graph.CreateTexture(DummyDesc, "ShadowDenoiserDummyHistoryOutput");
		}

		History.Valid = Render;

		if (!Render)
		{
			return Shadow;
		}

		// Prepare
		if (!Packed)
		{
			RTShadowDenoiserPrepareShader::Parameters PrepareParams;
			PrepareParams.InputBuffer = Shadow;
			PrepareParams.PackedOutputBuffer = RTShadowTiles;
			PrepareParams.Constants.Value = {
				.BufferDimensions = ShadowSize,
				.PackedBufferDimensions = TilesSize,
			};

			RenderPassParameters Parameters;

			RenderPassDependencies Dependencies(Graph.Allocator);
			Dependencies.Bind<RTShadowDenoiserPrepareShader>(PrepareParams);

			Graph.AddPass("ShadowDenoisePrepare", RenderGraphPassType::Compute, Parameters, Dependencies, [TilesSize, PrepareParams](RenderGraphContext& Context)
			{
				RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterRayTracedShadowsDenoise, Context);

				iVector2 GroupCount = (TilesSize + 3) / 4; // prepare shader iterates over 4x4 tiles

				ComputePipeline* Pipeline = GetComputePipeline<RTShadowDenoiserPrepareShader>(Context, RTShadowDenoiserPrepareShader::Permutation {});
				Context.CommandBuffer->BindComputePipeline(Pipeline);
				Context.BindComputeParameters<RTShadowDenoiserPrepareShader>(Pipeline, PrepareParams);
				Context.CommandBuffer->Dispatch((u32)GroupCount.X, (u32)GroupCount.Y, 1);
			});
		}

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

			RTShadowDenoiserTileClassificationShader::Parameters TileParams;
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
			TileParams.Constants.Value = {
				.InvViewProjectionMatrix = InvViewProjection,
				.InvProjectionMatrix = InvProjection,
				.ViewToPrevViewMatrix = ViewToPrevView,
				.CameraPosition = View.CameraCur.Pos,
				.BufferDimensions = ShadowSize,
				.PackedBufferDimensions = FilterTilesSize,
				.FirstFrame = bFirstFrame,
			};

			RenderPassParameters Parameters;

			RenderPassDependencies Dependencies(Graph.Allocator);
			Dependencies.Bind<RTShadowDenoiserTileClassificationShader>(TileParams);

			Graph.AddPass("ShadowDenoiseTileClassification", RenderGraphPassType::Compute, Parameters, Dependencies,
			[TileParams, Textures, FilterTilesSize](RenderGraphContext& Context)
			{
				RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterRayTracedShadowsDenoise, Context);

				if (Textures.History.Depth)
				{
					Context.CommandBuffer->TransitionImageLayout(Textures.History.Depth, VK_IMAGE_LAYOUT_GENERAL);
				}

				ComputePipeline* Pipeline = GetComputePipeline<RTShadowDenoiserTileClassificationShader>(Context, RTShadowDenoiserTileClassificationShader::Permutation {});
				Context.CommandBuffer->BindComputePipeline(Pipeline);
				Context.BindComputeParameters<RTShadowDenoiserTileClassificationShader>(Pipeline, TileParams);
				Context.CommandBuffer->Dispatch((u32)FilterTilesSize.X, (u32)FilterTilesSize.Y, 1);
			});			
		}

		// Filter
		const auto ShadowHistoryFeedback = TmpHistory0; // filter pass 0 output -> next frame's history (FFX SCRATCH1)
		{
			RENDER_GRAPH_SCOPED_MARKER(Graph, "Raytraced Shadows Denoise Filter");

			RenderGraphTextureRef CurrentFilterInput = ReprojectionResult;
			const int NumPasses = 3;

			for (int i = 0; i < NumPasses; i++)
			{
				const bool bFinalPass = i == NumPasses - 1;
				const RenderGraphTextureRef FilterOutput = (i == 0) ? TmpHistory0 : (i == 1) ? TmpHistory1 : DenoisedResult;
				const RenderGraphTextureRef FinalOutputBinding = bFinalPass ? DenoisedResult : Dummies.Final;
				const RenderGraphTextureRef HistoryOutputBinding = bFinalPass ? Dummies.History : FilterOutput;

				const u32 StepSizes[] = { 1, 2, 4 };

				RTShadowDenoiserFilterShader::Parameters FilterParams;
				FilterParams.Normals = Textures.GBufferNormal;
				FilterParams.Depth = Textures.GBufferDS;
				FilterParams.Input = CurrentFilterInput;
				FilterParams.Metadata = Metadata;
				FilterParams.Output = FinalOutputBinding;
				FilterParams.History = HistoryOutputBinding;
				FilterParams.Constants.Value = {
					.InvProjectionMatrix = View.CameraCur.GetProjectionMatrix().GetInverted(),
					.BufferDimensions = ShadowSize,
					.PassIndex = (u32)i,
					.StepSize = StepSizes[i],
				};

				RenderPassParameters Parameters;

				RenderPassDependencies Dependencies(Graph.Allocator);
				Dependencies.Bind<RTShadowDenoiserFilterShader>(FilterParams);

				Graph.AddPass("ShadowDenoiseFilter", RenderGraphPassType::Compute, Parameters, Dependencies,
				[FilterParams, FilterTilesSize](RenderGraphContext& Context)
				{
					RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterRayTracedShadowsDenoise, Context);

					ComputePipeline* Pipeline = GetComputePipeline<RTShadowDenoiserFilterShader>(Context, RTShadowDenoiserFilterShader::Permutation {});
					Context.CommandBuffer->BindComputePipeline(Pipeline);
					Context.BindComputeParameters<RTShadowDenoiserFilterShader>(Pipeline, FilterParams);
					Context.CommandBuffer->Dispatch((u32)FilterTilesSize.X, (u32)FilterTilesSize.Y, 1);
				});

				CurrentFilterInput = FilterOutput;
			}
		}

		Graph.ExtractTexture(Moments, &History.Moments);
		// Persist filter pass 0's output (lightly filtered mean+variance), NOT the final pass-2 result.
		// This matches FFX: tile classification reads this as shadow_previous next frame.
		Graph.ExtractTexture(ShadowHistoryFeedback, &History.Shadow);

		return DenoisedResult;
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

	static void TraceRayTracedShadows(RenderGraph& Graph, const RenderView& View, const SceneTextures& Textures, RenderGraphBufferRef LightTiles, RenderGraphDynamicArray<ShaderStorageTexture> Outputs, bool DirectPacked, RTShadowOutputModes OutputModes, u32 LightId = 0)
	{
		const bool Fused = LightTiles != -1;

		if (DirectPacked)
		{
			ClearPackedShadowMasks(Graph, Outputs, OutputModes);
		}

		RTShadowTraceShader::Parameters TraceParams;
		TraceParams.Scene.UseCombinedSampler = false;
		TraceParams.InputDepth = Textures.GBufferDS;
		TraceParams.LightTiles = LightTiles;
		TraceParams.DirectPacked = DirectPacked;
		TraceParams.OutputModes.Value = OutputModes;
		TraceParams.OutputShadows.Set(Outputs.data(), (u32)Outputs.size());
		TraceParams.Constants.Value = { .LightId = LightId, .ShadowCount = (u32)Outputs.size() };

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

				const iVector2 DispatchSize = DirectPacked ? (View.RenderSize + iVector2(7, 3)) / iVector2(8, 4) * iVector2(8, 4) : View.RenderSize;
				Context.CommandBuffer->TraceRays(Pipeline, DispatchSize.X, DispatchSize.Y, 1);
			}
		);
	}

	void RayTracedShadowsPass(RenderGraph& Graph, const RenderView& View, const SceneTextures& Textures, DeferredRenderContext& DeferredContext)
	{
		RENDER_GRAPH_SCOPED_MARKER(Graph, "RayTracedShadows");

		TextureDesc2 Desc {
			.Usage = TextureUsage::Storage,
			.Width = (u32)View.RenderSize.X,
			.Height = (u32)View.RenderSize.Y,
			.Format = TextureFormat::R8,
		};

		const bool Fused        = CVar_FuseRTShadows.GetValue() && DeferredContext.LightTiles != -1;
		const bool DirectPacked = CVar_PackRTShadows.GetValue() && Cvar_Denoiser.GetValue();
		RTShadowOutputModes OutputModes;
		RTShadowDenoiserDummies DenoiserDummies;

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

				ShaderStorageTexture Output;
				Output = ShadowOutputs[i];
				Outputs.push_back(Output);
			}
		}

		if (!Outputs.empty())
		{
			TraceRayTracedShadows(Graph, View, Textures, DeferredContext.LightTiles, std::move(Outputs), DirectPacked, OutputModes);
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
					DenoiseRayTracedShadow(Graph, View, Textures, RTShadow, DeferredContext.Shadows.RTHistories[ShadowLightKey(*Graph.Scene, i)], DenoiserDummies, false, Packed);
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

				TraceRayTracedShadows(Graph, View, Textures, -1, std::move(SingleOutput), DirectPacked, SingleModes, (u32)i);
			}

			if (Denoise)
			{
				RTShadow = DenoiseRayTracedShadow(Graph, View, Textures, RTShadow, DeferredContext.Shadows.RTHistories[ShadowLightKey(*Graph.Scene, i)], DenoiserDummies, true, Packed);
			}

			// TODO: improve that mechanism
			GPULightRenderInfo LightInfo {
				.RTShadow = RTShadow
			};
			DeferredContext.LightRenderInfos.push_back(LightInfo);
		}
	}

}
