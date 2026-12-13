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
		Step.Changes = MergeChanges(std::move(Step.Changes));
		if (Step.Changes.empty())
			return false;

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
		return &Undone.back().Transaction;
	}

	const HUndoTransaction* HUndoHistory::Redo()
	{
		if (Undone.empty())
			return nullptr;

		Done.push_back(std::move(Undone.back()));
		Undone.pop_back();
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
	}

	void HUndoHistory::MarkSaved()
	{
		SavedId = GetCurrentId();
	}

	bool HUndoHistory::HasUnsavedChanges() const
	{
		return GetCurrentId() != SavedId;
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

	static void AddRecreatedThing(EngineWorld& World, const std::string& State)
	{
		AThing* NewThing = World.DeserialiseThing(State);
		if (NewThing == nullptr)
			return;

		// As level loading and prefab placement add them: prefab instances resolve their own references.
		const bool bPrefabInstance = Reflection::Cast<ALevelThing>(NewThing) != nullptr;
		World.AddThing(NewThing, !bPrefabInstance, true);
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
			World.DeleteThing(Thing->StableId);
			AddRecreatedThing(World, *State);
			return;
		}

		Reflection_DeserialiseStructJson((char*)Thing, StateType, Json);
		Thing->bTransformDirty = true;
		Thing->OnUiPropertyChange();
	}

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Level settings

	std::string CaptureLevelSettingsState(const HLevel& Level)
	{
		nlohmann::json Json;
		Reflection_SerialiseStructJson((char*)&Level.Lightmaps, Reflection::FindStruct<HLightmapSettings>(), Json["Lightmaps"]);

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

		World.RefreshThingReferences();
	}

}
