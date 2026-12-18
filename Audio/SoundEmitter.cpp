#include "Audio/SoundEmitter.h"

namespace Columbus
{

	ASoundEmitter::ASoundEmitter()
	{
		bNeedsPostPhysicsTicking = true;
	}

	void ASoundEmitter::Play()
	{
		Stop();

		HSoundPlay Params;
		Params.Position = GetWorldTransform().Position;
		Params.Volume   = Volume;
		Handle = World->Audio.Play(Event, Params);
	}

	void ASoundEmitter::Stop(float FadeOut)
	{
		World->Audio.Stop(Handle, FadeOut);
		Handle = {};
	}

	bool ASoundEmitter::IsPlaying() const
	{
		return World->Audio.IsPlaying(Handle);
	}

	void ASoundEmitter::OnCreate()
	{
		Super::OnCreate();

		if (bAutoPlay && World->WorldType == EWorldType::Game)
			Play();
	}

	void ASoundEmitter::OnDestroy()
	{
		Stop();
		Super::OnDestroy();
	}

	void ASoundEmitter::OnPostPhysics()
	{
		Super::OnPostPhysics();

		World->Audio.SetPosition(Handle, GetWorldTransform().Position);
		World->Audio.SetVolume(Handle, Volume);
	}

}

using namespace Columbus;

CREFLECT_DEFINE_VIRTUAL(ASoundEmitter);
CREFLECT_STRUCT_BEGIN(ASoundEmitter, "")
	CREFLECT_STRUCT_DEFINE_INSTANTIATE()
	CREFLECT_STRUCT_FIELD_ASSETREF(SoundEvent, Event, "")
	CREFLECT_STRUCT_FIELD(float, Volume,    "")
	CREFLECT_STRUCT_FIELD(bool,  bAutoPlay, "")
CREFLECT_STRUCT_END()
