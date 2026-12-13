#pragma once

#include <imgui/imgui.h>
#include <Graphics/Core/GraphicsCore.h>
#include <Core/String.h>
#include <Core/Reflection.h>
#include <functional>

namespace Columbus::Editor
{

	struct _CommonUISettings
	{
		float TooltipDelay = 0.4f;
		ImVec2 TreeNodeSize = { -30, 20 };
	};
	extern _CommonUISettings CommonUISettings;
	extern std::function<void(const std::string& Path, const Reflection::Struct* Type)> OnOpenAssetRequested;
	extern std::function<void(const std::string& Path)> OnRevealAssetRequested;

	void FlagButton(const char* name, bool& enabled, const char* tooltip = NULL);
	bool ToolButton(const char* label, int* v, int v_button, const ImVec2& size = {0,0}, const char* tooltip = NULL);
	void ToggleButton(const char* label, bool* v, const char* tooltip = NULL);
	void ShowTooltipDelayed(float delay, const char* fmt, ...);

	const char* GetFileIcon(const std::string& ext);

	// at some point return true from lambda to exit window
	void ShowModalWindow(const char* Name, std::function<bool()> DrawCallback);
	void TickAllModalWindows(); // should be called only once in the end of the UI frame

	struct MessageBoxCallbacks
	{
		std::function<void()> OnYes;
		std::function<void()> OnNo;
		std::function<void()> OnCancel;
	};

	void ShowMessageBox(const char* Name, const char* Text, MessageBoxCallbacks Callbacks);

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Editing of reflected objects

	// Draws one field. Right-clicking it copies its value, or pastes a copied value of the same type.
	bool Reflection_EditObjectField(char* Object, const Reflection::Field& Field, int Depth = 0);
	// EditableFieldsFrom: when set, only fields that also exist in this (base) struct are editable;
	// the rest are shown read-only. Used for prefab instances, whose own fields come from the template.
	bool Reflection_EditStructContents(char* Object, const Reflection::Struct* Struct, int Depth = 0, const Reflection::Struct* EditableFieldsFrom = nullptr);
	bool Reflection_EditStruct(char* Object, const Reflection::Struct* Struct, const Reflection::Struct* EditableFieldsFrom = nullptr);
	template <typename T>
	static bool Reflection_EditStruct(T& Object)
	{
		return Reflection_EditStruct((char*)&Object, Reflection::FindStructTypeForObject<T>(Object));
	}
	template <typename T>
	static bool Reflection_EditStructContents(T& Object)
	{
		return Reflection_EditStructContents((char*)&Object, Reflection::FindStructTypeForObject<T>(Object));
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Field clipboard

	// Clipboard text of one field's value (JSON, as levels save it, with the field's type). It pastes
	// into any field of the same type: a Vector3 into another Vector3, a Transform into a Transform,
	// an array into an array of the same elements. Empty for types without a JSON form (blobs).
	std::string Reflection_CopyFieldText(char* Object, const Reflection::Field& Field);
	bool Reflection_CanPasteFieldText(const Reflection::Field& Field, const std::string& Text);
	// Replaces the field's value. False, changing nothing, unless the text holds a value of its type.
	bool Reflection_PasteFieldText(char* Object, const Reflection::Field& Field, const std::string& Text);
}

namespace ImGui
{
	void SetNextWindowPosCenter(ImGuiCond cond);
	bool TreeNodeSized(const char* label, ImVec2 size = {}, ImGuiTreeNodeFlags flags = 0);
	bool Button(const char* label, bool activated, bool hover_col_change = false, const ImVec2& size = {0,0});
}
