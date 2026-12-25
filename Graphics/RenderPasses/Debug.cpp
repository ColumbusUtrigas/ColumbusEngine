#include "Graphics/GPUResources.h"
#include "Graphics/Mesh.h"
#include "Core/CVar.h"
#include "Core/Util.h"
#include "Core/Asset.h"
#include "Graphics/Core/Types.h"
#include "Core/Assert.h"
#include "System/Log.h"
#include "Graphics/GPUScene.h"
#include "Graphics/RenderGraph.h"
#include "Graphics/ShaderCache.h"
#include "RenderPasses.h"
#include <algorithm>

#define IMGUI_DEFINE_MATH_OPERATORS
#include "imgui.h"
#include "imgui_internal.h"

#include "Lib/imgui/backends/imgui_impl_vulkan.h"

#include <array>

ConsoleVariable<bool> CVar_DebugOverlay("r.DebugOverlay", "Enable using debug overlay", true);
ConsoleVariable<bool> CVar_DebugOverlayIrradiance("r.DebugOverlay.Irradiance", "Enable irradiance volume visualisation", false);
ConsoleVariable<float> CVar_DebugOverlayIrradianceSize("r.DebugOverlay.IrradianceSize", "Irradiance probe visualisation size multiplier", 1.0f);
ConsoleVariable<bool> CVar_DebugOverlayReflectionCaptures("r.DebugOverlay.ReflectionCaptures", "Enable reflection capture ball visualisation", false);
ConsoleVariable<float> CVar_DebugReflectionCaptureBallRoughness("r.Debug.ReflectionCaptureBallRoughness", "Roughness used by reflection capture ball visualisation", 0.0f);

namespace Columbus
{

	void DebugRender::AddMesh(const Matrix& Transform, const GPUMeshResource& Mesh, Vector4 Colour, bool Wireframe, bool ZTest, bool UseUnjitteredCamera, int LOD)
	{
		const u32 DrawnLOD = std::max(Mesh.GetFinestTriangleLOD(), LOD < 0 ? 0u : std::min((u32)LOD, Mesh.Header.LODCount > 0 ? Mesh.Header.LODCount - 1 : 0u));
		DebugRenderObject Object{
			.Type = DebugRenderObjectType::Mesh,
			.Transform = Transform,
			.Colour = Colour,
			.DrawOutline = false,
			.UseZTest = ZTest,
			.Wireframe = Wireframe,
			.UseUnjitteredCamera = UseUnjitteredCamera,
			.Vertices = { {}, {}, {}},
			.MeshGeometry = Mesh.Geometry,
			.MeshLOD = DrawnLOD,
			.MeshTriangleCount = Mesh.GetTriangleCount(DrawnLOD),
		};
		if (Object.MeshGeometry != 0 && Object.MeshTriangleCount != 0)
			Objects.push_back(Object);
	}

	struct DebugObjectParameters
	{
		Matrix Model = Matrix(1.0f);
		Matrix VP = Matrix(1.0f);
		Vector4 Colour;
		Vector4 Vertices[3]{};

		u64 MeshGeometry = 0;
		u64 GeometryPool = 0;

		u32 Type;
		u32 MeshLOD = 0;
	};

	struct DebugIrradianceProbesParameters
	{
		Matrix View = Matrix(1.0f), Projection = Matrix(1.0f);

		Vector4 Position;
		Vector4 Extent;
		iVector4 ProbesCount;
		iVector4 ProbeIndex;
		Vector4 TestPoint;
	};

	struct DebugOverlayShader
	{
		static constexpr const char* Path = "./PrecompiledShaders/Debug.csd";

		struct Permutation
		{
		};

		static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder)
		{
		}

		struct PipelinePermutation
		{
			bool Wireframe = false;
			bool UseZTest = true;
		};

		static GraphicsPipelineDesc BuildPipelineDesc(const PipelinePermutation& Permutation)
		{
			GraphicsPipelineDesc Desc;
			Desc.Name = "Debug";
			Desc.rasterizerState.Cull = CullMode::No;
			Desc.rasterizerState.Fill = Permutation.Wireframe ? FillMode::Wireframe : FillMode::Solid;
			Desc.rasterizerState.LineWidth = Permutation.Wireframe ? 2.0f : 1.0f;
			Desc.rasterizerState.DepthBias = Permutation.Wireframe ? 1 : 0;
			Desc.rasterizerState.SlopeScaledDepthBias = Permutation.Wireframe ? 1.0f : 0.0f;
			Desc.blendState.RenderTargets = {
				RenderTargetBlendDesc {
					.BlendEnable = true,
					.SrcBlend = Blend::SrcAlpha,
					.DestBlend = Blend::InvSrcAlpha,
				},
			};
			Desc.depthStencilState.DepthEnable = Permutation.UseZTest;
			Desc.depthStencilState.DepthWriteMask = false;
			return Desc;
		}

		struct Parameters
		{
			ShaderPushConstants<DebugObjectParameters> Constants { {}, ShaderType::Vertex | ShaderType::Pixel };
		};

		static void Bind(ShaderBinder& Binder, const Parameters& Params)
		{
			Binder.Bind(Params.Constants);
		}
	};

	struct IrradianceVolumeVisualiseShader
	{
		static constexpr const char* Path = "./PrecompiledShaders/IrradianceVolume/IrradianceVolumeVisualise.csd";

		struct Permutation
		{
		};

		static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder)
		{
		}

		struct PipelinePermutation
		{
		};

		static GraphicsPipelineDesc BuildPipelineDesc(const PipelinePermutation& Permutation)
		{
			GraphicsPipelineDesc Desc;
			Desc.Name = "IrradianceProbesVisualise";
			Desc.rasterizerState.Cull = CullMode::No;
			Desc.blendState.RenderTargets = {
				RenderTargetBlendDesc {},
			};
			Desc.depthStencilState.DepthEnable = true;
			Desc.depthStencilState.DepthWriteMask = true;
			return Desc;
		}

		struct Parameters
		{
			ShaderReadBuffer IrradianceProbes;
			ShaderPushConstants<DebugIrradianceProbesParameters> Constants { {}, ShaderType::Vertex };
		};

		static void Bind(ShaderBinder& Binder, const Parameters& Params)
		{
			Binder.Bind(Params.IrradianceProbes, 0, 0);
			Binder.Bind(Params.Constants);
		}
	};

	struct DebugVisualisationConstants
	{
		iVector2 ViewportSize;
		u32 Flags;
	};

	struct DebugVisualisationShader
	{
		static constexpr const char* Path = "./PrecompiledShaders/Visualisation.csd";

		struct Permutation
		{
			int TiledLights = 0;
		};

		static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder)
		{
			Builder.Axis("TILED_LIGHTS", &Permutation::TiledLights);
		}

		struct PipelinePermutation
		{
		};

		static GraphicsPipelineDesc BuildPipelineDesc(const PipelinePermutation& Permutation)
		{
			GraphicsPipelineDesc Desc;
			Desc.Name = "DebugVisualisation";
			Desc.rasterizerState.Cull = CullMode::No;
			Desc.blendState.RenderTargets = {
				RenderTargetBlendDesc(),
			};
			Desc.depthStencilState.DepthEnable = false;
			Desc.depthStencilState.DepthWriteMask = false;
			return Desc;
		}

		struct Parameters
		{
			ShaderSampledTexture Texture;
			ShaderReadBuffer     LightTiles;
			ShaderReadBuffer     Scene;
			ShaderSampledTexture FontAtlas;
			ShaderStaticSampler LinearSampler { SamplerDesc::Create<TextureFilter2::Linear, TextureAddressMode::ClampToEdge>() };
			ShaderPushConstants<DebugVisualisationConstants> Constants { {}, ShaderType::Pixel };
		};

		static void Bind(ShaderBinder& Binder, const Parameters& Params)
		{
			if (Params.LightTiles.Ref != -1)
			{
				Binder.Bind(Params.LightTiles, 0, 2);
				Binder.Bind(Params.Scene, 0, 3);
				Binder.Bind(Params.FontAtlas, 1, 0);
			}
			else
			{
				Binder.Bind(Params.Texture, 0, 0);
				Binder.Bind(Params.LinearSampler, 0, 1);
			}
			Binder.Bind(Params.Constants);
		}
	};

	struct DebugReflectionCaptureBallConstants
	{
		Matrix ViewProjection = Matrix(1.0f);
		Vector4 CapturePositionAndRadius;
		Vector4 CameraPositionAndRoughness;
		Vector4 CaptureIntensity;
		iVector4 CaptureIndexAndCount;
	};

	struct DebugReflectionCaptureBallShader
	{
		static constexpr const char* Path = "./PrecompiledShaders/ReflectionCaptures/ReflectionCaptureBall.csd";

		struct Permutation
		{
		};

		static void BuildPermutationLayout(ShaderPermutationLayoutBuilder<Permutation>& Builder)
		{
		}

		struct PipelinePermutation
		{
		};

		static GraphicsPipelineDesc BuildPipelineDesc(const PipelinePermutation& Permutation)
		{
			GraphicsPipelineDesc Desc;
			Desc.Name = "DebugReflectionCaptureBall";
			Desc.rasterizerState.Cull = CullMode::No;
			Desc.blendState.RenderTargets = {
				RenderTargetBlendDesc(),
			};
			Desc.depthStencilState.DepthEnable = true;
			Desc.depthStencilState.DepthWriteMask = true;
			return Desc;
		}

		struct Parameters
		{
			ShaderArray<ShaderSampledTexture> RadianceTextures;
			ShaderSampledTexture BRDFLUT;
			ShaderStaticSampler LinearSampler { SamplerDesc::Create<TextureFilter2::Linear, TextureAddressMode::ClampToEdge>() };
			ShaderPushConstants<DebugReflectionCaptureBallConstants> Constants { {}, ShaderType::Vertex | ShaderType::Pixel };
		};

		static void Bind(ShaderBinder& Binder, const Parameters& Params)
		{
			Binder.Bind(Params.LinearSampler, 0, 0);
			Binder.Bind(Params.BRDFLUT, 0, 1);
			Binder.Bind(Params.RadianceTextures, 0, 2);
			Binder.Bind(Params.Constants);
		}
	};

	void DebugOverlayPass(RenderGraph& Graph, const RenderView& View, SceneTextures& Textures, RenderGraphTextureRef OverlayTexture)
	{
		if (!CVar_DebugOverlay.GetValue())
		{
			return;
		}

		RenderPassParameters Parameters;
		Parameters.ColorAttachments[0] = RenderPassAttachment{ AttachmentLoadOp::Load, OverlayTexture, {} };
		Parameters.DepthStencilAttachment = RenderPassAttachment{ AttachmentLoadOp::Load, Textures.GBufferDS, AttachmentClearValue{ {}, 0.0f, 0 } };
		Parameters.ViewportSize = Graph.GetTextureSize2D(OverlayTexture);

		RenderPassDependencies Dependencies(Graph.Allocator);
		struct IrradianceVolumeDraw
		{
			IrradianceVolumeVisualiseShader::Parameters Parameters;
			u32 VertexCount = 0;
		};

		std::vector<IrradianceVolumeDraw> IrradianceVolumeDraws;
		if (CVar_DebugOverlayIrradiance.GetValue())
		{
			for (const GPUIrradianceVolume& Volume : Graph.Scene->IrradianceVolumes)
			{
				if (Volume.Probes == nullptr)
				{
					continue;
				}

				RenderGraphBufferRef ProbeBuffer = Graph.RegisterExternalBuffer(Volume.Probes, "IrradianceProbes");
				IrradianceVolumeDraw Draw;
				Draw.Parameters.IrradianceProbes = ProbeBuffer;
				Draw.Parameters.Constants.Value = {
					.View = View.CameraCurUnjittered.GetViewMatrix(),
					.Projection = View.CameraCurUnjittered.GetProjectionMatrix(),
					.Position = Vector4(View.CameraCurUnjittered.Right(), 0),
					.Extent = Vector4(Volume.Extent, 0),
					.ProbesCount = iVector4(Volume.GetProbesCount(), 0),
					.ProbeIndex = iVector4(0, 0, 0, 0),
					.TestPoint = Vector4(-View.CameraCurUnjittered.Direction(), CVar_DebugOverlayIrradianceSize.GetValue()),
				};
				Draw.VertexCount = 6 * Volume.GetTotalProbes();
				IrradianceVolumeDraws.push_back(Draw);
			}
		}

		for (const IrradianceVolumeDraw& Draw : IrradianceVolumeDraws)
		{
			Dependencies.Bind<IrradianceVolumeVisualiseShader>(Draw.Parameters);
		}

		static constexpr int MaxDebugReflectionCaptureBalls = 32;
		struct ReflectionCaptureBallPassData
		{
			std::array<ShaderSampledTexture, MaxDebugReflectionCaptureBalls> Textures;
			std::array<DebugReflectionCaptureBallConstants, MaxDebugReflectionCaptureBalls> Constants;
			DebugReflectionCaptureBallShader::Parameters Parameters;
			int Count = 0;
		};

		ReflectionCaptureBallPassData ReflectionBallPassData;
		if (CVar_DebugOverlayReflectionCaptures.GetValue() && Graph.Scene != nullptr)
		{
			static constexpr float ReflectionBallRadius = 0.35f;

			for (const GPUReflectionCapture& Capture : Graph.Scene->ReflectionCaptures)
			{
				if (ReflectionBallPassData.Count >= (int)ReflectionBallPassData.Textures.size())
					break;

				if (Capture.Radiance == nullptr)
					continue;

				const int CaptureIndex = ReflectionBallPassData.Count;

				ReflectionBallPassData.Textures[CaptureIndex] = Capture.Radiance;
				ReflectionBallPassData.Constants[CaptureIndex] = {
					.ViewProjection = View.CameraCurUnjittered.GetViewProjection(),
					.CapturePositionAndRadius = Vector4(Capture.Position, ReflectionBallRadius),
					.CameraPositionAndRoughness = Vector4(View.CameraCurUnjittered.Pos, CVar_DebugReflectionCaptureBallRoughness.GetValue()),
					.CaptureIntensity = Vector4(Capture.Intensity, 0.0f, 0.0f, 0.0f),
					.CaptureIndexAndCount = iVector4(CaptureIndex, ReflectionBallPassData.Count + 1, Capture.MipCount, 0),
				};
				ReflectionBallPassData.Count++;
			}
		}

		if (ReflectionBallPassData.Count > 0)
		{
			ReflectionBallPassData.Parameters.RadianceTextures.Set(ReflectionBallPassData.Textures.data(), (u32)ReflectionBallPassData.Count);
			ReflectionBallPassData.Parameters.BRDFLUT = Graph.Scene->BRDF_LUT;
			RenderPassDependencies ReflectionBallDependencies(Graph.Allocator);
			ReflectionBallDependencies.Bind<DebugReflectionCaptureBallShader>(ReflectionBallPassData.Parameters);

			Graph.AddPass("Debug Reflection Capture Balls", RenderGraphPassType::Raster, Parameters, ReflectionBallDependencies, [ReflectionBallPassData](RenderGraphContext& Context) mutable
			{
				static constexpr u32 SphereVertexCount = 32 * 16 * 6;

				ReflectionBallPassData.Parameters.RadianceTextures.Set(ReflectionBallPassData.Textures.data(), (u32)ReflectionBallPassData.Count);
				GraphicsPipeline* Pipeline = GetGraphicsPipeline<DebugReflectionCaptureBallShader>(Context, DebugReflectionCaptureBallShader::Permutation {}, DebugReflectionCaptureBallShader::PipelinePermutation {});

				Context.CommandBuffer->BindGraphicsPipeline(Pipeline);
				for (int i = 0; i < ReflectionBallPassData.Count; i++)
				{
					ReflectionBallPassData.Parameters.Constants.Value = ReflectionBallPassData.Constants[i];
					Context.BindGraphicsParameters<DebugReflectionCaptureBallShader>(Pipeline, ReflectionBallPassData.Parameters);
					Context.CommandBuffer->Draw(SphereVertexCount, 1, 0, 0);
				}
			});
		}

		Graph.AddPass("DebugOverlay", RenderGraphPassType::Raster, Parameters, Dependencies, [View, IrradianceVolumeDraws](RenderGraphContext& Context)
		{
			GraphicsPipeline* DebugPipeline = nullptr;

			for (const DebugRenderObject& Object : View.DebugRender.Objects)
			{
				const Camera& DebugCamera = Object.UseUnjitteredCamera ? View.CameraCurUnjittered : View.CameraCur;
				DebugOverlayShader::Parameters DrawParams;
				DrawParams.Constants.Value = {
					.Model = Object.Transform,
					.VP = DebugCamera.GetViewProjection(),
					.Colour = Object.Colour,
					.Type = (u32)Object.Type,
				};

				DebugOverlayShader::PipelinePermutation PipelinePermutation;
				PipelinePermutation.Wireframe = Object.Wireframe;
				PipelinePermutation.UseZTest = Object.UseZTest;
				DebugPipeline = GetGraphicsPipeline<DebugOverlayShader>(Context, DebugOverlayShader::Permutation {}, PipelinePermutation);

				if (Object.Type == DebugRenderObjectType::Box)
				{
					Context.CommandBuffer->BindGraphicsPipeline(DebugPipeline);
					Context.BindGraphicsParameters<DebugOverlayShader>(DebugPipeline, DrawParams);
					Context.CommandBuffer->Draw(36, 1, 0, 0);
				}
				else if (Object.Type == DebugRenderObjectType::Tri)
				{
					DrawParams.Constants.Value.Vertices[0] = Vector4(Object.Vertices[0], 1);
					DrawParams.Constants.Value.Vertices[1] = Vector4(Object.Vertices[1], 1);
					DrawParams.Constants.Value.Vertices[2] = Vector4(Object.Vertices[2], 1);

					Context.CommandBuffer->BindGraphicsPipeline(DebugPipeline);
					Context.BindGraphicsParameters<DebugOverlayShader>(DebugPipeline, DrawParams);
					Context.CommandBuffer->Draw(3, 1, 0, 0);
				}
				else if (Object.Type == DebugRenderObjectType::Sphere)
				{
					static const uint SPHERE_SLICES = 32;  // around Y
					static const uint SPHERE_STACKS = 16;  // bottom->top

					Context.CommandBuffer->BindGraphicsPipeline(DebugPipeline);
					Context.BindGraphicsParameters<DebugOverlayShader>(DebugPipeline, DrawParams);
					Context.CommandBuffer->Draw(SPHERE_SLICES * SPHERE_STACKS * 6, 1, 0, 0);
				}
				else if (Object.Type == DebugRenderObjectType::Cone)
				{
					DrawParams.Constants.Value.Vertices[0] = Vector4(Object.Vertices[0], 1);

					static const uint CONE_SLICES = 32;

					Context.CommandBuffer->BindGraphicsPipeline(DebugPipeline);
					Context.BindGraphicsParameters<DebugOverlayShader>(DebugPipeline, DrawParams);
					Context.CommandBuffer->Draw(CONE_SLICES * 6, 1, 0, 0);
				}
				else if (Object.Type == DebugRenderObjectType::Cylinder)
				{
					DrawParams.Constants.Value.Vertices[0] = Vector4(Object.Vertices[0], 1);

					static const uint CYL_SLICES = 32;

					Context.CommandBuffer->BindGraphicsPipeline(DebugPipeline);
					Context.BindGraphicsParameters<DebugOverlayShader>(DebugPipeline, DrawParams);
					Context.CommandBuffer->Draw(CYL_SLICES * 2 * 6, 1, 0, 0);
				}
				else if (Object.Type == DebugRenderObjectType::Capsule)
				{
					DrawParams.Constants.Value.Vertices[0] = Vector4(Object.Vertices[0], 1);

					static const uint CAP_SLICES = 32;
					static const uint CAP_HEMI_STACKS = 8; // per hemisphere
					static const uint CAP_CYL_STACKS = 1; // just a band

					// capsule
					uint capHemiVerts = CAP_SLICES * CAP_HEMI_STACKS * 6;
					uint capCylVerts  = CAP_SLICES * 1 * 6;
					uint capsuleVerts = capHemiVerts * 2 + capCylVerts;

					Context.CommandBuffer->BindGraphicsPipeline(DebugPipeline);
					Context.BindGraphicsParameters<DebugOverlayShader>(DebugPipeline, DrawParams);
					Context.CommandBuffer->Draw(capsuleVerts, 1, 0, 0);
				}
				else if (Object.Type == DebugRenderObjectType::Arc)
				{
					DrawParams.Constants.Value.Vertices[0] = Vector4(Object.Vertices[0], Object.Vertices[1].X);

					static const uint ARC_SEGMENTS = 64;

					Context.CommandBuffer->BindGraphicsPipeline(DebugPipeline);
					Context.BindGraphicsParameters<DebugOverlayShader>(DebugPipeline, DrawParams);
					Context.CommandBuffer->Draw(ARC_SEGMENTS * 6, 1, 0, 0);
				}
				else if (Object.Type == DebugRenderObjectType::Mesh)
				{
					DrawParams.Constants.Value.MeshGeometry = Object.MeshGeometry;
					DrawParams.Constants.Value.GeometryPool = Context.Device->Resources->GetGeometryAddress();
					DrawParams.Constants.Value.MeshLOD = Object.MeshLOD;

					Context.CommandBuffer->BindGraphicsPipeline(DebugPipeline);
					Context.BindGraphicsParameters<DebugOverlayShader>(DebugPipeline, DrawParams);
					Context.CommandBuffer->Draw(Object.MeshTriangleCount * 3, 1, 0, 0);
				}
			}

			if (!IrradianceVolumeDraws.empty())
			{
				GraphicsPipeline* IrradiancePipeline = GetGraphicsPipeline<IrradianceVolumeVisualiseShader>(Context, IrradianceVolumeVisualiseShader::Permutation {}, IrradianceVolumeVisualiseShader::PipelinePermutation {});
				for (const IrradianceVolumeDraw& Draw : IrradianceVolumeDraws)
				{
					Context.CommandBuffer->BindGraphicsPipeline(IrradiancePipeline);
					Context.BindGraphicsParameters<IrradianceVolumeVisualiseShader>(IrradiancePipeline, Draw.Parameters);
					Context.CommandBuffer->Draw(Draw.VertexCount, 1, 0, 0);
				}
			}
		});
	}

	RenderGraphTextureRef DebugVisualisationPass(RenderGraph& Graph, const RenderView& View, SceneTextures& Textures, DeferredRenderContext& DeferredContext)
	{
		const bool VisualiseTiledLights = DeferredContext.VisualisationMode == EDeferredRenderVisualisationMode::TiledLights;

		if (VisualiseTiledLights && DeferredContext.LightTiles == -1)
		{
			Log::Error("Tiled light visualisation is unavailable while r.TiledLights is disabled");
			return Textures.FinalAfterTonemap;
		}

		iVector2 Size = View.RenderSize;

		TextureDesc2 ResultDesc;
		ResultDesc.Format = TextureFormat::R11G11B10F; // format to get less banding
		ResultDesc.Usage = TextureUsage::RenderTargetColor;
		ResultDesc.Width = (u32)Size.X;
		ResultDesc.Height = (u32)Size.Y;

		RenderGraphTextureRef Result = Graph.CreateTexture(ResultDesc, "VisualisationResult");

		RenderPassParameters Parameters;
		Parameters.ColorAttachments[0] = RenderPassAttachment{ AttachmentLoadOp::Clear, Result, {} };
		Parameters.ViewportSize = Size;

		RenderPassDependencies Dependencies(Graph.Allocator);

		struct ShaderParameters
		{
			enum
			{
				FLAG_NONE   = 0,
				FLAG_R_ONLY = 1,
				FLAG_G_ONLY = 2,
				FLAG_NORMAL = 4,
				FLAG_DEPTH  = 8,
			};

			iVector2 ViewportSize;
			u32 Flags;
		};

		std::vector<DebugVisualisationShader::Parameters> ImagesParams;
		ImagesParams.reserve(6);

		switch (DeferredContext.VisualisationMode)
		{
		case EDeferredRenderVisualisationMode::GBufferOverview:
			ImagesParams.push_back(DebugVisualisationShader::Parameters {});
			ImagesParams.push_back(DebugVisualisationShader::Parameters {});
			ImagesParams.push_back(DebugVisualisationShader::Parameters {});
			ImagesParams.push_back(DebugVisualisationShader::Parameters {});
			ImagesParams.push_back(DebugVisualisationShader::Parameters {});
			ImagesParams.push_back(DebugVisualisationShader::Parameters {});

			ImagesParams[0].Texture = Textures.MaterialDebug; // albedo
			ImagesParams[1].Texture = Textures.GBufferNormal;
			ImagesParams[2].Texture = Textures.GBufferDS;
			ImagesParams[3].Texture = Textures.GBufferRoughness;
			ImagesParams[4].Texture = Textures.Velocity;
			ImagesParams[5].Texture = Textures.FinalAfterTonemap;

			ImagesParams[0].Constants.Value.Flags = ShaderParameters::FLAG_NONE;
			ImagesParams[1].Constants.Value.Flags = ShaderParameters::FLAG_NORMAL;
			ImagesParams[2].Constants.Value.Flags = ShaderParameters::FLAG_DEPTH;
			ImagesParams[3].Constants.Value.Flags = ShaderParameters::FLAG_R_ONLY;
			ImagesParams[4].Constants.Value.Flags = ShaderParameters::FLAG_NONE;
			ImagesParams[5].Constants.Value.Flags = ShaderParameters::FLAG_NONE;

			ImagesParams[0].Texture.Aspect = TextureBindingFlags::AspectColour;
			ImagesParams[1].Texture.Aspect = TextureBindingFlags::AspectColour;
			ImagesParams[2].Texture.Aspect = TextureBindingFlags::AspectDepth;
			ImagesParams[3].Texture.Aspect = TextureBindingFlags::AspectColour;
			ImagesParams[4].Texture.Aspect = TextureBindingFlags::AspectColour;
			ImagesParams[5].Texture.Aspect = TextureBindingFlags::AspectColour;
			break;
		case EDeferredRenderVisualisationMode::GBufferAlbedo:
		case EDeferredRenderVisualisationMode::GBufferMetallic:
		case EDeferredRenderVisualisationMode::LightmapDensity:
		case EDeferredRenderVisualisationMode::LightmapDiffuse:
		case EDeferredRenderVisualisationMode::MaterialAO:
		case EDeferredRenderVisualisationMode::ShadingTiles:
		case EDeferredRenderVisualisationMode::MeshLODs:
		case EDeferredRenderVisualisationMode::MeshClusters:
			// written by the shading pass, see EShadingPassDebug
			ImagesParams.push_back(DebugVisualisationShader::Parameters {});
			ImagesParams[0].Texture = Textures.MaterialDebug;
			break;
		case EDeferredRenderVisualisationMode::GBufferNormal:
			ImagesParams.push_back(DebugVisualisationShader::Parameters {});
			ImagesParams[0].Texture = Textures.GBufferNormal;
			ImagesParams[0].Constants.Value.Flags = ShaderParameters::FLAG_NORMAL;
			break;
		case EDeferredRenderVisualisationMode::GBufferRoughness:
			ImagesParams.push_back(DebugVisualisationShader::Parameters {});
			ImagesParams[0].Constants.Value.Flags = ShaderParameters::FLAG_R_ONLY;
			ImagesParams[0].Texture = Textures.GBufferRoughness; // of the reflection lobe
			break;
		case EDeferredRenderVisualisationMode::GBufferDepth:
			ImagesParams.push_back(DebugVisualisationShader::Parameters {});
			ImagesParams[0].Constants.Value.Flags = ShaderParameters::FLAG_DEPTH;
			ImagesParams[0].Texture = Textures.GBufferDS;
			ImagesParams[0].Texture.Aspect = TextureBindingFlags::AspectDepth;
			break;
		case EDeferredRenderVisualisationMode::Velocity:
			ImagesParams.push_back(DebugVisualisationShader::Parameters {});
			ImagesParams[0].Texture = Textures.Velocity;
			break;
		case EDeferredRenderVisualisationMode::Reflections:
			ImagesParams.push_back(DebugVisualisationShader::Parameters {});
			ImagesParams[0].Texture = Textures.RTReflections;
			break;
		case EDeferredRenderVisualisationMode::RTGI:
			ImagesParams.push_back(DebugVisualisationShader::Parameters {});
			ImagesParams[0].Texture = Textures.RTGI;
			break;
		case EDeferredRenderVisualisationMode::RTGIReflection:
			ImagesParams.push_back(DebugVisualisationShader::Parameters {});
			ImagesParams[0].Texture = Textures.RTGIReflection != -1 ? Textures.RTGIReflection : Textures.RTGI;
			break;
		case EDeferredRenderVisualisationMode::VolumetricFog:
			ImagesParams.push_back(DebugVisualisationShader::Parameters {});
			ImagesParams[0].Texture = Textures.VolumetricFog;
			break;
		case EDeferredRenderVisualisationMode::TiledLights:
			if (DeferredContext.LightTiles == -1 || Graph.Scene->DebugFontAtlas == nullptr)
			{
				Log::Error("Tiled light visualisation requires the prepared tile buffer and debug font atlas");
				COLUMBUS_ASSERT_MESSAGE(false, "Missing tiled light visualisation resources");
				return Textures.FinalAfterTonemap;
			}
			ImagesParams.push_back(DebugVisualisationShader::Parameters {});
			ImagesParams[0].LightTiles     = DeferredContext.LightTiles;
			ImagesParams[0].Scene          = Graph.Scene->SceneBuffer;
			ImagesParams[0].FontAtlas      = Graph.RegisterExternalTexture(SPtr<Texture2>(Graph.Scene->DebugFontAtlas, [](Texture2*) {}), "ShaderDebugFontAtlas");
			break;
		default:
			ImagesParams.push_back(DebugVisualisationShader::Parameters {});
			ImagesParams[0].Texture = Textures.FinalAfterTonemap;
			break;
		}

		for (DebugVisualisationShader::Parameters& Params : ImagesParams)
		{
			Params.Constants.Value.ViewportSize = Size;
			Dependencies.Bind<DebugVisualisationShader>(Params);
		}

		Graph.AddPass("Debug Visualisation", RenderGraphPassType::Raster, Parameters, Dependencies, [ImagesParams, Size](RenderGraphContext& Context)
		{
			GraphicsPipeline* Pipeline = GetGraphicsPipeline<DebugVisualisationShader>(Context, { ImagesParams[0].LightTiles.Ref != -1 ? 1 : 0 }, {});

			Vector2 ViewportSize = ImagesParams.size() == 1 ? Size : Size / Vector2(3, 2);

			for (int i = 0; i < (int)ImagesParams.size(); i++)
			{
				DebugVisualisationShader::Parameters Params = ImagesParams[i];

				Vector2 CurrentPos;
				CurrentPos.X = (i % 3) * ViewportSize.X;
				CurrentPos.Y = (i / 3) * ViewportSize.Y;

				Context.CommandBuffer->SetViewport(CurrentPos.X, CurrentPos.Y, ViewportSize.X, ViewportSize.Y, 0, 1);
				Context.CommandBuffer->SetScissor((i32)CurrentPos.X, (i32)CurrentPos.Y, (i32)ViewportSize.X, (i32)ViewportSize.Y);

				Context.CommandBuffer->BindGraphicsPipeline(Pipeline);
				Context.BindGraphicsParameters<DebugVisualisationShader>(Pipeline, Params);
				Context.CommandBuffer->Draw(3, 1, 0, 0);
			}
		});

		return Result;
	}

	void ShowDebugStats(bool* Open)
	{
		const auto RightAlignText = [](const char* Text)
		{
			float region_width = ImGui::GetContentRegionAvail().x;
			float text_width = ImGui::CalcTextSize(Text).x;
			ImGui::SetCursorPosX(ImGui::GetCursorPosX() + region_width - text_width);
			ImGui::TextDisabled(Text);
		};

		// TODO: move to a proper place
		if (ImGui::Begin("Stats", Open))
		{
			ImGuiTableFlags flags = ImGuiTableFlags_Borders;

			for (const char* cpu_category : GetProfilerCategoryListCPU())
			{
				auto category = GetProfilerCategoryCPU(cpu_category);

				ImGui::Text(cpu_category);
				ImGui::SameLine();
				RightAlignText("CPU");
				if (ImGui::BeginTable(cpu_category, 2, flags))
				{
					for (auto counter : category)
					{
						ImGui::TableNextColumn(); ImGui::TextDisabled("%s", counter->Text);
						ImGui::TableNextColumn(); ImGui::Text("%.2fms", counter->LastTime);
					}
					ImGui::EndTable();
				}
			}

			for (const char* gpu_category : GetProfilerCategoryListGPU())
			{
				auto category = GetProfilerCategoryGPU(gpu_category);

				ImGui::Text(gpu_category);
				ImGui::SameLine();
				RightAlignText("GPU");
				if (ImGui::BeginTable(gpu_category, 2, flags))
				{
					for (auto counter : category)
					{
						ImGui::TableNextColumn(); ImGui::TextDisabled("%s", counter->Text);
						ImGui::TableNextColumn(); ImGui::Text("%.2fms", counter->LastTime);
					}
					ImGui::EndTable();
				}
			}

			for (const char* mem_category : GetProfilerCategoryListMemory())
			{
				auto category = GetProfilerCategoryMemory(mem_category);

				ImGui::Text(mem_category);
				ImGui::SameLine();
				RightAlignText("MEM");
				if (ImGui::BeginTable(mem_category, 2, flags))
				{
					for (auto counter : category)
					{
						double mem;
						const char* postfix = HumanizeBytes(counter->Memory, mem);

						ImGui::TableNextColumn(); ImGui::TextDisabled("%s", counter->Text);
						ImGui::TableNextColumn(); ImGui::Text("%.2f%s", mem, postfix);
					}
					ImGui::EndTable();
				}
			}

			for (const char* cnt_category : GetProfilerCategoryListCounting())
			{
				auto category = GetProfilerCategoryCounting(cnt_category);

				ImGui::Text(cnt_category);
				ImGui::SameLine();
				RightAlignText("COUNT");
				if (ImGui::BeginTable(cnt_category, 2, flags))
				{
					for (auto counter : category)
					{
						ImGui::TableNextColumn(); ImGui::TextDisabled("%s", counter->Text);
						ImGui::TableNextColumn(); ImGui::Text("%llu", (unsigned long long)counter->Count.load());
					}
					ImGui::EndTable();
				}
			}

		}
		ImGui::End();
	}

	void ShowLoadedAssets(bool* Open)
	{
		if (ImGui::Begin("Loaded Assets", Open))
		{
			auto& assets = AssetSystem::Get();

			// Create temporary vector for sorting
			struct AssetEntry
			{
				std::string_view Path;
				const AssetRecord* Data = nullptr;

				AssetEntry(std::string_view path, const AssetRecord* data)
					: Path(path), Data(data) {}
			};

			std::vector<AssetEntry> sortedAssets;
			sortedAssets.reserve(assets.LoadedAssets.size());

			// fill vector with assets
			for (const auto& [path, data] : assets.LoadedAssets)
			{
				sortedAssets.emplace_back(path, data.get());
			}

			if (ImGui::BeginTable("AssetsTable", 3,
				ImGuiTableFlags_RowBg |
				ImGuiTableFlags_Borders |
				ImGuiTableFlags_Sortable |
				ImGuiTableFlags_SortMulti))
			{
				ImGui::TableSetupColumn("Path", ImGuiTableColumnFlags_DefaultSort);
				ImGui::TableSetupColumn("Type", ImGuiTableColumnFlags_DefaultSort);
				ImGui::TableSetupColumn("RefCount", ImGuiTableColumnFlags_DefaultSort | ImGuiTableColumnFlags_PreferSortDescending);
				ImGui::TableHeadersRow();

				// Get sort specs
				if (ImGuiTableSortSpecs* sorts_specs = ImGui::TableGetSortSpecs())
				{
					std::sort(sortedAssets.begin(), sortedAssets.end(), [sorts_specs](const AssetEntry& a, const AssetEntry& b)
					{
						for (int n = 0; n < sorts_specs->SpecsCount; n++)
						{
							const ImGuiTableColumnSortSpecs* sort_spec = &sorts_specs->Specs[n];
							int delta = 0;
							switch (sort_spec->ColumnIndex)
							{
								case 0: // Path
									delta = a.Path.compare(b.Path);
									break;
								case 1: // Type
									delta = strcmp(a.Data->Type->Name, b.Data->Type->Name);
									break;
								case 2: // RefCount
									delta = a.Data->RefCount - b.Data->RefCount;
									break;
							}
							if (delta > 0)
								return sort_spec->SortDirection == ImGuiSortDirection_Ascending ? false : true;
							if (delta < 0)
								return sort_spec->SortDirection == ImGuiSortDirection_Ascending ? true : false;
						}
						return false;
					});
				}

				// Display sorted data
				for (const auto& entry : sortedAssets)
				{
					ImGui::TableNextRow();
					ImGui::TableNextColumn(); ImGui::TextUnformatted(entry.Path.data());
					ImGui::TableNextColumn(); ImGui::TextUnformatted(entry.Data && entry.Data->Type ? entry.Data->Type->Name : "Unknown");
					ImGui::TableNextColumn(); ImGui::Text("%d", entry.Data ? entry.Data->RefCount.load() : 0);
				}
				ImGui::EndTable();
			}
		}
		ImGui::End();
	}

	void ShowRenderGraphVisualiser(RenderGraph& Graph, bool* Open)
	{
		RenderGraphDebugInformation Info;
		Graph.GetDebugInformation(Info);

		// TODO: show how resource are used in passes
		// TODO: barriers/transitions
		if (ImGui::Begin("RenderGraph Viz", Open))
		{
			if (Info.Passes.empty())
			{
				ImGui::TextDisabled("No render passes to display.");
				ImGui::End();
				return;
			}

			const float margin = 5;
			const float vertical_size = 50;
			int num = (int)Info.Passes.size();

			const ImColor pass_colours[] = {
				ImColor(232, 92,  16, 255), // RenderGraphPassType::Raster
				ImColor(18, 204, 108, 255), // RenderGraphPassType::Compute
			};

			const ImColor pass_text_colours[] = {
				ImColor(255, 255, 255, 255), // RenderGraphPassType::Raster
				ImColor(18, 18, 18, 255), // RenderGraphPassType::Compute
			};

			const ImColor texture_colour(15, 150, 128, 255);
			const ImColor texture_text_colour(255, 255, 255, 255);
			const ImColor tooltip_header_colour(247, 217, 17, 255);

			const ImVec2 window_size = ImGui::GetContentRegionAvail();
			const ImVec2 pos = ImGui::GetCursorScreenPos();
			const ImVec2 rect_size = ImVec2((window_size.x - margin * (num-1)) / num, vertical_size);

			ImDrawList* draw_list = ImGui::GetWindowDrawList();

			ImVec2 current_line_pos = pos;
			ImVec2 current_pos = current_line_pos;
			for (const auto& Pass : Info.Passes)
			{
				const ImVec2 min = current_pos;
				const ImVec2 max = current_pos + rect_size;
				const ImVec2 middle = (min + max) / 2;
				draw_list->AddRectFilled(min, max, pass_colours[(int)Pass.Type]);

				bool hovered = ImGui::GetIO().MousePos.x > min.x && ImGui::GetIO().MousePos.y > min.y && ImGui::GetIO().MousePos.x < max.x && ImGui::GetIO().MousePos.y < max.y;

				if (hovered)
					ImGui::SetTooltip("%s\nId: %i\n", Pass.Name, Pass.Id);

				ImVec2 text_size = ImGui::CalcTextSize(Pass.Name);
				ImVec2 text_pos = middle - text_size / 2;
				draw_list->AddText(text_pos, pass_text_colours[(int)Pass.Type], Pass.Name);
				current_pos.x += rect_size.x + margin;
			}

			for (const auto& Texture : Info.Textures)
			{
				current_line_pos.y += vertical_size + margin;
				const ImVec2 min = ImVec2(Texture.FirstUsage * rect_size.x + Texture.FirstUsage * margin, 0) + current_line_pos;
				const ImVec2 max = ImVec2((Texture.LastUsage + 1) * rect_size.x + Texture.LastUsage * margin, vertical_size) + current_line_pos;
				const ImVec2 middle = (min + max) / 2;
				draw_list->AddRectFilled(min, max, texture_colour);

				bool hovered = ImGui::GetIO().MousePos.x > min.x && ImGui::GetIO().MousePos.y > min.y && ImGui::GetIO().MousePos.x < max.x && ImGui::GetIO().MousePos.y < max.y;

				if (hovered)
				{
					ImGui::BeginTooltip();
					ImGui::TextColored(tooltip_header_colour, "%s", Texture.DebugName.c_str());
					if (ImGui::BeginTable("tooltip", 2))
					{
						ImGui::TableNextColumn(); ImGui::TextDisabled("Id:");
						ImGui::TableNextColumn(); ImGui::Text("%i", Texture.Id);
						ImGui::TableNextColumn(); ImGui::TextDisabled("Type:");
						ImGui::TableNextColumn(); ImGui::Text("%s", TextureTypeToString(Texture.Desc.Type));
						ImGui::TableNextColumn(); ImGui::TextDisabled("Usage:");
						ImGui::TableNextColumn(); ImGui::Text("%s", TextureUsageToString(Texture.Desc.Usage));
						ImGui::TableNextColumn(); ImGui::TextDisabled("Format:");
						ImGui::TableNextColumn(); ImGui::Text("%s", TextureFormatGetInfo(Texture.Desc.Format).FriendlyName);
						ImGui::TableNextColumn(); ImGui::TextDisabled("Versions:");
						ImGui::TableNextColumn(); ImGui::Text("%i", Texture.Version + 1);
						ImGui::TableNextColumn(); ImGui::TextDisabled("Width:");
						ImGui::TableNextColumn(); ImGui::Text("%i", Texture.Desc.Width);
						ImGui::TableNextColumn(); ImGui::TextDisabled("Height:");
						ImGui::TableNextColumn(); ImGui::Text("%i", Texture.Desc.Height);
						ImGui::TableNextColumn(); ImGui::TextDisabled("Depth:");
						ImGui::TableNextColumn(); ImGui::Text("%i", Texture.Desc.Depth);

						double Size;
						const char* SizePostfix = HumanizeBytes(Texture.AllocatedSize, Size);

						ImGui::TableNextColumn(); ImGui::TextDisabled("Size:");
						ImGui::TableNextColumn(); ImGui::Text("%.1f %s", Size, SizePostfix);
						ImGui::EndTable();
					}
					ImGui::EndTooltip();
				}

				ImVec2 text_size = ImGui::CalcTextSize(Texture.DebugName.c_str());
				ImVec2 text_pos = middle - text_size / 2;
				draw_list->AddText(text_pos, texture_text_colour, Texture.DebugName.c_str());
			}
			current_line_pos.y += vertical_size + margin;

			ImGui::SetCursorScreenPos(current_line_pos);
		}
		ImGui::End();
	}
}
