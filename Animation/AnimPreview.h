#pragma once

#include "Animation/AnimClip.h"
#include "Animation/AnimationRuntime.h"
#include "Animation/Skeleton.h"
#include "Graphics/World.h"

#include <string>
#include <vector>

namespace Columbus
{

	struct AnimPreviewMorphWeight
	{
		std::string Name;
		float Weight = 0.0f;
	};

	struct AAnimPreview : public AThing
	{
		CREFLECT_BODY_STRUCT_VIRTUAL(AAnimPreview);
		using Super = AThing;

		AssetRef<Skeleton> Skeleton;
		AssetRef<AnimClip> Anim;
		AssetRef<AnimClip> BlendAnim;
		ThingRef<AMeshInstance> TargetMesh;

		bool Play = true;
		bool Loop = true;
		float Speed = 1.0f;
		float Time = 0.0f;
		float Blend = 0.0f;
		std::vector<AnimPreviewMorphWeight> Morphs;
		float DebugScale = 1.0f;
		float LineWidth = 0.025f;
		bool DrawJoints = true;
		bool ZTest = true;
		Vector4 BoneColour = Vector4(0.1f, 0.8f, 1.0f, 1.0f);
		Vector4 JointColour = Vector4(1.0f, 0.9f, 0.2f, 1.0f);

		SkeletonPose Pose;
		SkeletonPose BlendPose;
		SkeletonPose BlendedPose;
		std::vector<float> MorphWeights;
		std::vector<float> BlendMorphWeights;

	private:
		AMeshInstance* PreviousTargetMesh = nullptr;
		Mesh2* PreviousMorphMeshAsset = nullptr;

		void RefreshMorphControls();
		void ApplyMorphControls();

	public:
		AAnimPreview();

		virtual void OnCreate() override;
		virtual void OnDestroy() override;
		virtual void OnTick(float DeltaTime) override;
		virtual void OnUiPropertyChange() override;
	};

}

CREFLECT_DECLARE_STRUCT(Columbus::AnimPreviewMorphWeight, 1, "5C8FE7F3-812C-4BB8-9FA9-F67D38E9A19B");
CREFLECT_DECLARE_STRUCT_WITH_PARENT_VIRTUAL(Columbus::AAnimPreview, Columbus::AThing, 3, "1A4B4CB8-5830-4E60-ADBC-6CEA3C866F1C");
