#pragma once

#include "Editor/EditorShell.h"

#include <functional>
#include <string>
#include <vector>

namespace Columbus
{

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Level editor

	// Registers the Level workspace and the built-in debug drawers. The workspace owns the
	// viewport camera, the selection and the world view; the shell renders nothing itself.
	void RegisterLevelEditor();
	int  GetLevelWorkspace();

	void SpawnLevelInstanceInFrontOfCamera(EngineWorld& World, Camera& Cam, const std::string& AbsolutePath);

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Debug drawers

	using EditorDebugDrawFn = std::function<void(DebugRender&, AThing*)>;

	// Draws every thing of Type (or derived) while debug drawing is on and Category is enabled.
	// Categories are the names the render CLI accepts as --overlay.
	void RegisterEditorDebugDrawer(const char* Category, const Reflection::Struct* Type, EditorDebugDrawFn Draw);

	template <typename T, typename Fn>
	void RegisterEditorDebugDrawer(const char* Category, Fn Draw)
	{
		RegisterEditorDebugDrawer(Category, Reflection::FindStruct<T>(), [Draw](DebugRender& Debug, AThing* Thing)
		{
			Draw(Debug, static_cast<T*>(Thing));
		});
	}

	// Distinct categories in registration order.
	std::vector<std::string> GetEditorDebugDrawerCategories();

	// Debug geometry for the render CLI, without editor UI state. Categories may include "wireframe".
	// Returns false when SelectedGuid is not a thing in the world.
	bool DrawWorldDebugForCLI(EngineWorld& World, const std::vector<std::string>& Categories, u64 SelectedGuid);

}
