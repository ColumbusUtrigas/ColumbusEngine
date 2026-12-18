#pragma once

#include "Graphics/World.h"

namespace Columbus
{

	// Plays a sound event where it is, following its transform. With AutoPlay it starts when it is
	// created in a game world (Play In Editor included); it stops when destroyed.
	struct ASoundEmitter : public AThing
	{
		CREFLECT_BODY_STRUCT_VIRTUAL(ASoundEmitter);
		using Super = AThing;

	public:
		AssetRef<SoundEvent> Event;
		float Volume    = 1.0f; // HSoundPlay::Volume
		bool  bAutoPlay = true;

	public:
		ASoundEmitter();

		void Play();
		void Stop(float FadeOut = 0.0f);
		bool IsPlaying() const;

		virtual void OnCreate() override;
		virtual void OnDestroy() override;
		virtual void OnPostPhysics() override;

	private:
		HSoundHandle Handle;
	};

}

CREFLECT_DECLARE_STRUCT_WITH_PARENT_VIRTUAL(Columbus::ASoundEmitter, Columbus::AThing, 1, "F906501F-612B-4D0A-AFCF-1CB14FBC2FDD");
