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

	void DrawLogWindow(HEditorState& EditorState);

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Types

	void DrawTypesWorkspace();

}
