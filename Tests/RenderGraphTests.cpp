#include "TestFramework.h"

#include "Core/Core.h"
#include "Graphics/BLASSystem.h"
#include "Graphics/RenderGraph.h"
#include "Graphics/Vulkan/InstanceVulkan.h"
#include "Graphics/Vulkan/TextureVulkan.h"
#include "Graphics/Vulkan/BufferVulkan.h"
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>

using namespace Columbus;

static void TestRanges()
{
	TextureDesc2 Texture;
	Texture.Type        = TextureType::Texture2DArray;
	Texture.Format      = TextureFormat::RGBA32F;
	Texture.Width       = 31;
	Texture.Height      = 19;
	Texture.Mips        = 4;
	Texture.ArrayLayers = 3;

	TextureViewDesc View { .BaseMip = 1, .MipCount = 1, .BaseLayer = 2, .LayerCount = 1 };
	REQUIRE_MSG(TextureUtils::ResolveTextureViewDesc(Texture, View), "single mip/layer view");
	const auto Desc = TextureUtils::TextureViewTextureDesc(Texture, View);
	REQUIRE_MSG(Desc.Width == 15 && Desc.Height == 9 && Desc.Mips == 1 && Desc.ArrayLayers == 1, "odd mip dimensions");

	View = { .ViewType = TextureType::Texture2DArray, .BaseMip = 1, .BaseLayer = 1 };
	REQUIRE_MSG(TextureUtils::ResolveTextureViewDesc(Texture, View) && View.MipCount == 3 && View.LayerCount == 2, "remaining range resolution");
	View = { .BaseMip = 4 };
	REQUIRE_MSG(!TextureUtils::ResolveTextureViewDesc(Texture, View), "invalid mip rejected");
	View = { .MipCount = 5, .LayerCount = 1 };
	REQUIRE_MSG(!TextureUtils::ResolveTextureViewDesc(Texture, View), "oversized mip range rejected");
	View = { .BaseLayer = 3 };
	REQUIRE_MSG(!TextureUtils::ResolveTextureViewDesc(Texture, View), "invalid layer rejected");
	View = { .LayerCount = 2 };
	REQUIRE_MSG(!TextureUtils::ResolveTextureViewDesc(Texture, View), "2D view cannot expose multiple array layers");
	View = { .LayerCount = 1, .Aspect = TextureBindingFlags::AspectDepth };
	REQUIRE_MSG(!TextureUtils::ResolveTextureViewDesc(Texture, View), "invalid aspect rejected");

	ShaderSampledTexture Sampled;
	Sampled = RenderGraphTextureViewRef { 7 };
	Sampled = 2;
	REQUIRE_MSG(Sampled.View.Index == -1 && Sampled.Ref == 2, "texture assignment clears previous view");
	Sampled = RenderGraphTextureViewRef { 7 };
	REQUIRE_MSG(Sampled.Ref == -1 && Sampled.View.Index == 7, "view assignment clears previous texture");
}

static void TestNativeViews(const SPtr<DeviceVulkan>& Device)
{
	TextureDesc2 Desc;
	Desc.Type   = TextureType::TextureCube;
	Desc.Usage  = TextureUsage::StorageSampled;
	Desc.Width  = 16;
	Desc.Height = 16;
	Desc.Mips   = 3;
	Desc.Format = TextureFormat::RGBA16F;

	Texture2* Texture = Device->CreateTexture(Desc);
	VmaTotalStatistics Before{};
	vmaCalculateStatistics(Device->_Allocator, &Before);

	TextureView* Sampled = Device->GetDefaultTextureView(Texture);
	TextureView* Storage = Device->GetOrCreateTextureView(Texture, { .ViewType = TextureType::Texture2DArray, .BaseMip = 1, .MipCount = 1 });
	REQUIRE_MSG(Sampled->GetTexture() == Texture && Storage->GetTexture() == Texture, "views preserve parent image identity");
	REQUIRE_MSG(Sampled->GetDesc().MipCount == 3 && Storage->GetTextureDesc().Width == 8 && Storage->GetDesc().LayerCount == 6, "cube sampled/storage views retain their own ranges");
	REQUIRE_MSG(Device->GetDefaultTextureView(Texture) == Sampled && Device->GetOrCreateTextureView(Texture, Storage->GetDesc()) == Storage, "normalized native views share the image cache");

	Sampler* Linear  = Device->GetStaticSampler<TextureFilter2::Linear, TextureAddressMode::Repeat>();
	Sampler* Nearest = Device->GetStaticSampler<TextureFilter2::Nearest, TextureAddressMode::ClampToEdge>();
	REQUIRE_MSG(Linear != Nearest && Device->GetStaticSampler(Linear->GetDesc()) == Linear, "sampler state is independent of the texture and view");

	const auto CheckAssignment = [&](auto Resource)
	{
		Resource = Storage;
		REQUIRE_MSG(Resource.ExternalView == Storage && Resource.External == nullptr && Resource.Ref == -1 && Resource.View.Index == -1, "external view binding is unambiguous");
		Resource = Texture;
		REQUIRE_MSG(Resource.ExternalView == nullptr && Resource.External == Texture, "image assignment clears the external view");
		Resource = Storage;
		Resource = RenderGraphTextureViewRef { 3 };
		REQUIRE_MSG(Resource.ExternalView == nullptr && Resource.External == nullptr && Resource.View.Index == 3, "graph view assignment clears external bindings");
	};
	CheckAssignment(ShaderSampledTexture{});
	CheckAssignment(ShaderStorageTexture{});
	CheckAssignment(ShaderReadStorageTexture{});

	VmaTotalStatistics After{};
	vmaCalculateStatistics(Device->_Allocator, &After);
	REQUIRE_MSG(Before.total.statistics.allocationCount == After.total.statistics.allocationCount && Before.total.statistics.allocationBytes == After.total.statistics.allocationBytes, "views and samplers allocate no additional image memory");
	Device->DestroyTexture(Texture);
	delete Texture;
}

static void TestGraph(const SPtr<DeviceVulkan>& Device)
{
	RenderGraph Graph(Device, nullptr);
	std::array<TextureView*, 4> PreviousViews {};

	for (int Frame = 0; Frame < 9; ++Frame)
	{
		Device->BeginFrame();
		Graph.Clear();

		TextureDesc2 Desc;
		Desc.Type        = TextureType::Texture2DArray;
		Desc.Format      = TextureFormat::RGBA32F;
		Desc.Usage       = TextureUsage::StorageSampled | TextureUsage::RenderTargetColor;
		Desc.Width       = Frame < 3 ? 32 : 40;
		Desc.Height      = Frame < 3 ? 24 : 32;
		Desc.Mips        = 2;
		Desc.ArrayLayers = 2;
		const auto Texture = Graph.CreateTexture(Desc, "Subresource test image");

		std::array<RenderGraphTextureViewRef, 4> Views;
		for (u32 i = 0; i < Views.size(); ++i)
		{
			Views[i] = Graph.CreateTextureView(Texture, { .BaseMip = i / 2, .MipCount = 1, .BaseLayer = i % 2, .LayerCount = 1 });
			REQUIRE_MSG(Views[i] == Graph.CreateTextureView(Texture, Graph.GetTextureView(Views[i]).Desc), "logical view reuse");
		}

		const auto Clear = [&](const char* Name, RenderGraphTextureViewRef View, Vector4 Colour)
		{
			RenderPassDependencies Dependencies(Graph.Allocator);
			Dependencies.Write(View, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);

			Graph.AddPass(Name, RenderGraphPassType::Compute, {}, Dependencies, [View, Colour](RenderGraphContext& Context)
			{
				auto Selected = Context.GetRenderGraphTextureView(View);
				Context.CommandBuffer->MemsetTexture(Selected->GetTexture(), Colour, Selected->GetDesc());
			});
		};
		Clear("Mip0 Layer0", Views[0], { 1, 0, 0, 1 });
		Clear("Mip0 Layer1", Views[1], { 0, 1, 0, 1 });

		RenderPassParameters Raster;
		Raster.ColorAttachments[0] = RenderPassAttachment { .LoadOp = AttachmentLoadOp::Clear, .ClearValue = { { 0, 0, 1, 1 }, 0, 0 }, .View = Views[2] };
		Graph.AddPass("Mip1 Layer0 attachment", RenderGraphPassType::Raster, Raster, RenderPassDependencies(Graph.Allocator), [](RenderGraphContext&) {});

		RenderPassDependencies Copy(Graph.Allocator);
		Copy.Read(Views[0], VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
		Copy.Write(Views[3], VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);

		const auto CopySize = Graph.GetTextureSize2D(Views[3]);

		Graph.AddPass("Mip0 to Mip1 Layer1", RenderGraphPassType::Compute, {}, Copy, [Views, CopySize](RenderGraphContext& Context)
		{
			auto Source = Context.GetRenderGraphTextureView(Views[0]);
			auto Output = Context.GetRenderGraphTextureView(Views[3]);
			Context.CommandBuffer->CopyImage(Source->GetTexture(), Output->GetTexture(), {}, {}, { CopySize, 1 }, Source->GetDesc(), Output->GetDesc());
		});

		RenderPassDependencies Whole(Graph.Allocator);
		Whole.Read(Texture, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
		Graph.AddPass("Read all mips and layers", RenderGraphPassType::Compute, {}, Whole, [Texture](RenderGraphContext& Context) { Context.GetRenderGraphTexture(Texture); });
		Clear("Overwrite after readers", Views[0], { 1, 1, 0, 1 });

		std::array<SPtr<Buffer>, 4> Readbacks;
		for (u32 i = 0; i < Views.size(); ++i)
		{
			const auto Size = Graph.GetTextureSize2D(Views[i]);
			BufferDesc Buffer;
			Buffer.Size        = u64(Size.X) * Size.Y * 16;
			Buffer.HostVisible = true;
			Buffer.CpuAccess   = BufferCpuAccess::Read;
			Readbacks[i] = SPtr<Columbus::Buffer>(Device->CreateBuffer(Buffer, nullptr), [Device](Columbus::Buffer* Value) { Device->DestroyBuffer(Value); delete Value; });
			const auto Staging = Graph.RegisterExternalBuffer(Readbacks[i].get(), "Subresource readback");
			RenderPassDependencies Read(Graph.Allocator);
			Read.Read(Views[i], VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
			Read.WriteBuffer(Staging, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);

			Graph.AddPass("Readback selected subresource", RenderGraphPassType::Compute, {}, Read, [&, i, Size](RenderGraphContext& Context)
			{
				auto View = Context.GetRenderGraphTextureView(Views[i]);
				if (Frame > 0 && Frame != 3)
				{
					REQUIRE_MSG(PreviousViews[i] == View.get(), "cached native view survives pool reuse");
				}
				PreviousViews[i] = View.get();
				Context.CommandBuffer->CopyImageToBuffer(View->GetTexture(), Readbacks[i].get(), {}, { Size, 1 }, 0, 0, View->GetDesc());
			});
		}

		RenderGraphExecuteParameters Parameters;
		Parameters.DefaultViewportSize = { 32, 24 };
		auto Execution = Graph.Execute(Parameters);
		auto Completion = Device->CreateCommandBufferShared();
		Completion->Begin();
		Completion->End();
		auto Fence = Device->CreateFence(false);
		Device->Submit(Completion.get(), Fence, 1, &Execution.FinishSemaphore, 0, nullptr);
		Device->WaitForFence(Fence, UINT64_MAX);

		RenderGraphDebugInformation Debug;
		Graph.GetDebugInformation(Debug);
		REQUIRE_MSG(Debug.Passes[0].TextureBarriers.empty() && Debug.Passes[1].TextureBarriers.empty() && Debug.Passes[2].TextureBarriers.empty(), "disjoint initial writes have no false hazards");
		REQUIRE_MSG(Debug.Passes[2].Parameters.ViewportSize == CopySize, "attachment viewport follows mip dimensions");
		REQUIRE_MSG(Debug.Passes[3].TextureBarriers.size() == 1 && Debug.Passes[3].TextureBarriers[0].Range.BaseMip == 0 && Debug.Passes[3].TextureBarriers[0].Range.BaseLayer == 0, "copy reads depend only on their source subresource");
		const auto& WholeBarrier = Debug.Passes[4].TextureBarriers[0];
		REQUIRE_MSG((WholeBarrier.Writer.Access & VK_ACCESS_TRANSFER_WRITE_BIT) && (WholeBarrier.Writer.Access & VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT), "whole-image read includes every subresource producer");
		const auto& Overwrite = Debug.Passes[5].TextureBarriers[0];
		REQUIRE_MSG((Overwrite.Writer.Access & VK_ACCESS_SHADER_READ_BIT) && (Overwrite.Writer.Access & VK_ACCESS_TRANSFER_WRITE_BIT), "overwrite waits for earlier readers and writers");

		const std::array<std::array<float, 4>, 4> Expected {{ { 1, 1, 0, 1 }, { 0, 1, 0, 1 }, { 0, 0, 1, 1 }, { 1, 0, 0, 1 } }};
		for (u32 i = 0; i < Readbacks.size(); ++i)
		{
			const float* Data = static_cast<const float*>(Device->MapBuffer(Readbacks[i].get()));
			vmaInvalidateAllocation(Device->_Allocator, static_cast<BufferVulkan*>(Readbacks[i].get())->_Allocation, 0, Readbacks[i]->GetDesc().Size);
			for (u64 j = 0; j < Readbacks[i]->GetDesc().Size / sizeof(float); ++j)
			{
				REQUIRE_MSG(std::abs(Data[j] - Expected[i][j % 4]) < 0.00001f, "GPU clear/copy/readback preserves every selected mip and layer");
			}
			Device->UnmapBuffer(Readbacks[i].get());
		}
		if (Frame == 8)
		{
			const auto* ActiveView = PreviousViews[0];
			REQUIRE_MSG(MemoryCounter_RenderGraphTextures.Memory == ActiveView->GetTexture()->GetSize(), "resized image and its cached views are retired from the pool");
		}
		Device->EndFrame();
	}
}

// Optional desktop test: keep the default suite usable without a window system.
static void TestHistories(const SPtr<DeviceVulkan>& Device)
{
	TextureDesc2 Desc;
	Desc.Usage  = TextureUsage::StorageSampled | TextureUsage::RenderTargetColor;
	Desc.Width  = 32;
	Desc.Height = 16;
	Desc.Format = TextureFormat::RGBA32F;

	const u64 HistoriesBefore = MemoryCounter_RenderGraphHistories.Memory;
	auto Graph = std::make_unique<RenderGraph>(Device, nullptr);
	auto Owner = std::make_unique<HRenderGraphHistory>();

	// One frame: checks that the history holds Expected, then writes Value for the next one
	const auto Frame = [&](RenderGraph& Graph, HRenderGraphHistory* History, float Expected, float Value, bool Twice = false)
	{
		Device->BeginFrame();
		Graph.Clear();

		BufferDesc Read;
		Read.Size        = 32 * 16 * 16;
		Read.HostVisible = true;
		Read.CpuAccess   = BufferCpuAccess::Read;
		SPtr<Buffer> Readback(Device->CreateBuffer(Read, nullptr), [Device](Buffer* Value) { Device->DestroyBuffer(Value); delete Value; });
		HRenderGraphHistory Second;

		if (History != nullptr)
		{
			const bool New = Graph.CreateHistoryTexture(*History, Desc, "Test history");
			REQUIRE_MSG(New == (Expected == 0), "a history is new only when there was none");
			Texture2* const Last = *History;
			RenderPassDependencies Reads(Graph.Allocator);
			Reads.WriteBuffer(Graph.RegisterExternalBuffer(Readback.get(), "History readback"), VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
			Graph.AddPass("Read history", RenderGraphPassType::Compute, {}, Reads, [Last, Readback](RenderGraphContext& Context)
			{
				Context.CommandBuffer->CopyImageToBuffer(Last, Readback.get(), {}, { 32, 16, 1 }, 0, 0, {});
			});

			const auto Written = Graph.CreateTexture(Desc, "Written");
			RenderPassParameters Raster; // an attachment: its framebuffers must go with it
			Raster.ColorAttachments[0] = RenderPassAttachment { AttachmentLoadOp::Clear, Written, { { Value, Value, Value, Value }, 0, 0 } };
			Graph.AddPass("Write history", RenderGraphPassType::Raster, Raster, RenderPassDependencies(Graph.Allocator), [](RenderGraphContext&) {});
			Graph.ExtractTexture(Written, *History);
			if (Twice)
				Graph.ExtractTexture(Written, Second);
		}

		RenderGraphExecuteParameters Parameters;
		Parameters.DefaultViewportSize = { 32, 16 };
		auto Execution  = Graph.Execute(Parameters);
		auto Completion = Device->CreateCommandBufferShared();
		Completion->Begin();
		Completion->End();
		auto Fence = Device->CreateFence(false);
		Device->Submit(Completion.get(), Fence, 1, &Execution.FinishSemaphore, 0, nullptr);
		Device->WaitForFence(Fence, UINT64_MAX);

		if (History != nullptr)
		{
			const float* Data = static_cast<const float*>(Device->MapBuffer(Readback.get()));
			vmaInvalidateAllocation(Device->_Allocator, static_cast<BufferVulkan*>(Readback.get())->_Allocation, 0, Read.Size);
			REQUIRE_MSG(Data[0] == Expected && Data[32 * 16 * 4 - 1] == Expected, "the history is what the last frame wrote");
			Device->UnmapBuffer(Readback.get());
		}
		if (Twice)
		{
			REQUIRE_MSG(Second.Get() != nullptr && Second.Get() != History->Get(), "a texture extracted twice is copied for the second");
		}
		Device->EndFrame();
	};

	REQUIRE_MSG(Owner->Get() == nullptr, "an unused history is null");
	Frame(*Graph, Owner.get(), 0, 1);
	Texture2* const First = Owner->Get();
	Frame(*Graph, Owner.get(), 1, 2);
	Texture2* const Next = Owner->Get();
	Frame(*Graph, Owner.get(), 2, 3);
	REQUIRE_MSG(First != Next && Owner->Get() == First, "two textures take turns");
	Frame(*Graph, Owner.get(), 3, 4, true);

	// Another graph may use it: the first one keeps the texture, so that is a copy
	{
		Texture2* const Before = Owner->Get();
		RenderGraph Other(Device, nullptr);
		Frame(Other, Owner.get(), 4, 5);
		REQUIRE_MSG(Owner->Get() == Before, "a graph doesn't take the history of another");
		Device->QueueWaitIdle();
	}
	Frame(*Graph, Owner.get(), 5, 6);

	// Not asked for: it goes by itself, and starts anew
	for (int i = 0; i < MaxFramesInFlight; i++)
	{
		Frame(*Graph, nullptr, 0, 0);
		REQUIRE_MSG(Owner->Get() != nullptr, "a history survives a few frames without use");
	}
	Frame(*Graph, nullptr, 0, 0);
	REQUIRE_MSG(Owner->Get() == nullptr && MemoryCounter_RenderGraphHistories.Memory == HistoriesBefore, "an unused history is destroyed");
	Frame(*Graph, Owner.get(), 0, 7);
	Frame(*Graph, Owner.get(), 7, 8);

	// It outlives its graph
	Device->QueueWaitIdle();
	Graph = std::make_unique<RenderGraph>(Device, nullptr);
	Frame(*Graph, Owner.get(), 8, 9);

	// Its owner goes
	Owner.reset();
	Frame(*Graph, nullptr, 0, 0);
	REQUIRE_MSG(MemoryCounter_RenderGraphHistories.Memory == HistoriesBefore, "a history goes with its owner");
	for (int i = 0; i < MaxFramesInFlight * 2; i++)
		Frame(*Graph, nullptr, 0, 0);
	Device->QueueWaitIdle();
}

static void TestSwapchain(const SPtr<DeviceVulkan>& Device, InstanceVulkan& Instance)
{
	REQUIRE_MSG(SDL_InitSubSystem(SDL_INIT_VIDEO), "SDL video initialization");
	SDL_Window* Window = SDL_CreateWindow("Texture view test", 64, 48, SDL_WINDOW_VULKAN | SDL_WINDOW_HIDDEN | SDL_WINDOW_RESIZABLE);
	REQUIRE_MSG(Window != nullptr, "hidden swapchain test window");

	VkSurfaceKHR Surface = VK_NULL_HANDLE;
	REQUIRE_MSG(SDL_Vulkan_CreateSurface(Window, Instance.instance, nullptr, &Surface), "swapchain test surface");
	SwapchainVulkan* Swapchain = Device->CreateSwapchain(Surface, nullptr);
	VkSemaphore Acquired = Device->CreateSemaphore();
	VkSemaphore Finished = Device->CreateSemaphore();

	for (u32 i = 0; i < 3; ++i)
	{
		if (i == 1)
		{
			SDL_SetWindowSize(Window, 80, 48);
			SDL_PumpEvents();
			SwapchainVulkan* Replacement = Device->CreateSwapchain(Surface, Swapchain);
			delete Swapchain;
			Swapchain = Replacement;
		}

		u32 ImageIndex = 0;
		REQUIRE_MSG(Device->AcqureNextImage(Swapchain, Acquired, ImageIndex), "swapchain acquisition");
		Texture2* Image = Swapchain->Textures[ImageIndex];
		TextureView* View = Device->GetDefaultTextureView(Image);
		REQUIRE_MSG(View->GetTexture() == Image && Image->GetDesc().Width == Swapchain->swapChainExtent.width, "swapchain view references the borrowed image and its actual dimensions");

		auto CommandBuffer = Device->CreateCommandBufferShared();
		CommandBuffer->Begin();
		CommandBuffer->TransitionImageLayout(Image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
		CommandBuffer->MemsetTexture(Image, { 0.1f, 0.2f, 0.3f, 1.0f });
		CommandBuffer->TransitionImageLayout(Image, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
		CommandBuffer->End();

		auto Fence = Device->CreateFence(false);
		Device->Submit(CommandBuffer.get(), Fence, 1, &Acquired, 1, &Finished);
		Device->Present(Swapchain, ImageIndex, Finished);
		Device->WaitForFence(Fence, UINT64_MAX);
		Device->QueueWaitIdle();
	}

	vkDestroySemaphore(Device->_Device, Acquired, nullptr);
	vkDestroySemaphore(Device->_Device, Finished, nullptr);
	delete Swapchain;
	vkDestroySurfaceKHR(Instance.instance, Surface, nullptr);
	SDL_DestroyWindow(Window);
	SDL_QuitSubSystem(SDL_INIT_VIDEO);
}

///////////////////////////////////////////////////////////////////////////////////////////////////
// Cases

TEST_CASE(RenderGraph, TextureViewRanges)           { TestRanges(); }
TEST_CASE(RenderGraph, NativeViewsAndSamplers)      { TestNativeViews(Testing::GetDevice()); }
TEST_CASE(RenderGraph, SubresourceHazardsAndReuse)  { TestGraph(Testing::GetDevice()); }
TEST_CASE(RenderGraph, Histories)                   { TestHistories(Testing::GetDevice()); }

// Needs a window system: run with --suite Desktop.
TEST_CASE_EXPLICIT(Desktop, Swapchain)              { TestSwapchain(Testing::GetDevice(), Testing::GetInstance()); }

///////////////////////////////////////////////////////////////////////////////////////////////////
// Upload queue

TEST_CASE(Device, UploadsArriveInOrder)
{
	SPtr<DeviceVulkan> Device = Testing::GetDevice();
	constexpr u64 MB = 1024 * 1024;

	std::vector<u32> Expected(40 * MB / 4);
	for (size_t i = 0; i < Expected.size(); i++)
		Expected[i] = (u32)i * 2654435761u;

	// larger than a chunk, then parts of it again in the same batch: the last write wins
	Buffer* Target = Device->CreateBuffer(BufferDesc(Expected.size() * 4, BufferType::UAV), Expected.data());
	for (u32 Pass = 0; Pass < 8; Pass++)
	{
		for (u32 Part = 0; Part < 16; Part++)
		{
			const size_t First = Part * 48 + Pass * 16;
			for (size_t i = First; i < First + 64; i++)
				Expected[i] = Pass * 1000 + Part;
			Device->Uploads.UploadBuffer(Target, First * 4, &Expected[First], 64 * 4);
		}
	}
	// destroyed before its upload was submitted, and more than the staging limit in total
	Device->DestroyBuffer(Device->CreateBuffer(BufferDesc(256, BufferType::UAV), Expected.data()));
	for (int i = 0; i < 20; i++)
	{
		const size_t First = (size_t)(i % 5) * MB;
		Device->Uploads.UploadBuffer(Target, First * 4 + 4096, &Expected[First + 1024], 7 * MB);
	}

	std::vector<u32> Read(Expected.size());
	REQUIRE(Device->ReadBuffer(Target, Read.data(), Read.size() * 4));
	CHECK(Read == Expected);
	Device->DestroyBuffer(Target);
}

TEST_CASE(Device, BLASesAreCompacted)
{
	SPtr<DeviceVulkan> Device = Testing::GetDevice();
	if (!Device->SupportsRayTracing())
		return;

	constexpr u32 Side = 65;
	std::vector<Vector4> Positions;
	HBLASRequest Request;
	for (u32 y = 0; y < Side; y++)
		for (u32 x = 0; x < Side; x++)
			Positions.push_back(Vector4((float)x, sinf((float)(x * y)), (float)y, 1.0f));
	for (u32 y = 0; y + 1 < Side; y++)
		for (u32 x = 0; x + 1 < Side; x++)
			for (u32 Corner : { 0u, 1u, Side, 1u, Side + 1, Side })
				Request.Indices.push_back(y * Side + x + Corner);

	Buffer* Vertices = Device->CreateBuffer(BufferDesc(Positions.size() * sizeof(Vector4), BufferType::UAV, true), Positions.data());
	Request.Positions      = Vertices->GetDeviceAddress();
	Request.FloatPositions = true;
	Request.VertexCount    = (u32)Positions.size();

	HGPUBLAS Kept    = Device->BLASes->Add(Request);
	HGPUBLAS Removed = Device->BLASes->Add(Request);
	REQUIRE(Device->BLASes->Get(Kept) != nullptr);
	AccelerationStructure* const Built = Device->BLASes->Get(Kept);
	const u64 BuiltSize = Device->BLASes->GetSize(Kept);

	Device->BLASes->Remove(Removed); // before it is built
	Device->QueueWaitIdle();
	for (int Frame = 0; Frame <= MaxFramesInFlight + 1; Frame++)
		Device->BeginFrame();

	CHECK(Device->BLASes->Get(Kept) != Built);
	CHECK(Device->BLASes->GetSize(Kept) > 0 && Device->BLASes->GetSize(Kept) < BuiltSize);
	Device->BLASes->Remove(Kept);
	Device->DestroyBuffer(Vertices);
}
