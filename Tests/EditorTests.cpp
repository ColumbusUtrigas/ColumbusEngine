#include "TestFramework.h"

#include "Core/Reflection.h"
#include "Editor/CommonUI.h"
#include "Editor/EditorUndo.h"
#include "Graphics/World.h"
#include "Scene/Project.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <unordered_map>

using namespace Columbus;
using Testing::GetTestWorld;

// Editor documents without the UI: undo history and edit grouping and the property clipboard (Editor,
// no GPU); restoring and copying things and level settings through a real editor world (EditorWorld).

///////////////////////////////////////////////////////////////////////////////////////////////////
// Test types

class AUndoTestThing : public AThing
{
	CREFLECT_BODY_STRUCT_VIRTUAL(AThing);
	using Super = AThing;
public:
	int Value = 0;
	std::vector<int> Values;
	ThingRef<ALight> Target;
};
CREFLECT_DECLARE_STRUCT_WITH_PARENT_VIRTUAL(AUndoTestThing, AThing, 1, "D46D92E3-9565-425B-9643-E827763E64D3");

CREFLECT_DEFINE_VIRTUAL(AUndoTestThing);
CREFLECT_STRUCT_BEGIN(AUndoTestThing, "")
	CREFLECT_STRUCT_DEFINE_INSTANTIATE()
	CREFLECT_STRUCT_FIELD(int, Value, "")
	CREFLECT_STRUCT_FIELD_ARRAY(int, Values, "")
	CREFLECT_STRUCT_FIELD_THINGREF(ALight, Target, "")
CREFLECT_STRUCT_END()

namespace
{
	struct HFieldClipboardTestStruct
	{
		int Count = 0;
		float Weight = 0.0f;
		Vector3 Offset;
		Vector3 Scale = Vector3(1.0f);
		Transform Placement;
		Transform OtherPlacement;
		std::vector<float> Weights;
		ThingRef<ALight> Light;
	};
}

CREFLECT_DECLARE_STRUCT(HFieldClipboardTestStruct, 1, "A713F59D-767B-4EE0-BC9D-71BA902E7E16")
CREFLECT_STRUCT_BEGIN(HFieldClipboardTestStruct, "")
	CREFLECT_STRUCT_FIELD(int, Count, "")
	CREFLECT_STRUCT_FIELD(float, Weight, "")
	CREFLECT_STRUCT_FIELD(Columbus::Vector3, Offset, "")
	CREFLECT_STRUCT_FIELD(Columbus::Vector3, Scale, "")
	CREFLECT_STRUCT_FIELD(Columbus::Transform, Placement, "")
	CREFLECT_STRUCT_FIELD(Columbus::Transform, OtherPlacement, "")
	CREFLECT_STRUCT_FIELD_ARRAY(float, Weights, "")
	CREFLECT_STRUCT_FIELD_THINGREF(ALight, Light, "")
CREFLECT_STRUCT_END()

///////////////////////////////////////////////////////////////////////////////////////////////////
// History

static HUndoTransaction MakeStep(const char* Name, u64 Key, std::optional<std::string> Before, std::optional<std::string> After)
{
	return HUndoTransaction{ Name, { HUndoChange{ Key, std::move(Before), std::move(After) } } };
}

TEST_CASE(Editor, HistoryUndoRedo)
{
	HUndoHistory History;
	CHECK(!History.CanUndo() && !History.CanRedo());

	REQUIRE(History.Push(MakeStep("A", 1, "a0", "a1")));
	REQUIRE(History.Push(MakeStep("B", 2, std::nullopt, "b1")));
	CHECK(History.GetUndoName() == "B");

	const HUndoTransaction* Undone = History.Undo();
	REQUIRE(Undone != nullptr);
	CHECK(Undone->Name == "B" && Undone->Changes.size() == 1 && !Undone->Changes[0].Before);
	CHECK(History.GetUndoName() == "A" && History.GetRedoName() == "B");

	const HUndoTransaction* Redone = History.Redo();
	REQUIRE(Redone != nullptr);
	CHECK(Redone->Name == "B" && !History.CanRedo());

	History.Undo();
	REQUIRE(History.Push(MakeStep("C", 3, "c0", "c1")));
	CHECK_MSG(!History.CanRedo(), "a new step discards the redo list");
	CHECK(History.GetUndoCount() == 2 && History.GetUndoName() == "C");
	CHECK(History.Redo() == nullptr);
}

TEST_CASE(Editor, HistoryMergesAndDropsNoOps)
{
	HUndoHistory History;
	CHECK_MSG(!History.Push(MakeStep("Nothing", 1, "same", "same")), "a change that ends where it started is not a step");
	CHECK_MSG(!History.Push(MakeStep("Missing", 1, std::nullopt, std::nullopt)), "nothing to nothing is not a step");

	HUndoTransaction Step{ "Merged", { { 1, "x0", "x1" }, { 2, "y0", "y1" }, { 1, "x1", "x2" }, { 2, "y1", "y0" } } };
	REQUIRE(History.Push(std::move(Step)));

	const HUndoTransaction* Merged = History.Undo();
	REQUIRE(Merged != nullptr);
	REQUIRE_MSG(Merged->Changes.size() == 1, "key 2 returned to its start and was dropped");
	CHECK(Merged->Changes[0].Key == 1 && Merged->Changes[0].Before == "x0" && Merged->Changes[0].After == "x2");
}

TEST_CASE(Editor, HistorySavedPointAndLimit)
{
	HUndoHistory History;
	CHECK(!History.HasUnsavedChanges());

	History.Push(MakeStep("A", 1, "0", "1"));
	CHECK(History.HasUnsavedChanges());
	History.MarkSaved();
	CHECK(!History.HasUnsavedChanges());

	History.Undo();
	CHECK_MSG(History.HasUnsavedChanges(), "undoing past the save modifies the document");
	History.Redo();
	CHECK_MSG(!History.HasUnsavedChanges(), "redoing back to the save is unmodified");

	History.Undo();
	History.Push(MakeStep("B", 1, "0", "2"));
	CHECK_MSG(History.HasUnsavedChanges(), "the saved step can no longer be reached");

	History.Clear();
	CHECK(!History.HasUnsavedChanges() && !History.CanUndo());

	for (int i = 0; i < (int)HUndoHistory::MaxSteps + 10; i++)
		History.Push(MakeStep("Step", 1, std::to_string(i), std::to_string(i + 1)));
	CHECK(History.GetUndoCount() == HUndoHistory::MaxSteps);
}

TEST_CASE(Editor, GestureOneStepPerInteraction)
{
	std::string State = "start";
	const HUndoGesture::CaptureFn Capture = [&State](u64) { return std::optional<std::string>(State); };
	HUndoGesture Gesture;
	HUndoTransaction Step;

	Gesture.Begin(7, Capture);
	State = "dragging";
	Gesture.MarkChanged("Move");
	CHECK_MSG(!Gesture.End(true, Capture, Step), "no step while the interaction lasts");

	Gesture.Begin(7, Capture); // pending: keeps the state from before the drag
	State = "dropped";
	Gesture.MarkChanged("Rotate");
	REQUIRE(Gesture.End(false, Capture, Step));
	CHECK_MSG(Step.Name == "Move", "the first name of the interaction names the step");
	REQUIRE(Step.Changes.size() == 1);
	CHECK(Step.Changes[0].Key == 7 && Step.Changes[0].Before == "start" && Step.Changes[0].After == "dropped");

	Gesture.Begin(7, Capture);
	Gesture.MarkChanged("Edit");
	CHECK_MSG(!Gesture.End(false, Capture, Step), "an edit that changed nothing is not a step");

	Gesture.Begin(std::nullopt, Capture);
	Gesture.MarkChanged("Edit");
	CHECK_MSG(!Gesture.IsPending(), "nothing to edit, nothing pending");

	Gesture.Begin(7, Capture);
	State = "typed";
	Gesture.MarkChanged("Edit");
	REQUIRE_MSG(Gesture.Flush(Capture, Step), "flushing outputs a pending edit during the interaction");
	CHECK(Step.Changes[0].Before == "dropped" && Step.Changes[0].After == "typed");
}

TEST_CASE(Editor, GestureSeveralThings)
{
	std::unordered_map<u64, std::string> States = { { 1, "a" }, { 2, "b" }, { 3, "c" } };
	const HUndoGesture::CaptureFn Capture = [&States](u64 Key) { return std::optional<std::string>(States[Key]); };
	HUndoGesture Gesture;
	HUndoTransaction Step;

	Gesture.Begin(std::vector<u64>{ 1, 2, 3 }, Capture);
	States[1] = "a moved";
	States[3] = "c moved";
	Gesture.MarkChanged("Move 3 Things");
	REQUIRE(Gesture.End(false, Capture, Step));
	REQUIRE_MSG(Step.Changes.size() == 2, "one change per thing that changed");
	CHECK(Step.Name == "Move 3 Things");
	CHECK(Step.Changes[0].Key == 1 && Step.Changes[0].Before == "a" && Step.Changes[0].After == "a moved");
	CHECK(Step.Changes[1].Key == 3 && Step.Changes[1].Before == "c" && Step.Changes[1].After == "c moved");
}

///////////////////////////////////////////////////////////////////////////////////////////////////
// Property clipboard

static const Reflection::Field& GetClipboardTestField(const char* Name)
{
	for (const Reflection::Field& Field : Reflection::FindStruct<HFieldClipboardTestStruct>()->Fields)
	{
		if (strcmp(Field.Name, Name) == 0)
			return Field;
	}
	static const Reflection::Field Missing{};
	return Missing;
}

static std::string CopyTestField(HFieldClipboardTestStruct& Object, const char* Name)
{
	return Editor::Reflection_CopyFieldText((char*)&Object, GetClipboardTestField(Name));
}

static bool PasteTestField(HFieldClipboardTestStruct& Object, const char* Name, const std::string& Text)
{
	return Editor::Reflection_PasteFieldText((char*)&Object, GetClipboardTestField(Name), Text);
}

TEST_CASE(Editor, FieldClipboardPastesSameType)
{
	HFieldClipboardTestStruct Source;
	Source.Offset = Vector3(1.0f, 2.0f, 3.0f);
	Source.Placement.Position = Vector3(4.0f, 5.0f, 6.0f);
	Source.Placement.Scale = Vector3(2.0f);
	Source.Weights = { 0.5f, 0.25f };
	Source.Light.Guid = 1234;

	HFieldClipboardTestStruct Target;
	const std::string VectorText = CopyTestField(Source, "Offset");
	REQUIRE(!VectorText.empty());
	CHECK_MSG(Editor::Reflection_CanPasteFieldText(GetClipboardTestField("Scale"), VectorText), "a Vector3 pastes into another Vector3 field");
	REQUIRE(PasteTestField(Target, "Scale", VectorText));
	CHECK(Target.Scale.X == 1.0f && Target.Scale.Y == 2.0f && Target.Scale.Z == 3.0f);

	REQUIRE_MSG(PasteTestField(Target, "OtherPlacement", CopyTestField(Source, "Placement")), "a whole Transform pastes into another Transform");
	CHECK(Target.OtherPlacement.Position.Y == 5.0f && Target.OtherPlacement.Scale.X == 2.0f);

	Target.Weights = { 9.0f, 9.0f, 9.0f };
	REQUIRE(PasteTestField(Target, "Weights", CopyTestField(Source, "Weights")));
	CHECK_MSG(Target.Weights == std::vector<float>({ 0.5f, 0.25f }), "an array paste replaces the elements");

	REQUIRE(PasteTestField(Target, "Light", CopyTestField(Source, "Light")));
	CHECK((u64)Target.Light.Guid == 1234ull && Target.Light.Thing == nullptr);
}

TEST_CASE(Editor, FieldClipboardRejectsOtherValues)
{
	HFieldClipboardTestStruct Source;
	Source.Count = 7;
	HFieldClipboardTestStruct Target;
	Target.Count = 3;

	const std::string VectorText = CopyTestField(Source, "Offset");
	CHECK_MSG(!PasteTestField(Target, "Count", VectorText), "a Vector3 does not paste into an int");
	CHECK_MSG(!PasteTestField(Target, "Placement", VectorText), "a Vector3 does not paste into a Transform");
	CHECK_MSG(!PasteTestField(Target, "Weights", VectorText), "a Vector3 does not paste into an array");
	CHECK_MSG(!PasteTestField(Target, "Weight", CopyTestField(Source, "Count")), "an int does not paste into a float");

	// Text that claims the right type but holds something else is rejected before loading.
	CHECK(!PasteTestField(Target, "Count", R"({"ColumbusField":{"Type":"int","Value":"seven"}})"));
	const std::string VectorType = std::string("struct:") + Reflection::FindStruct<Vector3>()->Guid;
	CHECK(!PasteTestField(Target, "Offset", R"({"ColumbusField":{"Type":")" + VectorType + R"(","Value":{"X":"left"}}})"));
	const std::string LightType = GetClipboardTestField("Light").Typeguid;
	CHECK(!PasteTestField(Target, "Light", R"({"ColumbusField":{"Type":"thing:)" + LightType + R"(","Value":")" + LightType + R"(===12ab"}})"));
	CHECK(!PasteTestField(Target, "Light", R"({"ColumbusField":{"Type":"thing:)" + LightType + R"(","Value":")" + LightType + R"(===99999999999999999999"}})"));
	CHECK(!PasteTestField(Target, "Count", "not json"));
	CHECK_MSG(Target.Count == 3 && Target.Offset.X == 0.0f, "rejected pastes change nothing");
}

///////////////////////////////////////////////////////////////////////////////////////////////////
// Level documents

static ALight* AddTestLight(EngineWorld& World, const char* Name, float Energy)
{
	ALight* Light = new ALight();
	Light->World = &World;
	Light->Name = Name;
	Light->Energy = Energy;
	World.AddThing(Light);
	return Light;
}

// Applies the newest step (undo) or the newest undone step (redo) to the world, as the level editor does.
static bool ApplyNextStep(HUndoHistory& History, EngineWorld& World, HLevel& Level, bool bUndo)
{
	const HUndoTransaction* Step = bUndo ? History.Undo() : History.Redo();
	if (Step == nullptr)
		return false;

	ApplyLevelUndoStep(World, Level, *Step, bUndo);
	return true;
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

TEST_CASE(EditorWorld, EditRestoresInPlace)
{
	EngineWorld& World = GetTestWorld();
	World.ClearWorld();
	HLevel Level;
	Level.World = &World;
	HUndoHistory History;

	AUndoTestThing* Thing = new AUndoTestThing();
	Thing->World = &World;
	Thing->Name = "Undoable";
	Thing->Value = 1;
	Thing->Values = { 1, 2, 3 };
	Thing->Trans.Position = Vector3(1.0f, 2.0f, 3.0f);
	World.AddThing(Thing);
	const u64 Guid = Thing->Guid;

	const std::optional<std::string> Before = CaptureThingState(World, Guid);
	Thing->Name = "Renamed";
	Thing->Value = 2;
	Thing->Values = { 4 };
	Thing->Trans.Position = Vector3(5.0f, 6.0f, 7.0f);
	REQUIRE(History.Push({ "Edit Undoable", { { Guid, Before, CaptureThingState(World, Guid) } } }));

	Thing->bRenderStateDirty = false;
	REQUIRE(ApplyNextStep(History, World, Level, true));
	CHECK_MSG(World.FindThingByGuid(Guid) == Thing, "an edit is undone in place, keeping the object");
	CHECK(Thing->Name == "Undoable" && Thing->Value == 1);
	CHECK_MSG(Thing->Values == std::vector<int>({ 1, 2, 3 }), "arrays are replaced, not appended to");
	CHECK(Thing->Trans.Position.X == 1.0f && Thing->Trans.Position.Y == 2.0f && Thing->Trans.Position.Z == 3.0f);
	CHECK_MSG(Thing->bRenderStateDirty, "the thing is notified as after a Properties edit");

	REQUIRE(ApplyNextStep(History, World, Level, false));
	CHECK(Thing->Name == "Renamed" && Thing->Value == 2 && Thing->Values == std::vector<int>({ 4 }));
	CHECK(Thing->Trans.Position.X == 5.0f && Thing->Trans.Position.Z == 7.0f);

	World.ClearWorld();
}

TEST_CASE(EditorWorld, DeleteRecreatesAndRebindsReferences)
{
	EngineWorld& World = GetTestWorld();
	World.ClearWorld();
	HLevel Level;
	Level.World = &World;
	HUndoHistory History;

	ALight* Light = AddTestLight(World, "UndoTarget", 7.0f);
	const u64 LightGuid = Light->Guid;

	AUndoTestThing* Owner = new AUndoTestThing();
	Owner->World = &World;
	Owner->Name = "UndoOwner";
	Owner->Target.Guid = Light->Guid;
	World.AddThing(Owner);
	REQUIRE_MSG(Owner->Target.Thing == Light, "the reference resolves when its owner is added");

	const std::optional<std::string> Before = CaptureThingState(World, LightGuid);
	World.DeleteThing(Light->StableId);
	World.RefreshThingReferences();
	CHECK_MSG(Owner->Target.Thing == nullptr, "references to a deleted thing are cleared");
	REQUIRE(History.Push({ "Delete UndoTarget", { { LightGuid, Before, std::nullopt } } }));

	REQUIRE(ApplyNextStep(History, World, Level, true));
	ALight* Restored = World.FindThingByGuid<ALight>(LightGuid);
	REQUIRE_MSG(Restored != nullptr, "undoing a delete recreates the thing under its GUID");
	CHECK(Restored->Name == "UndoTarget" && Restored->Energy == 7.0f);
	CHECK_MSG(Owner->Target.Thing == Restored, "references follow the recreated thing");

	REQUIRE(ApplyNextStep(History, World, Level, false));
	CHECK(World.FindThingByGuid(LightGuid) == nullptr);
	CHECK(Owner->Target.Thing == nullptr);

	World.ClearWorld();
}

TEST_CASE(EditorWorld, CreateUndoRedo)
{
	EngineWorld& World = GetTestWorld();
	World.ClearWorld();
	HLevel Level;
	Level.World = &World;
	HUndoHistory History;

	ALight* Light = AddTestLight(World, "UndoCreated", 3.0f);
	const u64 Guid = Light->Guid;
	REQUIRE(History.Push({ "Create UndoCreated", { { Guid, std::nullopt, CaptureThingState(World, Guid) } } }));

	REQUIRE(ApplyNextStep(History, World, Level, true));
	CHECK(World.FindThingByGuid(Guid) == nullptr && World.AllThings.Size() == 0);

	REQUIRE(ApplyNextStep(History, World, Level, false));
	ALight* Recreated = World.FindThingByGuid<ALight>(Guid);
	REQUIRE(Recreated != nullptr);
	CHECK(Recreated->Name == "UndoCreated" && Recreated->Energy == 3.0f);

	World.ClearWorld();
}

TEST_CASE(EditorWorld, PrefabInstanceDeleteUndo)
{
	EngineWorld& World = GetTestWorld();
	CloseCurrentLevelDocument();
	World.ClearWorld();
	HLevel Level;
	Level.World = &World;
	HUndoHistory History;

	const std::filesystem::path Directory = std::filesystem::path(GCurrentProject->DataPath) / "UndoTests";
	std::filesystem::create_directories(Directory);
	AddTestLight(World, "UndoPrefabLight", 5.0f);
	World.SaveWorldLevel((Directory / "undo_prefab.clvl").string().c_str());
	World.ClearWorld();

	ALevelThing* Instance = World.AddLevelInstance(AssetRef<HLevel>("UndoTests/undo_prefab.clvl"));
	REQUIRE(Instance != nullptr);
	Instance->Name = "UndoPrefab";
	Instance->Trans.Position = Vector3(4.0f, 0.0f, 0.0f);
	Instance->Trans.Update();
	Instance->OnUpdateRenderState();
	REQUIRE_MSG(World.AllThings.Size() == 2 && CountTransientThings(World) == 1, "a placed prefab is its root and one transient child");
	const u64 Guid = Instance->Guid;

	const std::optional<std::string> Before = CaptureThingState(World, Guid);
	World.DeleteThing(Instance->StableId);
	REQUIRE_MSG(World.AllThings.Size() == 0, "deleting the root deletes its children");
	REQUIRE(History.Push({ "Delete UndoPrefab", { { Guid, Before, std::nullopt } } }));

	REQUIRE(ApplyNextStep(History, World, Level, true));
	ALevelThing* Restored = World.FindThingByGuid<ALevelThing>(Guid);
	REQUIRE_MSG(Restored != nullptr, "undo recreates the prefab instance under its GUID");
	CHECK(Restored->Name == "UndoPrefab" && Restored->Trans.Position.X == 4.0f);
	CHECK(Restored->LevelAsset.Path == "UndoTests/undo_prefab.clvl");
	CHECK_MSG(World.AllThings.Size() == 2 && CountTransientThings(World) == 1, "the prefab's children are instantiated again");

	REQUIRE(ApplyNextStep(History, World, Level, false));
	CHECK(World.AllThings.Size() == 0);

	World.ClearWorld();
}

TEST_CASE(EditorWorld, LevelSettingsUndoRedo)
{
	EngineWorld& World = GetTestWorld();
	HLevel Level;
	Level.World = &World;
	HUndoHistory History;
	Level.Lightmaps.TexelsPerMetre = 8.0f;

	const std::string Before = CaptureLevelSettingsState(Level);
	Level.Lightmaps.TexelsPerMetre = 32.0f;
	Level.InstanceTemplate = new ALevelThing();
	Level.InstanceTemplate->World = &World;
	Level.InstanceTemplate->Name = "UndoRoot";
	REQUIRE(History.Push({ "Edit Level Settings", { { LevelSettingsUndoKey, Before, CaptureLevelSettingsState(Level) } } }));

	REQUIRE(ApplyNextStep(History, World, Level, true));
	CHECK(Level.Lightmaps.TexelsPerMetre == 8.0f);
	CHECK_MSG(Level.InstanceTemplate == nullptr, "undo removes a template the edit created");

	REQUIRE(ApplyNextStep(History, World, Level, false));
	CHECK(Level.Lightmaps.TexelsPerMetre == 32.0f);
	REQUIRE(Level.InstanceTemplate != nullptr);
	CHECK(Level.InstanceTemplate->Name == "UndoRoot" && Level.InstanceTemplate->GetTypeVirtual() == Reflection::FindStruct<ALevelThing>());
}

static ALevelThing* PlaceUndoTestPrefab(EngineWorld& World)
{
	const std::filesystem::path Directory = std::filesystem::path(GCurrentProject->DataPath) / "UndoTests";
	std::filesystem::create_directories(Directory);
	AddTestLight(World, "UndoPrefabLight", 5.0f);
	World.SaveWorldLevel((Directory / "undo_prefab.clvl").string().c_str());
	World.ClearWorld();
	return World.AddLevelInstance(AssetRef<HLevel>("UndoTests/undo_prefab.clvl"));
}

TEST_CASE(EditorWorld, CopiesGetNewGuidsAndReferenceEachOther)
{
	EngineWorld& World = GetTestWorld();
	World.ClearWorld();

	ALight* Light = AddTestLight(World, "CopiedLight", 2.0f);
	ALight* Outside = AddTestLight(World, "OutsideLight", 3.0f);

	AUndoTestThing* Owner = new AUndoTestThing();
	Owner->World = &World;
	Owner->Name = "CopiedOwner";
	Owner->Target.Guid = Light->Guid;
	World.AddThing(Owner);

	AUndoTestThing* OutsideOwner = new AUndoTestThing();
	OutsideOwner->World = &World;
	OutsideOwner->Name = "CopiedOutsideOwner";
	OutsideOwner->Target.Guid = Outside->Guid;
	World.AddThing(OutsideOwner);

	// Copy the light and both owners, as pasting does: GUIDs for the copies first.
	const HGuid LightCopyGuid, OwnerCopyGuid, OutsideOwnerCopyGuid;
	const std::unordered_map<u64, u64> Remap = { { (u64)Light->Guid, (u64)LightCopyGuid }, { (u64)Owner->Guid, (u64)OwnerCopyGuid }, { (u64)OutsideOwner->Guid, (u64)OutsideOwnerCopyGuid } };
	AThing* LightCopy = World.DeserialiseThingCopy(World.SerialiseThing(Light), LightCopyGuid, Remap);
	AThing* OwnerCopy = World.DeserialiseThingCopy(World.SerialiseThing(Owner), OwnerCopyGuid, Remap);
	AThing* OutsideOwnerCopy = World.DeserialiseThingCopy(World.SerialiseThing(OutsideOwner), OutsideOwnerCopyGuid, Remap);
	REQUIRE(LightCopy != nullptr && OwnerCopy != nullptr && OutsideOwnerCopy != nullptr);
	World.AddThing(OwnerCopy);
	World.AddThing(LightCopy);
	World.AddThing(OutsideOwnerCopy);
	World.RefreshThingReferences();

	CHECK(LightCopy->Guid == LightCopyGuid && LightCopy->Name == "CopiedLight" && ((ALight*)LightCopy)->Energy == 2.0f);
	CHECK_MSG(((AUndoTestThing*)OwnerCopy)->Target.Thing == LightCopy, "a reference to a copied thing points at its copy");
	CHECK_MSG(((AUndoTestThing*)OutsideOwnerCopy)->Target.Thing == Outside, "a reference to a thing that was not copied is kept");
	CHECK_MSG(Owner->Target.Thing == Light, "the originals are untouched");
	CHECK(World.AllThings.Size() == 7);

	World.ClearWorld();
}

TEST_CASE(EditorWorld, PrefabInstanceCopyHasItsOwnChildren)
{
	EngineWorld& World = GetTestWorld();
	CloseCurrentLevelDocument();
	World.ClearWorld();

	ALevelThing* Instance = PlaceUndoTestPrefab(World);
	REQUIRE(Instance != nullptr);
	Instance->Name = "CopiedPrefab";
	Instance->Trans.Position = Vector3(2.0f, 0.0f, 0.0f);
	Instance->Trans.Update();
	REQUIRE(World.AllThings.Size() == 2);

	const HGuid CopyGuid;
	AThing* Copy = World.DeserialiseThingCopy(World.SerialiseThing(Instance), CopyGuid, {});
	REQUIRE(Copy != nullptr);
	World.AddThing(Copy, false, true);

	CHECK(Copy->Guid == CopyGuid && Copy->Trans.Position.X == 2.0f);
	CHECK_MSG(World.AllThings.Size() == 4 && CountTransientThings(World) == 2, "the copy instantiates the prefab's children again");
	CHECK(Copy->Children.size() == 1 && Instance->Children.size() == 1 && Copy->Children[0] != Instance->Children[0]);
	CHECK_MSG(Copy->Children[0]->Guid != Instance->Children[0]->Guid, "the copy's children have their own GUIDs");

	World.ClearWorld();
}

///////////////////////////////////////////////////////////////////////////////////////////////////
// Thing folders

TEST_CASE(Editor, ThingFolderNames)
{
	CHECK(GetThingFolder("Lighting/Ceiling/Lamp 3") == "Lighting/Ceiling");
	CHECK(GetThingShortName("Lighting/Ceiling/Lamp 3") == "Lamp 3");
	CHECK(GetThingFolder("Lamp") == "" && GetThingShortName("Lamp") == "Lamp");
	CHECK_MSG(GetThingFolder(" /A// B /Lamp") == "A/B", "empty segments and spaces around segments are ignored");
	CHECK(GetThingShortName("A/ Lamp ") == "Lamp");
	CHECK(NormaliseThingPath("/A//B/") == "A/B");
	CHECK(JoinThingPath("", "Lamp") == "Lamp" && JoinThingPath("A/B", "Lamp") == "A/B/Lamp");
	CHECK(IsThingPathInFolder("A/B", "A") && IsThingPathInFolder("A", "A") && IsThingPathInFolder("A", ""));
	CHECK_MSG(!IsThingPathInFolder("AB", "A"), "a folder is not inside another that only starts the same");
}

TEST_CASE(EditorWorld, ThingFolderEditsUndoRedo)
{
	EngineWorld& World = GetTestWorld();
	World.ClearWorld();
	HLevel Level;
	Level.World = &World;
	HUndoHistory History;

	ALight* Lamp = AddTestLight(World, "Lighting/Ceiling/Lamp", 1.0f);
	ALight* Desk = AddTestLight(World, "Lighting/Desk", 1.0f);
	ALight* Chair = AddTestLight(World, "Chair", 1.0f);
	Level.Folders = { "Lighting/Empty" };
	Level.OpenFolders = { "Lighting", "Lighting/Ceiling" };

	// rename: the folder and everything in it, kept and open folders included
	REQUIRE(History.Push(RenameThingFolder(World, Level, "Lighting", "Lights")));
	CHECK(Lamp->Name == "Lights/Ceiling/Lamp" && Desk->Name == "Lights/Desk" && Chair->Name == "Chair");
	CHECK(std::find(Level.Folders.begin(), Level.Folders.end(), "Lights/Empty") != Level.Folders.end());
	CHECK(std::find(Level.OpenFolders.begin(), Level.OpenFolders.end(), "Lights/Ceiling") != Level.OpenFolders.end());
	CHECK(History.GetUndoName() == "Rename Folder Lighting");

	REQUIRE(ApplyNextStep(History, World, Level, true));
	CHECK_MSG(Lamp->Name == "Lighting/Ceiling/Lamp" && Desk->Name == "Lighting/Desk", "undo renames the things back");
	CHECK_MSG(std::find(Level.Folders.begin(), Level.Folders.end(), "Lighting/Empty") != Level.Folders.end(), "and restores the kept folders");
	REQUIRE(ApplyNextStep(History, World, Level, false));
	CHECK(Lamp->Name == "Lights/Ceiling/Lamp");

	// a typed name with '/' nests: "Lights" renamed "Office/Lights" goes inside Office
	REQUIRE(History.Push(RenameThingFolder(World, Level, "Lights", "Office/Lights")));
	CHECK(Desk->Name == "Office/Lights/Desk");

	// moving things into a folder keeps their short names
	REQUIRE(History.Push(MoveThingsToFolder(World, Level, { Chair, Desk }, "Office")));
	CHECK(Chair->Name == "Office/Chair" && Desk->Name == "Office/Desk");
	CHECK(History.GetUndoName() == "Move 2 Things to Office");
	CHECK_MSG(MoveThingsToFolder(World, Level, { Chair }, "Office").Changes.empty(), "moving into the folder it is in changes nothing");

	// a folder never moves into itself
	CHECK(MoveThingFolder(World, Level, "Office", "Office/Lights").Changes.empty());
	REQUIRE(History.Push(MoveThingFolder(World, Level, "Office/Lights", "")));
	CHECK(Lamp->Name == "Lights/Ceiling/Lamp");

	// deleting a folder moves its contents up and deletes no thing
	const int ThingCount = World.AllThings.Size();
	REQUIRE(History.Push(DeleteThingFolder(World, Level, "Lights")));
	CHECK(Lamp->Name == "Ceiling/Lamp" && World.AllThings.Size() == ThingCount);
	CHECK_MSG(std::find(Level.Folders.begin(), Level.Folders.end(), "Empty") != Level.Folders.end(), "kept folders inside move up too");
	REQUIRE(ApplyNextStep(History, World, Level, true));
	CHECK(Lamp->Name == "Lights/Ceiling/Lamp");

	// new folders: empty and kept, named uniquely
	std::string First, Second;
	REQUIRE(History.Push(CreateThingFolder(World, Level, "Office", First)));
	REQUIRE(History.Push(CreateThingFolder(World, Level, "Office", Second)));
	CHECK(First == "Office/New Folder" && Second == "Office/New Folder (1)");
	REQUIRE(ApplyNextStep(History, World, Level, true));
	CHECK(std::find(Level.Folders.begin(), Level.Folders.end(), Second) == Level.Folders.end());

	std::string Grouped;
	REQUIRE(History.Push(MoveThingsToNewFolder(World, Level, { Chair }, Grouped)));
	CHECK(Grouped == "Office/New Folder (1)" && Chair->Name == "Office/New Folder (1)/Chair");

	World.ClearWorld();
}

TEST_CASE(EditorWorld, ThingFoldersSaveWithLevel)
{
	EngineWorld& World = GetTestWorld();
	World.ClearWorld();
	const std::filesystem::path Directory = std::filesystem::path(GCurrentProject->DataPath) / "UndoTests";
	std::filesystem::create_directories(Directory);
	const std::string Path = (Directory / "folders.clvl").string();

	HLevel Source;
	Source.Folders = { "Lighting/Empty", "Props" };
	Source.OpenFolders = { "Lighting" };
	AddTestLight(World, "Lighting/Lamp", 1.0f);
	World.SaveWorldLevel(Path.c_str(), {}, &Source);
	World.ClearWorld();

	HLevel* Loaded = World.LoadLevelCLVL(Path.c_str());
	REQUIRE(Loaded != nullptr);
	CHECK(Loaded->Folders == Source.Folders);
	CHECK(Loaded->OpenFolders == Source.OpenFolders);
	REQUIRE(Loaded->Things.size() == 1);
	CHECK(Loaded->Things[0]->Name == "Lighting/Lamp");

	for (AThing* Thing : Loaded->Things)
		delete Thing;
	Loaded->Things.clear();
	delete Loaded;
}

///////////////////////////////////////////////////////////////////////////////////////////////////
// Thing hierarchy

static bool IsNearX(AThing* Thing, float X)
{
	return fabsf(Thing->GetWorldTransform().Position.X - X) < 1e-3f;
}

static void SetTestX(AThing* Thing, float X)
{
	Thing->Trans.Position.X = X;
	Thing->MarkTransformDirty();
}

TEST_CASE(EditorWorld, AttachThingsUndoRedo)
{
	EngineWorld& World = GetTestWorld();
	CloseCurrentLevelDocument();
	World.ClearWorld();
	HLevel Level;
	Level.World = &World;
	HUndoHistory History;

	ALight* Desk = AddTestLight(World, "Desk", 1.0f);
	ALight* Lamp = AddTestLight(World, "Lights/Lamp", 1.0f);
	SetTestX(Desk, 2.0f);
	SetTestX(Lamp, 5.0f);

	REQUIRE(History.Push(AttachThings(World, Level, { Lamp }, Desk)));
	CHECK(Lamp->Parent == Desk && Lamp->Name == "Lamp" && IsNearX(Lamp, 5.0f));
	CHECK_MSG(fabsf(Lamp->Trans.Position.X - 3.0f) < 1e-3f, "Trans is relative to the parent");
	CHECK_MSG(!CanAttachThing(Desk, Lamp), "a thing cannot be attached below itself");
	CHECK_MSG(AttachThings(World, Level, { Desk }, Lamp).Changes.empty(), "nothing to attach is no step");

	REQUIRE(ApplyNextStep(History, World, Level, true));
	CHECK(Lamp->Parent == nullptr && Desk->Children.empty() && Lamp->Name == "Lights/Lamp" && IsNearX(Lamp, 5.0f));
	REQUIRE(ApplyNextStep(History, World, Level, false));
	CHECK(Lamp->Parent == Desk && Desk->Children.size() == 1 && IsNearX(Lamp, 5.0f));

	// Moving into a folder detaches: folders are for top-level things.
	REQUIRE(History.Push(MoveThingsToFolder(World, Level, { Lamp }, "Props")));
	CHECK(Lamp->Parent == nullptr && Lamp->Name == "Props/Lamp" && IsNearX(Lamp, 5.0f));
	REQUIRE(ApplyNextStep(History, World, Level, true));
	CHECK(Lamp->Parent == Desk && Lamp->Name == "Lamp" && IsNearX(Lamp, 5.0f));

	REQUIRE(History.Push(AttachThings(World, Level, { Lamp }, nullptr)));
	CHECK(Lamp->Parent == nullptr && IsNearX(Lamp, 5.0f));

	World.ClearWorld();
}

TEST_CASE(EditorWorld, DeleteParentUndoRestoresChildren)
{
	EngineWorld& World = GetTestWorld();
	CloseCurrentLevelDocument();
	World.ClearWorld();
	HLevel Level;
	Level.World = &World;
	HUndoHistory History;

	ALight* Desk = AddTestLight(World, "Desk", 1.0f);
	ALight* Lamp = AddTestLight(World, "Lamp", 2.0f);
	ALight* Bulb = AddTestLight(World, "Bulb", 3.0f);
	SetTestX(Desk, 2.0f);
	SetTestX(Lamp, 5.0f);
	SetTestX(Bulb, 6.0f);
	REQUIRE(World.SetThingParent(Lamp, Desk) && World.SetThingParent(Bulb, Lamp));
	const u64 DeskGuid = Desk->Guid, LampGuid = Lamp->Guid, BulbGuid = Bulb->Guid;

	// As the level editor deletes: the whole subtree goes into the step.
	const std::vector<AThing*> Subtree = GetSavedSubtrees({ Lamp, Desk });
	REQUIRE_MSG(Subtree.size() == 3 && Subtree[0] == Desk, "the subtree, parents first, once each");
	HUndoTransaction Step{ "Delete Desk", {} };
	for (AThing* Thing : Subtree)
		Step.Changes.push_back({ (u64)Thing->Guid, CaptureThingState(World, Thing->Guid), std::nullopt });
	World.DeleteThing(Desk->StableId);
	REQUIRE(World.AllThings.Size() == 0);
	REQUIRE(History.Push(std::move(Step)));

	REQUIRE(ApplyNextStep(History, World, Level, true));
	AThing* NewDesk = World.FindThingByGuid(DeskGuid);
	AThing* NewLamp = World.FindThingByGuid(LampGuid);
	AThing* NewBulb = World.FindThingByGuid(BulbGuid);
	REQUIRE_MSG(NewDesk && NewLamp && NewBulb, "undo brings back the children as well");
	CHECK(NewLamp->Parent == NewDesk && NewBulb->Parent == NewLamp && NewDesk->Parent == nullptr);
	CHECK(IsNearX(NewDesk, 2.0f) && IsNearX(NewLamp, 5.0f) && IsNearX(NewBulb, 6.0f));

	REQUIRE(ApplyNextStep(History, World, Level, false));
	CHECK(World.AllThings.Size() == 0);
	World.ClearWorld();
}

// Undoing a change of prefab recreates the instance; what is attached to it moves to the new one.
TEST_CASE(EditorWorld, PrefabInstanceRecreateKeepsAttachedThings)
{
	EngineWorld& World = GetTestWorld();
	CloseCurrentLevelDocument();
	World.ClearWorld();
	HLevel Level;
	Level.World = &World;
	HUndoHistory History;

	const std::filesystem::path Directory = std::filesystem::path(GCurrentProject->DataPath) / "UndoTests";
	AddTestLight(World, "OtherPrefabLight", 1.0f);
	AddTestLight(World, "OtherPrefabLight2", 1.0f);
	World.SaveWorldLevel((Directory / "undo_prefab_other.clvl").string().c_str());
	World.ClearWorld();

	ALevelThing* Instance = PlaceUndoTestPrefab(World);
	REQUIRE(Instance != nullptr);
	const u64 InstanceGuid = Instance->Guid;
	ALight* Attached = AddTestLight(World, "Attached", 1.0f);
	REQUIRE(World.SetThingParent(Attached, Instance));
	CHECK_MSG(CanAttachThing(Attached, nullptr) && !CanAttachThing(Instance->Children[0], nullptr), "a prefab's own things stay where the prefab has them");

	const std::optional<std::string> Before = CaptureThingState(World, InstanceGuid);
	Instance->LevelAsset = AssetRef<HLevel>("UndoTests/undo_prefab_other.clvl");
	Instance->LevelAsset.Resolve();
	Instance->OnUiPropertyChange();
	REQUIRE(World.AllThings.Size() == 4 && Attached->Parent == Instance);
	REQUIRE(History.Push({ "Edit Prefab", { { InstanceGuid, Before, CaptureThingState(World, InstanceGuid) } } }));

	REQUIRE(ApplyNextStep(History, World, Level, true));
	ALevelThing* Restored = World.FindThingByGuid<ALevelThing>(InstanceGuid);
	REQUIRE(Restored != nullptr);
	CHECK(Restored->LevelAsset.Path == "UndoTests/undo_prefab.clvl");
	CHECK_MSG(World.AllThings.Size() == 3 && CountTransientThings(World) == 1, "one prefab light and the attached thing");
	CHECK_MSG(Attached->Parent == Restored, "the attached thing is kept, under the restored instance");

	World.ClearWorld();
}
