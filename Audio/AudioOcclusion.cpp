#include "Audio/AudioOcclusion.h"

#include "Graphics/World.h"
#include "Physics/CollisionLayers.h"
#include "Profiling/Profiling.h"
#include "Scene/Project.h"

#include <algorithm>
#include <cmath>

IMPLEMENT_CPU_PROFILING_COUNTER("Occlusion", "Audio", CpuCounter_Audio_Occlusion);
IMPLEMENT_COUNTING_PROFILING_COUNTER("Occluded sounds", "Audio", CountCounter_Audio_OccludedSounds, true);
IMPLEMENT_COUNTING_PROFILING_COUNTER("Occlusion casts", "Audio", CountCounter_Audio_OcclusionCasts, true);
IMPLEMENT_COUNTING_PROFILING_COUNTER("Occlusion rays", "Audio", CountCounter_Audio_OcclusionRays, true);

namespace Columbus
{

	static u64 GetSoundKey(HSoundHandle Handle)
	{
		return (u64(Handle.index) << 32) | Handle.generation;
	}

	// What a body a ray passes through lets through: a mesh's SoundTransmission; any other, nothing
	static float GetTransmission(const HWorldIntersectionResult& Hit)
	{
		const AMeshInstance* Mesh = Reflection::Cast<AMeshInstance>(Hit.HitThing);
		if (Mesh != nullptr && Mesh->Mesh.Get() != nullptr)
			return Math::Clamp(Mesh->Mesh->DefaultCollisionSettings.SoundTransmission, 0.0f, 1.0f);
		return 0.0f;
	}

	float AudioOcclusion::ComputeDirect(EngineWorld& World, const Vector3& Listener, const Vector3& Sound, float Radius)
	{
		const Vector3 ToSound  = Sound - Listener;
		const float   Distance = ToSound.Length();
		if (Distance <= 0.0001f)
			return 0.0f; // the same point: no ray

		// With a radius, the disc around the sound, facing the listener
		const Vector3 Direction = ToSound / Distance;
		const Vector3 Reference = fabsf(Direction.Y) < 0.99f ? Vector3(0, 1, 0) : Vector3(1, 0, 0);
		const Vector3 Right     = Vector3::Normalize(Vector3::Cross(Direction, Reference));
		const Vector3 Up        = Vector3::Cross(Right, Direction);
		const u32     Rays      = Radius > 0.0f ? 5 : 1;
		AddProfilingCount(CountCounter_Audio_OcclusionRays, Rays);

		static thread_local std::vector<HWorldIntersectionResult> Hits;
		float Blocked = 0.0f;
		for (u32 Ray = 0; Ray < Rays; Ray++)
		{
			Vector3 Target = Sound;
			if (Ray > 0)
			{
				const float Angle = 2.0f * 3.14159265f * float(Ray - 1) / float(Rays - 1);
				Target += (Right * cosf(Angle) + Up * sinf(Angle)) * Radius;
			}

			const Vector3 ToTarget       = Target - Listener;
			const float   TargetDistance = ToTarget.Length();
			if (SourceSkip > 0.0f && TargetDistance > 0.0001f)
				Target = Listener + ToTarget * (std::max(TargetDistance - SourceSkip, 0.0f) / TargetDistance);

			World.CastRayAllHits(Listener, Target, ECollisionLayer::Sound, Hits);
			float Passed = 1.0f;
			for (const HWorldIntersectionResult& Hit : Hits)
				Passed *= GetTransmission(Hit);
			Blocked += 1.0f - Passed;
		}
		return Blocked / float(Rays);
	}

	void AudioOcclusion::Cast(EngineWorld& World, const Vector3& Listener, const HOcclusionVoice& Voice, HSoundState& State)
	{
		AddProfilingCount(CountCounter_Audio_OcclusionCasts, 1);
		State.TargetDirect = ComputeDirect(World, Listener, Voice.Position, Voice.Radius);

		// Sharing a room: the reverb reaches the listener all the same. Rooms are bounded reverb volumes;
		// outside them all (no volumes, or an infinite one only), what blocks counts for the reverb too
		const AReverbVolume* ListenerRoom = World.FindReverbVolumeAt(Listener, true);
		const bool bSameRoom = ListenerRoom != nullptr && ListenerRoom == World.FindReverbVolumeAt(Voice.Position, true);
		State.TargetReverb = bSameRoom ? 0.0f : State.TargetDirect;
		State.SinceCast    = 0.0f;
	}

	void AudioOcclusion::Update(EngineWorld& World, const Vector3& Listener, float DeltaTime)
	{
		PROFILE_CPU(CpuCounter_Audio_Occlusion, Audio);
		World.Audio.GetOcclusionVoices(Voices);
		SetProfilingCount(CountCounter_Audio_OccludedSounds, Voices.size());
		DebugSounds.clear();

		for (auto& [Key, State] : States)
		{
			State.bSeen      = false;
			State.SinceCast += DeltaTime;
		}

		// Sounds starting this frame: cast now, heard with it from their first sample
		for (const HOcclusionVoice& Voice : Voices)
		{
			auto [It, bNew] = States.try_emplace(GetSoundKey(Voice.Handle));
			HSoundState& State = It->second;
			State.bSeen = true;
			if (bNew || Voice.bFirst)
			{
				Cast(World, Listener, Voice, State);
				State.Direct = State.TargetDirect;
				State.Reverb = State.TargetReverb;
			}
		}

		// The rest in turn, each once an UpdateInterval, a few a frame
		EngineProject::HAudioOcclusionSettings Settings;
		if (GCurrentProject != nullptr)
			Settings = GCurrentProject->AudioOcclusion;
		u32 Budget = Settings.MaxSoundsPerFrame;
		for (size_t Step = 0; Step < Voices.size() && Budget > 0; Step++)
		{
			const size_t Index = (NextSound + Step) % Voices.size();
			HSoundState& State = States[GetSoundKey(Voices[Index].Handle)];
			if (State.SinceCast < Settings.UpdateInterval)
				continue;

			Cast(World, Listener, Voices[Index], State);
			Budget--;
			NextSound = Index + 1;
		}

		for (const HOcclusionVoice& Voice : Voices)
		{
			HSoundState& State = States[GetSoundKey(Voice.Handle)];
			const float  Ease  = Voice.Easing > 0.0f ? std::min(DeltaTime / Voice.Easing, 1.0f) : 1.0f;
			State.Direct += (State.TargetDirect - State.Direct) * Ease;
			State.Reverb += (State.TargetReverb - State.Reverb) * Ease;

			World.Audio.SetOcclusion(Voice.Handle, State.Direct, State.Reverb);
			DebugSounds.push_back({ Voice.Position, State.Direct, State.Reverb });
		}

		std::erase_if(States, [](const auto& Entry) { return !Entry.second.bSeen; });
	}

}
