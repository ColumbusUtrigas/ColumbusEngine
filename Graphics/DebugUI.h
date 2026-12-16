#pragma once

#include "Core/View.h"
#include "Core/Texture.h"
#include "Window.h"
#include "RenderGraph.h"
#include "World.h"

// TODO: hide vulkan
#include "Vulkan/DeviceVulkan.h"

// forward declarations
union SDL_Event;
struct ImFont;

#include <Lib/imgui/imgui.h>

namespace Columbus::DebugUI
{

	struct Context
	{
		WindowVulkan* Window;
		RenderGraph* Graph; // only renders UI

		VkRenderPass InternalRenderPass;
	};

	struct RenderResult
	{
		Texture2* ResultTexture; // valid only before the next frame
		VkSemaphore FinishSemaphore;
	};

	struct TextureWidgetSettings
	{
		bool ShowRed = true;
		bool ShowGreen = true;
		bool ShowBlue = true;
		bool ShowAlpha = true;
		bool ForceOpaqueAlpha = false;
		bool ShowCheckerboard = true;
		int MipLevel = 0;
		float Zoom = 1.0f;
	};

	// Core functions

	Context* Create(WindowVulkan* Window);
	void BeginFrame(Context* Ctx);
	void ProcessInputSDL(Context* Ctx, SDL_Event* Event);

	// creates a new texture
	RenderResult Render(Context* Ctx, VkSemaphore WaitSemaphore);

	// overlays the input texture
	RenderResult RenderOverlay(Context* Ctx, VkSemaphore WaitSemaphore, SPtr<Texture2> OverlayTexture);

	void EndFrame(Context* Ctx);
	void Destroy(Context* Ctx);

	// Fonts: embedded Inter and JetBrains Mono, each with the UI icons (UIIcons.h) merged in.
	// Regular is the default; any font can be drawn at any size with ImGui::PushFont(Font, Size).
	// In an overlay context: that context's fonts, without icons.
	enum class EFont { Regular, Bold, Mono, Count };
	inline constexpr float DefaultFontSize = 13.0f;
	ImFont* GetFont(EFont Font);

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Overlay contexts
	//
	// A UI of its own drawn over an image, apart from the window's UI: a game's UI in the editor's
	// viewport (Play In Editor). It has its own ImGui context, fonts and renderer, and no platform
	// backend: the host gives it its input. ImGui calls between BeginOverlayFrame and
	// RenderOverlayFrame go to it; RenderOverlayFrame makes the context current before it current again.

	struct OverlayContext;

	struct OverlayInput
	{
		Vector2 MousePos;          // in the image's pixels
		bool bMouseValid = false;  // false: the mouse is not over the image, or the game holds it
		bool MouseDown[3] = {};    // left, right, middle
		float WheelY = 0.0f;
		float DeltaTime = 1.0f / 60.0f;
	};

	OverlayContext* CreateOverlay(WindowVulkan* Window);
	void BeginOverlayFrame(OverlayContext* Ctx, const iVector2& Size, const OverlayInput& Input);
	// Draws the frame's UI over Target (which keeps its contents) and makes the previous context current
	// again. A null Target, or one not in the swapchain's format, ends the frame without drawing.
	RenderResult RenderOverlayFrame(OverlayContext* Ctx, VkSemaphore WaitSemaphore, SPtr<Texture2> Target);
	// With the device idle.
	void DestroyOverlay(OverlayContext* Ctx);

	// Widgets and UI helpers

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Theme

	// ImGui colours are sRGB, as written (the UI vertex shader converts them for the sRGB swapchain):
	// Srgb reads 0xRRGGBB, SrgbU32 packs it for draw lists.
	ImVec4 Srgb(u32 Hex, float Alpha = 1.0f);
	ImU32 SrgbU32(u32 Hex, float Alpha = 1.0f);
	ImVec4 MixColour(const ImVec4& A, const ImVec4& B, float T);

	// Colours of every ImGui UI (the editor and the game's debug UI), as sRGB ImGui colours.
	// Surfaces go from darkest (Background: window frame, gaps between panels) to lightest (Hover).
	struct HTheme
	{
		ImVec4 Background, Panel, Header, Field, Hover, Border, Popup, PopupBorder;
		ImVec4 Text, TextDim, TextFaint;
		ImVec4 Accent, AccentHover, AccentSoft; // AccentSoft: selected rows, pressed buttons
		ImVec4 AxisX, AxisY, AxisZ, AxisW;
		ImVec4 Warning, WarningBg, Error, ErrorBg, ErrorText, Success;

		void SetAccent(const ImVec4& Accent); // also derives AccentHover and AccentSoft
	};

	const HTheme& GetTheme();
	// The accent (selection, focus, active tabs, checkboxes) is a setting: changes it and reapplies the style.
	void SetThemeAccent(const ImVec4& Accent);
	// Sets the ImGui (and ImPlot) style from the theme. Create applies it.
	void ApplyTheme();

	// TODO: find a way without external force invalidation
	void ReleaseTextureWidget(Texture2* Texture);
	void TextureWidget(Texture2* Texture, Vector2 Size, const TextureWidgetSettings& Settings, bool ForceInvalidate = false);
	void TextureWidget(Texture2* Texture, Vector2 Size, bool ForceInvalidate = false);
	// The texture's ImGui image id, for ImGui::Image or a draw list; ReleaseTextureWidget frees it.
	ImTextureID GetTextureImageId(Texture2* Texture, const TextureWidgetSettings& Settings = {});

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Console
	//
	// One input line shared by every console (the editor's Log panel, the game's drop-down console),
	// with one history. As you type a name, a list of the commands and variables containing it opens
	// by the line, with their values: Up and Down choose, Tab completes, Enter runs the chosen one,
	// Escape closes the list. After a name and a space, a hint describes it. Without the list, Up and
	// Down go through the history, kept in the project's Intermediate/ConsoleHistory.txt.

	enum class EConsoleInput
	{
		None,
		Ran,       // a line was run
		Cancelled, // Escape, with no list to close
	};

	// At the cursor, Width wide (0: to the right edge). bFocus: take the keyboard (the cursor goes to
	// the end of the line). The ` key is not typed: consoles open and close with it.
	EConsoleInput ConsoleInput(const char* Id, float Width = 0.0f, bool bFocus = false);
	// Whether a console input has the keyboard
	bool IsConsoleInputActive();

	// The game's console: the log, then the input line, sliding down over the top of the window while
	// bOpen (and back up after). Opening gives the line the keyboard; it keeps it while open.
	EConsoleInput DropDownConsole(bool bOpen, float DeltaTime);

}
