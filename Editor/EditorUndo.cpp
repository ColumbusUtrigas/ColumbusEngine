#include "Editor/EditorUndo.h"

#include "Core/Serialisation.h"
#include "Graphics/World.h"

#include <algorithm>

namespace Columbus
{

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// History

	static const std::string GEmptyStepName;

	// Several changes of one key in a step collapse into the first Before and the last After.
	static std::vector<HUndoChange> MergeChanges(std::vector<HUndoChange>&& Changes)
	{
		std::vector<HUndoChange> Merged;
		Merged.reserve(Changes.size());

		for (HUndoChange& Change : Changes)
		{
			auto Existing = std::find_if(Merged.begin(), Merged.end(), [&](const HUndoChange& Other) { return Other.Key == Change.Key; });
			if (Existing != Merged.end())
				Existing->After = std::move(Change.After);
			else
				Merged.push_back(std::move(Change));
		}

		Merged.erase(std::remove_if(Merged.begin(), Merged.end(), [](const HUndoChange& Change) { return Change.Before == Change.After; }), Merged.end());
		return Merged;
	}

	bool HUndoHistory::Push(HUndoTransaction Step)
	{
		if (bSuspended)
			return false;

		Step.Changes = MergeChanges(std::move(Step.Changes));
		if (Step.Changes.empty())
			return false;

		for (const HUndoChange& Change : Step.Changes)
		{
			Touched.insert(Change.Key);
			UnsavedTouched.insert(Change.Key);
		}
		Undone.clear();
		Done.push_back({ std::move(Step), NextId++ });

		if (Done.size() > MaxSteps)
			Done.erase(Done.begin(), Done.begin() + (Done.size() - MaxSteps));

		return true;
	}

	const HUndoTransaction* HUndoHistory::Undo()
	{
		if (Done.empty())
			return nullptr;

		Undone.push_back(std::move(Done.back()));
		Done.pop_back();
		for (const HUndoChange& Change : Undone.back().Transaction.Changes)
			UnsavedTouched.insert(Change.Key);
		return &Undone.back().Transaction;
	}

	const HUndoTransaction* HUndoHistory::Redo()
	{
		if (Undone.empty())
			return nullptr;

		Done.push_back(std::move(Undone.back()));
		Undone.pop_back();
		for (const HUndoChange& Change : Done.back().Transaction.Changes)
			UnsavedTouched.insert(Change.Key);
		return &Done.back().Transaction;
	}

	const std::string& HUndoHistory::GetUndoName() const
	{
		return Done.empty() ? GEmptyStepName : Done.back().Transaction.Name;
	}

	const std::string& HUndoHistory::GetRedoName() const
	{
		return Undone.empty() ? GEmptyStepName : Undone.back().Transaction.Name;
	}

	void HUndoHistory::Clear()
	{
		Done.clear();
		Undone.clear();
		SavedId = 0;
		Touched.clear();
		UnsavedTouched.clear();
		bUnsavedTouch = false;
	}

	void HUndoHistory::Touch(u64 Key)
	{
		Touched.insert(Key);
		UnsavedTouched.insert(Key);
		bUnsavedTouch = true;
	}

	void HUndoHistory::MarkSaved()
	{
		SavedId = GetCurrentId();
		UnsavedTouched.clear();
		bUnsavedTouch = false;
	}

	bool HUndoHistory::HasUnsavedChanges() const
	{
		return GetCurrentId() != SavedId || bUnsavedTouch;
	}

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Interactive edits

	void HUndoGesture::Begin(const std::vector<u64>& NewKeys, const CaptureFn& Capture)
	{
		if (bPending)
			return;

		Keys = NewKeys;
		Befores.clear();
		for (u64 Key : Keys)
			Befores.push_back(Capture(Key));
	}

	void HUndoGesture::Begin(std::optional<u64> NewKey, const CaptureFn& Capture)
	{
		Begin(NewKey ? std::vector<u64>{ *NewKey } : std::vector<u64>{}, Capture);
	}

	void HUndoGesture::MarkChanged(const std::string& StepName)
	{
		if (Keys.empty())
			return;

		if (!bPending)
			Name = StepName;
		bPending = true;
	}

	bool HUndoGesture::End(bool bInteracting, const CaptureFn& Capture, HUndoTransaction& OutStep)
	{
		if (!bPending || bInteracting)
			return false;

		return Flush(Capture, OutStep);
	}

	bool HUndoGesture::Flush(const CaptureFn& Capture, HUndoTransaction& OutStep)
	{
		if (!bPending || Keys.empty())
			return false;

		bPending = false;
		HUndoTransaction Step{ Name, {} };
		for (size_t i = 0; i < Keys.size(); i++)
		{
			std::optional<std::string> After = Capture(Keys[i]);
			if (Befores[i] != After)
				Step.Changes.push_back(HUndoChange{ Keys[i], Befores[i], After });
			Befores[i] = std::move(After); // what a following edit undoes to
		}

		if (Step.Changes.empty())
			return false;

		OutStep = std::move(Step);
		return true;
	}

	void HUndoGesture::Reset()
	{
		Keys.clear();
		Befores.clear();
		Name.clear();
		bPending = false;
	}

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Things

	std::optional<std::string> CaptureThingState(EngineWorld& World, u64 Guid)
	{
		AThing* Thing = World.FindThingByGuid(Guid);
		if (Thing == nullptr)
			return std::nullopt;

		return World.SerialiseThing(Thing);
	}

	// The saved type can be a base of the live one: typed prefab instances save as ALevelThing.
	static const Reflection::Struct* FindInPlaceStateType(AThing* Thing, const nlohmann::json& Json)
	{
		const Reflection::Struct* StateType = Reflection::FindStructByGuid(Json["0_type_guid"].get<std::string>().c_str());
		if (StateType == nullptr || !Reflection::HasParentType(Thing->GetTypeVirtual(), StateType))
			return nullptr;

		// A prefab instance of a different prefab may need a different template type: recreate it.
		if (ALevelThing* LevelThing = Reflection::Cast<ALevelThing>(Thing))
		{
			const bool bSamePrefab = Json.contains("LevelAsset") && Json["LevelAsset"].is_string()
				&& Json["LevelAsset"].get<std::string>().ends_with("===" + LevelThing->LevelAsset.Path);
			if (!bSamePrefab)
				return nullptr;
		}

		return StateType;
	}

	// Attaches the thing to the parent its state names, keeping Trans (the state's, relative to that
	// parent). A parent that does not exist yet is left for ApplyLevelUndoStep, which attaches again
	// once all of a step is applied: the things of a step come back in any order.
	static void AttachToStateParent(EngineWorld& World, AThing* Thing, const std::string& State, bool bParentMustExist)
	{
		const u64 ParentGuid = EngineWorld::GetSerialisedThingParent(State);
		AThing* Parent = ParentGuid != 0 ? World.FindThingByGuid(ParentGuid) : nullptr;
		if (ParentGuid != 0 && Parent == nullptr && !bParentMustExist)
			return;
		if (Thing->Parent != Parent)
			World.SetThingParent(Thing, Parent, false);
	}

	static AThing* AddRecreatedThing(EngineWorld& World, const std::string& State)
	{
		AThing* NewThing = World.DeserialiseThing(State);
		if (NewThing == nullptr)
			return nullptr;

		// As level loading and prefab placement add them: prefab instances resolve their own references.
		const bool bPrefabInstance = Reflection::Cast<ALevelThing>(NewThing) != nullptr;
		World.AddThing(NewThing, !bPrefabInstance, true);
		AttachToStateParent(World, NewThing, State, false);
		return NewThing;
	}

	void RestoreThingState(EngineWorld& World, u64 Guid, const std::optional<std::string>& State)
	{
		AThing* Thing = World.FindThingByGuid(Guid);

		if (!State)
		{
			if (Thing != nullptr)
				World.DeleteThing(Thing->StableId);
			return;
		}

		if (Thing == nullptr)
		{
			AddRecreatedThing(World, *State);
			return;
		}

		nlohmann::json Json = nlohmann::json::parse(*State, nullptr, false);
		if (Json.is_discarded() || !Json.contains("0_type_guid") || !Json["0_type_guid"].is_string())
		{
			Log::Error("Undo state of thing %llu is not valid JSON", Guid);
			return;
		}

		const Reflection::Struct* StateType = FindInPlaceStateType(Thing, Json);
		if (StateType == nullptr)
		{
			// The things attached to it are not part of its state: they move to the new one.
			std::vector<AThing*> Attached;
			for (AThing* Child : Thing->Children)
			{
				if (Child->IsEditable())
					Attached.push_back(Child);
			}
			for (AThing* Child : Attached)
				World.SetThingParent(Child, nullptr, false);

			World.DeleteThing(Thing->StableId);
			AThing* NewThing = AddRecreatedThing(World, *State);
			for (AThing* Child : Attached)
				World.SetThingParent(Child, NewThing, false);
			return;
		}

		Reflection_DeserialiseStructJson((char*)Thing, StateType, Json);
		Thing->MarkTransformDirty();
		Thing->bRenderStateDirty = true;
		AttachToStateParent(World, Thing, *State, false);
		Thing->OnUiPropertyChange();
	}

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Level settings

	std::string CaptureLevelSettingsState(const HLevel& Level)
	{
		nlohmann::json Json;
		Reflection_SerialiseStructJson((char*)&Level.Lightmaps, Reflection::FindStruct<HLightmapSettings>(), Json["Lightmaps"]);
		WriteWorldTileLayers(Level.TileLayers, Json);
		Json["Folders"] = Level.Folders; // not OpenFolders: opening a folder is not an edit

		if (Level.InstanceTemplate != nullptr)
			Reflection_SerialiseStructJson((char*)Level.InstanceTemplate, Level.InstanceTemplate->GetTypeVirtual(), Json["InstanceTemplate"]);
		else
			Json["InstanceTemplate"] = nullptr;

		return Json.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
	}

	// Keeps the template object when its type is unchanged, as editing it in the Level window does.
	static void RestoreInstanceTemplate(EngineWorld& World, HLevel& Level, nlohmann::json& Json)
	{
		if (Json.is_null())
		{
			delete Level.InstanceTemplate;
			Level.InstanceTemplate = nullptr;
			return;
		}

		const Reflection::Struct* Type = Json.contains("0_type_guid") && Json["0_type_guid"].is_string()
			? Reflection::FindStructByGuid(Json["0_type_guid"].get<std::string>().c_str())
			: nullptr;
		if (Type == nullptr || Type->Constructor == nullptr || !Reflection::HasParentType(Type, Reflection::FindStruct<ALevelThing>()))
		{
			Log::Error("Undo state of the level's instance template has an unknown type");
			return;
		}

		if (Level.InstanceTemplate == nullptr || Level.InstanceTemplate->GetTypeVirtual() != Type)
		{
			delete Level.InstanceTemplate;
			Level.InstanceTemplate = (ALevelThing*)Type->Constructor();
		}

		Reflection_DeserialiseStructJson((char*)Level.InstanceTemplate, Type, Json);
		Level.InstanceTemplate->World = &World;
		World.Assets.ResolveStructAssetReferences(Type, Level.InstanceTemplate);
		World.ResolveThingThingReferences(Level.InstanceTemplate);
	}

	void RestoreLevelSettingsState(EngineWorld& World, HLevel& Level, const std::string& State)
	{
		nlohmann::json Json = nlohmann::json::parse(State, nullptr, false);
		if (Json.is_discarded() || !Json.contains("Lightmaps") || !Json.contains("InstanceTemplate"))
		{
			Log::Error("Undo state of the level settings is not valid JSON");
			return;
		}

		Reflection_DeserialiseStructJson((char*)&Level.Lightmaps, Reflection::FindStruct<HLightmapSettings>(), Json["Lightmaps"]);
		RestoreInstanceTemplate(World, Level, Json["InstanceTemplate"]);
		if (Json.contains("Folders") && Json["Folders"].is_array())
			Level.Folders = Json["Folders"].get<std::vector<std::string>>();
		Level.TileLayers = ReadWorldTileLayers(Json);
	}

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Steps

	void ApplyLevelUndoStep(EngineWorld& World, HLevel& Level, const HUndoTransaction& Step, bool bUndo)
	{
		auto Apply = [&](const HUndoChange& Change)
		{
			const std::optional<std::string>& State = bUndo ? Change.Before : Change.After;
			if (Change.Key == LevelSettingsUndoKey)
			{
				if (State)
					RestoreLevelSettingsState(World, Level, *State);
				return;
			}

			RestoreThingState(World, Change.Key, State);
		};

		if (bUndo)
		{
			for (auto It = Step.Changes.rbegin(); It != Step.Changes.rend(); ++It)
				Apply(*It);
		}
		else
		{
			for (const HUndoChange& Change : Step.Changes)
				Apply(Change);
		}

		// Parents that came back after their children; one that is still missing leaves the thing at the top level.
		for (const HUndoChange& Change : Step.Changes)
		{
			const std::optional<std::string>& State = bUndo ? Change.Before : Change.After;
			AThing* Thing = Change.Key != LevelSettingsUndoKey && State ? World.FindThingByGuid(Change.Key) : nullptr;
			if (Thing != nullptr)
				AttachToStateParent(World, Thing, *State, true);
		}

		World.RefreshThingReferences();
	}

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Level documents: thing folders

	// Path with the folder Old (Path is in it) replaced by New: "A/B/C" from "A/B" to "D" is "D/C".
	static std::string ReplaceFolderPrefix(const std::string& Path, const std::string& Old, const std::string& New)
	{
		const std::string Rest = Path.substr(Old.size()); // "" or "/..."
		if (New.empty())
			return Rest.empty() ? std::string() : Rest.substr(1);
		return New + Rest;
	}

	static std::vector<AThing*> GetFolderableThings(EngineWorld& World)
	{
		std::vector<AThing*> Things;
		for (AThing* Thing : World.AllThings)
		{
			if (Thing->Parent == nullptr && Thing->IsEditable())
				Things.push_back(Thing);
		}
		return Things;
	}

	std::vector<AThing*> GetThingsInFolder(EngineWorld& World, const std::string& Folder)
	{
		std::vector<AThing*> Things;
		for (AThing* Thing : GetFolderableThings(World))
		{
			if (IsThingPathInFolder(GetThingFolder(Thing->Name), Folder))
				Things.push_back(Thing);
		}
		return Things;
	}

	static bool ThingFolderExists(EngineWorld& World, const HLevel& Level, const std::string& Path)
	{
		for (const std::string& Kept : Level.Folders)
		{
			if (IsThingPathInFolder(NormaliseThingPath(Kept), Path))
				return true;
		}
		return !GetThingsInFolder(World, Path).empty();
	}

	static std::string MakeUniqueThingFolderPath(EngineWorld& World, const HLevel& Level, const std::string& Parent, const std::string& Label)
	{
		std::string Path = JoinThingPath(Parent, Label);
		for (int Index = 1; ThingFolderExists(World, Level, Path); Index++)
			Path = JoinThingPath(Parent, Label + " (" + std::to_string(Index) + ")");
		return Path;
	}

	void SetThingFolderOpen(HLevel& Level, const std::string& Path, bool bOpen)
	{
		const auto It = std::find(Level.OpenFolders.begin(), Level.OpenFolders.end(), Path);
		if (bOpen && It == Level.OpenFolders.end())
			Level.OpenFolders.push_back(Path);
		else if (!bOpen && It != Level.OpenFolders.end())
			Level.OpenFolders.erase(It);
	}

	void RevealThingFolder(HLevel& Level, const std::string& Path)
	{
		for (std::string Folder = Path; !Folder.empty(); Folder = GetThingFolder(Folder))
			SetThingFolderOpen(Level, Folder, true);
	}

	// A step of Edit, which renames some of Things and may change the kept folders.
	template <typename TEdit>
	static HUndoTransaction MakeFolderStep(EngineWorld& World, HLevel& Level, std::string Name, const std::vector<AThing*>& Things, TEdit&& Edit)
	{
		HUndoTransaction Step{ std::move(Name), {} };
		Step.Changes.push_back({ LevelSettingsUndoKey, CaptureLevelSettingsState(Level), std::nullopt });
		for (AThing* Thing : Things)
			Step.Changes.push_back({ (u64)Thing->Guid, CaptureThingState(World, Thing->Guid), std::nullopt });

		Edit();

		for (HUndoChange& Change : Step.Changes)
			Change.After = Change.Key == LevelSettingsUndoKey ? CaptureLevelSettingsState(Level) : CaptureThingState(World, Change.Key);
		return Step;
	}

	// Moves folder Old, with what is in it, to New; New may be a folder already (they merge).
	static HUndoTransaction MoveFolderPath(EngineWorld& World, HLevel& Level, const std::string& Old, const std::string& New, std::string StepName)
	{
		if (Old.empty() || New.empty() || Old == New || IsThingPathInFolder(New, Old))
			return {};

		const std::vector<AThing*> Things = GetThingsInFolder(World, Old);
		return MakeFolderStep(World, Level, std::move(StepName), Things, [&]()
		{
			for (AThing* Thing : Things)
				Thing->Name = JoinThingPath(ReplaceFolderPrefix(GetThingFolder(Thing->Name), Old, New), Thing->GetShortName());

			for (std::vector<std::string>* List : { &Level.Folders, &Level.OpenFolders })
			{
				std::vector<std::string> Moved;
				for (const std::string& Entry : *List)
				{
					std::string Path = NormaliseThingPath(Entry);
					if (IsThingPathInFolder(Path, Old))
						Path = ReplaceFolderPrefix(Path, Old, New);
					if (!Path.empty() && std::find(Moved.begin(), Moved.end(), Path) == Moved.end())
						Moved.push_back(Path);
				}
				*List = std::move(Moved);
			}
			if (std::find(Level.Folders.begin(), Level.Folders.end(), New) == Level.Folders.end())
				Level.Folders.push_back(New);
			RevealThingFolder(Level, GetThingFolder(New));
		});
	}

	HUndoTransaction CreateThingFolder(EngineWorld& World, HLevel& Level, const std::string& Parent, std::string& OutPath)
	{
		OutPath = MakeUniqueThingFolderPath(World, Level, Parent, "New Folder");
		return MakeFolderStep(World, Level, "New Folder", {}, [&]()
		{
			Level.Folders.push_back(OutPath);
			RevealThingFolder(Level, Parent);
		});
	}

	HUndoTransaction RenameThingFolder(EngineWorld& World, HLevel& Level, const std::string& Path, const std::string& NewName)
	{
		const std::string Name = NormaliseThingPath(NewName);
		if (Name.empty())
			return {};
		return MoveFolderPath(World, Level, Path, JoinThingPath(GetThingFolder(Path), Name), "Rename Folder " + GetThingShortName(Path));
	}

	HUndoTransaction MoveThingFolder(EngineWorld& World, HLevel& Level, const std::string& Path, const std::string& Target)
	{
		return MoveFolderPath(World, Level, Path, JoinThingPath(Target, GetThingShortName(Path)), "Move Folder " + GetThingShortName(Path));
	}

	HUndoTransaction DeleteThingFolder(EngineWorld& World, HLevel& Level, const std::string& Path)
	{
		if (Path.empty())
			return {};

		const std::vector<AThing*> Things = GetThingsInFolder(World, Path);
		const std::string Parent = GetThingFolder(Path);
		return MakeFolderStep(World, Level, "Delete Folder " + GetThingShortName(Path), Things, [&]()
		{
			for (AThing* Thing : Things)
				Thing->Name = JoinThingPath(ReplaceFolderPrefix(GetThingFolder(Thing->Name), Path, Parent), Thing->GetShortName());

			for (std::vector<std::string>* List : { &Level.Folders, &Level.OpenFolders })
			{
				std::vector<std::string> Kept;
				for (const std::string& Entry : *List)
				{
					const std::string Normalised = NormaliseThingPath(Entry);
					if (Normalised == Path)
						continue;
					const std::string Moved = IsThingPathInFolder(Normalised, Path) ? ReplaceFolderPrefix(Normalised, Path, Parent) : Normalised;
					if (!Moved.empty() && std::find(Kept.begin(), Kept.end(), Moved) == Kept.end())
						Kept.push_back(Moved);
				}
				*List = std::move(Kept);
			}
		});
	}

	HUndoTransaction MoveThingsToFolder(EngineWorld& World, HLevel& Level, const std::vector<AThing*>& Things, const std::string& Folder)
	{
		std::vector<AThing*> Moved;
		for (AThing* Thing : GetHierarchyRoots(Things))
		{
			if (Thing->IsEditable() && (Thing->Parent != nullptr || GetThingFolder(Thing->Name) != Folder))
				Moved.push_back(Thing);
		}
		if (Moved.empty())
			return {};

		const std::string Where = Folder.empty() ? std::string("Top Level") : GetThingShortName(Folder);
		std::string StepName = Moved.size() == 1 ? "Move " + Moved[0]->GetShortName() + " to " + Where : "Move " + std::to_string(Moved.size()) + " Things to " + Where;
		return MakeFolderStep(World, Level, std::move(StepName), Moved, [&]()
		{
			for (AThing* Thing : Moved)
			{
				World.SetThingParent(Thing, nullptr);
				Thing->Name = JoinThingPath(Folder, Thing->GetShortName());
			}
			RevealThingFolder(Level, Folder);
		});
	}

	HUndoTransaction MoveThingsToNewFolder(EngineWorld& World, HLevel& Level, const std::vector<AThing*>& Things, std::string& OutPath)
	{
		std::vector<AThing*> Moved;
		for (AThing* Thing : GetHierarchyRoots(Things))
		{
			if (Thing->IsEditable())
				Moved.push_back(Thing);
		}
		if (Moved.empty())
			return {};

		// Beside the last thing; a child's top-level thing is where it is in the folders.
		const AThing* Beside = Moved.back();
		while (Beside->Parent != nullptr)
			Beside = Beside->Parent;
		OutPath = MakeUniqueThingFolderPath(World, Level, GetThingFolder(Beside->Name), "New Folder");
		return MakeFolderStep(World, Level, "Move to New Folder", Moved, [&]()
		{
			Level.Folders.push_back(OutPath);
			for (AThing* Thing : Moved)
			{
				World.SetThingParent(Thing, nullptr);
				Thing->Name = JoinThingPath(OutPath, Thing->GetShortName());
			}
			RevealThingFolder(Level, OutPath);
		});
	}

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Level documents: thing hierarchy

	std::vector<AThing*> GetHierarchyRoots(const std::vector<AThing*>& Things)
	{
		std::vector<AThing*> Roots;
		for (AThing* Thing : Things)
		{
			const bool bBelowAnother = std::any_of(Things.begin(), Things.end(), [Thing](const AThing* Other) { return Thing->IsChildOf(Other); });
			if (!bBelowAnother && std::find(Roots.begin(), Roots.end(), Thing) == Roots.end())
				Roots.push_back(Thing);
		}
		return Roots;
	}

	std::vector<AThing*> GetSavedSubtrees(const std::vector<AThing*>& Things)
	{
		std::vector<AThing*> Result;
		auto Add = [&Result](auto&& Self, AThing* Thing) -> void
		{
			if (Thing->bTransientThing)
				return; // a prefab's things come with their instance; nothing saved is attached below them
			Result.push_back(Thing);
			for (AThing* Child : Thing->Children)
				Self(Self, Child);
		};
		for (AThing* Root : GetHierarchyRoots(Things))
			Add(Add, Root);
		return Result;
	}

	bool CanAttachThing(const AThing* Thing, const AThing* NewParent)
	{
		if (!Thing->IsEditable() || Thing->Parent == NewParent)
			return false;
		if (NewParent == nullptr)
			return true;
		return NewParent->IsEditable() && NewParent != Thing && !NewParent->IsChildOf(Thing) && NewParent->World == Thing->World;
	}

	HUndoTransaction AttachThings(EngineWorld& World, HLevel& Level, const std::vector<AThing*>& Things, AThing* NewParent)
	{
		std::vector<AThing*> Moved;
		for (AThing* Thing : GetHierarchyRoots(Things))
		{
			if (CanAttachThing(Thing, NewParent))
				Moved.push_back(Thing);
		}
		if (Moved.empty())
			return {};

		const std::string Where = NewParent != nullptr ? NewParent->GetShortName() : std::string("Top Level");
		std::string StepName = Moved.size() == 1 ? "Attach " + Moved[0]->GetShortName() + " to " + Where : "Attach " + std::to_string(Moved.size()) + " Things to " + Where;
		if (NewParent == nullptr)
			StepName = Moved.size() == 1 ? "Detach " + Moved[0]->GetShortName() : "Detach " + std::to_string(Moved.size()) + " Things";
		return MakeFolderStep(World, Level, std::move(StepName), Moved, [&]()
		{
			for (AThing* Thing : Moved)
			{
				World.SetThingParent(Thing, NewParent);
				if (NewParent != nullptr)
					Thing->Name = Thing->GetShortName(); // folders are for top-level things
			}
		});
	}

}
