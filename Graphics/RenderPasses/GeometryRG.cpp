#include "Core/CVar.h"
#include "Graphics/GPUResources.h"
#include "Graphics/GPUScene.h"
#include "Graphics/RenderGraph.h"
#include "Graphics/ShaderCache.h"
#include "Profiling/Profiling.h"
#include "RenderPasses.h"
#include <algorithm>
#include <functional>

// GPU-driven mesh rendering: every mesh is drawn as the clusters of one of its LODs (Graphics/Mesh.h).
//
// Per frame, PrepareClusterFrame (in UploadGPUSceneRG) lays out the views to cull: each view gets
// a slot range per bin (opaque/masked x one-/two-sided), sized by every mesh's largest LOD, and
// a batch range. CullClusters runs Shaders/ClusterCulling.hlsl for all views: instances (frustum,
// LOD), then clusters (frustum, normal cone), writing a draw command and a record per visible
// cluster. DrawClusterBins draws a view's bins, a multi-draw with GPU count each, with the geometry
// pool (GPUResources) as an 8-bit index buffer. Foliage placed this frame (Foliage.cpp) joins the
// main view's clusters the same way.

namespace Columbus
{

	ConsoleVariable<float> CVar_MeshLODError("r.Mesh.LODError",
		"Screen-space error in pixels a mesh LOD may show where it is drawn; higher switches to coarser LODs sooner", 1.0f);
	ConsoleVariable<int> CVar_MeshForceLOD("r.Mesh.ForceLOD",
		"Draw every mesh at this LOD (clamped to its last one); -1 picks by r.Mesh.LODError", -1);
	ConsoleVariable<bool> CVar_MeshClusterFrustumCulling("r.Mesh.FrustumCulling",
		"Cull mesh instances and clusters against the view frustum", true);
	ConsoleVariable<bool> CVar_MeshClusterConeCulling("r.Mesh.ConeCulling",
		"Cull clusters whose triangles all face away from the view (normal cones)", true);
	ConsoleVariable<bool> CVar_MeshOcclusionCulling("r.Mesh.OcclusionCulling",
		"Cull clusters hidden behind what is drawn: what last frame's depth hid waits for this frame's first depth (two phases)", true);
	ConsoleVariable<int> CVar_ShadowLODBias("r.Shadows.LODBias",
		"Added to the mesh LOD shadow views pick by their texel size (meshes add their own ShadowLODBias); positive casts coarser shadows", 0);
	ConsoleVariable<bool> CVar_ShadowCascadeExclusion("r.Shadows.CascadeExclusion",
		"A cascade skips casters the previous cascade holds entirely: what they shadow reads the previous cascade", true);

	DECLARE_GPU_PROFILING_COUNTER(GpuCounterClusterCullingInstances);
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterClusterCullingClusters);
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterClusterCullingPhaseTwo);
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterClusterCullingFoliage);
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterHZB);
	IMPLEMENT_GPU_PROFILING_COUNTER("Cluster culling instances", "RenderGraphGPU", GpuCounterClusterCullingInstances);
	IMPLEMENT_GPU_PROFILING_COUNTER("Cluster culling clusters", "RenderGraphGPU", GpuCounterClusterCullingClusters);
	IMPLEMENT_GPU_PROFILING_COUNTER("Cluster culling phase two", "RenderGraphGPU", GpuCounterClusterCullingPhaseTwo);
	IMPLEMENT_GPU_PROFILING_COUNTER("Cluster culling foliage", "RenderGraphGPU", GpuCounterClusterCullingFoliage);
	IMPLEMENT_GPU_PROFILING_COUNTER("HZB", "RenderGraphGPU", GpuCounterHZB);

	IMPLEMENT_MEMORY_PROFILING_COUNTER("Cluster draw buffers", "SceneMemory", MemoryCounter_ClusterDraws);

	// From the cull counters, a few frames late (ReadbackClusterCounters)
	IMPLEMENT_COUNTING_PROFILING_COUNTER("Main instances", "Geometry", CounterGeometryMainInstances, false);
	IMPLEMENT_COUNTING_PROFILING_COUNTER("Main clusters tested", "Geometry", CounterGeometryMainClustersTested, false);
	IMPLEMENT_COUNTING_PROFILING_COUNTER("Main clusters drawn", "Geometry", CounterGeometryMainClustersDrawn, false);
	IMPLEMENT_COUNTING_PROFILING_COUNTER("Main clusters deferred", "Geometry", CounterGeometryMainClustersDeferred, false);
	IMPLEMENT_COUNTING_PROFILING_COUNTER("Main clusters occluded", "Geometry", CounterGeometryMainClustersOccluded, false);
	IMPLEMENT_COUNTING_PROFILING_COUNTER("Shadow instances", "Geometry", CounterGeometryShadowInstances, false);
	IMPLEMENT_COUNTING_PROFILING_COUNTER("Shadow clusters drawn", "Geometry", CounterGeometryShadowClustersDrawn, false);

	// Matches ClusterCulling.hlsl
	static constexpr u32 ClusterCountersPerView = 12;
	static constexpr u32 ClusterCounterBins     = 4;
	static constexpr u32 ClusterArgsStride      = 16; // a VkDispatchIndirectCommand per view, padded
	static constexpr u32 ClusterDrawStride      = 20; // VkDrawIndexedIndirectCommand

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Frame layout

	static void GrowBuffer(DeviceVulkan& Device, Buffer*& Buf, u64 Size, BufferType Type, const char* Name)
	{
		if (Buf != nullptr && Buf->GetSize() >= Size)
			return;

		if (Buf != nullptr)
		{
			RemoveProfilingMemory(MemoryCounter_ClusterDraws, Buf->GetSize());
			Device.DestroyBufferDeferred(Buf);
		}

		// headroom, so a few more meshes don't reallocate every frame
		const u64 Allocated = std::max<u64>(Size + Size / 2, 4096);
		Buf = Device.CreateBuffer(BufferDesc(Allocated, Type), nullptr);
		Device.SetDebugName(Buf, Name);
		AddProfilingMemory(MemoryCounter_ClusterDraws, Allocated);
	}

	// Matches MeshBin in ClusterCulling.hlsl: shadows draw transparent casters as opaque
	static EClusterBin GetClusterBin(const GPUResources& Resources, HGPUMaterial MaterialId, bool bShadow, bool& bDrawn)
	{
		const GPUMaterialCompact* Material = Resources.GetMaterial(MaterialId);
		const MaterialShadingMode Mode = Material != nullptr ? (MaterialShadingMode)Material->ShadingMode : MaterialShadingMode::Opaque;
		bDrawn = bShadow || (Mode != MaterialShadingMode::Transparent && Mode != MaterialShadingMode::Refractive);

		const bool bTwoSided = Material != nullptr && (Material->Flags & GPUMATERIAL_FLAG_TWO_SIDED) != 0;
		return EClusterBin((Mode == MaterialShadingMode::Masked ? ClusterBinMasked : 0) | (bTwoSided ? ClusterBinTwoSided : 0));
	}

	// What a view can draw at most: every listed mesh (or every mesh) at its largest LOD, per bin
	struct HClusterCapacity
	{
		u32 Slots[ClusterBinCount]{};
		u32 Batches = 0;

		void Add(const GPUResources& Resources, const GPUSceneMesh& Mesh, bool bShadow)
		{
			if (Mesh.MeshResource == nullptr || Mesh.MeshResource->Geometry == 0)
				return;

			bool bDrawn = false;
			const EClusterBin Bin = GetClusterBin(Resources, Mesh.MaterialId, bShadow, bDrawn);
			if (!bDrawn)
				return;

			Slots[Bin] += Mesh.MeshResource->MaxClusters;
			Batches += (Mesh.MeshResource->MaxClusters + 63) / 64;
		}
	};

	static Vector3 MatrixRow(const Matrix& M, int Row)
	{
		return Vector3(M.M[Row][0], M.M[Row][1], M.M[Row][2]);
	}

	// HZB layout, see HZB.hlsl
	struct HHZBLayout
	{
		iVector2 Size = iVector2(0, 0); // mip 0
		u32 Mips   = 0;
		u32 Texels = 0;

		explicit HHZBLayout(iVector2 RenderSize)
		{
			Size = (RenderSize + iVector2(1)) / 2;
			for (iVector2 Mip = Size; ; Mip = (Mip + iVector2(1)) / 2)
			{
				Texels += u32(Mip.X) * u32(Mip.Y);
				Mips++;
				if (Mip.X <= 1 && Mip.Y <= 1)
					break;
			}
		}
	};

	void PrepareClusterFrame(RenderGraph& Graph, const RenderView& View, DeferredRenderContext* DeferredContext)
	{
		PROFILE_SCOPE("Prepare cluster culling", Geometry);
		GPUScene& Scene = *Graph.Scene;
		const GPUResources& Resources = *Graph.Device->Resources;
		GPUClusterFrame& Frame = Scene.ClusterFrame;
		ShadowRenderState* Shadows = DeferredContext ? &DeferredContext->Shadows : nullptr;

		Frame.Views.clear();
		Frame.Instances.clear();
		Frame.Foliage.clear();
		Frame.FoliageDrawCount = 0;
		Frame.FoliageSlotCount = 0;
		Frame.SlotCount    = 0;
		Frame.BatchCount   = 0;
		Frame.PhaseTwoView = ~0u;
		Frame.HZBPrevious  = nullptr;
		Frame.HZBCurrent   = nullptr;

		auto AddView = [&](GPUCullView CullView, const HClusterCapacity& Capacity)
		{
			for (u32 Bin = 0; Bin < ClusterBinCount; Bin++)
			{
				CullView.BinBase[Bin]     = Frame.SlotCount;
				CullView.BinCapacity[Bin] = Capacity.Slots[Bin];
				Frame.SlotCount += Capacity.Slots[Bin];
			}
			CullView.BatchBase     = Frame.BatchCount;
			CullView.BatchCapacity = Capacity.Batches;
			CullView.CounterBase   = (u32)Frame.Views.size() * ClusterCountersPerView;
			Frame.BatchCount += Capacity.Batches;
			Frame.Views.push_back(CullView);
			return (u32)Frame.Views.size() - 1;
		};

		const float LODErrorPixels = Math::Max(CVar_MeshLODError.GetValue(), 0.0f);
		const int   ForceLOD       = CVar_MeshForceLOD.GetValue() >= 0 ? CVar_MeshForceLOD.GetValue() : View.DeferredSettings.ForceMeshLOD;
		const u32   DebugFlags     = (CVar_MeshClusterFrustumCulling.GetValue() ? 0u : (u32)CullViewFlagNoFrustum) |
		                             (CVar_MeshClusterConeCulling.GetValue() ? 0u : (u32)CullViewFlagNoCone);

		// the main view, as the visibility buffer draws it: every mesh but the shadow only ones
		{
			HClusterCapacity Capacity;
			for (int i = 0; i < Scene.Meshes.Size(); i++)
			{
				if (Scene.Meshes.Data()[i].VisibleInMainView)
					Capacity.Add(Resources, Scene.Meshes.Data()[i], false);
			}

			// Foliage: its phase 1 draws are instanced, laid out below. What phase 2 brings back is
			// drawn like meshes; past the capacity a cluster is a frame late.
			HClusterCapacity Deferred = Capacity;
			const GPUFoliageFrame& Foliage = Scene.FoliageFrame;
			u32 FoliageDeferred = 256 * 1024;
			for (size_t i = 0; i < Foliage.Prototypes.size(); i++)
			{
				bool bDrawn = false;
				const EClusterBin Bin = GetClusterBin(Resources, Foliage.Materials[i], false, bDrawn);
				const u32 Clusters = bDrawn ? (u32)std::min<u64>(u64(Foliage.DrawCounts[i]) * Foliage.Prototypes[i].InstanceCapacity, FoliageDeferred) : 0;
				Deferred.Slots[Bin] += Clusters;
				FoliageDeferred     -= Clusters;
			}

			const Camera& Camera = View.CameraCur;
			const Matrix  Projection = Camera.GetProjectionMatrix();

			GPUCullView Main;
			Main.ViewProjection = Camera.GetViewProjection();
			Main.Origin         = Vector4(Camera.Pos, 1);
			Main.Direction      = Vector4(Camera.Direction(), 0.5f * (float)View.RenderSize.Y * Math::Abs(Projection.M[1][1]));
			Main.LODErrorPixels = LODErrorPixels;
			Main.ForceLOD       = ForceLOD;
			Main.Flags          = DebugFlags;

			// occlusion: phase 1 reads the HZB last frame built, phase 2 the one this frame builds,
			// which the next frame reads. The view's history keeps both.
			HistorySceneTextures* History = DeferredContext ? &DeferredContext->History : nullptr;
			if (History != nullptr && CVar_MeshOcclusionCulling.GetValue())
			{
				const HHZBLayout Layout(View.RenderSize);
				if (History->HZBRenderSize != View.RenderSize || History->HZB[0] == nullptr)
				{
					for (Buffer*& Buf : History->HZB)
					{
						if (Buf)
							Graph.Device->DestroyBufferDeferred(Buf);
						Buf = Graph.Device->CreateBuffer(BufferDesc(u64(Layout.Texels) * sizeof(float), BufferType::UAV), nullptr);
						Graph.Device->SetDebugName(Buf, "HZB");
					}
					History->HZBRenderSize = View.RenderSize;
					History->HZBValid = false;
				}

				Main.HZBMips       = Layout.Mips;
				Main.ScreenSize[0] = (float)View.RenderSize.X;
				Main.ScreenSize[1] = (float)View.RenderSize.Y;
				Main.HZBSize[0]    = (u32)Layout.Size.X;
				Main.HZBSize[1]    = (u32)Layout.Size.Y;

				GPUCullView PhaseTwo = Main;
				PhaseTwo.Flags                   = DebugFlags | CullViewFlagOcclusion;
				PhaseTwo.OcclusionViewProjection = Main.ViewProjection;
				PhaseTwo.InstanceCount           = 0; // its clusters come from phase 1

				if (History->HZBValid)
				{
					Main.Flags                  |= CullViewFlagOcclusion | CullViewFlagOcclusionPrev;
					Main.OcclusionViewProjection = History->HZBViewProjection;
					Frame.HZBPrevious            = History->HZB[History->HZBLast];
				}
				Frame.HZBCurrent = History->HZB[History->HZBLast ^ 1];

				AddView(Main, Capacity);

				// what phase 1 defers: as many clusters as the main view can draw
				Deferred.Batches = 0;
				for (u32 Bin = 0; Bin < ClusterBinCount; Bin++)
					Deferred.Batches += Deferred.Slots[Bin];
				Frame.PhaseTwoView = AddView(PhaseTwo, Deferred);
				Frame.Views[0].PhaseTwoView = Frame.PhaseTwoView;

				History->HZBLast ^= 1;
				History->HZBViewProjection = Main.ViewProjection;
				History->HZBValid = true;
			}
			else
			{
				if (History != nullptr)
					History->HZBValid = false;
				AddView(Main, Capacity);
			}
		}

		// shadow views being redrawn: their casters. LODs by shadow texel size; both faces drawn, so
		// no cone culling; a cascade excludes what the previous one holds entirely.
		if (Shadows != nullptr)
		{
			ShadowFrameData& Shadow = Shadows->Frame;
			for (const GPULightCompact& Light : Shadow.Lights)
			{
				for (u32 i = 0; i < Light.ShadowViewCount; i++)
				{
					ShadowDrawView& Draw = Shadow.Views[Light.FirstShadowView + i];
					Draw.CullView = ~0u;
					if (!Draw.Render || Draw.GPU.AtlasIndex == ~0u || Draw.Casters.empty())
						continue;

					HClusterCapacity Capacity;
					GPUCullView CullView;
					CullView.InstanceBase  = (u32)Frame.Instances.size();
					CullView.InstanceCount = (u32)Draw.Casters.size();
					for (u32 ObjectId : Draw.Casters)
					{
						Capacity.Add(Resources, Scene.Meshes[ObjectId], true);
						Frame.Instances.push_back(ObjectId);
					}

					const Matrix& M = Draw.RasterWorldToClip;
					const bool bPerspective = MatrixRow(M, 3).Length() > 1e-6f;
					CullView.ViewProjection = M;
					CullView.Origin         = Vector4(Light.Position.XYZ(), bPerspective ? 1.0f : 0.0f);
					CullView.Direction      = Vector4(Light.Direction.XYZ(), 0.5f * (float)Draw.Tile.Block.Size * MatrixRow(M, 1).Length());
					CullView.LODErrorPixels = LODErrorPixels;
					CullView.ForceLOD       = ForceLOD;
					CullView.LODBias        = CVar_ShadowLODBias.GetValue();
					CullView.Flags          = DebugFlags | CullViewFlagShadow | CullViewFlagNoCone;

					const ShadowDrawView* Previous = i > 0 ? &Shadow.Views[Light.FirstShadowView + i - 1] : nullptr;
					if (Light.Type == LightType::Directional && CVar_ShadowCascadeExclusion.GetValue() && Previous != nullptr && Previous->GPU.AtlasIndex != ~0u)
					{
						// the previous cascade's blend band also reads this one, see EvaluateRasterShadow
						CullView.Flags       |= CullViewFlagExclude;
						CullView.Exclude      = Previous->GPU.WorldToClip;
						CullView.ExcludeLimit = 1.0f - Math::Clamp(Light.ShadowCascadeBlend, 0.0f, 1.0f);
					}

					Draw.CullView = AddView(CullView, Capacity);
				}
			}
		}

		COLUMBUS_ASSERT(Frame.Views.size() <= GPUScene::MaxCullViews);

		DeviceVulkan& Device = *Graph.Device;

		// foliage draws, behind everything else
		GPUFoliageFrame& Foliage = Scene.FoliageFrame;
		for (size_t i = 0; i < Foliage.Prototypes.size(); i++)
		{
			GPUFoliagePrototypeCompact& Prototype = Foliage.Prototypes[i];
			Prototype.FirstDraw = Frame.SlotCount + Frame.FoliageDrawCount;
			Prototype.FirstSlot = Frame.SlotCount + Frame.FoliageSlotCount;
			Frame.FoliageDrawCount += Foliage.DrawCounts[i];
			Frame.FoliageSlotCount += Foliage.DrawCounts[i] * Prototype.InstanceCapacity;

			bool bDrawn = false;
			const EClusterBin Bin = GetClusterBin(Resources, Foliage.Materials[i], false, bDrawn);
			if (bDrawn)
				Frame.Foliage.push_back({ Bin, Prototype.FirstDraw, Foliage.DrawCounts[i] });
		}
		std::stable_sort(Frame.Foliage.begin(), Frame.Foliage.end(), [](const auto& A, const auto& B) { return A.Bin < B.Bin; });
		if (!Foliage.Prototypes.empty())
			Device.Uploads.UploadBuffer(Scene.FoliagePrototypesBuffer, 0, Foliage.Prototypes.data(), Foliage.Prototypes.size() * sizeof(GPUFoliagePrototypeCompact));

		const u32 DrawCount = std::max(Frame.SlotCount + Frame.FoliageDrawCount, 1u);
		const u32 SlotCount = std::max(Frame.SlotCount + Frame.FoliageSlotCount, 1u);
		if (Scene.CullViewsBuffer == nullptr)
		{
			Scene.CullViewsBuffer = Device.CreateBuffer(BufferDesc(GPUScene::MaxCullViews * sizeof(GPUCullView), BufferType::UAV), nullptr);
			Device.SetDebugName(Scene.CullViewsBuffer, "GPUScene.CullViews");
		}
		GrowBuffer(Device, Scene.ClusterDrawArgsBuffer, u64(DrawCount) * ClusterDrawStride, BufferType::IndirectArgs, "GPUScene.ClusterDrawArgs");
		GrowBuffer(Device, Scene.VisibleClustersBuffer, u64(SlotCount) * 8, BufferType::UAV, "GPUScene.VisibleClusters");
		GrowBuffer(Device, Scene.ClusterBatchesBuffer, u64(std::max(Frame.BatchCount, 1u)) * 16, BufferType::UAV, "GPUScene.ClusterBatches");
		GrowBuffer(Device, Scene.CullInstancesBuffer, u64(std::max<size_t>(Frame.Instances.size(), 1)) * 4, BufferType::UAV, "GPUScene.CullInstances");

		Device.Uploads.UploadBuffer(Scene.CullViewsBuffer, 0, Frame.Views.data(), Frame.Views.size() * sizeof(GPUCullView));
		if (!Frame.Instances.empty())
			Device.Uploads.UploadBuffer(Scene.CullInstancesBuffer, 0, Frame.Instances.data(), Frame.Instances.size() * sizeof(u32));
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Culling

	struct ClusterCullingShader
	{
		static constexpr const char* Path = "./PrecompiledShaders/ClusterCulling.csd";

		struct Permutation
		{
			int Pass = 0; // 0 instances, 1 arguments, 2 clusters, 3 phase two, 4 foliage
		};

		static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder)
		{
			Builder.Axis("PASS", &Permutation::Pass);
		}

		struct Parameters
		{
			ShaderGPUScene        Scene;
			ShaderReadBuffer      Views;
			ShaderReadWriteBuffer Counters;
			ShaderReadWriteBuffer Batches;
			ShaderWriteBuffer     DrawArgs;
			ShaderWriteBuffer     Records;
			ShaderReadBuffer      Instances;
			ShaderReadBuffer      HZB;
		};

		static void Bind(ShaderBinder& Binder, const Parameters& Params)
		{
			Binder.Bind(Params.Scene);
			Binder.Bind(Params.Views, 2, 0);
			Binder.Bind(Params.Counters, 2, 1);
			Binder.Bind(Params.Batches, 2, 2);
			if (Params.DrawArgs.Ref != -1)
				Binder.Bind(Params.DrawArgs, 2, 3);
			if (Params.Records.Ref != -1)
				Binder.Bind(Params.Records, 2, 4);
			if (Params.Instances.Ref != -1)
				Binder.Bind(Params.Instances, 2, 5);
			if (Params.HZB.Ref != -1)
				Binder.Bind(Params.HZB, 2, 6);
		}
	};

	struct ClusterCullingConstants
	{
		u32 View;
		u32 MeshCount;
	};

	// The arguments pass writes the cluster pass's dispatch into its own buffer: an indirect read
	// and a shader write of one buffer can't share a pass
	struct ClusterArgumentsShader
	{
		static constexpr const char* Path = "./PrecompiledShaders/ClusterCulling.csd";

		struct Permutation
		{
			int Pass = 1;
		};

		static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder)
		{
			Builder.Axis("PASS", &Permutation::Pass);
		}

		struct Parameters
		{
			ShaderGPUScene        Scene;
			ShaderReadBuffer      Views;
			ShaderReadWriteBuffer Counters;
			ShaderWriteBuffer     Args;
		};

		static void Bind(ShaderBinder& Binder, const Parameters& Params)
		{
			Binder.Bind(Params.Scene);
			Binder.Bind(Params.Views, 2, 0);
			Binder.Bind(Params.Counters, 2, 1);
			Binder.Bind(Params.Args, 2, 2);
		}
	};

	ClusterCullingRG CullClusters(RenderGraph& Graph)
	{
		const GPUClusterFrame& Frame = Graph.Scene->ClusterFrame;
		const u32 ViewCount = (u32)Frame.Views.size();
		const u32 MeshCount = (u32)Graph.Scene->Meshes.Size();

		ClusterCullingRG Result;
		if (ViewCount == 0)
			return Result;

		const FoliageFrameRG Foliage = PlaceFoliage(Graph);
		Result.Foliage = Foliage.Instances;

		RENDER_GRAPH_SCOPED_MARKER(Graph, "ClusterCulling", Geometry);

		const u32 CountersSize = ViewCount * ClusterCountersPerView * sizeof(u32);
		Result.Counters = Graph.CreateBuffer(BufferDesc(CountersSize, BufferType::IndirectArgs), "ClusterCounters");
		Result.Args     = Graph.CreateBuffer(BufferDesc(ViewCount * ClusterArgsStride, BufferType::IndirectArgs), "ClusterCullArgs");
		Result.DrawArgs = Graph.RegisterExternalBuffer(Graph.Scene->ClusterDrawArgsBuffer, "ClusterDrawArgs");
		Result.Records  = Graph.RegisterExternalBuffer(Graph.Scene->VisibleClustersBuffer, "VisibleClusters");
		const RenderGraphBufferRef Views   = Graph.RegisterExternalBuffer(Graph.Scene->CullViewsBuffer, "CullViews");
		const RenderGraphBufferRef Batches = Graph.RegisterExternalBuffer(Graph.Scene->ClusterBatchesBuffer, "ClusterBatches");
		const RenderGraphBufferRef Instances = Graph.RegisterExternalBuffer(Graph.Scene->CullInstancesBuffer, "CullInstances");
		Result.Views     = Views;
		Result.Batches   = Batches;
		Result.Instances = Instances;

		// phase 1 reads last frame's HZB; without one, a placeholder nothing reads
		const bool bPreviousHZB = Frame.HZBPrevious != nullptr;
		const RenderGraphBufferRef PreviousHZB = bPreviousHZB
			? Graph.RegisterExternalBuffer(Frame.HZBPrevious, "HZBPrevious")
			: Graph.CreateBuffer(BufferDesc(16, BufferType::UAV), "HZBUnused");

		// a thread per listed mesh, or per mesh
		std::vector<u32> InstanceGroups(ViewCount);
		for (u32 View = 0; View < ViewCount; View++)
		{
			const u32 Count = Frame.Views[View].InstanceCount == ~0u ? MeshCount : Frame.Views[View].InstanceCount;
			InstanceGroups[View] = (Count + 63) / 64;
		}

		{
			RenderPassDependencies Dependencies(Graph.Allocator);
			Dependencies.WriteBuffer(Result.Counters, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
			if (!bPreviousHZB)
				Dependencies.WriteBuffer(PreviousHZB, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
			if (Frame.FoliageDrawCount > 0)
				Dependencies.WriteBuffer(Result.DrawArgs, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
			Graph.AddPass("ClusterCullClear", RenderGraphPassType::Compute, {}, Dependencies, [Counters = Result.Counters, CountersSize, PreviousHZB, bPreviousHZB, DrawArgs = Result.DrawArgs](RenderGraphContext& Context)
			{
				const GPUClusterFrame& Frame = Context.Scene->ClusterFrame;
				if (Frame.FoliageDrawCount > 0) // their instance counts add up
					Context.CommandBuffer->MemsetBuffer(Context.GetRenderGraphBuffer(DrawArgs).get(), u64(Frame.SlotCount) * ClusterDrawStride, u64(Frame.FoliageDrawCount) * ClusterDrawStride, 0);
				Context.CommandBuffer->MemsetBuffer(Context.GetRenderGraphBuffer(Counters).get(), 0, CountersSize, 0);
				if (!bPreviousHZB)
					Context.CommandBuffer->MemsetBuffer(Context.GetRenderGraphBuffer(PreviousHZB).get(), 0, 16, 0);
			});
		}

		{
			ClusterCullingShader::Parameters Params;
			Params.Views     = Views;
			Params.Counters  = Result.Counters;
			Params.Batches   = Batches;
			Params.Instances = Instances;

			RenderPassDependencies Dependencies(Graph.Allocator);
			Dependencies.Bind<ClusterCullingShader>(Params);

			Graph.AddPass("ClusterCullInstances", RenderGraphPassType::Compute, {}, Dependencies, [Params, MeshCount, InstanceGroups = std::move(InstanceGroups)](RenderGraphContext& Context)
			{
				RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterClusterCullingInstances, Context);
				ComputePipeline* Pipeline = GetComputePipeline<ClusterCullingShader>(Context, { 0 });
				Context.CommandBuffer->BindComputePipeline(Pipeline);
				Context.BindComputeParameters<ClusterCullingShader>(Pipeline, Params);
				for (u32 View = 0; View < (u32)InstanceGroups.size(); View++)
				{
					if (InstanceGroups[View] == 0)
						continue;
					const ClusterCullingConstants Constants{ View, MeshCount };
					Context.CommandBuffer->PushConstantsCompute(Pipeline, ShaderType::Compute, 0, sizeof(Constants), &Constants);
					Context.CommandBuffer->Dispatch(InstanceGroups[View], 1, 1);
				}
			});
		}

		{
			ClusterArgumentsShader::Parameters Params;
			Params.Views    = Views;
			Params.Counters = Result.Counters;
			Params.Args     = Result.Args;

			RenderPassDependencies Dependencies(Graph.Allocator);
			Dependencies.Bind<ClusterArgumentsShader>(Params);

			const u32 PhaseTwoView = Frame.PhaseTwoView;
			Graph.AddPass("ClusterCullArguments", RenderGraphPassType::Compute, {}, Dependencies, [Params, ViewCount, PhaseTwoView](RenderGraphContext& Context)
			{
				ComputePipeline* Pipeline = GetComputePipeline<ClusterArgumentsShader>(Context, { 1 });
				Context.CommandBuffer->BindComputePipeline(Pipeline);
				Context.BindComputeParameters<ClusterArgumentsShader>(Pipeline, Params);
				for (u32 View = 0; View < ViewCount; View++)
				{
					if (View == PhaseTwoView)
						continue; // after phase 1, see CullClustersPhaseTwo
					const ClusterCullingConstants Constants{ View, 0 };
					Context.CommandBuffer->PushConstantsCompute(Pipeline, ShaderType::Compute, 0, sizeof(Constants), &Constants);
					Context.CommandBuffer->Dispatch(1, 1, 1);
				}
			});
		}

		{
			ClusterCullingShader::Parameters Params;
			Params.Views    = Views;
			Params.Counters = Result.Counters;
			Params.Batches  = Batches;
			Params.DrawArgs = Result.DrawArgs;
			Params.Records  = Result.Records;
			Params.HZB      = PreviousHZB;

			RenderPassDependencies Dependencies(Graph.Allocator);
			Dependencies.Bind<ClusterCullingShader>(Params);
			Dependencies.ReadBuffer(Result.Args, VK_ACCESS_INDIRECT_COMMAND_READ_BIT, VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT);

			const u32 PhaseTwoView = Frame.PhaseTwoView;
			Graph.AddPass("ClusterCullClusters", RenderGraphPassType::Compute, {}, Dependencies, [Params, ViewCount, PhaseTwoView, Args = Result.Args](RenderGraphContext& Context)
			{
				RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterClusterCullingClusters, Context);
				ComputePipeline* Pipeline = GetComputePipeline<ClusterCullingShader>(Context, { 2 });
				Context.CommandBuffer->BindComputePipeline(Pipeline);
				Context.BindComputeParameters<ClusterCullingShader>(Pipeline, Params);
				const Buffer* ArgsBuffer = Context.GetRenderGraphBuffer(Args).get();
				for (u32 View = 0; View < ViewCount; View++)
				{
					if (View == PhaseTwoView)
						continue;
					const ClusterCullingConstants Constants{ View, 0 };
					Context.CommandBuffer->PushConstantsCompute(Pipeline, ShaderType::Compute, 0, sizeof(Constants), &Constants);
					Context.CommandBuffer->DispatchIndirect(ArgsBuffer, View * ClusterArgsStride);
				}
			});
		}

		if (Foliage.Args != -1)
		{
			ClusterCullingShader::Parameters Params;
			Params.Views     = Views;
			Params.Counters  = Result.Counters;
			Params.Batches   = Batches;
			Params.DrawArgs  = Result.DrawArgs;
			Params.Records   = Result.Records;
			Params.Instances = Foliage.Count;
			Params.HZB       = PreviousHZB;

			RenderPassDependencies Dependencies(Graph.Allocator);
			Dependencies.Bind<ClusterCullingShader>(Params);
			Dependencies.ReadBuffer(Foliage.Args, VK_ACCESS_INDIRECT_COMMAND_READ_BIT, VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT);
			Dependencies.ReadBuffer(Foliage.Instances, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT); // by address

			Graph.AddPass("ClusterCullFoliage", RenderGraphPassType::Compute, {}, Dependencies, [Params, Args = Foliage.Args](RenderGraphContext& Context)
			{
				RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterClusterCullingFoliage, Context);
				ComputePipeline* Pipeline = GetComputePipeline<ClusterCullingShader>(Context, { 4 });
				Context.CommandBuffer->BindComputePipeline(Pipeline);
				Context.BindComputeParameters<ClusterCullingShader>(Pipeline, Params);
				const ClusterCullingConstants Constants{ 0, Context.Scene->FoliageFrame.InstanceCapacity };
				Context.CommandBuffer->PushConstantsCompute(Pipeline, ShaderType::Compute, 0, sizeof(Constants), &Constants);
				Context.CommandBuffer->DispatchIndirect(Context.GetRenderGraphBuffer(Args).get(), 0);
			});
		}

		return Result;
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Occlusion phase two

	struct HZBShader
	{
		static constexpr const char* Path = "./PrecompiledShaders/HZB.csd";

		struct Permutation
		{
			int Pass = 0; // 0 from depth, 1 from the previous mip
		};

		static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder)
		{
			Builder.Axis("PASS", &Permutation::Pass);
		}

		struct Parameters
		{
			ShaderSampledTexture  Depth;
			ShaderReadWriteBuffer HZB;
		};

		static void Bind(ShaderBinder& Binder, const Parameters& Params)
		{
			if (Params.Depth.Ref != -1)
				Binder.Bind(Params.Depth, 0, 0);
			Binder.Bind(Params.HZB, 0, 1);
		}
	};

	struct HZBConstants
	{
		u32 SrcSize[2];
		u32 DstSize[2];
		u32 SrcOffset;
		u32 DstOffset;
	};

	// A pass per mip: each reads the one before
	static void BuildHZB(RenderGraph& Graph, RenderGraphTextureRef Depth, RenderGraphBufferRef HZB, iVector2 RenderSize)
	{
		const HHZBLayout Layout(RenderSize);
		iVector2 SrcSize = RenderSize;
		iVector2 DstSize = Layout.Size;
		u32 SrcOffset = 0;
		u32 DstOffset = 0;

		for (u32 Mip = 0; Mip < Layout.Mips; Mip++)
		{
			HZBShader::Parameters Params;
			if (Mip == 0)
				Params.Depth = Depth;
			Params.HZB = HZB;

			RenderPassDependencies Dependencies(Graph.Allocator);
			Dependencies.Bind<HZBShader>(Params);

			const HZBConstants Constants{ { (u32)SrcSize.X, (u32)SrcSize.Y }, { (u32)DstSize.X, (u32)DstSize.Y }, SrcOffset, DstOffset };
			Graph.AddPass(Mip == 0 ? "HZB" : "HZBMip", RenderGraphPassType::Compute, {}, Dependencies, [Params, Constants, Mip](RenderGraphContext& Context)
			{
				RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterHZB, Context);
				ComputePipeline* Pipeline = GetComputePipeline<HZBShader>(Context, { Mip == 0 ? 0 : 1 });
				Context.CommandBuffer->BindComputePipeline(Pipeline);
				Context.BindComputeParameters<HZBShader>(Pipeline, Params);
				Context.CommandBuffer->PushConstantsCompute(Pipeline, ShaderType::Compute, 0, sizeof(Constants), &Constants);
				Context.CommandBuffer->Dispatch((Constants.DstSize[0] + 7) / 8, (Constants.DstSize[1] + 7) / 8, 1);
			});

			SrcOffset = DstOffset;
			DstOffset += u32(DstSize.X) * u32(DstSize.Y);
			SrcSize = DstSize;
			DstSize = (DstSize + iVector2(1)) / 2;
		}
	}

	void CullClustersPhaseTwo(RenderGraph& Graph, const ClusterCullingRG& Culling, RenderGraphTextureRef Depth)
	{
		const GPUClusterFrame& Frame = Graph.Scene->ClusterFrame;
		if (Culling.Counters == -1 || Frame.PhaseTwoView == ~0u || Frame.HZBCurrent == nullptr)
			return;

		RENDER_GRAPH_SCOPED_MARKER(Graph, "ClusterCullingPhaseTwo", Geometry);

		const GPUCullView& View = Frame.Views[Frame.PhaseTwoView];
		const RenderGraphBufferRef HZB = Graph.RegisterExternalBuffer(Frame.HZBCurrent, "HZB");
		BuildHZB(Graph, Depth, HZB, iVector2((int)View.ScreenSize[0], (int)View.ScreenSize[1]));

		const u32 PhaseTwoView = Frame.PhaseTwoView;
		{
			ClusterArgumentsShader::Parameters Params;
			Params.Views    = Culling.Views;
			Params.Counters = Culling.Counters;
			Params.Args     = Culling.Args;

			RenderPassDependencies Dependencies(Graph.Allocator);
			Dependencies.Bind<ClusterArgumentsShader>(Params);

			Graph.AddPass("ClusterCullArgumentsPhaseTwo", RenderGraphPassType::Compute, {}, Dependencies, [Params, PhaseTwoView](RenderGraphContext& Context)
			{
				ComputePipeline* Pipeline = GetComputePipeline<ClusterArgumentsShader>(Context, { 1 });
				Context.CommandBuffer->BindComputePipeline(Pipeline);
				Context.BindComputeParameters<ClusterArgumentsShader>(Pipeline, Params);
				const ClusterCullingConstants Constants{ PhaseTwoView, 1 };
				Context.CommandBuffer->PushConstantsCompute(Pipeline, ShaderType::Compute, 0, sizeof(Constants), &Constants);
				Context.CommandBuffer->Dispatch(1, 1, 1);
			});
		}

		{
			ClusterCullingShader::Parameters Params;
			Params.Views    = Culling.Views;
			Params.Counters = Culling.Counters;
			Params.Batches  = Culling.Batches;
			Params.DrawArgs = Culling.DrawArgs;
			Params.Records  = Culling.Records;
			Params.HZB      = HZB;

			RenderPassDependencies Dependencies(Graph.Allocator);
			Dependencies.Bind<ClusterCullingShader>(Params);
			Dependencies.ReadBuffer(Culling.Args, VK_ACCESS_INDIRECT_COMMAND_READ_BIT, VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT);

			Graph.AddPass("ClusterCullPhaseTwo", RenderGraphPassType::Compute, {}, Dependencies, [Params, PhaseTwoView, Args = Culling.Args](RenderGraphContext& Context)
			{
				RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterClusterCullingPhaseTwo, Context);
				ComputePipeline* Pipeline = GetComputePipeline<ClusterCullingShader>(Context, { 3 });
				Context.CommandBuffer->BindComputePipeline(Pipeline);
				Context.BindComputeParameters<ClusterCullingShader>(Pipeline, Params);
				const ClusterCullingConstants Constants{ PhaseTwoView, 0 };
				Context.CommandBuffer->PushConstantsCompute(Pipeline, ShaderType::Compute, 0, sizeof(Constants), &Constants);
				Context.CommandBuffer->DispatchIndirect(Context.GetRenderGraphBuffer(Args).get(), PhaseTwoView * ClusterArgsStride);
			});
		}
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Statistics

	// After the frame's last cluster draw: copies the counters to this frame's readback buffer
	// and publishes the ones ClusterReadbackCount frames old, which the GPU has finished.
	void ReadbackClusterCounters(RenderGraph& Graph, const ClusterCullingRG& Culling)
	{
		GPUScene& Scene = *Graph.Scene;
		const GPUClusterFrame& Frame = Scene.ClusterFrame;
		const u32 Index = u32(Scene.ClusterReadbackFrame++ % GPUScene::ClusterReadbackCount);
		GPUScene::HClusterCountersReadback& Readback = Scene.ClusterReadback[Index];

		// the oldest: written ClusterReadbackCount frames ago
		if (Readback.bFilled && Readback.Mapped != nullptr)
		{
			const u32* C = Readback.Mapped;
			auto Bins = [C](u32 View)
			{
				const u32* V = C + View * ClusterCountersPerView;
				return V[4] + V[5] + V[6] + V[7];
			};
			u64 ShadowInstances = 0, ShadowClusters = 0;
			for (u32 View = 1; View < Readback.ViewCount; View++)
			{
				if (View == Readback.PhaseTwoView)
					continue;
				ShadowInstances += C[View * ClusterCountersPerView + 8];
				ShadowClusters  += Bins(View);
			}
			const bool bPhaseTwo = Readback.PhaseTwoView < Readback.ViewCount;
			const u32* P = C + (bPhaseTwo ? Readback.PhaseTwoView : 0) * ClusterCountersPerView;
			SetProfilingCount(CounterGeometryMainInstances, C[8]);
			SetProfilingCount(CounterGeometryMainClustersTested, C[9]);
			SetProfilingCount(CounterGeometryMainClustersDrawn, Bins(0) + C[11] + (bPhaseTwo ? Bins(Readback.PhaseTwoView) : 0));
			SetProfilingCount(CounterGeometryMainClustersDeferred, bPhaseTwo ? P[0] : 0);
			SetProfilingCount(CounterGeometryMainClustersOccluded, bPhaseTwo ? P[10] : 0);
			SetProfilingCount(CounterGeometryShadowInstances, ShadowInstances);
			SetProfilingCount(CounterGeometryShadowClustersDrawn, ShadowClusters);
		}
		Readback.bFilled = false;

		const u32 ViewCount = (u32)Frame.Views.size();
		if (Culling.Counters == -1 || ViewCount == 0)
			return;

		if (Readback.Buffer == nullptr)
		{
			BufferDesc Desc;
			Desc.Size = GPUScene::MaxCullViews * ClusterCountersPerView * sizeof(u32);
			Desc.HostVisible = true;
			Readback.Buffer = Graph.Device->CreateBuffer(Desc, nullptr);
			Readback.Mapped = (const u32*)Graph.Device->MapBuffer(Readback.Buffer);
			Graph.Device->SetDebugName(Readback.Buffer, "ClusterCountersReadback");
		}
		Readback.ViewCount    = ViewCount;
		Readback.PhaseTwoView = Frame.PhaseTwoView;
		Readback.bFilled      = true;

		const RenderGraphBufferRef Dst = Graph.RegisterExternalBuffer(Readback.Buffer, "ClusterCountersReadback");
		RenderPassDependencies Dependencies(Graph.Allocator);
		Dependencies.ReadBuffer(Culling.Counters, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
		Dependencies.WriteBuffer(Dst, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
		const u64 Bytes = u64(ViewCount) * ClusterCountersPerView * sizeof(u32);
		Graph.AddPass("ClusterCountersReadback", RenderGraphPassType::Compute, {}, Dependencies, [Src = Culling.Counters, Dst, Bytes](RenderGraphContext& Context)
		{
			Context.CommandBuffer->CopyBuffer(Context.GetRenderGraphBuffer(Src).get(), Context.GetRenderGraphBuffer(Dst).get(), 0, 0, Bytes);
		});
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Drawing

	void AddClusterDrawDependencies(RenderPassDependencies& Dependencies, const ClusterCullingRG& Culling)
	{
		if (Culling.Counters == -1)
			return;
		Dependencies.ReadBuffer(Culling.Counters, VK_ACCESS_INDIRECT_COMMAND_READ_BIT, VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT);
		Dependencies.ReadBuffer(Culling.DrawArgs, VK_ACCESS_INDIRECT_COMMAND_READ_BIT, VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT);
		// the records are read through their address: by the vertex shaders here, and by every
		// later pass that rebuilds a surface from the visibility buffer
		constexpr VkPipelineStageFlags Stages = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
		Dependencies.ReadBuffer(Culling.Records, VK_ACCESS_SHADER_READ_BIT, Stages);
		if (Culling.Foliage != -1)
			Dependencies.ReadBuffer(Culling.Foliage, VK_ACCESS_SHADER_READ_BIT, Stages);
	}

	void DrawClusterBins(RenderGraphContext& Context, const ClusterCullingRG& Culling, u32 ViewIndex, const std::function<void(EClusterBin)>& BindBin)
	{
		const GPUClusterFrame& Frame = Context.Scene->ClusterFrame;
		const Buffer* Pool = Context.Device->Resources->GetGeometryBuffer();
		if (Culling.Counters == -1 || ViewIndex >= Frame.Views.size() || Pool == nullptr)
			return;

		const GPUCullView& View = Frame.Views[ViewIndex];
		const Buffer* Counters = Context.GetRenderGraphBuffer(Culling.Counters).get();
		const Buffer* DrawArgs = Context.GetRenderGraphBuffer(Culling.DrawArgs).get();

		for (u32 Bin = 0; Bin < ClusterBinCount; Bin++)
		{
			if (View.BinCapacity[Bin] == 0)
				continue;

			BindBin(EClusterBin(Bin));
			Context.CommandBuffer->BindIndexBuffer(Pool, 0, VK_INDEX_TYPE_UINT8_KHR); // first index: the byte offset in the pool
			Context.CommandBuffer->DrawIndexedIndirectCount(DrawArgs, u64(View.BinBase[Bin]) * ClusterDrawStride,
				Counters, (View.CounterBase + ClusterCounterBins + Bin) * sizeof(u32), View.BinCapacity[Bin], ClusterDrawStride);
		}

		if (ViewIndex != 0)
			return;

		// the main view's foliage; prototypes of a bin whose draws follow each other are one multi-draw
		for (size_t i = 0; i < Frame.Foliage.size();)
		{
			const GPUClusterFrame::FoliageDraws& Draws = Frame.Foliage[i];
			if (i == 0 || Frame.Foliage[i - 1].Bin != Draws.Bin)
			{
				BindBin(Draws.Bin);
				Context.CommandBuffer->BindIndexBuffer(Pool, 0, VK_INDEX_TYPE_UINT8_KHR);
			}
			u32 Count = Draws.Count;
			for (i++; i < Frame.Foliage.size() && Frame.Foliage[i].Bin == Draws.Bin && Frame.Foliage[i].First == Draws.First + Count; i++)
				Count += Frame.Foliage[i].Count;
			Context.CommandBuffer->DrawIndexedIndirect(DrawArgs, u64(Draws.First) * ClusterDrawStride, Count, ClusterDrawStride);
		}
	}

}
