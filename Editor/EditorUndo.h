#pragma once

// Snapshot-based undo. A change stores one object's serialised state before and after an edit, and
// undoing restores the before state through the same reflection code that saves and loads levels.
// A missing state means the object did not exist, so creating and deleting are ordinary changes.
// What is not serialised (bakes, files on disk, runtime-only state) is not part of a step.

#include "Core/Types.h"

#include <functional>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

namespace Columbus
{
	struct AThing;
	struct EngineWorld;
	struct HLevel;

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// History

	struct HUndoChange
	{
		u64 Key = 0; // the object within its document: a thing GUID, or a reserved key
		std::optional<std::string> Before;
		std::optional<std::string> After;
	};

	// One user-visible step: everything a single action or edit gesture changed.
	struct HUndoTransaction
	{
		std::string Name;
		std::vector<HUndoChange> Changes;
	};

	// Undo and redo lists of one document. Applying a step's states is the document's job.
	class HUndoHistory
	{
	public:
		static constexpr size_t MaxSteps = 256;

		// Adds a step and discards the redo list. Changes of the same key are merged, and changes that
		// end where they started are dropped; a step left without changes is not added.
		bool Push(HUndoTransaction Step);

		// While suspended, Push adds nothing: the document's world is not the document (Play In Editor).
		void SetSuspended(bool bSuspend) { bSuspended = bSuspend; }
		bool IsSuspended() const { return bSuspended; }

		// Moves the newest step to the redo list and returns it: apply each change's Before, last first.
		const HUndoTransaction* Undo();
		// Moves the newest undone step back and returns it: apply each change's After, in order.
		const HUndoTransaction* Redo();

		bool CanUndo() const { return !Done.empty(); }
		bool CanRedo() const { return !Undone.empty(); }
		const std::string& GetUndoName() const;
		const std::string& GetRedoName() const;
		size_t GetUndoCount() const { return Done.size(); }
		size_t GetRedoCount() const { return Undone.size(); }

		// The objects any step so far changed, undone or not, and those of them since the last MarkSaved: what
		// saving has to look at when a document is in many files. Touch adds one that changes without a step
		// (it can't be undone).
		void Touch(u64 Key);
		const std::unordered_set<u64>& GetTouched() const { return Touched; }
		const std::unordered_set<u64>& GetUnsavedTouched() const { return UnsavedTouched; }

		// Forgets every step, for a different document. The empty history counts as saved.
		void Clear();
		void MarkSaved();
		bool HasUnsavedChanges() const;

	private:
		struct HStep
		{
			HUndoTransaction Transaction;
			u64 Id = 0;
		};

		u64 GetCurrentId() const { return Done.empty() ? 0 : Done.back().Id; }

		std::vector<HStep> Done;
		std::vector<HStep> Undone;
		u64 NextId = 1;
		u64 SavedId = 0; // newest done step when the document was saved
		bool bSuspended = false;

		std::unordered_set<u64> Touched;
		std::unordered_set<u64> UnsavedTouched;
		bool bUnsavedTouch = false; // by Touch
	};

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Interactive edits

	// Makes one step of one interactive edit, such as a gizmo drag or typing into a field, however many
	// frames it changes its objects for. Each frame: Begin before the editing UI, MarkChanged when that
	// UI reports a change, End after it. Begin can also come only once the edit starts, as long as that
	// is before anything is changed (the gizmo, whose drag changes nothing until its result is applied).
	class HUndoGesture
	{
	public:
		using CaptureFn = std::function<std::optional<std::string>(u64 Key)>;

		// Before the editing UI. While no edit is pending, takes the states the next edit undoes to.
		// No keys (nothing to edit) stops watching, unless an edit is pending.
		void Begin(const std::vector<u64>& Keys, const CaptureFn& Capture);
		void Begin(std::optional<u64> Key, const CaptureFn& Capture);
		// The first name given to a pending edit names its step.
		void MarkChanged(const std::string& StepName);
		// After the editing UI: once the interaction has ended, outputs the pending edit's step.
		bool End(bool bInteracting, const CaptureFn& Capture, HUndoTransaction& OutStep);
		// Outputs the pending edit's step now, as before an unrelated step or an undo.
		bool Flush(const CaptureFn& Capture, HUndoTransaction& OutStep);
		// Drops any pending edit, after the object was changed by something else (an undo).
		void Reset();

		bool IsPending() const { return bPending; }

	private:
		std::vector<u64> Keys;
		std::vector<std::optional<std::string>> Befores; // per key
		std::string Name;
		bool bPending = false;
	};

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Level documents

	// Key of the level's own settings (lightmap settings, prefab instance template and kept folders). Thing GUIDs are never 0.
	inline constexpr u64 LevelSettingsUndoKey = 0;

	// A thing's state is what saving the level writes for it (EngineWorld::SerialiseThing); none when
	// there is no thing with the GUID.
	std::optional<std::string> CaptureThingState(EngineWorld& World, u64 Guid);

	// Makes the thing with the GUID match a captured state: deletes it for none, recreates it when it is
	// missing or its type changes, otherwise loads the fields into it and notifies it as the Properties
	// panel does. Call EngineWorld::RefreshThingReferences once the step is applied.
	void RestoreThingState(EngineWorld& World, u64 Guid, const std::optional<std::string>& State);

	std::string CaptureLevelSettingsState(const HLevel& Level);
	void RestoreLevelSettingsState(EngineWorld& World, HLevel& Level, const std::string& State);

	// Applies one step of a level document's history: Before states to undo, After states to redo.
	void ApplyLevelUndoStep(EngineWorld& World, HLevel& Level, const HUndoTransaction& Step, bool bUndo);

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Level documents: thing folders

	// Folders are part of thing names (GetThingFolder); HLevel::Folders keeps the ones made in the
	// editor so that they last while empty. Each edit below renames the level's saved top-level
	// things (prefab children keep their prefab's names), edits the kept folders, opens what it moved
	// into, and returns its step for the document's history (a step without changes is dropped).
	// A folder's parent and label are GetThingFolder and GetThingShortName of its path.

	// The saved top-level things in the folder or below it.
	std::vector<AThing*> GetThingsInFolder(EngineWorld& World, const std::string& Folder);
	// Open state in the Things panel. Reveal opens the folder and those it is in.
	void SetThingFolderOpen(HLevel& Level, const std::string& Path, bool bOpen);
	void RevealThingFolder(HLevel& Level, const std::string& Path);

	// An empty kept folder in Parent, "New Folder" or "New Folder (N)"; OutPath receives its path.
	HUndoTransaction CreateThingFolder(EngineWorld& World, HLevel& Level, const std::string& Parent, std::string& OutPath);
	// A typed name may hold '/', as thing names do: "A/B" makes B inside A, in the folder's parent.
	// Merges with a folder of the new path when there is one.
	HUndoTransaction RenameThingFolder(EngineWorld& World, HLevel& Level, const std::string& Path, const std::string& NewName);
	// Into Target ("" for the top level), keeping its name; never into itself.
	HUndoTransaction MoveThingFolder(EngineWorld& World, HLevel& Level, const std::string& Path, const std::string& Target);
	// The folder's contents move up into its parent folder; no thing is deleted.
	HUndoTransaction DeleteThingFolder(EngineWorld& World, HLevel& Level, const std::string& Path);
	HUndoTransaction MoveThingsToFolder(EngineWorld& World, HLevel& Level, const std::vector<AThing*>& Things, const std::string& Folder);
	// A new folder in the last thing's folder, holding the things; OutPath receives its path.
	HUndoTransaction MoveThingsToNewFolder(EngineWorld& World, HLevel& Level, const std::vector<AThing*>& Things, std::string& OutPath);
	// Moving into a folder detaches attached things (folders are for top-level things), keeping where they are.

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Level documents: thing hierarchy

	// A thing's saved state holds its parent link, so attaching is an edit of the attached things only;
	// their children come along unchanged. The editor keeps prefabs as they are: their children
	// (transient things) are never attached, detached or attached to. A whole prefab instance can be
	// attached, and things can be attached to it.

	// Things, without those below another of them, in order.
	std::vector<AThing*> GetHierarchyRoots(const std::vector<AThing*>& Things);
	// Things and all the saved things below them, each parent before its children: what deleting or
	// copying them takes along.
	std::vector<AThing*> GetSavedSubtrees(const std::vector<AThing*>& Things);
	// Whether the editor lets Thing be attached to NewParent (or detached, for null).
	bool CanAttachThing(const AThing* Thing, const AThing* NewParent);
	// Attaches the things that can be (CanAttachThing) to NewParent, or detaches them to the top level for
	// null (MoveThingsToFolder detaches into a folder), keeping where they are. Attached things lose their folder.
	HUndoTransaction AttachThings(EngineWorld& World, HLevel& Level, const std::vector<AThing*>& Things, AThing* NewParent);

}
