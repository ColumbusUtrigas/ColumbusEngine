#pragma once

#include "Audio/AudioSystem.h"
#include "Core/Types.h"
#include "Math/Vector3.h"

#include <unordered_map>
#include <vector>

// Audio occlusion: the world's side. Each frame (EngineWorld::EndFrame, before the audio system's
// Update) it casts rays from the listener to the spatial sounds playing, through the bodies in the
// Sound collision layer, and tells the audio system how occluded each is (AudioSystem::SetOcclusion).
// How that sounds is each sound's own (HSoundPlayback's occlusion settings).
//
//   - Rays: one to the sound; with an OcclusionRadius, also four to a disc that wide around it,
//     facing the listener, so the edge of a doorway occludes it partly. A ray through meshes lets
//     through the product of their SoundTransmission; through any other body, nothing. Direct is
//     the average blocked.
//   - Rooms: the bounded reverb volumes are rooms. Listener and sound in the same room is obstruction:
//     only what comes straight is muffled (Reverb 0). Otherwise both are (Reverb = Direct).
//   - Cost: sounds that start this frame are cast at once, so a gunshot behind a wall is muffled from
//     its first sample; the others every UpdateInterval, at most MaxSoundsPerFrame a frame (the
//     project's AudioOcclusion settings), eased by each sound's OcclusionEasing.

namespace Columbus
{

	struct EngineWorld;

	class AudioOcclusion
	{
	public:
		// Rays stop this short of the sound, against it being inside what it comes from. 0: every hit counts.
		static constexpr float SourceSkip = 0.0f;

		struct HDebugSound
		{
			Vector3 Position;
			float   Direct = 0.0f;
			float   Reverb = 0.0f;
		};

		// Casts and sets occlusion on World.Audio. DeltaTime 0 (paused, editing) only does new sounds.
		void Update(EngineWorld& World, const Vector3& Listener, float DeltaTime);

		// What it set this frame, for debug views
		const std::vector<HDebugSound>& GetDebugSounds() const { return DebugSounds; }

		// How much blocks between the listener and a sound, 0 (nothing) to 1: the rays' average.
		// Radius 0 is one ray.
		static float ComputeDirect(EngineWorld& World, const Vector3& Listener, const Vector3& Sound, float Radius);

	private:
		struct HSoundState
		{
			float Direct       = 0.0f, Reverb = 0.0f;
			float TargetDirect = 0.0f, TargetReverb = 0.0f;
			float SinceCast    = 1e9f; // cast once seen
			bool  bSeen        = false; // this frame
		};

		void Cast(EngineWorld& World, const Vector3& Listener, const HOcclusionVoice& Voice, HSoundState& State);

		std::unordered_map<u64, HSoundState>   States; // by handle
		std::vector<HOcclusionVoice>           Voices;
		std::vector<HDebugSound>               DebugSounds;
		size_t                                 NextSound = 0; // round robin
	};

}
