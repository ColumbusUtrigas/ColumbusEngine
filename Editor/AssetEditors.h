#pragma once

// Asset editor workspaces: texture, mesh, material, animation and particle system. Each open asset
// is a document, shown as a tab of its workspace, with its own editor state struct. The world
// previews render through HPreviewViewport (State.Preview.Render once per frame after the matching
// Update*Preview); a workspace has one renderer, which only its active document holds.

#include "Editor/EditorViewport.h"

#include "Animation/AnimClip.h"
#include "Animation/AnimationRuntime.h"
#include "Graphics/Particles/ParticleEmitterCPU.h"
#include "Graphics/World.h"

#include <functional>
#include <string>
#include <vector>

namespace Columbus
{

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Documents

	// What an editor's toolbar may do with its workspace's documents. A found or created document
	// becomes the active tab before the next update; the one being drawn stays valid this frame.
	template <typename TState>
	struct HDocumentHost
	{
		std::function<TState*(const std::string& RelativePath)> Find; // the open document of that asset, made active; null when none
		std::function<TState&()>                                Create; // a new empty document
		std::function<void(TState&)>                            Close;
	};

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
	void DrawTextureWorkspace(EngineWorld& World, HTextureEditorState& TextureState, const HDocumentHost<HTextureEditorState>& Host);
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
		int  PreviewLOD     = -1; // -1: picked by its error on screen

		Mesh2*                               MorphPreviewMesh = nullptr;
		std::vector<HMeshMorphPreviewWeight> MorphPreviewWeights;

		bool        PreviewGeometryDirty = true;
		bool        PendingRefresh       = false;
		std::string LightmapUVMessage;
	};

	bool OpenMeshAsset(HMeshEditorState& MeshState, EngineWorld& World, const std::string& RelativePath);
	void UpdateMeshPreview(HMeshEditorState& MeshState, EngineWorld& World);
	void DrawMeshWorkspace(EngineWorld& World, HMeshEditorState& MeshState, const HDocumentHost<HMeshEditorState>& Host);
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

	public:
		HMaterialEditorState();
	};

	Material* GetEditedMaterial(HMaterialEditorState& MaterialState);

	bool OpenMaterialAsset(HMaterialEditorState& MaterialState, const std::string& RelativePath);
	void UpdateMaterialPreview(HMaterialEditorState& MaterialState, EngineWorld& World);
	void DrawMaterialWorkspace(EngineWorld& World, HMaterialEditorState& MaterialState, const HDocumentHost<HMaterialEditorState>& Host);
	void DestroyMaterialEditor(HMaterialEditorState& MaterialState);
	// The generated sphere materials are previewed on (also by asset thumbnails).
	AssetRef<Mesh2> GetMaterialPreviewSphere(EngineWorld& World);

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
	void DrawAnimationWorkspace(EngineWorld& World, HAnimationEditorState& AnimationState, const HDocumentHost<HAnimationEditorState>& Host);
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
	void DrawParticlesWorkspace(HParticleEditorState& ParticleState, const HDocumentHost<HParticleEditorState>& Host);
	void DestroyParticleEditor(HParticleEditorState& ParticleState);

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Audio editor

	// A sound, or a sound event and its clips. The waveform shows the sound (an event's clip picked
	// last); the transport previews it through World.Audio, an event as the game plays it.
	struct HAudioEditorState
	{
		AssetRef<Sound>      CurrentSound; // an open sound; empty when an event is open
		AssetRef<SoundEvent> CurrentEvent; // an open event; transient until saved when new

		// Waveform: the min and max of each column of frames, per channel, of WaveformOf
		const Sound*       WaveformOf = nullptr;
		std::vector<float> WaveformMin[2];
		std::vector<float> WaveformMax[2];

		// Preview
		int   ShownClip    = 0;    // an event's clip the waveform shows: picked by the last play, or chosen
		float Cursor       = 0.0f; // seconds into the sound: where playing starts, the playhead while playing
		bool  bLoopPreview = false;
		bool  bScrubbing   = false;
		bool  bResumeAfterScrub = false;

		// An open .cas sound's import settings as edited, applied by importing it again
		const Sound*        PendingImportOf = nullptr;
		SoundImportSettings PendingImport;
	};

	bool OpenAudioAsset(HAudioEditorState& AudioState, const std::string& RelativePath);
	void DrawAudioWorkspace(EngineWorld& World, HAudioEditorState& AudioState, const HDocumentHost<HAudioEditorState>& Host);
	void DestroyAudioEditor(HAudioEditorState& AudioState, EngineWorld& World);

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Workspaces

	// Audio, Textures, Meshes, Materials, Particles and Animation workspaces, each owning its documents.
	void RegisterAssetEditorWorkspaces();

	// The Input workspace (InputWorkspace.cpp): the project's input maps, and the devices.
	void RegisterInputWorkspace();

}
