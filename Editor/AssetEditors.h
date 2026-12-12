#pragma once

// Asset editor workspaces: texture, mesh, material, animation and particle system. Each editor
// keeps its state in a struct owned by its registered workspace; the world previews render through
// HPreviewViewport (State.Preview.Render once per frame after the matching Update*Preview).

#include "Editor/EditorViewport.h"

#include "Animation/AnimClip.h"
#include "Animation/AnimationRuntime.h"
#include "Graphics/Particles/ParticleEmitterCPU.h"
#include "Graphics/World.h"

#include <string>
#include <vector>

namespace Columbus
{

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Texture editor

	struct HTextureEditorState
	{
		Texture2*   CurrentTexture = nullptr;
		Texture2*   PreviewTexture = nullptr; // decoded view of a BC5 normal map, null otherwise
		std::string CurrentPath;

		bool ShowRed          = true;
		bool ShowGreen        = true;
		bool ShowBlue         = true;
		bool ShowAlpha        = true;
		bool ShowCheckerboard = true;

		int     PreviewMip                 = 0;
		float   PreviewZoom                = 1.0f;
		float   PreviewFitZoom             = 1.0f;
		bool    PreviewAutoFit             = true;
		Vector2 PreviewPan                 = Vector2(0.0f, 0.0f);
		float   PreviewLastDrawZoom        = 1.0f;
		bool    PreviewHasLastDrawZoom     = false;
		bool    PreviewMipChangedThisFrame = false;
		bool    PendingRefresh             = false;
	};

	bool OpenTextureAsset(HTextureEditorState& TextureState, SPtr<DeviceVulkan> Device, const std::string& RelativePath);
	void DrawTextureWorkspace(EngineWorld& World, HTextureEditorState& TextureState);
	void DestroyTextureEditorTexture(HTextureEditorState& TextureState, SPtr<DeviceVulkan> Device);

	// Replaced textures are destroyed once no frame in flight can still use them; call once per frame.
	void FlushRetiredTextureEditorTextures(SPtr<DeviceVulkan> Device, bool bForce = false);

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Mesh editor

	struct HMeshMorphPreviewWeight
	{
		std::string Name;
		float       Weight = 0.0f;
	};

	struct HMeshEditorState
	{
		Mesh2*      CurrentMesh = nullptr; // owned by the editor
		std::string CurrentPath;

		HPreviewViewport     Preview;
		HPreviewMeshInstance PreviewMesh; // instance of CurrentMesh, rebuilt when PreviewGeometryDirty

		bool bShowWireframe = true;
		bool bShowSockets   = true;
		bool bShowCollision = true;
		bool bShowBounds    = false;
		bool bShowSkeleton  = false;

		Mesh2*                               MorphPreviewMesh = nullptr;
		std::vector<HMeshMorphPreviewWeight> MorphPreviewWeights;

		bool        PreviewGeometryDirty = true;
		bool        PendingRefresh       = false;
		std::string LightmapUVMessage;
	};

	bool OpenMeshAsset(HMeshEditorState& MeshState, EngineWorld& World, const std::string& RelativePath);
	void UpdateMeshPreview(HMeshEditorState& MeshState, EngineWorld& World);
	void DrawMeshWorkspace(EngineWorld& World, HMeshEditorState& MeshState);
	void DestroyMeshEditor(HMeshEditorState& MeshState, EngineWorld& World);

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Material editor

	struct HMaterialEditorState
	{
		enum class EPreviewShape
		{
			Sphere,
			Cube,
			Plane,
		};

		AssetRef<Material> CurrentMaterial;
		Material*          CurrentMaterialStandalone = nullptr; // a new material not saved yet

		HPreviewViewport     Preview;
		EPreviewShape        PreviewShape = EPreviewShape::Sphere;
		AssetRef<Mesh2>      PreviewMesh; // generated shape for PreviewShape
		HPreviewMeshInstance PreviewMeshInstance;

		// Copy of the edited material bound to the preview scene as its default material, and
		// the textures acquired for it.
		Material               PreviewMaterial;
		std::vector<Texture2*> PreviewMaterialTextures;

	public:
		HMaterialEditorState();
	};

	Material* GetEditedMaterial(HMaterialEditorState& MaterialState);

	bool OpenMaterialAsset(HMaterialEditorState& MaterialState, const std::string& RelativePath);
	void UpdateMaterialPreview(HMaterialEditorState& MaterialState, EngineWorld& World);
	void DrawMaterialWorkspace(EngineWorld& World, HMaterialEditorState& MaterialState);
	void DestroyMaterialEditor(HMaterialEditorState& MaterialState);

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Animation editor

	struct HAnimationPreviewMesh
	{
		Mesh2*               Mesh = nullptr; // owned by the editor
		std::string          Path;
		HPreviewMeshInstance Instance;

		std::vector<Matrix> SkinMatrices;
		std::vector<float>  MorphWeights;
	};

	struct HAnimationEditorState
	{
		AnimClip*    CurrentClip = nullptr; // owned by the editor
		std::string  CurrentPath;
		SkeletonPose Pose;

		HPreviewViewport                   Preview;
		std::vector<HAnimationPreviewMesh> PreviewMeshes;

		float Time          = 0.0f;
		float Speed         = 1.0f;
		bool  bPlaying      = false;
		bool  bLoop         = true;
		bool  bShowSkeleton = true;
		int   SelectedJoint = -1;

	public:
		HAnimationEditorState();
	};

	bool OpenAnimationAsset(HAnimationEditorState& AnimationState, const std::string& RelativePath);
	void UpdateAnimationPreview(HAnimationEditorState& AnimationState, EngineWorld& World, float DeltaTime);
	void DrawAnimationWorkspace(EngineWorld& World, HAnimationEditorState& AnimationState);
	void DestroyAnimationEditor(HAnimationEditorState& AnimationState, EngineWorld& World);

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Particle system editor

	struct HParticleEditorState
	{
		enum class EPreviewBillboardMode
		{
			FollowPreviewCamera,
			FixedReference
		};

		AssetRef<HParticleEmitterSettings> CurrentSystem;

		HPreviewViewport            Preview;
		HParticleEmitterInstanceCPU PreviewEmitter;
		HStableParticlesId          PreviewEmitterHandle;
		HParticleEmitterSettings*   PreviewBoundSettings     = nullptr;
		int                         PreviewBoundMaxParticles = -1;
		float                       PreviewSystemRadius      = 2.0f;

		// With FixedReference, particles face this captured camera instead of the orbiting one.
		EPreviewBillboardMode PreviewBillboardMode     = EPreviewBillboardMode::FollowPreviewCamera;
		float                 PreviewReferenceYaw      = 135.0f;
		float                 PreviewReferencePitch    = -12.0f;
		float                 PreviewReferenceDistance = 4.0f;

	public:
		HParticleEditorState();
	};

	HParticleEmitterSettings* GetEditedParticleSettings(HParticleEditorState& ParticleState);

	bool OpenParticleAsset(HParticleEditorState& ParticleState, const std::string& RelativePath);
	void UpdateParticlePreview(HParticleEditorState& ParticleState, SPtr<DeviceVulkan> Device, float DeltaTime);
	void DrawParticlesWorkspace(HParticleEditorState& ParticleState);
	void DestroyParticleEditor(HParticleEditorState& ParticleState);

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Workspaces

	// Audio, Textures, Meshes, Materials, Particles and Animation tabs, each owning its editor state.
	void RegisterAssetEditorWorkspaces();

}
