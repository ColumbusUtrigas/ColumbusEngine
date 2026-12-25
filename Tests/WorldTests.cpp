#include "TestFramework.h"

#include <chrono>
#include <thread>

#include "Core/Reflection.h"
#include "Core/Serialisation.h"
#include "Common/Float/Float.h"
#include "Common/Image/Image.h"
#include "Graphics/GPUResources.h"
#include "Graphics/Material.h"
#include "Graphics/World.h"
#include "Scene/ThingsPhysics.h"
#include "Scene/WorldTiles.h"
#include "Editor/WorldTileFiles.h"
#include "Scene/AssetImport.h"
#include "Scene/AssetIndex.h"
#include "Lib/STB/stb_image_write.h"
#include "Scene/TextureAsset.h"
#include "Scene/Project.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <unordered_map>

using namespace Columbus;
using Testing::GetTestWorld;

// Levels, prefab instances and ThingRefs through a real editor world: save, reload, typed
// instance templates, promotion of generic roots and prefab-local GUID remapping.

///////////////////////////////////////////////////////////////////////////////////////////////////
// Test types

class AStage1TargetThing : public AThing
{
	CREFLECT_BODY_STRUCT_VIRTUAL(AThing);
	using Super = AThing;
public:
	int Value = 0;
};
CREFLECT_DECLARE_STRUCT_WITH_PARENT_VIRTUAL(AStage1TargetThing, AThing, 1, "87B37F41-799F-47E8-A245-91433E30D641");

class AStage1RefThing : public AThing
{
	CREFLECT_BODY_STRUCT_VIRTUAL(AThing);
	using Super = AThing;
public:
	ThingRef<AStage1TargetThing> Target;
};
CREFLECT_DECLARE_STRUCT_WITH_PARENT_VIRTUAL(AStage1RefThing, AThing, 1, "960B701B-52F4-446F-BA85-03026EA0D0A8");

class AStage3PrefabRootThing : public ALevelThing
{
	CREFLECT_BODY_STRUCT_VIRTUAL(ALevelThing);
	using Super = ALevelThing;
public:
	int RootValue = 0;

	static inline std::atomic<int> PreparedCount = 0;
	static inline int              CreatedCount = 0;

	virtual void OnPrepareAsync() override
	{
		Super::OnPrepareAsync();
		PreparedCount++;
	}

	virtual void OnCreate() override
	{
		Super::OnCreate();
		CreatedCount++;
	}
};
CREFLECT_DECLARE_STRUCT_WITH_PARENT_VIRTUAL(AStage3PrefabRootThing, ALevelThing, 1, "AE8CC55C-98D4-49B7-98B8-B43E4E321E5E");

class AStage6DerivedTargetThing : public AStage1TargetThing
{
	CREFLECT_BODY_STRUCT_VIRTUAL(AStage1TargetThing);
	using Super = AStage1TargetThing;
public:
	int DerivedValue = 0;
};
CREFLECT_DECLARE_STRUCT_WITH_PARENT_VIRTUAL(AStage6DerivedTargetThing, AStage1TargetThing, 1, "66A57C2A-0D41-4B2F-88B9-315841CF6106");

class AStage6DerivedRefThing : public AThing
{
	CREFLECT_BODY_STRUCT_VIRTUAL(AThing);
	using Super = AThing;
public:
	ThingRef<AStage6DerivedTargetThing> Target;
};
CREFLECT_DECLARE_STRUCT_WITH_PARENT_VIRTUAL(AStage6DerivedRefThing, AThing, 1, "1E7A6115-2EAA-41C9-A908-A81036BA273E");

class AStage6TypedRootRefThing : public AThing
{
	CREFLECT_BODY_STRUCT_VIRTUAL(AThing);
	using Super = AThing;
public:
	ThingRef<AStage3PrefabRootThing> Root;
};
CREFLECT_DECLARE_STRUCT_WITH_PARENT_VIRTUAL(AStage6TypedRootRefThing, AThing, 1, "75D1C558-259F-44BC-9F53-E2C2F1D41E1C");

class APrefabGuidRemapRootThing : public ALevelThing
{
	CREFLECT_BODY_STRUCT_VIRTUAL(ALevelThing);
	using Super = ALevelThing;
public:
	ThingRef<ALight> PanelLight;
};
CREFLECT_DECLARE_STRUCT_WITH_PARENT_VIRTUAL(APrefabGuidRemapRootThing, ALevelThing, 1, "558C2D09-2D66-45C0-9EAB-3A1C7A60A7E9");

class APrefabGuidRemapChildRefThing : public AThing
{
	CREFLECT_BODY_STRUCT_VIRTUAL(AThing);
	using Super = AThing;
public:
	ThingRef<ALight> PanelLight;
};
CREFLECT_DECLARE_STRUCT_WITH_PARENT_VIRTUAL(APrefabGuidRemapChildRefThing, AThing, 1, "DB35136D-DC4F-4906-B897-5AF47249374B");

class APrefabGuidRemapOuterRefThing : public AThing
{
	CREFLECT_BODY_STRUCT_VIRTUAL(AThing);
	using Super = AThing;
public:
	ThingRef<ALight> InnerLight;
};
CREFLECT_DECLARE_STRUCT_WITH_PARENT_VIRTUAL(APrefabGuidRemapOuterRefThing, AThing, 1, "E0D5315D-368F-4362-8291-91BF01683236");

CREFLECT_DEFINE_VIRTUAL(AStage1TargetThing);
CREFLECT_STRUCT_BEGIN(AStage1TargetThing, "")
	CREFLECT_STRUCT_DEFINE_INSTANTIATE()
	CREFLECT_STRUCT_FIELD(int, Value, "")
CREFLECT_STRUCT_END()

CREFLECT_DEFINE_VIRTUAL(AStage1RefThing);
CREFLECT_STRUCT_BEGIN(AStage1RefThing, "")
	CREFLECT_STRUCT_DEFINE_INSTANTIATE()
	CREFLECT_STRUCT_FIELD_THINGREF(AStage1TargetThing, Target, "")
CREFLECT_STRUCT_END()

CREFLECT_DEFINE_VIRTUAL(AStage3PrefabRootThing);
CREFLECT_STRUCT_BEGIN(AStage3PrefabRootThing, "")
	CREFLECT_STRUCT_DEFINE_INSTANTIATE()
	CREFLECT_STRUCT_FIELD(int, RootValue, "")
CREFLECT_STRUCT_END()

CREFLECT_DEFINE_VIRTUAL(AStage6DerivedTargetThing);
CREFLECT_STRUCT_BEGIN(AStage6DerivedTargetThing, "")
	CREFLECT_STRUCT_DEFINE_INSTANTIATE()
	CREFLECT_STRUCT_FIELD(int, DerivedValue, "")
CREFLECT_STRUCT_END()

CREFLECT_DEFINE_VIRTUAL(AStage6DerivedRefThing);
CREFLECT_STRUCT_BEGIN(AStage6DerivedRefThing, "")
	CREFLECT_STRUCT_DEFINE_INSTANTIATE()
	CREFLECT_STRUCT_FIELD_THINGREF(AStage6DerivedTargetThing, Target, "")
CREFLECT_STRUCT_END()

CREFLECT_DEFINE_VIRTUAL(AStage6TypedRootRefThing);
CREFLECT_STRUCT_BEGIN(AStage6TypedRootRefThing, "")
	CREFLECT_STRUCT_DEFINE_INSTANTIATE()
	CREFLECT_STRUCT_FIELD_THINGREF(AStage3PrefabRootThing, Root, "")
CREFLECT_STRUCT_END()

CREFLECT_DEFINE_VIRTUAL(APrefabGuidRemapRootThing);
CREFLECT_STRUCT_BEGIN(APrefabGuidRemapRootThing, "")
	CREFLECT_STRUCT_DEFINE_INSTANTIATE()
	CREFLECT_STRUCT_FIELD_THINGREF(ALight, PanelLight, "")
CREFLECT_STRUCT_END()

CREFLECT_DEFINE_VIRTUAL(APrefabGuidRemapChildRefThing);
CREFLECT_STRUCT_BEGIN(APrefabGuidRemapChildRefThing, "")
	CREFLECT_STRUCT_DEFINE_INSTANTIATE()
	CREFLECT_STRUCT_FIELD_THINGREF(ALight, PanelLight, "")
CREFLECT_STRUCT_END()

CREFLECT_DEFINE_VIRTUAL(APrefabGuidRemapOuterRefThing);
CREFLECT_STRUCT_BEGIN(APrefabGuidRemapOuterRefThing, "")
	CREFLECT_STRUCT_DEFINE_INSTANTIATE()
	CREFLECT_STRUCT_FIELD_THINGREF(ALight, InnerLight, "")
CREFLECT_STRUCT_END()

///////////////////////////////////////////////////////////////////////////////////////////////////
// Fixtures

static std::filesystem::path GetPrefabTestDirectory()
{
	const std::filesystem::path Directory = std::filesystem::path(GCurrentProject->DataPath) / "PrefabTests";
	std::filesystem::create_directories(Directory);
	return Directory;
}

// Saved .clvl inspection. Failures report and return a value no check expects.
static bool LoadSavedLevelJson(const std::filesystem::path& Path, nlohmann::json& OutJson)
{
	std::ifstream Stream(Path);
	REQUIRE_OR_RETURN(Stream.is_open(), "Could not open saved .clvl for inspection: " + Path.string(), false);
	OutJson = nlohmann::json::parse(Stream, nullptr, false);
	REQUIRE_OR_RETURN(!OutJson.is_discarded(), "Saved .clvl is not valid JSON: " + Path.string(), false);
	return true;
}

static int CountSavedThingsInClvl(const std::filesystem::path& Path)
{
	nlohmann::json Json;
	if (!LoadSavedLevelJson(Path, Json))
		return -1;
	REQUIRE_OR_RETURN(Json.contains("things") && Json["things"].is_array(), "Saved .clvl does not contain a things array", -1);
	return (int)Json["things"].size();
}

static std::string GetSavedThingTypeGuid(const std::filesystem::path& Path, int ThingIndex)
{
	nlohmann::json Json;
	if (!LoadSavedLevelJson(Path, Json))
		return {};
	REQUIRE_OR_RETURN(Json.contains("things") && Json["things"].is_array(), "Saved .clvl does not contain a things array", {});
	REQUIRE_OR_RETURN(ThingIndex >= 0 && ThingIndex < (int)Json["things"].size(), "Saved .clvl thing index is out of range", {});
	return Json["things"][ThingIndex]["0_type_guid"].get<std::string>();
}

static std::string GetSavedInstanceTemplateTypeGuid(const std::filesystem::path& Path)
{
	nlohmann::json Json;
	if (!LoadSavedLevelJson(Path, Json))
		return {};
	REQUIRE_OR_RETURN(Json.contains("InstanceTemplate") && Json["InstanceTemplate"].is_object(), "Saved .clvl does not contain InstanceTemplate object", {});
	return Json["InstanceTemplate"]["0_type_guid"].get<std::string>();
}

static int CountThingsByExactType(EngineWorld& World, const Reflection::Struct* Type)
{
	int Count = 0;
	for (AThing* Thing : World.AllThings)
	{
		if (Thing->GetTypeVirtual() == Type)
			Count++;
	}
	return Count;
}

static int CountTransientThings(EngineWorld& World)
{
	int Count = 0;
	for (AThing* Thing : World.AllThings)
	{
		if (Thing->bTransientThing)
			Count++;
	}
	return Count;
}

static void DeleteLoadedLevelShellAfterWorldClear(HLevel*& Level)
{
	if (Level == nullptr)
		return;

	// EngineWorld::ClearWorld owns/deletes added Things. Avoid a second delete
	// when removing this temporary HLevel shell created by LoadLevelCLVL.
	Level->Things.clear();
	delete Level;
	Level = nullptr;
}

// Prefab of two flat things, a light and a volume, with no instance template. Clears the world.
static bool SaveDummyPrefab(EngineWorld& World, const std::filesystem::path& Path)
{
	World.ClearWorld();

	ALight* Light = new ALight();
	Light->World = &World;
	Light->Name = "Stage1Light";
	Light->Guid = HGuid();
	Light->Trans.Position = Vector3(0.0f, 2.0f, 0.0f);
	Light->Energy = 42.0f;
	World.AddThing(Light);

	AVolume* Volume = new AVolume();
	Volume->World = &World;
	Volume->Name = "Stage1Volume";
	Volume->Guid = HGuid();
	Volume->Trans.Position = Vector3(1.0f, 1.0f, 0.0f);
	Volume->Trans.Scale = Vector3(2.0f, 2.0f, 2.0f);
	World.AddThing(Volume);

	REQUIRE_OR_RETURN(World.AllThings.Size() == 2, "Dummy prefab source world should contain exactly two things", false);
	World.SaveWorldLevel(Path.string().c_str());
	REQUIRE_OR_RETURN(CountSavedThingsInClvl(Path) == 2, "Dummy prefab should save two flat things", false);
	return true;
}

// Prefab of one flat light whose instance template is AStage3PrefabRootThing with RootValue 314.
// Clears the world.
static bool SaveTemplatePrefab(EngineWorld& World, const std::filesystem::path& Path)
{
	World.ClearWorld();

	HLevel Metadata;
	Metadata.World = &World;
	Metadata.InstanceTemplate = new AStage3PrefabRootThing();
	Metadata.InstanceTemplate->World = &World;
	Metadata.InstanceTemplate->Name = "Stage3RootTemplate";
	Reflection::Cast<AStage3PrefabRootThing>(Metadata.InstanceTemplate)->RootValue = 314;

	ALight* Light = new ALight();
	Light->World = &World;
	Light->Name = "Stage3FlatLight";
	Light->Guid = HGuid();
	World.AddThing(Light);

	World.SaveWorldLevel(Path.string().c_str(), {}, &Metadata);
	REQUIRE_OR_RETURN(CountSavedThingsInClvl(Path) == 1, "Template prefab should save one flat thing", false);
	REQUIRE_OR_RETURN(GetSavedInstanceTemplateTypeGuid(Path) == Reflection::FindStructGuid<AStage3PrefabRootThing>(), "Template root type should persist in JSON", false);
	return true;
}

///////////////////////////////////////////////////////////////////////////////////////////////////
// Prefabs and ThingRefs

TEST_CASE(World, PrefabStage1Baseline)
{
	EngineWorld& World = GetTestWorld();
	const std::filesystem::path TestDir = GetPrefabTestDirectory();

	const std::string PrefabRelPath = "PrefabTests/stage1_dummy_prefab.clvl";
	const std::filesystem::path PrefabAbsPath = TestDir / "stage1_dummy_prefab.clvl";
	const std::filesystem::path ParentAbsPath = TestDir / "stage1_parent_level.clvl";
	const std::filesystem::path RefsAbsPath = TestDir / "stage1_thingrefs.clvl";

	CloseCurrentLevelDocument();
	World.ClearWorld();

	REQUIRE_MSG(SaveDummyPrefab(World, PrefabAbsPath), "Dummy prefab fixture could not be saved");

	World.ClearWorld();

	{
		ALevelThing* LevelInstance = World.AddLevelInstance(AssetRef<HLevel>(PrefabRelPath));
		REQUIRE_MSG(LevelInstance != nullptr, "Stage 1 generic prefab instance creation failed");
		LevelInstance->Guid = HGuid();
		LevelInstance->Name = "Stage1PrefabInstance";
		LevelInstance->Trans.Position = Vector3(3.0f, 0.0f, 0.0f);
		LevelInstance->Trans.Update();
		LevelInstance->OnUpdateRenderState();

		REQUIRE_MSG(World.AllThings.Size() == 3, "Placed prefab should expand to one saved root and two transient children");
		REQUIRE_MSG(CountThingsByExactType(World, Reflection::FindStruct<ALevelThing>()) == 1, "Placed prefab root should be a generic ALevelThing in stage 1");
		REQUIRE_MSG(CountThingsByExactType(World, Reflection::FindStruct<ALight>()) == 1, "Placed prefab should contain one transient ALight child");
		REQUIRE_MSG(CountThingsByExactType(World, Reflection::FindStruct<AVolume>()) == 1, "Placed prefab should contain one transient AVolume child");
		REQUIRE_MSG(CountTransientThings(World) == 2, "Prefab-expanded children should be transient");

		World.SaveWorldLevel(ParentAbsPath.string().c_str());
		REQUIRE_MSG(CountSavedThingsInClvl(ParentAbsPath) == 1, "Parent level should only save the top-level prefab instance");
		REQUIRE_MSG(GetSavedThingTypeGuid(ParentAbsPath, 0) == Reflection::FindStructGuid<ALevelThing>(), "Parent level saved root should be ALevelThing before typed prefabs exist");
	}

	World.ClearWorld();

	{
		AssetRef<HLevel> PrefabAsset(PrefabRelPath);
		PrefabAsset.Resolve();
		HLevel* SourceLevel = PrefabAsset.Get();
		REQUIRE_MSG(SourceLevel != nullptr, "Hierarchy regression source level did not resolve");
		REQUIRE_MSG(SourceLevel->Things.size() == 2, "Hierarchy regression source level should have two things");
		AThing* SourceParent = SourceLevel->Things[0];
		AThing* SourceChild = SourceLevel->Things[1];
		SourceParent->Children.clear();
		SourceChild->Parent = SourceParent;
		SourceParent->Children.push_back(SourceChild);

		ALevelThing* LevelInstance = World.AddLevelInstance(PrefabAsset);
		REQUIRE_MSG(LevelInstance != nullptr, "Stage 1 hierarchy prefab instance creation failed");
		LevelInstance->Guid = HGuid();
		LevelInstance->Name = "Stage1PrefabHierarchyInstance";

		REQUIRE_MSG(SourceChild->Parent == SourceParent, "ALevelThing::OnCreate must not mutate source asset child parent pointers");
		REQUIRE_MSG(SourceParent->Children.size() == 1 && SourceParent->Children[0] == SourceChild, "ALevelThing::OnCreate must not mutate source asset child arrays");

		AThing* CopiedParent = nullptr;
		AThing* CopiedChild = nullptr;
		for (AThing* Thing : LevelInstance->LevelCopy->Things)
		{
			if (Thing->Name == SourceParent->Name) CopiedParent = Thing;
			if (Thing->Name == SourceChild->Name) CopiedChild = Thing;
		}
		REQUIRE_MSG(CopiedParent != nullptr, "Hierarchy regression copied parent not found");
		REQUIRE_MSG(CopiedChild != nullptr, "Hierarchy regression copied child not found");
		REQUIRE_MSG(CopiedParent != SourceParent && CopiedChild != SourceChild, "Hierarchy regression should operate on copied Things");
		REQUIRE_MSG(CopiedChild->Parent == CopiedParent, "Copied child should point to copied parent");
		REQUIRE_MSG(CopiedParent->Children.size() == 1 && CopiedParent->Children[0] == CopiedChild, "Copied parent should point to copied child");
		REQUIRE_MSG(CopiedParent->Parent == LevelInstance, "Copied root parent should be the level instance");
		REQUIRE_MSG(CopiedChild->Parent != LevelInstance, "Copied non-root child should not be parented directly to the level instance");

		World.ClearWorld();
	}

	{
		HLevel* LoadedParent = World.LoadLevelCLVL(ParentAbsPath.string().c_str());
		REQUIRE_MSG(LoadedParent != nullptr, "Parent level reload failed");
		World.AddLevel(LoadedParent);

		REQUIRE_MSG(World.AllThings.Size() == 3, "Reloaded parent should expand prefab to root plus two transient children");
		REQUIRE_MSG(CountThingsByExactType(World, Reflection::FindStruct<ALevelThing>()) == 1, "Reloaded parent root should be ALevelThing");
		REQUIRE_MSG(CountTransientThings(World) == 2, "Reloaded prefab children should still be transient");

		World.ClearWorld();
		DeleteLoadedLevelShellAfterWorldClear(LoadedParent);
	}

	{
		World.ClearWorld();

		AStage1TargetThing* Target = new AStage1TargetThing();
		Target->World = &World;
		Target->Guid = HGuid();
		Target->Name = "Stage1ThingRefTarget";
		Target->Value = 77;
		World.AddThing(Target);

		AStage1RefThing* Ref = new AStage1RefThing();
		Ref->World = &World;
		Ref->Guid = HGuid();
		Ref->Name = "Stage1ThingRefOwner";
		Ref->Target.Guid = Target->Guid;
		World.AddThing(Ref);

		REQUIRE_MSG(Ref->Target.Thing == Target, "ThingRef should resolve when target already exists in world");
		World.SaveWorldLevel(RefsAbsPath.string().c_str());
		REQUIRE_MSG(CountSavedThingsInClvl(RefsAbsPath) == 2, "ThingRef test level should save target and ref owner");

		World.ClearWorld();

		HLevel* LoadedRefs = World.LoadLevelCLVL(RefsAbsPath.string().c_str());
		REQUIRE_MSG(LoadedRefs != nullptr, "ThingRef test level reload failed");
		World.AddLevel(LoadedRefs);

		AStage1TargetThing* ReloadedTarget = Reflection::Cast<AStage1TargetThing>(World.FindThingByType<AStage1TargetThing>());
		AStage1RefThing* ReloadedRef = Reflection::Cast<AStage1RefThing>(World.FindThingByType<AStage1RefThing>());
		REQUIRE_MSG(ReloadedTarget != nullptr, "Reloaded ThingRef target not found");
		REQUIRE_MSG(ReloadedRef != nullptr, "Reloaded ThingRef owner not found");
		REQUIRE_MSG(ReloadedRef->Target.Thing == ReloadedTarget, "ThingRef should resolve after save/reload");
		REQUIRE_MSG(ReloadedTarget->Value == 77, "Reloaded target reflected field value should persist");

		World.ClearWorld();
		DeleteLoadedLevelShellAfterWorldClear(LoadedRefs);
	}

	World.ClearWorld();
	CloseCurrentLevelDocument();
}

TEST_CASE(World, PrefabStage3TemplateMetadata)
{
	EngineWorld& World = GetTestWorld();
	const std::filesystem::path TestDir = GetPrefabTestDirectory();

	const std::filesystem::path TemplateAbsPath = TestDir / "stage3_template_prefab.clvl";

	CloseCurrentLevelDocument();
	World.ClearWorld();

	REQUIRE_MSG(SaveTemplatePrefab(World, TemplateAbsPath), "Template prefab fixture could not be saved");

	World.ClearWorld();

	HLevel* LoadedLevel = World.LoadLevelCLVL(TemplateAbsPath.string().c_str());
	REQUIRE_MSG(LoadedLevel != nullptr, "Stage 3 template level reload failed");
	REQUIRE_MSG(LoadedLevel->InstanceTemplate != nullptr, "Stage 3 InstanceTemplate should reload");
	REQUIRE_MSG(LoadedLevel->InstanceTemplate->GetTypeVirtual() == Reflection::FindStruct<AStage3PrefabRootThing>(), "Stage 3 InstanceTemplate should reload with derived type");

	AStage3PrefabRootThing* LoadedTemplate = Reflection::Cast<AStage3PrefabRootThing>(LoadedLevel->InstanceTemplate);
	REQUIRE_MSG(LoadedTemplate != nullptr, "Stage 3 template cast failed");
	REQUIRE_MSG(LoadedTemplate->RootValue == 314, "Stage 3 template reflected field should persist");
	REQUIRE_MSG(LoadedTemplate->Name == "Stage3RootTemplate", "Stage 3 template AThing field should persist");

	World.AddLevel(LoadedLevel);
	REQUIRE_MSG(CountThingsByExactType(World, Reflection::FindStruct<AStage3PrefabRootThing>()) == 0, "Opening a level must not spawn InstanceTemplate as a world thing");
	REQUIRE_MSG(CountThingsByExactType(World, Reflection::FindStruct<ALight>()) == 1, "Stage 3 flat level contents should still load");

	World.ClearWorld();
	DeleteLoadedLevelShellAfterWorldClear(LoadedLevel);
	CloseCurrentLevelDocument();
}

TEST_CASE(World, PrefabStage4TypedSpawn)
{
	EngineWorld& World = GetTestWorld();
	const std::filesystem::path TestDir = GetPrefabTestDirectory();
	const std::string TemplateRelPath = "PrefabTests/stage3_template_prefab.clvl";
	const std::filesystem::path ParentAbsPath = TestDir / "stage4_typed_parent.clvl";

	CloseCurrentLevelDocument();
	World.ClearWorld();

	REQUIRE_MSG(SaveTemplatePrefab(World, TestDir / "stage3_template_prefab.clvl"), "Template prefab fixture could not be saved");
	REQUIRE_MSG(SaveDummyPrefab(World, TestDir / "stage1_dummy_prefab.clvl"), "Dummy prefab fixture could not be saved");
	World.ClearWorld();

	{
		ALevelThing* LevelInstance = World.AddLevelInstance(AssetRef<HLevel>(TemplateRelPath));
		REQUIRE_MSG(LevelInstance != nullptr, "Stage 4 typed prefab spawn failed");
		LevelInstance->Name = "Stage4TypedPrefabInstance";
		LevelInstance->Trans.Position = Vector3(4.0f, 0.0f, 0.0f);
		LevelInstance->Trans.Update();

		REQUIRE_MSG(LevelInstance->GetTypeVirtual() == Reflection::FindStruct<AStage3PrefabRootThing>(), "Stage 4 typed spawn should use InstanceTemplate type");
		AStage3PrefabRootThing* TypedInstance = Reflection::Cast<AStage3PrefabRootThing>(LevelInstance);
		REQUIRE_MSG(TypedInstance != nullptr, "Stage 4 typed spawn cast failed");
		REQUIRE_MSG(TypedInstance->RootValue == 314, "Stage 4 typed spawn should copy template reflected fields");
		REQUIRE_MSG(TypedInstance->LevelAsset.Path == TemplateRelPath, "Stage 4 typed spawn should point at the spawned level asset");
		REQUIRE_MSG(CountThingsByExactType(World, Reflection::FindStruct<AStage3PrefabRootThing>()) == 1, "Stage 4 world should contain one typed prefab root");
		REQUIRE_MSG(CountThingsByExactType(World, Reflection::FindStruct<ALevelThing>()) == 0, "Stage 4 typed prefab root should not be saved as exact generic ALevelThing");
		REQUIRE_MSG(CountThingsByExactType(World, Reflection::FindStruct<ALight>()) == 1, "Stage 4 typed prefab should expand flat child contents");
		REQUIRE_MSG(CountTransientThings(World) == 1, "Stage 4 typed prefab child contents should be transient");

		// Level instances are saved as generic ALevelThing (placement only); the typed root and its
		// reflected fields are rebuilt from the prefab's InstanceTemplate on load. Per-instance edits to
		// template fields are therefore not persisted: this change must be gone after the reload below.
		TypedInstance->RootValue = 999;

		World.SaveWorldLevel(ParentAbsPath.string().c_str());
		REQUIRE_MSG(CountSavedThingsInClvl(ParentAbsPath) == 1, "Stage 4 parent should save only the prefab root");
		REQUIRE_MSG(GetSavedThingTypeGuid(ParentAbsPath, 0) == Reflection::FindStructGuid<ALevelThing>(), "Stage 4 parent JSON should save the root as generic ALevelThing");
	}

	World.ClearWorld();

	{
		HLevel* LoadedParent = World.LoadLevelCLVL(ParentAbsPath.string().c_str());
		REQUIRE_MSG(LoadedParent != nullptr, "Stage 4 parent reload failed");
		World.AddLevel(LoadedParent);

		AStage3PrefabRootThing* ReloadedRoot = Reflection::Cast<AStage3PrefabRootThing>(World.FindThingByType<AStage3PrefabRootThing>());
		REQUIRE_MSG(ReloadedRoot != nullptr, "Stage 4 reloaded parent should contain typed root");
		REQUIRE_MSG(ReloadedRoot->RootValue == 314, "Stage 4 reloaded typed root should take reflected fields from the template, not the instance");
		REQUIRE_MSG(ReloadedRoot->LevelAsset.Path == TemplateRelPath, "Stage 4 reloaded typed root should keep level asset path");
		REQUIRE_MSG(ReloadedRoot->Name == "Stage4TypedPrefabInstance", "Stage 4 reloaded root should keep its instance name");
		REQUIRE_MSG(ReloadedRoot->Trans.Position.X == 4.0f, "Stage 4 reloaded root should keep its instance placement");
		REQUIRE_MSG(CountThingsByExactType(World, Reflection::FindStruct<ALight>()) == 1, "Stage 4 reloaded parent should expand typed prefab child contents");
		REQUIRE_MSG(CountTransientThings(World) == 1, "Stage 4 reloaded typed prefab child contents should be transient");

		World.ClearWorld();
		DeleteLoadedLevelShellAfterWorldClear(LoadedParent);
	}

	{
		ALevelThing* GenericInstance = World.AddLevelInstance(AssetRef<HLevel>("PrefabTests/stage1_dummy_prefab.clvl"));
		REQUIRE_MSG(GenericInstance != nullptr, "Stage 4 generic fallback spawn failed");
		GenericInstance->Name = "Stage4GenericFallbackInstance";

		REQUIRE_MSG(GenericInstance->GetTypeVirtual() == Reflection::FindStruct<ALevelThing>(), "Stage 4 no-template prefabs should still spawn as generic ALevelThing");
		REQUIRE_MSG(CountThingsByExactType(World, Reflection::FindStruct<ALevelThing>()) == 1, "Stage 4 generic fallback should contain one generic root");
		REQUIRE_MSG(CountTransientThings(World) == 2, "Stage 4 generic fallback should still expand transient children");

		World.ClearWorld();
	}

	World.ClearWorld();
	CloseCurrentLevelDocument();
}

TEST_CASE(World, PrefabStage5GenericPromotion)
{
	EngineWorld& World = GetTestWorld();
	const std::filesystem::path TestDir = GetPrefabTestDirectory();
	const std::string TemplateRelPath = "PrefabTests/stage3_template_prefab.clvl";
	const std::filesystem::path OldParentAbsPath = TestDir / "stage5_old_generic_parent.clvl";
	const std::filesystem::path PromotedParentAbsPath = TestDir / "stage5_promoted_parent.clvl";

	CloseCurrentLevelDocument();
	World.ClearWorld();

	REQUIRE_MSG(SaveTemplatePrefab(World, TestDir / "stage3_template_prefab.clvl"), "Template prefab fixture could not be saved");
	World.ClearWorld();

	HGuid OldGuid;
	const Vector3 OldPosition(7.0f, 1.0f, 2.0f);

	{
		const Reflection::Struct* GenericType = Reflection::FindStruct<ALevelThing>();
		ALevelThing* OldGenericInstance = (ALevelThing*)GenericType->Constructor();
		OldGenericInstance->World = &World;
		OldGenericInstance->Guid = HGuid();
		OldGuid = OldGenericInstance->Guid;
		OldGenericInstance->Name = "Stage5OldGenericInstance";
		OldGenericInstance->LevelAsset = AssetRef<HLevel>(TemplateRelPath);
		OldGenericInstance->Trans.Position = OldPosition;
		OldGenericInstance->Trans.Update();
		OldGenericInstance->OnLoad();
		World.AddThing(OldGenericInstance);

		REQUIRE_MSG(OldGenericInstance->GetTypeVirtual() == Reflection::FindStruct<ALevelThing>(), "Stage 5 fixture should start as exact generic ALevelThing");
		World.SaveWorldLevel(OldParentAbsPath.string().c_str());
		REQUIRE_MSG(GetSavedThingTypeGuid(OldParentAbsPath, 0) == Reflection::FindStructGuid<ALevelThing>(), "Stage 5 old parent fixture should save exact generic ALevelThing");
	}

	World.ClearWorld();

	{
		HLevel* LoadedParent = World.LoadLevelCLVL(OldParentAbsPath.string().c_str());
		REQUIRE_MSG(LoadedParent != nullptr, "Stage 5 old parent reload failed");
		REQUIRE_MSG(LoadedParent->Things.size() == 1, "Stage 5 loaded parent should contain one saved root");
		REQUIRE_MSG(LoadedParent->Things[0]->GetTypeVirtual() == Reflection::FindStruct<AStage3PrefabRootThing>(), "Stage 5 load should promote generic root to typed root before AddLevel");

		AStage3PrefabRootThing* PromotedRootFromLevel = Reflection::Cast<AStage3PrefabRootThing>(LoadedParent->Things[0]);
		REQUIRE_MSG(PromotedRootFromLevel != nullptr, "Stage 5 promoted root cast failed before AddLevel");
		REQUIRE_MSG(PromotedRootFromLevel->Guid == OldGuid, "Stage 5 promotion should preserve Guid");
		REQUIRE_MSG(PromotedRootFromLevel->Name == "Stage5OldGenericInstance", "Stage 5 promotion should preserve Name");
		REQUIRE_MSG(PromotedRootFromLevel->Trans.Position.X == OldPosition.X
			&& PromotedRootFromLevel->Trans.Position.Y == OldPosition.Y
			&& PromotedRootFromLevel->Trans.Position.Z == OldPosition.Z, "Stage 5 promotion should preserve Transform");
		REQUIRE_MSG(PromotedRootFromLevel->RootValue == 314, "Stage 5 promotion should copy typed template fields");
		REQUIRE_MSG(PromotedRootFromLevel->LevelAsset.Path == TemplateRelPath, "Stage 5 promotion should preserve LevelAsset");

		World.AddLevel(LoadedParent);

		AStage3PrefabRootThing* PromotedRoot = Reflection::Cast<AStage3PrefabRootThing>(World.FindThingByType<AStage3PrefabRootThing>());
		REQUIRE_MSG(PromotedRoot != nullptr, "Stage 5 promoted root should exist in world");
		REQUIRE_MSG(CountThingsByExactType(World, Reflection::FindStruct<ALevelThing>()) == 0, "Stage 5 world should not contain exact generic root after promotion");
		REQUIRE_MSG(CountThingsByExactType(World, Reflection::FindStruct<ALight>()) == 1, "Stage 5 promoted root should expand prefab children");
		REQUIRE_MSG(CountTransientThings(World) == 1, "Stage 5 promoted prefab children should be transient");

		World.SaveWorldLevel(PromotedParentAbsPath.string().c_str());
		REQUIRE_MSG(GetSavedThingTypeGuid(PromotedParentAbsPath, 0) == Reflection::FindStructGuid<ALevelThing>(), "Stage 5 promoted root should resave as generic ALevelThing");

		World.ClearWorld();
		DeleteLoadedLevelShellAfterWorldClear(LoadedParent);
	}

	World.ClearWorld();
	CloseCurrentLevelDocument();
}

TEST_CASE(World, PrefabStage6ThingRefValidation)
{
	EngineWorld& World = GetTestWorld();
	const std::filesystem::path TestDir = GetPrefabTestDirectory();
	const std::filesystem::path ValidRefsAbsPath = TestDir / "stage6_valid_thingrefs.clvl";
	const std::filesystem::path InvalidRefsAbsPath = TestDir / "stage6_invalid_thingrefs.clvl";

	CloseCurrentLevelDocument();
	World.ClearWorld();

	{
		AStage6DerivedTargetThing* DerivedTarget = new AStage6DerivedTargetThing();
		DerivedTarget->World = &World;
		DerivedTarget->Guid = HGuid();
		DerivedTarget->Name = "Stage6DerivedTarget";
		DerivedTarget->Value = 101;
		DerivedTarget->DerivedValue = 202;
		World.AddThing(DerivedTarget);

		AStage1RefThing* BaseRef = new AStage1RefThing();
		BaseRef->World = &World;
		BaseRef->Guid = HGuid();
		BaseRef->Name = "Stage6BaseRefToDerivedTarget";
		BaseRef->Target.Guid = DerivedTarget->Guid;
		World.AddThing(BaseRef);

		REQUIRE_MSG(BaseRef->Target.Thing == DerivedTarget, "Stage 6 ThingRef<Base> should accept derived target types");

		World.SaveWorldLevel(ValidRefsAbsPath.string().c_str());
	}

	World.ClearWorld();

	{
		HLevel* LoadedValidRefs = World.LoadLevelCLVL(ValidRefsAbsPath.string().c_str());
		REQUIRE_MSG(LoadedValidRefs != nullptr, "Stage 6 valid ThingRef level reload failed");
		World.AddLevel(LoadedValidRefs);

		AStage6DerivedTargetThing* ReloadedDerivedTarget = Reflection::Cast<AStage6DerivedTargetThing>(World.FindThingByType<AStage6DerivedTargetThing>());
		AStage1RefThing* ReloadedBaseRef = Reflection::Cast<AStage1RefThing>(World.FindThingByType<AStage1RefThing>());
		REQUIRE_MSG(ReloadedDerivedTarget != nullptr, "Stage 6 reloaded derived target not found");
		REQUIRE_MSG(ReloadedBaseRef != nullptr, "Stage 6 reloaded base ref not found");
		REQUIRE_MSG(ReloadedBaseRef->Target.Thing == ReloadedDerivedTarget, "Stage 6 reloaded ThingRef<Base> should resolve to derived target");

		World.ClearWorld();
		DeleteLoadedLevelShellAfterWorldClear(LoadedValidRefs);
	}

	{
		Log::Message("[PrefabStage6] Expecting two wrong-type ThingRef errors for invalid in-memory refs");

		ALight* WrongRootTarget = new ALight();
		WrongRootTarget->World = &World;
		WrongRootTarget->Guid = HGuid();
		WrongRootTarget->Name = "Stage6WrongRootTarget";
		World.AddThing(WrongRootTarget);

		AStage6TypedRootRefThing* TypedRootRef = new AStage6TypedRootRefThing();
		TypedRootRef->World = &World;
		TypedRootRef->Guid = HGuid();
		TypedRootRef->Name = "Stage6TypedRootRefToLight";
		TypedRootRef->Root.Guid = WrongRootTarget->Guid;
		World.AddThing(TypedRootRef);

		AStage1TargetThing* BaseTarget = new AStage1TargetThing();
		BaseTarget->World = &World;
		BaseTarget->Guid = HGuid();
		BaseTarget->Name = "Stage6BaseTarget";
		World.AddThing(BaseTarget);

		AStage6DerivedRefThing* DerivedRef = new AStage6DerivedRefThing();
		DerivedRef->World = &World;
		DerivedRef->Guid = HGuid();
		DerivedRef->Name = "Stage6DerivedRefToBaseTarget";
		DerivedRef->Target.Guid = BaseTarget->Guid;
		World.AddThing(DerivedRef);

		REQUIRE_MSG(TypedRootRef->Root.Guid == WrongRootTarget->Guid, "Stage 6 invalid typed root ref should preserve saved Guid");
		REQUIRE_MSG(TypedRootRef->Root.Thing == nullptr, "Stage 6 ThingRef<AStage3PrefabRootThing> should reject unrelated ALight target");
		REQUIRE_MSG(DerivedRef->Target.Guid == BaseTarget->Guid, "Stage 6 invalid derived ref should preserve saved Guid");
		REQUIRE_MSG(DerivedRef->Target.Thing == nullptr, "Stage 6 ThingRef<Derived> should reject base target");

		World.SaveWorldLevel(InvalidRefsAbsPath.string().c_str());
	}

	World.ClearWorld();

	{
		Log::Message("[PrefabStage6] Expecting two wrong-type ThingRef errors for invalid reloaded refs");

		HLevel* LoadedInvalidRefs = World.LoadLevelCLVL(InvalidRefsAbsPath.string().c_str());
		REQUIRE_MSG(LoadedInvalidRefs != nullptr, "Stage 6 invalid ThingRef level reload failed");
		World.AddLevel(LoadedInvalidRefs);

		AStage6TypedRootRefThing* ReloadedTypedRootRef = Reflection::Cast<AStage6TypedRootRefThing>(World.FindThingByType<AStage6TypedRootRefThing>());
		AStage6DerivedRefThing* ReloadedDerivedRef = Reflection::Cast<AStage6DerivedRefThing>(World.FindThingByType<AStage6DerivedRefThing>());
		REQUIRE_MSG(ReloadedTypedRootRef != nullptr, "Stage 6 reloaded typed root ref not found");
		REQUIRE_MSG(ReloadedDerivedRef != nullptr, "Stage 6 reloaded derived ref not found");
		REQUIRE_MSG(ReloadedTypedRootRef->Root.Thing == nullptr, "Stage 6 reloaded unrelated ThingRef should remain unresolved");
		REQUIRE_MSG(ReloadedDerivedRef->Target.Thing == nullptr, "Stage 6 reloaded reverse-inheritance ThingRef should remain unresolved");

		World.ClearWorld();
		DeleteLoadedLevelShellAfterWorldClear(LoadedInvalidRefs);
	}

	World.ClearWorld();
	CloseCurrentLevelDocument();
}

template <typename T>
static T* FindLevelCopyThingByType(ALevelThing* LevelInstance)
{
	if (LevelInstance == nullptr || LevelInstance->LevelCopy == nullptr)
		return nullptr;

	for (AThing* Thing : LevelInstance->LevelCopy->Things)
	{
		if (Reflection::HasParentType(Thing->GetTypeVirtual(), Reflection::FindStruct<T>()))
			return static_cast<T*>(Thing);
	}

	return nullptr;
}

TEST_CASE(World, PrefabGuidRemap)
{
	EngineWorld& World = GetTestWorld();
	const std::filesystem::path TestDir = GetPrefabTestDirectory();

	const std::string PrefabRelPath = "PrefabTests/guid_remap_prefab.clvl";
	const std::filesystem::path PrefabAbsPath = TestDir / "guid_remap_prefab.clvl";
	const std::filesystem::path ParentAbsPath = TestDir / "guid_remap_parent.clvl";

	CloseCurrentLevelDocument();
	World.ClearWorld();

	HGuid SourceLightGuid;

	{
		ALight* SourceLight = new ALight();
		SourceLight->World = &World;
		SourceLight->Guid = HGuid();
		SourceLightGuid = SourceLight->Guid;
		SourceLight->Name = "GuidRemapPanelLight";
		SourceLight->Energy = 11.0f;
		World.AddThing(SourceLight);

		APrefabGuidRemapChildRefThing* SourceChildRef = new APrefabGuidRemapChildRefThing();
		SourceChildRef->World = &World;
		SourceChildRef->Guid = HGuid();
		SourceChildRef->Name = "GuidRemapChildRef";
		SourceChildRef->PanelLight.Guid = SourceLightGuid;
		World.AddThing(SourceChildRef);

		REQUIRE_MSG(SourceChildRef->PanelLight.Thing == SourceLight, "Prefab GUID remap source child ref should resolve before save");

		HLevel Metadata;
		Metadata.World = &World;
		Metadata.InstanceTemplate = new APrefabGuidRemapRootThing();
		Metadata.InstanceTemplate->World = &World;
		Metadata.InstanceTemplate->Guid = HGuid();
		Metadata.InstanceTemplate->Name = "GuidRemapRootTemplate";
		Reflection::Cast<APrefabGuidRemapRootThing>(Metadata.InstanceTemplate)->PanelLight.Guid = SourceLightGuid;

		World.SaveWorldLevel(PrefabAbsPath.string().c_str(), {}, &Metadata);
		REQUIRE_MSG(CountSavedThingsInClvl(PrefabAbsPath) == 2, "Prefab GUID remap source prefab should save two flat things");
	}

	World.ClearWorld();

	AssetRef<HLevel> PrefabAsset(PrefabRelPath);
	PrefabAsset.Resolve();
	HLevel* SourceLevel = PrefabAsset.Get();
	REQUIRE_MSG(SourceLevel != nullptr, "Prefab GUID remap source level did not resolve");

	APrefabGuidRemapRootThing* InstanceA = Reflection::Cast<APrefabGuidRemapRootThing>(World.AddLevelInstance(PrefabAsset));
	APrefabGuidRemapRootThing* InstanceB = Reflection::Cast<APrefabGuidRemapRootThing>(World.AddLevelInstance(PrefabAsset));
	REQUIRE_MSG(InstanceA != nullptr && InstanceB != nullptr, "Prefab GUID remap typed instances should spawn");
	REQUIRE_MSG(InstanceA->Guid != InstanceB->Guid, "Prefab GUID remap typed roots should get unique runtime GUIDs");

	ALight* LightA = InstanceA->PanelLight.Thing;
	ALight* LightB = InstanceB->PanelLight.Thing;
	REQUIRE_MSG(LightA != nullptr && LightB != nullptr, "Prefab GUID remap root refs should resolve to copied lights");
	REQUIRE_MSG(LightA != LightB, "Prefab GUID remap multiple instances should resolve to different copied lights");
	REQUIRE_MSG(LightA->Guid != LightB->Guid, "Prefab GUID remap copied lights should have unique runtime GUIDs");
	REQUIRE_MSG(LightA->Guid != SourceLightGuid && LightB->Guid != SourceLightGuid, "Prefab GUID remap copied lights should not reuse source asset GUIDs");
	REQUIRE_MSG(InstanceA->PanelLight.Guid == SourceLightGuid && InstanceB->PanelLight.Guid == SourceLightGuid, "Prefab GUID remap root refs should preserve source asset GUIDs for serialization");
	REQUIRE_MSG(LightA->bTransientThing && LightB->bTransientThing, "Prefab GUID remap copied lights should be transient");

	APrefabGuidRemapChildRefThing* ChildRefA = FindLevelCopyThingByType<APrefabGuidRemapChildRefThing>(InstanceA);
	APrefabGuidRemapChildRefThing* ChildRefB = FindLevelCopyThingByType<APrefabGuidRemapChildRefThing>(InstanceB);
	REQUIRE_MSG(ChildRefA != nullptr && ChildRefB != nullptr, "Prefab GUID remap child ref things should exist in both instances");
	REQUIRE_MSG(ChildRefA->PanelLight.Thing == LightA, "Prefab GUID remap child ref A should point to instance A light");
	REQUIRE_MSG(ChildRefB->PanelLight.Thing == LightB, "Prefab GUID remap child ref B should point to instance B light");
	REQUIRE_MSG(ChildRefA->PanelLight.Guid == SourceLightGuid && ChildRefB->PanelLight.Guid == SourceLightGuid, "Prefab GUID remap child refs should preserve source asset GUIDs");

	APrefabGuidRemapChildRefThing* SourceChildRef = nullptr;
	for (AThing* Thing : SourceLevel->Things)
	{
		if (Reflection::HasParentType(Thing->GetTypeVirtual(), Reflection::FindStruct<APrefabGuidRemapChildRefThing>()))
			SourceChildRef = static_cast<APrefabGuidRemapChildRefThing*>(Thing);
	}
	REQUIRE_MSG(SourceChildRef != nullptr, "Prefab GUID remap source child ref should still exist");
	REQUIRE_MSG(SourceChildRef->PanelLight.Guid == SourceLightGuid, "Prefab GUID remap should not mutate source asset ThingRef GUIDs");

	World.SaveWorldLevel(ParentAbsPath.string().c_str());
	REQUIRE_MSG(CountSavedThingsInClvl(ParentAbsPath) == 2, "Prefab GUID remap parent level should save only two prefab roots");

	World.ClearWorld();

	{
		HLevel* LoadedParent = World.LoadLevelCLVL(ParentAbsPath.string().c_str());
		REQUIRE_MSG(LoadedParent != nullptr, "Prefab GUID remap parent reload failed");
		World.AddLevel(LoadedParent);

		std::vector<APrefabGuidRemapRootThing*> ReloadedRoots;
		for (AThing* Thing : World.AllThings)
		{
			if (Reflection::HasParentType(Thing->GetTypeVirtual(), Reflection::FindStruct<APrefabGuidRemapRootThing>()))
				ReloadedRoots.push_back(static_cast<APrefabGuidRemapRootThing*>(Thing));
		}

		REQUIRE_MSG(ReloadedRoots.size() == 2, "Prefab GUID remap reloaded parent should contain two typed roots");
		REQUIRE_MSG(ReloadedRoots[0]->PanelLight.Thing != nullptr && ReloadedRoots[1]->PanelLight.Thing != nullptr, "Prefab GUID remap reloaded root refs should resolve");
		REQUIRE_MSG(ReloadedRoots[0]->PanelLight.Thing != ReloadedRoots[1]->PanelLight.Thing, "Prefab GUID remap reloaded roots should point to separate copied lights");
		REQUIRE_MSG(ReloadedRoots[0]->PanelLight.Guid == SourceLightGuid && ReloadedRoots[1]->PanelLight.Guid == SourceLightGuid, "Prefab GUID remap reloaded refs should keep source GUIDs");

		World.ClearWorld();
		DeleteLoadedLevelShellAfterWorldClear(LoadedParent);
	}

	InstanceA = Reflection::Cast<APrefabGuidRemapRootThing>(World.AddLevelInstance(PrefabAsset));
	REQUIRE_MSG(InstanceA != nullptr && InstanceA->PanelLight.Thing != nullptr, "Prefab GUID remap instance should respawn for boundary test");
	LightA = InstanceA->PanelLight.Thing;

	Log::Message("[PrefabGuidRemap] Expecting one transient-child reference error for outer-level direct ref");

	APrefabGuidRemapOuterRefThing* OuterRef = new APrefabGuidRemapOuterRefThing();
	OuterRef->World = &World;
	OuterRef->Guid = HGuid();
	OuterRef->Name = "GuidRemapOuterRefToInnerLight";
	OuterRef->InnerLight.Guid = LightA->Guid;
	World.AddThing(OuterRef);

	REQUIRE_MSG(OuterRef->InnerLight.Guid == LightA->Guid, "Prefab GUID remap outer invalid ref should preserve saved Guid");
	REQUIRE_MSG(OuterRef->InnerLight.Thing == nullptr, "Prefab GUID remap outer level should not resolve refs to transient inner children");

	World.ClearWorld();
	CloseCurrentLevelDocument();
}

///////////////////////////////////////////////////////////////////////////////////////////////////
// Shared GPU tables

// A hot-reloaded texture or material keeps its GPUResources slot: materials keep sampling the
// reloaded texture and meshes keep drawing the reloaded material, without repacking.
TEST_CASE(World, AssetReloadKeepsGPUSlots)
{
	EngineWorld&  World     = GetTestWorld();
	GPUResources& Resources = *World.Device->Resources;

	const std::filesystem::path Directory = std::filesystem::path(GCurrentProject->DataPath) / "ReloadTests";
	std::filesystem::create_directories(Directory);

	{
		Image Pixels;
		Pixels.AllocImage(4, 4, 1, 1, TextureFormat::RGBA8, ImageType::Image2D);
		memset(Pixels.Data, 200, Pixels.GetFullSize());

		Texture2* Source = ImportTextureAssetFromImage(Pixels, "albedo");
		REQUIRE(Source != nullptr);
		const bool bSaved = SaveTextureAssetToFile(*Source, (Directory / "albedo.cas").string().c_str());
		delete Source;
		REQUIRE(bSaved);
	}

	{
		Material Source;
		Source.AlbedoFactor = Vector4(1.0f);
		Source.Albedo.Path  = "ReloadTests/albedo.cas";

		nlohmann::json Json;
		Reflection_SerialiseStructJson((char*)&Source, Reflection::FindStruct<Material>(), Json);
		std::ofstream(Directory / "reload.mat") << Json;
	}

	AssetRef<Material> Mat("ReloadTests/reload.mat");
	Mat.Resolve();
	REQUIRE_MSG(Mat.IsValid(), "the material should load");
	REQUIRE_MSG(Mat->Albedo.IsValid(), "the material's albedo texture should load");

	const Texture2* OldTexture   = Mat->Albedo.Get();
	const int       TextureSlot  = Resources.Slot(OldTexture->GPU);
	const int       MaterialSlot = Resources.Slot(Mat->GPU);
	REQUIRE(TextureSlot != GPUResources::InvalidSlot && MaterialSlot != GPUResources::InvalidSlot);
	CHECK(Resources.GetMaterial(Mat->GPU)->AlbedoId == TextureSlot);

	REQUIRE(AssetSystem::Get().ReloadAsset("ReloadTests/albedo.cas"));
	CHECK_MSG(Mat->Albedo.Get() != OldTexture, "the reload should create a new texture object");
	CHECK_MSG(Resources.Slot(Mat->Albedo->GPU) == TextureSlot, "the reloaded texture should keep its slot");

	REQUIRE(AssetSystem::Get().ReloadAsset("ReloadTests/reload.mat"));
	CHECK_MSG(Resources.Slot(Mat->GPU) == MaterialSlot, "the reloaded material should keep its slot");
	CHECK(Resources.GetMaterial(Mat->GPU)->AlbedoId == TextureSlot);

	// past the retire window: the unloaders of the old objects must not have released the slots
	for (int Frame = 0; Frame <= MaxFramesInFlight + 1; Frame++)
	{
		World.Device->BeginFrame();
	}
	CHECK(Resources.Slot(Mat->Albedo->GPU) == TextureSlot);
	CHECK(Resources.Slot(Mat->GPU) == MaterialSlot);
}

///////////////////////////////////////////////////////////////////////////////////////////////////
// Thing hierarchy

static ALight* AddHierarchyTestLight(EngineWorld& World, const char* Name, const Vector3& Position)
{
	ALight* Light = new ALight();
	Light->World = &World;
	Light->Name = Name;
	Light->Trans.Position = Position;
	World.AddThing(Light);
	return Light;
}

static bool IsNear(const Vector3& A, const Vector3& B)
{
	return fabsf(A.X - B.X) < 1e-3f && fabsf(A.Y - B.Y) < 1e-3f && fabsf(A.Z - B.Z) < 1e-3f;
}

TEST_CASE(World, ThingParentKeepsWorldTransform)
{
	EngineWorld& World = GetTestWorld();
	CloseCurrentLevelDocument();
	World.ClearWorld();

	ALight* Parent = AddHierarchyTestLight(World, "Parent", Vector3(10.0f, 0.0f, 0.0f));
	ALight* Child = AddHierarchyTestLight(World, "Child", Vector3(12.0f, 0.0f, 0.0f));
	Parent->Trans.Rotation = Quaternion(Vector3(0.0f, 90.0f, 0.0f));
	Parent->MarkTransformDirty();
	Child->bRenderStateDirty = false;

	REQUIRE(World.SetThingParent(Child, Parent));
	CHECK(Child->Parent == Parent && Parent->Children.size() == 1 && Parent->Children[0] == Child);
	CHECK(Child->IsChildOf(Parent) && !Parent->IsChildOf(Child));
	CHECK_MSG(IsNear(Child->GetWorldTransform().Position, Vector3(12.0f, 0.0f, 0.0f)), "attaching keeps where the thing is");
	CHECK_MSG(Child->bRenderStateDirty, "attaching marks the render state dirty");

	Transform Moved = Parent->GetWorldTransform();
	Moved.Position = Vector3(20.0f, 0.0f, 0.0f);
	Child->bRenderStateDirty = false;
	Parent->SetWorldTransform(Moved);
	CHECK_MSG(IsNear(Child->GetWorldTransform().Position, Vector3(22.0f, 0.0f, 0.0f)), "a child moves with its parent");
	CHECK(Parent->bRenderStateDirty);

	CHECK_MSG(!World.SetThingParent(Parent, Child), "a thing cannot be attached below itself");
	CHECK(!World.SetThingParent(Parent, Parent));
	CHECK(Parent->Parent == nullptr);

	REQUIRE(World.SetThingParent(Child, nullptr));
	CHECK(Child->Parent == nullptr && Parent->Children.empty());
	CHECK_MSG(IsNear(Child->Trans.Position, Vector3(22.0f, 0.0f, 0.0f)), "detaching keeps where the thing is");

	REQUIRE(World.SetThingParent(Child, Parent, false));
	CHECK_MSG(IsNear(Child->Trans.Position, Vector3(22.0f, 0.0f, 0.0f)), "without keeping the world transform, Trans is kept");

	World.DeleteThing(Parent->StableId);
	CHECK_MSG(World.AllThings.Size() == 0, "deleting a parent deletes its children");
	World.ClearWorld();
}

TEST_CASE(World, ThingParentsSaveAndLoad)
{
	EngineWorld& World = GetTestWorld();
	CloseCurrentLevelDocument();
	World.ClearWorld();
	const std::filesystem::path Path = GetPrefabTestDirectory() / "hierarchy.clvl";

	// Added (and saved) children first: loading must not depend on the order.
	ALight* Bottom = AddHierarchyTestLight(World, "Bottom", Vector3(1.0f, 2.0f, 3.0f));
	ALight* Middle = AddHierarchyTestLight(World, "Middle", Vector3(1.0f, 2.0f, 0.0f));
	ALight* Top = AddHierarchyTestLight(World, "Top", Vector3(1.0f, 0.0f, 0.0f));
	ALight* Alone = AddHierarchyTestLight(World, "Alone", Vector3(5.0f, 0.0f, 0.0f));
	REQUIRE(World.SetThingParent(Middle, Top) && World.SetThingParent(Bottom, Middle));
	const u64 TopGuid = Top->Guid, MiddleGuid = Middle->Guid, BottomGuid = Bottom->Guid, AloneGuid = Alone->Guid;
	World.SaveWorldLevel(Path.string().c_str());

	nlohmann::json Json;
	REQUIRE(LoadSavedLevelJson(Path, Json));
	for (const nlohmann::json& Thing : Json["things"])
	{
		const u64 Guid = Thing["1_Guid"].get<u64>();
		const u64 Parent = Thing.contains("1_Parent") ? Thing["1_Parent"].get<u64>() : 0;
		CHECK_MSG(Parent == (Guid == MiddleGuid ? TopGuid : Guid == BottomGuid ? MiddleGuid : 0), "each thing saves only its parent's GUID");
		CHECK_MSG(!Thing.contains("Children"), "children are not saved");
	}

	World.ClearWorld();
	HLevel* Level = World.LoadLevelCLVL(Path.string().c_str());
	REQUIRE(Level != nullptr && Level->Things.size() == 4);
	World.AddLevel(Level);
	AThing* LoadedTop = World.FindThingByGuid(TopGuid);
	AThing* LoadedMiddle = World.FindThingByGuid(MiddleGuid);
	AThing* LoadedBottom = World.FindThingByGuid(BottomGuid);
	AThing* LoadedAlone = World.FindThingByGuid(AloneGuid);
	REQUIRE(LoadedTop && LoadedMiddle && LoadedBottom && LoadedAlone);
	CHECK(LoadedTop->Parent == nullptr && LoadedAlone->Parent == nullptr);
	CHECK(LoadedMiddle->Parent == LoadedTop && LoadedBottom->Parent == LoadedMiddle);
	CHECK(LoadedTop->Children.size() == 1 && LoadedMiddle->Children.size() == 1 && LoadedAlone->Children.empty());
	CHECK(IsNear(LoadedBottom->Trans.Position, Vector3(0.0f, 0.0f, 3.0f)));
	CHECK(IsNear(LoadedBottom->GetWorldTransform().Position, Vector3(1.0f, 2.0f, 3.0f)));

	// A parent that is not in the level leaves the thing at the top level.
	Json["things"][0]["1_Parent"] = (u64)HGuid();
	{
		std::ofstream Stream(Path);
		Stream << Json;
	}
	World.ClearWorld();
	DeleteLoadedLevelShellAfterWorldClear(Level);
	Level = World.LoadLevelCLVL(Path.string().c_str());
	REQUIRE(Level != nullptr && Level->Things.size() == 4);
	CHECK(Level->Things[0]->Parent == nullptr);
	World.AddLevel(Level);
	World.ClearWorld();
	DeleteLoadedLevelShellAfterWorldClear(Level);
}

///////////////////////////////////////////////////////////////////////////////////////////////////
// Play In Editor world swap

// The editor's level reloaded as a game world and back: the same things, GUIDs and hierarchy each
// way, the world's type switched first, and what the game added gone afterwards.
TEST_CASE(World, ReloadLevelSwapsWorldType)
{
	EngineWorld& World = GetTestWorld();
	const EWorldType OriginalType = World.WorldType;
	CloseCurrentLevelDocument();
	World.ClearWorld();
	World.WorldType = EWorldType::Editor;

	ALight* Top = AddHierarchyTestLight(World, "Top", Vector3(1.0f, 0.0f, 0.0f));
	ALight* Child = AddHierarchyTestLight(World, "Child", Vector3(1.0f, 2.0f, 0.0f));
	REQUIRE(World.SetThingParent(Child, Top));
	const u64 TopGuid = Top->Guid, ChildGuid = Child->Guid;
	const std::string Snapshot = World.SaveWorldLevelToString();

	HLevel* GameLevel = World.ReloadLevel(Snapshot, EWorldType::Game);
	REQUIRE(GameLevel != nullptr);
	CHECK(World.WorldType == EWorldType::Game);
	CHECK(World.AllThings.Size() == 2);
	AThing* GameTop = World.FindThingByGuid(TopGuid);
	AThing* GameChild = World.FindThingByGuid(ChildGuid);
	REQUIRE(GameTop != nullptr && GameChild != nullptr);
	CHECK(GameChild->Parent == GameTop);
	CHECK(IsNear(GameChild->GetWorldTransform().Position, Vector3(1.0f, 2.0f, 0.0f)));

	AddHierarchyTestLight(World, "Spawned while playing", Vector3(0.0f));
	GameChild->Name = "Renamed while playing";

	HLevel* EditorLevel = World.ReloadLevel(Snapshot, EWorldType::Editor);
	REQUIRE(EditorLevel != nullptr);
	CHECK(World.WorldType == EWorldType::Editor);
	CHECK_MSG(World.AllThings.Size() == 2, "what the game added is gone");
	CHECK_MSG(World.SaveWorldLevelToString() == Snapshot, "the level is back as it was saved");

	World.ClearWorld();
	delete GameLevel; // their things were the world's
	delete EditorLevel;
	World.WorldType = OriginalType;
}

// What is loaded while an HAssetKeepAlive exists stays loaded without references, and is found
// loaded (the same object) when referenced again.
TEST_CASE(World, AssetKeepAliveKeepsAssetsLoaded)
{
	GetTestWorld();
	const std::filesystem::path Directory = std::filesystem::path(GCurrentProject->DataPath) / "KeepAliveTests";
	std::filesystem::create_directories(Directory);
	{
		Image Pixels;
		Pixels.AllocImage(4, 4, 1, 1, TextureFormat::RGBA8, ImageType::Image2D);
		memset(Pixels.Data, 100, Pixels.GetFullSize());
		Texture2* Source = ImportTextureAssetFromImage(Pixels, "kept");
		REQUIRE(Source != nullptr);
		const bool bSaved = SaveTextureAssetToFile(*Source, (Directory / "kept.cas").string().c_str());
		delete Source;
		REQUIRE(bSaved);
	}

	const char* Path = "KeepAliveTests/kept.cas";
	AssetSystem& Assets = AssetSystem::Get();
	AssetRef<Texture2> Ref(Path);
	Ref.Resolve();
	REQUIRE(Ref.IsValid());
	const Texture2* Loaded = Ref.Get();

	{
		HAssetKeepAlive KeepAssets;
		Ref.Unload();
		CHECK_MSG(Assets.HasPath(Path), "kept loaded with no reference left");

		AssetRef<Texture2> Again(Path);
		Again.Resolve();
		CHECK_MSG(Again.Get() == Loaded, "referenced again, it is the loaded one");
	}
	CHECK_MSG(!Assets.HasPath(Path), "unloaded once neither a reference nor the keep-alive holds it");
}

// Things attached to a prefab instance are not the prefab's: rebuilding it for another prefab keeps
// them, and the old prefab's things go.
TEST_CASE(World, PrefabInstanceKeepsAttachedThings)
{
	EngineWorld& World = GetTestWorld();
	CloseCurrentLevelDocument();
	const std::filesystem::path TestDir = GetPrefabTestDirectory();
	REQUIRE(SaveDummyPrefab(World, TestDir / "attach_two.clvl"));
	World.ClearWorld();
	AddHierarchyTestLight(World, "OnlyLight", Vector3(0.0f));
	World.SaveWorldLevel((TestDir / "attach_one.clvl").string().c_str());
	World.ClearWorld();

	ALevelThing* Instance = World.AddLevelInstance(AssetRef<HLevel>("PrefabTests/attach_two.clvl"));
	REQUIRE(Instance != nullptr);
	ALight* Attached = AddHierarchyTestLight(World, "Attached", Vector3(0.0f, 1.0f, 0.0f));
	REQUIRE(World.SetThingParent(Attached, Instance));
	REQUIRE(World.AllThings.Size() == 4 && CountTransientThings(World) == 2);

	Instance->LevelAsset = AssetRef<HLevel>("PrefabTests/attach_one.clvl");
	Instance->LevelAsset.Resolve();
	Instance->OnUiPropertyChange();
	CHECK_MSG(World.AllThings.Size() == 3 && CountTransientThings(World) == 1, "the old prefab's things are deleted, the new one's added");
	CHECK_MSG(Attached->Parent == Instance && std::find(Instance->Children.begin(), Instance->Children.end(), Attached) != Instance->Children.end(), "the attached thing stays");
	CHECK(Instance->Children.size() == 2);

	World.DeleteThing(Instance->StableId);
	CHECK_MSG(World.AllThings.Size() == 0, "deleting the instance deletes what is attached to it");
	World.ClearWorld();
}

// A thing attached to a prefab instance saves with the level (the instance's own things do not) and
// loads under the instance beside the prefab's things again; for a typed prefab too, whose loaded
// instance is replaced by one built from the template.
TEST_CASE(World, PrefabInstanceAttachedThingsSaveAndLoad)
{
	EngineWorld& World = GetTestWorld();
	CloseCurrentLevelDocument();
	const std::filesystem::path TestDir = GetPrefabTestDirectory();
	REQUIRE(SaveDummyPrefab(World, TestDir / "attach_saved_generic.clvl"));
	REQUIRE(SaveTemplatePrefab(World, TestDir / "attach_saved_typed.clvl"));
	World.ClearWorld();

	struct HPlaced { u64 Instance = 0; u64 Attached = 0; int PrefabThings = 0; };
	std::vector<HPlaced> Placed;
	float X = 0.0f;
	for (const char* Prefab : { "PrefabTests/attach_saved_generic.clvl", "PrefabTests/attach_saved_typed.clvl" })
	{
		ALevelThing* Instance = World.AddLevelInstance(AssetRef<HLevel>(Prefab));
		REQUIRE(Instance != nullptr);
		X += 10.0f;
		Instance->Trans.Position = Vector3(X, 0.0f, 0.0f);
		Instance->MarkTransformDirty();
		const int PrefabThings = (int)Instance->Children.size();
		ALight* Attached = AddHierarchyTestLight(World, "AttachedToPrefab", Vector3(X, 3.0f, 0.0f));
		REQUIRE(World.SetThingParent(Attached, Instance));
		Placed.push_back({ (u64)Instance->Guid, (u64)Attached->Guid, PrefabThings });
	}
	const std::filesystem::path Path = TestDir / "attach_saved_level.clvl";
	World.SaveWorldLevel(Path.string().c_str());
	CHECK_MSG(CountSavedThingsInClvl(Path) == 4, "the instances and the attached things; not the prefabs' things");
	World.ClearWorld();

	HLevel* Level = World.LoadLevelCLVL(Path.string().c_str());
	REQUIRE(Level != nullptr);
	World.AddLevel(Level);
	X = 0.0f;
	for (const HPlaced& Expected : Placed)
	{
		X += 10.0f;
		ALevelThing* Instance = World.FindThingByGuid<ALevelThing>(Expected.Instance);
		AThing* Attached = World.FindThingByGuid(Expected.Attached);
		REQUIRE(Instance != nullptr && Attached != nullptr);
		CHECK_MSG(Attached->Parent == Instance, "the attached thing is under the instance again");
		CHECK_MSG((int)Instance->Children.size() == Expected.PrefabThings + 1, "beside all of the prefab's things");
		CHECK(IsNear(Attached->GetWorldTransform().Position, Vector3(X, 3.0f, 0.0f)));
	}
	CHECK(Reflection::Cast<AStage3PrefabRootThing>(World.FindThingByGuid(Placed[1].Instance)) != nullptr);

	World.ClearWorld();
	DeleteLoadedLevelShellAfterWorldClear(Level);
}

// The glTF node tree as things: groups as plain things, local transforms, a light on a mesh node
// under the mesh, and empty leaves left out. A primitive without a material gets an empty one.
TEST_CASE(World, GltfImportKeepsNodeTree)
{
	EngineWorld& World = GetTestWorld();
	CloseCurrentLevelDocument();
	World.ClearWorld();
	const std::filesystem::path Directory = std::filesystem::path(GCurrentProject->DataPath) / "ImportTests";
	std::filesystem::remove_all(Directory);
	std::filesystem::create_directories(Directory / "Source");

	const float Positions[9] = { -1, 0, 0, 1, 0, 0, 0, 1, 0 };
	const u16 Indices[3] = { 0, 1, 2 };
	{
		std::ofstream Bin(Directory / "Source" / "nested.bin", std::ios::binary);
		Bin.write((const char*)Positions, sizeof(Positions));
		Bin.write((const char*)Indices, sizeof(Indices));
	}
	nlohmann::json Gltf = nlohmann::json::parse(R"({
		"asset": { "version": "2.0" }, "scene": 0, "scenes": [ { "nodes": [ 0, 4 ] } ],
		"extensionsUsed": [ "KHR_lights_punctual" ],
		"extensions": { "KHR_lights_punctual": { "lights": [ { "type": "point", "color": [ 1, 1, 1 ], "intensity": 5 } ] } },
		"nodes": [
			{ "name": "Group", "translation": [ 10, 0, 0 ], "children": [ 1, 3 ] },
			{ "name": "Body", "mesh": 0, "translation": [ 0, 2, 0 ], "children": [ 2 ] },
			{ "name": "Lamp", "translation": [ 0, 0, 1 ], "extensions": { "KHR_lights_punctual": { "light": 0 } } },
			{ "name": "Bone", "translation": [ 0, 5, 0 ] },
			{ "name": "Both", "mesh": 1, "translation": [ 5, 0, 0 ], "extensions": { "KHR_lights_punctual": { "light": 0 } } }
		],
		"materials": [ { "name": "White", "pbrMetallicRoughness": { "baseColorFactor": [ 1, 1, 1, 1 ] } } ],
		"meshes": [
			{ "name": "Triangle", "primitives": [ { "attributes": { "POSITION": 0 }, "indices": 1, "material": 0 } ] },
			{ "name": "Bare", "primitives": [ { "attributes": { "POSITION": 0 }, "indices": 1 } ] }
		],
		"buffers": [ { "uri": "nested.bin", "byteLength": 42 } ],
		"bufferViews": [ { "buffer": 0, "byteOffset": 0, "byteLength": 36 }, { "buffer": 0, "byteOffset": 36, "byteLength": 6 } ],
		"accessors": [
			{ "bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [ -1, 0, 0 ], "max": [ 1, 1, 0 ] },
			{ "bufferView": 1, "componentType": 5123, "count": 3, "type": "SCALAR" }
		]
	})");
	{
		std::ofstream Stream(Directory / "Source" / "nested.gltf");
		Stream << Gltf;
	}

	const Assets::HGltfImportResult Result = Assets::ImportLevel((Directory / "Source" / "nested.gltf").string().c_str(), (Directory / "nested").string().c_str());
	REQUIRE_MSG(Result.Success, "the glTF imports");

	HLevel* Level = World.LoadLevelCLVL(Result.LevelPath.c_str());
	REQUIRE(Level != nullptr);
	World.AddLevel(Level);
	auto Find = [&World](const char* Name, const Reflection::Struct* Type) -> AThing*
	{
		for (AThing* Thing : World.AllThings)
		{
			if (Thing->Name == Name && Thing->GetTypeVirtual() == Type)
				return Thing;
		}
		return nullptr;
	};
	CHECK_MSG(World.AllThings.Size() == 5, "Group, Body, Lamp, Both and Both's light; the empty Bone is left out");

	AThing* Group = Find("Group", Reflection::FindStruct<AThing>());
	AThing* Body = Find("Body", Reflection::FindStruct<AMeshInstance>());
	AThing* Lamp = Find("Lamp", Reflection::FindStruct<ALight>());
	AThing* Both = Find("Both", Reflection::FindStruct<AMeshInstance>());
	AThing* BothLight = Find("Both", Reflection::FindStruct<ALight>());
	REQUIRE(Group && Body && Lamp && Both && BothLight);
	CHECK(Group->Parent == nullptr && Body->Parent == Group && Lamp->Parent == Body);
	CHECK(Both->Parent == nullptr && BothLight->Parent == Both);
	CHECK_MSG(IsNear(Body->Trans.Position, Vector3(0.0f, 2.0f, 0.0f)), "things keep their node's local transform");
	CHECK(IsNear(Lamp->GetWorldTransform().Position, Vector3(10.0f, 2.0f, 1.0f)));
	CHECK(IsNear(BothLight->Trans.Position, Vector3(0.0f)) && IsNear(BothLight->GetWorldTransform().Position, Vector3(5.0f, 0.0f, 0.0f)));
	AMeshInstance* BareMesh = Reflection::Cast<AMeshInstance>(Both);
	CHECK_MSG(BareMesh->Mesh->Primitives[0].DefaultMaterial.IsValid() && BareMesh->Mesh->Primitives[0].DefaultMaterial.Path.ends_with("Materials/Default.mat"), "a primitive without a glTF material gets the empty one");

	World.ClearWorld();
	DeleteLoadedLevelShellAfterWorldClear(Level);
}

///////////////////////////////////////////////////////////////////////////////////////////////////
// Asset index

namespace
{
	void WriteTestTextFile(const std::filesystem::path& Path, const std::string& Text)
	{
		std::filesystem::create_directories(Path.parent_path());
		std::ofstream File(Path, std::ios::binary);
		File << Text;
	}

	// Two primitives (3 + 5 vertices, 3 + 6 indices) using one material, so array counts sum
	bool WriteTestIndexMesh(const std::filesystem::path& Path, int ExtraVertices = 0)
	{
		std::filesystem::create_directories(Path.parent_path());
		Mesh2 Mesh;
		Mesh.SourcePath = "Source/Crate.gltf";
		Mesh.Primitives.resize(2);
		Mesh.Primitives[0].DefaultMaterial = AssetRef<Material>("Index/Materials/Wood.mat");
		Mesh.Primitives[0].CPU.Vertices.resize(3);
		Mesh.Primitives[0].CPU.Indices = { 0, 1, 2 };
		Mesh.Primitives[1].DefaultMaterial = AssetRef<Material>("Index/Materials/Wood.mat");
		Mesh.Primitives[1].CPU.Vertices.resize(5 + ExtraVertices);
		Mesh.Primitives[1].CPU.Indices = { 0, 1, 2, 2, 3, 4 };

		DataStream Stream = DataStream::CreateFromFile(Path.string().c_str(), "wb");
		return Stream.IsValid() && Reflection_SerialiseStructBinary(Stream, Mesh);
	}

	const HAssetIndexFact* FindIndexFact(const std::vector<HAssetIndexFact>& Facts, const char* Key)
	{
		auto Found = std::find_if(Facts.begin(), Facts.end(), [Key](const HAssetIndexFact& Fact) { return Fact.Key == Key; });
		return Found == Facts.end() ? nullptr : &*Found;
	}

	size_t CountIndexQuery(HAssetIndex& Index, const char* Filter)
	{
		std::vector<HAssetIndexAsset> Assets;
		return Index.Query(Filter, Assets) ? Assets.size() : (size_t)-1;
	}

	// Data/Index with a mesh, a material, a level using both, a broken JSON file and an unknown file
	std::filesystem::path MakeTestIndexData(const char* Name)
	{
		const std::filesystem::path Data = Testing::GetTempDirectory() / Name / "Data";
		std::filesystem::remove_all(Data.parent_path());
		WriteTestIndexMesh(Data / "Index/Meshes/Crate.cas");
		WriteTestTextFile(Data / "Index/Materials/Wood.mat", R"({
			"0_type_guid": "F83F16E6-9E7E-4A8A-B2DC-C11216858BE7",
			"0_version": 3,
			"Albedo": "1B4AF05B-674A-4B68-8C72-1B46644DA0EC===Index/Textures/Wood.cas",
			"Normal": "1B4AF05B-674A-4B68-8C72-1B46644DA0EC===",
			"Metallic": 0.75,
			"AlbedoFactor": { "X": 1.0, "Y": 0.5, "Z": 0.25, "W": 1.0 }
		})");
		WriteTestTextFile(Data / "Index/Levels/Yard.clvl", R"({
			"0_type_guid": "4112562B-4C50-47FD-B6F4-BAAC28FC4CE7",
			"things": [
				{ "0_type_guid": "x", "Mesh": "a===Index/Meshes/Crate.cas", "Name": "Crate A" },
				{ "0_type_guid": "x", "Mesh": "a===Index/Meshes/Crate.cas", "Name": "Crate B" },
				{ "0_type_guid": "x", "Prefab": "b===Index/Levels/Lamp.clvl", "Target": "c===7100000000000000010" }
			]
		})");
		WriteTestTextFile(Data / "Index/Broken.json", "{ \"a\": 1 \"b\": 2 }");
		WriteTestTextFile(Data / "Index/Notes.txt", "not an asset");
		return Data;
	}
}

TEST_CASE(World, AssetIndexReadsFactsAndDependencies)
{
	const std::filesystem::path Data = MakeTestIndexData("AssetIndexFacts");
	HAssetIndex Index;
	REQUIRE_MSG(Index.Open(Data.string(), (Data.parent_path() / "Intermediate/AssetIndex.db").string()), Index.GetError().c_str());

	HAssetIndexScanStats Stats;
	REQUIRE_MSG(Index.Scan(Stats), Index.GetError().c_str());
	CHECK(Stats.Files == 5 && Stats.Indexed == 5 && Stats.Removed == 0);
	CHECK_MSG(Stats.Failed == 1, "only the broken JSON file is unreadable");

	HAssetIndexAsset Asset;
	std::string ReadError;
	REQUIRE(Index.GetAsset("Index/Meshes/Crate.cas", Asset, &ReadError));
	CHECK(Asset.Type == "Mesh2" && ReadError.empty());

	std::vector<HAssetIndexFact> Facts;
	REQUIRE(Index.GetFacts("Index/Meshes/Crate.cas", Facts));
	const HAssetIndexFact* Vertices = FindIndexFact(Facts, "Vertices");
	const HAssetIndexFact* Triangles = FindIndexFact(Facts, "Triangles");
	const HAssetIndexFact* Primitives = FindIndexFact(Facts, "Primitives");
	const HAssetIndexFact* SourcePath = FindIndexFact(Facts, "SourcePath");
	CHECK_MSG(Vertices && Vertices->Number == 8.0, "vertex counts sum over primitives");
	CHECK_MSG(Triangles && Triangles->Number == 3.0, "triangles are indices / 3");
	CHECK(Primitives && Primitives->Number == 2.0);
	CHECK(SourcePath && SourcePath->Text == "Source/Crate.gltf");
	CHECK_MSG(FindIndexFact(Facts, "Primitives.Name") == nullptr, "values inside arrays are left out");

	REQUIRE(Index.GetFacts("Index/Materials/Wood.mat", Facts));
	const HAssetIndexFact* Metallic = FindIndexFact(Facts, "Metallic");
	const HAssetIndexFact* AlbedoY = FindIndexFact(Facts, "AlbedoFactor.Y");
	CHECK(Metallic && Metallic->Number == 0.75 && AlbedoY && AlbedoY->Number == 0.5);
	CHECK_MSG(FindIndexFact(Facts, "0_version") == nullptr, "bookkeeping keys are left out");

	REQUIRE(Index.GetAsset("Index/Levels/Yard.clvl", Asset));
	CHECK(Asset.Type == "HLevel");
	REQUIRE(Index.GetFacts("Index/Levels/Yard.clvl", Facts));
	const HAssetIndexFact* Things = FindIndexFact(Facts, "Things");
	CHECK(Things && Things->Number == 3.0);

	REQUIRE(Index.GetAsset("Index/Broken.json", Asset, &ReadError));
	CHECK(!ReadError.empty());
	REQUIRE(Index.GetAsset("Index/Notes.txt", Asset, &ReadError));
	CHECK(Asset.Type.empty() && ReadError.empty());

	// Dependencies both ways; empty references are not dependencies
	std::vector<std::string> Paths;
	REQUIRE(Index.GetDependencies("Index/Meshes/Crate.cas", false, Paths));
	CHECK(Paths == std::vector<std::string>{ "Index/Materials/Wood.mat" });
	REQUIRE(Index.GetDependencies("Index/Materials/Wood.mat", false, Paths));
	CHECK(Paths == std::vector<std::string>{ "Index/Textures/Wood.cas" });
	REQUIRE(Index.GetDependencies("Index/Meshes/Crate.cas", true, Paths));
	CHECK(Paths == std::vector<std::string>{ "Index/Levels/Yard.clvl" });
	REQUIRE(Index.GetDependencies("Index/Levels/Yard.clvl", false, Paths));
	CHECK_MSG(Paths.size() == 2, "a reference to a thing in the level is no dependency");

	// Filters
	CHECK(CountIndexQuery(Index, "type:mesh Vertices>=8") == 1);
	CHECK(CountIndexQuery(Index, "type:mesh Vertices>8") == 0);
	CHECK(CountIndexQuery(Index, "Triangles<0.01k") == 1);
	CHECK(CountIndexQuery(Index, "crate") == 1);
	CHECK(CountIndexQuery(Index, "SourcePath:crate") == 1);
	CHECK(CountIndexQuery(Index, "SourcePath=source/crate.gltf") == 1);
	CHECK(CountIndexQuery(Index, "uses:Wood.mat") == 1);
	CHECK(CountIndexQuery(Index, "usedby:Yard.clvl") == 1);
	CHECK(CountIndexQuery(Index, "Metallic>0.5 type:material") == 1);
	CHECK(CountIndexQuery(Index, "size>0") == 5);
	CHECK(CountIndexQuery(Index, "Index/Levels") == 1);
	CHECK_MSG(CountIndexQuery(Index, "Width>abc") == (size_t)-1, "a text compared with > is an error");
	CHECK(CountIndexQuery(Index, "type:meshes") == 1);
	CHECK(CountIndexQuery(Index, "type:level,material") == 2);
	CHECK(CountIndexQuery(Index, "in:Index/Materials") == 1);
	CHECK(CountIndexQuery(Index, "in:Index/Mat") == 0);
	CHECK(CountIndexQuery(Index, "-type:mesh -type:material") == CountIndexQuery(Index, "") - 2);
	CHECK(CountIndexQuery(Index, "-uses:Wood.mat crate") == 0);
	CHECK(CountIndexQuery(Index, "size<1gb") == CountIndexQuery(Index, ""));
	CHECK_MSG(CountIndexQuery(Index, "is:broken") == 2, "the yard's lamp and the wood's texture aren't there");
	CHECK(CountIndexQuery(Index, "is:unused type:level") == 1);
	CHECK(CountIndexQuery(Index, "is:unused type:mesh") == 0);
	CHECK(CountIndexQuery(Index, "is:error") == 1);
	CHECK(CountIndexQuery(Index, "is:nothing") == (size_t)-1);

	// Read-only SQL refuses writes and runs reads
	HAssetIndexSqlResult Result;
	CHECK(!Index.RunReadOnlySql("DELETE FROM assets", Result));
	CHECK(!Index.RunReadOnlySql("SELECT 1; SELECT 2", Result));
	REQUIRE(Index.RunReadOnlySql("SELECT count(*) FROM asset_facts WHERE key = 'Vertices'", Result));
	CHECK(Result.Rows.size() == 1 && Result.Rows[0][0].Integer == 1);
}

TEST_CASE(World, AssetIndexScanIsIncremental)
{
	const std::filesystem::path Data = MakeTestIndexData("AssetIndexIncremental");
	const std::string DatabasePath = (Data.parent_path() / "Intermediate/AssetIndex.db").string();
	HAssetIndex Index;
	REQUIRE_MSG(Index.Open(Data.string(), DatabasePath), Index.GetError().c_str());

	HAssetIndexScanStats Stats;
	REQUIRE(Index.Scan(Stats));
	REQUIRE(Index.Scan(Stats));
	CHECK_MSG(Stats.Files == 5 && Stats.Indexed == 0 && Stats.Removed == 0, "unchanged files are not read again");

	// A changed file is read again, a deleted one is forgotten
	REQUIRE(WriteTestIndexMesh(Data / "Index/Meshes/Crate.cas", 10));
	std::filesystem::remove(Data / "Index/Notes.txt");
	REQUIRE(Index.Scan(Stats));
	CHECK(Stats.Files == 4 && Stats.Indexed == 1 && Stats.Removed == 1);
	CHECK(CountIndexQuery(Index, "Vertices=18") == 1);
	HAssetIndexAsset Asset;
	CHECK(!Index.GetAsset("Index/Notes.txt", Asset));

	// A second connection (as the editor's main thread or the CLI) sees the same data
	HAssetIndex ReadOnly;
	REQUIRE_MSG(ReadOnly.Open(Data.string(), DatabasePath, true), ReadOnly.GetError().c_str());
	CHECK(CountIndexQuery(ReadOnly, "type:mesh") == 1);
	ReadOnly.Close();

	// A full scan reads everything again; a cancelled scan stops before reading
	REQUIRE(Index.Scan(Stats, true));
	CHECK(Stats.Indexed == 4);
	const std::atomic<bool> bCancel = true;
	REQUIRE(Index.Scan(Stats, true, &bCancel));
	CHECK(Stats.bCancelled && Stats.Indexed == 0);
}

TEST_CASE(World, AssetIndexerRunsInBackground)
{
	const std::filesystem::path Data = MakeTestIndexData("AssetIndexer");
	const std::string DatabasePath = (Data.parent_path() / "Intermediate/AssetIndex.db").string();

	HAssetIndexer Indexer;
	Indexer.Start(Data.string(), DatabasePath);
	const auto Deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
	while (Indexer.GetStatus().Generation == 0 && Indexer.GetStatus().bRunning && std::chrono::steady_clock::now() < Deadline)
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	const HAssetIndexer::HStatus Status = Indexer.GetStatus();
	CHECK_MSG(Status.Generation > 0 && Status.Error.empty(), Status.Error.c_str());

	// The CLI removes a file and is the first to index that
	std::filesystem::path Removed;
	for (const auto& Entry : std::filesystem::recursive_directory_iterator(Data))
	{
		if (Entry.path().extension() == ".clvl")
			Removed = Entry.path();
	}
	std::string Contents;
	{
		std::ifstream Stream(Removed, std::ios::binary);
		Contents.assign(std::istreambuf_iterator<char>(Stream), {});
	}
	std::filesystem::remove(Removed);
	{
		HAssetIndex Other;
		HAssetIndexScanStats Stats;
		REQUIRE(Other.Open(Data.string(), DatabasePath) && Other.Scan(Stats));
	}
	Indexer.RequestScan();
	while (Indexer.GetStatus().Generation == Status.Generation && std::chrono::steady_clock::now() < Deadline)
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	CHECK_MSG(Indexer.GetStatus().Generation > Status.Generation, "it is news to the editor");
	std::ofstream(Removed, std::ios::binary) << Contents;
	Indexer.RequestScan();
	while (Indexer.GetStatus().Generation == Status.Generation + 1 && std::chrono::steady_clock::now() < Deadline)
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	Indexer.Stop();
	CHECK(!Indexer.GetStatus().bRunning);

	HAssetIndex Index;
	REQUIRE(Index.Open(Data.string(), DatabasePath, true));
	CHECK(CountIndexQuery(Index, "") == 5);
}

namespace
{
	// A Texture2 .cas with Size x Size RGBA8 source pixels of one colour
	bool WriteTestIndexTexture(const std::filesystem::path& Path, int Size, u8 Red)
	{
		std::filesystem::create_directories(Path.parent_path());
		const Reflection::Struct* Type = Reflection::FindStruct<Texture2>();
		std::unique_ptr<void, std::function<void(void*)>> Texture(Type->Constructor(), Type->Destructor);
		for (const Reflection::Field& Field : Type->Fields)
		{
			if (std::strcmp(Field.Name, "Source") != 0)
				continue;
			TextureStoredPixels& Source = *(TextureStoredPixels*)((char*)Texture.get() + Field.Offset);
			Source.Width = Size;
			Source.Height = Size;
			Source.Format = "RGBA8";
			Source.Type = "Image2D";
			Source.Pixels.Bytes.assign((size_t)Size * Size * 4, 255);
			for (size_t i = 0; i < Source.Pixels.Bytes.size(); i += 4)
				Source.Pixels.Bytes[i] = Red;
		}
		DataStream Stream = DataStream::CreateFromFile(Path.string().c_str(), "wb");
		return Stream.IsValid() && Reflection_SerialiseStructBinary(Stream, (char*)Texture.get(), Type);
	}
}

TEST_CASE(World, AssetIndexThumbnails)
{
	const std::filesystem::path Data = Testing::GetTempDirectory() / "AssetIndexThumbnails" / "Data";
	std::filesystem::remove_all(Data.parent_path());
	REQUIRE(WriteTestIndexTexture(Data / "Textures/Wood.cas", 512, 200));
	{
		// A raw image in Data is a texture too; it must not reach the binary loader
		std::vector<u8> Pixels(8 * 4 * 4, 128);
		std::filesystem::create_directories(Data / "Textures");
		REQUIRE(stbi_write_png((Data / "Textures/Raw.png").string().c_str(), 8, 4, 4, Pixels.data(), 8 * 4) != 0);
	}
	WriteTestTextFile(Data / "Materials/Wood.mat", R"({
		"0_type_guid": "F83F16E6-9E7E-4A8A-B2DC-C11216858BE7",
		"Albedo": "1B4AF05B-674A-4B68-8C72-1B46644DA0EC===Textures/Wood.cas"
	})");

	HAssetIndex Index;
	REQUIRE_MSG(Index.Open(Data.string(), (Data.parent_path() / "Intermediate/AssetIndex.db").string()), Index.GetError().c_str());
	HAssetIndexScanStats Stats;
	REQUIRE(Index.Scan(Stats));

	// Textures are made from their pixels, scaled to fit the thumbnail size
	u32 Made = 0;
	REQUIRE_MSG(Index.UpdateTextureThumbnails(16, nullptr, Made), Index.GetError().c_str());
	CHECK(Made == 2);
	HAssetThumbnail Thumbnail;
	REQUIRE(Index.GetThumbnail("Textures/Wood.cas", Thumbnail));
	CHECK(Thumbnail.Width == HAssetIndex::ThumbnailSize && Thumbnail.Height == HAssetIndex::ThumbnailSize && !Thumbnail.Image.empty());
	REQUIRE(Index.GetThumbnail("Textures/Raw.png", Thumbnail));
	CHECK(Thumbnail.Width == 8 && Thumbnail.Height == 4);
	REQUIRE(Index.UpdateTextureThumbnails(16, nullptr, Made));
	CHECK_MSG(Made == 0, "current thumbnails are not made again");

	// A material's thumbnail is out of date when a texture it uses changes
	std::vector<HAssetThumbnailWork> Work;
	REQUIRE(Index.FindThumbnailWork({ "Material" }, 8, Work));
	REQUIRE(Work.size() == 1);
	CHECK(Index.PutThumbnail(Work[0].Path, Work[0].Key, 0, 0, {}));
	REQUIRE(Index.FindThumbnailWork({ "Material" }, 8, Work));
	CHECK_MSG(Work.empty(), "an empty thumbnail records that none can be made");
	REQUIRE(Index.GetThumbnail("Materials/Wood.mat", Thumbnail));
	CHECK(Thumbnail.Width == 0 && Thumbnail.Image.empty());

	std::filesystem::last_write_time(Data / "Textures/Wood.cas", std::filesystem::last_write_time(Data / "Textures/Wood.cas") + std::chrono::seconds(10));
	REQUIRE(Index.Scan(Stats));
	REQUIRE(Index.FindThumbnailWork({ "Material", "Texture2" }, 8, Work));
	CHECK(Work.size() == 2);
}

// A level can hold a thing whose type this program doesn't have (a test-only or removed type):
// loading leaves that thing out and keeps the rest, its children placed at the top level.
TEST_CASE(World, LevelWithUnknownThingTypeLoads)
{
	EngineWorld& World = GetTestWorld();
	const std::string RelPath = "PrefabTests/unknown_thing_type.clvl";
	const std::filesystem::path AbsPath = GetPrefabTestDirectory() / "unknown_thing_type.clvl";

	CloseCurrentLevelDocument();
	REQUIRE(SaveDummyPrefab(World, AbsPath));
	World.ClearWorld();

	nlohmann::json Json;
	REQUIRE(LoadSavedLevelJson(AbsPath, Json));
	nlohmann::json* Light = nullptr;
	nlohmann::json* Volume = nullptr;
	for (nlohmann::json& Thing : Json["things"])
		(Thing["Name"] == "Stage1Light" ? Light : Volume) = &Thing;
	REQUIRE(Light != nullptr && Volume != nullptr);
	(*Volume)["0_type_guid"] = "00000000-0000-0000-0000-00000000BEEF";
	(*Light)["1_Parent"] = (*Volume)["1_Guid"];
	std::ofstream(AbsPath) << Json.dump(1, '\t');

	{
		AssetRef<HLevel> Level(RelPath);
		Level.Resolve();
		REQUIRE(Level.IsValid());
		REQUIRE(Level->Things.size() == 1);
		CHECK(Level->Things[0]->Name == "Stage1Light");
		CHECK(Level->Things[0]->Parent == nullptr);
	}

	std::error_code Ignored;
	std::filesystem::remove(AbsPath, Ignored);
}

///////////////////////////////////////////////////////////////////////////////////////////////////
// Collision layers and profiles

namespace
{

	namespace L = ECollisionLayer;

	// Puts the project's collision config back after a test changes it
	struct HScopedCollisionConfig
	{
		std::vector<std::string>       GameLayers;
		std::vector<HCollisionProfile> Profiles = GetCollisionProfiles();

		HScopedCollisionConfig()
		{
			const std::vector<std::string>& Names = GetCollisionLayerNames();
			GameLayers.assign(Names.begin() + ECollisionLayer::FirstGameBit, Names.end());
		}
		~HScopedCollisionConfig() { SetCollisionConfig(GameLayers, Profiles); }
	};

	Rigidbody* AddTestBox(EngineWorld& World, Vector3 Position, HCollisionFilterBits Filter)
	{
		Rigidbody* Body = new Rigidbody(new btBoxShape(btVector3(1.0f, 1.0f, 0.1f)));
		Transform Trans;
		Trans.Position = Position;
		Body->SetTransform(Trans);
		Body->SetMotionType(ECollisionMotionType::Static);
		Body->SetCollisionFilter(Filter);
		World.Physics.AddRigidbody(Body);
		return Body;
	}

	void RemoveTestBox(EngineWorld& World, Rigidbody* Body)
	{
		World.Physics.RemoveRigidbody(Body);
		delete Body->mRigidbody->getCollisionShape();
		delete Body;
	}

}

TEST_CASE(World, CollisionProfilesResolve)
{
	HScopedCollisionConfig Restore;
	SetCollisionConfig({}, {});

	const HCollisionFilter Auto;
	CHECK_MSG(ResolveCollisionFilter(Auto, ECollisionMotionType::Static).Layers == (L::World | L::Sound | L::Visibility), "static geometry blocks sound and sight");
	CHECK(ResolveCollisionFilter(Auto, ECollisionMotionType::Kinematic).Layers == (L::Kinematic | L::Sound | L::Visibility));
	CHECK_MSG(ResolveCollisionFilter(Auto, ECollisionMotionType::Dynamic).Layers == L::Dynamic, "props don't");

	// A project's own layers and profiles; its profiles replace the engine's of the same name
	SetCollisionConfig({ "Water", "Projectile" }, {
		{ "HeavyCrate",  L::Dynamic | L::Sound, L::All },
		{ "PhysicsProp", L::Dynamic | L::Visibility, L::All },
	});
	CHECK(CollisionLayersFromNames({ "Water" }) == (1u << L::FirstGameBit));
	CHECK(CollisionLayersFromNames({ "Projectile", "Sound" }) == ((1u << (L::FirstGameBit + 1)) | L::Sound));
	CHECK(CollisionLayersToNames(L::World | (1u << L::FirstGameBit)) == std::vector<std::string>({ "World", "Water" }));
	CHECK(CollisionLayersFromNames({ "All" }) == L::All);

	HCollisionFilter Crate;
	Crate.Profile = "HeavyCrate";
	CHECK(ResolveCollisionFilter(Crate, ECollisionMotionType::Dynamic).Layers == (L::Dynamic | L::Sound));
	CHECK_MSG(ResolveCollisionFilter(Auto, ECollisionMotionType::Dynamic).Layers == (L::Dynamic | L::Visibility), "Auto uses the project's PhysicsProp");

	HCollisionFilter Missing;
	Missing.Profile = "NoSuchProfile";
	CHECK_MSG(ResolveCollisionFilter(Missing, ECollisionMotionType::Static).Layers == (L::World | L::Sound | L::Visibility), "an unknown profile is Auto");

	HCollisionFilter Custom;
	Custom.bCustom      = true;
	Custom.Layers       = L::Sound;
	Custom.CollidesWith = 0;
	const HCollisionFilterBits Bits = ResolveCollisionFilter(Custom, ECollisionMotionType::Static);
	CHECK(Bits.Layers == L::Sound && Bits.CollidesWith == 0);
}

// Collision cooked with a mesh is shared by the objects using it, each with its own scale, and is
// the same whether it was saved or is made on first use.
TEST_CASE(World, MeshCollisionIsCookedAndShared)
{
	EngineWorld& World = GetTestWorld();
	World.ClearWorld();

	// 32x32 slope: z = x, in two primitives (halves in y)
	Mesh2 Mesh;
	Mesh.Primitives.resize(2);
	for (int Half = 0; Half < 2; Half++)
	{
		CPUMeshResource& CPU = Mesh.Primitives[Half].CPU;
		for (int Y = 0; Y <= 16; Y++)
			for (int X = 0; X <= 32; X++)
				CPU.Vertices.push_back(Vector3(X / 16.0f - 1.0f, (Y + Half * 16) / 16.0f - 1.0f, X / 16.0f - 1.0f));
		for (u32 Y = 0; Y < 16; Y++)
			for (u32 X = 0; X < 32; X++)
			{
				const u32 I = Y * 33 + X;
				CPU.Indices.insert(CPU.Indices.end(), { I, I + 1, I + 34, I, I + 34, I + 33 });
			}
	}

	HCollisionShapeDesc Desc;
	Desc.Type = ECollisionShape::TriMesh;
	Mesh.DefaultCollisionSettings.Shape.Type = ECollisionShape::ConvexHull;
	CHECK(Physics::CookMeshCollision(Mesh));
	CHECK_MSG(!Physics::CookMeshCollision(Mesh), "nothing to do the second time");
	CHECK(!Mesh.Collision.HullPoints.empty());
	const std::vector<u8> Tree = Mesh.Collision.TriMeshTree.Bytes;
	Mesh.Collision = {};
	Physics::CookMeshCollision(Mesh);
	CHECK_MSG(Tree == Mesh.Collision.TriMeshTree.Bytes, "the same bytes every time");

	auto Add = [&](Vector3 Position, Vector3 Scale)
	{
		Rigidbody* Body = new Rigidbody(Physics::CreatePhysicsShapeFromDesc(Desc, &Mesh));
		Transform Trans;
		Trans.Position = Position;
		Trans.Scale    = Scale;
		Body->SetTransform(Trans);
		Body->SetMotionType(ECollisionMotionType::Static);
		World.Physics.AddRigidbody(Body);
		return Body;
	};
	auto Remove = [&](Rigidbody* Body)
	{
		btCollisionShape* Shape = Body->mRigidbody->getCollisionShape();
		World.Physics.RemoveRigidbody(Body);
		delete Body;
		Physics::DestroyPhysicsShape(Shape);
	};

	Rigidbody* Plain  = Add(Vector3(0, 0, 0), Vector3(1, 1, 1));
	const HCollisionTriMesh* Shared = Mesh.CollisionTriMesh.get();
	Rigidbody* Scaled = Add(Vector3(20, 0, 0), Vector3(4, 1, 1));  // slope z = x / 4
	Rigidbody* Mirror = Add(Vector3(40, 0, 0), Vector3(-1, 1, 1)); // slope z = -x
	Rigidbody* Flat   = Add(Vector3(60, 0, 0), Vector3(1, 1, 0));
	CHECK(Shared != nullptr && Mesh.CollisionTriMesh.get() == Shared);

	auto CheckHit = [&](Rigidbody* Body, float X, float Y, float Z, Vector3 Normal)
	{
		const HWorldIntersectionResult Hit = World.CastRayClosestHit(Vector3(X, Y, 5), Vector3(X, Y, -5), ~0);
		CHECK(Hit.HitBody == Body->mRigidbody);
		CHECK(fabsf(Hit.IntersectionPoint.Z - Z) < 0.001f);
		CHECK_MSG((Hit.IntersectionNormal - Normal.Normalized()).Length() < 0.001f, "the scaled triangle's normal");
	};
	for (float Y : { -0.51f, 0.52f }) // each primitive
	{
		CheckHit(Plain,  0.3f, Y, 0.3f, Vector3(-1, 0, 1));
		CheckHit(Scaled, 22.0f, Y, 0.5f, Vector3(-0.25f, 0, 1));
		CheckHit(Mirror, 40.3f, Y, -0.3f, Vector3(1, 0, 1));
		CheckHit(Flat,   60.3f, Y, 0.0f, Vector3(0, 0, 1));
	}
	CHECK_MSG(!World.CastRayClosestHit(Vector3(2, 0, 5), Vector3(2, 0, -5), ~0).bHasIntersection, "past the edge");

	// a ball rests on the scaled one
	btSphereShape Ball(0.25f);
	struct HContacts : public btCollisionWorld::ContactResultCallback
	{
		int Count = 0;
		btScalar addSingleResult(btManifoldPoint&, const btCollisionObjectWrapper*, int, int, const btCollisionObjectWrapper*, int, int) override { Count++; return 0; }
	};
	auto Contacts = [&](float X, float Z)
	{
		btCollisionObject Object;
		Object.setCollisionShape(&Ball);
		Object.setWorldTransform(btTransform(btQuaternion::getIdentity(), btVector3(X, 0.03f, Z)));
		HContacts Result;
		World.Physics.mWorld->contactTest(&Object, Result);
		return Result.Count;
	};
	CHECK(Contacts(22.0f, 0.7f) > 0);
	CHECK(Contacts(22.0f, 1.2f) == 0);

	for (Rigidbody* Body : { Plain, Scaled, Mirror, Flat })
		Remove(Body);
	CHECK_MSG(Mesh.CollisionTriMesh.use_count() == 1, "only the mesh keeps it");

	// edited geometry gets its own
	Mesh.Primitives.pop_back();
	Rigidbody* Edited = Add(Vector3(0, 0, 0), Vector3(1, 1, 1));
	CheckHit(Edited, 0.3f, -0.51f, 0.3f, Vector3(-1, 0, 1));
	CHECK(!World.CastRayClosestHit(Vector3(0.3f, 0.52f, 5), Vector3(0.3f, 0.52f, -5), ~0).bHasIntersection);
	Remove(Edited);
}

TEST_CASE(World, RaysFindBodiesByTheirLayers)
{
	EngineWorld& World = GetTestWorld();
	World.ClearWorld();

	// Along -Z: a prop, a wall, then a sound blocker that collides with nothing
	Rigidbody* Prop    = AddTestBox(World, Vector3(0, 0, -3), { L::Dynamic, L::All });
	Rigidbody* Wall    = AddTestBox(World, Vector3(0, 0, -5), { L::World | L::Sound | L::Visibility, L::All & ~L::World });
	Rigidbody* Blocker = AddTestBox(World, Vector3(0, 0, -7), { L::Sound, 0 });
	Rigidbody* Picking = AddTestBox(World, Vector3(0, 0, -9), { L::EditorPicking, 0 });

	const Vector3 From(0, 0, 0), To(0, 0, -10);
	CHECK_MSG(World.CastRayClosestHit(From, To, ~0).HitBody == Prop->mRigidbody, "everything: the prop is nearest");
	CHECK(World.CastRayClosestHit(From, To, L::World).HitBody == Wall->mRigidbody);
	CHECK_MSG(World.CastRayClosestHit(From, To, L::Character).bHasIntersection == false, "nothing is a character");

	std::vector<HWorldIntersectionResult> Hits;
	World.CastRayAllHits(From, To, L::Sound, Hits);
	REQUIRE(Hits.size() == 2);
	CHECK(Hits[0].HitBody == Wall->mRigidbody && Hits[1].HitBody == Blocker->mRigidbody);
	CHECK_MSG(Hits[0].IntersectionFraction < Hits[1].IntersectionFraction, "nearest first");
	CHECK(fabsf(Hits[0].IntersectionPoint.Z + 4.9f) < 0.01f);

	World.CastRayAllHits(From, To, L::EditorPicking, Hits);
	CHECK_MSG(Hits.size() == 1 && Hits[0].HitBody == Picking->mRigidbody, "the editor asks for its picking bodies");

	for (Rigidbody* Body : { Prop, Wall, Blocker, Picking })
		RemoveTestBox(World, Body);
}

///////////////////////////////////////////////////////////////////////////////////////////////////
// Water and wind

TEST_CASE(World, WaterColour)
{
	// the way back in Shaders/Water.hlsli (LoadWaterMaterial, WaterScattering) finds what went in
	const auto Check = [](float Colour, float Tint, float Clarity, float Absorption, float Scattering)
	{
		const float Lost = -std::log(Tint) / Clarity;
		const float R    = Colour / (0.528f + 0.48f * Colour);
		const float B    = 1.139f + 1.17f * R;
		const float S    = (B - std::sqrt(B * B - 0.556f * (1 - R))) / 0.278f;
		CHECK(std::abs(Lost - (Absorption + Scattering)) < 0.01f * Lost);
		CHECK(std::abs((1 - S * S) * Lost - Scattering) < 0.02f * Scattering);
	};
	for (const WaterPreset& Preset : GetWaterPresets())
	{
		MaterialWaterSettings Water;
		Water.Ripples = 0.3f;
		Water.SetColour(Preset.Absorption, Preset.Scattering);
		CHECK(Water.Ripples == 0.3f);
		CHECK(Water.Tint.X > 0.001f && Water.Tint.Y > 0.001f && Water.Tint.Z > 0.001f); // the shader's least
		Check(Water.Colour.X, Water.Tint.X, Water.Clarity, Preset.Absorption.X, Preset.Scattering.X);
		Check(Water.Colour.Y, Water.Tint.Y, Water.Clarity, Preset.Absorption.Y, Preset.Scattering.Y);
		Check(Water.Colour.Z, Water.Tint.Z, Water.Clarity, Preset.Absorption.Z, Preset.Scattering.Z);
	}
}

TEST_CASE(World, WaterAndWind)
{
	EngineWorld& World = GetTestWorld();
	CloseCurrentLevelDocument();
	World.ClearWorld();
	const std::filesystem::path Path = GetPrefabTestDirectory() / "water.clvl";

	AWater* Water = new AWater();
	Water->Trans.Position = Vector3(0, -5, 0);
	Water->FlowSpeed      = 1.5f;
	Water->OpenDistance   = 250000;
	Water->Depth          = 2;
	Water->Ocean          = true;
	AWind* Wind = new AWind();
	Wind->Trans.Rotation = Quaternion(Vector3(0, 90, 0));
	Wind->Speed          = 7.0f;
	Wind->Swell          = 1.25f;
	for (AThing* Thing : std::initializer_list<AThing*>{ Water, Wind })
	{
		Thing->World = &World;
		Thing->OnLoad();
		World.AddThing(Thing);
	}
	World.UpdateRenderStates();
	const u64 WaterGuid = Water->Guid, WindGuid = Wind->Guid;

	const auto Check = [&](const char* When)
	{
		AWater* Thing = World.FindThingByGuid<AWater>(WaterGuid);
		REQUIRE(Thing != nullptr && World.FindThingByGuid<AWind>(WindGuid) != nullptr);
		CHECK_MSG(Thing->Mesh.IsValid() && Thing->FlowSpeed == 1.5f, When);
		REQUIRE(World.SceneGPU->Meshes.Size() == 1);
		const GPUSceneMesh& Mesh = World.SceneGPU->Meshes[0];
		CHECK_MSG(World.SceneGPU->GetShadingMode(Mesh) == MaterialShadingMode::Water, When);
		CHECK_MSG(World.SceneGPU->Waters[Mesh.Water].Flow == 1.5f, When);
		CHECK_MSG(Thing->Ocean && Mesh.Ocean, When);
		CHECK_MSG(Float16to32(Float16{ (u16)(World.SceneGPU->Waters[Mesh.Water].Extent & 0xFFFF) }).f == 250 && Float16to32(Float16{ (u16)(World.SceneGPU->Waters[Mesh.Water].Extent >> 16) }).f == 2, When); // kilometres, metres
		CHECK_MSG(World.SceneGPU->Wind.Swell == 1.25f, When);
		const HWind& Blowing = World.SceneGPU->Wind;
		CHECK_MSG(Blowing.Speed == 7.0f && fabsf(Blowing.Direction.X) < 0.01f && fabsf(fabsf(Blowing.Direction.Y) - 1) < 0.01f, When);
	};
	Check("made without a mesh or a material: the default water");

	// a mesh without a shape collides as its triangles; water doesn't
	CHECK(!World.CastRayClosestHit(Vector3(0, 0, 0), Vector3(0, -10, 0), (int)(L::World | L::Dynamic)).bHasIntersection);

	World.SaveWorldLevel(Path.string().c_str());
	World.ClearWorld();
	CHECK_MSG(World.SceneGPU->Wind.Speed == HWind{}.Speed, "the wind goes with its thing");

	HLevel* Level = World.LoadLevelCLVL(Path.string().c_str());
	REQUIRE(Level != nullptr && Level->Things.size() == 2);
	World.AddLevel(Level);
	World.UpdateRenderStates();
	Check("saved and loaded");
	World.ClearWorld();
	DeleteLoadedLevelShellAfterWorldClear(Level);
}

TEST_CASE(World, FogVolumes)
{
	EngineWorld& World = GetTestWorld();
	CloseCurrentLevelDocument();
	World.ClearWorld();
	const std::filesystem::path Path = GetPrefabTestDirectory() / "fog.clvl";
	const int Before = (int)World.SceneGPU->FogVolumes.Size();

	AFogVolume* Mist = new AFogVolume();
	Mist->Trans.Position = Vector3(10, 2, -4);
	Mist->Trans.Scale    = Vector3(8, 4, 20);
	Mist->Shape          = EFogVolumeShape::Sphere;
	Mist->Density        = 0.25f;
	Mist->ReplaceOther   = 1.0f;
	Mist->Priority       = 3;
	Mist->NoiseSize      = 2.5f;
	Mist->SkyLight       = 0.25f;
	Mist->Ambient        = 0.5f;
	Mist->AmbientColour  = Vector3(1, 0.5f, 0);
	Mist->World = &World;
	Mist->OnLoad();
	World.AddThing(Mist);
	World.UpdateRenderStates();
	const u64 Guid = Mist->Guid;

	const auto Check = [&](const char* When)
	{
		AFogVolume* Thing = World.FindThingByGuid<AFogVolume>(Guid);
		REQUIRE(Thing != nullptr);
		const GPUFogVolume* Volume = World.SceneGPU->FogVolumes.Get(Thing->FogVolumeHandle);
		REQUIRE(Volume != nullptr);
		CHECK_MSG(Volume->Compact.Shape == (u32)EFogVolumeShape::Sphere && Volume->Compact.Density == 0.25f, When);
		CHECK_MSG(Volume->Compact.Replace == 1.0f && Volume->Compact.NoiseSize == 2.5f && Volume->Priority == 3, When);
		CHECK_MSG(Volume->Compact.SkyLight == 0.25f && (Volume->Compact.Ambient - Vector3(0.5f, 0.25f, 0)).Length() < 0.001f, When);
		CHECK_MSG((Volume->WorldBounds.Min - Vector3(6, 0, -14)).Length() < 0.01f && (Volume->WorldBounds.Max - Vector3(14, 4, 6)).Length() < 0.01f, When);
	};
	Check("made");

	World.SaveWorldLevel(Path.string().c_str());
	World.ClearWorld();
	CHECK_MSG((int)World.SceneGPU->FogVolumes.Size() == Before, "a volume goes with its thing");

	HLevel* Level = World.LoadLevelCLVL(Path.string().c_str());
	REQUIRE(Level != nullptr && Level->Things.size() == 1);
	World.AddLevel(Level);
	World.UpdateRenderStates();
	Check("saved and loaded");
	World.ClearWorld();
	DeleteLoadedLevelShellAfterWorldClear(Level);
}

// A pool of 40 m, 2 m deep, with a pillar in it and a bridge over it
TEST_CASE(World, WaterMapFindsShores)
{
	EngineWorld& World = GetTestWorld();
	CloseCurrentLevelDocument();
	World.ClearWorld();
	if (!World.Device->SupportsRayTracing())
		return;
	const std::filesystem::path Path = GetPrefabTestDirectory() / "water_map.clvl";

	CPUMeshResource Cube; // of 1 m, facing out
	for (int Side = 0; Side < 6; Side++)
	{
		const float   Way = Side % 2 ? 0.5f : -0.5f;
		const Vector3 N = Side / 2 == 0 ? Vector3(Way, 0, 0) : Side / 2 == 1 ? Vector3(0, Way, 0) : Vector3(0, 0, Way);
		const Vector3 U = Side / 2 == 0 ? Vector3(0, 0.5f, 0) : Side / 2 == 1 ? Vector3(0, 0, 0.5f) : Vector3(0.5f, 0, 0);
		const Vector3 V = Vector3::Cross(N, U) * 2.0f;
		const u32     First = (u32)Cube.Vertices.size();
		for (const Vector3& Corner : { N - U - V, N + U - V, N + U + V, N - U + V })
		{
			Cube.Vertices.push_back(Corner);
			Cube.Normals.push_back(N * 2.0f);
			Cube.UV1.push_back(Vector2(0, 0));
		}
		Cube.Indices.insert(Cube.Indices.end(), { First, First + 1, First + 2, First, First + 2, First + 3 });
	}
	AssetRef<Mesh2> CubeMesh = World.LoadMesh(std::span<CPUMeshResource>(&Cube, 1), "Mesh.__WaterMapCube");
	Material* Stone = new Material();
	Stone->GPU = World.Device->Resources->AddMaterial(*Stone);
	const AssetRef<Material> StoneRef = AssetSystem::Get().RegisterAssetRef<Material>(Stone, "Material.__WaterMapStone");

	const Vector3 Middle(100, -5, 50);
	const auto Add = [&](AMeshInstance* Thing, const Vector3& Position, const Vector3& Scale)
	{
		Thing->Trans.Position = Middle + Position;
		Thing->Trans.Scale    = Scale;
		Thing->World = &World;
		Thing->OnLoad();
		World.AddThing(Thing);
		return Thing;
	};
	const auto AddCube = [&](const Vector3& Position, const Vector3& Size)
	{
		AMeshInstance* Thing = new AMeshInstance();
		Thing->Mesh      = CubeMesh;
		Thing->Materials = { StoneRef };
		return Add(Thing, Position, Size);
	};
	AWater* Water = new AWater();
	Water->Depth = 3;
	Add(Water, Vector3(0, 0, 0), Vector3(4, 1, 4));
	AddCube(Vector3(0, -3, 0), Vector3(60, 2, 60));
	AMeshInstance* Pillar = AddCube(Vector3(10, 0, 0), Vector3(4, 10, 4));
	AddCube(Vector3(-12, 3, 0), Vector3(4, 0.5f, 60));
	World.UpdateRenderStates();
	CHECK(World.SceneGPU->Waters[World.SceneGPU->Meshes[0].Water].Map == 0);

	std::string Error;
	REQUIRE_MSG(World.BakeWaterMap(*Water, Path.string(), &Error), Error);
	World.UpdateRenderStates();
	CHECK(World.WaterBake.GetLastResult().Tiles == 1 && fabsf(World.WaterBake.GetLastResult().Deepest - 2) < 0.01f);

	std::unique_ptr<HWaterMap> Map(LoadWaterMapFromFile((std::filesystem::path(GCurrentProject->DataPath) / Water->Map.Path).string().c_str()));
	REQUIRE(Map != nullptr && Map->TilesX == 1 && Map->TilesZ == 1 && Map->TexelSize == 0.5f);
	const auto At = [&](float X, float Z, int Channel) // from the middle
	{
		const int TexelX = (int)((X + 20) / Map->TexelSize) + 1, TexelZ = (int)((Z + 20) / Map->TexelSize) + 1;
		return Float16to32(Float16{ reinterpret_cast<const u16*>(Map->Tiles.Bytes.data())[(TexelZ * WaterMapTileStored + TexelX) * 4 + Channel] }).f;
	};
	CHECK_MSG(fabsf(At(0, 0, 0) - 2) < 0.01f && At(10, 0, 0) < 0, "depth");
	CHECK_MSG(fabsf(At(-12, 5, 0) - 2) < 0.01f && At(-12, 5, 1) > 15, "a bridge is no shore");
	CHECK_MSG(At(10, 0, 1) < 0 && fabsf(At(0, 0, 1) - 8) < 0.6f && fabsf(At(10, 12, 1) - 10) < 0.6f, "a pillar is");
	CHECK_MSG(At(9, 5, 3) < At(-19, 19, 3), "less wind next to the pillar");

	const HWaterMap* Loaded = Water->Map.Get();
	REQUIRE(Loaded != nullptr);
	CHECK(Water->IsMapInPlace() && World.SceneGPU->Waters[World.SceneGPU->Meshes[0].Water].Map != 0);
	CHECK(GetWaterSurroundings(World, *Water, *Loaded) == Loaded->Surroundings);
	Pillar->Trans.Position.X += 1;
	Pillar->MarkTransformDirty();
	World.UpdateTransforms();
	CHECK_MSG(GetWaterSurroundings(World, *Water, *Loaded) != Loaded->Surroundings, "out of date");

	// Again, over the one in use
	const std::string MapPath = Water->Map.Path;
	REQUIRE_MSG(World.BakeWaterMap(*Water, Path.string(), &Error), Error);
	World.UpdateRenderStates();
	CHECK(Water->Map.Path == MapPath && World.SceneGPU->Waters[World.SceneGPU->Meshes[0].Water].Map == Water->Map.Get()->GetAddress());
	CHECK(GetWaterSurroundings(World, *Water, *Water->Map.Get()) == Water->Map.Get()->Surroundings);

	// One that flows goes around the pillar
	CHECK(Water->Map.Get()->FlowSpeed == 0 && World.WaterBake.GetLastResult().Fastest == 0);
	Water->FlowSpeed = 1;
	Water->bRenderStateDirty = true;
	World.UpdateRenderStates();
	REQUIRE_MSG(World.BakeWaterMap(*Water, Path.string(), &Error), Error);
	World.UpdateRenderStates();
	std::unique_ptr<HWaterMap> River(LoadWaterMapFromFile((std::filesystem::path(GCurrentProject->DataPath) / Water->Map.Path).string().c_str()));
	REQUIRE(River != nullptr && River->FlowSpeed == 1 && !River->Flow.Bytes.empty());
	const auto TexelAt = [&](float X, float Z) // from the pillar's first place
	{
		const int TexelX = (int)((Middle.X + X - Water->Trans.Position.X - River->Origin.X) / River->TexelSize), TexelZ = (int)((Middle.Z + Z - Water->Trans.Position.Z - River->Origin.Z) / River->TexelSize);
		const int Tile = reinterpret_cast<const u16*>(River->Index.Bytes.data())[TexelZ / WaterMapTile * River->TilesX + TexelX / WaterMapTile] - 2;
		return Tile < 0 ? size_t(0) : ((size_t)Tile * WaterMapTileStored + TexelZ % WaterMapTile + 1) * WaterMapTileStored + TexelX % WaterMapTile + 1;
	};
	const auto SpeedAt = [&](float X, float Z)
	{
		const u16* Flow = reinterpret_cast<const u16*>(River->Flow.Bytes.data()) + TexelAt(X, Z) * 4;
		return Vector2(Float16to32(Float16{ Flow[0] }).f, Float16to32(Float16{ Flow[1] }).f).Length();
	};
	const float Beside = std::max(SpeedAt(11, 6), SpeedAt(5, 0)), Before = std::min(SpeedAt(11, 3), SpeedAt(8, 0));
	CHECK_MSG(Beside > 0.4f && Beside < 3 && Before < Beside && SpeedAt(11, 0) == 0, "flow " + std::to_string(Beside) + " " + std::to_string(Before) + ", most " + std::to_string(World.WaterBake.GetLastResult().Fastest) + ", of " + std::to_string(World.SceneGPU->Waters[World.SceneGPU->Meshes[0].Water].Flow));

	// It is drawn as the mesh that was made for it, which goes as far as the authored one
	const Mesh2* Shaped = Water->ShapedMesh.Get();
	REQUIRE(Shaped != nullptr && Water->GetDrawnMesh() == Shaped);
	const HWaterBakeResult& Baked = World.WaterBake.GetLastResult();
	CHECK_MSG(Baked.SourceTriangles == 2 && Baked.Triangles > 2 && Baked.Triangles < 12800 && Baked.Length > 30 && Baked.Length < 80, std::to_string(Baked.SourceTriangles) + " " + std::to_string(Baked.Triangles) + " " + std::to_string(Baked.Length));
	CHECK(fabsf(Shaped->BoundingBox.Min.X - Water->Mesh->BoundingBox.Min.X) < 0.01f && fabsf(Shaped->BoundingBox.Max.Z - Water->Mesh->BoundingBox.Max.Z) < 0.01f);
	float Highest = 0, AtEdge = 0;
	for (const Vector3& Vertex : Shaped->Primitives[0].CPU.Vertices)
	{
		Highest = std::max(Highest, Vertex.Y);
		if (std::max(fabsf(Vertex.X), fabsf(Vertex.Z)) > 4.99f)
			AtEdge = std::max(AtEdge, fabsf(Vertex.Y));
	}
	CHECK_MSG(Highest > 0.02f && Highest < 2, std::to_string(Highest));
	CHECK_MSG(AtEdge < 0.01f, "the ends stay where the next piece starts");
	Water->FlowSpeed = 0;

	// Moved it still fits, turned it doesn't
	Water->Trans.Position.Y += 1;
	Water->MarkTransformDirty();
	World.UpdateTransforms();
	CHECK(Water->IsMapInPlace());
	Water->Trans.Rotation = Quaternion(Vector3(0, 30, 0));
	Water->MarkTransformDirty();
	Water->bRenderStateDirty = true;
	World.UpdateTransforms();
	World.UpdateRenderStates();
	CHECK(!Water->IsMapInPlace() && World.SceneGPU->Waters[World.SceneGPU->Meshes[0].Water].Map == 0);

	// One without a shore can't be baked, and has no map after that
	AWater* Sea = new AWater();
	Sea->Ocean     = true;
	Sea->FlowSpeed = 2;
	Sea->MapTexelSize = 0.5f; // looks for land every 4 m then
	Add(Sea, Vector3(24, 0, 20), Vector3(1, 1, 1));
	World.UpdateRenderStates();
	CHECK(!World.BakeWaterMap(*Sea, Path.string(), &Error) && !Error.empty());
	CHECK_MSG(Sea->Map.Path.empty() && Sea->ShapedMesh.Path.empty() && !World.SceneGPU->Ocean.StaysFlat, "as it was before");

	// An ocean doesn't flow: its map ends where it does
	Sea->Trans.Position = Pillar->Trans.Position;
	Sea->MarkTransformDirty();
	World.UpdateTransforms();
	World.UpdateRenderStates();
	REQUIRE_MSG(World.BakeWaterMap(*Sea, Path.string(), &Error), Error);
	REQUIRE(Sea->Map.Get() != nullptr);
	CHECK(fabsf(Sea->Map.Get()->Origin.X + 5) < 0.01f && Sea->Map.Get()->FlowSpeed == 0);
	World.ClearWorld();
}

///////////////////////////////////////////////////////////////////////////////////////////////////
// Levels loading in the background

TEST_CASE(World, LevelsLoadInTheBackground)
{
	EngineWorld& World = GetTestWorld();
	const std::filesystem::path TestDir = GetPrefabTestDirectory();
	const std::filesystem::path LevelPath = TestDir / "async_level.clvl";

	CloseCurrentLevelDocument();
	REQUIRE(SaveTemplatePrefab(World, TestDir / "async_prefab.clvl"));
	World.ClearWorld();

	// A level of two prefab instances, a light and a light below it
	for (int i = 0; i < 2; i++)
	{
		ALevelThing* Instance = World.AddLevelInstance(AssetRef<HLevel>("PrefabTests/async_prefab.clvl"));
		REQUIRE(Instance != nullptr);
		Instance->Guid = HGuid();
		Instance->Trans.Position = Vector3((float)i, 0.0f, 0.0f);
	}
	ALight* Parent = new ALight();
	ALight* Child  = new ALight();
	for (ALight* Light : { Parent, Child })
	{
		Light->World = &World;
		Light->Guid  = HGuid();
		World.AddThing(Light);
	}
	REQUIRE(World.SetThingParent(Child, Parent));
	const u64 ParentGuid = Parent->Guid, ChildGuid = Child->Guid;
	World.SaveWorldLevel(LevelPath.string().c_str());
	const size_t ThingCount = World.AllThings.Size();
	World.ClearWorld();
	REQUIRE(!World.Assets.HasPath("PrefabTests/async_prefab.clvl"));

	const auto Finish = [&](HLevelLoad& Load)
	{
		float Progress = 0.0f;
		for (int i = 0; i < 5000 && !Load.IsReady() && !Load.HasFailed(); i++)
		{
			World.UpdateLoading();
			CHECK(Load.GetProgress() >= Progress);
			Progress = Load.GetProgress();
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
	};
	const auto CheckWorld = [&]
	{
		CHECK(World.AllThings.Size() == ThingCount);
		CHECK(CountThingsByExactType(World, Reflection::FindStruct<AStage3PrefabRootThing>()) == 2);
		AThing* LoadedChild = World.FindThingByGuid(ChildGuid);
		CHECK(LoadedChild != nullptr && LoadedChild->Parent != nullptr && (u64)LoadedChild->Parent->Guid == ParentGuid);
	};

	// Asked for, ready some updates later, applied
	AStage3PrefabRootThing::PreparedCount = 0;
	AStage3PrefabRootThing::CreatedCount  = 0;
	std::shared_ptr<HLevelLoad> Load = World.LoadLevelAsync(LevelPath.string());
	Finish(*Load);
	REQUIRE(Load->IsReady());
	CHECK_MSG(AStage3PrefabRootThing::PreparedCount == 2 && AStage3PrefabRootThing::CreatedCount == 0, "prepared, not created");
	CHECK(Load->GetProgress() == 1.0f);
	CHECK_MSG(World.AllThings.Size() == 0, "nothing of it is in the world before");
	HLevel* Level = World.ApplyLevel(*Load);
	REQUIRE(Level != nullptr);
	CheckWorld();
	CHECK_MSG(AStage3PrefabRootThing::PreparedCount == 2 && AStage3PrefabRootThing::CreatedCount == 2, "created with what was prepared");
	CHECK_MSG(World.ApplyLevel(*Load) == nullptr, "only once");
	World.ClearWorld();
	DeleteLoadedLevelShellAfterWorldClear(Level);

	// Applied at once: waits
	Load = World.LoadLevelAsync(LevelPath.string());
	Level = World.ApplyLevel(*Load);
	REQUIRE(Level != nullptr);
	CheckWorld();
	World.ClearWorld();
	DeleteLoadedLevelShellAfterWorldClear(Level);

	// Let go of on the way, and once ready
	for (int Updates : { 0, 1, 2, 3, 5000 })
	{
		Load = World.LoadLevelAsync(LevelPath.string());
		for (int i = 0; i < Updates && !Load->IsReady(); i++)
		{
			World.UpdateLoading();
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		Load = nullptr;
		CHECK(World.Assets.GetLoadingCount() == 0 && !World.Assets.HasPath("PrefabTests/async_prefab.clvl"));
	}

	// Not there
	Load = World.LoadLevelAsync("PrefabTests/no_such_level.clvl");
	Finish(*Load);
	CHECK(Load->HasFailed());
	CHECK(World.ApplyLevel(*Load) == nullptr);
}

///////////////////////////////////////////////////////////////////////////////////////////////////
// Levels as parts of a world

// A part comes in somewhere else than it was saved, without its bodies, and goes again on its own
TEST_CASE(World, LevelPartsComeAndGo)
{
	EngineWorld& World = GetTestWorld();
	const std::filesystem::path LevelPath = GetPrefabTestDirectory() / "part.clvl";
	CloseCurrentLevelDocument();
	World.ClearWorld();

	const auto Add = [&World](AThing* Thing, const Vector3& Position)
	{
		Thing->World = &World;
		Thing->Guid  = HGuid();
		Thing->Trans.Position = Position;
		World.AddThing(Thing);
		return (u64)Thing->Guid;
	};

	AStage1TargetThing* Target = new AStage1TargetThing();
	AInvisibleWall*     Wall   = new AInvisibleWall();
	Wall->Collision.Profile = "WorldStatic";
	const u64 TargetGuid = Add(Target, Vector3(1, 0, 0));
	const u64 WallGuid   = Add(Wall, Vector3(10, 0, 0));
	const u64 ChildGuid  = Add(new ALight(), Vector3(2, 0, 0));
	REQUIRE(World.SetThingParent(World.FindThingByGuid(ChildGuid), Target, false));
	World.SaveWorldLevel(LevelPath.string().c_str());
	World.ClearWorld();

	// Always there, and refers to a thing of the part
	AStage1RefThing* Ref = new AStage1RefThing();
	Ref->Target.Guid = TargetGuid;
	Ref->World = &World;
	Ref->Guid  = HGuid();
	World.AddThing(Ref, false);

	const auto HitsWallAt = [&](float X) { return World.CastRayClosestHit(Vector3(X, 0, 5), Vector3(X, 0, -5), ~0).bHasIntersection; };

	for (int Round = 0; Round < 2; Round++)
	{
		std::shared_ptr<HLevelLoad> Load = World.LoadLevelAsync(LevelPath.string());
		Load->Offset   = Vector3(1000, 0, 0);
		Load->bPhysics = false;
		Load->bPart    = true;
		std::unique_ptr<HLevel> Part(World.ApplyLevel(*Load));
		REQUIRE(Part != nullptr);

		AThing* Loaded = World.FindThingByGuid(TargetGuid);
		REQUIRE(Loaded != nullptr);
		CHECK_MSG(Loaded->GetWorldTransform().Position.X == 1001.0f, "at the part's place");
		CHECK_MSG(World.FindThingByGuid(ChildGuid)->GetWorldTransform().Position.X == 1003.0f, "what is attached follows, once");
		CHECK_MSG(Ref->Target.Thing == Loaded, "waiting references find it");

		CHECK_MSG(!HitsWallAt(1010), "no bodies yet");
		World.SetLevelPhysics(*Part, true);
		CHECK(HitsWallAt(1010));

		// Bodies that don't move by themselves still have to be found where they are put
		World.Physics.Step(0.01f, 6);
		World.FindThingByGuid(WallGuid)->SetWorldTransform(Transform(Vector3(1050, 0, 0)));
		World.UpdateRenderStates();
		World.Physics.Step(0.01f, 6);
		CHECK_MSG(HitsWallAt(1050) && !HitsWallAt(1010), "moved");

		World.SetLevelPhysics(*Part, false);
		CHECK(!HitsWallAt(1050));

		World.RemoveLevel(*Part);
		CHECK_MSG(World.AllThings.Size() == 1 && World.FindThingByGuid(TargetGuid) == nullptr, "only the part is gone");
		CHECK_MSG(Ref->Target.Thing == nullptr && (u64)Ref->Target.Guid == TargetGuid, "references are empty and wait again");
		CHECK(World.Physics.mWorld->getNumCollisionObjects() == 0);
	}
	World.ClearWorld();
}

///////////////////////////////////////////////////////////////////////////////////////////////////
// World tiles

namespace
{
	nlohmann::json MakeTileTestThing(const char* TypeGuid, u64 Guid, const char* Name, const Vector3& Position, const Vector3& Scale = Vector3(1.0f))
	{
		nlohmann::json Thing;
		Thing["0_type_guid"] = TypeGuid;
		Thing["0_version"]   = 1;
		Thing["1_Guid"]      = Guid;
		Thing["Name"]        = Name;
		Transform Place;
		Place.Position = Position;
		Place.Scale    = Scale;
		Reflection_SerialiseStructJson(Place, Thing["Trans"]);
		return Thing;
	}

	const char* const TileTestTarget = "87B37F41-799F-47E8-A245-91433E30D641"; // AStage1TargetThing

	std::string MakeTileTestWorld(const char* Name, const std::vector<HWorldTileLayer>& Layers)
	{
		const std::filesystem::path Path = GetPrefabTestDirectory() / (std::string(Name) + ".clvl");
		std::error_code Code;
		std::filesystem::remove_all(GetWorldTilesFolder(Path), Code);
		HLevel Level;
		Level.TileLayers = Layers;
		SaveLevelFile(Path.string().c_str(), Level, {});
		return Path.string();
	}

	std::vector<std::string> ListTileTestFiles(const std::string& Level, const std::vector<HWorldTileLayer>& Layers)
	{
		std::vector<std::string> Names;
		for (const HWorldTileFile& File : FindWorldTileFiles(Level, Layers))
			Names.push_back(Layers[File.Layer].Name + "/" + File.Path.stem().string());
		return Names;
	}
}

// Things go to the tile they are in and come back from it, whoever put them, and only what changed is written
TEST_CASE(World, TileFilesKeepThings)
{
	int X = 0, Z = 0;
	std::string Source;
	CHECK(ParseWorldTileName("12_-7", X, Z, Source) && X == 12 && Z == -7 && Source.empty());
	CHECK(ParseWorldTileName("-1_0.Towns", X, Z, Source) && X == -1 && Z == 0 && Source == "Towns");
	for (const char* Name : { "", "12", "12_", "_3", "1_2.", "01_2", "-0_1", "1_2x", "a_b" })
		CHECK_MSG(!ParseWorldTileName(Name, X, Z, Source), Name);

	const std::vector<HWorldTileLayer> Layers = { { "Small", 100.0f, 200.0f, 50.0f }, { "Large", 1000.0f, 4000.0f, 0.0f } };
	const std::string Level = MakeTileTestWorld("tile_files", Layers);
	const char* const Wall  = Reflection::FindStruct<AInvisibleWall>()->Guid;

	Editor::HWorldTileFiles Files(GCurrentProject->DataPath, [](const std::string&, Box&) { return false; });
	REQUIRE(Files.Open(Level));

	nlohmann::json Things = nlohmann::json::array(), Report;
	Things.push_back(MakeTileTestThing(TileTestTarget, 11, "Near", Vector3(10.5f, 1, 20)));
	Things.push_back(MakeTileTestThing(TileTestTarget, 12, "Behind", Vector3(-10, 0, -120)));
	Things.push_back(MakeTileTestThing(TileTestTarget, 13, "Attached", Vector3(500, 0, 0)));
	Things.back()["1_Parent"] = 11u;
	Things.push_back(MakeTileTestThing(Wall, 14, "Long", Vector3(10, 0, 10), Vector3(300, 1, 1)));

	Editor::HWorldTileFiles::HPutOptions Put;
	Put.Source = "Script";
	Put.bKeepGuids = true;
	Put.bDryRun = true;
	REQUIRE(Files.Put(Things, Put, Report));
	CHECK_MSG(ListTileTestFiles(Level, Layers).empty(), "a dry run writes nothing");
	Put.bDryRun = false;
	REQUIRE(Files.Put(Things, Put, Report));
	CHECK((ListTileTestFiles(Level, Layers) == std::vector<std::string>{ "Small/-1_-2.Script", "Small/0_0.Script", "Large/0_0.Script" }));
	CHECK(Report["too_large_for_layer"]["count"] == 1);

	nlohmann::json Tile;
	REQUIRE(LoadSavedLevelJson(GetWorldTilesFolder(Level) / "Small/-1_-2.Script.clvl", Tile));
	CHECK_MSG(Tile["things"][0]["Trans"]["Position"]["X"] == 90.0 && Tile["things"][0]["Trans"]["Position"]["Z"] == 80.0, "from the tile's corner");

	// By hand, next to them
	Editor::HWorldTileFiles::HPutOptions Hand;
	REQUIRE(Files.Put(nlohmann::json::array({ MakeTileTestThing(TileTestTarget, 21, "Mine", Vector3(15, 0, 15)) }), Hand, Report));
	CHECK_MSG(!Files.Put(nlohmann::json::array({ MakeTileTestThing(TileTestTarget, 11, "Taken", Vector3(15, 0, 15)) }), Hand, Report), "the GUID is the script's");
	REQUIRE(Files.Put(nlohmann::json::array({ MakeTileTestThing(TileTestTarget, 22, "Other", Vector3(150, 0, 15)) }), Hand, Report));
	REQUIRE(Files.Put(nlohmann::json::array({ MakeTileTestThing(TileTestTarget, 21, "Mine", Vector3(250, 0, 15)) }), Hand, Report));
	CHECK_MSG((ListTileTestFiles(Level, Layers) == std::vector<std::string>{ "Small/-1_-2.Script", "Small/0_0.Script", "Small/1_0", "Small/2_0", "Large/0_0.Script" }), "moved, others stay");

	// The script again: the same, then less
	REQUIRE(Files.Put(Things, Put, Report));
	CHECK(Report["files"]["written"] == 0 && Report["files"]["unchanged"] == 3);
	Things.erase(1);
	REQUIRE(Files.Put(Things, Put, Report));
	CHECK(Report["files"]["written"] == 0 && Report["files"]["removed"] == 1);

	const auto Find = [&](const char* Name) -> nlohmann::json
	{
		nlohmann::json Found;
		Editor::HWorldTileFiles::HQueryOptions Query;
		Query.Name = Name;
		return Files.Query(Query, Found) && Found["count"] == 1 ? Found["things"][0] : nlohmann::json();
	};
	CHECK((Find("Attached")["position"] == nlohmann::json{ 510.5, 1.0, 20.0 }));
	Editor::HWorldTileFiles::HQueryOptions Around;
	Around.X = 251; Around.Z = 15; Around.Radius = 5;
	REQUIRE(Files.Query(Around, Report = nlohmann::json()));
	CHECK_MSG(Report["count"] == 1 && Report["things"][0]["name"] == "Mine", "nothing further away");

	// Another script counts from the same number; what it says about its own things still holds
	nlohmann::json Second = nlohmann::json::array();
	Second.push_back(MakeTileTestThing(TileTestTarget, 11, "SecondRoot", Vector3(810, 0, 10)));
	Second.push_back(MakeTileTestThing("960B701B-52F4-446F-BA85-03026EA0D0A8", 12, "SecondRef", Vector3(1, 0, 0))); // AStage1RefThing
	Second.back()["1_Parent"] = 11u;
	Second.back()["Target"]   = std::string(TileTestTarget) + "===11";
	Editor::HWorldTileFiles::HPutOptions PutSecond;
	PutSecond.Source = "Second";
	REQUIRE(Files.Put(Second, PutSecond, Report));
	REQUIRE(LoadSavedLevelJson(GetWorldTilesFolder(Level) / "Small/8_0.Second.clvl", Tile));
	const u64 SecondGuid = Tile["things"][0]["1_Guid"].get<u64>();
	CHECK(SecondGuid != 11 && Tile["things"][1]["1_Parent"] == SecondGuid);
	CHECK(Tile["things"][1]["Target"] == std::string(TileTestTarget) + "===" + std::to_string(SecondGuid));
	REQUIRE(Files.Put(Second, PutSecond, Report));
	CHECK_MSG(Report["files"]["written"] == 0, "the same every time");

	// The editor: a script's thing made one's own and moved, one deleted, a new one
	const std::filesystem::path Folder = GetWorldTilesFolder(Level);
	Editor::HWorldTileFiles::HEdits Edits;
	Edits.Things  = { MakeTileTestThing(TileTestTarget, 11, "NearOwn", Vector3(20, 0, 20)), MakeTileTestThing(TileTestTarget, 13, "AttachedOwn", Vector3(1, 0, 0)), MakeTileTestThing(TileTestTarget, 31, "New", Vector3(20, 0, 30)) };
	Edits.Things[1]["1_Parent"] = 11u;
	Edits.Removed = { 22 };
	Edits.Files   = { { 0, 0, 0, "Script", Folder / "Small/0_0.Script.clvl" }, { 0, 1, 0, "", Folder / "Small/1_0.clvl" } };
	Edits.Layers  = { { 11, 0 } };
	Edits.Folder  = GetPrefabTestDirectory() / "tile_overlay";
	std::error_code Code;
	std::filesystem::remove_all(Edits.Folder, Code);
	const std::vector<std::string> Untouched = ListTileTestFiles(Level, Layers);
	REQUIRE(Files.ApplyEdits(Edits, Report));
	CHECK_MSG(ListTileTestFiles(Level, Layers) == Untouched, "elsewhere, for playing without saving");
	std::vector<HWorldTileFile> Overlaid = FindWorldTileFiles(Level, Layers, nullptr, Edits.Folder);
	CHECK_MSG(Overlaid.size() == Untouched.size() + 1, "with a new file, and emptied ones still there");
	CHECK(std::count_if(Overlaid.begin(), Overlaid.end(), [&](const HWorldTileFile& File) { return File.Path.string().starts_with(Edits.Folder.string()); }) == 3);
	Edits.Folder.clear();
	REQUIRE(Files.ApplyEdits(Edits, Report));
	CHECK_MSG((ListTileTestFiles(Level, Layers) == std::vector<std::string>{ "Small/0_0", "Small/2_0", "Small/8_0.Second", "Large/0_0.Script" }), "saved");
	CHECK((Find("AttachedOwn")["position"] == nlohmann::json{ 21.0, 0.0, 20.0 }));
	CHECK_MSG(!Files.Put(Things, { .Source = "Script", .bKeepGuids = true }, Report), "taken");
	REQUIRE(Files.Check(Report = nlohmann::json()));
	CHECK_MSG(Report["success"] == true, Report.dump());

	// The second script again, after its things were changed by hand: they stay as they were made
	nlohmann::json Mine = MakeTileTestThing(TileTestTarget, SecondGuid, "OwnNow", Vector3(815, 0, 10));
	Edits = {};
	Edits.Things = { Mine };
	Edits.Files  = { { 0, 8, 0, "Second", Folder / "Small/8_0.Second.clvl" } };
	Edits.Removed = { Tile["things"][1]["1_Guid"].get<u64>() };
	REQUIRE(Files.ApplyEdits(Edits, Report));
	REQUIRE(Files.Put(Second, PutSecond, Report = nlohmann::json()));
	CHECK_MSG(Report["left_to_those_who_changed_them"] == 1, Report.dump());
	CHECK(Find("OwnNow")["guid"] == SecondGuid && Find("SecondRoot").is_null());

	// Other tiles and back
	std::map<std::string, std::string> Before;
	const auto ReadAll = [&]
	{
		std::map<std::string, std::string> Texts;
		for (const HWorldTileFile& File : FindWorldTileFiles(Level, Layers))
		{
			std::ifstream Stream(File.Path, std::ios::binary);
			Texts[File.Path.string()] = std::string(std::istreambuf_iterator<char>(Stream), {});
		}
		return Texts;
	};
	Before = ReadAll();
	REQUIRE(Files.Retile("Small", 64.0f, false, Report));
	CHECK((Find("Mine")["tile"] == "Small/3_0" && Find("Mine")["position"] == nlohmann::json{ 250.0, 0.0, 15.0 }));
	REQUIRE(Files.Check(Report = nlohmann::json()));
	CHECK_MSG(Report["success"] == true, Report.dump());
	REQUIRE(Files.Retile("Small", 100.0f, false, Report));
	CHECK_MSG(ReadAll() == Before, "to the letter");

	// A water's map goes with it, and away with it
	const std::filesystem::path DataPath = GCurrentProject->DataPath, MapPath = GetPrefabTestDirectory() / "tile_files_Water_0000000000000033.cwater";
	const std::string           MapFile  = "_Water_0000000000000033.cwater";
	std::ofstream(MapPath, std::ios::binary) << "map";
	nlohmann::json Lake = MakeTileTestThing(Reflection::FindStruct<AWater>()->Guid, 0x33, "Lake", Vector3(510, 0, 10));
	Lake["Map"] = std::string(Reflection::FindStruct<HWaterMap>()->Guid) + "===" + MapPath.lexically_relative(DataPath).generic_string();
	Edits = {};
	Edits.Things = { Lake };
	Edits.Layers = { { 0x33, 0 } };
	REQUIRE(Files.ApplyEdits(Edits, Report));
	CHECK(std::filesystem::exists(Folder / ("Small/5_0" + MapFile)) && Find("Lake")["tile"] == "Small/5_0");
	REQUIRE(LoadSavedLevelJson(Folder / "Small/5_0.clvl", Tile));
	CHECK((DataPath / Tile["things"][0]["Map"].get<std::string>().substr(39)).lexically_normal() == (Folder / ("Small/5_0" + MapFile)).lexically_normal());
	Edits.Things = {};
	Edits.Layers = {};
	Edits.Removed = { 0x33 };
	Edits.Files  = { { 0, 5, 0, "", Folder / "Small/5_0.clvl" } };
	REQUIRE(Files.ApplyEdits(Edits, Report));
	CHECK(!std::filesystem::exists(Folder / ("Small/5_0" + MapFile)));

	// Without the file, as while it is being baked, it is saved all the same
	const std::string Missing = std::string(Reflection::FindStruct<HWaterMap>()->Guid) + "===missing_Water_0000000000000033.cwater";
	Lake["Map"]   = Missing;
	Edits         = {};
	Edits.Things  = { Lake };
	Edits.Layers  = { { 0x33, 0 } };
	REQUIRE(Files.ApplyEdits(Edits, Report));
	REQUIRE(LoadSavedLevelJson(Folder / "Small/5_0.clvl", Tile));
	CHECK(Tile["things"][0]["Map"] == Missing);
	Edits         = {};
	Edits.Removed = { 0x33 };
	Edits.Files   = { { 0, 5, 0, "", Folder / "Small/5_0.clvl" } };
	REQUIRE(Files.ApplyEdits(Edits, Report));

	// What check finds
	std::filesystem::copy_file(GetWorldTilesFolder(Level) / "Small/2_0.clvl", GetWorldTilesFolder(Level) / "Small/7_0.clvl");
	std::filesystem::copy_file(GetWorldTilesFolder(Level) / "Small/2_0.clvl", GetWorldTilesFolder(Level) / "Small/nonsense.clvl");
	REQUIRE(Files.Check(Report = nlohmann::json()));
	CHECK_MSG(Report["success"] == false && Report["errors"]["count"] == 2, Report.dump());
}

// Tiles come and go around the viewer, one state at a time
TEST_CASE(World, TilesComeAndGo)
{
	EngineWorld& World = GetTestWorld();
	CloseCurrentLevelDocument();
	World.ClearWorld();

	const std::vector<HWorldTileLayer> Layers = { { "Small", 100.0f, 200.0f, 50.0f }, { "Scenery", 100.0f, 400.0f, 0.0f } };
	const std::string Level = MakeTileTestWorld("tile_world", Layers);
	const char* const Wall  = Reflection::FindStruct<AInvisibleWall>()->Guid;

	Editor::HWorldTileFiles Files(GCurrentProject->DataPath, [](const std::string&, Box&) { return false; });
	REQUIRE(Files.Open(Level));
	nlohmann::json Things = nlohmann::json::array(), Report;
	for (u64 i = 0; i < 20; i++) // a row of tiles with a wall each
	{
		Things.push_back(MakeTileTestThing(Wall, 100 + i, "Wall", Vector3(50.0f + i * 100.0f, 0, 50)));
		Things.back()["Collision"]["Profile"] = "WorldStatic";
	}
	REQUIRE(Files.Put(Things, {}, Report));
	Editor::HWorldTileFiles::HPutOptions Scenery;
	Scenery.Layer = "Scenery";
	REQUIRE(Files.Put(nlohmann::json::array({ MakeTileTestThing(Wall, 200, "Backdrop", Vector3(50, 0, 50)) }), Scenery, Report));

	{
		HWorldTiles Tiles(World, Level, Layers);
		REQUIRE(Tiles.GetTiles().size() == 21);
		std::vector<std::string> Changes;
		Tiles.OnStateChange = [&](const HWorldTile& Tile, EWorldTileState Before)
		{
			if (Tile.Layer == 0 && Tile.X == 0)
				Changes.push_back(GetWorldTileStateName(Tile.State));
		};
		const auto State = [&](int X) { return Tiles.FindTile(0, X, 0)->State; };
		const auto HitsWallAt = [&](float X) { return World.CastRayClosestHit(Vector3(X, 0, 60), Vector3(X, 0, 40), ~0).bHasIntersection; };
		const auto Settle = [&](const Vector3& Viewer)
		{
			const auto Start = std::chrono::steady_clock::now();
			for (int Quiet = 0; Quiet < 5 && std::chrono::steady_clock::now() - Start < std::chrono::seconds(20);)
			{
				const size_t Things = World.AllThings.Size();
				std::vector<EWorldTileState> States;
				for (const auto& Tile : Tiles.GetTiles())
					States.push_back(Tile->State);
				Tiles.Update(Viewer);
				CHECK_MSG(std::abs((int)World.AllThings.Size() - (int)Things) <= 1, "one tile a frame");
				World.UpdateLoading();
				bool bQuiet = true;
				for (size_t Tile = 0; Tile < States.size(); Tile++)
					bQuiet &= Tiles.GetTiles()[Tile]->State == States[Tile] && States[Tile] != EWorldTileState::Loading;
				Quiet = bQuiet ? Quiet + 1 : 0;
				std::this_thread::yield();
			}
		};

		Settle(Vector3(50, 0, 50));
		CHECK(Tiles.IsReady(Vector3(50, 0, 50)));
		CHECK_MSG((Changes == std::vector<std::string>{ "Loading", "Loaded", "Visible", "Active" }), "in this order");
		CHECK(State(0) == EWorldTileState::Active && State(1) == EWorldTileState::Active);
		CHECK_MSG(State(2) == EWorldTileState::Visible, "150 m away: seen, no physics");
		CHECK(HitsWallAt(50) && HitsWallAt(150) && !HitsWallAt(250));
		CHECK_MSG(State(3) == EWorldTileState::Unloaded, "250 m away");
		CHECK_MSG(Tiles.FindTile(1, 0, 0)->State == EWorldTileState::Visible, "a layer without physics");

		// A bit further than they came: they stay
		Settle(Vector3(160, 0, 50));
		CHECK(State(0) == EWorldTileState::Active);
		CHECK(State(3) == EWorldTileState::Visible && State(4) == EWorldTileState::Loaded);
		Settle(Vector3(170, 0, 50));
		CHECK(State(0) == EWorldTileState::Visible && !HitsWallAt(50));
		Settle(Vector3(350, 0, 50));
		CHECK_MSG(State(0) == EWorldTileState::Visible, "250 m away, came at 200");
		Settle(Vector3(370, 0, 50));
		CHECK(State(0) == EWorldTileState::Unloaded && World.FindThingByGuid(100) == nullptr);

		// Pinned, and a jump
		Tiles.FindTile(0, 0, 0)->bPinned = true;
		Tiles.LoadNow(Vector3(1550, 0, 50));
		CHECK(Tiles.IsReady(Vector3(1550, 0, 50)) && HitsWallAt(1550));
		CHECK(State(0) == EWorldTileState::Visible && State(3) == EWorldTileState::Unloaded);
		CHECK(World.AllThings.Size() == 6);

		// Files change under it
		REQUIRE(Files.Put(nlohmann::json::array({ MakeTileTestThing(Wall, 115, "Wall", Vector3(1550, 0, 150)) }), {}, Report));
		Tiles.Refresh();
		CHECK(Tiles.FindTile(0, 15, 0) == nullptr && World.FindThingByGuid(115) == nullptr);
		Tiles.LoadNow(Vector3(1550, 0, 50));
		CHECK(State(14) == EWorldTileState::Active && World.FindThingByGuid(115) != nullptr);
		CHECK(Tiles.FindTile(0, 0, 0)->bPinned);
	}
	CHECK_MSG(World.AllThings.Size() == 0 && World.Physics.mWorld->getNumCollisionObjects() == 0, "nothing left behind");
}
