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
	enum class EFont { Regular, Bold, Mono, Count };
	inline constexpr float DefaultFontSize = 13.0f;
	ImFont* GetFont(EFont Font);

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

}
