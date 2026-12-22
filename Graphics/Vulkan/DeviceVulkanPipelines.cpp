#include "Core/Core.h"
#include "Profiling/Profiling.h"
#include "DeviceVulkan.h"
#include "PipelinesVulkan.h"
#include "Counters.h"

#include <vulkan/vulkan.hpp>

IMPLEMENT_COUNTING_PROFILING_COUNTER("Pipelines count", PROFILING_CATEGORY_VULKAN_LOW_LEVEL, CountingCounter_Vulkan_Pipelines, false);
IMPLEMENT_COUNTING_PROFILING_COUNTER("Pipelines (Compute) count", PROFILING_CATEGORY_VULKAN_LOW_LEVEL, CountingCounter_Vulkan_PipelinesCompute, false);
IMPLEMENT_COUNTING_PROFILING_COUNTER("Pipelines (Graphics) count", PROFILING_CATEGORY_VULKAN_LOW_LEVEL, CountingCounter_Vulkan_PipelinesGraphics, false);
IMPLEMENT_COUNTING_PROFILING_COUNTER("Pipelines (Ray Tracing) count", PROFILING_CATEGORY_VULKAN_LOW_LEVEL, CountingCounter_Vulkan_PipelinesRayTracing, false);

namespace Columbus
{

	static VkPipelineShaderStageCreateInfo _BuildShaderStageFromBytecode(VkDevice Device, const CompiledShaderBytecode& Bytecode)
	{
		VkShaderModuleCreateInfo moduleInfo;
		moduleInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
		moduleInfo.pNext = nullptr;
		moduleInfo.flags = 0;
		moduleInfo.codeSize = Bytecode.Bytecode.size();
		moduleInfo.pCode = (u32*)Bytecode.Bytecode.data();

		VkShaderModule module;

		VK_CHECK(vkCreateShaderModule(Device, &moduleInfo, nullptr, &module));

		VkPipelineShaderStageCreateInfo ShaderStageInfo;
		ShaderStageInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
		ShaderStageInfo.pNext = nullptr;
		ShaderStageInfo.flags = 0;
		ShaderStageInfo.stage = ShaderTypeToVk(Bytecode.Stage);
		ShaderStageInfo.module = module;
		ShaderStageInfo.pName = Bytecode.EntryPoint.c_str();
		ShaderStageInfo.pSpecializationInfo = nullptr;

		return ShaderStageInfo;
	}

	ComputePipeline* DeviceVulkan::CreateComputePipeline(const ComputePipelineDesc &Desc)
	{
		PROFILE_SCOPE("Create compute pipeline", Stall);
		PROFILE_TEXT("%s", Desc.Name.c_str());
		auto result = new ComputePipelineVulkan(Desc);

		result->layout = _CreatePipelineLayout(*Desc.Shader.Reflection, result->SetLayouts);

		VkPipelineShaderStageCreateInfo CS = _BuildShaderStageFromBytecode(_Device, Desc.Shader.Bytecodes[0]);

		// The actual pipeline creation
		VkComputePipelineCreateInfo pipelineInfo;
		pipelineInfo.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
		pipelineInfo.pNext = nullptr;
		pipelineInfo.flags = 0;
		pipelineInfo.stage = CS;
		pipelineInfo.layout = result->layout;
		pipelineInfo.basePipelineHandle = nullptr;
		pipelineInfo.basePipelineIndex = -1;

		VK_CHECK(vkCreateComputePipelines(_Device, nullptr, 1, &pipelineInfo, nullptr, &result->pipeline));
		vkDestroyShaderModule(_Device, CS.module, nullptr);

		if (!Desc.Name.empty())
		{
			SetDebugName(result, Desc.Name.c_str());
		}

		AddProfilingCount(CountingCounter_Vulkan_Pipelines, 1);
		AddProfilingCount(CountingCounter_Vulkan_PipelinesCompute, 1);
		CreatedComputePipelines.push_back(result);

		return result;
	}

	GraphicsPipeline* DeviceVulkan::CreateGraphicsPipeline(const GraphicsPipelineDesc& Desc, VkRenderPass RenderPass)
	{
		PROFILE_SCOPE("Create graphics pipeline", Stall);
		PROFILE_TEXT("%s", Desc.Name.c_str());
		auto pipeline = new GraphicsPipelineVulkan(Desc);

		fixed_vector<VkVertexInputBindingDescription, 16> inputBindings;
		for (int i = 0; i < Desc.layout.Elements.size(); i++)
		{
			auto element = Desc.layout.Elements[i];

			VkVertexInputBindingDescription vertexInputBinding;
			vertexInputBinding.binding = element.Slot;
			vertexInputBinding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX; // TODO
			vertexInputBinding.stride = sizeof(float) * element.Components; // TODO

			inputBindings.push_back(vertexInputBinding);
		}

		// TODO
		fixed_vector<VkVertexInputAttributeDescription, 16> inputAttribute;
		for (int i = 0; i < Desc.layout.Elements.size(); i++)
		{
			auto element = Desc.layout.Elements[i];

			VkVertexInputAttributeDescription attribute;

			attribute.binding = element.Slot;
			attribute.location = element.SemanticIndex;
			attribute.offset = 0;

			// TODO
			switch (element.Components)
			{
			case 2: attribute.format = VK_FORMAT_R32G32_SFLOAT;    break;
			case 3: attribute.format = VK_FORMAT_R32G32B32_SFLOAT; break;
			}

			inputAttribute.push_back(attribute);
		}

		VkPipelineVertexInputStateCreateInfo vertexInputState;
		vertexInputState.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
		vertexInputState.pNext = nullptr;
		vertexInputState.flags = 0;
		vertexInputState.vertexBindingDescriptionCount = (u32)inputBindings.size();
		vertexInputState.pVertexBindingDescriptions = inputBindings.data();
		vertexInputState.vertexAttributeDescriptionCount = (u32)inputAttribute.size();
		vertexInputState.pVertexAttributeDescriptions = inputAttribute.data();

		VkPipelineInputAssemblyStateCreateInfo inputAssemblyState;
		inputAssemblyState.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
		inputAssemblyState.pNext = nullptr;
		inputAssemblyState.flags = 0;
		inputAssemblyState.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
		inputAssemblyState.primitiveRestartEnable = false;

		VkPipelineTessellationStateCreateInfo tesselationState;
		tesselationState.sType = VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO;
		tesselationState.pNext = nullptr;
		tesselationState.flags = 0;
		tesselationState.patchControlPoints = 1;

		VkViewport viewport;
		viewport.x = 0;
		viewport.y = 0;
		viewport.width = 1280; // TODO
		viewport.height = 720; // TODO
		viewport.minDepth = 0;
		viewport.maxDepth = 1;

		VkRect2D scissor;
		scissor.offset.x = 0;
		scissor.offset.y = 0;
		scissor.extent.width = 1280; // TODO
		scissor.extent.height = 720; // TODO

		VkPipelineViewportStateCreateInfo viewportState;
		viewportState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
		viewportState.pNext = nullptr;
		viewportState.flags = 0;
		viewportState.viewportCount = 1; // ignored in a dynamic state
		viewportState.pViewports = &viewport; // ignored in a dynamic state
		viewportState.scissorCount = 1; // ignored in a dynamic state
		viewportState.pScissors = &scissor; // ignored in a dynamic state

		VkPipelineRasterizationStateCreateInfo rasterState;
		rasterState.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
		rasterState.pNext = nullptr;
		rasterState.flags = 0;
		rasterState.depthClampEnable = false;
		rasterState.rasterizerDiscardEnable =  false;
		rasterState.polygonMode = FillModeToVK(Desc.rasterizerState.Fill);
		rasterState.cullMode = CullModeToVK(Desc.rasterizerState.Cull);
		rasterState.frontFace = Desc.rasterizerState.FrontCounterClockwise ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
		rasterState.depthBiasEnable =
			Desc.rasterizerState.DepthBias != 0 ||
			Desc.rasterizerState.DepthBiasClamp != 0.0f ||
			Desc.rasterizerState.SlopeScaledDepthBias != 0.0f;
		rasterState.depthBiasConstantFactor = (float)Desc.rasterizerState.DepthBias;
		rasterState.depthBiasClamp = Desc.rasterizerState.DepthBiasClamp;
		rasterState.depthBiasSlopeFactor = Desc.rasterizerState.SlopeScaledDepthBias;
		rasterState.lineWidth = Desc.rasterizerState.LineWidth;

		VkPipelineMultisampleStateCreateInfo multisampleState;
		multisampleState.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
		multisampleState.pNext = nullptr;
		multisampleState.flags = 0;
		multisampleState.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
		multisampleState.sampleShadingEnable = false;
		multisampleState.minSampleShading = 0;
		multisampleState.pSampleMask = nullptr;
		multisampleState.alphaToCoverageEnable = false;
		multisampleState.alphaToOneEnable = false;

		VkPipelineDepthStencilStateCreateInfo depthStencilState;
		depthStencilState.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
		depthStencilState.pNext = nullptr;
		depthStencilState.flags = 0;
		depthStencilState.depthTestEnable = Desc.depthStencilState.DepthEnable;
		depthStencilState.depthWriteEnable = Desc.depthStencilState.DepthWriteMask;
		depthStencilState.depthCompareOp = ComparisonFuncToVk(Desc.depthStencilState.DepthFunc);
		depthStencilState.depthBoundsTestEnable = false; // TODO
		depthStencilState.stencilTestEnable = false; // TODO
		depthStencilState.front = {}; // TODO
		depthStencilState.back = {}; // TODO
		depthStencilState.minDepthBounds = 0; // TODO
		depthStencilState.maxDepthBounds = 1; // TODO

		fixed_vector<VkPipelineColorBlendAttachmentState, 16> Attachments;
		for (int i = 0; i < Desc.blendState.RenderTargets.size(); i++)
		{
			const RenderTargetBlendDesc& RTDesc = Desc.blendState.RenderTargets[i];

			VkPipelineColorBlendAttachmentState Attachment;
			Attachment.blendEnable = RTDesc.BlendEnable;
			Attachment.srcColorBlendFactor = BlendToVkBlendFactor(RTDesc.SrcBlend);
			Attachment.dstColorBlendFactor = BlendToVkBlendFactor(RTDesc.DestBlend);
			Attachment.colorBlendOp = BlendOpToVk(RTDesc.Op);
			Attachment.srcAlphaBlendFactor = BlendToVkBlendFactor(RTDesc.SrcBlendAlpha);
			Attachment.dstAlphaBlendFactor = BlendToVkBlendFactor(RTDesc.DestBlendAlpha);
			Attachment.alphaBlendOp = BlendOpToVk(RTDesc.OpAlpha);
			Attachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT; // TODO

			Attachments.push_back(Attachment);
		}

		VkPipelineColorBlendStateCreateInfo blendState;
		blendState.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
		blendState.pNext = nullptr;
		blendState.flags = 0;
		blendState.logicOpEnable = false;
		blendState.logicOp = VK_LOGIC_OP_COPY;
		blendState.attachmentCount = Attachments.size();
		blendState.pAttachments = Attachments.data();
		blendState.blendConstants[0] = 0;
		blendState.blendConstants[1] = 0;
		blendState.blendConstants[2] = 0;
		blendState.blendConstants[3] = 0;

		VkDynamicState DynamicStates[] = {
			VK_DYNAMIC_STATE_VIEWPORT,
			VK_DYNAMIC_STATE_SCISSOR
		};

		VkPipelineDynamicStateCreateInfo dynamicState;
		dynamicState.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
		dynamicState.pNext = nullptr;
		dynamicState.flags = 0;
		dynamicState.dynamicStateCount = sizeofarray(DynamicStates);
		dynamicState.pDynamicStates = DynamicStates;

		pipeline->layout = _CreatePipelineLayout(*Desc.Shader.Reflection, pipeline->SetLayouts);

		std::vector<VkPipelineShaderStageCreateInfo> Stages;
		for (const CompiledShaderBytecode& Bytecode : Desc.Shader.Bytecodes)
		{
			Stages.push_back(_BuildShaderStageFromBytecode(_Device, Bytecode));
		}

		VkGraphicsPipelineCreateInfo info;
		info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
		info.pNext = nullptr;
		info.flags = 0;
		info.stageCount = Stages.size();
		info.pStages = Stages.data();
		info.pVertexInputState = &vertexInputState;
		info.pInputAssemblyState = &inputAssemblyState;
		info.pTessellationState = &tesselationState;
		info.pViewportState = &viewportState;
		info.pRasterizationState = &rasterState;
		info.pMultisampleState = &multisampleState;
		info.pDepthStencilState = &depthStencilState;
		info.pColorBlendState = &blendState;
		info.pDynamicState = &dynamicState;
		info.layout = pipeline->layout;
		info.renderPass = RenderPass;
		info.subpass = 0;
		info.basePipelineHandle = nullptr;
		info.basePipelineIndex = 0;

		VK_CHECK(vkCreateGraphicsPipelines(_Device, nullptr, 1, &info, nullptr, &pipeline->pipeline));
		for (const VkPipelineShaderStageCreateInfo& Stage : Stages)
		{
			vkDestroyShaderModule(_Device, Stage.module, nullptr);
		}

		if (!Desc.Name.empty())
		{
			SetDebugName(pipeline, Desc.Name.c_str());
		}

		AddProfilingCount(CountingCounter_Vulkan_Pipelines, 1);
		AddProfilingCount(CountingCounter_Vulkan_PipelinesGraphics, 1);
		CreatedGraphicsPipelines.push_back(pipeline);

		return pipeline;
	}

	RayTracingPipeline* DeviceVulkan::CreateRayTracingPipeline(const RayTracingPipelineDesc &Desc)
	{
		PROFILE_SCOPE("Create ray tracing pipeline", Stall);
		PROFILE_TEXT("%s", Desc.Name.c_str());
		auto Pipeline = new RayTracingPipelineVulkan(Desc);

		Pipeline->layout = _CreatePipelineLayout(*Desc.Shader.Reflection, Pipeline->SetLayouts);

		std::vector<VkPipelineShaderStageCreateInfo> Stages;
		std::vector<VkRayTracingShaderGroupCreateInfoKHR> Groups;

		// TODO: support for multiple hit shaders
		// TODO: support for intersection shaders
		// TODO: support for callable shaders

		for (const CompiledShaderBytecode& Bytecode : Desc.Shader.Bytecodes)
		{
			Stages.push_back(_BuildShaderStageFromBytecode(_Device, Bytecode));
		}

		int RayGenStage = -1;
		int MissStage = -1;
		int AnyHitStage = -1;
		int ClosestHitStage = -1;
		for (int i = 0; i < (int)Desc.Shader.Bytecodes.size(); i++)
		{
			switch (Desc.Shader.Bytecodes[i].Stage)
			{
			case ShaderType::Raygen:     RayGenStage = i; break;
			case ShaderType::Miss:       MissStage = i; break;
			case ShaderType::Anyhit:     AnyHitStage = i; break;
			case ShaderType::ClosestHit: ClosestHitStage = i; break;
			default: break;
			}
		}

		COLUMBUS_ASSERT_MESSAGE(RayGenStage != -1 && MissStage != -1 && ClosestHitStage != -1, "RayTracing pipeline requires raygen, miss and closest-hit stages");

		// TODO: that's something that you want to define on a higher level
		{
			VkRayTracingShaderGroupCreateInfoKHR group;
			group.sType = VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR;
			group.pNext = nullptr;
			group.type = VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR;
			group.generalShader = RayGenStage;
			group.closestHitShader = VK_SHADER_UNUSED_KHR;
			group.anyHitShader = VK_SHADER_UNUSED_KHR;
			group.intersectionShader = VK_SHADER_UNUSED_KHR;
			group.pShaderGroupCaptureReplayHandle = nullptr;
			Groups.push_back(group);
		}

		{
			VkRayTracingShaderGroupCreateInfoKHR group;
			group.sType = VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR;
			group.pNext = nullptr;
			group.type = VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR;
			group.generalShader = MissStage;
			group.closestHitShader = VK_SHADER_UNUSED_KHR;
			group.anyHitShader = VK_SHADER_UNUSED_KHR;
			group.intersectionShader = VK_SHADER_UNUSED_KHR;
			group.pShaderGroupCaptureReplayHandle = nullptr;
			Groups.push_back(group);
		}

		{
			VkRayTracingShaderGroupCreateInfoKHR group;
			group.sType = VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR;
			group.pNext = nullptr;
			group.type = VK_RAY_TRACING_SHADER_GROUP_TYPE_TRIANGLES_HIT_GROUP_KHR;
			group.generalShader = VK_SHADER_UNUSED_KHR;
			group.closestHitShader = ClosestHitStage;
			group.anyHitShader = AnyHitStage != -1 ? AnyHitStage : VK_SHADER_UNUSED_KHR;
			group.intersectionShader = VK_SHADER_UNUSED_KHR;
			group.pShaderGroupCaptureReplayHandle = nullptr;
			Groups.push_back(group);
		}

		VkPipelineDynamicStateCreateInfo dynamicState;
		dynamicState.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
		dynamicState.pNext = nullptr;
		dynamicState.flags = 0;
		dynamicState.dynamicStateCount = 0;
		dynamicState.pDynamicStates = nullptr;

		VkRayTracingPipelineCreateInfoKHR info;
		info.sType = VK_STRUCTURE_TYPE_RAY_TRACING_PIPELINE_CREATE_INFO_KHR;
		info.pNext = nullptr;
		info.flags = 0;
		info.stageCount = Stages.size();
		info.pStages = Stages.data();
		info.groupCount = Groups.size();
		info.pGroups = Groups.data();
		info.maxPipelineRayRecursionDepth = Desc.MaxRecursionDepth;
		info.pLibraryInfo = nullptr;
		info.pLibraryInterface = nullptr;
		info.pDynamicState = &dynamicState;
		info.layout = Pipeline->layout;
		info.basePipelineHandle = nullptr;
		info.basePipelineIndex = -1;

		// Create pipeline
		VK_CHECK(VkFunctions.vkCreateRayTracingPipelines(_Device, NULL, NULL, 1, &info, nullptr, &Pipeline->pipeline));
		for (const VkPipelineShaderStageCreateInfo& Stage : Stages)
		{
			vkDestroyShaderModule(_Device, Stage.module, nullptr);
		}

		// Build Shader Binding Table
		const uint32_t handleSize = _RayTracingProperties.shaderGroupHandleSize;
		const uint32_t handleSizeAligned = alignedSize(_RayTracingProperties.shaderGroupHandleSize, _RayTracingProperties.shaderGroupHandleAlignment);
		const uint32_t sbtSize = Groups.size() * handleSizeAligned;
		const uint32_t baseAlign = _RayTracingProperties.shaderGroupBaseAlignment;
		const uint32_t hitGroupCount = (uint32_t)Groups.size() - 2;
		const uint32_t hitSbtSize = hitGroupCount * handleSizeAligned;

		// TODO: is it correct?

		std::vector<uint8_t> shaderHandleStorage(sbtSize);
		VK_CHECK(VkFunctions.vkGetRayTracingShaderGroupHandles(_Device, Pipeline->pipeline, 0, Groups.size(), sbtSize, shaderHandleStorage.data()));

		BufferDesc SbtDesc(handleSizeAligned, BufferType::ShaderBindingTable, true);
		SbtDesc.Alignment = baseAlign;

		Pipeline->RayGenSBT = CreateBuffer(SbtDesc, shaderHandleStorage.data());
		Pipeline->MissSBT   = CreateBuffer(SbtDesc, shaderHandleStorage.data() + handleSizeAligned);
		BufferDesc HitSbtDesc(hitSbtSize, BufferType::ShaderBindingTable, true);
		HitSbtDesc.Alignment = baseAlign;
		Pipeline->HitSBT = CreateBuffer(HitSbtDesc, shaderHandleStorage.data() + handleSizeAligned * 2);

		Pipeline->RayGenRegionSBT = vk::StridedDeviceAddressRegionKHR(GetBufferDeviceAddress(Pipeline->RayGenSBT), handleSizeAligned, handleSizeAligned);
		Pipeline->MissRegionSBT = vk::StridedDeviceAddressRegionKHR(GetBufferDeviceAddress(Pipeline->MissSBT), handleSizeAligned, handleSizeAligned);
		Pipeline->HitRegionSBT = vk::StridedDeviceAddressRegionKHR(GetBufferDeviceAddress(Pipeline->HitSBT), handleSizeAligned, hitSbtSize);
		Pipeline->CallableRegionSBT = {};

		if (!Desc.Name.empty())
		{
			SetDebugName(Pipeline, Desc.Name.c_str());
		}

		AddProfilingCount(CountingCounter_Vulkan_Pipelines, 1);
		AddProfilingCount(CountingCounter_Vulkan_PipelinesRayTracing, 1);
		CreatedRayTracingPipelines.push_back(Pipeline);

		return Pipeline;
	}

}
