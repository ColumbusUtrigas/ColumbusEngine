#include "RenderPasses.h"
#include "Graphics/ShaderCache.h"
#include "Graphics/GPUResources.h"
#include "Graphics/BLASSystem.h"
#include "Core/CVar.h"
#include "ShaderBytecode/ShaderBytecode.h"
#include "Math/Frustum.h"

///////////////////////////////////////////////////////////////////////////////////////////////////
// Water: meshes with a material in the Water mode (AWater).
//
// The opaque scene, with the bed under the water, is drawn and lit as ever. Water is a surface over
// it, in two halves around that:
//
//   PrepareFrontSurface finds the water in view and makes the front surface's textures. The thin GBuffer
//                       fills in the scene's normal, roughness and motion with its own.
//   RenderFrontSurface  after that: copies the scene's depth and draws the water over it all. The reflection pass traces and denoises this
//                       "front surface", so a pixel has one reflection: the water's where there is
//                       water, the scene's elsewhere. The bed shades without one (ShadingPass.hlsl).
//   RenderWater         after the lighting and the sky: puts the water over the lit scene
//                       (WaterShading.hlsl). The fog and everything later go by the front surface.
//
// Only the nearest water of a pixel is seen, and only from above. With no water in view the front
// surface is the scene's textures and nothing is added to the frame.
//
// SimulateWaterWaves makes the waves (WaterWaves.hlsl): each frame, for all water, those of the open sea
// in the world's wind, in four bands of wavelengths. Every water takes of a band what its OpenDistance and
// Depth allow (Water.hlsli). What gets too fine for a pixel makes it rougher.
//
// An ocean (AWater::Ocean) really moves. PrepareOcean and MoveOcean, in UploadGPUSceneRG, make its surface
// once a frame: rings of a grid around the camera, moved by the longer waves (WaterOcean.hlsl), in one
// buffer (HOceanGrid) that is drawn, and that rays can trace too: the path tracer does, the game with
// r.Water.OceanTraced. Foam is where waves press the surface together, and for some seconds after.
//
// Water with a FlowSpeed is simulated when its map is baked (WaterMap.h): the map has its current, its foam and how
// high it stands over rocks and behind jumps. The bake also makes the mesh with that shape, which is drawn and traced as
// any other; its vertices swell a little around it (RaisedNow), only when drawn.
//
// The bed is lit by the sun through the waves: caustics (AddCausticPasses, SampleCaustics), which change only the sun's part
// of the light that the bed has already. The surface pass works out how bright it is, RenderWater puts it on the bed.
// Ground that a wave of an ocean just left stays wet for some seconds: water without depth that lies on it (FRONT_PASS 2).
//
// Rays see water with RT_INSTANCE_MASK_WATER only: reflections and the path tracer do, as an
// opaque surface; shadows and bounced light go through it to the bed.

DECLARE_GPU_PROFILING_COUNTER(GpuCounterWaterWaves);
DECLARE_GPU_PROFILING_COUNTER(GpuCounterWaterCaustics);
DECLARE_GPU_PROFILING_COUNTER(GpuCounterOceanVertices);
DECLARE_GPU_PROFILING_COUNTER(GpuCounterOceanBLAS);
DECLARE_GPU_PROFILING_COUNTER(GpuCounterFrontDepth);
DECLARE_GPU_PROFILING_COUNTER(GpuCounterFrontSurface);
DECLARE_GPU_PROFILING_COUNTER(GpuCounterWater);

IMPLEMENT_GPU_PROFILING_COUNTER("Water Waves", "RenderGraphGPU", GpuCounterWaterWaves);
IMPLEMENT_GPU_PROFILING_COUNTER("Water Caustics", "RenderGraphGPU", GpuCounterWaterCaustics);
IMPLEMENT_GPU_PROFILING_COUNTER("Ocean Vertices", "RenderGraphGPU", GpuCounterOceanVertices);
IMPLEMENT_GPU_PROFILING_COUNTER("Ocean BLAS", "RenderGraphGPU", GpuCounterOceanBLAS);
IMPLEMENT_GPU_PROFILING_COUNTER("Water Depth Copy", "RenderGraphGPU", GpuCounterFrontDepth);
IMPLEMENT_GPU_PROFILING_COUNTER("Water Surface", "RenderGraphGPU", GpuCounterFrontSurface);
IMPLEMENT_GPU_PROFILING_COUNTER("Water Shading", "RenderGraphGPU", GpuCounterWater);

namespace Columbus
{

	static constexpr u32 WaveSize       = 256; // WAVE_SIZE, WAVE_BANDS and WAVE_SHAPE_BANDS in Water.hlsli
	static constexpr u32 WaveBands      = 4;
	static constexpr u32 WaveShapeBands = 2;

	static constexpr float CrestSeconds = 5.0f; // foam goes to a third in that time

	struct WaterWavesConstants
	{
		float TimeOffset  = 0;
		float Keep        = 0;
		u32   HasPrevious = 0;
	};

	struct WaterWavesShader
	{
		static constexpr const char* Path = "./PrecompiledShaders/WaterWaves.csd";

		struct Permutation
		{
			int Pass  = 0; // along X, along Z, the next mip; caustics: light's way, its brightness, cleared
			int Shape = 0; // what moves the ocean, not the slopes
		};

		static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder)
		{
			Builder.Axis("WAVES_PASS", &Permutation::Pass);
			Builder.Axis("WAVES_SHAPE", &Permutation::Shape);
		}

		struct Parameters
		{
			Permutation          Shader; // not bound: which of them
			ShaderGPUScene       Scene;
			ShaderSampledTexture Source;
			ShaderStorageTexture Output;
			ShaderSampledTexture Previous;
			ShaderPushConstants<WaterWavesConstants> Constants { {}, ShaderType::Compute };
		};

		static void Bind(ShaderBinder& Binder, const Parameters& Params)
		{
			if (Params.Shader.Pass == 0)
				Binder.Bind(Params.Scene);
			else if (Params.Shader.Pass != 5)
				Binder.Bind(Params.Source, 2, 0);
			Binder.Bind(Params.Output, 2, 1);
			if (Params.Shader.Pass == 1 && Params.Shader.Shape != 0)
				Binder.Bind(Params.Previous, 2, 2);
			if (Params.Shader.Pass == 0 || (Params.Shader.Pass == 1 && Params.Shader.Shape != 0))
				Binder.Bind(Params.Constants);
		}
	};

	// One moment of the waves. Previous only for Shape
	static RenderGraphTextureRef AddWavePasses(RenderGraph& Graph, bool Shape, const char* Name, const WaterWavesConstants& Constants = {}, const ShaderSampledTexture& Previous = {}, bool Mips = true)
	{
		const int Layers = Shape ? WaveShapeBands * 2 : WaveBands;

		TextureDesc2 Desc;
		Desc.Type        = TextureType::Texture2DArray;
		Desc.Usage       = TextureUsage::StorageSampled;
		Desc.Width       = Desc.Height = WaveSize;
		Desc.ArrayLayers = Layers;
		Desc.Format      = TextureFormat::RGBA32F;
		const RenderGraphTextureRef Rows = Graph.CreateTexture(Desc, "Water Wave Rows");
		Desc.Format      = TextureFormat::RGBA16F;
		Desc.Mips        = Mips ? 9 : 1; // down to one texel
		const RenderGraphTextureRef Waves = Graph.CreateTexture(Desc, Name);

		const auto Mip = [&](u32 Index)
		{
			return Graph.CreateTextureView(Waves, { .ViewType = TextureType::Texture2DArray, .BaseMip = Index, .MipCount = 1 });
		};
		const auto AddPass = [&](const char* PassName, const WaterWavesShader::Parameters& Params, iVector3 Groups)
		{
			RenderPassDependencies Dependencies(Graph.Allocator);
			Dependencies.Bind<WaterWavesShader>(Params);
			Graph.AddPass(PassName, RenderGraphPassType::Compute, {}, Dependencies, [Params, Groups](RenderGraphContext& Context)
			{
				RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterWaterWaves, Context);
				ComputePipeline* Pipeline = GetComputePipeline<WaterWavesShader>(Context, Params.Shader);
				Context.CommandBuffer->BindComputePipeline(Pipeline);
				Context.BindComputeParameters<WaterWavesShader>(Pipeline, Params);
				Context.CommandBuffer->Dispatch(Groups.X, Groups.Y, Groups.Z);
			});
		};

		WaterWavesShader::Parameters Params;
		Params.Shader          = { 0, Shape ? 1 : 0 };
		Params.Output          = Rows;
		Params.Constants.Value = Constants;
		AddPass("Waves Along X", Params, { 1, (int)WaveSize, Layers });
		Params.Shader.Pass     = 1;
		Params.Source          = Rows;
		Params.Output          = Mip(0);
		Params.Previous        = Previous;
		AddPass("Waves Along Z", Params, { 1, (int)WaveSize, Layers });
		for (u32 Index = 1; Index < Desc.Mips; Index++)
		{
			WaterWavesShader::Parameters MipParams;
			MipParams.Shader = { 2, 0 };
			MipParams.Source = Mip(Index - 1);
			MipParams.Output = Mip(Index);
			const int Groups = Math::Max((int)(WaveSize >> Index) / 8, 1);
			AddPass("Waves Mip", MipParams, { Groups, Groups, Layers });
		}
		return Waves;
	}

	RenderGraphTextureRef SimulateWaterWaves(RenderGraph& Graph)
	{
		RENDER_GRAPH_SCOPED_MARKER(Graph, "Water waves", Geometry);
		return AddWavePasses(Graph, false, "Water Waves");
	}

	// How the waves gather the sun's light on a bed, for any depth (SampleCaustics in Water.hlsli)
	static RenderGraphTextureRef AddCausticPasses(RenderGraph& Graph, RenderGraphTextureRef Waves)
	{
		constexpr int Levels = 21; // CAUSTIC_BANDS * CAUSTIC_LEVELS
		constexpr int Layers = 6;  // two for a band, see SampleCausticLevel
		TextureDesc2 Desc;
		Desc.Type        = TextureType::Texture2DArray;
		Desc.Usage       = TextureUsage::StorageSampled;
		Desc.Width       = Desc.Height = WaveSize;
		Desc.ArrayLayers = Levels;
		Desc.Format      = TextureFormat::R32UInt;
		const RenderGraphTextureRef Counts = Graph.CreateTexture(Desc, "Water Caustic Counts");
		Desc.ArrayLayers = Layers;
		Desc.Format      = TextureFormat::RGBA16F;
		Desc.Mips        = 6; // the widest that SampleCaustics asks for
		const RenderGraphTextureRef Caustics = Graph.CreateTexture(Desc, "Water Caustics");

		const auto Mip = [&](u32 Index)
		{
			return Graph.CreateTextureView(Caustics, { .ViewType = TextureType::Texture2DArray, .BaseMip = Index, .MipCount = 1 });
		};
		const auto AddPass = [&](const char* Name, int Pass, auto&& SetTextures, iVector3 Groups)
		{
			WaterWavesShader::Parameters Params;
			Params.Shader = { Pass, 0 };
			SetTextures(Params);
			RenderPassDependencies Dependencies(Graph.Allocator);
			Dependencies.Bind<WaterWavesShader>(Params);
			Graph.AddPass(Name, RenderGraphPassType::Compute, {}, Dependencies, [Params, Groups](RenderGraphContext& Context)
			{
				RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterWaterCaustics, Context);
				ComputePipeline* Pipeline = GetComputePipeline<WaterWavesShader>(Context, Params.Shader);
				Context.CommandBuffer->BindComputePipeline(Pipeline);
				Context.BindComputeParameters<WaterWavesShader>(Pipeline, Params);
				Context.CommandBuffer->Dispatch(Groups.X, Groups.Y, Groups.Z);
			});
		};
		const int Side = WaveSize / 8;
		AddPass("Caustics Clear", 5, [&](auto& Params) { Params.Output = Counts; }, { Side, Side, Levels });
		AddPass("Caustics Light", 3, [&](auto& Params) { Params.Source = Waves; Params.Output = Counts; }, { Side, Side, Levels });
		AddPass("Caustics", 4, [&](auto& Params) { Params.Source = Counts; Params.Output = Mip(0); }, { Side, Side, Layers });
		for (u32 Index = 1; Index < Desc.Mips; Index++)
		{
			const int Groups = Math::Max(Side >> Index, 1);
			AddPass("Caustics Mip", 2, [&](auto& Params) { Params.Source = Mip(Index - 1); Params.Output = Mip(Index); }, { Groups, Groups, Layers });
		}
		return Caustics;
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Ocean

	static constexpr u32 OceanRings      = 10; // OCEAN_RINGS in Water.hlsli
	static constexpr u32 OceanSlotHeader = 32; // OCEAN_SLOT_HEADER
	static constexpr u32 OceanIndices    = 256;

	ConsoleVariable<int>  CVar_OceanGrid("r.Water.OceanGrid", "Cells along the side of each ring of the ocean's surface, 32 to 192: the finer the more triangles", 32);
	ConsoleVariable<bool> CVar_OceanTraced("r.Water.OceanTraced", "Rays of the game see the ocean's waves too, not its flat mesh. The path tracer always does", false);
	ConsoleVariable<bool> CVar_WaterCaustics("r.Water.Caustics", "The sun's light on the bed, bent by the waves", true);
	ConsoleVariable<bool> CVar_WaterFilm("r.Water.Film", "The thin water that the ocean's waves leave on a beach", true);
	ConsoleVariable<bool> CVar_WaterLightGlints("r.Water.LightGlints", "Point and spot lights glint on water, as the sun does", false);
	ConsoleVariable<bool> CVar_WaterLightFoam("r.Water.LightFoam", "Point and spot lights light the foam on water", true);
	ConsoleVariable<int>  CVar_OceanBuildInterval("r.Water.OceanBuildInterval", "Rebuild the ocean's BLAS after this many frames of updates. 1: every frame, 0: never", 120);

	struct OceanBufferHeader // Water.hlsli
	{
		u32 VertexCount;
		u32 Indices;
		u32 Slots;
		u32 SlotSize;
	};

	static u32 GetOceanGrid()
	{
		return (u32)Math::Clamp(CVar_OceanGrid.GetValue(), 32, 192) & ~3u;
	}

	static u32 GetOceanIndexCount(u32 Grid)
	{
		return (Grid * Grid + (OceanRings - 1) * (Grid * Grid - (Grid / 2 + 1) * (Grid / 2 + 1) + Grid / 2 * 2 + 1)) * 6;
	}

	static OceanBufferHeader GetOceanLayout(u32 Grid)
	{
		const u32 VertexCount = OceanRings * ((Grid + 1) * (Grid + 1) + 2 * (Grid / 2 + 2) + 2 * (Grid / 2 + 1));
		OceanBufferHeader Header;
		Header.VertexCount = VertexCount;
		Header.Indices     = OceanIndices;
		Header.Slots       = (OceanIndices + GetOceanIndexCount(Grid) * sizeof(u32) + 255) & ~255u;
		Header.SlotSize    = (OceanSlotHeader + VertexCount * 32 + 255) & ~255u;
		return Header;
	}

	// The triangles, in the order of WaterOcean.hlsl's vertices
	static std::vector<u32> MakeOceanTriangles(const OceanBufferHeader& Header, u32 Grid)
	{
		std::vector<u32> Result;
		Result.reserve(GetOceanIndexCount(Grid));
		const auto AddCells = [&](u32 First, u32 Stride, u32 Width, u32 Height, bool Turned, auto&& IsHole)
		{
			for (u32 y = 0; y < Height; y++)
			{
				for (u32 x = 0; x < Width; x++)
				{
					if (IsHole(x, y))
						continue;
					const u32 A = First + y * Stride + x, B = A + 1, C = A + Stride, D = C + 1;
					for (u32 Index : { A, Turned ? B : C, Turned ? C : B, B, Turned ? D : C, Turned ? C : D }) // all face up
						Result.push_back(Index);
				}
			}
		};
		const auto Whole = [](u32, u32) { return false; };

		const u32 PerRing = Header.VertexCount / OceanRings;
		for (u32 Ring = 0; Ring < OceanRings; Ring++)
		{
			const u32 First = Ring * PerRing;
			const u32 Hole  = Grid / 4;
			AddCells(First, Grid + 1, Grid, Grid, false, [&](u32 x, u32 y)
			{
				return Ring > 0 && x >= Hole && x <= Hole * 3 && y >= Hole && y <= Hole * 3;
			});
			if (Ring > 0)
			{
				const u32 Strips = First + (Grid + 1) * (Grid + 1);
				AddCells(Strips, Hole * 2 + 2, Hole * 2 + 1, 1, true, Whole); // its vertices run along Z
				AddCells(Strips + (Hole * 2 + 2) * 2, Hole * 2 + 1, Hole * 2, 1, false, Whole);
			}
		}
		COLUMBUS_ASSERT(Result.size() == GetOceanIndexCount(Grid));
		return Result;
	}

	void PrepareOcean(RenderGraph& Graph, const RenderView& View, bool PathTraced)
	{
		GPUScene&   Scene = *Graph.Scene;
		HOceanGrid& Ocean = Scene.Ocean;
		Ocean.Oceans.clear();
		Ocean.Waves        = -1;
		Ocean.CurrentShape = -1;
		Ocean.Traced       = Graph.Device->SupportsRayTracing() && !Ocean.StaysFlat && (PathTraced || CVar_OceanTraced.GetValue());

		const Frustum ViewFrustum(View.CameraCur.GetViewProjection(), Frustum::DepthRange::ZeroToOne);
		std::vector<std::pair<float, HOceanGrid::HOcean>> Found;
		for (int i = 0; i < (int)Scene.Meshes.Size(); i++)
		{
			const GPUSceneMesh& Mesh = Scene.Meshes[i];
			if (!Mesh.Ocean || !Mesh.VisibleInMainView || Mesh.MeshResource == nullptr || Mesh.MeshResource->Geometry == 0 ||
				!Mesh.MeshResource->HasBounds || Scene.GetShadingMode(Mesh) != MaterialShadingMode::Water)
				continue;

			Box Bounds = Mesh.MeshResource->Bounds.CalcTransformedBox(Mesh.Transform);
			const float Level = Bounds.CalcCenter().Y;
			const Vector3 Waves(20, 20, 20);
			if (!Ocean.Traced && !ViewFrustum.Intersects(Box(Bounds.Min - Waves, Bounds.Max + Waves)))
				continue;

			const float X = Math::Max(Math::Max(Bounds.Min.X - View.CameraCur.Pos.X, View.CameraCur.Pos.X - Bounds.Max.X), 0.0f);
			const float Z = Math::Max(Math::Max(Bounds.Min.Z - View.CameraCur.Pos.Z, View.CameraCur.Pos.Z - Bounds.Max.Z), 0.0f);
			Found.push_back({ X * X + Z * Z, { (u32)i, Vector4(Bounds.Min.X, Bounds.Min.Z, Bounds.Max.X, Bounds.Max.Z), Level } });
		}
		if (Found.size() > HOceanGrid::MaxOceans)
		{
			std::sort(Found.begin(), Found.end(), [](const auto& A, const auto& B) { return A.first < B.first; });
			Found.resize(HOceanGrid::MaxOceans);
			std::sort(Found.begin(), Found.end(), [](const auto& A, const auto& B) { return A.second.Mesh < B.second.Mesh; }); // the slots stay
		}
		for (const auto& [Distance, Entry] : Found)
			Ocean.Oceans.push_back(Entry);

		for (int i = 0; i < (int)Scene.Meshes.Size(); i++)
		{
			GPUSceneMesh& Mesh = Scene.Meshes[i];
			if (!Mesh.Ocean && Mesh.OceanSlot == 0)
				continue;
			const auto Entry = std::find_if(Ocean.Oceans.begin(), Ocean.Oceans.end(), [&](const HOceanGrid::HOcean& Other) { return Other.Mesh == (u32)i; });
			const u8 Slot = Entry == Ocean.Oceans.end() ? u8(0) : u8(Entry - Ocean.Oceans.begin() + 1);
			if (Mesh.OceanSlot != Slot)
			{
				Mesh.OceanSlot = Slot;
				Scene.MarkMeshChanged(Scene.Meshes.GetHandleAtDenseIndex(i));
			}
		}
		Ocean.Traced = Ocean.Traced && !Ocean.Oceans.empty();
		if (Ocean.Oceans.empty())
			return;

		const u32 Grid = GetOceanGrid();
		const OceanBufferHeader Header = GetOceanLayout(Grid);
		const u64 Size = Header.Slots + (u64)Header.SlotSize * Ocean.Oceans.size();
		if (Ocean.Vertices == nullptr || Ocean.Grid != Grid || Ocean.Vertices->GetSize() < Size)
		{
			for (HGPUBLAS& BLAS : Ocean.BLAS)
				Graph.Device->BLASes->Remove(BLAS);
			if (Ocean.Vertices)
				Graph.Device->DestroyBufferDeferred(Ocean.Vertices);

			BufferDesc Desc(Size, BufferType::UAV, true);
			Desc.UsedAsIndexBuffer = true;
			Ocean.Vertices = Graph.Device->CreateBuffer(Desc, nullptr);
			Ocean.Grid     = Grid;
			Graph.Device->SetDebugName(Ocean.Vertices, "Ocean Vertices");

			// zeros in the slots: a BLAS is built once before there are vertices
			std::vector<u8> Data(Size, 0);
			const std::vector<u32> Triangles = MakeOceanTriangles(Header, Grid);
			memcpy(Data.data(), &Header, sizeof(Header));
			memcpy(Data.data() + Header.Indices, Triangles.data(), Triangles.size() * sizeof(u32));
			Graph.Device->Uploads.UploadBuffer(Ocean.Vertices, 0, Data.data(), Data.size());
		}

		for (size_t i = 0; Ocean.Traced && i < Ocean.Oceans.size(); i++)
		{
			if (Graph.Device->BLASes->Get(Ocean.BLAS[i]) != nullptr)
				continue;
			HBLASRequest Request;
			Request.Positions          = Ocean.Vertices->GetDeviceAddress() + Header.Slots + (u64)Header.SlotSize * i + OceanSlotHeader;
			Request.FloatPositions     = true;
			Request.VertexCount        = Header.VertexCount;
			Request.ResidentIndices    = Ocean.Vertices->GetDeviceAddress() + Header.Indices;
			Request.ResidentIndexCount = GetOceanIndexCount(Grid);
			Request.AllowRefit         = true;
			Request.Name               = "Ocean";
			Ocean.BLAS[i]              = Graph.Device->BLASes->Add(Request);
			Ocean.FramesSinceBuild[i]  = ~0u >> 1; // that one was of nothing
		}
	}

	struct WaterOceanConstants
	{
		u64     Slot         = 0;
		u32     ObjectId     = 0;
		u32     Grid         = 0;
		Vector4 Bounds;
		float   Level        = 0;
		u32     VertexCount  = 0;
		float   PreviousTime = 0;
		u32     HasPrevious  = 0;
	};

	struct WaterOceanShader
	{
		static constexpr const char* Path = "./PrecompiledShaders/WaterOcean.csd";

		struct Permutation
		{
			int Pass = 0; // how steep the waves are, the vertices
		};

		static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder)
		{
			Builder.Axis("OCEAN_PASS", &Permutation::Pass);
		}

		struct Parameters
		{
			Permutation          Shader; // not bound: which of them
			ShaderGPUScene       Scene;
			ShaderSampledTexture Shape;
			ShaderSampledTexture PreviousShape;
			ShaderStaticSampler  WaveSampler { SamplerDesc::Create<TextureFilter2::Linear, TextureAddressMode::Repeat>() };
			ShaderPushConstants<WaterOceanConstants> Constants { {}, ShaderType::Compute };
		};

		static void Bind(ShaderBinder& Binder, const Parameters& Params)
		{
			Binder.Bind(Params.Scene);
			if (Params.Shader.Pass == 1)
			{
				Binder.Bind(Params.Shape, 2, 0);
				Binder.Bind(Params.PreviousShape, 2, 1);
				Binder.Bind(Params.WaveSampler, 2, 2);
			}
			Binder.Bind(Params.Constants);
		}
	};

	static void AddOceanBarrier(RenderGraphContext& Context, VkAccessFlags From, VkAccessFlags To, VkPipelineStageFlags FromStage, VkPipelineStageFlags ToStage)
	{
		VkMemoryBarrier Barrier{ VK_STRUCTURE_TYPE_MEMORY_BARRIER };
		Barrier.srcAccessMask = From;
		Barrier.dstAccessMask = To;
		vkCmdPipelineBarrier(Context.CommandBuffer->_CmdBuf, FromStage, ToStage, 0, 1, &Barrier, 0, nullptr, 0, nullptr);
	}

	void MoveOcean(RenderGraph& Graph)
	{
		GPUScene&   Scene = *Graph.Scene;
		HOceanGrid& Ocean = Scene.Ocean;
		if (Ocean.Oceans.empty())
			return;

		RENDER_GRAPH_SCOPED_MARKER(Graph, "Ocean", Geometry);
		Ocean.Waves = SimulateWaterWaves(Graph);

		// The last frame's shape, for the motion and the foam it left. Without one, foam starts as if the
		// waves had been there for a while: they are known at any time.
		TextureDesc2 Desc;
		Desc.Type        = TextureType::Texture2DArray;
		Desc.Usage       = TextureUsage::StorageSampled;
		Desc.Width       = Desc.Height = WaveSize;
		Desc.ArrayLayers = WaveShapeBands * 2;
		Desc.Format      = TextureFormat::RGBA16F;
		Desc.Mips        = 9;
		const bool  New         = Graph.CreateHistoryTexture(Ocean.Shape, Desc, "Ocean Shape History");
		const float Elapsed     = Scene.Time - Ocean.ShapeTime;
		const bool  HasPrevious = !New && Ocean.ShapeTime >= 0 && Elapsed >= 0 && Elapsed < 0.5f;

		ShaderSampledTexture Last;
		Last = Ocean.Shape;
		if (!HasPrevious)
		{
			constexpr int   Steps    = 12;
			constexpr float StepTime = 0.75f;
			for (int Step = Steps; Step > 0; Step--)
				Last = AddWavePasses(Graph, true, "Ocean Shape Before", { -Step * StepTime, expf(-StepTime / CrestSeconds), Step < Steps ? 1u : 0u }, Last, false);
			Ocean.CurrentShape = AddWavePasses(Graph, true, "Ocean Shape", { 0, expf(-StepTime / CrestSeconds), 1 }, Last);
		}
		else
		{
			Ocean.CurrentShape = AddWavePasses(Graph, true, "Ocean Shape", { 0, expf(-Elapsed / CrestSeconds), 1 }, Last);
		}

		WaterOceanShader::Parameters Params;
		Params.Shape                        = Ocean.CurrentShape;
		if (HasPrevious)
			Params.PreviousShape = Ocean.Shape;
		else
			Params.PreviousShape = Ocean.CurrentShape; // not read
		Params.Constants.Value.Grid         = Ocean.Grid;
		Params.Constants.Value.VertexCount  = GetOceanLayout(Ocean.Grid).VertexCount;
		Params.Constants.Value.PreviousTime = Ocean.ShapeTime;
		Params.Constants.Value.HasPrevious  = HasPrevious ? 1u : 0u;
		Params.Shader.Pass                  = 1;

		RenderPassDependencies Dependencies(Graph.Allocator);
		Dependencies.Bind<WaterOceanShader>(Params);
		Graph.AddPass("Ocean Vertices", RenderGraphPassType::Compute, {}, Dependencies, [Params, Oceans = Ocean.Oceans](RenderGraphContext& Context)
		{
			RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterOceanVertices, Context);
			const HOceanGrid&       Ocean  = Context.Scene->Ocean;
			const OceanBufferHeader Header = GetOceanLayout(Ocean.Grid);
			for (int Pass = 0; Pass < 2; Pass++)
			{
				WaterOceanShader::Parameters PassParams = Params;
				PassParams.Shader.Pass = Pass;
				ComputePipeline* Pipeline = GetComputePipeline<WaterOceanShader>(Context, PassParams.Shader);
				Context.CommandBuffer->BindComputePipeline(Pipeline);
				for (size_t i = 0; i < Oceans.size(); i++)
				{
					PassParams.Constants.Value.Slot     = Ocean.Vertices->GetDeviceAddress() + Header.Slots + (u64)Header.SlotSize * i;
					PassParams.Constants.Value.ObjectId = Oceans[i].Mesh;
					PassParams.Constants.Value.Bounds   = Oceans[i].Bounds;
					PassParams.Constants.Value.Level    = Oceans[i].Level;
					Context.BindComputeParameters<WaterOceanShader>(Pipeline, PassParams);
					Context.CommandBuffer->Dispatch(Pass == 0 ? 1 : (Header.VertexCount + 63) / 64, 1, 1);
				}
				if (Pass == 0)
					AddOceanBarrier(Context, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
			}
			const VkPipelineStageFlags RayStages = Ocean.Traced ? VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR | VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR : 0;
			AddOceanBarrier(Context, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | RayStages);
		});

		if (Ocean.Traced)
		{
			RenderPassDependencies BuildDependencies(Graph.Allocator);
			Graph.AddPass("Ocean BLAS", RenderGraphPassType::Compute, {}, BuildDependencies, [](RenderGraphContext& Context)
			{
				RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterOceanBLAS, Context);
				HOceanGrid& Ocean    = Context.Scene->Ocean;
				const int   Interval = CVar_OceanBuildInterval.GetValue();
				for (size_t i = 0; i < Ocean.Oceans.size(); i++)
				{
					AccelerationStructure* BLAS = Context.Device->BLASes->Get(Ocean.BLAS[i]);
					if (BLAS == nullptr)
						continue;
					const bool First = Ocean.FramesSinceBuild[i] >= (~0u >> 1);
					const bool Build = First || (Interval > 0 && Ocean.FramesSinceBuild[i] + 1 >= (u32)Interval);
					Ocean.FramesSinceBuild[i] = Build ? 0 : Ocean.FramesSinceBuild[i] + 1;
					Context.CommandBuffer->BuildAccelerationStructure(BLAS, u32(BLAS->GetDesc().IndicesCount / 3), Build ? AccelerationStructureBuildMode::Build : AccelerationStructureBuildMode::Update);
				}
				AddOceanBarrier(Context, VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR, VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR,
					VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR | VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR);
			});
		}

		Graph.ExtractTexture(Ocean.CurrentShape, Ocean.Shape);
		Ocean.ShapeTime = Scene.Time;
	}

	///////////////////////////////////////////////////////////////////////////////////////////////

	struct WaterSurfaceDrawParameters
	{
		u32 ObjectId = 0;
		u32 OceanVertexCount = 0;
		u64 OceanSlot = 0;
		float PreviousTime = 0; // of the last frame, for flowing water
		float Level = 0; // of an ocean, for its film
		u32 Caustics = 0;
		u32 Unused = 0;
	};

	struct WaterSurfaceShader
	{
		static constexpr const char* Path = "./PrecompiledShaders/WaterSurface.csd";

		struct Permutation
		{
			int Pass = 0; // a water mesh, an ocean, its film on the beach
		};

		static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder)
		{
			Builder.Axis("FRONT_PASS", &Permutation::Pass);
		}

		struct PipelinePermutation
		{
			int Pass = 0;
		};

		static GraphicsPipelineDesc BuildPipelineDesc(const PipelinePermutation& Permutation)
		{
			GraphicsPipelineDesc Desc;
			Desc.Name = Permutation.Pass == 1 ? "OceanSurface" : Permutation.Pass == 2 ? "OceanFilm" : "WaterSurface";
			Desc.rasterizerState.Cull = CullMode::No;
			Desc.blendState.RenderTargets = { RenderTargetBlendDesc(), RenderTargetBlendDesc(), RenderTargetBlendDesc(), RenderTargetBlendDesc() };
			Desc.depthStencilState.DepthFunc = Permutation.Pass == 2 ? ComparisonFunc::Always : ComparisonFunc::GEqual;
			Desc.depthStencilState.DepthWriteMask = Permutation.Pass != 2; // that lies on the ground
			return Desc;
		}

		struct PassParameters
		{
			ShaderGPUScene       Scene;
			ShaderSampledTexture Waves;
			ShaderStaticSampler  WaveSampler { SamplerDesc::Create<TextureFilter2::Linear, TextureAddressMode::Repeat>() };
			ShaderSampledTexture Shape; // for oceans
			ShaderStaticSampler  FoamSampler { SamplerDesc::Create<TextureFilter2::Linear, TextureAddressMode::Repeat>() };
			ShaderSampledTexture BubblePattern;
			ShaderSampledTexture BedDepth { TextureBindingFlags::AspectDepth };
			ShaderSampledTexture Caustics;
		};

		struct DrawParameters
		{
			ShaderPushConstants<WaterSurfaceDrawParameters> Object { {}, ShaderType::Vertex | ShaderType::Pixel };
		};

		struct FilmParameters // all of it
		{
			ShaderGPUScene       Scene;
			ShaderSampledTexture BedDepth { TextureBindingFlags::AspectDepth };
			ShaderPushConstants<WaterSurfaceDrawParameters> Object { {}, ShaderType::Pixel };
		};

		static void Bind(ShaderBinder& Binder, const PassParameters& Params)
		{
			Binder.Bind(Params.Scene);
			Binder.Bind(Params.Waves, 2, 4);
			Binder.Bind(Params.WaveSampler, 2, 5);
			if (Params.Shape.Ref != -1)
				Binder.Bind(Params.Shape, 2, 6);
			Binder.Bind(Params.BubblePattern, 2, 7);
			Binder.Bind(Params.BedDepth, 2, 8);
			Binder.Bind(Params.Caustics, 2, 9);
			Binder.Bind(Params.FoamSampler, 2, 10);
		}

		static void Bind(ShaderBinder& Binder, const DrawParameters& Params)
		{
			Binder.Bind(Params.Object);
		}

		static void Bind(ShaderBinder& Binder, const FilmParameters& Params)
		{
			Binder.Bind(Params.Scene);
			Binder.Bind(Params.BedDepth, 2, 8);
			Binder.Bind(Params.Object);
		}
	};

	struct WaterShadingParameters
	{
		u32 Size[2];
		i32 Sun = -1;
		u32 HasGI = 0;
		u32 LightGlints = 0;
		u32 LightFoam   = 0;
	};

	struct WaterShadingShader
	{
		static constexpr const char* Path = "./PrecompiledShaders/WaterShading.csd";

		struct Permutation
		{
			int LocalLights = 0;
		};
		static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder)
		{
			Builder.Axis("LOCAL_LIGHTS", &Permutation::LocalLights);
		}

		struct Parameters
		{
			ShaderGPUScene       Scene;
			ShaderSampledTexture SceneColour;
			ShaderSampledTexture SceneDepth { TextureBindingFlags::AspectDepth };
			ShaderSampledTexture FrontDepth { TextureBindingFlags::AspectDepth };
			ShaderSampledTexture FrontNormal;
			ShaderSampledTexture FrontRoughness;
			ShaderSampledTexture FrontWater;
			ShaderSampledTexture Reflections;
			ShaderSampledTexture ReflectedRays;
			ShaderSampledTexture SunMask;
			ShaderSampledTexture SceneGI;
			ShaderSampledTexture SceneNormal;
			ShaderSampledTexture LevelGI;
			ShaderStaticSampler  LinearSampler { SamplerDesc::Create<TextureFilter2::Linear, TextureAddressMode::ClampToEdge>() };
			ShaderStaticSampler  TexelSampler { SamplerDesc::Create<TextureFilter2::Nearest, TextureAddressMode::ClampToEdge>() };
			ShaderStorageTexture Output;

			ReflectionCaptures::ShaderResources ReflectionCaptures;

			ShaderReadBuffer                  ShadowViews;
			ShaderStaticSampler               ShadowSampler;
			ShaderArray<ShaderSampledTexture> ShadowAtlases;

			// only with local lights
			ShaderReadBuffer                      LightTiles;
			ShaderArray<ShaderReadStorageTexture> ShadowMasks;

			ShaderPushConstants<WaterShadingParameters> Constants { {}, ShaderType::Compute };
		};

		static void Bind(ShaderBinder& Binder, const Parameters& Params)
		{
			Binder.Bind(Params.Scene);
			Binder.Bind(Params.SceneColour, 2, 0);
			Binder.Bind(Params.SceneDepth, 2, 1);
			Binder.Bind(Params.FrontDepth, 2, 2);
			Binder.Bind(Params.FrontNormal, 2, 3);
			Binder.Bind(Params.FrontRoughness, 2, 4);
			Binder.Bind(Params.FrontWater, 2, 5);
			Binder.Bind(Params.Reflections, 2, 6);
			Binder.Bind(Params.ReflectedRays, 2, 7);
			Binder.Bind(Params.SunMask, 2, 8);
			Binder.Bind(Params.LinearSampler, 2, 9);
			Binder.Bind(Params.Output, 2, 10);
			Binder.Bind(Params.SceneGI, 2, 11);
			Binder.Bind(Params.SceneNormal, 2, 12);
			Binder.Bind(Params.TexelSampler, 2, 13);
			Binder.Bind(Params.LevelGI, 2, 15);
			ReflectionCaptures::BindReflectionCaptureResources(Binder, Params.ReflectionCaptures, 3);
			Binder.Bind(Params.ShadowViews, 4, 0);
			Binder.Bind(Params.ShadowSampler, 4, 1);
			Binder.Bind(Params.ShadowAtlases, 4, 2);
			if (Params.LightTiles.Ref != -1)
			{
				Binder.Bind(Params.LightTiles, 2, 14);
				Binder.Bind(Params.ShadowMasks, 5, 0);
			}
			Binder.Bind(Params.Constants);
		}
	};

	// Where on screen point and spot lights may reach water that is in Waters: least and greatest pixel, 0 for nowhere
	static iVector4 FindLampPixels(const GPUScene& Scene, const RenderView& View, const std::vector<Box>& Waters)
	{
		if (!CVar_WaterLightGlints.GetValue() && !CVar_WaterLightFoam.GetValue())
			return iVector4(0, 0, 0, 0);

		const Matrix  ViewProjection = View.CameraCur.GetViewProjection();
		const Frustum ViewFrustum(ViewProjection, Frustum::DepthRange::ZeroToOne);
		Vector2 Least(1, 1), Greatest(0, 0); // of the screen, from its top left
		for (int i = 0; i < (int)Scene.Lights.Size(); i++)
		{
			const GPULight& Light = Scene.Lights.Data()[i];
			if ((Light.Type != LightType::Point && Light.Type != LightType::Spot) || Light.Range <= 0 || Light.Color.X + Light.Color.Y + Light.Color.Z <= 0)
				continue;

			for (const Box& Water : Waters)
			{
				// The water in the box around what it lights
				const Vector3 Position = Light.Position.XYZ();
				Box Lit;
				Lit.Min = Vector3(Math::Max(Water.Min.X, Position.X - Light.Range), Math::Max(Water.Min.Y, Position.Y - Light.Range), Math::Max(Water.Min.Z, Position.Z - Light.Range));
				Lit.Max = Vector3(Math::Min(Water.Max.X, Position.X + Light.Range), Math::Min(Water.Max.Y, Position.Y + Light.Range), Math::Min(Water.Max.Z, Position.Z + Light.Range));
				if (Lit.Min.X > Lit.Max.X || Lit.Min.Y > Lit.Max.Y || Lit.Min.Z > Lit.Max.Z || !ViewFrustum.Intersects(Lit))
					continue;

				for (int Corner = 0; Corner < 8; Corner++)
				{
					const Vector4 Clip = ViewProjection * Vector4((Corner & 1) ? Lit.Max.X : Lit.Min.X, (Corner & 2) ? Lit.Max.Y : Lit.Min.Y, (Corner & 4) ? Lit.Max.Z : Lit.Min.Z, 1);
					if (Clip.W < 0.01f) // it reaches behind the camera
						return iVector4(0, 0, View.RenderSize.X, View.RenderSize.Y);
					const Vector2 At(0.5f + 0.5f * Clip.X / Clip.W, 0.5f - 0.5f * Clip.Y / Clip.W);
					Least    = Vector2(Math::Min(Least.X, At.X), Math::Min(Least.Y, At.Y));
					Greatest = Vector2(Math::Max(Greatest.X, At.X), Math::Max(Greatest.Y, At.Y));
				}
			}
		}
		if (Least.X >= Greatest.X || Least.Y >= Greatest.Y)
			return iVector4(0, 0, 0, 0);

		// a pixel more for the jitter
		const auto ToPixel = [](float At, int Size, int More) { return (int)Math::Clamp(At * Size + More, 0.0f, (float)Size); };
		return iVector4(ToPixel(Least.X, View.RenderSize.X, -1), ToPixel(Least.Y, View.RenderSize.Y, -1), ToPixel(Greatest.X, View.RenderSize.X, 2), ToPixel(Greatest.Y, View.RenderSize.Y, 2));
	}

	// The water in view and what is needed to draw it
	void PrepareFrontSurface(RenderGraph& Graph, const RenderView& View, SceneTextures& Textures)
	{
		HFrontSurface& Front = Textures.Front;
		Front = HFrontSurface{
			.Depth     = Textures.GBufferDS,
			.Normal    = Textures.GBufferNormal,
			.Roughness = Textures.GBufferRoughness,
			.Velocity  = Textures.Velocity,
		};

		// Whole meshes: there are few of them
		std::vector<Box> Waters; // where their surfaces may be
		const Vector3 Everywhere(1e9f, 1e9f, 1e9f);
		const Frustum ViewFrustum(View.CameraCur.GetViewProjection(), Frustum::DepthRange::ZeroToOne);
		for (int i = 0; i < Graph.Scene->Meshes.Size(); i++)
		{
			const GPUSceneMesh& Mesh = Graph.Scene->Meshes.Data()[i];
			if (Mesh.OceanSlot == 0 && Mesh.VisibleInMainView && Mesh.MeshResource != nullptr && Mesh.MeshResource->Geometry != 0 &&
				Graph.Scene->GetShadingMode(Mesh) == MaterialShadingMode::Water &&
				(!Mesh.MeshResource->HasBounds || ViewFrustum.Intersects(Mesh.MeshResource->Bounds.CalcTransformedBox(Mesh.Transform))))
			{
				Front.Meshes.push_back((u32)i);
				const Vector3 Waves(2, 2, 2); // more than those of a river move it
				const Box     Bounds = Mesh.MeshResource->HasBounds ? Mesh.MeshResource->Bounds.CalcTransformedBox(Mesh.Transform) : Box(Everywhere * -1.0f, Everywhere);
				Waters.push_back(Box(Bounds.Min - Waves, Bounds.Max + Waves));
			}
		}
		for (const HOceanGrid::HOcean& Entry : Graph.Scene->Ocean.Oceans)
		{
			const Vector3 Waves(20, 20, 20); // as PrepareOcean
			Waters.push_back(Box(Vector3(Entry.Bounds.X, Entry.Level, Entry.Bounds.Y) - Waves, Vector3(Entry.Bounds.Z, Entry.Level, Entry.Bounds.W) + Waves));
		}
		if (Waters.empty())
			return;

		const auto MakeTarget = [&](RenderGraphTextureRef Like, TextureFormat Format, TextureUsage Usage, const char* Name)
		{
			TextureDesc2 Desc = Graph.GetTextureDesc(Like);
			Desc.Usage  = Usage;
			Desc.Format = Format;
			return Graph.CreateTexture(Desc, Name);
		};
		const TextureUsage Drawn  = TextureUsage::RenderTargetColor | TextureUsage::Sampled;
		const TextureUsage Filled = Drawn | TextureUsage::Storage; // by the thin GBuffer
		Front.Depth      = Graph.CreateTexture(Graph.GetTextureDesc(Textures.GBufferDS), "Front Depth");
		Front.Normal     = MakeTarget(Textures.GBufferNormal, TextureFormat::RG16F, Filled, "Front Normal");
		Front.Roughness  = MakeTarget(Textures.GBufferNormal, TextureFormat::R8, Filled, "Front Roughness");
		Front.Velocity   = MakeTarget(Textures.GBufferNormal, TextureFormat::RGBA16F, Filled, "Front Velocity");
		Front.Water      = MakeTarget(Textures.GBufferNormal, TextureFormat::R32UInt, Drawn, "Front Water");
		Front.LampPixels = FindLampPixels(*Graph.Scene, View, Waters);
	}

	void RenderFrontSurface(RenderGraph& Graph, const RenderView& View, SceneTextures& Textures)
	{
		const HFrontSurface& Front = Textures.Front;
		HOceanGrid& Ocean = Graph.Scene->Ocean;
		const float Elapsed      = Graph.Scene->Time - Ocean.DrawnTime;
		const float PreviousTime = Ocean.DrawnTime >= 0 && Elapsed >= 0 && Elapsed < 0.5f ? Ocean.DrawnTime : Graph.Scene->Time;
		Ocean.DrawnTime = Graph.Scene->Time;
		if (!Front.HasWater())
			return;

		WaterSurfaceShader::PassParameters WaterParams;
		WaterParams.Waves                       = Ocean.Waves != -1 ? Ocean.Waves : SimulateWaterWaves(Graph);
		WaterParams.WaveSampler.Desc.Anisotropy = 4; // WATER_ANISOTROPY in Water.hlsli: every sample of a wave costs that much at low angles
		WaterParams.FoamSampler.Desc.Anisotropy = 2;
		WaterParams.BubblePattern               = Graph.Scene->FoamPattern;
		WaterParams.BedDepth                    = Textures.GBufferDS;
		const u32 Caustics = CVar_WaterCaustics.GetValue() ? 1 : 0;
		WaterParams.Caustics                    = Caustics != 0 ? AddCausticPasses(Graph, WaterParams.Waves.Ref) : WaterParams.Waves.Ref; // not read without
		WaterSurfaceShader::PassParameters OceanParams = WaterParams;
		OceanParams.Shape = Ocean.CurrentShape;

		RENDER_GRAPH_SCOPED_MARKER(Graph, "Water surface", Geometry);

		RenderPassDependencies CopyDependencies(Graph.Allocator);
		CopyDependencies.Read(Textures.GBufferDS, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, { .Aspect = TextureBindingFlags::AspectDepth });
		CopyDependencies.Write(Front.Depth, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, { .Aspect = TextureBindingFlags::AspectDepth });
		Graph.AddPass("Front Depth", RenderGraphPassType::Compute, {}, CopyDependencies, [From = Textures.GBufferDS, To = Front.Depth, Size = View.RenderSize](RenderGraphContext& Context)
		{
			RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterFrontDepth, Context);
			Context.CommandBuffer->CopyImage(Context.GetRenderGraphTexture(From).get(), Context.GetRenderGraphTexture(To).get(), {}, {}, iVector3(Size, 1));
		});

		RenderPassParameters Parameters;
		Parameters.ColorAttachments[0]    = RenderPassAttachment{ AttachmentLoadOp::Load, Front.Normal };
		Parameters.ColorAttachments[1]    = RenderPassAttachment{ AttachmentLoadOp::Load, Front.Roughness };
		Parameters.ColorAttachments[2]    = RenderPassAttachment{ AttachmentLoadOp::Load, Front.Velocity };
		Parameters.ColorAttachments[3]    = RenderPassAttachment{ AttachmentLoadOp::Clear, Front.Water };
		Parameters.DepthStencilAttachment = RenderPassAttachment{ AttachmentLoadOp::Load, Front.Depth };
		Parameters.ViewportSize           = View.RenderSize;

		RenderPassDependencies Dependencies(Graph.Allocator);
		Dependencies.Bind<WaterSurfaceShader>(WaterParams);
		Dependencies.Bind<WaterSurfaceShader>(OceanParams);

		Graph.AddPass("Front Surface", RenderGraphPassType::Raster, Parameters, Dependencies, [WaterParams, OceanParams, PreviousTime, Caustics, Film = CVar_WaterFilm.GetValue(), Meshes = Front.Meshes](RenderGraphContext& Context)
		{
			RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterFrontSurface, Context);

			GraphicsPipeline* Pipeline = GetGraphicsPipeline<WaterSurfaceShader>(Context, { 0 }, { 0 });
			Context.CommandBuffer->BindGraphicsPipeline(Pipeline);
			Context.BindGraphicsParameters<WaterSurfaceShader>(Pipeline, WaterParams);
			for (u32 ObjectId : Meshes)
			{
				WaterSurfaceShader::DrawParameters DrawParams;
				DrawParams.Object.Value.ObjectId     = ObjectId;
				DrawParams.Object.Value.PreviousTime = PreviousTime;
				DrawParams.Object.Value.Caustics     = Caustics;
				Context.BindGraphicsParameters<WaterSurfaceShader>(Pipeline, DrawParams);
				Context.Device->Resources->DrawMesh(Context.CommandBuffer, *Context.Scene->Meshes.Data()[ObjectId].MeshResource);
			}

			const HOceanGrid& Ocean = Context.Scene->Ocean;
			if (!Ocean.Oceans.empty())
			{
				const OceanBufferHeader Header = GetOceanLayout(Ocean.Grid);
				for (size_t i = 0; Film && i < Ocean.Oceans.size(); i++)
				{
					if (Context.Scene->Waters[Context.Scene->Meshes.Data()[Ocean.Oceans[i].Mesh].Water].Map == 0)
						continue; // nothing knows its beaches
					GraphicsPipeline* FilmPipeline = GetGraphicsPipeline<WaterSurfaceShader>(Context, { 2 }, { 2 });
					Context.CommandBuffer->BindGraphicsPipeline(FilmPipeline);
					WaterSurfaceShader::FilmParameters DrawParams;
					DrawParams.BedDepth               = WaterParams.BedDepth;
					DrawParams.Object.Value.ObjectId  = Ocean.Oceans[i].Mesh;
					DrawParams.Object.Value.OceanSlot = Ocean.Vertices->GetDeviceAddress() + Header.Slots + (u64)Header.SlotSize * i;
					DrawParams.Object.Value.Level     = Ocean.Oceans[i].Level;
					Context.BindGraphicsParameters<WaterSurfaceShader>(FilmPipeline, DrawParams);
					Context.CommandBuffer->Draw(3, 1, 0, 0);
				}
				GraphicsPipeline* OceanPipeline = GetGraphicsPipeline<WaterSurfaceShader>(Context, { 1 }, { 1 });
				Context.CommandBuffer->BindGraphicsPipeline(OceanPipeline);
				Context.BindGraphicsParameters<WaterSurfaceShader>(OceanPipeline, OceanParams);
				Context.CommandBuffer->BindIndexBuffer(Ocean.Vertices, Header.Indices);
				for (size_t i = 0; i < Ocean.Oceans.size(); i++)
				{
					WaterSurfaceShader::DrawParameters DrawParams;
					DrawParams.Object.Value.ObjectId         = Ocean.Oceans[i].Mesh;
					DrawParams.Object.Value.OceanVertexCount = Header.VertexCount;
					DrawParams.Object.Value.Caustics         = Caustics;
					DrawParams.Object.Value.OceanSlot        = Ocean.Vertices->GetDeviceAddress() + Header.Slots + (u64)Header.SlotSize * i;
					Context.BindGraphicsParameters<WaterSurfaceShader>(OceanPipeline, DrawParams);
					Context.CommandBuffer->DrawIndexed(GetOceanIndexCount(Ocean.Grid), 1, 0, 0, 0);
				}
			}
		});
	}

	void RenderWater(RenderGraph& Graph, const RenderView& View, SceneTextures& Textures, DeferredRenderContext& DeferredContext)
	{
		if (!Textures.Front.HasWater())
			return;

		RENDER_GRAPH_SCOPED_MARKER(Graph, "Water shading", Shading);

		TextureDesc2 Desc = Graph.GetTextureDesc(Textures.FinalBeforeTonemap);
		Desc.Usage = TextureUsage::StorageSampled | TextureUsage::RenderTargetColor;
		const RenderGraphTextureRef Output = Graph.CreateTexture(Desc, "Scene With Water");

		struct HPassData
		{
			HPassData(RenderGraphAllocator& Allocator) : ShadowAtlases(Allocator), ShadowMasks(Allocator) {}

			WaterShadingShader::Parameters Params;
			ReflectionCaptures::Prepared   ReflectionCaptures;
			RenderGraphDynamicArray<ShaderSampledTexture>     ShadowAtlases;
			RenderGraphDynamicArray<ShaderReadStorageTexture> ShadowMasks;
		};

		HPassData PassData(Graph.Allocator);
		PassData.ReflectionCaptures = DeferredContext.BakedLighting.ReflectionCaptures;

		WaterShadingShader::Parameters& Params = PassData.Params;
		Params.SceneColour    = Textures.FinalBeforeTonemap;
		Params.SceneDepth     = Textures.GBufferDS;
		Params.FrontDepth     = Textures.Front.Depth;
		Params.FrontNormal    = Textures.Front.Normal;
		Params.FrontRoughness = Textures.Front.Roughness;
		Params.FrontWater     = Textures.Front.Water;
		Params.Reflections    = Textures.RTReflections;
		Params.SceneGI        = Textures.RTGI;
		Params.SceneNormal    = Textures.GBufferNormal;
		Params.Constants.Value.HasGI = View.DeferredSettings.GlobalIlluminationMode != EDeferredGlobalIlluminationMode::RTGI ? 0 : Textures.WaterGI != -1 ? 2 : 1;
		if (Textures.WaterGI != -1)
			Params.LevelGI = Textures.WaterGI;
		else
			Params.LevelGI = Graph.Device->DefaultTextures.Black; // not read
		if (Textures.RTReflectionRays != -1)
			Params.ReflectedRays = Textures.RTReflectionRays;
		else
			Params.ReflectedRays = Graph.Device->DefaultTextures.Black; // 0: nothing in the way
		Params.SunMask = Graph.Device->DefaultTextures.White;
		Params.Output  = Output;
		Params.Constants.Value.Size[0] = (u32)View.RenderSize.X;
		Params.Constants.Value.Size[1] = (u32)View.RenderSize.Y;
		ReflectionCaptures::SetShaderResources(Params.ReflectionCaptures, PassData.ReflectionCaptures, Graph.Scene->BRDF_LUT);

		// The sun: the brightest directional light
		float Brightest = 0;
		for (int i = 0; i < Graph.Scene->Lights.Size(); i++)
		{
			const GPULight& Light = Graph.Scene->Lights.Data()[i];
			const float Brightness = Light.Color.X + Light.Color.Y + Light.Color.Z;
			if (Light.Type != LightType::Directional || Brightness <= Brightest)
				continue;

			Brightest = Brightness;
			Params.Constants.Value.Sun = i;
			const u32 Mask = i < (int)DeferredContext.Shadows.Frame.Lights.size() ? DeferredContext.Shadows.Frame.Lights[i].RTShadowMaskIndex : ~0u;
			if (Mask < DeferredContext.LightRenderInfos.size())
				Params.SunMask = DeferredContext.LightRenderInfos[Mask].RTShadow;
			else
				Params.SunMask = Graph.Device->DefaultTextures.White;
		}

		Params.ShadowViews                      = DeferredContext.Shadows.Frame.ViewBuffer;
		Params.ShadowSampler.Desc               = SamplerDesc::Create<TextureFilter2::Linear, TextureAddressMode::ClampToEdge>();
		Params.ShadowSampler.Desc.CompareEnable = true;
		Params.ShadowSampler.Desc.CompareOp     = ComparisonFunc::GEqual;
		for (const auto Atlas : DeferredContext.Shadows.Frame.Atlases)
		{
			ShaderSampledTexture Texture{ TextureBindingFlags::AspectDepth };
			Texture = Atlas;
			PassData.ShadowAtlases.push_back(Texture);
		}
		if (PassData.ShadowAtlases.empty()) // the set wants one
		{
			ShaderSampledTexture Texture{ TextureBindingFlags::AspectDepth };
			Texture = Textures.GBufferDS;
			PassData.ShadowAtlases.push_back(Texture);
		}
		Params.ShadowAtlases.Set(PassData.ShadowAtlases.data(), (u32)PassData.ShadowAtlases.size());

		const bool LocalLights = Textures.Front.HasLamps() && DeferredContext.LightTiles != -1;
		if (LocalLights)
		{
			Params.LightTiles                  = DeferredContext.LightTiles;
			Params.Constants.Value.LightGlints = CVar_WaterLightGlints.GetValue() ? 1 : 0;
			Params.Constants.Value.LightFoam   = CVar_WaterLightFoam.GetValue() ? 1 : 0;
			for (size_t i = 0; i < std::min<size_t>(DeferredContext.LightRenderInfos.size(), RTShadowMaskDescriptorCount); i++)
			{
				ShaderReadStorageTexture Mask;
				Mask = DeferredContext.LightRenderInfos[i].RTShadow;
				PassData.ShadowMasks.push_back(Mask);
			}
			if (PassData.ShadowMasks.empty()) // the set wants one
			{
				TextureDesc2 MaskDesc{ .Usage = TextureUsage::Storage, .Width = 1, .Height = 1, .Format = TextureFormat::R8 };
				const RenderGraphTextureRef NoMask = Graph.CreateTexture(MaskDesc, "NoWaterShadowMask");
				ShaderMemsetTexture(Graph, NoMask, Vector4(1));
				ShaderReadStorageTexture Mask;
				Mask = NoMask;
				PassData.ShadowMasks.push_back(Mask);
			}
			Params.ShadowMasks.Set(PassData.ShadowMasks.data(), (u32)PassData.ShadowMasks.size());
		}

		RenderPassDependencies Dependencies(Graph.Allocator);
		Dependencies.Bind<WaterShadingShader>(Params);

		Graph.AddPass("Water Shading", RenderGraphPassType::Compute, {}, Dependencies, [View, LocalLights, PassData = std::move(PassData)](RenderGraphContext& Context) mutable
		{
			RENDER_GRAPH_PROFILE_GPU_SCOPED(GpuCounterWater, Context);
			ReflectionCaptures::SetShaderResources(PassData.Params.ReflectionCaptures, PassData.ReflectionCaptures, Context.Scene->BRDF_LUT);
			PassData.Params.ShadowAtlases.Set(PassData.ShadowAtlases.data(), (u32)PassData.ShadowAtlases.size());

			if (LocalLights)
				PassData.Params.ShadowMasks.Set(PassData.ShadowMasks.data(), (u32)PassData.ShadowMasks.size());

			ComputePipeline* Pipeline = GetComputePipeline<WaterShadingShader>(Context, { LocalLights ? 1 : 0 });
			Context.CommandBuffer->BindComputePipeline(Pipeline);
			Context.BindComputeParameters<WaterShadingShader>(Pipeline, PassData.Params);
			Context.DispatchComputePixels(Pipeline, { 8, 8, 1 }, { View.RenderSize, 1 });
		});

		Textures.FinalBeforeTonemap = Output;
	}

}
