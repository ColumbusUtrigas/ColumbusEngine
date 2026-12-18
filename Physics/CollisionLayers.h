#pragma once

#include <Core/Reflection.h>
#include <Core/Types.h>

#include <string>
#include <vector>

// Collision layers and profiles: what a body is, what it physically collides with, and which
// queries (rays) find it.
//
//   - Layers are 32 bits. The engine's are fixed below; a project names the free ones for its own
//     uses (Water, Projectile...). A body is in any number of layers.
//   - A body has Layers (what it is, and the queries that find it) and CollidesWith (what it
//     physically collides with). Two bodies collide when each one's CollidesWith has a layer of the
//     other (Bullet's group and mask).
//   - A query asks for layers: a ray finds a body in any of them. Engine features ask for their own
//     query layer (audio occlusion asks for Sound), never for a game's.
//   - A profile is a named pair of Layers and CollidesWith, so a body picks a name instead of bits.
//     The engine has default profiles; a project changes them and adds its own (Project.json).
//     Auto picks one from the body's motion type.

namespace Columbus
{

	namespace ECollisionLayer
	{
		// Bullet's own groups keep their values, so code that uses them still works
		constexpr u32 Dynamic       = 1u << 0;
		constexpr u32 World         = 1u << 1; // static geometry
		constexpr u32 Kinematic     = 1u << 2;
		constexpr u32 Debris        = 1u << 3;
		constexpr u32 Trigger       = 1u << 4;
		constexpr u32 Character     = 1u << 5;
		// Query layers
		constexpr u32 Sound         = 1u << 6; // blocks sound: audio occlusion
		constexpr u32 Visibility    = 1u << 7; // blocks sight
		// System
		constexpr u32 EditorPicking = 1u << 8; // the editor's click proxies

		constexpr u32 FirstGameBit  = 9;       // bits from here are the project's to name
		constexpr u32 All           = ~0u;
	}

	struct HCollisionProfile
	{
		std::string Name;
		u32 Layers       = 0;
		u32 CollidesWith = 0;
	};

	// Which profile a body uses. Auto picks by motion type: WorldStatic, WorldKinematic or PhysicsProp.
	// Custom uses its own bits.
	struct HCollisionFilter
	{
		std::string Profile = "Auto";
		bool bCustom      = false;
		u32  Layers       = ECollisionLayer::World;
		u32  CollidesWith = ECollisionLayer::All;
	};

	struct HCollisionFilterBits
	{
		u32 Layers       = 0;
		u32 CollidesWith = 0;
	};

	enum class ECollisionMotionType;

	// The project's layer names and profiles (EngineProject sets them when it loads). Profiles
	// replace the engine's of the same name.
	void SetCollisionConfig(const std::vector<std::string>& GameLayerNames, const std::vector<HCollisionProfile>& Profiles);

	// Every layer's name, empty for unnamed bits; and every profile, the engine's included.
	const std::vector<std::string>&       GetCollisionLayerNames();
	const std::vector<HCollisionProfile>& GetCollisionProfiles();
	const HCollisionProfile*              FindCollisionProfile(const std::string& Name);
	const char*                           GetAutoCollisionProfileName(ECollisionMotionType MotionType);

	// The bits a body uses. An unknown profile warns and falls back to Auto.
	HCollisionFilterBits ResolveCollisionFilter(const HCollisionFilter& Filter, ECollisionMotionType MotionType);

	// Layer bits from names ("World", "Sound", "All", a project's names) and back. Unknown names warn.
	u32                      CollisionLayersFromNames(const std::vector<std::string>& Names);
	std::vector<std::string> CollisionLayersToNames(u32 Layers);

}

CREFLECT_DECLARE_STRUCT(Columbus::HCollisionFilter, 1, "4F0B7C2E-91A3-4D58-B6E0-2C8F5A1D7E93");
