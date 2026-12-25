#include "Core/CVar.h"
#include "Core/Tasks.h"
#include "Profiling/Profiling.h"
#include "Graphics/StreamingSystem.h"
#include "RenderPasses.h"
#include "Graphics/ShaderCache.h"
#include "Graphics/GPUResources.h"
#include "Graphics/BLASSystem.h"
#include "Graphics/Vulkan/AccelerationStructureVulkan.h"
#include "Graphics/Vulkan/BufferVulkan.h"
#include "Math/Frustum.h"

#include <algorithm>

namespace Columbus
{
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterBuildTLAS);
	DECLARE_GPU_PROFILING_COUNTER(GpuCounterDeformMeshes);
	DECLARE_COUNTING_PROFILING_COUNTER(CountingCounter_GPUScene_DeformableMeshes);
	DECLARE_COUNTING_PROFILING_COUNTER(CountingCounter_GPUScene_DeformBLASFullBuilds);
	DECLARE_COUNTING_PROFILING_COUNTER(CountingCounter_GPUScene_Morphs);
	DECLARE_COUNTING_PROFILING_COUNTER(CountingCounter_GPUScene_MorphVertices);
	DECLARE_COUNTING_PROFILING_COUNTER(CountingCounter_GPUScene_Bones);
	DECLARE_COUNTING_PROFILING_COUNTER(CountingCounter_GPUScene_MeshRecords);
	IMPLEMENT_GPU_PROFILING_COUNTER("Build TLAS", "RenderGraphGPU", GpuCounterBuildTLAS);
	IMPLEMENT_GPU_PROFILING_COUNTER("Deform Meshes", "RenderGraphGPU", GpuCounterDeformMeshes);
	IMPLEMENT_COUNTING_PROFILING_COUNTER("Deformable Meshes", "GPUSceneRG", CountingCounter_GPUScene_DeformableMeshes, true);
	IMPLEMENT_COUNTING_PROFILING_COUNTER("Full BLAS Builds", "GPUSceneRG", CountingCounter_GPUScene_DeformBLASFullBuilds, true);
	IMPLEMENT_COUNTING_PROFILING_COUNTER("Morphs", "GPUSceneRG", CountingCounter_GPUScene_Morphs, true);
	IMPLEMENT_COUNTING_PROFILING_COUNTER("Morph Vertices", "GPUSceneRG", CountingCounter_GPUScene_MorphVertices, true);
	IMPLEMENT_COUNTING_PROFILING_COUNTER("Bones", "GPUSceneRG", CountingCounter_GPUScene_Bones, true);
	IMPLEMENT_COUNTING_PROFILING_COUNTER("Mesh Records Uploaded", "GPUSceneRG", CountingCounter_GPUScene_MeshRecords, true);

	ConsoleVariable<int> CVar_DeformBLASFullBuildInterval(
		"r.Animation.DeformBLASFullBuildInterval",
		"Update animated BLAS every frame, then force a full build after this many update-only frames. <= 0 disables scheduled full builds.",
		120);
	ConsoleVariable<int> CVar_DeformBLASFullBuildBudget(
		"r.Animation.DeformBLASFullBuildBudget",
		"Maximum animated BLAS full builds to schedule in one frame.",
		1);

	ConsoleVariable<bool> CVar_CheckMeshRecords(
		"r.Mesh.CheckRecords",
		"Debug: every frame, build every mesh record and report those that changed without being uploaded (GPUScene::MarkMeshChanged is missing)",
		false);

	struct DeformMeshParams
	{
		u64 Geometry;     // the mesh's header: LOD 0 is the rest pose
		u64 GeometryPool;
		u64 BoneIndices;
		u64 BoneWeights;
		u64 SkinMatrices;
		u64 OutPositions; // float3 + packed tangent
		u64 OutPrevPositions;
		u64 OutNormals;
		u64 MorphDeltas;
		u64 MorphWeights;
		u32 VertexCount;
		u32 SkinMatrixCount;
		u32 MorphWeightCount;
		u32 ClusterCount;
		u64 OutGeometry;
		u64 _Pad;
		Vector4 BoundsSphere;
	};
	static_assert(sizeof(DeformMeshParams) == 128);

	struct DeformMeshShader
	{
		static constexpr const char* Path = "./PrecompiledShaders/DeformMesh.csd";

		struct Permutation
		{
			int Pass = 0; // 0 vertices, 1 cluster bounds
		};
		static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder)
		{
			Builder.Axis("PASS", &Permutation::Pass);
		}

		struct Parameters
		{
			ShaderPushConstants<DeformMeshParams> Constants { {}, ShaderType::Compute };
		};

		static void Bind(ShaderBinder& Binder, const Parameters& Params)
		{
			Binder.Bind(Params.Constants);
		}
	};

	static bool MeshNeedsDeform(GPUScene& Scene, GPUSceneMesh& Mesh)
	{
		if (Mesh.MeshResource == nullptr || Mesh.Deform == nullptr)
			return false;

		GPUSceneMeshInstance* Instance = Scene.MeshInstances.Get(Mesh.Instance);
		assert(Instance != nullptr);

		const bool bHasSkinning =
			Mesh.MeshResource->BoneIndices != 0 &&
			Mesh.MeshResource->BoneWeights != 0 &&
			Instance->SkinMatricesAddress != 0 &&
			Instance->SkinMatrixCount > 0;
		const bool bHasMorphing =
			Mesh.MeshResource->MorphDeltas != 0 &&
			Instance->MorphWeightsAddress != 0 &&
			Instance->MorphWeightCount > 0;

		return
			Mesh.Deform->Header != 0 &&
			Mesh.Deform->VertexCount > 0 &&
			(bHasSkinning || bHasMorphing);
	}

	static void AddBufferBarrier(std::vector<VkBufferMemoryBarrier>& Barriers, Buffer* Buffer, VkAccessFlags SrcAccess, VkAccessFlags DstAccess)
	{
		if (Buffer == nullptr)
			return;

		BufferVulkan* VkBuffer = static_cast<BufferVulkan*>(Buffer);

		VkBufferMemoryBarrier Barrier;
		Barrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
		Barrier.pNext = nullptr;
		Barrier.srcAccessMask = SrcAccess;
		Barrier.dstAccessMask = DstAccess;
		Barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		Barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		Barrier.buffer = VkBuffer->_Buffer;
		Barrier.offset = 0;
		Barrier.size = Buffer->GetSize();
		Barriers.push_back(Barrier);
	}

	static void DeformMeshesRG(RenderGraph& Graph)
	{
		PROFILE_SCOPE("Deform meshes", Geometry);
		std::vector<u32> Deforming; // in Meshes
		for (HStableMeshInstanceId Id : Graph.Scene->DeformingInstances)
		{
			for (HStableMeshId Primitive : Graph.Scene->MeshInstances.Get(Id)->Primitives)
			{
				if (MeshNeedsDeform(*Graph.Scene, *Graph.Scene->Meshes.Get(Primitive)))
					Deforming.push_back((u32)Graph.Scene->Meshes.GetDenseIndex(Primitive));
			}
		}

		if (Deforming.empty())
			return;
		std::sort(Deforming.begin(), Deforming.end());

		RenderPassParameters Parameters;
		RenderPassDependencies Dependencies(Graph.Allocator);
		Graph.AddPass("Deform Meshes", RenderGraphPassType::Compute, Parameters, Dependencies, [Deforming = std::move(Deforming)](RenderGraphContext& Context)
		{
			RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterDeformMeshes, Context);

			ComputePipeline* Pipeline = GetComputePipeline<DeformMeshShader>(Context, { 0 });
			Context.CommandBuffer->BindComputePipeline(Pipeline);

			const bool bSupportsRayTracing = Context.Device->SupportsRayTracing();
			bool bDeformed = false;
			std::vector<AccelerationStructure*> RebuiltBLASes;
			std::vector<DeformMeshParams> Deformed;
			u32 FullBuildCount = 0;

			for (u32 i : Deforming)
			{
				GPUSceneMesh& Mesh = Context.Scene->Meshes[i];
				GPUSceneMeshInstance* Instance = Context.Scene->MeshInstances.Get(Mesh.Instance);
				assert(Instance != nullptr);

				GPUMeshDeform* Deform = Mesh.Deform;
				const bool bHasSkinning =
					Mesh.MeshResource->BoneIndices != 0 &&
					Mesh.MeshResource->BoneWeights != 0 &&
					Instance->SkinMatricesAddress != 0 &&
					Instance->SkinMatrixCount > 0;
				const bool bHasMorphing =
					Mesh.MeshResource->MorphDeltas != 0 &&
					Instance->MorphWeightsAddress != 0 &&
					Instance->MorphWeightCount > 0;

				DeformMeshShader::Parameters ShaderParameters;
				ShaderParameters.Constants.Value = DeformMeshParams{
					.Geometry = Mesh.MeshResource->Geometry,
					.GeometryPool = Context.Device->Resources->GetGeometryAddress(),
					.BoneIndices = bHasSkinning ? Mesh.MeshResource->BoneIndices : 0,
					.BoneWeights = bHasSkinning ? Mesh.MeshResource->BoneWeights : 0,
					.SkinMatrices = bHasSkinning ? Instance->SkinMatricesAddress : 0,
					.OutPositions = Deform->Positions,
					.OutPrevPositions = Deform->PrevPositions,
					.OutNormals = Deform->Normals,
					.MorphDeltas = bHasMorphing ? Mesh.MeshResource->MorphDeltas : 0,
					.MorphWeights = bHasMorphing ? Instance->MorphWeightsAddress : 0,
					.VertexCount = Deform->VertexCount,
					.SkinMatrixCount = bHasSkinning ? Instance->SkinMatrixCount : 0,
					.MorphWeightCount = bHasMorphing ? Instance->MorphWeightCount : 0,
					.ClusterCount = Deform->ClusterCount,
					.OutGeometry = Deform->Header,
				};
				const Box Bounds = Context.Scene->GetLocalMeshBounds(Mesh);
				ShaderParameters.Constants.Value.BoundsSphere = Bounds.IsValid()
					? Vector4(Bounds.CalcCenter(), Bounds.CalcSize().Length() * 0.5f)
					: Vector4(Mesh.MeshResource->Bounds.CalcCenter(), 1e6f); // unknown: always drawn, at LOD 0
				Deformed.push_back(ShaderParameters.Constants.Value);
				Context.BindComputeParameters<DeformMeshShader>(Pipeline, ShaderParameters);

				const u32 GroupCount = (Deform->VertexCount + 63) / 64;
				Context.CommandBuffer->Dispatch(GroupCount, 1, 1);

				bDeformed = true;
			}

			// the outputs live in the geometry pool: one memory barrier covers them. The BLAS
			// refit reads the vertices as build input: shader read at the build stage.
			if (bDeformed)
			{
				VkMemoryBarrier DeformBarrier{ VK_STRUCTURE_TYPE_MEMORY_BARRIER };
				DeformBarrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
				DeformBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;

				// the posed clusters, from the posed vertices
				vkCmdPipelineBarrier(Context.CommandBuffer->_CmdBuf, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &DeformBarrier, 0, nullptr, 0, nullptr);
				ComputePipeline* ClusterPipeline = GetComputePipeline<DeformMeshShader>(Context, { 1 });
				Context.CommandBuffer->BindComputePipeline(ClusterPipeline);
				for (const DeformMeshParams& Params : Deformed)
				{
					DeformMeshShader::Parameters ShaderParameters;
					ShaderParameters.Constants.Value = Params;
					Context.BindComputeParameters<DeformMeshShader>(ClusterPipeline, ShaderParameters);
					Context.CommandBuffer->Dispatch((Params.ClusterCount + 63) / 64, 1, 1);
				}

				const VkPipelineStageFlags DeformDstStages = bSupportsRayTracing
					? (VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR)
					: (VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

				vkCmdPipelineBarrier(Context.CommandBuffer->_CmdBuf,
					VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
					DeformDstStages,
					0,
					1, &DeformBarrier,
					0, nullptr,
					0, nullptr);
			}

			const int FullBuildInterval = CVar_DeformBLASFullBuildInterval.GetValue();
			const int FullBuildBudget = Math::Max(CVar_DeformBLASFullBuildBudget.GetValue(), 0);
			int FullBuildsRemaining = FullBuildInterval > 0 ? FullBuildBudget : 0;

			for (u32 i : Deforming)
			{
				if (!bSupportsRayTracing)
					break;
				GPUSceneMesh& Mesh = Context.Scene->Meshes[i];
				AccelerationStructure* BLAS = Context.Device->BLASes->Get(Mesh.Deform->BLAS);
				if (BLAS == nullptr)
					continue;

				GPUMeshDeform* Deform = Mesh.Deform;
				Deform->FramesSinceFullBLASBuild++;

				const bool bDoFullBuild =
					FullBuildsRemaining > 0 &&
					Deform->FramesSinceFullBLASBuild >= (u32)FullBuildInterval;
				const AccelerationStructureBuildMode BuildMode = bDoFullBuild
					? AccelerationStructureBuildMode::Build
					: AccelerationStructureBuildMode::Update;

				Context.CommandBuffer->BuildAccelerationStructure(BLAS, u32(BLAS->GetDesc().IndicesCount / 3), BuildMode);
				if (bDoFullBuild)
				{
					Deform->FramesSinceFullBLASBuild = 0;
					FullBuildsRemaining--;
					FullBuildCount++;
				}

				RebuiltBLASes.push_back(BLAS);
			}
			AddProfilingCount(CountingCounter_GPUScene_DeformBLASFullBuilds, FullBuildCount);

			std::vector<VkBufferMemoryBarrier> BLASBarriers;
			for (AccelerationStructure* BLAS : RebuiltBLASes)
			{
				AccelerationStructureVulkan* BLASVk = static_cast<AccelerationStructureVulkan*>(BLAS);
				AddBufferBarrier(BLASBarriers, BLASVk->_Buffer, VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR, VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR);
			}

			if (!BLASBarriers.empty())
			{
				vkCmdPipelineBarrier(Context.CommandBuffer->_CmdBuf,
					VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
					VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR | VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
					0,
					0, nullptr,
					(u32)BLASBarriers.size(), BLASBarriers.data(),
					0, nullptr);
			}
		});
	}

	// The view's decals, as the shaders read them: those whose box is in the view, in blend order
	// (sort order, then the scene's order), at most GPUScene::MaxVisibleDecals. Decals without a loaded
	// material are left out.
	static void GatherVisibleDecals(const GPUScene& Scene, const GPUResources& Resources, const RenderView& View, std::vector<GPUDecalCompact>& Out)
	{
		PROFILE_SCOPE("Gather visible decals", Shading);
		Out.clear();
		const u32 Count = (u32)Scene.Decals.Size();
		if (Count == 0)
			return;

		const Frustum ViewFrustum(View.CameraCur.GetViewProjection(), Frustum::DepthRange::ZeroToOne);
		const Box     UnitBox(Vector3(-0.5f), Vector3(0.5f));

		static std::vector<u32> Visible;
		Visible.clear();
		for (u32 i = 0; i < Count; i++)
		{
			const GPUDecal& Decal = Scene.Decals.Data()[i];
			if (Resources.Slot(Decal.Material) != GPUResources::InvalidSlot && ViewFrustum.Intersects(UnitBox.CalcTransformedBox(Decal.Model)))
				Visible.push_back(i);
		}

		// equal sort orders keep the scene's order
		std::stable_sort(Visible.begin(), Visible.end(), [&](u32 A, u32 B) { return Scene.Decals.Data()[A].SortOrder < Scene.Decals.Data()[B].SortOrder; });
		if (Visible.size() > (size_t)GPUScene::MaxVisibleDecals)
		{
			Log::Warning("GPUScene: %d decals in view, only the first %d (by sort order) are drawn", (int)Visible.size(), GPUScene::MaxVisibleDecals);
			Visible.resize(GPUScene::MaxVisibleDecals);
		}

		Out.reserve(Visible.size());
		for (u32 Index : Visible)
		{
			const GPUDecal& Decal = Scene.Decals.Data()[Index];
			Out.push_back(GPUDecalCompact{
				.Model        = Decal.Model,
				.ModelInverse = Decal.ModelInverse,
				.MaterialId   = Resources.Slot(Decal.Material),
				.Layers       = Decal.Layers,
				.Opacity      = Decal.Opacity,
				.CosFadeStart = Decal.CosFadeStart,
				.CosFadeEnd   = Decal.CosFadeEnd,
				._Pad         = {},
			});
		}
	}

	static bool HasUploadedSkinning(const GPUSceneMesh& Mesh, const GPUSceneMeshInstance& Instance)
	{
		return
			Mesh.MeshResource->BoneIndices != 0 &&
			Mesh.MeshResource->BoneWeights != 0 &&
			Instance.SkinMatricesAddress != 0 &&
			Instance.SkinMatrixCount > 0;
	}

	static bool HasUploadedMorphing(const GPUSceneMesh& Mesh, const GPUSceneMeshInstance& Instance)
	{
		return
			Mesh.MeshResource->MorphDeltas != 0 &&
			Mesh.MeshResource->MorphTargetCount > 0 &&
			Instance.MorphWeightsAddress != 0 &&
			Instance.MorphWeightCount > 0;
	}

	// Drawn from its own deformed geometry
	static bool UsesDeform(const GPUScene& Scene, const GPUSceneMesh& Mesh)
	{
		const GPUSceneMeshInstance* Instance = Scene.MeshInstances.Get(Mesh.Instance);
		assert(Instance != nullptr);
		const bool bMorphing = HasUploadedMorphing(Mesh, *Instance);
		if (bMorphing)
			assert(Instance->MorphWeightCount == Mesh.MeshResource->MorphTargetCount);
		return (HasUploadedSkinning(Mesh, *Instance) || bMorphing) && Mesh.Deform != nullptr && Mesh.Deform->Header != 0;
	}

	static bool HasMoved(const GPUSceneMesh& Mesh)
	{
		return memcmp(&Mesh.PrevTransform, &Mesh.Transform, sizeof(Matrix)) != 0;
	}

	// What goes in here and can change is marked with GPUScene::MarkMeshChanged where it does
	static GPUSceneMeshCompact MakeMeshRecord(const GPUScene& Scene, const GPUSceneMesh& Mesh)
	{
		const GPUResources& Resources = *Scene.Device->Resources;
		const bool bUseDeform = UsesDeform(Scene, Mesh);
		GPUSceneMeshCompact Record{
			.Transform  = Mesh.Transform,
			.Geometry   = Resources.GetGeometryOffset(bUseDeform ? Mesh.Deform->Header : Mesh.MeshResource->Geometry), // a deformed instance: its own header
			.MaterialId = (u16)Resources.Slot(Mesh.MaterialId),
			.Flags      = u16((Mesh.MotionHistoryValid ? 1u : 0u) | (bUseDeform ? 2u : 0u) | (Mesh.CastShadows ? 4u : 0u) | (Mesh.VisibleInMainView ? 0u : 8u) | (u32(Mesh.OceanSlot) << 4) | (HasMoved(Mesh) ? 128u : 0u) | ((Mesh.DecalLayers & 0xFFu) << 8)),
		};
		PackLightmapPlacement(Scene.GetLightmapTextureIndex(Mesh.LightmapId), Mesh.LightmapAtlasSize, Mesh.LightmapScaleOffset, Record.Placement);
		if (Mesh.Water != 0)
		{
			Record.Placement[0] = 0xFFFF;
			Record.Placement[1] = Mesh.Water;
		}
		return Record;
	}

	// r.Mesh.CheckRecords: Written has just gone to MeshesBuffer, everything else must still be right
	static void CheckMeshRecords(GPUScene& Scene, std::span<const GPUScene::HMeshRange> Written)
	{
		PROFILE_SCOPE("Check mesh records", Geometry);
		std::vector<GPUSceneMeshCompact>& Held = Scene.CheckedMeshRecords;
		std::vector<GPUMatrix3x4>& HeldPrevious = Scene.CheckedPrevious;
		Held.resize(Scene.Meshes.Size());
		HeldPrevious.resize(Scene.Meshes.Size());
		for (const GPUScene::HMeshRange& Range : Written)
		{
			for (u32 i = Range.First; i < Range.First + Range.Count; i++)
			{
				Held[i]         = MakeMeshRecord(Scene, Scene.Meshes[i]);
				HeldPrevious[i] = Scene.Meshes[i].PrevTransform;
			}
		}

		u32 Wrong = 0;
		for (u32 i = 0; i < (u32)Held.size(); i++)
		{
			const GPUSceneMeshCompact Now = MakeMeshRecord(Scene, Scene.Meshes[i]);
			const GPUSceneMeshCompact Old = Held[i];
			const GPUMatrix3x4 Previous = Scene.Meshes[i].PrevTransform;
			const bool bPrevious = HasMoved(Scene.Meshes[i]) && memcmp(&Previous, &HeldPrevious[i], sizeof(Previous)) != 0;
			if (memcmp(&Now, &Old, sizeof(Now)) == 0 && !bPrevious)
				continue;

			if (Wrong++ < 8)
			{
				const char* Field =
					memcmp(&Now.Transform, &Old.Transform, sizeof(Now.Transform)) != 0 ? "transform" :
					bPrevious                        ? "previous transform" :
					Now.Geometry != Old.Geometry     ? "geometry" :
					Now.MaterialId != Old.MaterialId ? "material" :
					Now.Flags != Old.Flags           ? "flags" : "lightmap or water";
				const Vector4 Position = Scene.Meshes[i].Transform.GetColumn(3);
				Log::Error("Mesh record %u at (%.2f, %.2f, %.2f) wasn't uploaded after its %s changed", i, Position.X, Position.Y, Position.Z, Field);
			}
			Held[i]         = Now; // reported once
			HeldPrevious[i] = Previous;
		}
		if (Wrong > 8)
			Log::Error("... and %u more mesh records", Wrong - 8);
	}

	// Those that changed. The rest of MeshesBuffer keeps what earlier frames wrote.
	static void UploadMeshRecords(RenderGraph& Graph)
	{
		PROFILE_SCOPE("Write changed records", Geometry);
		GPUScene& Scene = *Graph.Scene;
		const bool bCheck = CVar_CheckMeshRecords.GetValue();
		if (!bCheck)
		{
			Scene.CheckedMeshRecords = {};
			Scene.CheckedPrevious    = {};
		}
		else if (Scene.CheckedMeshRecords.empty())
			Scene.bMeshRecordsLost = true; // from here on it is known what the buffer holds

		const std::vector<GPUScene::HMeshRange> Ranges = Scene.TakeChangedMeshes();
		u32 Count = 0;
		for (const GPUScene::HMeshRange& Range : Ranges)
		{
			// The place in the uploads is taken here; the workers fill it, each its own records
			GPUSceneMeshCompact* Records = (GPUSceneMeshCompact*)Graph.Device->Uploads.MapBuffer(Scene.MeshesBuffer, u64(Range.First) * sizeof(GPUSceneMeshCompact), u64(Range.Count) * sizeof(GPUSceneMeshCompact));
			TaskSystem::Get().ParallelFor("Write mesh records", Range.Count, 512, [&](u32 Begin, u32 End)
			{
				for (u32 i = Begin; i < End; i++)
					Records[i] = MakeMeshRecord(Scene, Scene.Meshes[Range.First + i]); // whole and in order: this memory is slow to read back
			}, EProfileColour::Geometry);
			Count += Range.Count;

			// Only where something moved: nothing else reads it
			const std::span<const GPUSceneMesh> Meshes(&Scene.Meshes[Range.First], Range.Count);
			if (std::any_of(Meshes.begin(), Meshes.end(), HasMoved))
			{
				GPUMatrix3x4* Previous = (GPUMatrix3x4*)Graph.Device->Uploads.MapBuffer(Scene.PreviousTransformsBuffer, u64(Range.First) * sizeof(GPUMatrix3x4), u64(Range.Count) * sizeof(GPUMatrix3x4));
				for (const GPUSceneMesh& Mesh : Meshes)
					*Previous++ = Mesh.PrevTransform;
			}
		}
		AddProfilingCount(CountingCounter_GPUScene_MeshRecords, Count);

		if (Scene.bWatersChanged)
			Graph.Device->Uploads.UploadBuffer(Scene.WatersBuffer, 0, Scene.Waters.data(), Scene.Waters.size() * sizeof(GPUWaterCompact));
		Scene.bWatersChanged = false;
		PROFILE_TEXT("%u of %u meshes, %u ranges", Count, (u32)Scene.Meshes.Size(), (u32)Ranges.size());

		if (bCheck)
			CheckMeshRecords(Scene, Ranges);
	}

	void UploadGPUSceneRG(RenderGraph& Graph, const RenderView& View, DeferredRenderContext* DeferredContext, bool PathTraced)
	{
		PROFILE_SCOPE("Upload scene", Geometry);
		RENDER_GRAPH_SCOPED_COLOUR(Graph, Geometry);
		// shared textures and materials changed since the last upload; the ring flush below sends them
		GPUResources& Resources = *Graph.Device->Resources;
		CreateSkyMaps(Graph, View);
		Resources.Flush();

		Graph.Scene->Update();
		Graph.Scene->EnsureMeshCapacity();
		if (DeferredContext)
		{
			PrepareShadows(Graph, View, DeferredContext->Shadows);
		}

		PrepareFoliageFrame(Graph, View);
		PrepareClusterFrame(Graph, View, DeferredContext);
		PrepareOcean(Graph, View, PathTraced);

		static std::vector<GPUDecalCompact> VisibleDecals;
		GatherVisibleDecals(*Graph.Scene, Resources, View, VisibleDecals);

		// Scene
		{
			GPUSceneCompact Compact = Graph.Scene->CreateCompact(View);
			Compact.DecalsCount = (u32)VisibleDecals.size();
			u32 FeedbackEnabled = 0;
			Graph.Device->Streaming->GetFeedbackFrame(Compact.TextureFeedbackFrame, FeedbackEnabled);
			Compact.TextureFeedbackAnisotropy = FeedbackEnabled != 0 ? Graph.Device->GetMaterialAnisotropy() : 0;
			if (!Graph.Scene->FoliageFrame.Dispatches.empty())
			{
				Compact.FoliageInstances  = Graph.Scene->FoliageInstancesBuffer->GetDeviceAddress();
				Compact.FoliagePrototypes = Graph.Scene->FoliagePrototypesBuffer->GetDeviceAddress();
			}
			Compact.VisibleClusters = Graph.Scene->VisibleClustersBuffer->GetDeviceAddress();
			Compact.GeometryPool = Resources.GetGeometryAddress();
			if (DeferredContext)
			{
				PrepareFog(Graph, View, Compact.VolumetricFog);
			}
			PrepareClouds(Graph, View, Compact.Clouds);
			Compact.OceanBuffer  = Graph.Scene->Ocean.Traced ? Graph.Scene->Ocean.Vertices->GetDeviceAddress() : 0;
			Graph.Device->Uploads.UploadBuffer(Graph.Scene->SceneBuffer, 0, &Compact, sizeof(Compact));
		}

		// Lights
		if (Graph.Scene->Lights.Size() > 0)
		{
			PROFILE_SCOPE("Write lights", Shading);
			u32 NumLights = (u32)Graph.Scene->Lights.Size();
			void* Ptr = Graph.Device->Uploads.MapBuffer(Graph.Scene->LightsBuffer, 0, NumLights * sizeof(GPULightCompact));

			for (u32 i = 0; i < NumLights; i++)
			{
				((GPULightCompact*)Ptr)[i] = DeferredContext ? DeferredContext->Shadows.Frame.Lights[i] : CreateCompact(Graph.Scene->Lights[i]);
			}
		}

		// Meshes
		if (Graph.Scene->Meshes.Size() > 0)
		{
			PROFILE_SCOPE("Upload mesh records", Geometry);
			const std::vector<HStableMeshInstanceId>& Deforming = Graph.Scene->DeformingInstances;
			const u32 NumMeshInstances = (u32)Deforming.size();
			std::vector<u32> SkinMatrixOffsets(NumMeshInstances, (u32)-1);
			u32 SkinMatrixTotal = 0;
			std::vector<u32> MorphWeightOffsets(NumMeshInstances, (u32)-1);
			u32 MorphWeightTotal = 0;

			for (u32 i = 0; i < NumMeshInstances; i++)
			{
				GPUSceneMeshInstance& Instance = *Graph.Scene->MeshInstances.Get(Deforming[i]);
				Instance.SkinMatricesAddress = 0;
				Instance.SkinMatrixCount = 0;
				Instance.MorphWeightsAddress = 0;
				Instance.MorphWeightCount = 0;

				if (!Instance.SkinMatrices.empty())
				{
					const u32 SkinMatrixCount = (u32)Instance.SkinMatrices.size();
					assert(SkinMatrixTotal + SkinMatrixCount <= GPUScene::MaxSkinMatrices);
					SkinMatrixOffsets[i] = SkinMatrixTotal;
					SkinMatrixTotal += SkinMatrixCount;
				}

				if (!Instance.MorphWeights.empty())
				{
					const u32 MorphWeightCount = (u32)Instance.MorphWeights.size();
					assert(MorphWeightTotal + MorphWeightCount <= GPUScene::MaxMorphWeights);
					MorphWeightOffsets[i] = MorphWeightTotal;
					MorphWeightTotal += MorphWeightCount;
				}
			}
			AddProfilingCount(CountingCounter_GPUScene_Bones, SkinMatrixTotal);
			AddProfilingCount(CountingCounter_GPUScene_Morphs, MorphWeightTotal);

			if (SkinMatrixTotal > 0)
			{
				Matrix* SkinMatricesPtr = (Matrix*)Graph.Device->Uploads.MapBuffer(Graph.Scene->SkinMatricesBuffer, 0, SkinMatrixTotal * sizeof(Matrix));
				for (u32 i = 0; i < NumMeshInstances; i++)
				{
					if (SkinMatrixOffsets[i] == (u32)-1)
						continue;

					GPUSceneMeshInstance& Instance = *Graph.Scene->MeshInstances.Get(Deforming[i]);
					Instance.SkinMatricesAddress = Graph.Scene->SkinMatricesBuffer->GetDeviceAddress() + (u64)SkinMatrixOffsets[i] * sizeof(Matrix);
					Instance.SkinMatrixCount = (u32)Instance.SkinMatrices.size();

					Matrix* Dst = SkinMatricesPtr + SkinMatrixOffsets[i];
					for (u32 MatrixIndex = 0; MatrixIndex < Instance.SkinMatrixCount; MatrixIndex++)
						Dst[MatrixIndex] = Instance.SkinMatrices[MatrixIndex];
				}
			}

			if (MorphWeightTotal > 0)
			{
				float* MorphWeightsPtr = (float*)Graph.Device->Uploads.MapBuffer(Graph.Scene->MorphWeightsBuffer, 0, MorphWeightTotal * sizeof(float));
				for (u32 i = 0; i < NumMeshInstances; i++)
				{
					if (MorphWeightOffsets[i] == (u32)-1)
						continue;

					GPUSceneMeshInstance& Instance = *Graph.Scene->MeshInstances.Get(Deforming[i]);
					Instance.MorphWeightsAddress = Graph.Scene->MorphWeightsBuffer->GetDeviceAddress() + (u64)MorphWeightOffsets[i] * sizeof(float);
					Instance.MorphWeightCount = (u32)Instance.MorphWeights.size();

					float* Dst = MorphWeightsPtr + MorphWeightOffsets[i];
					for (u32 WeightIndex = 0; WeightIndex < Instance.MorphWeightCount; WeightIndex++)
						Dst[WeightIndex] = Instance.MorphWeights[WeightIndex];
				}
			}

			for (HStableMeshInstanceId Id : Deforming)
			{
				const GPUSceneMeshInstance& Instance = *Graph.Scene->MeshInstances.Get(Id);
				for (HStableMeshId Primitive : Instance.Primitives)
				{
					const GPUSceneMesh& Mesh = *Graph.Scene->Meshes.Get(Primitive);
					if (!UsesDeform(*Graph.Scene, Mesh))
						continue;
					AddProfilingCount(CountingCounter_GPUScene_DeformableMeshes, 1);
					if (HasUploadedMorphing(Mesh, Instance))
						AddProfilingCount(CountingCounter_GPUScene_MorphVertices, (u64)Mesh.Deform->VertexCount * Instance.MorphWeightCount);
				}
			}

			UploadMeshRecords(Graph);
		}

		// Decals: the visible ones, read by the tile prepare pass and every pass that applies them
		if (!VisibleDecals.empty())
		{
			Graph.Device->Uploads.UploadBuffer(Graph.Scene->DecalsBuffers, 0, VisibleDecals.data(), VisibleDecals.size() * sizeof(GPUDecalCompact));
		}

		// Particles
		{
			PROFILE_SCOPE("Write particles", Simulation);
			u32 NumEmitters = (u32)Graph.Scene->Particles.Size();
			for (u32 i = 0; i < NumEmitters; i++)
			{
				const GPUSceneParticles& Particles = Graph.Scene->Particles[i];

				u32 NumParticles = (u32)Particles.ParticleInstance->Particles.Count;

				if (NumParticles == 0)
					continue;

				GPUParticleCompact* Ptr = (GPUParticleCompact*)Graph.Device->Uploads.MapBuffer(Particles.DataBuffer, 0, NumParticles * sizeof(GPUParticleCompact));

				// pack particles
				for (u32 j = 0; j < NumParticles; j++)
				{
					auto& Container = Particles.ParticleInstance->Particles;

					const float NormalisedAge = Math::Clamp(Container.Ages[j] / Math::Max(Container.Lifetimes[j], 0.001f), 0.0f, 1.0f);

					GPUParticleCompact Particle{
						.Position_Rotation = Vector4(Container.Positions[j], Container.Rotations[j]),
						.Size_Frame = Vector4(Container.Sizes[j], NormalisedAge),
						.Colour = Container.Colors[j]
					};

					Ptr[j] = Particle;
				}
			}
		}

		// first builds are recorded before the graph's updates of the same BLASes
		Graph.Device->Uploads.Flush();

		DeformMeshesRG(Graph);
		MoveOcean(Graph);
		DrawClouds(Graph);

		RenderPassParameters Parameters;
		RenderPassDependencies Dependencies(Graph.Allocator);
		Graph.AddPass("Build TLAS", RenderGraphPassType::Compute, Parameters, Dependencies, [View](RenderGraphContext& Context)
		{
			RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterBuildTLAS, Context);

			// TLAS
			{
				PROFILE_SCOPE("Upload instances", Geometry);
				AccelerationStructureDesc& Desc = Context.Scene->TLAS->GetDescMut();
				Desc.Instances.resize(Context.Scene->Meshes.Size());

				TaskSystem::Get().ParallelFor("Gather instances", (u32)Desc.Instances.size(), 1024, [&](u32 Begin, u32 End)
				{
					for (u32 i = Begin; i < End; i++)
					{
						GPUSceneMesh& Mesh = Context.Scene->Meshes[i];

						AccelerationStructureInstance& Instance = Desc.Instances[i];
						Instance.Blas = MeshNeedsDeform(*Context.Scene, Mesh) ? Context.Device->BLASes->Get(Mesh.Deform->BLAS) : nullptr;
						if (Instance.Blas == nullptr)
							Instance.Blas = Context.Device->BLASes->Get(Mesh.MeshResource->BLAS);
						Instance.Transform = Mesh.Transform;
						if (Context.Scene->Ocean.Traced && Mesh.OceanSlot != 0)
						{
							Instance.Blas      = Context.Device->BLASes->Get(Context.Scene->Ocean.BLAS[Mesh.OceanSlot - 1]);
							Instance.Transform = Matrix(1);
						}

						const MaterialShadingMode Mode = Context.Scene->GetShadingMode(Mesh);
						Instance.AlphaTested = Mode == MaterialShadingMode::Masked;
						if (Mode == MaterialShadingMode::Water)
							Instance.Mask = Mesh.VisibleInMainView ? RTInstanceMaskWater : u8(0);
						else
							Instance.Mask = (Mesh.CastShadows ? RTInstanceMaskShadowCaster : u8(0)) | (Mesh.VisibleInMainView ? RTInstanceMaskVisible : u8(0));
					}
				}, EProfileColour::Geometry);

				Context.Device->UpdateAccelerationStructureBuffer(Context.Scene->TLAS, (u32)Context.Scene->Meshes.Size());
				Context.CommandBuffer->BuildAccelerationStructure(Context.Scene->TLAS, (u32)Context.Scene->Meshes.Size());

				// TLAS sync
				{
					AccelerationStructureVulkan* TLAS = static_cast<AccelerationStructureVulkan*>(Context.Scene->TLAS);
					BufferVulkan* Buffer = static_cast<BufferVulkan*>(TLAS->_Buffer);

					// TODO: RHI sync
					VkBufferMemoryBarrier VkBarrier;
					VkBarrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
					VkBarrier.pNext = nullptr;
					VkBarrier.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
					VkBarrier.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
					VkBarrier.srcQueueFamilyIndex = 0;
					VkBarrier.dstQueueFamilyIndex = 0;
					VkBarrier.buffer = Buffer->_Buffer;
					VkBarrier.offset = 0;
					VkBarrier.size = Buffer->GetSize();

					vkCmdPipelineBarrier(Context.CommandBuffer->_CmdBuf, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR, 0,
						0, 0, // memory barrier
						1, &VkBarrier, // buffer memory barrier
						0, 0  // image memory barrier
					);
				}
			}
		});
	}

}
