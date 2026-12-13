#include "Editor/EditorViewport.h"

#include "Core/CVar.h"
#include "Graphics/UIIcons.h"
#include "Graphics/DebugUI.h"
#include "Editor/CommonUI.h"

#include <BulletCollision/CollisionShapes/btConvexHullShape.h>
#include <BulletCollision/CollisionShapes/btShapeHull.h>

extern ConsoleVariable<bool>  CVar_DebugOverlayIrradiance;
extern ConsoleVariable<float> CVar_DebugOverlayIrradianceSize;
extern ConsoleVariable<bool>  CVar_DebugOverlayReflectionCaptures;
extern ConsoleVariable<float> CVar_DebugReflectionCaptureBallRoughness;

namespace Columbus
{

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Shared viewport widgets and debug drawing

	// In the order of the visualisation mode enum
	static const char* const GVisualisationModes[] =
	{
		"Lit",
		"GBuffer Overview",
		"Albedo",
		"Normals",
		"Roughness",
		"Metallic",
		"Depth",
		"Velocity",
		"Lighting Only",
		"Shadows",
		"Reflections",
		"RTGI",
		"Radiance Cache",
		"Volumetric Fog",
		"Tiled Lights",
		"Lightmap Density",
		"Lightmap Diffuse",
	};

	static const char* const GGlobalIlluminationModes[] = { "None", "RTGI", "Irradiance Volumes" };

	std::span<const char* const> GetVisualisationModeNames()
	{
		return GVisualisationModes;
	}

	std::span<const char* const> GetGlobalIlluminationModeNames()
	{
		return GGlobalIlluminationModes;
	}

	bool DrawRenderSettingsPopupButton(const char* PopupId, RenderView& View)
	{
		bool Changed = false;
		if (ImGui::Button(ICON_SLIDERS " Render"))
			ImGui::OpenPopup(PopupId);

		if (ImGui::BeginPopup(PopupId))
		{
			Changed = DrawRenderSettingsContents(View);
			ImGui::EndPopup();
		}

		return Changed;
	}

	bool DrawRenderSettingsContents(RenderView& View)
	{
		bool Changed = false;
		{
			auto& Settings = View.DeferredSettings;
			ImGui::PushItemWidth(170.0f);
			Changed |= ImGui::Combo("GI Mode", (int*)&Settings.GlobalIlluminationMode, GGlobalIlluminationModes, (int)std::size(GGlobalIlluminationModes));
			Changed |= ImGui::Combo("Visualisation", (int*)&Settings.VisualisationMode, GVisualisationModes, (int)std::size(GVisualisationModes));
			ImGui::Separator();
			{
				bool bShowIrradianceProbes = CVar_DebugOverlayIrradiance.GetValue();
				if (ImGui::Checkbox("IV Probe Visualisation", &bShowIrradianceProbes))
				{
					CVar_DebugOverlayIrradiance.SetValue(bShowIrradianceProbes);
				}

				float IrradianceProbeSize = CVar_DebugOverlayIrradianceSize.GetValue();
				ImGui::SetNextItemWidth(160.0f);
				if (ImGui::SliderFloat("IV Probe Size", &IrradianceProbeSize, 0.25f, 4.0f, "%.2f"))
				{
					CVar_DebugOverlayIrradianceSize.SetValue(IrradianceProbeSize);
				}

				bool bShowReflectionCaptureBalls = CVar_DebugOverlayReflectionCaptures.GetValue();
				if (ImGui::Checkbox("Reflection Capture Balls", &bShowReflectionCaptureBalls))
				{
					CVar_DebugOverlayReflectionCaptures.SetValue(bShowReflectionCaptureBalls);
				}

				float ReflectionCaptureBallRoughness = CVar_DebugReflectionCaptureBallRoughness.GetValue();
				ImGui::SetNextItemWidth(160.0f);
				if (ImGui::SliderFloat("Reflection Capture Ball Roughness", &ReflectionCaptureBallRoughness, 0.0f, 1.0f, "%.2f"))
				{
					CVar_DebugReflectionCaptureBallRoughness.SetValue(ReflectionCaptureBallRoughness);
				}
			}
			ImGui::Separator();
			Changed |= ImGui::Checkbox("TAA", &Settings.ApplyTAA);
			Changed |= ImGui::Checkbox("FSR1", &Settings.ApplyFSR1);
			Changed |= ImGui::Checkbox("FSR1 Sharpen", &Settings.ApplyFSR1Sharpening);
			Changed |= ImGui::SliderFloat("Render Scale", &Settings.RenderResolution, 0.25f, 1.0f, "%.2f");
			Changed |= ImGui::SliderFloat("Sharpening", &Settings.FSR1Sharpening, 0.0f, 2.0f, "%.2f");
			ImGui::Separator();
			Changed |= ImGui::Checkbox("Reflections Resolve", &Settings.RTReflectionsResolve);
			Changed |= ImGui::Checkbox("Reflections Temporal", &Settings.RTReflectionsTemporal);
			Changed |= ImGui::Checkbox("Reflections Radiance Cache", &Settings.RTReflectionsUseRadianceCache);
			Changed |= ImGui::SliderInt("Reflections Max Samples", &Settings.RTReflectionsTemporalMaxSamples, 1, 64);
			ImGui::Separator();
			Changed |= ImGui::Checkbox("RTGI Denoise", &Settings.RTGIUseDenoiser);
			Changed |= ImGui::Checkbox("RTGI Radiance Cache", &Settings.RTGIUseRadianceCache);
			Changed |= ImGui::SliderFloat("RTGI Diffuse Boost", &Settings.RTGIDiffuseBoost, 1.0f, 5.0f, "%.2f");
			Changed |= ImGui::SliderInt("RTGI Downsample", &Settings.RTGIDownsampleFactor, 1, 4);
			ImGui::PopItemWidth();
		}

		return Changed;
	}

	void AddMeshCollisionPreview(DebugRender& Debug, const HCollisionShapeDesc& Shape, Mesh2* Mesh, const Vector4& FillColour, const Vector4& WireColour, const Matrix& ParentTransform)
	{
		Transform LocalTransform = Shape.LocalTransform;
		LocalTransform.Update();
		const Matrix ShapeTransform = ParentTransform * LocalTransform.GetMatrix();

		auto AddConvexHullPreview = [&](const Matrix& Transform)
		{
			if (Mesh == nullptr)
				return;

			std::vector<float> AllPoints;
			Physics::CombineAllPointsFromMesh(Mesh, AllPoints);
			if (AllPoints.empty())
				return;

			btConvexHullShape TmpHull(AllPoints.data(), (int)(AllPoints.size() / 3), sizeof(float) * 3);
			TmpHull.setMargin(0.0f);

			btShapeHull Hull(&TmpHull);
			if (!Hull.buildHull(0.0f))
				return;

			const btVector3* Vertices = Hull.getVertexPointer();
			const unsigned int* Indices = Hull.getIndexPointer();
			const int NumTriangles = Hull.numTriangles();
			const auto TransformPoint = [&](const btVector3& P) -> Vector3
			{
				return (Transform * Vector4(P.getX(), P.getY(), P.getZ(), 1.0f)).XYZ();
			};

			for (int TriIndex = 0; TriIndex < NumTriangles; TriIndex++)
			{
				const btVector3& A = Vertices[Indices[TriIndex * 3 + 0]];
				const btVector3& B = Vertices[Indices[TriIndex * 3 + 1]];
				const btVector3& C = Vertices[Indices[TriIndex * 3 + 2]];
				const Vector3 TA = TransformPoint(A);
				const Vector3 TB = TransformPoint(B);
				const Vector3 TC = TransformPoint(C);

				Debug.AddTri(TA, TB, TC, WireColour, true);
			}
		};

		switch (Shape.Type)
		{
		case ECollisionShape::None:
			break;
		case ECollisionShape::Box:
			{
				Transform BoxTransform = Shape.LocalTransform;
				BoxTransform.Scale = BoxTransform.Scale * Shape.Size;
				BoxTransform.Update();
				const Matrix WorldTransform = ParentTransform * BoxTransform.GetMatrix();
				Debug.AddBox(WorldTransform, FillColour);
				Debug.AddBox(WorldTransform, WireColour, true);
			}
			break;
		case ECollisionShape::Sphere:
			{
				Transform SphereTransform = Shape.LocalTransform;
				SphereTransform.Scale = SphereTransform.Scale * Vector3(Shape.Radius);
				SphereTransform.Update();
				const Matrix WorldTransform = ParentTransform * SphereTransform.GetMatrix();
				Debug.AddSphere(WorldTransform, FillColour);
				Debug.AddSphere(WorldTransform, WireColour, true);
			}
			break;
		case ECollisionShape::Capsule:
			Debug.AddCapsule(ShapeTransform, Shape.Radius, Shape.Height, FillColour);
			Debug.AddCapsule(ShapeTransform, Shape.Radius, Shape.Height, WireColour, true);
			break;
		case ECollisionShape::Cone:
			Debug.AddCone(ShapeTransform, Shape.Radius, Shape.Height, FillColour);
			Debug.AddCone(ShapeTransform, Shape.Radius, Shape.Height, WireColour, true);
			break;
		case ECollisionShape::Cylinder:
			Debug.AddCylinder(ShapeTransform, Shape.Radius, Shape.Height, FillColour);
			Debug.AddCylinder(ShapeTransform, Shape.Radius, Shape.Height, WireColour, true);
			break;
		case ECollisionShape::ConvexHull:
			AddConvexHullPreview(ShapeTransform);
			break;
		case ECollisionShape::TriMesh:
			if (Mesh != nullptr)
			{
				for (const MeshPrimitive& Primitive : Mesh->Primitives)
				{
					if (Primitive.GPU.Vertices && Primitive.GPU.Indices && Primitive.GPU.IndicesCount > 0)
						Debug.AddMesh(ShapeTransform, Primitive.GPU.Vertices, Primitive.GPU.Indices, Primitive.GPU.IndicesCount, WireColour, true);
				}
			}
			break;
		case ECollisionShape::Compound:
			for (const HCollisionShapeDesc& Child : Shape.ChildShapes)
				AddMeshCollisionPreview(Debug, Child, Mesh, FillColour, WireColour, ShapeTransform);
			break;
		}
	}

	void DrawPreviewEmptyHint(const char* Title, const char* Hint)
	{
		const ImVec2 Min = ImGui::GetItemRectMin();
		const ImVec2 Max = ImGui::GetItemRectMax();
		const ImVec2 Center((Min.x + Max.x) * 0.5f, (Min.y + Max.y) * 0.5f);

		const ImVec2 TitleSize = ImGui::CalcTextSize(Title);
		const ImVec2 HintSize  = ImGui::CalcTextSize(Hint);

		ImDrawList* DrawList = ImGui::GetWindowDrawList();
		DrawList->AddText(ImVec2(Center.x - TitleSize.x * 0.5f, Center.y - TitleSize.y), ImGui::GetColorU32(DebugUI::GetTheme().TextDim), Title);
		DrawList->AddText(ImVec2(Center.x - HintSize.x * 0.5f, Center.y + 4.0f), ImGui::GetColorU32(DebugUI::GetTheme().TextFaint), Hint);
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Orbit camera

	Vector3 PreviewDirectionFromAngles(float YawDegrees, float PitchDegrees)
	{
		const float Pitch = Math::Radians(PitchDegrees);
		const float Yaw   = Math::Radians(YawDegrees);

		Vector3 Direction;
		Direction.X = Math::Cos(Pitch) * Math::Sin(Yaw);
		Direction.Y = Math::Sin(Pitch);
		Direction.Z = Math::Cos(Pitch) * Math::Cos(Yaw);
		return Direction.Normalized();
	}

	void ConfigureOrbitCamera(Camera& Cam, const Vector3& Target, float YawDegrees, float PitchDegrees, float Distance, float AspectRatio, float NearPlane, float FarPlane)
	{
		const Vector3 Direction = PreviewDirectionFromAngles(YawDegrees, PitchDegrees);

		Cam.Pos = Target - Direction * Distance;
		Cam.Rot = Vector3(-PitchDegrees, YawDegrees + 180.0f, 0.0f);
		Cam.SetTarget(Target);
		Cam.Perspective(50.0f, AspectRatio, NearPlane, FarPlane);
		Cam.Update();
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Preview viewport

	void HPreviewViewport::Initialise(SPtr<DeviceVulkan> Device)
	{
		if (IsInitialised())
		{
			return;
		}

		Scene = SPtr<GPUScene>(GPUScene::CreateGPUScene(Device), [Device](GPUScene* SceneToDestroy)
		{
			GPUScene::DestroyGPUScene(SceneToDestroy, Device);
		});

		Graph           = std::make_unique<RenderGraph>(Device, Scene);
		DeferredContext = std::make_unique<DeferredRenderContext>(Device);

		Scene->VolumetricFog = {};
		Scene->Sky           = View.EffectsSettings.Sky;
	}

	void HPreviewViewport::Destroy()
	{
		Texture = nullptr;
		Graph.reset();
		DeferredContext.reset();
		Scene.reset();

		TextureBindings.clear();
		KeyLight        = {};
		KeyLightHandle  = {};
		DefaultMaterial = {};
	}

	void HPreviewViewport::AddKeyLight()
	{
		KeyLight           = {};
		KeyLight.Type      = LightType::Directional;
		KeyLight.Direction = Vector4(-0.4f, -0.9f, -0.25f, 0.0f);
		KeyLight.Color     = Vector4(6.0f, 5.8f, 5.6f, 1.0f);
		KeyLight.Range     = 1000.0f;

		KeyLightHandle      = Scene->AddLight(KeyLight);
		Scene->SunDirection = KeyLight.Direction;
	}

	void HPreviewViewport::AddDefaultMaterial(const Vector4& Albedo, float Roughness, float Metallic)
	{
		Material Fallback;
		Fallback.AlbedoFactor = Albedo;
		Fallback.Roughness    = Roughness;
		Fallback.Metallic     = Metallic;

		DefaultMaterial = Scene->Materials.Add(Fallback);
		if (Material* AddedMaterial = Scene->Materials.Get(DefaultMaterial))
		{
			AddedMaterial->StableId = DefaultMaterial;
		}
	}

	void HPreviewViewport::BeginFrame()
	{
		RequestedSize   = iVector2(Math::Max(RequestedSize.X, 64), Math::Max(RequestedSize.Y, 64));
		View.OutputSize = RequestedSize;
		View.RenderSize = RequestedSize;
		View.CameraPrev = View.CameraCur;
		View.DebugRender.Clear();

		View.EffectsSettings.VolumetricFog = {};
		View.EffectsSettings.Sky           = HSkySettings{};
		if (!bShowSky)
		{
			View.EffectsSettings.Sky.SunIlluminance   = 0.0f;
			View.EffectsSettings.Sky.MoonIlluminance  = 0.0f;
			View.EffectsSettings.Sky.SpaceIlluminance = 0.0f;
			View.EffectsSettings.Sky.StarsBrightness  = 0.0f;
		}

		Scene->Sky           = View.EffectsSettings.Sky;
		Scene->VolumetricFog = {};

		if (Scene->Lights.IsValid(KeyLightHandle))
		{
			const Vector3 LightDirection = -PreviewDirectionFromAngles(LightYaw, LightPitch);
			KeyLight.Direction = Vector4(LightDirection, 0.0f);

			Scene->UpdateLight(KeyLightHandle, KeyLight);
			Scene->SunDirection = KeyLight.Direction;
		}
	}

	void HPreviewViewport::SetOrbitCamera(const Vector3& Target, float NearPlane, float FarPlane)
	{
		const float AspectRatio = RequestedSize.X / (float)RequestedSize.Y;

		ConfigureOrbitCamera(ViewCamera, Target, Orbit.Yaw, Orbit.Pitch, Orbit.Distance, AspectRatio, NearPlane, FarPlane);
		View.CameraCur = ViewCamera;
	}

	static RenderGraphTextureRef BuildDeferredPreviewGraph(RenderGraph& Graph, RenderView& View, DeferredRenderContext& Context)
	{
		PrepareDeferredView(View);
		UploadGPUSceneRG(Graph, View, &Context);
		return RenderDeferred(Graph, View, Context);
	}

	// The image is shown by the UI pass in the same frame: leave it in the general layout.
	static void AddPreviewImageTransition(RenderGraph& Graph, RenderGraphTextureRef Texture)
	{
		RenderPassParameters   Parameters;
		RenderPassDependencies Dependencies(Graph.Allocator);
		Dependencies.Read(Texture, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);

		Graph.AddPass("TransitionPreviewImage", RenderGraphPassType::Compute, Parameters, Dependencies, [Texture](RenderGraphContext& Context)
		{
			Context.CommandBuffer->TransitionImageLayout(Context.GetRenderGraphTexture(Texture).get(), VK_IMAGE_LAYOUT_GENERAL);
		});
	}

	VkSemaphore HPreviewViewport::Render(VkSemaphore WaitSemaphore)
	{
		if (!IsInitialised())
		{
			return WaitSemaphore;
		}

		Graph->Clear();

		const RenderGraphTextureRef Output = BuildGraph ? BuildGraph(*Graph, View, *DeferredContext) : BuildDeferredPreviewGraph(*Graph, View, *DeferredContext);
		AddPreviewImageTransition(*Graph, Output);

		RenderGraphExecuteParameters Parameters;
		Parameters.DefaultViewportSize = View.OutputSize;
		Parameters.WaitSemaphore       = WaitSemaphore;

		const RenderGraphExecuteResults Results = Graph->Execute(Parameters);

		Texture      = Graph->GetTextureAfterExecution(Output);
		RenderedSize = View.OutputSize;
		return Results.FinishSemaphore;
	}

	HStableTextureId HPreviewViewport::AcquireTexture(Texture2* TextureToBind)
	{
		if (TextureToBind == nullptr)
		{
			return {};
		}

		HTextureBinding& Binding = TextureBindings[TextureToBind];
		if (Binding.RefCount == 0)
		{
			Binding.Handle = Scene->Textures.Add(TextureToBind);
		}

		Binding.RefCount++;
		return Binding.Handle;
	}

	void HPreviewViewport::ReleaseTexture(Texture2* TextureToRelease)
	{
		if (TextureToRelease == nullptr)
		{
			return;
		}

		const auto It = TextureBindings.find(TextureToRelease);
		if (It == TextureBindings.end())
		{
			COLUMBUS_ASSERT_MESSAGE(false, "Releasing a texture that is not bound to the preview scene");
			return;
		}

		It->second.RefCount--;
		if (It->second.RefCount <= 0)
		{
			Scene->Textures.Remove(It->second.Handle);
			TextureBindings.erase(It);
		}
	}

	HPreviewMeshInstance HPreviewViewport::AddMesh(Mesh2& Mesh, std::span<const Matrix> SkinMatrices, std::span<const float> MorphWeights)
	{
		HPreviewMeshInstance Instance;
		Instance.Mesh = &Mesh;

		// Primitives sharing a source material share its preview copy.
		std::unordered_map<Material*, HStableMaterialId> CopiedMaterials;

		const auto AcquireInstanceTexture = [this, &Instance](Texture2* TextureToBind) -> HStableTextureId
		{
			if (TextureToBind == nullptr)
			{
				return {};
			}

			Instance.BoundTextures.push_back(TextureToBind);
			return AcquireTexture(TextureToBind);
		};

		const auto GetPrimitiveMaterial = [&](AssetRef<Material>& MaterialRef) -> HStableMaterialId
		{
			if (!MaterialRef.IsValid())
			{
				return DefaultMaterial;
			}

			Material* SourceMaterial = MaterialRef.Get();
			if (const auto It = CopiedMaterials.find(SourceMaterial); It != CopiedMaterials.end())
			{
				return It->second;
			}

			Material PreviewMaterial = *SourceMaterial;
			PreviewMaterial.AlbedoId   = AcquireInstanceTexture(PreviewMaterial.Albedo.Get());
			PreviewMaterial.NormalId   = AcquireInstanceTexture(PreviewMaterial.Normal.Get());
			PreviewMaterial.OrmId      = AcquireInstanceTexture(PreviewMaterial.Orm.Get());
			PreviewMaterial.EmissiveId = AcquireInstanceTexture(PreviewMaterial.Emissive.Get());

			const HStableMaterialId Handle = Scene->Materials.Add(PreviewMaterial);
			if (Material* AddedMaterial = Scene->Materials.Get(Handle))
			{
				AddedMaterial->StableId = Handle;
			}

			Instance.OwnedMaterials.push_back(Handle);
			CopiedMaterials[SourceMaterial] = Handle;
			return Handle;
		};

		Instance.PrimitiveMaterials.reserve(Mesh.Primitives.size());
		for (MeshPrimitive& Primitive : Mesh.Primitives)
		{
			COLUMBUS_ASSERT(Primitive.GPU.Vertices != nullptr);
			COLUMBUS_ASSERT(Primitive.GPU.Indices != nullptr);

			Instance.PrimitiveMaterials.push_back(GetPrimitiveMaterial(Primitive.DefaultMaterial));
		}

		if (!Mesh.Primitives.empty())
		{
			Instance.Handle = Scene->AddMeshInstance(Mesh, GPUSceneMeshInstanceState{
				.Transform    = Matrix(1),
				.Materials    = Instance.PrimitiveMaterials,
				.SkinMatrices = SkinMatrices,
				.MorphWeights = MorphWeights,
			});
		}

		return Instance;
	}

	void HPreviewViewport::UpdateMesh(const HPreviewMeshInstance& Instance, std::span<const Matrix> SkinMatrices, std::span<const float> MorphWeights)
	{
		if (!Scene->IsMeshInstanceValid(Instance.Handle))
		{
			return;
		}

		Scene->UpdateMeshInstance(Instance.Handle, GPUSceneMeshInstanceState{
			.Transform    = Matrix(1),
			.Materials    = Instance.PrimitiveMaterials,
			.SkinMatrices = SkinMatrices,
			.MorphWeights = MorphWeights,
		});
	}

	void HPreviewViewport::RemoveMesh(HPreviewMeshInstance& Instance)
	{
		if (Scene != nullptr)
		{
			if (Scene->IsMeshInstanceValid(Instance.Handle))
			{
				Scene->RemoveMeshInstance(Instance.Handle);
			}

			for (HStableMaterialId Handle : Instance.OwnedMaterials)
			{
				Scene->Materials.Remove(Handle);
			}

			for (Texture2* BoundTexture : Instance.BoundTextures)
			{
				ReleaseTexture(BoundTexture);
			}
		}

		Instance = {};
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Preview widgets

	HPreviewImageResult DrawPreviewImage(HPreviewViewport& Preview, const char* EmptyTitle, const char* EmptyHint, bool bHasContent)
	{
		HPreviewImageResult Result;

		const ImVec2 PreviewArea = ImGui::GetContentRegionAvail();
		Preview.RequestedSize = iVector2(Math::Max((int)PreviewArea.x, 64), Math::Max((int)PreviewArea.y, 64));

		if (!bHasContent || Preview.Texture == nullptr)
		{
			ImGui::Dummy(PreviewArea);
			DrawPreviewEmptyHint(EmptyTitle, EmptyHint);
			return Result;
		}

		DebugUI::TextureWidgetSettings Settings;
		Settings.ForceOpaqueAlpha = true;
		DebugUI::TextureWidget(Preview.Texture, Vector2(PreviewArea.x, PreviewArea.y), Settings);

		Result.bDrawn   = true;
		Result.Min      = ImGui::GetItemRectMin();
		Result.Max      = ImGui::GetItemRectMax();
		Result.bHovered = ImGui::IsMouseHoveringRect(Result.Min, Result.Max) && ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows);

		HPreviewOrbit& Orbit = Preview.Orbit;
		if (Result.bHovered && ImGui::IsMouseDragging(ImGuiMouseButton_Right))
		{
			const ImVec2 Delta = ImGui::GetIO().MouseDelta;
			Orbit.Yaw  -= Delta.x * 0.35f;
			Orbit.Pitch = Math::Clamp(Orbit.Pitch - Delta.y * 0.20f, Orbit.MinPitch, Orbit.MaxPitch);
		}

		if (Result.bHovered && ImGui::GetIO().MouseWheel != 0.0f)
		{
			Orbit.Distance = Math::Clamp(Orbit.Distance - ImGui::GetIO().MouseWheel * Orbit.ZoomStep, Orbit.MinDistance, Orbit.MaxDistance);
		}

		return Result;
	}

	void DrawPreviewLightingControls(HPreviewViewport& Preview, const char* RenderPopupId)
	{
		if (Editor::BeginDropdown(RenderPopupId, ICON_SUN, "Lighting", "Preview lighting and render settings"))
		{
			Editor::MenuSection("Lighting");
			ImGui::PushItemFlag(ImGuiItemFlags_AutoClosePopups, false);
			if (Editor::MenuItem(nullptr, "Sky", nullptr, Preview.bShowSky))
				Preview.bShowSky = !Preview.bShowSky;
			ImGui::PopItemFlag();
			ImGui::PushItemWidth(150.0f);
			ImGui::SliderFloat("Light Yaw", &Preview.LightYaw, -180.0f, 180.0f, "%.0f\xC2\xB0");
			ImGui::SliderFloat("Light Pitch", &Preview.LightPitch, -89.0f, 89.0f, "%.0f\xC2\xB0");
			ImGui::PopItemWidth();
			ImGui::Separator();
			if (Editor::BeginMenu(ICON_SLIDERS, "Render Settings"))
			{
				DrawRenderSettingsContents(Preview.View);
				ImGui::EndMenu();
			}
			Editor::EndDropdown();
		}
	}

	bool BeginPreviewPanel(const char* Id)
	{
		ImGui::PushStyleColor(ImGuiCol_ChildBg, DebugUI::GetTheme().Background);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
		ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 6.0f);
		const bool bVisible = ImGui::BeginChild(Id, ImVec2(0.0f, 0.0f), ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
		ImGui::PopStyleVar(2);
		ImGui::PopStyleColor();
		return bVisible;
	}

	bool BeginPreviewOverlay(const char* Id, bool bRight)
	{
		const ImVec2 Pos = ImGui::GetWindowPos();
		const ImVec2 Size = ImGui::GetWindowSize();
		return Editor::BeginOverlayPanel(Id, bRight ? ImVec2(Pos.x + Size.x - 10.0f, Pos.y + 10.0f) : ImVec2(Pos.x + 10.0f, Pos.y + 10.0f),
			bRight ? ImVec2(1.0f, 0.0f) : ImVec2(0.0f, 0.0f));
	}

	void EndPreviewOverlay()
	{
		Editor::EndOverlayPanel();
	}

}
