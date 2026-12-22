#include "Physics/CollisionLayers.h"
#include "Physics/PhysicsShape.h"

#include "System/Log.h"

#include <mutex>
#include <unordered_set>

namespace Columbus
{

	namespace
	{

		using namespace ECollisionLayer;

		const char* const EngineLayerNames[FirstGameBit] = { "Dynamic", "World", "Kinematic", "Debris", "Trigger", "Character", "Sound", "Visibility", "EditorPicking" };

		// What a body is when it picks nothing: static and kinematic geometry blocks sound and sight,
		// physics props are too small to (a project changes it in its profiles)
		std::vector<HCollisionProfile> GetEngineProfiles()
		{
			return {
				{ "WorldStatic",    World | Sound | Visibility,     All & ~(World | Kinematic) },
				{ "WorldKinematic", Kinematic | Sound | Visibility, All & ~(World | Kinematic) },
				{ "PhysicsProp",    Dynamic,                        All },
				{ "Character",      Character | Visibility,         All & ~Character },
				{ "InvisibleWall",  World,                          All & ~(World | Kinematic) },
				{ "Trigger",        Trigger,                        All & ~Trigger },
				{ "NoCollision",    0,                              0 },
			};
		}

		struct HCollisionConfig
		{
			std::vector<std::string>       LayerNames;
			std::vector<HCollisionProfile> Profiles;
			std::unordered_set<std::string> Warned; // unknown names, warned about once
			std::mutex                      WarnedMutex; // bodies are prepared on workers

			HCollisionConfig()
			{
				Set({}, {});
			}

			void Set(const std::vector<std::string>& GameLayerNames, const std::vector<HCollisionProfile>& ProjectProfiles)
			{
				LayerNames.assign(32, std::string());
				for (u32 Bit = 0; Bit < FirstGameBit; Bit++)
					LayerNames[Bit] = EngineLayerNames[Bit];
				for (size_t i = 0; i < GameLayerNames.size() && FirstGameBit + i < 32; i++)
					LayerNames[FirstGameBit + i] = GameLayerNames[i];

				Profiles = GetEngineProfiles();
				for (const HCollisionProfile& Profile : ProjectProfiles)
				{
					auto It = std::find_if(Profiles.begin(), Profiles.end(), [&](const HCollisionProfile& Existing) { return Existing.Name == Profile.Name; });
					if (It != Profiles.end())
						*It = Profile;
					else
						Profiles.push_back(Profile);
				}
				Warned.clear();
			}

			void WarnOnce(const std::string& What)
			{
				std::lock_guard Lock(WarnedMutex);
				if (Warned.insert(What).second)
					Log::Warning("Collision: unknown %s", What.c_str());
			}
		};

		HCollisionConfig& GetConfig()
		{
			static HCollisionConfig Config;
			return Config;
		}

	}

	void SetCollisionConfig(const std::vector<std::string>& GameLayerNames, const std::vector<HCollisionProfile>& Profiles)
	{
		GetConfig().Set(GameLayerNames, Profiles);
	}

	const std::vector<std::string>& GetCollisionLayerNames()
	{
		return GetConfig().LayerNames;
	}

	const std::vector<HCollisionProfile>& GetCollisionProfiles()
	{
		return GetConfig().Profiles;
	}

	const HCollisionProfile* FindCollisionProfile(const std::string& Name)
	{
		for (const HCollisionProfile& Profile : GetConfig().Profiles)
		{
			if (Profile.Name == Name)
				return &Profile;
		}
		return nullptr;
	}

	const char* GetAutoCollisionProfileName(ECollisionMotionType MotionType)
	{
		switch (MotionType)
		{
		case ECollisionMotionType::Kinematic: return "WorldKinematic";
		case ECollisionMotionType::Dynamic:   return "PhysicsProp";
		default:                              return "WorldStatic";
		}
	}

	HCollisionFilterBits ResolveCollisionFilter(const HCollisionFilter& Filter, ECollisionMotionType MotionType)
	{
		if (Filter.bCustom)
			return { Filter.Layers, Filter.CollidesWith };

		const bool bAuto = Filter.Profile.empty() || Filter.Profile == "Auto";
		const HCollisionProfile* Profile = FindCollisionProfile(bAuto ? GetAutoCollisionProfileName(MotionType) : Filter.Profile);
		if (Profile == nullptr && !bAuto)
		{
			GetConfig().WarnOnce("profile " + Filter.Profile);
			Profile = FindCollisionProfile(GetAutoCollisionProfileName(MotionType));
		}
		return Profile != nullptr ? HCollisionFilterBits{ Profile->Layers, Profile->CollidesWith } : HCollisionFilterBits{ World, All };
	}

	u32 CollisionLayersFromNames(const std::vector<std::string>& Names)
	{
		const std::vector<std::string>& LayerNames = GetConfig().LayerNames;
		u32 Layers = 0;
		for (const std::string& Name : Names)
		{
			if (Name == "All")
			{
				Layers = All;
				continue;
			}

			auto It = std::find(LayerNames.begin(), LayerNames.end(), Name);
			if (Name.empty() || It == LayerNames.end())
			{
				GetConfig().WarnOnce("layer " + Name);
				continue;
			}
			Layers |= 1u << u32(It - LayerNames.begin());
		}
		return Layers;
	}

	std::vector<std::string> CollisionLayersToNames(u32 Layers)
	{
		if (Layers == All)
			return { "All" };

		std::vector<std::string> Names;
		const std::vector<std::string>& LayerNames = GetConfig().LayerNames;
		for (u32 Bit = 0; Bit < 32; Bit++)
		{
			if ((Layers & (1u << Bit)) == 0)
				continue;
			Names.push_back(LayerNames[Bit].empty() ? "Layer" + std::to_string(Bit) : LayerNames[Bit]);
		}
		return Names;
	}

}

using namespace Columbus;

CREFLECT_STRUCT_BEGIN(HCollisionFilter, "")
	CREFLECT_STRUCT_FIELD(std::string, Profile,      "Tooltip(A collision profile from the project: what the body is, what it collides with and which queries find it. Auto picks by motion type)")
	CREFLECT_STRUCT_FIELD(bool,        bCustom,      "Tooltip(Its own layers instead of a profile's)")
	CREFLECT_STRUCT_FIELD(u32,         Layers,       "Tooltip(What it is, and the queries that find it)")
	CREFLECT_STRUCT_FIELD(u32,         CollidesWith, "Tooltip(The layers it physically collides with)")
CREFLECT_STRUCT_END()
