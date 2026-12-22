#include "AnimPreview.h"

#include "Graphics/Core/DebugRender.h"
#include "Math/MathUtil.h"

#include <algorithm>
#include <cmath>

namespace Columbus
{

	namespace
	{
		static AnimClip* GetPreviewClip(AssetRef<AnimClip>& ClipRef)
		{
			return ClipRef.Get();
		}

		static float GetClipSampleTime(const AnimClip* Clip, float Time, bool Loop)
		{
			if (Clip == nullptr || Clip->Duration <= 0.0f)
				return Time;

			if (!Loop)
				return Math::Clamp(Time, 0.0f, Clip->Duration);

			float Result = std::fmod(Time, Clip->Duration);
			if (Result < 0.0f)
				Result += Clip->Duration;

			return Result;
		}

		static Mesh2* GetPreviewMesh(AMeshInstance* TargetMesh)
		{
			if (TargetMesh == nullptr)
				return nullptr;

			return TargetMesh->Mesh.Get();
		}

		static Skeleton* GetPreviewSkeleton(AMeshInstance* TargetMesh)
		{
			Mesh2* MeshAsset = GetPreviewMesh(TargetMesh);
			if (MeshAsset == nullptr)
				return nullptr;

			return MeshAsset->Skeleton.Get();
		}

		static void SetPreviewMeshRestPose(AMeshInstance* TargetMesh)
		{
			Skeleton* SkeletonAsset = GetPreviewSkeleton(TargetMesh);
			if (TargetMesh == nullptr || SkeletonAsset == nullptr)
				return;

			SkeletonPose RestPose;
			Anim::BuildRestPose(*SkeletonAsset, RestPose);
			TargetMesh->SetPose(RestPose);
		}

		static bool MorphControlsMatchMesh(
			const std::vector<AnimPreviewMorphWeight>& Controls,
			const std::vector<AnimPreviewMorphWeight>& MeshControls)
		{
			if (Controls.size() != MeshControls.size())
				return false;

			for (size_t i = 0; i < Controls.size(); i++)
			{
				if (Controls[i].Name != MeshControls[i].Name)
					return false;
			}

			return true;
		}

		static float FindExistingMorphWeight(
			const std::vector<AnimPreviewMorphWeight>& Controls,
			size_t Index,
			const std::string& Name,
			float Fallback)
		{
			if (Index < Controls.size() && Controls[Index].Name == Name)
				return Controls[Index].Weight;

			for (const AnimPreviewMorphWeight& Control : Controls)
			{
				if (Control.Name == Name)
					return Control.Weight;
			}

			return Fallback;
		}

		static std::vector<AnimPreviewMorphWeight> BuildMorphControlsFromMesh(
			const Mesh2& MeshAsset,
			const std::vector<AnimPreviewMorphWeight>& ExistingControls,
			bool bPreserveExistingWeights)
		{
			for (const MeshPrimitive& Primitive : MeshAsset.Primitives)
				assert(Primitive.CPU.MorphTargets.size() == MeshAsset.Morphs.size());

			std::vector<AnimPreviewMorphWeight> Result;
			Result.reserve(MeshAsset.Morphs.size());
			for (size_t MorphIndex = 0; MorphIndex < MeshAsset.Morphs.size(); MorphIndex++)
			{
				const MeshMorph& Morph = MeshAsset.Morphs[MorphIndex];
				const float Weight = bPreserveExistingWeights
					? FindExistingMorphWeight(ExistingControls, MorphIndex, Morph.Name, Morph.DefaultWeight)
					: Morph.DefaultWeight;

				Result.push_back(AnimPreviewMorphWeight
				{
					.Name = Morph.Name,
					.Weight = Weight,
				});
			}

			return Result;
		}

		static std::vector<float> BuildDefaultMorphWeights(const Mesh2& MeshAsset)
		{
			for (const MeshPrimitive& Primitive : MeshAsset.Primitives)
				assert(Primitive.CPU.MorphTargets.size() == MeshAsset.Morphs.size());

			std::vector<float> Weights;
			Weights.reserve(MeshAsset.Morphs.size());
			for (const MeshMorph& Morph : MeshAsset.Morphs)
				Weights.push_back(Morph.DefaultWeight);

			return Weights;
		}

		static void SetPreviewMeshDefaultMorphs(AMeshInstance* TargetMesh)
		{
			Mesh2* MeshAsset = GetPreviewMesh(TargetMesh);
			if (TargetMesh == nullptr || MeshAsset == nullptr)
				return;

			const std::vector<float> Weights = BuildDefaultMorphWeights(*MeshAsset);
			TargetMesh->SetMorphs(Weights);
		}

		static bool HasMorphTracks(const AnimClip* Clip)
		{
			return Clip != nullptr && !Clip->MorphTracks.empty();
		}
	}

	AAnimPreview::AAnimPreview()
	{
		Name = "AnimPreview";
		bNeedsTicking = true;
	}

	void AAnimPreview::OnCreate()
	{
		Super::OnCreate();
		bNeedsTicking = true;
	}

	void AAnimPreview::OnDestroy()
	{
		if (PreviousTargetMesh != nullptr)
		{
			SetPreviewMeshRestPose(PreviousTargetMesh);
			SetPreviewMeshDefaultMorphs(PreviousTargetMesh);
		}
		PreviousTargetMesh = nullptr;
		PreviousMorphMeshAsset = nullptr;
		Morphs.clear();

		Super::OnDestroy();
	}

	void AAnimPreview::RefreshMorphControls()
	{
		Mesh2* MeshAsset = GetPreviewMesh(TargetMesh.Thing);
		if (MeshAsset == nullptr)
		{
			Morphs.clear();
			PreviousMorphMeshAsset = nullptr;
			return;
		}

		const bool bPreserveExistingWeights = PreviousMorphMeshAsset == MeshAsset;
		std::vector<AnimPreviewMorphWeight> MeshControls = BuildMorphControlsFromMesh(*MeshAsset, Morphs, bPreserveExistingWeights);
		if (!bPreserveExistingWeights || !MorphControlsMatchMesh(Morphs, MeshControls))
			Morphs = std::move(MeshControls);

		PreviousMorphMeshAsset = MeshAsset;
	}

	void AAnimPreview::ApplyMorphControls()
	{
		if (TargetMesh.Thing == nullptr)
			return;

		RefreshMorphControls();

		if (!Morphs.empty())
		{
			std::vector<float> Weights;
			Weights.reserve(Morphs.size());
			for (const AnimPreviewMorphWeight& Morph : Morphs)
				Weights.push_back(Morph.Weight);

			TargetMesh.Thing->SetMorphs(Weights);
			return;
		}

		SetPreviewMeshDefaultMorphs(TargetMesh.Thing);
	}

	void AAnimPreview::OnTick(float DeltaTime)
	{
		Super::OnTick(DeltaTime);

		if (PreviousTargetMesh != nullptr && PreviousTargetMesh != TargetMesh.Thing)
		{
			SetPreviewMeshRestPose(PreviousTargetMesh);
			SetPreviewMeshDefaultMorphs(PreviousTargetMesh);
			PreviousTargetMesh = nullptr;
			PreviousMorphMeshAsset = nullptr;
			Morphs.clear();
		}

		AnimClip* Clip = GetPreviewClip(Anim);
		AnimClip* ClipB = GetPreviewClip(BlendAnim);

		const float BlendAlpha = Math::Clamp(Blend, 0.0f, 1.0f);
		const bool bUseBlendClip = ClipB != nullptr && BlendAlpha > 0.0f;
		const float DurationA = Clip != nullptr ? Clip->Duration : 0.0f;
		const float DurationB = bUseBlendClip || Clip == nullptr ? (ClipB != nullptr ? ClipB->Duration : 0.0f) : 0.0f;
		const float Duration = Math::Max(DurationA, DurationB);
		if (Play && Duration > 0.0f)
		{
			Time += DeltaTime * Speed;
			if (!Loop)
			{
				Time = Math::Clamp(Time, 0.0f, Duration);
			}
		}

		if (TargetMesh.Thing != nullptr)
		{
			if (HasMorphTracks(Clip) || HasMorphTracks(ClipB))
			{
				Mesh2* MeshAsset = GetPreviewMesh(TargetMesh.Thing);
				if (MeshAsset != nullptr)
				{
					RefreshMorphControls();

					MorphWeights = BuildDefaultMorphWeights(*MeshAsset);
					if (Clip != nullptr && bUseBlendClip)
					{
						BlendMorphWeights = MorphWeights;
						Anim::SampleAnimMorphs(Clip, GetClipSampleTime(Clip, Time, Loop), MorphWeights);
						Anim::SampleAnimMorphs(ClipB, GetClipSampleTime(ClipB, Time, Loop), BlendMorphWeights);
						Anim::BlendMorphs(MorphWeights, BlendMorphWeights, BlendAlpha, MorphWeights);
					}
					else
					{
						const AnimClip* ClipToSample = Clip != nullptr ? Clip : ClipB;
						Anim::SampleAnimMorphs(ClipToSample, GetClipSampleTime(ClipToSample, Time, Loop), MorphWeights);
					}

					TargetMesh.Thing->SetMorphs(MorphWeights);
				}
			}
			else
			{
				ApplyMorphControls();
			}

			PreviousTargetMesh = TargetMesh.Thing;
		}

		const auto* SkeletonAsset = Skeleton.Get();
		if (SkeletonAsset == nullptr && Clip != nullptr)
			SkeletonAsset = Clip->Skeleton.Get();
		if (SkeletonAsset == nullptr && ClipB != nullptr)
			SkeletonAsset = ClipB->Skeleton.Get();
		if (SkeletonAsset == nullptr && TargetMesh.Thing != nullptr && TargetMesh.Thing->Mesh.Get() != nullptr)
		{
			AssetRef<Columbus::Skeleton>& MeshSkeleton = TargetMesh.Thing->Mesh->Skeleton;
			SkeletonAsset = MeshSkeleton.Get();
		}
		if (SkeletonAsset == nullptr)
		{
			if (TargetMesh.Thing != nullptr)
			{
				SetPreviewMeshRestPose(TargetMesh.Thing);
				PreviousTargetMesh = TargetMesh.Thing;
			}
			return;
		}

		SkeletonPose* FinalPose = &Pose;
		if (Clip != nullptr && bUseBlendClip)
		{
			Anim::SampleAnimClip(*SkeletonAsset, Clip, GetClipSampleTime(Clip, Time, Loop), Pose);
			Anim::SampleAnimClip(*SkeletonAsset, ClipB, GetClipSampleTime(ClipB, Time, Loop), BlendPose);
			Anim::BlendSkeletonPoses(*SkeletonAsset, Pose, BlendPose, BlendAlpha, BlendedPose);
			FinalPose = &BlendedPose;
		}
		else
		{
			const AnimClip* ClipToSample = Clip != nullptr ? Clip : ClipB;
			if (!ClipToSample)
				return;

			Anim::SampleAnimClip(*SkeletonAsset, ClipToSample, GetClipSampleTime(ClipToSample, Time, Loop), Pose);
		}

		if (TargetMesh.Thing != nullptr)
		{
			TargetMesh.Thing->SetPose(*FinalPose);
			PreviousTargetMesh = TargetMesh.Thing;
		}

		Matrix Root = GetWorldTransform().GetMatrix();
		Matrix LocalScale(1.0f);
		LocalScale.Scale(Vector3(DebugScale));
		Root = Root * LocalScale;

		for (int JointIndex = 0; JointIndex < (int)SkeletonAsset->Joints.size(); JointIndex++)
		{
			const Matrix JointModel = Root * FinalPose->Model[JointIndex];
			const Vector3 JointPosition = JointModel.ExtractTranslate();

			if (DrawJoints)
				World->MainView.DebugRender.AddSphere(JointPosition, LineWidth * 2.0f, JointColour, false, ZTest);

			const int ParentIndex = SkeletonAsset->Joints[JointIndex].Parent;
			if (ParentIndex < 0 || ParentIndex >= (int)FinalPose->Model.size())
				continue;

			const Vector3 ParentPosition = (Root * FinalPose->Model[ParentIndex]).ExtractTranslate();
			if (ParentPosition.DistanceSquare(JointPosition) <= 0.000001f)
				continue;

			World->MainView.DebugRender.AddLineFromTo(ParentPosition, JointPosition, LineWidth, BoneColour, false, ZTest);
		}
	}

	void AAnimPreview::OnUiPropertyChange()
	{
		Super::OnUiPropertyChange();
		bNeedsTicking = true;
	}

}

using namespace Columbus;

CREFLECT_STRUCT_BEGIN(AnimPreviewMorphWeight, "")
	CREFLECT_STRUCT_FIELD(std::string, Name, "Noedit")
	CREFLECT_STRUCT_FIELD(float, Weight, "SliderMin(-1.0) SliderMax(1.0)")
CREFLECT_STRUCT_END()

static std::string GetAnimPreviewMorphWeightArrayLabel(const void* Object, int Index)
{
	const AnimPreviewMorphWeight* Morph = reinterpret_cast<const AnimPreviewMorphWeight*>(Object);
	if (Morph && !Morph->Name.empty())
		return Morph->Name;
	return "Morph " + std::to_string(Index);
}
CREFLECT_STRUCT_ARRAY_LABEL(AnimPreviewMorphWeight, GetAnimPreviewMorphWeightArrayLabel)

CREFLECT_DEFINE_VIRTUAL(AAnimPreview);
CREFLECT_STRUCT_BEGIN(AAnimPreview, "")
	CREFLECT_STRUCT_DEFINE_INSTANTIATE()
	CREFLECT_STRUCT_FIELD_ASSETREF(Skeleton, Skeleton, "")
	CREFLECT_STRUCT_FIELD_ASSETREF(AnimClip, Anim, "")
	CREFLECT_STRUCT_FIELD_ASSETREF(AnimClip, BlendAnim, "")
	CREFLECT_STRUCT_FIELD_THINGREF(AMeshInstance, TargetMesh, "")
	CREFLECT_STRUCT_FIELD(bool, Play, "")
	CREFLECT_STRUCT_FIELD(bool, Loop, "")
	CREFLECT_STRUCT_FIELD(float, Speed, "")
	CREFLECT_STRUCT_FIELD(float, Time, "")
	CREFLECT_STRUCT_FIELD(float, Blend, "SliderMin(0.0) SliderMax(1.0)")
	CREFLECT_STRUCT_FIELD_ARRAY(AnimPreviewMorphWeight, Morphs, "NoArrayResize")
	CREFLECT_STRUCT_FIELD(float, DebugScale, "")
	CREFLECT_STRUCT_FIELD(float, LineWidth, "")
	CREFLECT_STRUCT_FIELD(bool, DrawJoints, "")
	CREFLECT_STRUCT_FIELD(bool, ZTest, "")
	CREFLECT_STRUCT_FIELD(Vector4, BoneColour, "Colour")
	CREFLECT_STRUCT_FIELD(Vector4, JointColour, "Colour")
CREFLECT_STRUCT_END()
