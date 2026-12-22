#include "DebugUI.h"
#include "Profiling/Profiling.h"
#include "UIIcons.h"
#include "Core/EmbeddedFiles.h"
#include "Core/CVar.h"
#include "Scene/Project.h"
#include "System/Log.h"

// Third party
#include <Lib/imgui/imgui.h>
#include <Lib/imgui/imgui_internal.h>
#include <Lib/imgui/backends/imgui_impl_vulkan.h>
#include <Lib/imgui/backends/imgui_impl_sdl3.h>
#include <Lib/implot/implot.h>
#include <Lib/ImGuizmo/src/ImGuizmo.h>

#define NANOSVG_IMPLEMENTATION
#define NANOSVGRAST_IMPLEMENTATION
#include <Lib/nanosvg/nanosvg.h>
#include <Lib/nanosvg/nanosvgrast.h>

// std
#include <algorithm>
#include <unordered_map>
#include <filesystem>
#include <string>
#include <vector>

namespace Columbus::DebugUI
{

	static constexpr TextureFormat SwapchainFormat = TextureFormat::BGRA8SRGB;

	struct RetiredImguiTexture
	{
		VkDescriptorSet Set = VK_NULL_HANDLE;
		VkImageView PreviewView = VK_NULL_HANDLE;
		int FramesLeft = MaxFramesInFlight;
	};

	struct ImguiTextureBinding
	{
		VkDescriptorSet Set = VK_NULL_HANDLE;
		VkImageView View = VK_NULL_HANDLE;
		VkImageLayout Layout = VK_IMAGE_LAYOUT_UNDEFINED;
		VkImageView PreviewView = VK_NULL_HANDLE; // the default view, or a swizzled single-mip view
		TextureWidgetSettings Settings;
	};

	static std::vector<RetiredImguiTexture> GRetiredImguiTextures;
	static std::unordered_map<Texture2*, ImguiTextureBinding> GImguiTexturesMap;
	static VkDescriptorSet GLightmapPreviewImage = VK_NULL_HANDLE;
	static SPtr<DeviceVulkan> GDebugUIDevice;

	static bool operator==(const TextureWidgetSettings& A, const TextureWidgetSettings& B)
	{
		return A.ShowRed == B.ShowRed
			&& A.ShowGreen == B.ShowGreen
			&& A.ShowBlue == B.ShowBlue
			&& A.ShowAlpha == B.ShowAlpha
			&& A.ForceOpaqueAlpha == B.ForceOpaqueAlpha
			&& A.ShowCheckerboard == B.ShowCheckerboard
			&& A.MipLevel == B.MipLevel
			&& A.Zoom == B.Zoom;
	}

	static void DestroyRetiredPreviewResources(const RetiredImguiTexture& Retired)
	{
		if (!GDebugUIDevice)
			return;

		if (Retired.PreviewView != VK_NULL_HANDLE)
		{
			vkDestroyImageView(GDebugUIDevice->_Device, Retired.PreviewView, nullptr);
		}
	}

	static void RetireImguiTexture(VkDescriptorSet Set, VkImageView PreviewView = VK_NULL_HANDLE)
	{
		if (Set != VK_NULL_HANDLE)
		{
			GRetiredImguiTextures.push_back({ Set, PreviewView, MaxFramesInFlight });
		}
	}

	static void FlushRetiredImguiTextures()
	{
		for (size_t Index = 0; Index < GRetiredImguiTextures.size();)
		{
			RetiredImguiTexture& Retired = GRetiredImguiTextures[Index];
			Retired.FramesLeft--;

			if (Retired.FramesLeft <= 0)
			{
				ImGui_ImplVulkan_RemoveTexture(Retired.Set);
				DestroyRetiredPreviewResources(Retired);
				GRetiredImguiTextures.erase(GRetiredImguiTextures.begin() + Index);
			}
			else
			{
				Index++;
			}
		}
	}

	static void ClearImguiTextureBindings()
	{
		for (auto& [Texture, Binding] : GImguiTexturesMap)
		{
			(void)Texture;
			if (Binding.Set != VK_NULL_HANDLE)
			{
				ImGui_ImplVulkan_RemoveTexture(Binding.Set);
			}
			if (Binding.PreviewView != VK_NULL_HANDLE && Binding.PreviewView != Binding.View)
			{
				vkDestroyImageView(GDebugUIDevice->_Device, Binding.PreviewView, nullptr);
			}
		}
		GImguiTexturesMap.clear();

		if (GLightmapPreviewImage != VK_NULL_HANDLE)
		{
			ImGui_ImplVulkan_RemoveTexture(GLightmapPreviewImage);
			GLightmapPreviewImage = VK_NULL_HANDLE;
		}

		for (RetiredImguiTexture& Retired : GRetiredImguiTextures)
		{
			if (Retired.Set != VK_NULL_HANDLE)
			{
				ImGui_ImplVulkan_RemoveTexture(Retired.Set);
			}
			DestroyRetiredPreviewResources(Retired);
		}
		GRetiredImguiTextures.clear();
	}

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Fonts and icons
	//
	// Every UI font is an embedded TTF with the icon set merged in. Icons are glyphs of a custom font
	// loader: ImGui asks for a glyph at whatever size and DPI it draws text, and the loader rasterises
	// the icon's SVG with nanosvg at exactly that size, so icons stay sharp and follow the text colour.

	static ImFont* GFonts[(int)EFont::Count]{};
	static std::vector<NSVGimage*> GIconImages;      // by codepoint - UI_ICON_FIRST_CODEPOINT, nullptr if missing
	static std::vector<std::vector<float>> GIconStrokeWidths; // per image and shape, as authored
	static NSVGrasterizer* GIconRasterizer = nullptr;

	// Icon size relative to the text size; icons sit centred on the line.
	static constexpr float IconScale = 1.15f;

	static void LoadIconImages()
	{
		for (const char* Name : UIIcons::Files)
		{
			const Embedded::HFile* File = Embedded::FindEngineFile(std::string("Icons/") + Name + ".svg");
			NSVGimage* Image = nullptr;
			if (File)
			{
				// nanosvg edits the text while parsing and doesn't know currentColor: icons are masks, any colour works.
				std::string Text((const char*)File->Data, File->Size);
				for (size_t At = Text.find("currentColor"); At != std::string::npos; At = Text.find("currentColor", At))
					Text.replace(At, 12, "#ffffff");
				Image = nsvgParse(Text.data(), "px", 96.0f);
			}
			if (!Image || Image->width <= 0.0f)
			{
				Log::Warning("UI icon %s is missing or invalid", Name);
				nsvgDelete(Image);
				Image = nullptr;
			}
			GIconImages.push_back(Image);
			std::vector<float>& Widths = GIconStrokeWidths.emplace_back();
			for (NSVGshape* Shape = Image ? Image->shapes : nullptr; Shape; Shape = Shape->next)
				Widths.push_back(Shape->strokeWidth);
		}
		GIconRasterizer = nsvgCreateRasterizer();
	}

	static void DestroyIconImages()
	{
		for (NSVGimage* Image : GIconImages)
			nsvgDelete(Image);
		GIconImages.clear();
		GIconStrokeWidths.clear();
		nsvgDeleteRasterizer(GIconRasterizer);
		GIconRasterizer = nullptr;
	}

	static int IconGetGlyphIndex(ImFontAtlas*, ImFontConfig*, ImWchar Codepoint)
	{
		const int Index = (int)Codepoint - UI_ICON_FIRST_CODEPOINT;
		return (Index >= 0 && Index < (int)GIconImages.size() && GIconImages[Index]) ? Index + 1 : 0;
	}

	static bool IconContainsGlyph(ImFontAtlas*, ImFontConfig*, int GlyphIndex)
	{
		return GlyphIndex > 0 && GlyphIndex <= (int)GIconImages.size() && GIconImages[GlyphIndex - 1];
	}

	static bool IconLoadGlyph(ImFontAtlas* Atlas, ImFontConfig* Source, ImFontBaked* Baked, void*, int GlyphIndex, ImFontGlyph* OutGlyph, float* OutAdvanceX)
	{
		const float IconSize = ImFloor(Baked->Size * IconScale + 0.5f);
		if (OutAdvanceX)
		{
			*OutAdvanceX = IconSize;
			return true;
		}

		NSVGimage* Image = GIconImages[GlyphIndex - 1];
		const float Density = Source->RasterizerDensity * Baked->RasterizerDensity;
		const int Pixels = std::max(1, (int)ImCeil(IconSize * Density));
		const float Scale = (float)Pixels / std::max(Image->width, Image->height);

		// Strokes as authored (2 of 24 units), but never thinner than 1.25 pixels.
		const std::vector<float>& Widths = GIconStrokeWidths[GlyphIndex - 1];
		int ShapeIndex = 0;
		for (NSVGshape* Shape = Image->shapes; Shape; Shape = Shape->next, ShapeIndex++)
			Shape->strokeWidth = std::max(Widths[ShapeIndex], 1.25f * Density / Scale);

		static std::vector<unsigned char> Rgba, Alpha;
		Rgba.assign((size_t)Pixels * Pixels * 4, 0);
		Alpha.resize((size_t)Pixels * Pixels);
		nsvgRasterize(GIconRasterizer, Image, 0.0f, 0.0f, Scale, Rgba.data(), Pixels, Pixels, Pixels * 4);
		for (size_t Index = 0; Index < Alpha.size(); Index++)
			Alpha[Index] = Rgba[Index * 4 + 3];

		const ImFontAtlasRectId PackId = ImFontAtlasPackAddRect(Atlas, Pixels, Pixels);
		if (PackId == ImFontAtlasRectId_Invalid)
			return false;
		ImTextureRect* Rect = ImFontAtlasPackGetRect(Atlas, PackId);

		// Centre the icon on the line box of the font it is merged into.
		const float LineHeight = Baked->Ascent - Baked->Descent;
		const float Top = ImFloor((LineHeight - IconSize) * 0.5f + 0.5f);
		OutGlyph->AdvanceX = IconSize;
		OutGlyph->X0 = 0.0f;
		OutGlyph->Y0 = Top;
		OutGlyph->X1 = Pixels / Density;
		OutGlyph->Y1 = Top + Pixels / Density;
		OutGlyph->Visible = true;
		OutGlyph->PackId = PackId;
		ImFontAtlasBakedSetFontGlyphBitmap(Atlas, Baked, Source, OutGlyph, Rect, Alpha.data(), ImTextureFormat_Alpha8, Pixels);
		return true;
	}

	static const ImFontLoader* GetIconFontLoader()
	{
		static ImFontLoader Loader;
		Loader.Name = "Columbus SVG icons";
		Loader.FontSrcGetGlyphIndexFromCodepoint = IconGetGlyphIndex;
		Loader.FontSrcContainsGlyph = IconContainsGlyph;
		Loader.FontBakedLoadGlyph = IconLoadGlyph;
		return &Loader;
	}

	static ImFont* AddEmbeddedFont(const char* Path, float Size)
	{
		const Embedded::HFile* File = Embedded::FindEngineFile(Path);
		COLUMBUS_ASSERT_MESSAGE(File, "Embedded UI font is missing");

		ImGuiIO& io = ImGui::GetIO();
		// The icons own the private-use area: Inter has glyphs of its own there.
		static const ImWchar IconRange[] = { UI_ICON_FIRST_CODEPOINT, 0xF8FF, 0 };
		ImFontConfig Config;
		Config.FontDataOwnedByAtlas = false; // embedded data lives as long as the program
		Config.GlyphExcludeRanges = IconRange;
		ImFormatString(Config.Name, IM_ARRAYSIZE(Config.Name), "%s", Path);
		ImFont* Font = io.Fonts->AddFontFromMemoryTTF((void*)File->Data, (int)File->Size, Size, &Config);

		ImFontConfig Icons;
		Icons.MergeMode = true;
		Icons.FontLoader = GetIconFontLoader();
		ImFormatString(Icons.Name, IM_ARRAYSIZE(Icons.Name), "Icons");
		io.Fonts->AddFont(&Icons);
		return Font;
	}

	static void SetupFonts()
	{
		LoadIconImages();
		GFonts[(int)EFont::Regular] = AddEmbeddedFont("Fonts/Inter-Regular.ttf", DefaultFontSize);
		GFonts[(int)EFont::Bold] = AddEmbeddedFont("Fonts/Inter-SemiBold.ttf", DefaultFontSize);
		GFonts[(int)EFont::Mono] = AddEmbeddedFont("Fonts/JetBrainsMono-Regular.ttf", DefaultFontSize);
		ImGui::GetIO().FontDefault = GFonts[(int)EFont::Regular];
	}

	struct OverlayContext
	{
		WindowVulkan* Window = nullptr;
		ImGuiContext* Imgui = nullptr;
		ImGuiContext* Previous = nullptr; // current before BeginOverlayFrame
		RenderGraph* Graph = nullptr;
		VkRenderPass RenderPass = VK_NULL_HANDLE;
		ImFont* Fonts[(int)EFont::Count]{};
	};

	static std::vector<OverlayContext*> GOverlays;

	ImFont* GetFont(EFont Font)
	{
		for (OverlayContext* Overlay : GOverlays)
		{
			if (Overlay->Imgui == ImGui::GetCurrentContext())
				return Overlay->Fonts[(int)Font];
		}
		return GFonts[(int)Font];
	}

	// A font without the icons, for overlay contexts: they outlive nothing of the window's UI.
	static ImFont* AddEmbeddedTextFont(const char* Path, float Size)
	{
		const Embedded::HFile* File = Embedded::FindEngineFile(Path);
		COLUMBUS_ASSERT_MESSAGE(File, "Embedded UI font is missing");

		ImFontConfig Config;
		Config.FontDataOwnedByAtlas = false; // embedded data lives as long as the program
		ImFormatString(Config.Name, IM_ARRAYSIZE(Config.Name), "%s", Path);
		return ImGui::GetIO().Fonts->AddFontFromMemoryTTF((void*)File->Data, (int)File->Size, Size, &Config);
	}

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Theme

	ImVec4 Srgb(u32 Hex, float Alpha)
	{
		return ImVec4(
			(float)((Hex >> 16) & 0xFF) / 255.0f,
			(float)((Hex >> 8) & 0xFF) / 255.0f,
			(float)(Hex & 0xFF) / 255.0f,
			Alpha);
	}

	ImU32 SrgbU32(u32 Hex, float Alpha)
	{
		return ImGui::ColorConvertFloat4ToU32(Srgb(Hex, Alpha));
	}

	ImVec4 MixColour(const ImVec4& A, const ImVec4& B, float T)
	{
		return ImVec4(A.x + (B.x - A.x) * T, A.y + (B.y - A.y) * T, A.z + (B.z - A.z) * T, A.w + (B.w - A.w) * T);
	}

	static HTheme MakeDefaultTheme()
	{
		HTheme Theme;
		Theme.Background    = Srgb(0x101215);
		Theme.Panel         = Srgb(0x1A1D22);
		Theme.Header        = Srgb(0x1F2329);
		Theme.Field         = Srgb(0x262A31);
		Theme.Hover         = Srgb(0x2C313A);
		Theme.Border        = Srgb(0x2B3038);
		Theme.Popup         = Srgb(0x22262D);
		Theme.PopupBorder   = Srgb(0x363C46);
		Theme.Text          = Srgb(0xE4E7EB);
		Theme.TextDim       = Srgb(0x959CA6);
		Theme.TextFaint     = Srgb(0x5F6670);
		Theme.AxisX         = Srgb(0xE5534B);
		Theme.AxisY         = Srgb(0x5DB55F);
		Theme.AxisZ         = Srgb(0x3D8BFF);
		Theme.AxisW         = Srgb(0xC8A84B);
		Theme.Warning       = Srgb(0xE0A43A);
		Theme.WarningBg     = Srgb(0x332A1A);
		Theme.Error         = Srgb(0xE5534B);
		Theme.ErrorBg       = Srgb(0x3A1F22);
		Theme.ErrorText     = Srgb(0xFF9C94);
		Theme.Success       = Srgb(0x5DB55F);
		Theme.SetAccent(Srgb(0x3D8BFF));
		return Theme;
	}

	static HTheme GTheme = MakeDefaultTheme();

	void HTheme::SetAccent(const ImVec4& NewAccent)
	{
		Accent = NewAccent;
		AccentHover = MixColour(NewAccent, ImVec4(1, 1, 1, 1), 0.15f);
		AccentSoft = MixColour(Panel, NewAccent, 0.085f);
		AccentSoft.w = 1.0f;
	}

	const HTheme& GetTheme()
	{
		return GTheme;
	}

	void SetThemeAccent(const ImVec4& Accent)
	{
		GTheme.SetAccent(Accent);
		ApplyTheme();
	}

	void ApplyTheme()
	{
		const HTheme& T = GTheme;
		ImGuiStyle& Style = ImGui::GetStyle();
		ImGui::StyleColorsDark(&Style);

		Style.FontSizeBase = DefaultFontSize;
		Style.WindowPadding = ImVec2(10.0f, 8.0f);
		Style.FramePadding = ImVec2(8.0f, 4.0f);
		Style.CellPadding = ImVec2(6.0f, 3.0f);
		Style.ItemSpacing = ImVec2(6.0f, 5.0f);
		Style.ItemInnerSpacing = ImVec2(5.0f, 4.0f);
		Style.IndentSpacing = 16.0f;
		Style.ScrollbarSize = 10.0f;
		Style.ScrollbarPadding = 2.0f;
		Style.GrabMinSize = 8.0f;
		Style.WindowRounding = 8.0f;
		Style.ChildRounding = 6.0f;
		Style.PopupRounding = 8.0f;
		Style.FrameRounding = 4.0f;
		Style.ScrollbarRounding = 6.0f;
		Style.GrabRounding = 3.0f;
		Style.TabRounding = 5.0f;
		Style.MenuItemRounding = 4.0f;
		Style.WindowBorderSize = 1.0f;
		Style.ChildBorderSize = 1.0f;
		Style.PopupBorderSize = 1.0f;
		Style.FrameBorderSize = 0.0f;
		Style.TabBorderSize = 0.0f;
		Style.TabBarBorderSize = 1.0f;
		Style.TabBarOverlineSize = 2.0f;
		Style.WindowTitleAlign = ImVec2(0.0f, 0.5f);
		Style.WindowMenuButtonPosition = ImGuiDir_None;
		Style.SeparatorTextBorderSize = 1.0f;
		Style.DockingSeparatorSize = 4.0f;
		Style.DisabledAlpha = 0.45f;

		ImVec4* C = Style.Colors;
		C[ImGuiCol_Text] = T.Text;
		C[ImGuiCol_TextDisabled] = T.TextDim;
		C[ImGuiCol_WindowBg] = T.Panel;
		C[ImGuiCol_ChildBg] = ImVec4(0, 0, 0, 0);
		C[ImGuiCol_PopupBg] = T.Popup;
		C[ImGuiCol_Border] = T.Border;
		C[ImGuiCol_BorderShadow] = ImVec4(0, 0, 0, 0);
		C[ImGuiCol_FrameBg] = T.Field;
		C[ImGuiCol_FrameBgHovered] = T.Hover;
		C[ImGuiCol_FrameBgActive] = MixColour(T.Hover, T.Accent, 0.12f);
		C[ImGuiCol_TitleBg] = T.Header;
		C[ImGuiCol_TitleBgActive] = T.Header;
		C[ImGuiCol_TitleBgCollapsed] = T.Header;
		C[ImGuiCol_MenuBarBg] = T.Background;
		C[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0);
		C[ImGuiCol_ScrollbarGrab] = T.Hover;
		C[ImGuiCol_ScrollbarGrabHovered] = T.PopupBorder;
		C[ImGuiCol_ScrollbarGrabActive] = T.TextFaint;
		C[ImGuiCol_CheckMark] = ImVec4(1, 1, 1, 1);
		C[ImGuiCol_CheckboxSelectedBg] = T.Accent;
		C[ImGuiCol_SliderGrab] = T.Accent;
		C[ImGuiCol_SliderGrabActive] = T.AccentHover;
		C[ImGuiCol_Button] = T.Field;
		C[ImGuiCol_ButtonHovered] = T.Hover;
		C[ImGuiCol_ButtonActive] = T.AccentSoft;
		C[ImGuiCol_Header] = T.AccentSoft;
		C[ImGuiCol_HeaderHovered] = T.Hover;
		C[ImGuiCol_HeaderActive] = MixColour(T.AccentSoft, T.Accent, 0.25f);
		C[ImGuiCol_Separator] = T.Border;
		C[ImGuiCol_SeparatorHovered] = T.Accent;
		C[ImGuiCol_SeparatorActive] = T.AccentHover;
		C[ImGuiCol_ResizeGrip] = ImVec4(0, 0, 0, 0);
		C[ImGuiCol_ResizeGripHovered] = T.Accent;
		C[ImGuiCol_ResizeGripActive] = T.AccentHover;
		C[ImGuiCol_InputTextCursor] = T.Text;
		C[ImGuiCol_Tab] = T.Header;
		C[ImGuiCol_TabHovered] = T.Hover;
		C[ImGuiCol_TabSelected] = T.Panel;
		C[ImGuiCol_TabSelectedOverline] = T.Accent;
		C[ImGuiCol_TabDimmed] = T.Header;
		C[ImGuiCol_TabDimmedSelected] = T.Panel;
		C[ImGuiCol_TabDimmedSelectedOverline] = ImVec4(0, 0, 0, 0);
		C[ImGuiCol_DockingPreview] = ImVec4(T.Accent.x, T.Accent.y, T.Accent.z, 0.45f);
		C[ImGuiCol_DockingEmptyBg] = T.Background;
		C[ImGuiCol_PlotLines] = T.Accent;
		C[ImGuiCol_PlotLinesHovered] = T.Warning;
		C[ImGuiCol_PlotHistogram] = T.Accent;
		C[ImGuiCol_PlotHistogramHovered] = T.AccentHover;
		C[ImGuiCol_TableHeaderBg] = T.Header;
		C[ImGuiCol_TableBorderStrong] = T.Border;
		C[ImGuiCol_TableBorderLight] = T.Border;
		C[ImGuiCol_TableRowBg] = ImVec4(0, 0, 0, 0);
		C[ImGuiCol_TableRowBgAlt] = ImVec4(1, 1, 1, 0.012f);
		C[ImGuiCol_TextLink] = T.AccentHover;
		C[ImGuiCol_TextSelectedBg] = ImVec4(T.Accent.x, T.Accent.y, T.Accent.z, 0.30f);
		C[ImGuiCol_TreeLines] = T.Border;
		C[ImGuiCol_DragDropTarget] = T.Accent;
		C[ImGuiCol_DragDropTargetBg] = ImVec4(T.Accent.x, T.Accent.y, T.Accent.z, 0.12f);
		C[ImGuiCol_UnsavedMarker] = T.Text;
		C[ImGuiCol_NavCursor] = T.Accent;
		C[ImGuiCol_NavWindowingHighlight] = T.AccentHover;
		C[ImGuiCol_NavWindowingDimBg] = ImVec4(0, 0, 0, 0.45f);
		C[ImGuiCol_ModalWindowDimBg] = ImVec4(0, 0, 0, 0.50f);

		if (ImPlot::GetCurrentContext())
		{
			ImPlot::StyleColorsDark();
			ImPlotStyle& Plot = ImPlot::GetStyle();
			Plot.Colors[ImPlotCol_FrameBg] = T.Background;
			Plot.Colors[ImPlotCol_PlotBg] = T.Background;
			Plot.Colors[ImPlotCol_PlotBorder] = T.Border;
			Plot.Colors[ImPlotCol_LegendBg] = T.Popup;
			Plot.Colors[ImPlotCol_LegendBorder] = T.PopupBorder;
			Plot.Colors[ImPlotCol_AxisGrid] = ImVec4(T.Border.x, T.Border.y, T.Border.z, 0.8f);
			Plot.Colors[ImPlotCol_AxisText] = T.TextDim;
		}
	}

	// ImGui's vertex shader, converting the vertex colour from sRGB to linear. ImGui colours are sRGB,
	// as written, but the UI renders to an sRGB swapchain, which expects linear values; ImGui keeps
	// colours in 8 bits per channel, too few for dark linear values (#101215 would show as #0D1616),
	// so the conversion happens here in float. Compiled with glslangValidator -V from:
	//
	//   #version 450 core
	//   layout(location = 0) in vec2 aPos;
	//   layout(location = 1) in vec2 aUV;
	//   layout(location = 2) in vec4 aColor;
	//   layout(push_constant) uniform uPushConstant { vec2 uScale; vec2 uTranslate; } pc;
	//   out gl_PerVertex { vec4 gl_Position; };
	//   layout(location = 0) out struct { vec4 Color; vec2 UV; } Out;
	//   vec3 SrgbToLinear(vec3 c) { return mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), step(0.04045, c)); }
	//   void main()
	//   {
	//       Out.Color = vec4(SrgbToLinear(aColor.rgb), aColor.a);
	//       Out.UV = aUV;
	//       gl_Position = vec4(aPos * pc.uScale + pc.uTranslate, 0, 1);
	//   }
	static const u32 GImguiSrgbVertexShader[] =
	{
		0x07230203, 0x00010000, 0x0008000b, 0x00000055, 0x00000000, 0x00020011, 0x00000001, 0x0006000b,
		0x00000001, 0x4c534c47, 0x6474732e, 0x3035342e, 0x00000000, 0x0003000e, 0x00000000, 0x00000001,
		0x000a000f, 0x00000000, 0x00000004, 0x6e69616d, 0x00000000, 0x00000026, 0x0000002a, 0x0000003c,
		0x00000042, 0x00000043, 0x00030003, 0x00000002, 0x000001c2, 0x00040005, 0x00000004, 0x6e69616d,
		0x00000000, 0x00070005, 0x0000000b, 0x62677253, 0x694c6f54, 0x7261656e, 0x33667628, 0x0000003b,
		0x00030005, 0x0000000a, 0x00000063, 0x00030005, 0x00000024, 0x00000000, 0x00050006, 0x00000024,
		0x00000000, 0x6f6c6f43, 0x00000072, 0x00040006, 0x00000024, 0x00000001, 0x00005655, 0x00030005,
		0x00000026, 0x0074754f, 0x00040005, 0x0000002a, 0x6c6f4361, 0x0000726f, 0x00040005, 0x0000002b,
		0x61726170, 0x0000006d, 0x00030005, 0x0000003c, 0x00565561, 0x00060005, 0x00000040, 0x505f6c67,
		0x65567265, 0x78657472, 0x00000000, 0x00060006, 0x00000040, 0x00000000, 0x505f6c67, 0x7469736f,
		0x006e6f69, 0x00030005, 0x00000042, 0x00000000, 0x00040005, 0x00000043, 0x736f5061, 0x00000000,
		0x00060005, 0x00000045, 0x73755075, 0x6e6f4368, 0x6e617473, 0x00000074, 0x00050006, 0x00000045,
		0x00000000, 0x61635375, 0x0000656c, 0x00060006, 0x00000045, 0x00000001, 0x61725475, 0x616c736e,
		0x00006574, 0x00030005, 0x00000047, 0x00006370, 0x00040047, 0x00000026, 0x0000001e, 0x00000000,
		0x00040047, 0x0000002a, 0x0000001e, 0x00000002, 0x00040047, 0x0000003c, 0x0000001e, 0x00000001,
		0x00030047, 0x00000040, 0x00000002, 0x00050048, 0x00000040, 0x00000000, 0x0000000b, 0x00000000,
		0x00040047, 0x00000043, 0x0000001e, 0x00000000, 0x00030047, 0x00000045, 0x00000002, 0x00050048,
		0x00000045, 0x00000000, 0x00000023, 0x00000000, 0x00050048, 0x00000045, 0x00000001, 0x00000023,
		0x00000008, 0x00020013, 0x00000002, 0x00030021, 0x00000003, 0x00000002, 0x00030016, 0x00000006,
		0x00000020, 0x00040017, 0x00000007, 0x00000006, 0x00000003, 0x00040020, 0x00000008, 0x00000007,
		0x00000007, 0x00040021, 0x00000009, 0x00000007, 0x00000008, 0x0004002b, 0x00000006, 0x0000000e,
		0x414eb852, 0x0004002b, 0x00000006, 0x00000012, 0x3d6147ae, 0x0004002b, 0x00000006, 0x00000015,
		0x3f870a3d, 0x0004002b, 0x00000006, 0x00000018, 0x4019999a, 0x0006002c, 0x00000007, 0x00000019,
		0x00000018, 0x00000018, 0x00000018, 0x0004002b, 0x00000006, 0x0000001b, 0x3d25aee6, 0x00040017,
		0x00000022, 0x00000006, 0x00000004, 0x00040017, 0x00000023, 0x00000006, 0x00000002, 0x0004001e,
		0x00000024, 0x00000022, 0x00000023, 0x00040020, 0x00000025, 0x00000003, 0x00000024, 0x0004003b,
		0x00000025, 0x00000026, 0x00000003, 0x00040015, 0x00000027, 0x00000020, 0x00000001, 0x0004002b,
		0x00000027, 0x00000028, 0x00000000, 0x00040020, 0x00000029, 0x00000001, 0x00000022, 0x0004003b,
		0x00000029, 0x0000002a, 0x00000001, 0x00040015, 0x0000002f, 0x00000020, 0x00000000, 0x0004002b,
		0x0000002f, 0x00000030, 0x00000003, 0x00040020, 0x00000031, 0x00000001, 0x00000006, 0x00040020,
		0x00000038, 0x00000003, 0x00000022, 0x0004002b, 0x00000027, 0x0000003a, 0x00000001, 0x00040020,
		0x0000003b, 0x00000001, 0x00000023, 0x0004003b, 0x0000003b, 0x0000003c, 0x00000001, 0x00040020,
		0x0000003e, 0x00000003, 0x00000023, 0x0003001e, 0x00000040, 0x00000022, 0x00040020, 0x00000041,
		0x00000003, 0x00000040, 0x0004003b, 0x00000041, 0x00000042, 0x00000003, 0x0004003b, 0x0000003b,
		0x00000043, 0x00000001, 0x0004001e, 0x00000045, 0x00000023, 0x00000023, 0x00040020, 0x00000046,
		0x00000009, 0x00000045, 0x0004003b, 0x00000046, 0x00000047, 0x00000009, 0x00040020, 0x00000048,
		0x00000009, 0x00000023, 0x0004002b, 0x00000006, 0x0000004f, 0x00000000, 0x0004002b, 0x00000006,
		0x00000050, 0x3f800000, 0x00050036, 0x00000002, 0x00000004, 0x00000000, 0x00000003, 0x000200f8,
		0x00000005, 0x0004003b, 0x00000008, 0x0000002b, 0x00000007, 0x0004003d, 0x00000022, 0x0000002c,
		0x0000002a, 0x0008004f, 0x00000007, 0x0000002d, 0x0000002c, 0x0000002c, 0x00000000, 0x00000001,
		0x00000002, 0x0003003e, 0x0000002b, 0x0000002d, 0x00050039, 0x00000007, 0x0000002e, 0x0000000b,
		0x0000002b, 0x00050041, 0x00000031, 0x00000032, 0x0000002a, 0x00000030, 0x0004003d, 0x00000006,
		0x00000033, 0x00000032, 0x00050051, 0x00000006, 0x00000034, 0x0000002e, 0x00000000, 0x00050051,
		0x00000006, 0x00000035, 0x0000002e, 0x00000001, 0x00050051, 0x00000006, 0x00000036, 0x0000002e,
		0x00000002, 0x00070050, 0x00000022, 0x00000037, 0x00000034, 0x00000035, 0x00000036, 0x00000033,
		0x00050041, 0x00000038, 0x00000039, 0x00000026, 0x00000028, 0x0003003e, 0x00000039, 0x00000037,
		0x0004003d, 0x00000023, 0x0000003d, 0x0000003c, 0x00050041, 0x0000003e, 0x0000003f, 0x00000026,
		0x0000003a, 0x0003003e, 0x0000003f, 0x0000003d, 0x0004003d, 0x00000023, 0x00000044, 0x00000043,
		0x00050041, 0x00000048, 0x00000049, 0x00000047, 0x00000028, 0x0004003d, 0x00000023, 0x0000004a,
		0x00000049, 0x00050085, 0x00000023, 0x0000004b, 0x00000044, 0x0000004a, 0x00050041, 0x00000048,
		0x0000004c, 0x00000047, 0x0000003a, 0x0004003d, 0x00000023, 0x0000004d, 0x0000004c, 0x00050081,
		0x00000023, 0x0000004e, 0x0000004b, 0x0000004d, 0x00050051, 0x00000006, 0x00000051, 0x0000004e,
		0x00000000, 0x00050051, 0x00000006, 0x00000052, 0x0000004e, 0x00000001, 0x00070050, 0x00000022,
		0x00000053, 0x00000051, 0x00000052, 0x0000004f, 0x00000050, 0x00050041, 0x00000038, 0x00000054,
		0x00000042, 0x00000028, 0x0003003e, 0x00000054, 0x00000053, 0x000100fd, 0x00010038, 0x00050036,
		0x00000007, 0x0000000b, 0x00000000, 0x00000009, 0x00030037, 0x00000008, 0x0000000a, 0x000200f8,
		0x0000000c, 0x0004003d, 0x00000007, 0x0000000d, 0x0000000a, 0x00060050, 0x00000007, 0x0000000f,
		0x0000000e, 0x0000000e, 0x0000000e, 0x00050088, 0x00000007, 0x00000010, 0x0000000d, 0x0000000f,
		0x0004003d, 0x00000007, 0x00000011, 0x0000000a, 0x00060050, 0x00000007, 0x00000013, 0x00000012,
		0x00000012, 0x00000012, 0x00050081, 0x00000007, 0x00000014, 0x00000011, 0x00000013, 0x00060050,
		0x00000007, 0x00000016, 0x00000015, 0x00000015, 0x00000015, 0x00050088, 0x00000007, 0x00000017,
		0x00000014, 0x00000016, 0x0007000c, 0x00000007, 0x0000001a, 0x00000001, 0x0000001a, 0x00000017,
		0x00000019, 0x0004003d, 0x00000007, 0x0000001c, 0x0000000a, 0x00060050, 0x00000007, 0x0000001d,
		0x0000001b, 0x0000001b, 0x0000001b, 0x0007000c, 0x00000007, 0x0000001e, 0x00000001, 0x00000030,
		0x0000001d, 0x0000001c, 0x0008000c, 0x00000007, 0x0000001f, 0x00000001, 0x0000002e, 0x00000010,
		0x0000001a, 0x0000001e, 0x000200fe, 0x0000001f, 0x00010038,
	};

	static void SetupImguiForContext(Context* Ctx)
	{
		SPtr<DeviceVulkan> Device = Ctx->Window->Device;
		SwapchainVulkan* Swapchain = Ctx->Window->Swapchain;

		ImGui_ImplVulkan_InitInfo imguiVk{};
		imguiVk.Instance = Device->_Instance;
		imguiVk.PhysicalDevice = Device->_PhysicalDevice;
		imguiVk.Device = Device->_Device;
		imguiVk.ApiVersion = VK_API_VERSION_1_2;
		imguiVk.QueueFamily = Device->_FamilyIndex;
		imguiVk.Queue = Device->_ComputeQueue;
		// The backend owns its pool: it needs separate sampled-image and sampler descriptors.
		imguiVk.DescriptorPoolSize = 1024;
		imguiVk.MinImageCount = Swapchain->minImageCount;
		imguiVk.ImageCount = Swapchain->imageCount;

		AttachmentDesc Attachments[] = {
			AttachmentDesc { AttachmentType::Color, AttachmentLoadOp::Load, SwapchainFormat }
		};

		Ctx->InternalRenderPass = Device->CreateRenderPass(Attachments);
		imguiVk.PipelineInfoMain.RenderPass = Ctx->InternalRenderPass;

		imguiVk.CustomShaderVertCreateInfo.sType    = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
		imguiVk.CustomShaderVertCreateInfo.codeSize = sizeof(GImguiSrgbVertexShader);
		imguiVk.CustomShaderVertCreateInfo.pCode    = GImguiSrgbVertexShader;

		// Font atlas pages are created and uploaded by the backend inside RenderDrawData.
		ImGui_ImplVulkan_Init(&imguiVk);
	}

	Context* Create(WindowVulkan* Window)
	{
		PROFILE_SCOPE("Create UI", Loading);
		Context* Ctx = new Context();
		Ctx->Window = Window;
		Ctx->Graph = new RenderGraph(Window->Device, nullptr);
		GDebugUIDevice = Window->Device;

		ImGui::CreateContext();
		ImPlotContext* PlotCtx = ImPlot::CreateContext();
		ImPlot::SetCurrentContext(PlotCtx);

		ImGuiIO& io = ImGui::GetIO();
		io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;

		ApplyTheme();
		SetupFonts();

		ImGui_ImplSDL3_InitForVulkan(Window->Window);
		SetupImguiForContext(Ctx);

		return Ctx;
	}

	void BeginFrame(Context* Ctx)
	{
		PROFILE_SCOPE("UI begin frame", UI);
		FlushRetiredImguiTextures();

		ImGuiIO& io = ImGui::GetIO(); (void)io;
		io.DisplaySize = { (float)Ctx->Window->Size.X, (float)Ctx->Window->Size.Y };

		ImGui_ImplVulkan_NewFrame();
		ImGui_ImplSDL3_NewFrame();
		ImGui::NewFrame();
	}

	void ProcessInputSDL(Context* Ctx, SDL_Event* Event)
	{
		ImGui_ImplSDL3_ProcessEvent(Event);
	}

	RenderResult Render(Context* Ctx, VkSemaphore WaitSemaphore)
	{
		PROFILE_SCOPE("Render UI", UI);
		RenderGraphTextureRef UITexture;

		iVector2 OutputSize = Ctx->Window->Size;
		RenderGraph& Graph = *Ctx->Graph;

		Graph.Clear();

		{
			TextureDesc2 UIFinalDesc;
			UIFinalDesc.Format = SwapchainFormat;
			UIFinalDesc.Width = (u32)OutputSize.X;
			UIFinalDesc.Height = (u32)OutputSize.Y;
			UIFinalDesc.Usage = TextureUsage::RenderTargetColor;
			UITexture = Graph.CreateTexture(UIFinalDesc, "UI");

			RenderPassParameters Parameters;
			Parameters.ColorAttachments[0] = RenderPassAttachment{ AttachmentLoadOp::Clear, UITexture, {} };
			RenderPassDependencies Dependencies(Graph.Allocator);

			// empty pass just to clear the texture
			RENDER_GRAPH_SCOPED_COLOUR(Graph, UI);
			Graph.AddPass("ClearDebugUI", RenderGraphPassType::Raster, Parameters, Dependencies, [](RenderGraphContext& Context)
			{}
			);

			// then set the internal render pass to use ImGUIs internal pass
			Parameters.ExternalRenderPass = Ctx->InternalRenderPass;

			RENDER_GRAPH_SCOPED_COLOUR(Graph, UI);
			Graph.AddPass("DebugUI", RenderGraphPassType::Raster, Parameters, Dependencies, [UITexture](RenderGraphContext& Context)
			{
				ImGui::Render();
				ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), Context.CommandBuffer->_CmdBuf);
			});
		}

		RenderGraphExecuteParameters RGParameters;
		RGParameters.DefaultViewportSize = OutputSize;
		RGParameters.WaitSemaphore = WaitSemaphore;
		RenderGraphExecuteResults RGResults = Graph.Execute(RGParameters);

		RenderResult Result;
		Result.FinishSemaphore = RGResults.FinishSemaphore;
		Result.ResultTexture = Graph.GetTextureAfterExecution(UITexture);

		return Result;
	}

	RenderResult RenderOverlay(Context* Ctx, VkSemaphore WaitSemaphore, SPtr<Texture2> OverlayTexture)
	{
		PROFILE_SCOPE("Render UI overlay", UI);
		RenderGraphTextureRef UITexture;

		iVector2 OutputSize = Ctx->Window->Size;
		RenderGraph& Graph = *Ctx->Graph;

		Graph.Clear();

		{
			UITexture = Graph.RegisterExternalTexture(OverlayTexture, "UI");

			RenderPassParameters Parameters;
			Parameters.ColorAttachments[0] = RenderPassAttachment{ AttachmentLoadOp::Load, UITexture, {} };
			Parameters.ExternalRenderPass = Ctx->InternalRenderPass;
			RenderPassDependencies Dependencies(Graph.Allocator);

			RENDER_GRAPH_SCOPED_COLOUR(Graph, UI);
			Graph.AddPass("DebugUI", RenderGraphPassType::Raster, Parameters, Dependencies, [OverlayTexture](RenderGraphContext& Context)
			{
				ImGui::Render();
				ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), Context.CommandBuffer->_CmdBuf);
			});
		}

		RenderGraphExecuteParameters RGParameters;
		RGParameters.DefaultViewportSize = OutputSize;
		RGParameters.WaitSemaphore = WaitSemaphore;
		RenderGraphExecuteResults RGResults = Graph.Execute(RGParameters);

		RenderResult Result;
		Result.FinishSemaphore = RGResults.FinishSemaphore;
		Result.ResultTexture = Graph.GetTextureAfterExecution(UITexture);

		return Result;
	}

	void EndFrame(Context* Ctx)
	{
	}

	///////////////////////////////////////////////////////////////////////////////////////////////////
	// Overlay contexts

	OverlayContext* CreateOverlay(WindowVulkan* Window)
	{
		OverlayContext* Ctx = new OverlayContext();
		Ctx->Window = Window;
		Ctx->Graph = new RenderGraph(Window->Device, nullptr);

		ImGuiContext* Previous = ImGui::GetCurrentContext();
		Ctx->Imgui = ImGui::CreateContext();
		ImGui::SetCurrentContext(Ctx->Imgui);

		ImGuiIO& io = ImGui::GetIO();
		io.IniFilename = nullptr;
		io.LogFilename = nullptr;
		io.BackendPlatformName = "Columbus overlay";

		ApplyTheme();
		Ctx->Fonts[(int)EFont::Regular] = AddEmbeddedTextFont("Fonts/Inter-Regular.ttf", DefaultFontSize);
		Ctx->Fonts[(int)EFont::Bold] = AddEmbeddedTextFont("Fonts/Inter-SemiBold.ttf", DefaultFontSize);
		Ctx->Fonts[(int)EFont::Mono] = AddEmbeddedTextFont("Fonts/JetBrainsMono-Regular.ttf", DefaultFontSize);
		io.FontDefault = Ctx->Fonts[(int)EFont::Regular];

		Context Renderer{};
		Renderer.Window = Window;
		SetupImguiForContext(&Renderer);
		Ctx->RenderPass = Renderer.InternalRenderPass;

		ImGui::SetCurrentContext(Previous);
		GOverlays.push_back(Ctx);
		return Ctx;
	}

	void BeginOverlayFrame(OverlayContext* Ctx, const iVector2& Size, const OverlayInput& Input)
	{
		Ctx->Previous = ImGui::GetCurrentContext();
		ImGui::SetCurrentContext(Ctx->Imgui);

		ImGuiIO& io = ImGui::GetIO();
		io.DisplaySize = ImVec2((float)Math::Max(Size.X, 1), (float)Math::Max(Size.Y, 1));
		io.DeltaTime = Input.DeltaTime > 0.0f ? Input.DeltaTime : 1.0f / 60.0f;
		if (Input.bMouseValid)
			io.AddMousePosEvent(Input.MousePos.X, Input.MousePos.Y);
		else
			io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
		for (int Button = 0; Button < 3; Button++)
			io.AddMouseButtonEvent(Button, Input.bMouseValid && Input.MouseDown[Button]);
		if (Input.WheelY != 0.0f)
			io.AddMouseWheelEvent(0.0f, Input.WheelY);

		ImGui_ImplVulkan_NewFrame();
		ImGui::NewFrame();
	}

	RenderResult RenderOverlayFrame(OverlayContext* Ctx, VkSemaphore WaitSemaphore, SPtr<Texture2> Target)
	{
		RenderResult Result{ nullptr, WaitSemaphore };

		// The render pass is made for the swapchain's format, as the deferred renderer's final image
		// is; another image (a debug view of another format) is left without the UI.
		if (Target == nullptr || Target->GetDesc().Format != SwapchainFormat)
		{
			ImGui::EndFrame();
		}
		else
		{
			const TextureDesc2& Desc = Target->GetDesc();
			RenderGraph& Graph = *Ctx->Graph;
			Graph.Clear();

			RenderGraphTextureRef UITexture = Graph.RegisterExternalTexture(Target, "OverlayUI");

			RenderPassParameters Parameters;
			Parameters.ColorAttachments[0] = RenderPassAttachment{ AttachmentLoadOp::Load, UITexture, {} };
			Parameters.ExternalRenderPass = Ctx->RenderPass;
			RenderPassDependencies Dependencies(Graph.Allocator);

			RENDER_GRAPH_SCOPED_COLOUR(Graph, UI);
			Graph.AddPass("OverlayUI", RenderGraphPassType::Raster, Parameters, Dependencies, [](RenderGraphContext& Context)
			{
				ImGui::Render();
				ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), Context.CommandBuffer->_CmdBuf);
			});

			RenderGraphExecuteParameters RGParameters;
			RGParameters.DefaultViewportSize = iVector2((int)Desc.Width, (int)Desc.Height);
			RGParameters.WaitSemaphore = WaitSemaphore;
			RenderGraphExecuteResults RGResults = Graph.Execute(RGParameters);

			Result.FinishSemaphore = RGResults.FinishSemaphore;
			Result.ResultTexture = Graph.GetTextureAfterExecution(UITexture);
		}

		ImGui::SetCurrentContext(Ctx->Previous);
		Ctx->Previous = nullptr;
		return Result;
	}

	void DestroyOverlay(OverlayContext* Ctx)
	{
		if (Ctx == nullptr)
			return;

		std::erase(GOverlays, Ctx);

		ImGuiContext* Previous = ImGui::GetCurrentContext();
		ImGui::SetCurrentContext(Ctx->Imgui);
		ImGui_ImplVulkan_Shutdown();
		ImGui::DestroyContext(Ctx->Imgui);
		ImGui::SetCurrentContext(Previous != Ctx->Imgui ? Previous : nullptr);

		if (Ctx->RenderPass != VK_NULL_HANDLE)
			vkDestroyRenderPass(Ctx->Window->Device->_Device, Ctx->RenderPass, nullptr);

		delete Ctx->Graph;
		delete Ctx;
	}

	void Destroy(Context* Ctx)
	{
		if (Ctx == nullptr)
		{
			return;
		}

		Ctx->Window->Device->QueueWaitIdle();
		ClearImguiTextureBindings();
		GDebugUIDevice.reset();
		ImGui_ImplVulkan_Shutdown();
		ImGui_ImplSDL3_Shutdown();

		if (ImPlot::GetCurrentContext() != nullptr)
		{
			ImPlot::DestroyContext();
		}
		if (ImGui::GetCurrentContext() != nullptr)
		{
			ImGui::DestroyContext();
		}
		DestroyIconImages();
		for (ImFont*& Font : GFonts)
			Font = nullptr;

		if (Ctx->InternalRenderPass != VK_NULL_HANDLE)
		{
			vkDestroyRenderPass(Ctx->Window->Device->_Device, Ctx->InternalRenderPass, nullptr);
			Ctx->InternalRenderPass = VK_NULL_HANDLE;
		}

		delete Ctx->Graph;
		delete Ctx;
	}

	static VkComponentSwizzle ToChannelSwizzle(bool bEnabled, VkComponentSwizzle Channel)
	{
		return bEnabled ? Channel : VK_COMPONENT_SWIZZLE_ZERO;
	}

	// The preview view selects the mip itself (one level), so the backend's linear sampler is enough.
	static void BuildPreviewBinding(TextureVulkan* vktex, TextureViewVulkan* View, ImguiTextureBinding& Binding, const TextureWidgetSettings& Settings)
	{
		Binding.PreviewView = VK_NULL_HANDLE;

		const TextureDesc2& Desc = vktex->GetDesc();
		const int ClampedMipLevel = std::clamp(Settings.MipLevel, 0, (int)Desc.Mips - 1);
		const bool bIdentityPreview =
			ClampedMipLevel == 0 &&
			Settings.ShowRed &&
			Settings.ShowGreen &&
			Settings.ShowBlue &&
			Settings.ShowAlpha &&
			!Settings.ForceOpaqueAlpha;

		if (bIdentityPreview)
		{
			Binding.PreviewView = View->_View;
			return;
		}

		VkImageViewCreateInfo ViewInfo{};
		ViewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
		ViewInfo.image = vktex->_Image;
		ViewInfo.viewType = TextureTypeToViewTypeVk(Desc.Type);
		ViewInfo.format = TextureFormatToVK(Desc.Format);

		const bool bAlphaOnly = Settings.ShowAlpha && !Settings.ShowRed && !Settings.ShowGreen && !Settings.ShowBlue;
		if (bAlphaOnly)
		{
			ViewInfo.components.r = VK_COMPONENT_SWIZZLE_A;
			ViewInfo.components.g = VK_COMPONENT_SWIZZLE_A;
			ViewInfo.components.b = VK_COMPONENT_SWIZZLE_A;
			ViewInfo.components.a = Settings.ForceOpaqueAlpha ? VK_COMPONENT_SWIZZLE_ONE : VK_COMPONENT_SWIZZLE_A;
		}
		else
		{
			ViewInfo.components.r = ToChannelSwizzle(Settings.ShowRed, VK_COMPONENT_SWIZZLE_R);
			ViewInfo.components.g = ToChannelSwizzle(Settings.ShowGreen, VK_COMPONENT_SWIZZLE_G);
			ViewInfo.components.b = ToChannelSwizzle(Settings.ShowBlue, VK_COMPONENT_SWIZZLE_B);
			ViewInfo.components.a = Settings.ForceOpaqueAlpha ? VK_COMPONENT_SWIZZLE_ONE : (Settings.ShowAlpha ? VK_COMPONENT_SWIZZLE_A : VK_COMPONENT_SWIZZLE_ONE);
		}

		ViewInfo.subresourceRange.aspectMask = TextureFormatToAspectMaskVk(Desc.Format);
		ViewInfo.subresourceRange.baseMipLevel = ClampedMipLevel;
		ViewInfo.subresourceRange.levelCount = 1;
		ViewInfo.subresourceRange.baseArrayLayer = 0;
		ViewInfo.subresourceRange.layerCount = Desc.ArrayLayers;
		VK_CHECK(vkCreateImageView(GDebugUIDevice->_Device, &ViewInfo, nullptr, &Binding.PreviewView));
	}

	void ReleaseTextureWidget(Texture2* Texture)
	{
		if (Texture == nullptr)
			return;

		auto It = GImguiTexturesMap.find(Texture);
		if (It == GImguiTexturesMap.end())
			return;

		ImguiTextureBinding& Binding = It->second;
		if (Binding.Set != VK_NULL_HANDLE)
		{
			const VkImageView RetiredView = (Binding.PreviewView != Binding.View) ? Binding.PreviewView : VK_NULL_HANDLE;
			RetireImguiTexture(Binding.Set, RetiredView);
		}

		GImguiTexturesMap.erase(It);
	}

	static ImTextureID GetTextureWidgetBinding(Texture2* Texture, const TextureWidgetSettings& Settings, bool ForceInvalidate)
	{
		TextureVulkan* vktex = static_cast<TextureVulkan*>(Texture);
		ImguiTextureBinding& Binding = GImguiTexturesMap[Texture];

		auto* View = static_cast<TextureViewVulkan*>(GDebugUIDevice->GetDefaultTextureView(Texture));

		const bool bDescriptorChanged =
			Binding.Set == VK_NULL_HANDLE ||
			Binding.View != View->_View ||
			Binding.Layout != vktex->GetLayout() ||
			!(Binding.Settings == Settings);

		if (ForceInvalidate || bDescriptorChanged)
		{
			if (Binding.Set != VK_NULL_HANDLE)
			{
				const VkImageView RetiredView = (Binding.PreviewView != Binding.View) ? Binding.PreviewView : VK_NULL_HANDLE;
				RetireImguiTexture(Binding.Set, RetiredView);
			}

			BuildPreviewBinding(vktex, View, Binding, Settings);

			Binding.Set = ImGui_ImplVulkan_AddTexture(
				Binding.PreviewView != VK_NULL_HANDLE ? Binding.PreviewView : View->_View,
				vktex->GetLayout());
			Binding.View = View->_View;
			Binding.Layout = vktex->GetLayout();
			Binding.Settings = Settings;
		}
		return (ImTextureID)Binding.Set;
	}

	ImTextureID GetTextureImageId(Texture2* Texture, const TextureWidgetSettings& Settings)
	{
		return Texture != nullptr ? GetTextureWidgetBinding(Texture, Settings, false) : ImTextureID{};
	}

	void TextureWidget(Texture2* Texture, Vector2 Size, const TextureWidgetSettings& Settings, bool ForceInvalidate)
	{
		if (Texture == nullptr)
		{
			ImGui::Dummy(ImVec2(Size.X, Size.Y));
			return;
		}

		const ImTextureID TextureId = GetTextureWidgetBinding(Texture, Settings, ForceInvalidate);

		const int MipLevel = std::clamp(Settings.MipLevel, 0, (int)Texture->GetDesc().Mips - 1);
		const float Zoom = std::max(0.0625f, Settings.Zoom);
		const ImVec2 ImageSize(
			(float)Math::Max(1u, Texture->GetDesc().Width >> MipLevel) * Zoom,
			(float)Math::Max(1u, Texture->GetDesc().Height >> MipLevel) * Zoom);

		if (Settings.ShowCheckerboard)
		{
			const ImVec2 Start = ImGui::GetCursorScreenPos();
			const ImVec2 End(Start.x + ImageSize.x, Start.y + ImageSize.y);
			ImDrawList* DrawList = ImGui::GetWindowDrawList();
			const int CellSize = 12;
			const ImVec2 ClipMin = ImGui::GetWindowPos();
			const ImVec2 ClipMax(ClipMin.x + ImGui::GetWindowSize().x, ClipMin.y + ImGui::GetWindowSize().y);
			const float VisibleMinX = std::max(Start.x, ClipMin.x);
			const float VisibleMaxX = std::min(End.x, ClipMax.x);
			const float VisibleMinY = std::max(Start.y, ClipMin.y);
			const float VisibleMaxY = std::min(End.y, ClipMax.y);

			if (VisibleMinX < VisibleMaxX && VisibleMinY < VisibleMaxY)
			{
				const int StartXi = (int)floorf(Start.x);
				const int StartYi = (int)floorf(Start.y);
				const int VisibleMinXi = (int)floorf(VisibleMinX);
				const int VisibleMaxXi = (int)ceilf(VisibleMaxX);
				const int VisibleMinYi = (int)floorf(VisibleMinY);
				const int VisibleMaxYi = (int)ceilf(VisibleMaxY);
				const int FirstCellX = StartXi + ((VisibleMinXi - StartXi) / CellSize) * CellSize;
				const int FirstCellY = StartYi + ((VisibleMinYi - StartYi) / CellSize) * CellSize;

				DrawList->PushClipRect(ImVec2(VisibleMinX, VisibleMinY), ImVec2(VisibleMaxX, VisibleMaxY), true);
				for (int Y = FirstCellY; Y < VisibleMaxYi; Y += CellSize)
				{
					for (int X = FirstCellX; X < VisibleMaxXi; X += CellSize)
					{
						const int Cell = (((X - StartXi) / CellSize) + ((Y - StartYi) / CellSize)) & 1;
						const ImU32 Color = Cell ? IM_COL32(74, 74, 74, 255) : IM_COL32(110, 110, 110, 255);
						const int X1 = X;
						const int Y1 = Y;
						const int X2 = std::min(X + CellSize, VisibleMaxXi);
						const int Y2 = std::min(Y + CellSize, VisibleMaxYi);
						DrawList->AddRectFilled(ImVec2((float)X1, (float)Y1), ImVec2((float)X2, (float)Y2), Color);
					}
				}
				DrawList->PopClipRect();
			}
		}

		ImGui::Image(TextureId, ImageSize);
	}

	void TextureWidget(Texture2* Texture, Vector2 Size, bool ForceInvalidate)
	{
		TextureWidgetSettings Settings;
		TextureWidget(Texture, Size, Settings, ForceInvalidate);
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Console

	namespace
	{
		struct HConsoleState
		{
			char Buffer[1024] = {};

			std::vector<std::string> History; // oldest first
			std::string HistoryFile;          // empty without a project
			bool bHistoryLoaded = false;
			int HistoryPos = -1;              // -1: the line being typed
			std::string Draft;                // the line being typed, while going through the history

			std::vector<ConsoleVariableSystem::HConsoleEntry> Suggestions;
			std::string SuggestionsFor;       // the text they are for
			int Selected = -1;                // -1: none (Enter runs the line as typed)
			bool bListOpen = false;           // the list or hint may show: typing opens them, Escape closes them
			bool bShowAll = false;            // Tab on an empty line: every name
			bool bListShown = false;          // this frame, as the callback sees it next frame
			bool bListAbove = false;          // drawn above the line, best match nearest to it
			bool bPopupShown = false;         // the list or the hint
			bool bScrollToSelected = false;
			bool bListChanged = false;

			ImGuiID ActiveId = 0;             // the input that had the keyboard last frame
			ImGuiID RefocusId = 0;            // takes the keyboard back (after Enter, or a click in the list)
			int IgnoreCharsUntilFrame = -1;   // the key that focused the input is not typed
			bool bScrollLogToEnd = false;
		};

		HConsoleState GConsole;
		constexpr size_t ConsoleHistoryMax = 200;
		constexpr int ConsoleListRows = 10;
	}

	static std::string ToLowerAscii(std::string_view Text)
	{
		std::string Result(Text);
		for (char& Char : Result)
			Char = (char)tolower((unsigned char)Char);
		return Result;
	}

	static std::string_view TrimSpaces(std::string_view Text)
	{
		while (!Text.empty() && (Text.front() == ' ' || Text.front() == '\t'))
			Text.remove_prefix(1);
		while (!Text.empty() && (Text.back() == ' ' || Text.back() == '\t'))
			Text.remove_suffix(1);
		return Text;
	}

	// The project's history, loaded again when the project changes
	static void LoadConsoleHistory()
	{
		std::string File;
		if (GCurrentProject != nullptr && !GCurrentProject->BasePath.empty())
			File = (std::filesystem::path(GCurrentProject->BasePath) / "Intermediate" / "ConsoleHistory.txt").string();

		if (GConsole.bHistoryLoaded && File == GConsole.HistoryFile)
			return;

		GConsole.bHistoryLoaded = true;
		GConsole.HistoryFile = File;
		GConsole.History.clear();
		GConsole.HistoryPos = -1;
		if (File.empty())
			return;

		if (FILE* Stream = fopen(File.c_str(), "rb"))
		{
			char Line[1024];
			while (fgets(Line, sizeof(Line), Stream))
			{
				std::string_view Text = Line;
				while (!Text.empty() && (Text.back() == '\n' || Text.back() == '\r'))
					Text.remove_suffix(1);
				if (!Text.empty())
					GConsole.History.emplace_back(Text);
			}
			fclose(Stream);
		}
	}

	static void AddConsoleHistory(const std::string& Line)
	{
		std::vector<std::string>& History = GConsole.History;
		History.erase(std::remove(History.begin(), History.end(), Line), History.end());
		History.push_back(Line);
		if (History.size() > ConsoleHistoryMax)
			History.erase(History.begin(), History.begin() + (History.size() - ConsoleHistoryMax));

		if (GConsole.HistoryFile.empty())
			return;

		std::error_code Error;
		std::filesystem::create_directories(std::filesystem::path(GConsole.HistoryFile).parent_path(), Error);
		if (FILE* Stream = fopen(GConsole.HistoryFile.c_str(), "wb"))
		{
			for (const std::string& Entry : History)
				fprintf(Stream, "%s\n", Entry.c_str());
			fclose(Stream);
		}
	}

	static int ConsoleInputCallback(ImGuiInputTextCallbackData* Data)
	{
		HConsoleState& S = GConsole;
		const auto Replace = [Data](const std::string& Text)
		{
			Data->DeleteChars(0, Data->BufTextLen);
			Data->InsertChars(0, Text.c_str(), Text.c_str() + ImMin(Text.size(), (size_t)Data->BufSize - 1));
			Data->CursorPos = Data->SelectionStart = Data->SelectionEnd = Data->BufTextLen;
		};

		switch (Data->EventFlag)
		{
		case ImGuiInputTextFlags_CallbackCharFilter:
			return (Data->EventChar == '`' || ImGui::GetFrameCount() <= S.IgnoreCharsUntilFrame) ? 1 : 0;

		case ImGuiInputTextFlags_CallbackAlways:
			// Taking the keyboard selects everything: put the cursor at the end instead
			if (Data->EventActivated)
				Data->CursorPos = Data->SelectionStart = Data->SelectionEnd = Data->BufTextLen;
			return 0;

		case ImGuiInputTextFlags_CallbackEdit:
			S.bListOpen = true;
			S.bShowAll = false;
			S.Selected = -1;
			S.HistoryPos = -1;
			return 0;

		case ImGuiInputTextFlags_CallbackCompletion:
			if (S.bListShown && !S.Suggestions.empty())
			{
				const int Index = S.Selected >= 0 && S.Selected < (int)S.Suggestions.size() ? S.Selected : 0;
				Replace(S.Suggestions[Index].Name + " ");
				S.bListOpen = true; // the hint
				S.bShowAll = false;
				S.Selected = -1;
			}
			else if (strchr(Data->Buf, ' ') == nullptr)
			{
				S.bListOpen = true;
				S.bShowAll = Data->BufTextLen == 0;
			}
			return 0;

		case ImGuiInputTextFlags_CallbackHistory:
		{
			const bool bUp = Data->EventKey == ImGuiKey_UpArrow;
			if (S.bListShown && !S.Suggestions.empty())
			{
				// Away from the line goes down the matches
				const bool bAway = bUp == S.bListAbove;
				S.Selected = bAway ? ImMin(S.Selected + 1, (int)S.Suggestions.size() - 1) : ImMax(S.Selected - 1, -1);
				S.bScrollToSelected = true;
				return 0;
			}

			const int Count = (int)S.History.size();
			if (Count == 0)
				return 0;

			if (bUp)
			{
				if (S.HistoryPos == -1)
				{
					S.Draft = Data->Buf;
					S.HistoryPos = Count - 1;
				}
				else if (S.HistoryPos > 0)
					S.HistoryPos--;
				else
					return 0;
			}
			else
			{
				if (S.HistoryPos == -1)
					return 0;
				if (++S.HistoryPos >= Count)
					S.HistoryPos = -1;
			}

			Replace(S.HistoryPos == -1 ? S.Draft : S.History[S.HistoryPos]);
			S.bListOpen = false;
			return 0;
		}

		default:
			return 0;
		}
	}

	// The name, its part that matches drawn in Match
	static void DrawMatchedText(ImDrawList* Draw, ImVec2 Pos, const std::string& Text, const std::string& LowerMatch, ImU32 Colour, ImU32 Match)
	{
		const size_t At = LowerMatch.empty() ? std::string::npos : ToLowerAscii(Text).find(LowerMatch);
		if (At == std::string::npos)
		{
			Draw->AddText(Pos, Colour, Text.c_str());
			return;
		}

		const char* Begin = Text.c_str();
		const char* MatchBegin = Begin + At;
		const char* MatchEnd = MatchBegin + LowerMatch.size();
		Draw->AddText(Pos, Colour, Begin, MatchBegin);
		Pos.x += ImGui::CalcTextSize(Begin, MatchBegin).x;
		Draw->AddText(Pos, Match, MatchBegin, MatchEnd);
		Pos.x += ImGui::CalcTextSize(MatchBegin, MatchEnd).x;
		Draw->AddText(Pos, Colour, MatchEnd);
	}

	static constexpr ImGuiWindowFlags ConsolePopupFlags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove
		| ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoDocking;

	// Below the line, or above it when there is more room there. Height: the popup's.
	static bool PlaceConsolePopup(const ImVec2& Min, const ImVec2& Max, float Width, float Height)
	{
		const ImGuiViewport* Viewport = ImGui::GetMainViewport();
		const float Below = Viewport->WorkPos.y + Viewport->WorkSize.y - Max.y;
		const float Above = Min.y - Viewport->WorkPos.y;
		const bool bAbove = Below < Height + 4.0f && Above > Below;

		Width = ImMin(Width, Viewport->WorkPos.x + Viewport->WorkSize.x - Min.x);
		ImGui::SetNextWindowPos(ImVec2(Min.x, bAbove ? Min.y - 2.0f : Max.y + 2.0f), ImGuiCond_Always, ImVec2(0.0f, bAbove ? 1.0f : 0.0f));
		ImGui::SetNextWindowSize(ImVec2(Width, Height));
		return bAbove;
	}

	static void PushConsolePopupStyle()
	{
		const HTheme& Theme = GetTheme();
		ImGui::PushStyleColor(ImGuiCol_WindowBg, Theme.Popup);
		ImGui::PushStyleColor(ImGuiCol_Border, Theme.PopupBorder);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 4.0f));
		ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, 0.0f));
	}

	static void PopConsolePopupStyle()
	{
		ImGui::PopStyleVar(3);
		ImGui::PopStyleColor(2);
	}

	// The matches: name, value (or a command's arguments), description. Returns the one clicked, or -1.
	static int DrawConsoleList(const ImVec2& Min, const ImVec2& Max)
	{
		HConsoleState& S = GConsole;
		const HTheme& Theme = GetTheme();
		const std::string LowerMatch = ToLowerAscii(TrimSpaces(S.Buffer));
		const int Count = (int)S.Suggestions.size();

		ImGui::PushFont(GetFont(EFont::Mono), 0.0f);
		const float RowHeight = ImGui::GetTextLineHeight() + 6.0f;
		const float Width = ImMax(Max.x - Min.x, 520.0f);

		float NameWidth = 0.0f, ValueWidth = 0.0f;
		for (const ConsoleVariableSystem::HConsoleEntry& Entry : S.Suggestions)
		{
			NameWidth = ImMax(NameWidth, ImGui::CalcTextSize(Entry.Name.c_str()).x);
			ValueWidth = ImMax(ValueWidth, ImGui::CalcTextSize(Entry.bCommand ? Entry.Usage.c_str() : Entry.Value.c_str()).x);
		}
		NameWidth = ImMin(NameWidth, Width * 0.45f);
		ValueWidth = ImMin(ValueWidth, Width * 0.25f);

		const float Height = ImMin(Count, ConsoleListRows) * RowHeight + 8.0f;
		S.bListAbove = PlaceConsolePopup(Min, Max, Width, Height);

		int Clicked = -1;
		PushConsolePopupStyle();
		ImGui::PushStyleColor(ImGuiCol_Header, Theme.AccentSoft);
		if (ImGui::Begin("##ConsoleList", nullptr, ConsolePopupFlags))
		{
			ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
			ImDrawList* Draw = ImGui::GetWindowDrawList();
			const float RowWidth = ImGui::GetContentRegionAvail().x;

			for (int Row = 0; Row < Count; Row++)
			{
				// Above the line, the best match is nearest to it
				const int Index = S.bListAbove ? Count - 1 - Row : Row;
				const ConsoleVariableSystem::HConsoleEntry& Entry = S.Suggestions[Index];

				ImGui::PushID(Index);
				ImGui::Selectable("##Match", Index == S.Selected, ImGuiSelectableFlags_None, ImVec2(RowWidth, RowHeight));
				if (ImGui::IsItemHovered() && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
					Clicked = Index;
				if (Index == S.Selected && S.bScrollToSelected)
					ImGui::SetScrollHereY(0.5f);
				ImGui::PopID();

				const ImVec2 RowMin = ImGui::GetItemRectMin();
				const ImVec2 RowMax = ImGui::GetItemRectMax();
				const float Y = RowMin.y + 3.0f;
				const float NameX = RowMin.x + 10.0f;
				const float ValueX = NameX + NameWidth + 16.0f;
				const float DescriptionX = ValueX + ValueWidth + 16.0f;

				Draw->PushClipRect(ImVec2(NameX, RowMin.y), ImVec2(ValueX - 8.0f, RowMax.y), true);
				DrawMatchedText(Draw, ImVec2(NameX, Y), Entry.Name, LowerMatch, ImGui::GetColorU32(Theme.Text), ImGui::GetColorU32(Theme.Accent));
				Draw->PopClipRect();

				Draw->PushClipRect(ImVec2(ValueX, RowMin.y), ImVec2(DescriptionX - 8.0f, RowMax.y), true);
				if (Entry.bCommand)
					Draw->AddText(ImVec2(ValueX, Y), ImGui::GetColorU32(Theme.TextFaint), Entry.Usage.c_str());
				else
					Draw->AddText(ImVec2(ValueX, Y), ImGui::GetColorU32(Entry.bChanged ? Theme.Accent : Theme.TextDim), Entry.Value.c_str());
				Draw->PopClipRect();

				ImGui::PushFont(GetFont(EFont::Regular), 0.0f);
				Draw->PushClipRect(ImVec2(DescriptionX, RowMin.y), ImVec2(RowMax.x - 8.0f, RowMax.y), true);
				const float DescriptionY = IM_TRUNC((RowMin.y + RowMax.y - ImGui::GetTextLineHeight()) * 0.5f);
				Draw->AddText(ImVec2(DescriptionX, DescriptionY), ImGui::GetColorU32(Theme.TextFaint), Entry.bCommand ? ("command: " + Entry.Description).c_str() : Entry.Description.c_str());
				Draw->PopClipRect();
				ImGui::PopFont();
			}

			if (S.bListAbove && S.bListChanged && S.Selected < 0)
				ImGui::SetScrollHereY(1.0f);
		}
		ImGui::End();
		ImGui::PopStyleColor();
		PopConsolePopupStyle();
		ImGui::PopFont();

		S.bScrollToSelected = false;
		S.bListChanged = false;
		return Clicked;
	}

	// What the name before the arguments is: "r.Shadows bool = 1 (default 0)" and its description
	static void DrawConsoleHint(const ConsoleVariableSystem::HConsoleEntry& Entry, const ImVec2& Min, const ImVec2& Max)
	{
		const HTheme& Theme = GetTheme();
		ImGui::PushFont(GetFont(EFont::Mono), 0.0f);
		const float LineHeight = ImGui::GetTextLineHeight();
		const float Width = ImMax(Max.x - Min.x, 520.0f);
		PlaceConsolePopup(Min, Max, Width, LineHeight * 2.0f + 16.0f);

		PushConsolePopupStyle();
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10.0f, 6.0f));
		ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, 2.0f));
		if (ImGui::Begin("##ConsoleHint", nullptr, ConsolePopupFlags | ImGuiWindowFlags_NoInputs))
		{
			ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
			ImGui::TextUnformatted(Entry.Name.c_str());
			ImGui::SameLine(0.0f, 0.0f);
			if (Entry.bCommand)
			{
				ImGui::TextColored(Theme.TextDim, " %s", Entry.Usage.c_str());
			}
			else
			{
				ImGui::TextColored(Theme.TextFaint, " %s = ", Entry.Type.c_str());
				ImGui::SameLine(0.0f, 0.0f);
				ImGui::TextColored(Entry.bChanged ? Theme.Accent : Theme.TextDim, "%s", Entry.Value.c_str());
				if (Entry.bChanged)
				{
					ImGui::SameLine(0.0f, 0.0f);
					ImGui::TextColored(Theme.TextFaint, " (default %s)", Entry.Default.c_str());
				}
			}

			ImGui::PushFont(GetFont(EFont::Regular), 0.0f);
			ImGui::PushStyleColor(ImGuiCol_Text, Theme.TextDim);
			ImGui::TextUnformatted(Entry.Description.empty() ? "No description" : Entry.Description.c_str());
			ImGui::PopStyleColor();
			ImGui::PopFont();
		}
		ImGui::End();
		ImGui::PopStyleVar(2);
		PopConsolePopupStyle();
		ImGui::PopFont();
	}

	// bIgnoreKey: the key that asked for the keyboard is not typed
	static EConsoleInput ConsoleInputImpl(const char* Id, float Width, bool bFocus, bool bIgnoreKey)
	{
		HConsoleState& S = GConsole;
		LoadConsoleHistory();

		const ImGuiID InputId = ImGui::GetID(Id);
		const bool bWasActive = S.ActiveId == InputId;
		const bool bActive = ImGui::GetActiveID() == InputId;
		EConsoleInput Result = EConsoleInput::None;

		// Escape closes the list or hint first, and the line keeps its text
		if (bActive && ImGui::IsKeyPressed(ImGuiKey_Escape, false))
		{
			if (S.bPopupShown)
			{
				S.bListOpen = false;
				S.Selected = -1;
				ImGui::SetKeyOwner(ImGuiKey_Escape, ImGui::GetID("##ConsoleEscape"), ImGuiInputFlags_LockThisFrame);
			}
			else
			{
				Result = EConsoleInput::Cancelled;
			}
		}

		if (bIgnoreKey)
			S.IgnoreCharsUntilFrame = ImGui::GetFrameCount() + 2;
		if ((bFocus || S.RefocusId == InputId) && !bActive)
			ImGui::SetKeyboardFocusHere();
		if (S.RefocusId == InputId)
			S.RefocusId = 0;

		ImGui::SetNextItemWidth(Width > 0.0f ? Width : -FLT_MIN);
		const ImGuiInputTextFlags Flags = ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_EscapeClearsAll
			| ImGuiInputTextFlags_CallbackCompletion | ImGuiInputTextFlags_CallbackHistory | ImGuiInputTextFlags_CallbackEdit
			| ImGuiInputTextFlags_CallbackAlways | ImGuiInputTextFlags_CallbackCharFilter;
		const bool bEnter = ImGui::InputTextWithHint(Id, "Command or variable (Tab completes, ` focuses)", S.Buffer, sizeof(S.Buffer), Flags, ConsoleInputCallback);
		const ImVec2 Min = ImGui::GetItemRectMin();
		const ImVec2 Max = ImGui::GetItemRectMax();
		const bool bNowActive = ImGui::IsItemActive();

		if (bEnter)
		{
			// A match chosen with the arrows is what runs
			if (S.bListShown && S.Selected >= 0 && S.Selected < (int)S.Suggestions.size())
				snprintf(S.Buffer, sizeof(S.Buffer), "%s", S.Suggestions[S.Selected].Name.c_str());

			const std::string Line(TrimSpaces(S.Buffer));
			S.Buffer[0] = '\0';
			S.bListOpen = false;
			S.bShowAll = false;
			S.Selected = -1;
			S.HistoryPos = -1;
			S.Draft.clear();
			S.RefocusId = InputId;

			if (!Line.empty())
			{
				AddConsoleHistory(Line);
				ConsoleVariableSystem::Execute(Line.c_str());
				S.bScrollLogToEnd = true;
				Result = EConsoleInput::Ran;
			}
		}

		// The list while typing a name, the hint after it. Also the frame the line lost the keyboard,
		// as a click in the list takes it.
		S.bListShown = false;
		S.bPopupShown = false;
		if ((bNowActive || bWasActive) && S.bListOpen)
		{
			// Leading spaces only: a space after the name means it is complete
			std::string_view Text = S.Buffer;
			while (!Text.empty() && (Text.front() == ' ' || Text.front() == '\t'))
				Text.remove_prefix(1);
			const size_t Space = Text.find_first_of(" \t");
			if (Space == std::string_view::npos && (!Text.empty() || S.bShowAll))
			{
				S.Suggestions = ConsoleVariableSystem::GetCompletions(std::string(Text).c_str());
				if (Text != S.SuggestionsFor)
				{
					S.SuggestionsFor = Text;
					S.Selected = -1;
					S.bListChanged = true;
				}
				S.Selected = ImMin(S.Selected, (int)S.Suggestions.size() - 1);

				if (!S.Suggestions.empty())
				{
					S.bListShown = S.bPopupShown = true;
					const int Clicked = DrawConsoleList(Min, Max);
					if (Clicked >= 0)
					{
						snprintf(S.Buffer, sizeof(S.Buffer), "%s ", S.Suggestions[Clicked].Name.c_str());
						S.Selected = -1;
						S.bShowAll = false;
						S.RefocusId = InputId;
					}
				}
			}
			else if (Space != std::string_view::npos)
			{
				if (const auto Entry = ConsoleVariableSystem::FindEntry(std::string(Text.substr(0, Space)).c_str()))
				{
					S.bPopupShown = true;
					DrawConsoleHint(*Entry, Min, Max);
				}
			}
		}

		if (bNowActive)
			S.ActiveId = InputId;
		else if (S.ActiveId == InputId)
			S.ActiveId = 0;

		return Result;
	}

	EConsoleInput ConsoleInput(const char* Id, float Width, bool bFocus)
	{
		return ConsoleInputImpl(Id, Width, bFocus, bFocus);
	}

	bool IsConsoleInputActive()
	{
		return GConsole.ActiveId != 0;
	}

	static ImVec4 GetConsoleLogColour(Log::Type Type)
	{
		const HTheme& Theme = GetTheme();
		switch (Type)
		{
		case Log::Type_Initialization: return Theme.TextFaint;
		case Log::Type_Success:        return Theme.Success;
		case Log::Type_Warning:        return Theme.Warning;
		case Log::Type_Error:          return Theme.Error;
		case Log::Type_Fatal:          return Theme.Error;
		case Log::Type_Command:        return Theme.Accent;
		default:                       return Theme.Text;
		}
	}

	// The log, a line of text per row
	static void DrawConsoleLog()
	{
		struct HLine
		{
			Log::Type Type;
			std::string Text;
		};
		static std::vector<HLine> Lines;
		static size_t LinesFrom = 0; // log entries split into Lines

		const std::vector<Log::Msg>& Entries = Log::GetData();
		if (Entries.size() < LinesFrom) // cleared
		{
			Lines.clear();
			LinesFrom = 0;
		}
		for (; LinesFrom < Entries.size(); LinesFrom++)
		{
			const Log::Msg& Entry = Entries[LinesFrom];
			std::string_view Text = Entry.text;
			bool bFirst = true;
			while (true)
			{
				const size_t End = Text.find('\n');
				std::string Line(Text.substr(0, End));
				if (bFirst && Entry.type == Log::Type_Command)
					Line = "> " + Line;
				Lines.push_back(HLine{ Entry.type, std::move(Line) });
				bFirst = false;
				if (End == std::string_view::npos)
					break;
				Text.remove_prefix(End + 1);
			}
		}

		const bool bAtEnd = ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 1.0f;
		ImGuiListClipper Clipper;
		Clipper.Begin((int)Lines.size());
		while (Clipper.Step())
		{
			for (int Index = Clipper.DisplayStart; Index < Clipper.DisplayEnd; Index++)
			{
				ImGui::PushStyleColor(ImGuiCol_Text, GetConsoleLogColour(Lines[Index].Type));
				ImGui::TextUnformatted(Lines[Index].Text.c_str());
				ImGui::PopStyleColor();
			}
		}
		Clipper.End();

		if (bAtEnd || GConsole.bScrollLogToEnd)
			ImGui::SetScrollHereY(1.0f);
		GConsole.bScrollLogToEnd = false;
	}

	EConsoleInput DropDownConsole(bool bOpen, float DeltaTime)
	{
		static float Amount = 0.0f;
		static bool bWasOpen = false;
		static ImGuiID InputId = 0;

		const bool bOpened = bOpen && !bWasOpen;
		if (!bOpen && bWasOpen && InputId != 0 && ImGui::GetActiveID() == InputId)
			ImGui::ClearActiveID();
		bWasOpen = bOpen;

		constexpr float SlideTime = 0.15f;
		Amount = ImClamp(Amount + (bOpen ? DeltaTime : -DeltaTime) / SlideTime, 0.0f, 1.0f);
		if (Amount <= 0.0f)
			return EConsoleInput::None;

		const HTheme& Theme = GetTheme();
		const ImGuiViewport* Viewport = ImGui::GetMainViewport();
		const float Eased = 1.0f - (1.0f - Amount) * (1.0f - Amount) * (1.0f - Amount);
		const float Height = IM_TRUNC(ImMax(Viewport->Size.y * 0.4f, 180.0f));

		ImGui::SetNextWindowPos(ImVec2(Viewport->Pos.x, Viewport->Pos.y - Height * (1.0f - Eased)));
		ImGui::SetNextWindowSize(ImVec2(Viewport->Size.x, Height));
		ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(Theme.Background.x, Theme.Background.y, Theme.Background.z, 0.97f));
		ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10.0f, 8.0f));

		EConsoleInput Result = EConsoleInput::None;
		const ImGuiWindowFlags Flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings
			| ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoNav;
		if (ImGui::Begin("##DropDownConsole", nullptr, Flags))
		{
			ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());

			const float InputHeight = ImGui::GetFrameHeight();
			ImGui::PushFont(GetFont(EFont::Mono), 0.0f);
			ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
			if (ImGui::BeginChild("##ConsoleLog", ImVec2(0.0f, -(InputHeight + ImGui::GetStyle().ItemSpacing.y)), ImGuiChildFlags_None, ImGuiWindowFlags_HorizontalScrollbar))
				DrawConsoleLog();
			ImGui::EndChild();
			ImGui::PopStyleColor();

			// The line keeps the keyboard while open: back after a click on the log
			const bool bKeepFocus = bOpen && !ImGui::IsAnyItemActive() && !ImGui::IsMouseDown(ImGuiMouseButton_Left);
			InputId = ImGui::GetID("##DropDownConsoleInput");
			Result = ConsoleInputImpl("##DropDownConsoleInput", 0.0f, bOpened || bKeepFocus, bOpened);
			ImGui::PopFont();

			const ImVec2 WindowMin = ImGui::GetWindowPos();
			const ImVec2 WindowMax = ImVec2(WindowMin.x + ImGui::GetWindowWidth(), WindowMin.y + ImGui::GetWindowHeight());
			ImGui::GetWindowDrawList()->AddLine(ImVec2(WindowMin.x, WindowMax.y - 1.0f), ImVec2(WindowMax.x, WindowMax.y - 1.0f), ImGui::GetColorU32(Theme.Accent), 2.0f);
		}
		ImGui::End();
		ImGui::PopStyleVar(3);
		ImGui::PopStyleColor();

		return Result;
	}


}
