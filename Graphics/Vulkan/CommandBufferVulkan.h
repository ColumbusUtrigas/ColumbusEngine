#pragma once

#include <Graphics/Core/GraphicsCore.h>
#include <Core/Types.h>
#include <Profiling/Profiling.h>

#include "BufferVulkan.h"
#include "DeviceVulkanFunctions.h"
#include <vulkan/vulkan.h>
#include <vector>

namespace Columbus
{

	class CommandBufferVulkan;

	// Debug markers as scopes on a row of Tracy's GPU timeline (Profiling/Profiling.h). Nothing without
	// a viewer. Scopes of one row must nest in the order they are recorded, so command buffers that are
	// recorded at the same time need a row each: the frame's and the uploads'.
	class HGPUTrace
	{
	public:
		// Needs calibrated timestamps, which put the CPU and the GPU on one clock; does nothing without
		void Init(const char* Name, VkInstance Instance, VkPhysicalDevice PhysicalDevice, VkDevice Device);
		void Shutdown();
		void BeginFrame(); // sends the scopes the GPU is done with

		void BeginScope(CommandBufferVulkan& CommandBuffer, const char* Name, EProfileColour Colour);
		void EndScope(CommandBufferVulkan& CommandBuffer);

	private:
		void* Context = nullptr;         // tracy::VkCtx
		int   FramesDisconnected = 0;
	};

	class CommandBufferVulkan
	{
	public:
		HGPUTrace* Trace = nullptr;
		std::vector<void*> TraceScopes; // open ones, HGPUTrace's

		VkDevice _Device;
		VkCommandPool _Pool;
		VkCommandBuffer _CmdBuf;

		VulkanFunctions& _Functions;
	public:
		CommandBufferVulkan(VkDevice Device, VkCommandPool Pool, VkCommandBuffer CmdBuf, VulkanFunctions& Functions);

		void Reset();
		void Begin();
		void End();

		void BeginDebugMarker(const char* Name, EProfileColour Colour = EProfileColour::Frame);
		void EndDebugMarker();
		void InsertDebugLabel(const char* Name);

		void BeginRenderPass(VkRenderPass renderPass, VkRect2D renderArea, VkFramebuffer framebuffer, uint32_t clearValuesCount, VkClearValue* clearValues);
		void EndRenderPass();

		void BindComputePipeline(const ComputePipeline* Pipeline);
		void BindGraphicsPipeline(const GraphicsPipeline* Pipeline);
		void BindRayTracingPipeline(const RayTracingPipeline* Pipeline);

		void PushConstantsCompute(const ComputePipeline* pipeline, ShaderType stages, uint32_t offset, uint32_t size, const void* pValues);
		void BindDescriptorSetsCompute(const ComputePipeline* Pipeline, uint32 First, uint32 Count, const VkDescriptorSet* Sets);

		void PushConstantsGraphics(const GraphicsPipeline* pipeline, ShaderType stages, uint32_t offset, uint32_t size, const void* pValues);
		void BindDescriptorSetsGraphics(const GraphicsPipeline* pipeline, uint32 firstSet, uint32 setCount, const VkDescriptorSet* sets);

		void PushConstantsRayTracing(const RayTracingPipeline* pipeline, ShaderType stages, uint32_t offset, uint32_t size, const void* pValues);
		void BindDescriptorSetsRayTracing(const RayTracingPipeline* pipeline, uint32 firstSet, uint32 setCount, const VkDescriptorSet* sets);

		void BindVertexBuffers(uint32_t first, uint32_t count, const Buffer** buffers, const VkDeviceSize* offsets);
		void BindIndexBuffer(const Buffer* buffer, const VkDeviceSize offset, VkIndexType Type = VK_INDEX_TYPE_UINT32);

		void SetViewport(float X, float Y, float Width, float Height, float MinDepth, float MaxDepth);
		void SetScissor(i32 X, i32 Y, u32 Width, u32 Height);

		void Dispatch(uint32 X, uint32 Y, uint32 Z);
		// Args holds a VkDispatchIndirectCommand (three u32 group counts) at Offset.
		void DispatchIndirect(const Buffer* Args, u64 Offset);
		void Draw(uint32 vertexCount, uint32 instanceCount, uint32 firstVertex, uint32 firstInstance);
		void DrawIndexed(uint32 indexCount, uint32 instanceCount, uint32 firstIndex, int32 vertexOffset, uint32 firstInstance);
		// DrawCount VkDrawIndexedIndirectCommands, Stride bytes apart, from Offset in an IndirectArgs buffer
		void DrawIndexedIndirect(const Buffer* Args, u64 Offset, u32 DrawCount, u32 Stride);
		// Draws min(the u32 at CountOffset in Count, MaxDrawCount) commands from Args
		void DrawIndexedIndirectCount(const Buffer* Args, u64 Offset, const Buffer* Count, u64 CountOffset, u32 MaxDrawCount, u32 Stride);
		void TraceRays(const RayTracingPipeline* pipeline, uint32_t x, uint32_t y, uint32_t depth);

		void BuildAccelerationStructure(AccelerationStructure* AS, u32 NumPrimitives, AccelerationStructureBuildMode Mode = AccelerationStructureBuildMode::Build);

		// TODO: layout api
		void TransitionImageLayout(Texture2* Texture, VkImageLayout NewLayout);
		void CopyImage(const Texture2* Src, const Texture2* Dst, iVector3 SrcOffset, iVector3 DstOffset, iVector3 Size, TextureViewDesc SrcRange = {}, TextureViewDesc DstRange = {});
		void CopyImageToBuffer(const Texture2* Src, const Buffer* Dst, iVector3 SrcOffset, iVector3 Size, u64 DstOffset, VkImageAspectFlags Aspect = 0, TextureViewDesc Range = {});
		// Tightly packed texels of one whole mip of one layer, from SrcOffset; Dst must be in TRANSFER_DST.
		void CopyBufferToImageMip(const Buffer* Src, u64 SrcOffset, const Texture2* Dst, u32 Mip, u32 Layer = 0);
		// copies every mip of every layer/face, tightly packed and layer-major
		// (all mips of layer 0, then layer 1, ...), matching the engine Image memory layout
		void CopyImageToBufferAllSubresources(const Texture2* Src, const Buffer* Dst);
		void CopyBuffer(const Buffer* Src, const Buffer* Dst, u64 SrcOffset, u64 DstOffset, u64 Size);

		void UpdateBuffer(const Buffer* Dst, const void* Data, u64 Size, u64 Offset = 0);

		void MemsetBuffer(const Buffer* Buf, u64 Offset, u64 Size, u32 Data32);
		void MemsetTexture(const Texture2* Texture, Vector4 Value, TextureViewDesc Range = {});

		void ResetQueryPool(const QueryPool* Pool, u32 FirstQuery, u32 QueryCount);
		void WriteTimestamp(const QueryPool* Pool, u32 Id);

		const VkCommandBuffer& _GetHandle() const { return _CmdBuf; }

		~CommandBufferVulkan();
	};

}
