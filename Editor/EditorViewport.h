#pragma once

// Viewport code shared by the editor's workspaces: the render settings popup, debug drawing of
// collision shapes, and HPreviewViewport, a private scene with its own render graph that asset
// editors render their preview into.

#include "Graphics/Camera.h"
#include "Graphics/GPUScene.h"
#include "Graphics/Mesh.h"
#include "Graphics/RenderGraph.h"
#include "Graphics/RenderPasses/RenderPasses.h"
#include "Physics/PhysicsShape.h"

#include "Lib/imgui/imgui.h"

#include <functional>
#include <span>
#include <unordered_map>
#include <vector>

namespace Columbus
{

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Shared viewport widgets and debug drawing

	// Button that opens a popup with the view's deferred renderer settings. True when a setting changed.
	bool DrawRenderSettingsPopupButton(const char* PopupId, RenderView& View);
	// The settings of that popup, for a menu or popup of one's own.
	bool DrawRenderSettingsContents(RenderView& View);
	// Display names, indexed by the deferred settings' VisualisationMode and GlobalIlluminationMode.
	std::span<const char* const> GetVisualisationModeNames();
	std::span<const char* const> GetGlobalIlluminationModeNames();

	// Draws a collision shape description as filled and wireframe debug geometry. Mesh is needed
	// for convex hull and triangle mesh shapes and may be null otherwise.
	void AddMeshCollisionPreview(DebugRender& Debug, const HCollisionShapeDesc& Shape, Mesh2* Mesh, const Vector4& FillColour, const Vector4& WireColour, const Matrix& ParentTransform = Matrix(1));

	// Two centred lines of text over the last drawn item, for an empty preview area.
	void DrawPreviewEmptyHint(const char* Title, const char* Hint);

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Orbit camera

	// Unit direction from yaw/pitch in degrees: yaw 0 looks along +Z, positive pitch looks up.
	Vector3 PreviewDirectionFromAngles(float YawDegrees, float PitchDegrees);

	void ConfigureOrbitCamera(Camera& Cam, const Vector3& Target, float YawDegrees, float PitchDegrees, float Distance, float AspectRatio, float NearPlane, float FarPlane);

	// Orbit state of a preview camera, changed by right-drag and the mouse wheel over the preview image.
	struct HPreviewOrbit
	{
		float Yaw      = 35.0f;
		float Pitch    = -25.0f;
		float Distance = 3.0f;

		float MinPitch    = -80.0f;
		float MaxPitch    = 45.0f;
		float MinDistance = 0.75f;
		float MaxDistance = 64.0f;
		float ZoomStep    = 0.2f;
	};

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Preview viewport

	// A mesh added to a preview scene. Its primitives draw their default materials, which are
	// shared with every other scene through GPUResources, so edits to them show here too;
	// primitives without one use the viewport's default material.
	struct HPreviewMeshInstance
	{
		Mesh2*                Mesh = nullptr;
		HStableMeshInstanceId Handle;

		std::vector<HGPUMaterial> PrimitiveMaterials; // one per primitive, as used by the instance
		Matrix                    Transform = Matrix(1);
	};

	// Private GPU scene, render graph and renderer context for an asset preview. It is created
	// lazily by Initialise and owns everything added to it: call Destroy before the device goes away.
	//
	// Per frame: BeginFrame, then SetOrbitCamera, then Render. Draw the result with
	// DrawPreviewImage, which also records the size for the next frame.
	struct HPreviewViewport
	{
		using GraphBuilderFn = std::function<RenderGraphTextureRef(RenderGraph& Graph, RenderView& View, DeferredRenderContext& Context)>;

		SPtr<GPUScene>              Scene;
		UPtr<RenderGraph>           Graph;
		UPtr<DeferredRenderContext> DeferredContext;

		RenderView    View;
		HPreviewOrbit Orbit;

		// The camera as configured, without the renderer's projection jitter that View.CameraCur
		// receives; use it for overlays. Copied into View.CameraCur by SetOrbitCamera.
		Camera ViewCamera;

		// Builds the frame's graph, including the scene upload, and returns the image to show.
		// Empty: the deferred renderer.
		GraphBuilderFn BuildGraph;

		bool bShowSky = true;

		// When set, Render also copies its image into this buffer (see ReadbackTexturePass).
		Buffer* ReadbackBuffer = nullptr;

		// Optional directional key light, added by AddKeyLight and aimed by LightYaw/LightPitch.
		float          LightYaw   = -50.0f;
		float          LightPitch = -50.0f;
		GPULight       KeyLight;
		HStableLightId KeyLightHandle;

		// Optional fallback material in GPUResources, added by AddDefaultMaterial and owned by the viewport.
		HGPUMaterial DefaultMaterial;

		// Last rendered image. It belongs to the graph and stays valid until the next Render.
		Texture2* Texture       = nullptr;
		iVector2  RequestedSize = iVector2(960, 540);
		iVector2  RenderedSize  = iVector2(0, 0);

	public:
		bool IsInitialised() const { return Scene != nullptr; }

		void Initialise(SPtr<DeviceVulkan> Device);
		void Destroy();

		// Moves From's scene, graph, renderer context, graph builder, key light and default material
		// here, leaving From uninitialised; the camera, orbit, light angles and settings stay with each.
		// Documents of one workspace share a renderer this way. Remove From's content from the scene first.
		void TakeRenderer(HPreviewViewport& From);

		void AddKeyLight();
		void AddDefaultMaterial(const Vector4& Albedo, float Roughness, float Metallic = 0.0f);

		// Size, sky, key light and debug drawing for a new frame; the previous camera becomes CameraPrev.
		void BeginFrame();

		// Points ViewCamera at Target from the orbit angles and distance, and makes it the view's camera.
		void SetOrbitCamera(const Vector3& Target, float NearPlane, float FarPlane);

		VkSemaphore Render(VkSemaphore WaitSemaphore);

		HPreviewMeshInstance AddMesh(Mesh2& Mesh, std::span<const Matrix> SkinMatrices = {}, std::span<const float> MorphWeights = {}, const Matrix& Transform = Matrix(1));
		void                 UpdateMesh(const HPreviewMeshInstance& Instance, std::span<const Matrix> SkinMatrices = {}, std::span<const float> MorphWeights = {});
		void                 RemoveMesh(HPreviewMeshInstance& Instance);
	};

	struct HPreviewImageResult
	{
		bool   bDrawn   = false;
		bool   bHovered = false;
		ImVec2 Min;
		ImVec2 Max;
	};

	// Fills the available region with the preview's last image and records the region as the
	// size to render next. Right-drag orbits and the mouse wheel zooms while hovered. Without an
	// image, or when bHasContent is false, shows the empty hint instead.
	HPreviewImageResult DrawPreviewImage(HPreviewViewport& Preview, const char* EmptyTitle, const char* EmptyHint, bool bHasContent = true);

	// Sky toggle, render settings popup and key light angles, continuing the current line: call
	// it after ImGui::SameLine.
	// "Lighting" dropdown: sky, light direction and render settings of the preview.
	void DrawPreviewLightingControls(HPreviewViewport& Preview, const char* RenderPopupId);

	// The child window a preview image fills (no padding, darkest surface). Call ImGui::EndChild either way.
	bool BeginPreviewPanel(const char* Id);
	// Tools floating over the preview panel's top left (or right) corner, after DrawPreviewImage.
	// Call EndPreviewOverlay either way.
	bool BeginPreviewOverlay(const char* Id, bool bRight = false);
	void EndPreviewOverlay();

}
