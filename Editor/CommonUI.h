#pragma once

#include <imgui/imgui.h>
#include <Graphics/Core/GraphicsCore.h>
#include <Core/String.h>
#include <Core/Reflection.h>
#include <functional>

namespace Columbus { class HAssetThumbnails; }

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
	// The editor's asset thumbnails, shown in asset fields; set by the editor shell, null without it
	extern HAssetThumbnails* AssetThumbnails;

	// Dragging assets: the Assets panel drags them; the viewport, Things and asset fields take them.
	// A target that takes the dragged asset (GetDraggedAsset) opens BeginDragDropTarget, then
	// AcceptAssetDrop highlights it and returns the asset once it is dropped.
	inline constexpr const char* AssetDragPayloadType = "COLUMBUS_ASSET";
	struct HAssetDragPayload
	{
		const Reflection::Struct* Type = nullptr;
		char Path[1024]{}; // relative to the Data folder
	};
	void SetAssetDragPayload(const Reflection::Struct* Type, const std::string& Path); // inside BeginDragDropSource
	const HAssetDragPayload* GetDraggedAsset();
	const HAssetDragPayload* AcceptAssetDrop(ImGuiDragDropFlags Flags = 0);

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
	// Styled widgets (colours from DebugUI::GetTheme)

	// Menu item: a slot for an icon, or a tick (bChecked) or radio dot (bRadio), the label and a
	// right-aligned shortcut in the mono font. In a menu bar it falls back to ImGui::MenuItem.
	bool MenuItem(const char* Icon, const char* Label, const char* Shortcut = nullptr, bool bChecked = false, bool bEnabled = true, bool bRadio = false);
	bool BeginMenu(const char* Icon, const char* Label, bool bEnabled = true);
	// Small uppercase heading between groups of a menu or popup.
	void MenuSection(const char* Label);

	// Two-column properties: the label in the left column (dimmed, ellipsised, aligned for the whole
	// window); the next item fills the right column. Call before a widget with a hidden ("##") label.
	void PropertyLabel(const char* Label, const char* Tooltip = nullptr);
	// Collapsible section of a properties panel (Transform, Light...).
	bool SectionHeader(const char* Label, bool bDefaultOpen = true);

	// Pill toggle of a filter row: an optional coloured dot and count.
	bool Chip(const char* Label, bool bActive, const ImVec4* DotColour = nullptr, int Count = -1);
	// Text field with a search icon and hint. Width 0 fills the line.
	bool SearchField(const char* Id, std::string& Text, const char* Hint = "Search", float Width = 0.0f);
	// Square icon button (Size 0: frame height). bActive fills it with the accent.
	bool IconButton(const char* Id, const char* Icon, const char* Tooltip = nullptr, bool bActive = false, float Size = 0.0f);
	// Icon buttons in one rounded group; Value is the selected index.
	bool Segmented(const char* Id, int& Value, const char* const* Icons, const char* const* Tooltips, int Count);
	// Flat button with an icon, label and chevron that opens a popup under it. Returns whether the
	// popup is open: then draw its contents (menu items) and call EndDropdown.
	bool BeginDropdown(const char* Id, const char* Icon, const char* Label, const char* Tooltip = nullptr);
	void EndDropdown();
	// Small dimmed text (counts, hints).
	void TextFaint(const char* Fmt, ...);

	// Bold, dim title over a thin rule, for the sections of a properties panel that do not fold.
	void SectionTitle(const char* Label);
	// Read-only property row: the label column, then formatted text.
	void PropertyText(const char* Label, const char* Fmt, ...);
	// Head of an asset editor's properties column: the type icon in Colour, the file name in bold and the
	// path faint under it. Path empty: the asset is not saved yet and UnsavedName is shown.
	void AssetHeader(const char* Icon, const ImVec4& Colour, const std::string& Path, const char* UnsavedName);
	// Title and hint centred in the space left in the window, for panels with nothing to show.
	void EmptyState(const char* Title, const char* Hint = nullptr);

	// Panel floating over a viewport, sized to its contents: Anchor is a screen position and Pivot the
	// point of the panel placed there ((1, 0): its top right corner). Call EndOverlayPanel either way.
	bool BeginOverlayPanel(const char* Id, const ImVec2& Anchor, const ImVec2& Pivot = ImVec2(0, 0));
	void EndOverlayPanel();
	// A thin vertical divider between groups of an overlay or toolbar row.
	void ToolbarDivider();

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
