#pragma once

#include "Editor/EditorShell.h"

#include <string>

namespace Columbus
{

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Asset browser

	// Asset type stored in a file: binary assets by their header, the rest by extension. Null when unknown.
	const Reflection::Struct* GetAssetTypeFromPath(const std::string& AbsolutePath);

	void DrawAssetBrowser(EngineWorld& World, HEditorState& EditorState, Camera& camera);
	void RevealAssetInBrowser(HEditorState& Editor, const std::string& RelativePath);

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Log

	// With a console line at the bottom (DebugUI::ConsoleInput)
	void DrawLogWindow(HEditorState& EditorState);
	// Shows the Log panel and gives its console line the keyboard (the ` key)
	void FocusEditorConsole();

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Types

	void DrawTypesWorkspace();

}
