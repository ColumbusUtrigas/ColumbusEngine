#include "Editor/AssetEditors.h"
#include "Editor/EditorShell.h"

#include "Animation/AnimationAsset.h"
#include "Common/Image/Image.h"
#include "Core/Serialisation.h"
#include "Editor/CommonUI.h"
#include "Editor/EditorPanels.h"
#include "Graphics/BLASSystem.h"
#include "Graphics/UIIcons.h"
#include "Graphics/DebugUI.h"
#include "Graphics/GPUResources.h"
#include "Scene/LightmapUVs.h"
#include "Scene/MeshAsset.h"
#include "Scene/Project.h"
#include "Scene/TextureAsset.h"
#include "System/Log.h"

#include "Lib/nativefiledialog/src/include/nfd.h"

#include <algorithm>
#include <cfloat>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <memory>
#include <unordered_map>

namespace Columbus
{

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Texture editor

	struct HRetiredEditorTexture
	{
		Texture2* Texture = nullptr;
		int FramesLeft = MaxFramesInFlight;
	};

	static std::vector<HRetiredEditorTexture> GRetiredTextureEditorTextures;

	void DestroyTextureEditorTexture(HTextureEditorState& TextureState, SPtr<DeviceVulkan> Device)
	{
		if (TextureState.PreviewTexture != nullptr)
		{
			DebugUI::ReleaseTextureWidget(TextureState.PreviewTexture);
			Device->DestroyTexture(TextureState.PreviewTexture);
			delete TextureState.PreviewTexture;
			TextureState.PreviewTexture = nullptr;
		}

		if (TextureState.CurrentTexture != nullptr)
		{
			DebugUI::ReleaseTextureWidget(TextureState.CurrentTexture);
			Device->DestroyTexture(TextureState.CurrentTexture);
			delete TextureState.CurrentTexture;
			TextureState.CurrentTexture = nullptr;
		}
	}

	static TextureFormat TextureEditorParseFormatName(const std::string& FriendlyName)
	{
		for (int i = 0; i <= (int)TextureFormat::Unknown; i++)
		{
			const TextureFormat Format = (TextureFormat)i;
			if (FriendlyName == TextureFormatGetInfo(Format).FriendlyName)
				return Format;
		}

		return TextureFormat::Unknown;
	}

	static ImageType TextureEditorParseImageTypeName(const std::string& TypeName)
	{
		if (TypeName == "Image3D") return ImageType::Image3D;
		if (TypeName == "ImageCube") return ImageType::ImageCube;
		if (TypeName == "Image2DArray") return ImageType::Image2DArray;
		return ImageType::Image2D;
	}

	static void TextureEditorSetImageView(Image& Img, const TextureStoredPixels& Stored)
	{
		Img.Width = (u32)Stored.Width;
		Img.Height = (u32)Stored.Height;
		Img.Depth = (u32)Stored.Depth;
		Img.MipMaps = (u32)Stored.Mips;
		Img.Format = TextureEditorParseFormatName(Stored.Format);
		Img.Type = TextureEditorParseImageTypeName(Stored.Type);
		Img.Exist = !Stored.Pixels.Empty();
		Img.Size = Stored.Pixels.Size();
		Img.Data = const_cast<u8*>(Stored.Pixels.Data());
	}

	static Texture2* BuildTextureEditorPreviewTexture(SPtr<DeviceVulkan> Device, const Texture2& Texture)
	{
		if (Texture.ImportSettings.Compression != CompressionMode::BC5 || Texture.ImportSettings.MipGen != MipGenMode::NormalMap)
			return nullptr;

		if (Texture.Cooked.Pixels.Empty())
			return nullptr;

		Image CookedImage;
		TextureEditorSetImageView(CookedImage, Texture.Cooked);
		if (CookedImage.Format != TextureFormat::BC5)
		{
			CookedImage.Data = nullptr;
			return nullptr;
		}

		Image DecodedImage;
		if (!ImageCompression::DecompressImage(CookedImage, DecodedImage))
		{
			CookedImage.Data = nullptr;
			return nullptr;
		}

		Image PreviewImage;
		PreviewImage.AllocImage(DecodedImage.Width, DecodedImage.Height, DecodedImage.Depth, DecodedImage.MipMaps, TextureFormat::RGBA8, DecodedImage.Type);

		const u32 LayerCount = DecodedImage.Type == ImageType::ImageCube ? 6u : 1u;
		for (u32 Layer = 0; Layer < LayerCount; Layer++)
		{
			for (u32 Mip = 0; Mip < DecodedImage.MipMaps; Mip++)
			{
				const ImageMip SrcMip = DecodedImage.GetMip(Mip, Layer);
				const ImageMip DstMip = PreviewImage.GetMip(Mip, Layer);
				const u64 PixelCount = (u64)SrcMip.Width * (u64)SrcMip.Height * (u64)Math::Max(1u, SrcMip.Depth);

				for (u64 Pixel = 0; Pixel < PixelCount; Pixel++)
				{
					const u8* Src = SrcMip.Data + Pixel * 4;
					u8* Dst = DstMip.Data + Pixel * 4;

					const float Nx = ((float)Src[0] / 255.0f) * 2.0f - 1.0f;
					const float Ny = ((float)Src[1] / 255.0f) * 2.0f - 1.0f;
					const float Nz = sqrtf(std::max(0.0f, 1.0f - Nx * Nx - Ny * Ny));

					Dst[0] = Src[0];
					Dst[1] = Src[1];
					Dst[2] = (u8)std::clamp((int)roundf((Nz * 0.5f + 0.5f) * 255.0f), 0, 255);
					Dst[3] = 255;
				}
			}
		}

		Texture2* PreviewTexture = Device->CreateTexture(PreviewImage);
		if (PreviewTexture != nullptr)
		{
			Device->SetDebugName(PreviewTexture, "BC5NormalPreview");
		}

		CookedImage.Data = nullptr;
		return PreviewTexture;
	}

	static void RetireTextureEditorTexture(Texture2* Texture)
	{
		if (Texture == nullptr)
			return;

		DebugUI::ReleaseTextureWidget(Texture);
		GRetiredTextureEditorTextures.push_back({ Texture, MaxFramesInFlight });
	}

	void FlushRetiredTextureEditorTextures(SPtr<DeviceVulkan> Device, bool bForce)
	{
		for (size_t Index = 0; Index < GRetiredTextureEditorTextures.size();)
		{
			HRetiredEditorTexture& Retired = GRetiredTextureEditorTextures[Index];
			if (bForce)
			{
				Retired.FramesLeft = 0;
			}
			else
			{
				Retired.FramesLeft--;
			}

			if (Retired.FramesLeft <= 0)
			{
				Device->DestroyTexture(Retired.Texture);
				delete Retired.Texture;
				GRetiredTextureEditorTextures.erase(GRetiredTextureEditorTextures.begin() + Index);
			}
			else
			{
				Index++;
			}
		}
	}

	static void ReplaceTextureEditorTexture(HTextureEditorState& TextureState, SPtr<DeviceVulkan> Device, Texture2* NewTexture)
	{
		if (TextureState.PreviewTexture != nullptr)
		{
			RetireTextureEditorTexture(TextureState.PreviewTexture);
			TextureState.PreviewTexture = nullptr;
		}

		if (TextureState.CurrentTexture != nullptr)
		{
			RetireTextureEditorTexture(TextureState.CurrentTexture);
		}
		TextureState.CurrentTexture = NewTexture;

		if (TextureState.CurrentTexture != nullptr)
		{
			TextureState.PreviewTexture = BuildTextureEditorPreviewTexture(Device, *TextureState.CurrentTexture);
		}
	}

	static void RefreshEditedTexture(HTextureEditorState& TextureState, SPtr<DeviceVulkan> Device)
	{
		if (TextureState.CurrentTexture == nullptr)
			return;

		Texture2* RebuiltTexture = RebuildTextureAssetForEditor(Device, *TextureState.CurrentTexture);
		if (RebuiltTexture == nullptr)
			return;

		ReplaceTextureEditorTexture(TextureState, Device, RebuiltTexture);
	}

	static bool DrawTextureChannelButton(const char* Label, bool bEnabled, const ImVec4& ActiveColor)
	{
		const DebugUI::HTheme& Theme = DebugUI::GetTheme();
		const ImVec4 Fill = bEnabled ? DebugUI::MixColour(Theme.Field, ActiveColor, 0.55f) : Theme.Field;
		ImGui::PushStyleColor(ImGuiCol_Button, Fill);
		ImGui::PushStyleColor(ImGuiCol_ButtonHovered, DebugUI::MixColour(Fill, Theme.Text, 0.12f));
		ImGui::PushStyleColor(ImGuiCol_ButtonActive, DebugUI::MixColour(Fill, Theme.Text, 0.2f));
		ImGui::PushStyleColor(ImGuiCol_Text, bEnabled ? Theme.Text : Theme.TextFaint);
		const float Size = ImGui::GetFrameHeight();
		const bool Pressed = ImGui::Button(Label, ImVec2(Size, Size));
		ImGui::PopStyleColor(4);
		return Pressed;
	}

	static float GetTexturePreviewFitZoom(Texture2* Texture, int MipLevel, const ImVec2& AvailableSize)
	{
		if (Texture == nullptr)
			return 1.0f;

		const int ClampedMip = std::clamp(MipLevel, 0, (int)Texture->GetDesc().Mips - 1);
		const float MipWidth = (float)Math::Max(1u, Texture->GetDesc().Width >> ClampedMip);
		const float MipHeight = (float)Math::Max(1u, Texture->GetDesc().Height >> ClampedMip);
		const float FitX = AvailableSize.x / std::max(MipWidth, 1.0f);
		const float FitY = AvailableSize.y / std::max(MipHeight, 1.0f);
		return std::max(0.0625f, std::min(FitX, FitY));
	}

	static constexpr float TexturePreviewMinZoom = 0.0625f;
	static constexpr float TexturePreviewMaxZoom = 4096.0f;

	void DrawTextureWorkspace(EngineWorld& World, HTextureEditorState& TextureState, const HDocumentHost<HTextureEditorState>& Host)
	{
		std::filesystem::path DefaultPath = std::filesystem::path(GCurrentProject->BasePath + "/Data/Textures/");
		std::filesystem::create_directories(DefaultPath);
		if (TextureState.PendingRefresh)
		{
			RefreshEditedTexture(TextureState, World.Device);
			TextureState.PendingRefresh = false;
		}

		ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f, 6.0f));
		if (ImGui::Button(ICON_IMPORT " Import"))
		{
			char* Path = nullptr;
			std::filesystem::path SourceDefaultPath = std::filesystem::path(GCurrentProject->BasePath) / "DataSrc";
			nfdresult_t Result = NFD_OpenDialog("dds,png,jpg,jpeg,exr,hdr,tiff,tga,bmp", SourceDefaultPath.make_preferred().string().c_str(), &Path);
			if (Result == NFD_OKAY)
			{
				Texture2* ImportedTexture = ImportTextureAssetFromSource(World.Device, Path);
				if (ImportedTexture != nullptr)
				{
					HTextureEditorState& Document = Host.Create();
					ReplaceTextureEditorTexture(Document, World.Device, ImportedTexture);
					Document.CurrentPath.clear();
				}
			}
		}
		ImGui::SameLine();
		if (ImGui::Button(ICON_FOLDER_OPEN " Open"))
		{
			char* Path = nullptr;
			nfdresult_t Result = NFD_OpenDialog("cas", DefaultPath.make_preferred().string().c_str(), &Path);
			if (Result == NFD_OKAY)
			{
				const std::string RelativePath = AssetSystem::Get().MakePathRelativeToBakedFolder(Path);
				if (Host.Find(RelativePath) == nullptr)
				{
					Texture2* LoadedTexture = LoadTextureAssetForEditing(World.Device, Path);
					if (LoadedTexture != nullptr)
					{
						HTextureEditorState& Document = Host.Create();
						ReplaceTextureEditorTexture(Document, World.Device, LoadedTexture);
						Document.CurrentPath = RelativePath;
					}
				}
			}
		}
		ImGui::SameLine();
		if (ImGui::Button(ICON_SAVE " Save") && TextureState.CurrentTexture != nullptr)
		{
			std::filesystem::path SavePath;
			if (!TextureState.CurrentPath.empty())
			{
				SavePath = std::filesystem::path(GCurrentProject->DataPath) / TextureState.CurrentPath;
			}
			else
			{
				char* Path = nullptr;
				nfdresult_t Result = NFD_SaveDialog("cas", DefaultPath.make_preferred().string().c_str(), &Path);
				if (Result == NFD_OKAY)
				{
					SavePath = Path;
					if (SavePath.extension() != ".cas")
						SavePath += ".cas";
				}
			}

			if (!SavePath.empty())
			{
				std::filesystem::create_directories(SavePath.parent_path());
				if (SaveTextureAssetToFile(*TextureState.CurrentTexture, SavePath.string().c_str()))
				{
					TextureState.CurrentPath = AssetSystem::Get().MakePathRelativeToBakedFolder(SavePath.string());
					AssetSystem::Get().ReloadAsset(TextureState.CurrentPath);
				}
			}
		}
		ImGui::PopStyleVar();

		ImGui::Spacing();
		const ImVec2 WorkspaceSize = ImGui::GetContentRegionAvail();
		if (ImGui::BeginChild("TextureWorkspaceRoot", WorkspaceSize, false, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse))
		{
			if (ImGui::BeginTable("TextureWorkspaceLayout", 2, ImGuiTableFlags_Resizable | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_BordersInnerV, ImGui::GetContentRegionAvail()))
			{
				ImGui::TableSetupColumn("PreviewColumn", ImGuiTableColumnFlags_WidthStretch, 1.15f);
				ImGui::TableSetupColumn("PropertiesColumn", ImGuiTableColumnFlags_WidthStretch, 1.0f);
				ImGui::TableNextRow();

				ImGui::TableSetColumnIndex(0);
				if (BeginPreviewPanel("TexturePreviewPanel"))
				{
					const ImVec2 PreviewArea = ImGui::GetContentRegionAvail();
					if (TextureState.CurrentTexture != nullptr)
					{
						Texture2* DisplayTexture = TextureState.PreviewTexture ? TextureState.PreviewTexture : TextureState.CurrentTexture;
						const float FitZoom = GetTexturePreviewFitZoom(DisplayTexture, TextureState.PreviewMip, PreviewArea);
						TextureState.PreviewFitZoom = FitZoom;
						if (TextureState.PreviewAutoFit)
							TextureState.PreviewZoom = FitZoom;

						if (ImGui::BeginChild("TexturePreviewImageArea", PreviewArea, false, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse))
						{
							const ImVec2 WindowPos = ImGui::GetWindowPos();
							const ImVec2 ContentMin = ImGui::GetWindowContentRegionMin();
							const ImVec2 ChildOrigin(WindowPos.x + ContentMin.x, WindowPos.y + ContentMin.y);
							const ImVec2 ChildSize = ImGui::GetContentRegionAvail();
							const float PreviousDrawZoom = TextureState.PreviewHasLastDrawZoom ? TextureState.PreviewLastDrawZoom : (TextureState.PreviewAutoFit ? FitZoom : TextureState.PreviewZoom);
							bool bZoomHandledThisFrame = false;
							float EffectiveZoom = TextureState.PreviewAutoFit ? FitZoom : TextureState.PreviewZoom;
							float ImageWidth = (float)Math::Max(1u, DisplayTexture->GetDesc().Width >> TextureState.PreviewMip) * EffectiveZoom;
							float ImageHeight = (float)Math::Max(1u, DisplayTexture->GetDesc().Height >> TextureState.PreviewMip) * EffectiveZoom;

							if (TextureState.PreviewAutoFit)
							{
								TextureState.PreviewPan = Vector2(
									(ChildSize.x - ImageWidth) * 0.5f,
									(ChildSize.y - ImageHeight) * 0.5f);
							}

							if (ImGui::IsWindowHovered() && !ImGui::GetIO().KeyCtrl)
							{
								const float Wheel = ImGui::GetIO().MouseWheel;
								if (Wheel != 0.0f)
								{
									const float BaseZoom = TextureState.PreviewAutoFit ? FitZoom : TextureState.PreviewZoom;
									const ImVec2 MousePos = ImGui::GetIO().MousePos;
									const float LocalMouseX = MousePos.x - ChildOrigin.x;
									const float LocalMouseY = MousePos.y - ChildOrigin.y;
									const float OldPanX = TextureState.PreviewPan.X;
									const float OldPanY = TextureState.PreviewPan.Y;
									TextureState.PreviewAutoFit = false;
									const float ZoomScale = Wheel > 0.0f ? 1.2f : (1.0f / 1.2f);
									const float NewZoom = std::clamp(BaseZoom * ZoomScale, TexturePreviewMinZoom, TexturePreviewMaxZoom);
									const float ZoomRatio = NewZoom / std::max(BaseZoom, 0.0001f);
									TextureState.PreviewZoom = NewZoom;
									TextureState.PreviewPan.X = LocalMouseX - (LocalMouseX - OldPanX) * ZoomRatio;
									TextureState.PreviewPan.Y = LocalMouseY - (LocalMouseY - OldPanY) * ZoomRatio;
									bZoomHandledThisFrame = true;
									EffectiveZoom = TextureState.PreviewZoom;
									ImageWidth = (float)Math::Max(1u, DisplayTexture->GetDesc().Width >> TextureState.PreviewMip) * EffectiveZoom;
									ImageHeight = (float)Math::Max(1u, DisplayTexture->GetDesc().Height >> TextureState.PreviewMip) * EffectiveZoom;
								}

								if (!TextureState.PreviewAutoFit && (ImGui::IsMouseDragging(ImGuiMouseButton_Left) || ImGui::IsMouseDragging(ImGuiMouseButton_Middle)))
								{
									TextureState.PreviewPan.X += ImGui::GetIO().MouseDelta.x;
									TextureState.PreviewPan.Y += ImGui::GetIO().MouseDelta.y;
								}
							}

							if (!TextureState.PreviewAutoFit && !TextureState.PreviewMipChangedThisFrame && !bZoomHandledThisFrame && TextureState.PreviewHasLastDrawZoom && fabsf(EffectiveZoom - PreviousDrawZoom) > 0.0001f)
							{
								const float ZoomRatio = EffectiveZoom / std::max(PreviousDrawZoom, 0.0001f);
								const float PivotX = ChildSize.x * 0.5f;
								const float PivotY = ChildSize.y * 0.5f;
								TextureState.PreviewPan.X = PivotX - (PivotX - TextureState.PreviewPan.X) * ZoomRatio;
								TextureState.PreviewPan.Y = PivotY - (PivotY - TextureState.PreviewPan.Y) * ZoomRatio;
								ImageWidth = (float)Math::Max(1u, DisplayTexture->GetDesc().Width >> TextureState.PreviewMip) * EffectiveZoom;
								ImageHeight = (float)Math::Max(1u, DisplayTexture->GetDesc().Height >> TextureState.PreviewMip) * EffectiveZoom;
							}

							DebugUI::TextureWidgetSettings PreviewSettings;
							PreviewSettings.ShowRed = TextureState.ShowRed;
							PreviewSettings.ShowGreen = TextureState.ShowGreen;
							PreviewSettings.ShowBlue = TextureState.ShowBlue;
							PreviewSettings.ShowAlpha = TextureState.ShowAlpha;
							PreviewSettings.ShowCheckerboard = TextureState.ShowCheckerboard;
							PreviewSettings.MipLevel = TextureState.PreviewMip;
							PreviewSettings.Zoom = EffectiveZoom;

							ImGui::SetCursorScreenPos(ImVec2(ChildOrigin.x + TextureState.PreviewPan.X, ChildOrigin.y + TextureState.PreviewPan.Y));
							DebugUI::TextureWidget(DisplayTexture, Vector2(PreviewArea.x, PreviewArea.y), PreviewSettings);
							TextureState.PreviewLastDrawZoom = EffectiveZoom;
							TextureState.PreviewHasLastDrawZoom = true;
						}
						ImGui::EndChild();
					}
					else
					{
						ImGui::Dummy(PreviewArea);
						DrawPreviewEmptyHint("Import or open a texture", "to see the preview.");
					}
					// Read by the image above, next frame: the tools are drawn after it, over it.
					TextureState.PreviewMipChangedThisFrame = false;

					if (BeginPreviewOverlay("##TexturePreviewTools"))
					{
						if (DrawTextureChannelButton("R", TextureState.ShowRed, DebugUI::GetTheme().AxisX))
							TextureState.ShowRed = !TextureState.ShowRed;
						ImGui::SameLine();
						if (DrawTextureChannelButton("G", TextureState.ShowGreen, DebugUI::GetTheme().AxisY))
							TextureState.ShowGreen = !TextureState.ShowGreen;
						ImGui::SameLine();
						if (DrawTextureChannelButton("B", TextureState.ShowBlue, DebugUI::GetTheme().AxisZ))
							TextureState.ShowBlue = !TextureState.ShowBlue;
						ImGui::SameLine();
						if (DrawTextureChannelButton("A", TextureState.ShowAlpha, DebugUI::GetTheme().TextDim))
							TextureState.ShowAlpha = !TextureState.ShowAlpha;
						ImGui::SameLine();
						if (Editor::IconButton("##Checker", ICON_GRID, "Checkerboard behind transparent texels", TextureState.ShowCheckerboard))
							TextureState.ShowCheckerboard = !TextureState.ShowCheckerboard;
						ImGui::SameLine();
						Editor::ToolbarDivider();
						ImGui::SameLine();
						ImGui::SetNextItemWidth(90.0f);
						const int MaxMip = TextureState.CurrentTexture ? std::max(0, (int)TextureState.CurrentTexture->GetDesc().Mips - 1) : 0;
						const int PreviousMip = TextureState.PreviewMip;
						TextureState.PreviewMip = std::clamp(TextureState.PreviewMip, 0, MaxMip);
						if (ImGui::SliderInt("##Mip", &TextureState.PreviewMip, 0, MaxMip, "Mip %d"))
						{
							TextureState.PreviewMipChangedThisFrame = true;
							if (!TextureState.PreviewAutoFit && TextureState.CurrentTexture != nullptr)
							{
								const float PreviousWidth = (float)Math::Max(1u, TextureState.CurrentTexture->GetDesc().Width >> PreviousMip);
								const float NewWidth = (float)Math::Max(1u, TextureState.CurrentTexture->GetDesc().Width >> TextureState.PreviewMip);
								TextureState.PreviewZoom = std::clamp(TextureState.PreviewZoom * (PreviousWidth / NewWidth), TexturePreviewMinZoom, TexturePreviewMaxZoom);
							}
						}
						ImGui::SameLine();
						Editor::ToolbarDivider();
						ImGui::SameLine();
						if (Editor::IconButton("##ZoomOut", ICON_ZOOM_OUT, "Zoom out"))
						{
							const float BaseZoom = TextureState.PreviewAutoFit ? TextureState.PreviewFitZoom : TextureState.PreviewZoom;
							TextureState.PreviewAutoFit = false;
							TextureState.PreviewZoom = std::max(TexturePreviewMinZoom, BaseZoom * 0.5f);
						}
						ImGui::SameLine();
						if (Editor::IconButton("##ZoomIn", ICON_ZOOM_IN, "Zoom in"))
						{
							const float BaseZoom = TextureState.PreviewAutoFit ? TextureState.PreviewFitZoom : TextureState.PreviewZoom;
							TextureState.PreviewAutoFit = false;
							TextureState.PreviewZoom = std::min(TexturePreviewMaxZoom, BaseZoom * 2.0f);
						}
						ImGui::SameLine();
						ImGui::SetNextItemWidth(110.0f);
						float ZoomValue = TextureState.PreviewAutoFit ? TextureState.PreviewFitZoom : TextureState.PreviewZoom;
						if (ImGui::SliderFloat("##Zoom", &ZoomValue, TexturePreviewMinZoom, TexturePreviewMaxZoom, "%.3fx", ImGuiSliderFlags_Logarithmic))
						{
							TextureState.PreviewAutoFit = false;
							TextureState.PreviewZoom = ZoomValue;
						}
						ImGui::SameLine();
						if (Editor::IconButton("##Fit", ICON_MAXIMIZE, "Fit to the panel", TextureState.PreviewAutoFit))
						{
							TextureState.PreviewAutoFit = true;
							TextureState.PreviewZoom = TextureState.PreviewFitZoom;
							TextureState.PreviewPan = Vector2(0.0f, 0.0f);
						}
					}
					EndPreviewOverlay();
				}
				ImGui::EndChild();

				ImGui::TableSetColumnIndex(1);
				if (TextureState.CurrentTexture != nullptr)
					Editor::AssetHeader(ICON_IMAGE, DebugUI::Srgb(0xE57BB0), TextureState.CurrentPath, "Unsaved texture");
				else
					Editor::EmptyState("No texture loaded", "Import or open one from the toolbar or Assets.");

				if (ImGui::BeginChild("TexturePropertiesPanel", ImVec2(0.0f, 0.0f), false))
				{
					if (TextureState.CurrentTexture != nullptr)
					{
						if (Editor::Reflection_EditStruct((char*)TextureState.CurrentTexture, Reflection::FindStruct<Texture2>()))
						{
							TextureState.PendingRefresh = true;
						}
					}
				}
				ImGui::EndChild();

				ImGui::EndTable();
			}
		}
		ImGui::EndChild();
	}

	bool OpenTextureAsset(HTextureEditorState& TextureState, SPtr<DeviceVulkan> Device, const std::string& RelativePath)
	{
		const std::filesystem::path AbsolutePath = std::filesystem::path(GCurrentProject->DataPath) / RelativePath;
		Texture2* LoadedTexture = LoadTextureAssetForEditing(Device, AbsolutePath.string().c_str());
		if (LoadedTexture == nullptr)
		{
			return false;
		}

		TextureState.CurrentPath = RelativePath;
		ReplaceTextureEditorTexture(TextureState, Device, LoadedTexture);
		return true;
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Mesh editor

	static std::vector<HMeshMorphPreviewWeight> BuildMeshMorphPreviewWeights(const Mesh2& Mesh, const std::vector<HMeshMorphPreviewWeight>& ExistingWeights, bool bPreserveExistingWeights)
	{
		for (const MeshPrimitive& Primitive : Mesh.Primitives)
			assert(Primitive.CPU.MorphTargets.size() == Mesh.Morphs.size());

		std::vector<HMeshMorphPreviewWeight> Result;
		Result.reserve(Mesh.Morphs.size());
		for (size_t MorphIndex = 0; MorphIndex < Mesh.Morphs.size(); MorphIndex++)
		{
			const MeshMorph& Morph = Mesh.Morphs[MorphIndex];

			float Weight = Morph.DefaultWeight;
			if (bPreserveExistingWeights)
			{
				if (MorphIndex < ExistingWeights.size() && ExistingWeights[MorphIndex].Name == Morph.Name)
				{
					Weight = ExistingWeights[MorphIndex].Weight;
				}
				else
				{
					for (const HMeshMorphPreviewWeight& Existing : ExistingWeights)
					{
						if (Existing.Name == Morph.Name)
						{
							Weight = Existing.Weight;
							break;
						}
					}
				}
			}

			Result.push_back(HMeshMorphPreviewWeight{
				.Name = Morph.Name,
				.Weight = Weight,
			});
		}

		return Result;
	}

	static void RefreshMeshMorphPreviewWeights(HMeshEditorState& MeshState)
	{
		if (MeshState.CurrentMesh == nullptr)
		{
			MeshState.MorphPreviewMesh = nullptr;
			MeshState.MorphPreviewWeights.clear();
			return;
		}

		const bool bPreserveExistingWeights = MeshState.MorphPreviewMesh == MeshState.CurrentMesh;
		MeshState.MorphPreviewWeights = BuildMeshMorphPreviewWeights(*MeshState.CurrentMesh, MeshState.MorphPreviewWeights, bPreserveExistingWeights);
		MeshState.MorphPreviewMesh = MeshState.CurrentMesh;
	}

	static std::vector<float> GetMeshMorphPreviewWeightValues(const HMeshEditorState& MeshState)
	{
		std::vector<float> Values;
		Values.reserve(MeshState.MorphPreviewWeights.size());
		for (const HMeshMorphPreviewWeight& Weight : MeshState.MorphPreviewWeights)
			Values.push_back(Weight.Weight);
		return Values;
	}

	static bool HasAnyNonZeroMorphPreviewWeight(const HMeshEditorState& MeshState)
	{
		for (const HMeshMorphPreviewWeight& Weight : MeshState.MorphPreviewWeights)
		{
			if (fabsf(Weight.Weight) > 0.000001f)
				return true;
		}
		return false;
	}

	static float GetMeshMorphDefaultWeight(const Mesh2& Mesh, size_t MorphIndex)
	{
		assert(MorphIndex < Mesh.Morphs.size());
		return Mesh.Morphs[MorphIndex].DefaultWeight;
	}

	static int CountMeshPrimitivesWithMorphTarget(const Mesh2& Mesh, size_t MorphIndex)
	{
		int Count = 0;
		for (const MeshPrimitive& Primitive : Mesh.Primitives)
		{
			if (MorphIndex < Primitive.CPU.MorphTargets.size())
				Count++;
		}
		return Count;
	}

	static std::string GetMeshMorphStreamSummary(const Mesh2& Mesh, size_t MorphIndex)
	{
		bool bHasPosition = false;
		bool bHasNormal = false;
		bool bHasTangent = false;
		for (const MeshPrimitive& Primitive : Mesh.Primitives)
		{
			if (MorphIndex >= Primitive.CPU.MorphTargets.size())
				continue;

			const MeshMorphTarget& Target = Primitive.CPU.MorphTargets[MorphIndex];
			const size_t VertexCount = Primitive.CPU.Vertices.size();
			bHasPosition |= Target.PositionDeltas.size() == VertexCount;
			bHasNormal |= Target.NormalDeltas.size() == VertexCount;
			bHasTangent |= Target.TangentDeltas.size() == VertexCount;
		}

		std::string Result;
		if (bHasPosition) Result += "P";
		if (bHasNormal) Result += Result.empty() ? "N" : "+N";
		if (bHasTangent) Result += Result.empty() ? "T" : "+T";
		return Result.empty() ? "-" : Result;
	}

	// Removes the document's content from the shared preview scene; the next update adds it again.
	static void ReleaseMeshPreviewContent(HMeshEditorState& MeshState)
	{
		MeshState.Preview.RemoveMesh(MeshState.PreviewMesh);
		MeshState.PreviewGeometryDirty = true;
	}

	void DestroyMeshEditor(HMeshEditorState& MeshState, EngineWorld& World)
	{
		MeshState.Preview.RemoveMesh(MeshState.PreviewMesh);
		MeshState.Preview.Destroy();

		MeshState.MorphPreviewMesh = nullptr;
		MeshState.MorphPreviewWeights.clear();
		MeshState.PreviewGeometryDirty = true;

		if (MeshState.CurrentMesh != nullptr)
		{
			World.DestroyMeshRuntimeResources(MeshState.CurrentMesh);
			delete MeshState.CurrentMesh;
			MeshState.CurrentMesh = nullptr;
		}
	}

	static void FrameMeshPreviewCamera(HMeshEditorState& MeshState)
	{
		HPreviewOrbit& Orbit = MeshState.Preview.Orbit;
		if (MeshState.CurrentMesh == nullptr)
		{
			Orbit.Distance = 3.0f;
			return;
		}

		const Vector3 Extents = MeshState.CurrentMesh->BoundingBox.CalcSize();
		const float   Radius  = std::max(0.5f, Extents.Length() * 0.5f);

		Orbit.Distance = std::clamp(Radius * 2.4f, 1.5f, 24.0f);
		Orbit.Yaw      = 35.0f;
		Orbit.Pitch    = -25.0f;
	}

	static void ReplaceMeshEditorMesh(HMeshEditorState& MeshState, EngineWorld& World, Mesh2* NewMesh)
	{
		MeshState.Preview.RemoveMesh(MeshState.PreviewMesh);

		if (MeshState.CurrentMesh != nullptr)
		{
			World.DestroyMeshRuntimeResources(MeshState.CurrentMesh);
			delete MeshState.CurrentMesh;
		}

		MeshState.CurrentMesh = NewMesh;
		MeshState.MorphPreviewMesh = nullptr;
		MeshState.MorphPreviewWeights.clear();
		MeshState.PreviewGeometryDirty = true;
		if (MeshState.CurrentMesh != nullptr)
		{
			AssetSystem::Get().ResolveStructAssetReferences(Reflection::FindStruct<Mesh2>(), MeshState.CurrentMesh);
			const std::string DebugName = MeshState.CurrentPath.empty() ? "MeshEditorPreview" : MeshState.CurrentPath;
			World.BuildMeshRuntimeResources(MeshState.CurrentMesh, DebugName);
			FrameMeshPreviewCamera(MeshState);
			RefreshMeshMorphPreviewWeights(MeshState);
		}
	}

	static void RefreshEditedMesh(HMeshEditorState& MeshState, EngineWorld& World)
	{
		if (MeshState.CurrentMesh == nullptr)
			return;

		Mesh2* RebuiltMesh = RebuildMeshAssetForEditor(*MeshState.CurrentMesh);
		if (RebuiltMesh == nullptr)
			return;

		ReplaceMeshEditorMesh(MeshState, World, RebuiltMesh);
	}

	bool OpenMeshAsset(HMeshEditorState& MeshState, EngineWorld& World, const std::string& RelativePath)
	{
		const std::filesystem::path AbsolutePath = std::filesystem::path(GCurrentProject->DataPath) / RelativePath;
		Mesh2* LoadedMesh = LoadMeshAssetFromFile(AbsolutePath.string().c_str());
		if (LoadedMesh == nullptr)
		{
			return false;
		}

		MeshState.CurrentPath = std::filesystem::path(RelativePath).extension() == ".cas" ? RelativePath : std::string();
		ReplaceMeshEditorMesh(MeshState, World, LoadedMesh);
		return true;
	}

	// Regenerates UV2 on the open mesh in place; vertices may be split, so GPU resources are rebuilt.
	static void GenerateEditedMeshLightmapUVs(HMeshEditorState& MeshState, EngineWorld& World)
	{
		Mesh2& Mesh = *MeshState.CurrentMesh;
		MeshState.Preview.RemoveMesh(MeshState.PreviewMesh);
		World.DestroyMeshRuntimeResources(&Mesh);

		std::string Error;
		MeshState.LightmapUVMessage = GenerateLightmapUVs(Mesh, &Error)
			? "Generated; save the mesh to keep them."
			: "Failed: " + Error;

		World.BuildMeshRuntimeResources(&Mesh, MeshState.CurrentPath.empty() ? "MeshEditorPreview" : MeshState.CurrentPath);
		MeshState.MorphPreviewMesh = nullptr;
		MeshState.PreviewGeometryDirty = true;
	}

	static void DrawMeshLightmapUVLayout(const Mesh2& Mesh, float Size)
	{
		static const ImU32 Palette[] = { DebugUI::SrgbU32(0x6EB4FF), DebugUI::SrgbU32(0xFFAA5A), DebugUI::SrgbU32(0x8CE678), DebugUI::SrgbU32(0xF078C8), DebugUI::SrgbU32(0xF0E66E) };
		// ImGui's 16-bit index buffers make huge outline counts unsafe; the layout reads fine without them.
		constexpr size_t MaxTriangles = 8000;

		ImDrawList* DrawList = ImGui::GetWindowDrawList();
		const ImVec2 Min = ImGui::GetCursorScreenPos();
		const ImVec2 Max(Min.x + Size, Min.y + Size);
		DrawList->AddRectFilled(Min, Max, DebugUI::SrgbU32(0x16161A));

		size_t Drawn = 0, Total = 0;
		for (size_t PrimitiveIndex = 0; PrimitiveIndex < Mesh.Primitives.size(); PrimitiveIndex++)
		{
			const CPUMeshResource& Cpu = Mesh.Primitives[PrimitiveIndex].CPU;
			if (Cpu.UV2.size() != Cpu.Vertices.size())
				continue;

			const ImU32 Colour = Palette[PrimitiveIndex % std::size(Palette)];
			const auto ToScreen = [&](u32 Index) { return ImVec2(Min.x + Cpu.UV2[Index].X * Size, Min.y + Cpu.UV2[Index].Y * Size); };
			for (size_t Index = 0; Index + 2 < Cpu.Indices.size(); Index += 3, Total++)
			{
				if (Drawn >= MaxTriangles)
					continue;
				DrawList->AddTriangle(ToScreen(Cpu.Indices[Index]), ToScreen(Cpu.Indices[Index + 1]), ToScreen(Cpu.Indices[Index + 2]), Colour, 1.0f);
				Drawn++;
			}
		}

		DrawList->AddRect(Min, Max, DebugUI::SrgbU32(0x6E6E78));
		ImGui::Dummy(ImVec2(Size, Size));
		if (Drawn < Total)
			ImGui::TextDisabled("Showing %llu of %llu triangles.", (unsigned long long)Drawn, (unsigned long long)Total);
	}

	static void DrawMeshLightmapSection(HMeshEditorState& MeshState, EngineWorld& World, const Reflection::Field* LightmapScaleField)
	{
		Mesh2& Mesh = *MeshState.CurrentMesh;
		if (IsMeshSkinned(Mesh))
		{
			ImGui::TextDisabled("Skinned meshes are not lightmapped.");
			return;
		}

		const bool HasUVs = MeshHasLightmapUVs(Mesh);
		if (HasUVs)
		{
			const float Coverage = CalculateLightmapUVCoverage(Mesh);
			Editor::PropertyText("Lightmap UVs", "charts cover %.0f%% of the square", Coverage * 100.0f);
			if (Coverage < LightmapUVLowCoverage)
				ImGui::TextColored(DebugUI::GetTheme().Warning, "Chart padding takes most of the square; raise LightmapUVResolution.");
		}
		else
			ImGui::TextColored(DebugUI::GetTheme().Warning, "No lightmap UVs: instances can't be lightmapped.");

		if (LightmapScaleField != nullptr)
			Editor::Reflection_EditObjectField((char*)&Mesh, *LightmapScaleField);

		if (ImGui::Button(HasUVs ? ICON_REFRESH " Regenerate Lightmap UVs" : ICON_WAND " Generate Lightmap UVs"))
			GenerateEditedMeshLightmapUVs(MeshState, World);
		ImGui::SameLine();
		ImGui::TextDisabled("Resolution: Import Settings > LightmapUVResolution");
		if (!MeshState.LightmapUVMessage.empty())
			ImGui::TextWrapped("%s", MeshState.LightmapUVMessage.c_str());

		if (MeshHasLightmapUVs(Mesh))
			DrawMeshLightmapUVLayout(Mesh, std::min(ImGui::GetContentRegionAvail().x, 360.0f));
	}

	static void InitializeMeshPreview(HMeshEditorState& MeshState, EngineWorld& World)
	{
		HPreviewViewport& Preview = MeshState.Preview;
		if (Preview.IsInitialised())
		{
			return;
		}

		Preview.Initialise(World.Device);
		Preview.AddDefaultMaterial(Vector4(0.85f, 0.85f, 0.85f, 1.0f), 0.55f);
		Preview.AddKeyLight();
	}

	static void SyncMeshPreviewGeometry(HMeshEditorState& MeshState)
	{
		HPreviewViewport& Preview = MeshState.Preview;

		if (MeshState.CurrentMesh == nullptr)
		{
			Preview.RemoveMesh(MeshState.PreviewMesh);
			MeshState.PreviewGeometryDirty = false;
			return;
		}

		RefreshMeshMorphPreviewWeights(MeshState);
		const std::vector<float> MorphWeights = GetMeshMorphPreviewWeightValues(MeshState);

		const bool bNeedsRebuild = MeshState.PreviewGeometryDirty || MeshState.PreviewMesh.Mesh != MeshState.CurrentMesh;
		if (bNeedsRebuild)
		{
			Preview.RemoveMesh(MeshState.PreviewMesh);
			MeshState.PreviewMesh          = Preview.AddMesh(*MeshState.CurrentMesh, {}, MorphWeights);
			MeshState.PreviewGeometryDirty = false;
		}

		Preview.UpdateMesh(MeshState.PreviewMesh, {}, MorphWeights);
	}

	static void AddMeshSocketPreview(DebugRender& Debug, const Mesh2& Mesh)
	{
		const Vector3 BoundsSize = Mesh.BoundingBox.CalcSize();
		const float MaxExtent = Math::Max(BoundsSize.X, Math::Max(BoundsSize.Y, BoundsSize.Z));
		const float AxisLength = Math::Max(0.1f, MaxExtent * 0.12f);
		const float AxisWidth = Math::Max(0.01f, AxisLength * 0.08f);
		const float OriginRadius = Math::Max(0.02f, AxisLength * 0.12f);

		for (const MeshSocket& Socket : Mesh.Sockets)
		{
			Transform SocketTransform = Socket.LocalTransform;
			SocketTransform.Update();
			const Matrix SocketMatrix = SocketTransform.GetMatrix();
			const Vector3 Origin = SocketMatrix.ExtractTranslate();

			Vector3 AxisX = SocketMatrix.GetColumn(0).XYZ();
			Vector3 AxisY = SocketMatrix.GetColumn(1).XYZ();
			Vector3 AxisZ = SocketMatrix.GetColumn(2).XYZ();
			if (AxisX.Length() > 0.0001f) AxisX.Normalize(); else AxisX = Vector3(1.0f, 0.0f, 0.0f);
			if (AxisY.Length() > 0.0001f) AxisY.Normalize(); else AxisY = Vector3(0.0f, 1.0f, 0.0f);
			if (AxisZ.Length() > 0.0001f) AxisZ.Normalize(); else AxisZ = Vector3(0.0f, 0.0f, 1.0f);

			Debug.AddSphere(Origin, OriginRadius, Vector4(1.0f, 1.0f, 1.0f, 0.85f));
			Debug.AddLineFromTo(Origin, Origin + AxisX * AxisLength, AxisWidth, Vector4(0.95f, 0.28f, 0.28f, 0.95f));
			Debug.AddLineFromTo(Origin, Origin + AxisY * AxisLength, AxisWidth, Vector4(0.28f, 0.88f, 0.34f, 0.95f));
			Debug.AddLineFromTo(Origin, Origin + AxisZ * AxisLength, AxisWidth, Vector4(0.30f, 0.56f, 0.98f, 0.95f));
		}
	}

	static Skeleton* ResolveMeshEditorSkeleton(Mesh2& Mesh)
	{
		if (!Mesh.Skeleton.Get() && !Mesh.Skeleton.Path.empty())
			Mesh.Skeleton.Resolve();
		return Mesh.Skeleton.Get();
	}

	static void AddMeshSkeletonPreview(DebugRender& Debug, Mesh2& Mesh)
	{
		Skeleton* SkeletonAsset = ResolveMeshEditorSkeleton(Mesh);
		if (SkeletonAsset == nullptr || SkeletonAsset->Joints.empty())
			return;

		SkeletonPose RestPose;
		Anim::BuildRestPose(*SkeletonAsset, RestPose);

		const Vector3 BoundsSize = Mesh.BoundingBox.CalcSize();
		const float MaxExtent = Math::Max(BoundsSize.X, Math::Max(BoundsSize.Y, BoundsSize.Z));
		const float JointRadius = Math::Max(0.01f, MaxExtent * 0.008f);
		const float LineWidth = Math::Max(0.006f, MaxExtent * 0.0025f);
		const Vector4 BoneColour(0.12f, 0.82f, 1.0f, 0.98f);
		const Vector4 JointColour(1.0f, 0.88f, 0.18f, 0.98f);

		for (int JointIndex = 0; JointIndex < (int)SkeletonAsset->Joints.size(); JointIndex++)
		{
			if (JointIndex >= (int)RestPose.Model.size())
				continue;

			const Vector3 JointPosition = RestPose.Model[JointIndex].ExtractTranslate();
			Debug.AddSphere(JointPosition, JointRadius, JointColour, false, false);

			const int ParentIndex = SkeletonAsset->Joints[JointIndex].Parent;
			if (ParentIndex < 0 || ParentIndex >= (int)RestPose.Model.size())
				continue;

			const Vector3 ParentPosition = RestPose.Model[ParentIndex].ExtractTranslate();
			if (ParentPosition.DistanceSquare(JointPosition) > 0.000001f)
				Debug.AddLineFromTo(ParentPosition, JointPosition, LineWidth, BoneColour, false, false);
		}
	}

	static bool ProjectWorldToPreview(const Camera& Camera, const ImVec2& ImageMin, const ImVec2& ImageMax, const Vector3& WorldPosition, ImVec2& OutScreenPosition)
	{
		const Vector4 ClipPosition = Camera.GetViewProjection() * Vector4(WorldPosition, 1.0f);
		if (ClipPosition.W <= 0.0001f)
			return false;

		const Vector3 NdcPosition = (ClipPosition / ClipPosition.W).XYZ();
		if (NdcPosition.Z < -1.0f || NdcPosition.Z > 1.0f)
			return false;

		const float ScreenX = (NdcPosition.X * 0.5f + 0.5f);
		const float ScreenY = (-NdcPosition.Y * 0.5f + 0.5f);
		OutScreenPosition.x = Math::Mix(ImageMin.x, ImageMax.x, ScreenX);
		OutScreenPosition.y = Math::Mix(ImageMin.y, ImageMax.y, ScreenY);
		return true;
	}

	static void DrawMeshSocketLabels(ImDrawList* DrawList, const Mesh2& Mesh, const Camera& Camera, const ImVec2& ImageMin, const ImVec2& ImageMax)
	{
		if (DrawList == nullptr)
			return;

		DrawList->PushClipRect(ImageMin, ImageMax, true);

		const float LabelPaddingX = 6.0f;
		const float LabelPaddingY = 3.0f;
		const float LabelCornerRounding = 5.0f;
		const float LabelVerticalOffset = 8.0f;

		for (int SocketIndex = 0; SocketIndex < (int)Mesh.Sockets.size(); SocketIndex++)
		{
			const MeshSocket& Socket = Mesh.Sockets[SocketIndex];
			Transform SocketTransform = Socket.LocalTransform;
			SocketTransform.Update();

			ImVec2 ScreenPosition;
			if (!ProjectWorldToPreview(Camera, ImageMin, ImageMax, SocketTransform.GetMatrix().ExtractTranslate(), ScreenPosition))
				continue;

			const std::string Label = Socket.Name.empty()
				? ("Socket " + std::to_string(SocketIndex))
				: Socket.Name;
			const ImVec2 TextSize = ImGui::CalcTextSize(Label.c_str());
			const ImVec2 TextPosition(ScreenPosition.x - TextSize.x * 0.5f, ScreenPosition.y - TextSize.y - LabelVerticalOffset);
			const ImVec2 BackgroundMin(TextPosition.x - LabelPaddingX, TextPosition.y - LabelPaddingY);
			const ImVec2 BackgroundMax(TextPosition.x + TextSize.x + LabelPaddingX, TextPosition.y + TextSize.y + LabelPaddingY);

			DrawList->AddRectFilled(BackgroundMin, BackgroundMax, DebugUI::SrgbU32(0x0E1014, 0.824f), LabelCornerRounding);
			DrawList->AddRect(BackgroundMin, BackgroundMax, DebugUI::SrgbU32(0xFFFFFF, 0.133f), LabelCornerRounding);
			DrawList->AddText(TextPosition, DebugUI::SrgbU32(0xF2F6FA), Label.c_str());
		}

		DrawList->PopClipRect();
	}

	void UpdateMeshPreview(HMeshEditorState& MeshState, EngineWorld& World)
	{
		InitializeMeshPreview(MeshState, World);
		SyncMeshPreviewGeometry(MeshState);

		HPreviewViewport& Preview = MeshState.Preview;
		const Vector3 Target = MeshState.CurrentMesh ? MeshState.CurrentMesh->BoundingBox.CalcCenter() : Vector3(0.0f);

		Preview.BeginFrame();
		Preview.SetOrbitCamera(Target, 0.01f, 256.0f);
		Preview.View.DeferredSettings.ForceMeshLOD = MeshState.PreviewLOD;

		if (MeshState.CurrentMesh == nullptr)
		{
			return;
		}

		DebugRender& Debug = Preview.View.DebugRender;

		if (MeshState.bShowWireframe)
		{
			for (const MeshPrimitive& Primitive : MeshState.CurrentMesh->Primitives)
			{
				Debug.AddMesh(Matrix(1), Primitive.GPU, Vector4(0.92f, 0.95f, 1.0f, 0.9f), true, true, true, MeshState.PreviewLOD);
			}
		}

		if (MeshState.bShowBounds)
		{
			Matrix BoundsTransform;
			BoundsTransform.Scale(MeshState.CurrentMesh->BoundingBox.CalcSize());
			BoundsTransform.Translate(MeshState.CurrentMesh->BoundingBox.CalcCenter());
			Debug.AddBox(BoundsTransform, Vector4(1.0f, 0.72f, 0.18f, 0.95f), true);
		}

		if (MeshState.bShowSockets)
		{
			AddMeshSocketPreview(Debug, *MeshState.CurrentMesh);
		}

		if (MeshState.bShowSkeleton)
		{
			AddMeshSkeletonPreview(Debug, *MeshState.CurrentMesh);
		}

		if (MeshState.bShowCollision)
		{
			AddMeshCollisionPreview(
				Debug,
				MeshState.CurrentMesh->DefaultCollisionSettings.Shape,
				MeshState.CurrentMesh,
				Vector4(0.12f, 0.78f, 0.84f, 0.10f),
				Vector4(0.08f, 0.95f, 1.0f, 0.95f));
		}
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Mesh editor: levels of detail

	static int GetMeshLODCount(const Mesh2& Mesh)
	{
		size_t Count = 0;
		for (const MeshPrimitive& Primitive : Mesh.Primitives)
			Count = std::max(Count, Primitive.Clusters.LODs.size());
		return (int)Count;
	}

	// As the Mesh LODs view mode, see VisBufferLODColour
	static ImVec4 GetMeshLODDebugColour(int LOD)
	{
		static constexpr u32 Colours[MeshMaxLODs] = { 0x1AB326, 0xCCCC14, 0xF26B0D, 0xE62E2E, 0xCC1ACC, 0x4066FF, 0x0DBFD9, 0xE6E6E6 };
		return DebugUI::Srgb(Colours[std::clamp(LOD, 0, (int)MeshMaxLODs - 1)]);
	}

	static void DrawMeshPreviewLODControls(HMeshEditorState& MeshState)
	{
		auto& ViewMode = MeshState.Preview.View.DeferredSettings.VisualisationMode;
		using EMode = EDeferredRenderVisualisationMode;
		static constexpr std::pair<const char*, EMode> Modes[] = { { "Lit", EMode::Final }, { "Mesh LODs", EMode::MeshLODs }, { "Mesh Clusters", EMode::MeshClusters } };

		const char* ModeName = "Lit";
		for (const auto& [Name, Mode] : Modes)
		{
			if (Mode == ViewMode)
				ModeName = Name;
		}
		const std::string Label = MeshState.PreviewLOD < 0 ? std::string(ModeName) : std::string(ModeName) + ", LOD " + std::to_string(MeshState.PreviewLOD);

		if (Editor::BeginDropdown("##MeshViewMode", ICON_LAYERS, Label.c_str(), "View mode and level of detail"))
		{
			ImGui::PushID("ViewMode");
			Editor::MenuSection("View mode");
			for (const auto& [Name, Mode] : Modes)
			{
				if (Editor::MenuItem(nullptr, Name, nullptr, ViewMode == Mode, true, true))
					ViewMode = Mode;
			}
			ImGui::PopID();

			ImGui::PushID("LOD");
			Editor::MenuSection("Level of detail");
			if (Editor::MenuItem(nullptr, "Automatic", nullptr, MeshState.PreviewLOD < 0, true, true))
				MeshState.PreviewLOD = -1;
			const int LODCount = MeshState.CurrentMesh != nullptr ? GetMeshLODCount(*MeshState.CurrentMesh) : 0;
			for (int LOD = 0; LOD < LODCount; LOD++)
			{
				ImGui::PushID(LOD);
				if (Editor::MenuItem(nullptr, ("LOD " + std::to_string(LOD)).c_str(), nullptr, MeshState.PreviewLOD == LOD, true, true))
					MeshState.PreviewLOD = LOD;
				ImGui::PopID();
			}
			ImGui::PopID();
			Editor::EndDropdown();
		}
	}

	// All primitives together; one with fewer LODs counts with its last, as it is drawn
	static void DrawMeshLODTable(HMeshEditorState& MeshState, EngineWorld& World)
	{
		const Mesh2& Mesh = *MeshState.CurrentMesh;
		const int LODCount = GetMeshLODCount(Mesh);
		if (LODCount == 0)
		{
			ImGui::TextDisabled("No geometry.");
			return;
		}

		ImGui::PushID("MeshLODs");
		size_t GeometryBytes = 0;
		if (ImGui::BeginTable("Table", 7, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp))
		{
			ImGui::TableSetupColumn("LOD", ImGuiTableColumnFlags_WidthStretch, 0.75f);
			ImGui::TableSetupColumn("Tris", ImGuiTableColumnFlags_WidthStretch, 0.9f);
			ImGui::TableSetupColumn("Verts", ImGuiTableColumnFlags_WidthStretch, 0.9f);
			ImGui::TableSetupColumn("Clusters", ImGuiTableColumnFlags_WidthStretch, 0.85f);
			ImGui::TableSetupColumn("Error", ImGuiTableColumnFlags_WidthStretch, 0.95f);
			ImGui::TableSetupColumn("Size", ImGuiTableColumnFlags_WidthStretch, 0.95f);
			ImGui::TableSetupColumn("Rays", ImGuiTableColumnFlags_WidthStretch, 0.55f);
			ImGui::TableHeadersRow();

			for (int LOD = 0; LOD < LODCount; LOD++)
			{
				u64   Triangles = 0, Vertices = 0, Clusters = 0, Bytes = 0;
				float Error = 0.0f;
				int   Traced = 0;
				for (const MeshPrimitive& Primitive : Mesh.Primitives)
				{
					const auto& LODs = Primitive.Clusters.LODs;
					if (LODs.empty())
						continue;
					const MeshLODData& Data = LODs[std::min<size_t>(LOD, LODs.size() - 1)];
					Triangles += Data.TriangleCount;
					Vertices  += Data.VertexCount;
					Clusters  += Data.ClusterCount;
					Error      = std::max(Error, Data.Error);
					if (LOD < (int)LODs.size())
						Bytes += Data.Block.size() * sizeof(Data.Block[0]);
					if (Primitive.GPU.GetTracedTriangleCount() > 0 && (int)Primitive.GPU.Header.RayTracingLOD == LOD)
						Traced++;
				}
				GeometryBytes += Bytes;

				ImGui::PushID(LOD);
				ImGui::TableNextRow();
				ImGui::TableNextColumn();
				ImGui::PushStyleColor(ImGuiCol_Text, GetMeshLODDebugColour(LOD));
				const bool bClicked = ImGui::Selectable(("LOD " + std::to_string(LOD)).c_str(), MeshState.PreviewLOD == LOD, ImGuiSelectableFlags_SpanAllColumns);
				ImGui::PopStyleColor();
				if (bClicked)
					MeshState.PreviewLOD = MeshState.PreviewLOD == LOD ? -1 : LOD;
				ImGui::SetItemTooltip("Show this LOD in the preview; again for automatic");
				ImGui::TableNextColumn();
				ImGui::Text("%llu", (unsigned long long)Triangles);
				ImGui::TableNextColumn();
				ImGui::Text("%llu", (unsigned long long)Vertices);
				ImGui::TableNextColumn();
				ImGui::Text("%llu", (unsigned long long)Clusters);
				ImGui::TableNextColumn();
				ImGui::Text("%.4f", Error);
				ImGui::TableNextColumn();
				ImGui::Text("%.1f KB", Bytes / 1024.0);
				ImGui::TableNextColumn();
				ImGui::TextUnformatted(Traced > 0 ? "Yes" : "-");
				ImGui::PopID();
			}
			ImGui::EndTable();
		}

		u64 BLASBytes = 0;
		for (const MeshPrimitive& Primitive : Mesh.Primitives)
			BLASBytes += World.Device->BLASes->GetSize(Primitive.GPU.BLAS);
		Editor::PropertyText("Geometry Memory", "%.1f KB", GeometryBytes / 1024.0);
		Editor::PropertyText("Ray Tracing Memory", "%.1f KB", BLASBytes / 1024.0);
		ImGui::PopID();
	}

	void DrawMeshWorkspace(EngineWorld& World, HMeshEditorState& MeshState, const HDocumentHost<HMeshEditorState>& Host)
	{
		std::filesystem::path DefaultPath = std::filesystem::path(GCurrentProject->BasePath + "/Data/Meshes/");
		std::filesystem::create_directories(DefaultPath);

		if (MeshState.PendingRefresh)
		{
			RefreshEditedMesh(MeshState, World);
			MeshState.PendingRefresh = false;
		}

		ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f, 6.0f));
		if (ImGui::Button(ICON_IMPORT " Import"))
		{
			char* Path = nullptr;
			std::filesystem::path SourceDefaultPath = std::filesystem::path(GCurrentProject->BasePath) / "DataSrc";
			nfdresult_t Result = NFD_OpenDialog("obj", SourceDefaultPath.make_preferred().string().c_str(), &Path);
			if (Result == NFD_OKAY)
			{
				if (Mesh2* ImportedMesh = ImportMeshAssetFromSource(Path))
				{
					HMeshEditorState& Document = Host.Create();
					ReplaceMeshEditorMesh(Document, World, ImportedMesh);
				}
			}
		}
		ImGui::SameLine();
		if (ImGui::Button(ICON_FOLDER_OPEN " Open"))
		{
			char* Path = nullptr;
			nfdresult_t Result = NFD_OpenDialog("cas,obj", DefaultPath.make_preferred().string().c_str(), &Path);
			if (Result == NFD_OKAY)
			{
				// An .obj opens as a new unsaved mesh.
				const std::string RelativePath = std::filesystem::path(Path).extension() == ".cas"
					? AssetSystem::Get().MakePathRelativeToBakedFolder(Path)
					: std::string();
				if (RelativePath.empty() || Host.Find(RelativePath) == nullptr)
				{
					if (Mesh2* LoadedMesh = LoadMeshAssetFromFile(Path))
					{
						HMeshEditorState& Document = Host.Create();
						Document.CurrentPath = RelativePath;
						ReplaceMeshEditorMesh(Document, World, LoadedMesh);
					}
				}
			}
		}
		ImGui::SameLine();
		if (ImGui::Button(ICON_SAVE " Save") && MeshState.CurrentMesh != nullptr)
		{
			std::filesystem::path SavePath;
			if (!MeshState.CurrentPath.empty())
			{
				SavePath = std::filesystem::path(GCurrentProject->DataPath) / MeshState.CurrentPath;
			}
			else
			{
				char* Path = nullptr;
				nfdresult_t Result = NFD_SaveDialog("cas", DefaultPath.make_preferred().string().c_str(), &Path);
				if (Result == NFD_OKAY)
				{
					SavePath = Path;
					if (SavePath.extension() != ".cas")
						SavePath += ".cas";
				}
			}

			if (!SavePath.empty())
			{
				std::filesystem::create_directories(SavePath.parent_path());
				if (SaveMeshAssetToFile(*MeshState.CurrentMesh, SavePath.string().c_str()))
				{
					MeshState.CurrentPath = AssetSystem::Get().MakePathRelativeToBakedFolder(SavePath.string());
					// Instances in the open level resubscribe to the reloaded asset (e.g. new lightmap UVs).
					AssetSystem::Get().ReloadAsset(MeshState.CurrentPath);
					MeshState.LightmapUVMessage.clear();
				}
			}
		}
		ImGui::PopStyleVar();

		ImGui::Spacing();
		const ImVec2 WorkspaceSize = ImGui::GetContentRegionAvail();
		if (ImGui::BeginChild("MeshWorkspaceRoot", WorkspaceSize, false, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse))
		{
			if (ImGui::BeginTable("MeshWorkspaceLayout", 2, ImGuiTableFlags_Resizable | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_BordersInnerV, ImGui::GetContentRegionAvail()))
			{
				ImGui::TableSetupColumn("MeshPreviewColumn", ImGuiTableColumnFlags_WidthStretch, 1.25f);
				ImGui::TableSetupColumn("MeshPropertiesColumn", ImGuiTableColumnFlags_WidthStretch, 1.0f);
				ImGui::TableNextRow();

				ImGui::TableSetColumnIndex(0);
				if (BeginPreviewPanel("MeshPreviewPanel"))
				{
					const HPreviewImageResult Image = DrawPreviewImage(MeshState.Preview, "Import or open a mesh", "to see the preview.");
					if (Image.bDrawn && MeshState.CurrentMesh != nullptr && MeshState.bShowSockets)
					{
						DrawMeshSocketLabels(ImGui::GetWindowDrawList(), *MeshState.CurrentMesh, MeshState.Preview.ViewCamera, Image.Min, Image.Max);
					}

					if (BeginPreviewOverlay("##MeshPreviewTools"))
					{
						if (Editor::IconButton("##ResetView", ICON_FOCUS, "Reset view"))
							FrameMeshPreviewCamera(MeshState);
						ImGui::SameLine();
						if (Editor::BeginDropdown("##MeshShow", ICON_EYE, "Show", "Overlays"))
						{
							Editor::MenuSection("Show");
							ImGui::PushItemFlag(ImGuiItemFlags_AutoClosePopups, false);
							const auto Toggle = [](const char* Label, bool& bValue) { if (Editor::MenuItem(nullptr, Label, nullptr, bValue)) bValue = !bValue; };
							Toggle("Wireframe", MeshState.bShowWireframe);
							Toggle("Sockets", MeshState.bShowSockets);
							Toggle("Collision", MeshState.bShowCollision);
							Toggle("Bounds", MeshState.bShowBounds);
							Toggle("Skeleton", MeshState.bShowSkeleton);
							ImGui::PopItemFlag();
							Editor::EndDropdown();
						}
						ImGui::SameLine();
						DrawMeshPreviewLODControls(MeshState);
						ImGui::SameLine();
						DrawPreviewLightingControls(MeshState.Preview, "MeshViewportRenderSettings");
					}
					EndPreviewOverlay();
				}
				ImGui::EndChild();

				ImGui::TableSetColumnIndex(1);
				if (MeshState.CurrentMesh != nullptr)
					Editor::AssetHeader(ICON_SHAPES, DebugUI::Srgb(0x6CA8FF), MeshState.CurrentPath, "Unsaved mesh");
				else
					Editor::EmptyState("No mesh loaded", "Import or open one from the toolbar or Assets.");

				if (ImGui::BeginChild("MeshPropertiesPanel", ImVec2(0.0f, 0.0f), false))
				{
					if (MeshState.CurrentMesh != nullptr)
					{
						RefreshMeshMorphPreviewWeights(MeshState);

						const Reflection::Struct* MeshStruct = Reflection::FindStruct<Mesh2>();
						auto FindMeshField = [MeshStruct](const char* FieldName) -> const Reflection::Field*
						{
							for (const Reflection::Field& Field : MeshStruct->Fields)
							{
								if (strcmp(Field.Name, FieldName) == 0)
									return &Field;
							}
							return nullptr;
						};

						size_t TotalVertices = 0;
						size_t TotalIndices = 0;
						size_t TotalMorphTargetsAcrossPrimitives = 0;
						size_t SkinnedPrimitiveCount = 0;
						for (const MeshPrimitive& Primitive : MeshState.CurrentMesh->Primitives)
						{
							TotalVertices += Primitive.CPU.Vertices.size();
							TotalIndices += Primitive.CPU.Indices.size();
							TotalMorphTargetsAcrossPrimitives += Primitive.CPU.MorphTargets.size();
							assert(Primitive.CPU.MorphTargets.size() == MeshState.CurrentMesh->Morphs.size());
							if (!Primitive.CPU.BoneIndices.empty() && !Primitive.CPU.BoneWeights.empty())
								SkinnedPrimitiveCount++;
						}

						Editor::PropertyText("Primitives", "%d", (int)MeshState.CurrentMesh->Primitives.size());
						Editor::PropertyText("Vertices", "%llu", (unsigned long long)TotalVertices);
						Editor::PropertyText("Indices", "%llu", (unsigned long long)TotalIndices);
						Editor::PropertyText("Skinned Primitives", "%llu", (unsigned long long)SkinnedPrimitiveCount);
						Editor::PropertyText("Morph Targets", "%llu mesh channels, %llu primitive targets", (unsigned long long)MeshState.CurrentMesh->Morphs.size(), (unsigned long long)TotalMorphTargetsAcrossPrimitives);
						Editor::PropertyText("Bounds Min", "%.3f %.3f %.3f", MeshState.CurrentMesh->BoundingBox.Min.X, MeshState.CurrentMesh->BoundingBox.Min.Y, MeshState.CurrentMesh->BoundingBox.Min.Z);
						Editor::PropertyText("Bounds Max", "%.3f %.3f %.3f", MeshState.CurrentMesh->BoundingBox.Max.X, MeshState.CurrentMesh->BoundingBox.Max.Y, MeshState.CurrentMesh->BoundingBox.Max.Z);

						if (const Reflection::Field* SkeletonField = FindMeshField("Skeleton"))
						{
							Editor::SectionTitle("Skeleton");
							Editor::Reflection_EditObjectField((char*)MeshState.CurrentMesh, *SkeletonField);
							if (Skeleton* SkeletonAsset = ResolveMeshEditorSkeleton(*MeshState.CurrentMesh))
								Editor::PropertyText("Joints", "%d", (int)SkeletonAsset->Joints.size());
							else
								ImGui::TextDisabled("No skeleton assigned.");
						}

						Editor::SectionTitle("Primitive Summary");
						if (ImGui::BeginTable("MeshPrimitiveSummary", 10, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp))
						{
							ImGui::TableSetupColumn("Prim", ImGuiTableColumnFlags_WidthStretch, 0.55f);
							ImGui::TableSetupColumn("Verts", ImGuiTableColumnFlags_WidthStretch, 0.95f);
							ImGui::TableSetupColumn("Idx", ImGuiTableColumnFlags_WidthStretch, 0.95f);
							ImGui::TableSetupColumn("Morphs", ImGuiTableColumnFlags_WidthStretch, 0.65f);
							ImGui::TableSetupColumn("UV1", ImGuiTableColumnFlags_WidthStretch, 0.45f);
							ImGui::TableSetupColumn("UV2", ImGuiTableColumnFlags_WidthStretch, 0.45f);
							ImGui::TableSetupColumn("N", ImGuiTableColumnFlags_WidthStretch, 0.40f);
							ImGui::TableSetupColumn("T", ImGuiTableColumnFlags_WidthStretch, 0.40f);
							ImGui::TableSetupColumn("BI", ImGuiTableColumnFlags_WidthStretch, 0.45f);
							ImGui::TableSetupColumn("BW", ImGuiTableColumnFlags_WidthStretch, 0.45f);
							ImGui::TableHeadersRow();

							for (int PrimitiveIndex = 0; PrimitiveIndex < (int)MeshState.CurrentMesh->Primitives.size(); PrimitiveIndex++)
							{
								const MeshPrimitive& Primitive = MeshState.CurrentMesh->Primitives[PrimitiveIndex];
								const CPUMeshResource& Cpu = Primitive.CPU;
								const auto FlagText = [](bool bHasData) { return bHasData ? "Yes" : "-"; };

								ImGui::TableNextRow();
								ImGui::TableNextColumn();
								ImGui::TextDisabled("%d", PrimitiveIndex);
								ImGui::TableNextColumn();
								ImGui::Text("%d", (int)Cpu.Vertices.size());
								ImGui::TableNextColumn();
								ImGui::Text("%d", (int)Cpu.Indices.size());
								ImGui::TableNextColumn();
								ImGui::Text("%d", (int)Cpu.MorphTargets.size());
								ImGui::TableNextColumn();
								ImGui::TextUnformatted(FlagText(!Cpu.UV1.empty()));
								ImGui::TableNextColumn();
								ImGui::TextUnformatted(FlagText(!Cpu.UV2.empty()));
								ImGui::TableNextColumn();
								ImGui::TextUnformatted(FlagText(!Cpu.Normals.empty()));
								ImGui::TableNextColumn();
								ImGui::TextUnformatted(FlagText(!Cpu.Tangents.empty()));
								ImGui::TableNextColumn();
								ImGui::TextUnformatted(FlagText(!Cpu.BoneIndices.empty()));
								ImGui::TableNextColumn();
								ImGui::TextUnformatted(FlagText(!Cpu.BoneWeights.empty()));
							}

							ImGui::EndTable();
						}
						ImGui::Separator();

						Editor::SectionTitle("Levels of Detail");
						DrawMeshLODTable(MeshState, World);
						ImGui::Separator();

						Editor::SectionTitle("Morph Targets");
						if (MeshState.MorphPreviewWeights.empty())
						{
							ImGui::TextDisabled("No morph targets.");
						}
						else
						{
							if (ImGui::Button("Reset Defaults"))
							{
								MeshState.MorphPreviewWeights = BuildMeshMorphPreviewWeights(*MeshState.CurrentMesh, {}, false);
							}
							ImGui::SameLine();
							if (ImGui::Button("Zero Weights"))
							{
								for (HMeshMorphPreviewWeight& Weight : MeshState.MorphPreviewWeights)
									Weight.Weight = 0.0f;
							}

							if (ImGui::BeginTable("MeshMorphTargets", 6, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp))
							{
								ImGui::TableSetupColumn("Idx", ImGuiTableColumnFlags_WidthStretch, 0.35f);
								ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch, 1.55f);
								ImGui::TableSetupColumn("Prims", ImGuiTableColumnFlags_WidthStretch, 0.45f);
								ImGui::TableSetupColumn("Streams", ImGuiTableColumnFlags_WidthStretch, 0.65f);
								ImGui::TableSetupColumn("Default", ImGuiTableColumnFlags_WidthStretch, 0.65f);
								ImGui::TableSetupColumn("Preview Weight", ImGuiTableColumnFlags_WidthStretch, 1.3f);
								ImGui::TableHeadersRow();

								for (int MorphIndex = 0; MorphIndex < (int)MeshState.MorphPreviewWeights.size(); MorphIndex++)
								{
									HMeshMorphPreviewWeight& Morph = MeshState.MorphPreviewWeights[MorphIndex];
									ImGui::TableNextRow();
									ImGui::TableNextColumn();
									ImGui::TextDisabled("%d", MorphIndex);
									ImGui::TableNextColumn();
									ImGui::TextUnformatted(Morph.Name.c_str());
									ImGui::TableNextColumn();
									ImGui::Text("%d", CountMeshPrimitivesWithMorphTarget(*MeshState.CurrentMesh, MorphIndex));
									ImGui::TableNextColumn();
									const std::string Streams = GetMeshMorphStreamSummary(*MeshState.CurrentMesh, MorphIndex);
									ImGui::TextUnformatted(Streams.c_str());
									ImGui::TableNextColumn();
									ImGui::Text("%.3f", GetMeshMorphDefaultWeight(*MeshState.CurrentMesh, MorphIndex));
									ImGui::TableNextColumn();
									ImGui::PushID(MorphIndex);
									ImGui::SetNextItemWidth(-FLT_MIN);
									ImGui::SliderFloat("##MorphWeight", &Morph.Weight, -1.0f, 1.0f, "%.3f");
									ImGui::PopID();
								}

								ImGui::EndTable();
							}
						}
						ImGui::Separator();

						Editor::SectionTitle("Import Settings");
						if (Editor::Reflection_EditStructContents((char*)&MeshState.CurrentMesh->ImportSettings, Reflection::FindStruct<MeshImportSettings>()))
							MeshState.PendingRefresh = true;

						Editor::SectionTitle("Lightmap");
						DrawMeshLightmapSection(MeshState, World, FindMeshField("LightmapScale"));

						// Defaults for every placement of the mesh; instances can override shadow casting
						Editor::SectionTitle("Rendering");
						ImGui::PushID("MeshRendering");
						for (const char* FieldName : { "CastShadows", "FoliageGround" })
						{
							if (const Reflection::Field* Field = FindMeshField(FieldName))
								Editor::Reflection_EditObjectField((char*)MeshState.CurrentMesh, *Field);
						}
						ImGui::PopID();

						Editor::SectionTitle("Collision Settings");
						Editor::Reflection_EditStructContents((char*)&MeshState.CurrentMesh->DefaultCollisionSettings, Reflection::FindStruct<HCollisionSettings>());

						Editor::SectionTitle("Sockets");
						if (const Reflection::Field* SocketsField = FindMeshField("Sockets"))
						{
							if (Editor::Reflection_EditObjectField((char*)MeshState.CurrentMesh, *SocketsField))
								MeshState.PreviewGeometryDirty = true;
						}

						Editor::SectionTitle("Primitives");
						if (const Reflection::Field* PrimitivesField = FindMeshField("Primitives"))
						{
							if (Editor::Reflection_EditObjectField((char*)MeshState.CurrentMesh, *PrimitivesField))
								MeshState.PreviewGeometryDirty = true;
						}
					}
				}
				ImGui::EndChild();

				ImGui::EndTable();
			}
		}
		ImGui::EndChild();
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Material editor

	static constexpr HPreviewOrbit MaterialPreviewOrbit = { .Yaw = 50.0f, .Pitch = -50.0f, .Distance = 2.75f, .MinDistance = 1.25f, .MaxDistance = 8.0f };

	HMaterialEditorState::HMaterialEditorState()
	{
		Preview.Orbit = MaterialPreviewOrbit;
	}

	Material* GetEditedMaterial(HMaterialEditorState& MaterialState)
	{
		return MaterialState.CurrentMaterialStandalone ? MaterialState.CurrentMaterialStandalone : MaterialState.CurrentMaterial.Get();
	}

	static AssetRef<Mesh2> CreateGeneratedMaterialPreviewMesh(EngineWorld& World, const std::string& AssetName, HMaterialEditorState::EPreviewShape Shape)
	{
		CPUMeshResource Mesh;

		if (Shape == HMaterialEditorState::EPreviewShape::Sphere)
		{
			constexpr int LatitudeSegments = 24;
			constexpr int LongitudeSegments = 48;
			constexpr float Pi = 3.14159265358979323846f;

			Mesh.Vertices.reserve((LatitudeSegments + 1) * (LongitudeSegments + 1));
			Mesh.Normals.reserve((LatitudeSegments + 1) * (LongitudeSegments + 1));
			Mesh.UV1.reserve((LatitudeSegments + 1) * (LongitudeSegments + 1));
			Mesh.Indices.reserve(LatitudeSegments * LongitudeSegments * 6);

			for (int Latitude = 0; Latitude <= LatitudeSegments; Latitude++)
			{
				const float V = Latitude / (float)LatitudeSegments;
				const float Phi = V * Pi;

				for (int Longitude = 0; Longitude <= LongitudeSegments; Longitude++)
				{
					const float U = Longitude / (float)LongitudeSegments;
					const float Theta = U * Pi * 2.0f;

					const Vector3 Normal(
						sinf(Phi) * cosf(Theta),
						cosf(Phi),
						sinf(Phi) * sinf(Theta));

					Mesh.Vertices.push_back(Normal);
					Mesh.Normals.push_back(Normal);
					Mesh.UV1.push_back(Vector2(U, 1.0f - V));
				}
			}

			for (int Latitude = 0; Latitude < LatitudeSegments; Latitude++)
			{
				for (int Longitude = 0; Longitude < LongitudeSegments; Longitude++)
				{
					const u32 Row0 = Latitude * (LongitudeSegments + 1);
					const u32 Row1 = (Latitude + 1) * (LongitudeSegments + 1);

					const u32 I0 = Row0 + Longitude;
					const u32 I1 = Row0 + Longitude + 1;
					const u32 I2 = Row1 + Longitude;
					const u32 I3 = Row1 + Longitude + 1;

					Mesh.Indices.push_back(I0);
					Mesh.Indices.push_back(I1);
					Mesh.Indices.push_back(I2);

					Mesh.Indices.push_back(I1);
					Mesh.Indices.push_back(I3);
					Mesh.Indices.push_back(I2);
				}
			}
		}
		else if (Shape == HMaterialEditorState::EPreviewShape::Cube)
		{
			const Vector3 FaceNormals[] =
			{
				Vector3(1, 0, 0), Vector3(-1, 0, 0), Vector3(0, 1, 0),
				Vector3(0, -1, 0), Vector3(0, 0, 1), Vector3(0, 0, -1)
			};
			const Vector3 FaceTangents[] =
			{
				Vector3(0, 0, -1), Vector3(0, 0, 1), Vector3(1, 0, 0),
				Vector3(1, 0, 0), Vector3(1, 0, 0), Vector3(-1, 0, 0)
			};
			const Vector3 FaceBitangents[] =
			{
				Vector3(0, 1, 0), Vector3(0, 1, 0), Vector3(0, 0, -1),
				Vector3(0, 0, 1), Vector3(0, 1, 0), Vector3(0, 1, 0)
			};

			for (int Face = 0; Face < 6; Face++)
			{
				const Vector3 N = FaceNormals[Face];
				const Vector3 T = FaceTangents[Face];
				const Vector3 B = FaceBitangents[Face];
				const u32 BaseIndex = (u32)Mesh.Vertices.size();

				Mesh.Vertices.push_back((-T - B + N) * 0.5f);
				Mesh.Vertices.push_back(( T - B + N) * 0.5f);
				Mesh.Vertices.push_back(( T + B + N) * 0.5f);
				Mesh.Vertices.push_back((-T + B + N) * 0.5f);

				for (int i = 0; i < 4; i++)
					Mesh.Normals.push_back(N);

				Mesh.UV1.push_back(Vector2(0, 1));
				Mesh.UV1.push_back(Vector2(1, 1));
				Mesh.UV1.push_back(Vector2(1, 0));
				Mesh.UV1.push_back(Vector2(0, 0));

				Mesh.Indices.push_back(BaseIndex + 0);
				Mesh.Indices.push_back(BaseIndex + 1);
				Mesh.Indices.push_back(BaseIndex + 2);
				Mesh.Indices.push_back(BaseIndex + 0);
				Mesh.Indices.push_back(BaseIndex + 2);
				Mesh.Indices.push_back(BaseIndex + 3);
			}
		}
		else
		{
			Mesh.Vertices =
			{
				Vector3(-1.0f, 0.0f, -1.0f),
				Vector3( 1.0f, 0.0f, -1.0f),
				Vector3( 1.0f, 0.0f,  1.0f),
				Vector3(-1.0f, 0.0f,  1.0f),
			};
			Mesh.Normals =
			{
				Vector3(0, 1, 0),
				Vector3(0, 1, 0),
				Vector3(0, 1, 0),
				Vector3(0, 1, 0),
			};
			Mesh.UV1 =
			{
				Vector2(0, 1),
				Vector2(1, 1),
				Vector2(1, 0),
				Vector2(0, 0),
			};
			Mesh.Indices = { 0, 2, 1, 0, 3, 2 };
		}

		std::vector<CPUMeshResource> Primitives;
		Primitives.push_back(std::move(Mesh));
		return World.LoadMesh(std::span<CPUMeshResource>(Primitives.data(), Primitives.size()), AssetName);
	}

	static AssetRef<Mesh2> GetMaterialPreviewMesh(EngineWorld& World, HMaterialEditorState::EPreviewShape Shape)
	{
		switch (Shape)
		{
			case HMaterialEditorState::EPreviewShape::Sphere:
				if (AssetSystem::Get().HasPath("Mesh.__EditorMaterialPreviewSphere"))
					return AssetSystem::Get().GetRefByPath<Mesh2>("Mesh.__EditorMaterialPreviewSphere");
				return CreateGeneratedMaterialPreviewMesh(World, "Mesh.__EditorMaterialPreviewSphere", Shape);
			case HMaterialEditorState::EPreviewShape::Cube:
				if (AssetSystem::Get().HasPath("Mesh.__EditorMaterialPreviewCube"))
					return AssetSystem::Get().GetRefByPath<Mesh2>("Mesh.__EditorMaterialPreviewCube");
				return CreateGeneratedMaterialPreviewMesh(World, "Mesh.__EditorMaterialPreviewCube", Shape);
			case HMaterialEditorState::EPreviewShape::Plane:
			default:
				if (AssetSystem::Get().HasPath("Mesh.__EditorMaterialPreviewPlane"))
					return AssetSystem::Get().GetRefByPath<Mesh2>("Mesh.__EditorMaterialPreviewPlane");
				return CreateGeneratedMaterialPreviewMesh(World, "Mesh.__EditorMaterialPreviewPlane", Shape);
		}
	}

	AssetRef<Mesh2> GetMaterialPreviewSphere(EngineWorld& World)
	{
		return GetMaterialPreviewMesh(World, HMaterialEditorState::EPreviewShape::Sphere);
	}

	static void InitializeMaterialPreview(HMaterialEditorState& MaterialState, EngineWorld& World)
	{
		HPreviewViewport& Preview = MaterialState.Preview;
		if (Preview.IsInitialised())
		{
			return;
		}

		Preview.Initialise(World.Device);
		Preview.AddDefaultMaterial(Vector4(1.0f, 1.0f, 1.0f, 1.0f), 1.0f);
		Preview.AddKeyLight();
	}

	static void SyncMaterialPreviewMesh(HMaterialEditorState& MaterialState, EngineWorld& World)
	{
		HPreviewViewport& Preview = MaterialState.Preview;

		AssetRef<Mesh2> DesiredPreviewMesh = GetMaterialPreviewMesh(World, MaterialState.PreviewShape);
		if (DesiredPreviewMesh.Path != MaterialState.PreviewMesh.Path)
		{
			Preview.RemoveMesh(MaterialState.PreviewMeshInstance);
			MaterialState.PreviewMesh = DesiredPreviewMesh;
		}

		const bool bNeedsInstance =
			!Preview.Scene->IsMeshInstanceValid(MaterialState.PreviewMeshInstance.Handle) &&
			MaterialState.PreviewMesh.IsValid() &&
			!MaterialState.PreviewMesh->Primitives.empty();

		// The generated shapes have no materials of their own, so every primitive uses the default
		// material, which holds the edited material.
		if (bNeedsInstance)
		{
			MaterialState.PreviewMeshInstance = Preview.AddMesh(*MaterialState.PreviewMesh.Get());
		}
	}

	static void SyncMaterialPreviewMaterial(HMaterialEditorState& MaterialState)
	{
		HPreviewViewport& Preview = MaterialState.Preview;

		// A material asset is drawn through its own slot, shared with every other scene, so its
		// edits show everywhere. An unsaved material has no slot: it is mirrored into the
		// preview's default material, which only uploads when the data changed.
		HGPUMaterial DrawnMaterial = Preview.DefaultMaterial;
		if (MaterialState.CurrentMaterialStandalone != nullptr)
		{
			Preview.Scene->Device->Resources->UpdateMaterial(Preview.DefaultMaterial, *MaterialState.CurrentMaterialStandalone);
		}
		else if (const Material* EditedMaterial = GetEditedMaterial(MaterialState))
		{
			DrawnMaterial = EditedMaterial->GPU;
		}

		for (HGPUMaterial& PrimitiveMaterial : MaterialState.PreviewMeshInstance.PrimitiveMaterials)
		{
			PrimitiveMaterial = DrawnMaterial;
		}

		Preview.UpdateMesh(MaterialState.PreviewMeshInstance);
	}

	void UpdateMaterialPreview(HMaterialEditorState& MaterialState, EngineWorld& World)
	{
		InitializeMaterialPreview(MaterialState, World);
		SyncMaterialPreviewMesh(MaterialState, World);
		SyncMaterialPreviewMaterial(MaterialState);

		MaterialState.Preview.BeginFrame();
		MaterialState.Preview.SetOrbitCamera(Vector3(0.0f), 0.01f, 128.0f);
	}

	static void ReleaseMaterialPreviewContent(HMaterialEditorState& MaterialState)
	{
		MaterialState.Preview.RemoveMesh(MaterialState.PreviewMeshInstance);
		MaterialState.PreviewMesh = {};
	}

	void DestroyMaterialEditor(HMaterialEditorState& MaterialState)
	{
		MaterialState.Preview.Destroy();

		MaterialState.PreviewMesh         = {};
		MaterialState.PreviewMeshInstance = {};
	}

	static void ResetMaterialEditorAsset(HMaterialEditorState& MaterialState)
	{
		delete MaterialState.CurrentMaterialStandalone;
		MaterialState.CurrentMaterialStandalone = nullptr;
		MaterialState.CurrentMaterial = {};
	}

	bool OpenMaterialAsset(HMaterialEditorState& MaterialState, const std::string& RelativePath)
	{
		ResetMaterialEditorAsset(MaterialState);
		MaterialState.CurrentMaterial.Path = RelativePath;
		MaterialState.CurrentMaterial.Resolve();
		MaterialState.Preview.Texture = nullptr;
		return GetEditedMaterial(MaterialState) != nullptr;
	}

	static void RefreshEditedMaterial(EngineWorld& World, HMaterialEditorState& MaterialState)
	{
		Material* EditedMaterial = GetEditedMaterial(MaterialState);
		if (EditedMaterial == nullptr)
			return;

		AssetSystem::Get().ResolveStructAssetReferences(Reflection::FindStruct<Material>(), EditedMaterial);

		// an unsaved material is mirrored into the preview every frame instead
		if (MaterialState.CurrentMaterialStandalone == nullptr)
		{
			World.RefreshMaterial(EditedMaterial);
		}
	}

	// Colours to start from: they fill in the colour, tint and clarity, and leave the ripples
	static bool DrawWaterPresets(MaterialWaterSettings& Water)
	{
		bool Changed = false;
		ImGui::PushID("WaterPresets");
		ImGui::SetNextItemWidth(-FLT_MIN);
		if (ImGui::BeginCombo("##Preset", "Water colour presets"))
		{
			for (const WaterPreset& Preset : GetWaterPresets())
			{
				ImGui::PushID(Preset.Name);
				if (ImGui::Selectable(Preset.Name))
				{
					Water.SetColour(Preset.Absorption, Preset.Scattering);
					Changed = true;
				}
				ImGui::PopID();
			}
			ImGui::EndCombo();
		}
		ImGui::PopID();
		return Changed;
	}

	void DrawMaterialWorkspace(EngineWorld& World, HMaterialEditorState& MaterialState, const HDocumentHost<HMaterialEditorState>& Host)
	{
		std::filesystem::path DefaultPath = std::filesystem::path(GCurrentProject->BasePath + "/Data/Materials/");
		std::filesystem::create_directories(DefaultPath);

		ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f, 6.0f));
		if (ImGui::Button(ICON_PLUS " New"))
		{
			HMaterialEditorState& Document = Host.Create();
			Document.CurrentMaterialStandalone = new Material();
			Document.CurrentMaterialStandalone->AlbedoFactor = Vector4(1.0f, 1.0f, 1.0f, 1.0f);
			Document.CurrentMaterialStandalone->Roughness = 1.0f;
			Document.CurrentMaterialStandalone->Metallic = 0.0f;
		}
		ImGui::SameLine();
		if (ImGui::Button(ICON_FOLDER_OPEN " Open"))
		{
			char* Path = nullptr;
			nfdresult_t Result = NFD_OpenDialog("mat", DefaultPath.make_preferred().string().c_str(), &Path);
			if (Result == NFD_OKAY)
			{
				const std::string RelativePath = AssetSystem::Get().MakePathRelativeToBakedFolder(Path);
				if (Host.Find(RelativePath) == nullptr)
				{
					HMaterialEditorState& Document = Host.Create();
					if (!OpenMaterialAsset(Document, RelativePath))
						Host.Close(Document);
				}
			}
		}
		ImGui::SameLine();
		if (ImGui::Button(ICON_SAVE " Save") && GetEditedMaterial(MaterialState))
		{
			std::filesystem::path SavePath;
			if (!MaterialState.CurrentMaterial.Path.empty())
			{
				SavePath = std::filesystem::path(GCurrentProject->DataPath) / MaterialState.CurrentMaterial.Path;
			}
			else
			{
				char* Path = nullptr;
				nfdresult_t Result = NFD_SaveDialog("mat", DefaultPath.make_preferred().string().c_str(), &Path);
				if (Result == NFD_OKAY)
				{
					SavePath = Path;
					if (SavePath.extension() != ".mat")
						SavePath += ".mat";
				}
			}

			if (!SavePath.empty())
			{
				std::filesystem::create_directories(SavePath.parent_path());
				MaterialState.CurrentMaterial.Path = AssetSystem::Get().MakePathRelativeToBakedFolder(SavePath.string());

				nlohmann::json Json;
				Reflection_SerialiseStructJson((char*)GetEditedMaterial(MaterialState), Reflection::FindStruct<Material>(), Json);
				std::ofstream(SavePath) << std::setw(4) << Json;
			}
		}
		ImGui::PopStyleVar();

		ImGui::Spacing();
		const ImVec2 WorkspaceSize = ImGui::GetContentRegionAvail();
		if (ImGui::BeginChild("MaterialWorkspaceRoot", WorkspaceSize, false, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse))
		{
			if (ImGui::BeginTable("MaterialWorkspaceLayout", 2, ImGuiTableFlags_Resizable | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_BordersInnerV, ImGui::GetContentRegionAvail()))
			{
				ImGui::TableSetupColumn("PreviewColumn", ImGuiTableColumnFlags_WidthStretch, 1.35f);
				ImGui::TableSetupColumn("PropertiesColumn", ImGuiTableColumnFlags_WidthStretch, 1.0f);
				ImGui::TableNextRow();

				ImGui::TableSetColumnIndex(0);
				if (BeginPreviewPanel("MaterialPreview"))
				{
					DrawPreviewImage(MaterialState.Preview, "Create or open a material", "to start the preview.");

					if (BeginPreviewOverlay("##MaterialPreviewTools"))
					{
						if (Editor::IconButton("##ResetView", ICON_FOCUS, "Reset view"))
							MaterialState.Preview.Orbit = MaterialPreviewOrbit;
						ImGui::SameLine();
						static const char* const ShapeIcons[] = { ICON_CIRCLE, ICON_BOX, ICON_SQUARE };
						static const char* const ShapeTooltips[] = { "Sphere", "Cube", "Plane" };
						int Shape = (int)MaterialState.PreviewShape;
						if (Editor::Segmented("##Shape", Shape, ShapeIcons, ShapeTooltips, 3))
							MaterialState.PreviewShape = (HMaterialEditorState::EPreviewShape)Shape;
						ImGui::SameLine();
						DrawPreviewLightingControls(MaterialState.Preview, "MaterialViewportRenderSettings");
					}
					EndPreviewOverlay();
				}
				ImGui::EndChild();

				ImGui::TableSetColumnIndex(1);
				if (GetEditedMaterial(MaterialState))
					Editor::AssetHeader(ICON_PALETTE, DebugUI::Srgb(0xE0A43A), MaterialState.CurrentMaterial.Path, "Unsaved material");
				else
					Editor::EmptyState("No material loaded", "Create a new one or open one from the toolbar or Assets.");

				if (ImGui::BeginChild("MaterialPropertiesPanel", ImVec2(0.0f, 0.0f), false))
				{
					if (Material* Edited = GetEditedMaterial(MaterialState))
					{
						if (Edited->ShadingMode == MaterialShadingMode::Water && DrawWaterPresets(Edited->Water))
						{
							RefreshEditedMaterial(World, MaterialState);
						}
						if (Editor::Reflection_EditStruct((char*)GetEditedMaterial(MaterialState), Reflection::FindStruct<Material>()))
						{
							RefreshEditedMaterial(World, MaterialState);
						}
					}
				}
				ImGui::EndChild();

				ImGui::EndTable();
			}
		}
		ImGui::EndChild();
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Animation editor

	static constexpr HPreviewOrbit AnimationPreviewOrbit = { .Yaw = 35.0f, .Pitch = -18.0f, .Distance = 4.0f, .MaxPitch = 60.0f, .MinDistance = 0.25f, .MaxDistance = 128.0f, .ZoomStep = 0.25f };

	HAnimationEditorState::HAnimationEditorState()
	{
		Preview.Orbit = AnimationPreviewOrbit;
	}

	static Skeleton* GetAnimationClipSkeleton(HAnimationEditorState& AnimationState)
	{
		return AnimationState.CurrentClip != nullptr ? AnimationState.CurrentClip->Skeleton.Get() : nullptr;
	}

	static const Skeleton* GetAnimationClipSkeleton(const HAnimationEditorState& AnimationState)
	{
		return AnimationState.CurrentClip != nullptr ? AnimationState.CurrentClip->Skeleton.Get() : nullptr;
	}

	static float GetAnimationDuration(const HAnimationEditorState& AnimationState)
	{
		return AnimationState.CurrentClip != nullptr ? Math::Max(AnimationState.CurrentClip->Duration, 0.0f) : 0.0f;
	}

	static float WrapAnimationTime(float Time, float Duration)
	{
		if (Duration <= 0.0f)
			return 0.0f;

		Time = fmodf(Time, Duration);
		if (Time < 0.0f)
			Time += Duration;
		return Time;
	}

	static int CountAnimationJointTrackKeys(const AnimJointTrack& Track)
	{
		return (int)(Track.Translations.size() + Track.Rotations.size() + Track.Scales.size());
	}

	static int CountAnimationClipKeys(const AnimClip& Clip)
	{
		int Count = 0;
		for (const AnimJointTrack& Track : Clip.JointTracks)
			Count += CountAnimationJointTrackKeys(Track);
		for (const AnimMorphTrack& Track : Clip.MorphTracks)
			Count += (int)Track.Weights.size();
		return Count;
	}

	static void ReplaceAnimationEditorClip(HAnimationEditorState& AnimationState, AnimClip* NewClip)
	{
		delete AnimationState.CurrentClip;
		AnimationState.CurrentClip = NewClip;
		AnimationState.Time = 0.0f;
		AnimationState.SelectedJoint = -1;
		AnimationState.Pose = {};

		if (AnimationState.CurrentClip == nullptr)
			return;

		AssetSystem::Get().ResolveStructAssetReferences(Reflection::FindStruct<AnimClip>(), AnimationState.CurrentClip);
		if (Skeleton* SkeletonAsset = GetAnimationClipSkeleton(AnimationState))
			Anim::BuildRestPose(*SkeletonAsset, AnimationState.Pose);
	}

	static void RemoveAnimationPreviewMesh(HAnimationEditorState& AnimationState, EngineWorld& World, size_t MeshIndex)
	{
		COLUMBUS_ASSERT(MeshIndex < AnimationState.PreviewMeshes.size());
		if (MeshIndex >= AnimationState.PreviewMeshes.size())
		{
			return;
		}

		HAnimationPreviewMesh& PreviewMesh = AnimationState.PreviewMeshes[MeshIndex];
		AnimationState.Preview.RemoveMesh(PreviewMesh.Instance);

		if (PreviewMesh.Mesh != nullptr)
		{
			World.DestroyMeshRuntimeResources(PreviewMesh.Mesh);
			delete PreviewMesh.Mesh;
		}

		AnimationState.PreviewMeshes.erase(AnimationState.PreviewMeshes.begin() + MeshIndex);
	}

	static void ClearAnimationPreviewMeshes(HAnimationEditorState& AnimationState, EngineWorld& World)
	{
		while (!AnimationState.PreviewMeshes.empty())
		{
			RemoveAnimationPreviewMesh(AnimationState, World, AnimationState.PreviewMeshes.size() - 1);
		}
	}

	static void ReleaseAnimationPreviewContent(HAnimationEditorState& AnimationState)
	{
		for (HAnimationPreviewMesh& PreviewMesh : AnimationState.PreviewMeshes)
		{
			AnimationState.Preview.RemoveMesh(PreviewMesh.Instance);
		}
	}

	void DestroyAnimationEditor(HAnimationEditorState& AnimationState, EngineWorld& World)
	{
		ClearAnimationPreviewMeshes(AnimationState, World);
		AnimationState.Preview.Destroy();

		delete AnimationState.CurrentClip;
		AnimationState.CurrentClip = nullptr;
		AnimationState.Pose        = {};
	}

	static void InitializeAnimationPreview(HAnimationEditorState& AnimationState, EngineWorld& World)
	{
		HPreviewViewport& Preview = AnimationState.Preview;
		if (Preview.IsInitialised())
		{
			return;
		}

		Preview.Initialise(World.Device);
		Preview.AddDefaultMaterial(Vector4(0.82f, 0.84f, 0.86f, 1.0f), 0.58f);
		Preview.AddKeyLight();
	}

	static void AddAnimationPreviewMesh(HAnimationEditorState& AnimationState, EngineWorld& World, const char* Path)
	{
		InitializeAnimationPreview(AnimationState, World);

		Mesh2* Mesh = LoadMeshAssetFromFile(Path);
		if (Mesh == nullptr)
		{
			return;
		}

		AssetSystem::Get().ResolveStructAssetReferences(Reflection::FindStruct<Mesh2>(), Mesh);
		World.BuildMeshRuntimeResources(Mesh, std::filesystem::path(Path).filename().string());

		HAnimationPreviewMesh PreviewMesh;
		PreviewMesh.Mesh = Mesh;
		PreviewMesh.Path = AssetSystem::Get().MakePathRelativeToBakedFolder(Path);

		PreviewMesh.MorphWeights.resize(Mesh->Morphs.size());
		for (size_t MorphIndex = 0; MorphIndex < Mesh->Morphs.size(); MorphIndex++)
		{
			PreviewMesh.MorphWeights[MorphIndex] = Mesh->Morphs[MorphIndex].DefaultWeight;
		}

		if (const Skeleton* SkeletonAsset = Mesh->Skeleton.Get())
		{
			PreviewMesh.SkinMatrices.resize(SkeletonAsset->Joints.size(), Matrix(1));
		}

		for (const MeshPrimitive& Primitive : Mesh->Primitives)
		{
			COLUMBUS_ASSERT(Primitive.CPU.MorphTargets.size() == Mesh->Morphs.size());
		}

		PreviewMesh.Instance = AnimationState.Preview.AddMesh(*Mesh, PreviewMesh.SkinMatrices, PreviewMesh.MorphWeights);
		AnimationState.PreviewMeshes.push_back(std::move(PreviewMesh));
	}

	static void IncludeAnimationPreviewPoint(bool& bHasBounds, Vector3& MinPoint, Vector3& MaxPoint, const Vector3& Point)
	{
		if (!bHasBounds)
		{
			MinPoint = Point;
			MaxPoint = Point;
			bHasBounds = true;
			return;
		}

		MinPoint = Vector3::Min(MinPoint, Point);
		MaxPoint = Vector3::Max(MaxPoint, Point);
	}

	static void GetAnimationPreviewFrame(const HAnimationEditorState& AnimationState, Vector3& OutTarget, float& OutRadius)
	{
		bool bHasBounds = false;
		Vector3 MinPoint(0.0f);
		Vector3 MaxPoint(0.0f);

		for (const Matrix& JointModel : AnimationState.Pose.Model)
			IncludeAnimationPreviewPoint(bHasBounds, MinPoint, MaxPoint, JointModel.ExtractTranslate());

		for (const HAnimationPreviewMesh& PreviewMesh : AnimationState.PreviewMeshes)
		{
			if (PreviewMesh.Mesh == nullptr)
				continue;

			IncludeAnimationPreviewPoint(bHasBounds, MinPoint, MaxPoint, PreviewMesh.Mesh->BoundingBox.Min);
			IncludeAnimationPreviewPoint(bHasBounds, MinPoint, MaxPoint, PreviewMesh.Mesh->BoundingBox.Max);
		}

		if (!bHasBounds)
		{
			OutTarget = Vector3(0.0f);
			OutRadius = 1.0f;
			return;
		}

		OutTarget = (MinPoint + MaxPoint) * 0.5f;
		OutRadius = Math::Max(0.5f, (MaxPoint - MinPoint).Length() * 0.5f);
	}

	static void FrameAnimationPreviewCamera(HAnimationEditorState& AnimationState)
	{
		Vector3 Target;
		float Radius = 1.0f;
		GetAnimationPreviewFrame(AnimationState, Target, Radius);

		AnimationState.Preview.Orbit.Distance = std::clamp(Radius * 2.6f, 1.5f, 80.0f);
		AnimationState.Preview.Orbit.Yaw = 35.0f;
		AnimationState.Preview.Orbit.Pitch = -18.0f;
	}

	bool OpenAnimationAsset(HAnimationEditorState& AnimationState, const std::string& RelativePath)
	{
		const std::filesystem::path AbsolutePath = std::filesystem::path(GCurrentProject->DataPath) / RelativePath;
		AnimClip* LoadedClip = LoadAnimClipAssetFromFile(AbsolutePath.string().c_str());
		if (LoadedClip == nullptr)
		{
			return false;
		}

		AnimationState.CurrentPath = RelativePath;
		ReplaceAnimationEditorClip(AnimationState, LoadedClip);
		FrameAnimationPreviewCamera(AnimationState);
		return true;
	}

	static int FindMeshMorphIndexByName(const Mesh2& Mesh, const std::string& Name)
	{
		for (int MorphIndex = 0; MorphIndex < (int)Mesh.Morphs.size(); MorphIndex++)
		{
			if (Mesh.Morphs[MorphIndex].Name == Name)
				return MorphIndex;
		}

		return -1;
	}

	static void SampleAnimationPreviewMeshMorphs(const AnimClip& Clip, float Time, HAnimationPreviewMesh& PreviewMesh)
	{
		assert(PreviewMesh.Mesh != nullptr);
		PreviewMesh.MorphWeights.resize(PreviewMesh.Mesh->Morphs.size());
		for (size_t MorphIndex = 0; MorphIndex < PreviewMesh.Mesh->Morphs.size(); MorphIndex++)
			PreviewMesh.MorphWeights[MorphIndex] = PreviewMesh.Mesh->Morphs[MorphIndex].DefaultWeight;

		for (const AnimMorphTrack& Track : Clip.MorphTracks)
		{
			assert(!Track.MorphName.empty());
			const int MeshMorphIndex = FindMeshMorphIndexByName(*PreviewMesh.Mesh, Track.MorphName);
			if (MeshMorphIndex >= 0)
				PreviewMesh.MorphWeights[MeshMorphIndex] = Anim::SampleAnimMorphTrack(Track, Time, PreviewMesh.MorphWeights[MeshMorphIndex]);
		}
	}

	static void UpdateAnimationPreviewMeshSkin(const HAnimationEditorState& AnimationState, HAnimationPreviewMesh& PreviewMesh)
	{
		assert(PreviewMesh.Mesh != nullptr);

		const Skeleton* MeshSkeleton = PreviewMesh.Mesh->Skeleton.Get();
		if (MeshSkeleton == nullptr)
		{
			PreviewMesh.SkinMatrices.clear();
			return;
		}

		const Skeleton* ClipSkeleton = GetAnimationClipSkeleton(AnimationState);
		const SkeletonPose* Pose = nullptr;
		if (ClipSkeleton != nullptr)
		{
			assert(ClipSkeleton == MeshSkeleton);
			Pose = &AnimationState.Pose;
		}

		SkeletonPose RestPose;
		if (Pose == nullptr)
		{
			Anim::BuildRestPose(*MeshSkeleton, RestPose);
			Pose = &RestPose;
		}

		assert(Pose->Model.size() == MeshSkeleton->Joints.size());
		PreviewMesh.SkinMatrices.resize(MeshSkeleton->Joints.size());
		for (size_t JointIndex = 0; JointIndex < MeshSkeleton->Joints.size(); JointIndex++)
			PreviewMesh.SkinMatrices[JointIndex] = Pose->Model[JointIndex] * MeshSkeleton->Joints[JointIndex].InverseBind;
	}

	static void AddAnimationSkeletonPreview(DebugRender& Debug, const Skeleton& SkeletonAsset, const SkeletonPose& Pose, int SelectedJoint)
	{
		if (SkeletonAsset.Joints.empty())
			return;

		float Radius = 1.0f;
		bool bHasBounds = false;
		Vector3 MinPoint(0.0f);
		Vector3 MaxPoint(0.0f);
		for (const Matrix& JointModel : Pose.Model)
			IncludeAnimationPreviewPoint(bHasBounds, MinPoint, MaxPoint, JointModel.ExtractTranslate());
		if (bHasBounds)
		{
			Radius = Math::Max(0.5f, (MaxPoint - MinPoint).Length() * 0.5f);
		}

		const float JointRadius = Math::Max(0.01f, Radius * 0.018f);
		const float SelectedRadius = JointRadius * 1.85f;
		const float LineWidth = Math::Max(0.006f, Radius * 0.006f);
		const Vector4 BoneColour(0.12f, 0.82f, 1.0f, 0.98f);
		const Vector4 JointColour(1.0f, 0.88f, 0.18f, 0.98f);
		const Vector4 SelectedColour(1.0f, 0.28f, 0.18f, 1.0f);

		for (int JointIndex = 0; JointIndex < (int)SkeletonAsset.Joints.size(); JointIndex++)
		{
			assert(JointIndex < (int)Pose.Model.size());

			const Vector3 JointPosition = Pose.Model[JointIndex].ExtractTranslate();
			const bool bSelected = JointIndex == SelectedJoint;
			Debug.AddSphere(JointPosition, bSelected ? SelectedRadius : JointRadius, bSelected ? SelectedColour : JointColour, false, false);

			const int ParentIndex = SkeletonAsset.Joints[JointIndex].Parent;
			if (ParentIndex < 0)
				continue;

			assert(ParentIndex < (int)Pose.Model.size());
			const Vector3 ParentPosition = Pose.Model[ParentIndex].ExtractTranslate();
			if (ParentPosition.DistanceSquare(JointPosition) > 0.000001f)
				Debug.AddLineFromTo(ParentPosition, JointPosition, LineWidth, bSelected ? SelectedColour : BoneColour, false, false);
		}
	}

	void UpdateAnimationPreview(HAnimationEditorState& AnimationState, EngineWorld& World, float DeltaTime)
	{
		InitializeAnimationPreview(AnimationState, World);

		// Meshes removed while another document had the preview.
		for (HAnimationPreviewMesh& PreviewMesh : AnimationState.PreviewMeshes)
		{
			if (PreviewMesh.Mesh != nullptr && !AnimationState.Preview.Scene->IsMeshInstanceValid(PreviewMesh.Instance.Handle))
				PreviewMesh.Instance = AnimationState.Preview.AddMesh(*PreviewMesh.Mesh, PreviewMesh.SkinMatrices, PreviewMesh.MorphWeights);
		}

		const float Duration = GetAnimationDuration(AnimationState);
		if (AnimationState.bPlaying && Duration > 0.0f)
		{
			AnimationState.Time += DeltaTime * AnimationState.Speed;
			if (AnimationState.bLoop)
			{
				AnimationState.Time = WrapAnimationTime(AnimationState.Time, Duration);
			}
			else if (AnimationState.Time < 0.0f || AnimationState.Time > Duration)
			{
				AnimationState.Time = Math::Clamp(AnimationState.Time, 0.0f, Duration);
				AnimationState.bPlaying = false;
			}
		}
		else if (Duration > 0.0f)
		{
			AnimationState.Time = Math::Clamp(AnimationState.Time, 0.0f, Duration);
		}

		if (Skeleton* SkeletonAsset = GetAnimationClipSkeleton(AnimationState))
		{
			Anim::SampleAnimClip(*SkeletonAsset, AnimationState.CurrentClip, AnimationState.Time, AnimationState.Pose);
		}
		else
		{
			AnimationState.Pose = {};
		}

		HPreviewViewport& Preview = AnimationState.Preview;

		for (HAnimationPreviewMesh& PreviewMesh : AnimationState.PreviewMeshes)
		{
			UpdateAnimationPreviewMeshSkin(AnimationState, PreviewMesh);
			if (AnimationState.CurrentClip != nullptr)
			{
				SampleAnimationPreviewMeshMorphs(*AnimationState.CurrentClip, AnimationState.Time, PreviewMesh);
			}

			Preview.UpdateMesh(PreviewMesh.Instance, PreviewMesh.SkinMatrices, PreviewMesh.MorphWeights);
		}

		Vector3 Target;
		float   Radius = 1.0f;
		GetAnimationPreviewFrame(AnimationState, Target, Radius);

		const float NearPlane = Math::Clamp(Radius * 0.02f, 0.01f, 2.0f);
		const float FarPlane  = Math::Max(64.0f, Preview.Orbit.Distance + Radius * 10.0f);

		Preview.BeginFrame();
		Preview.SetOrbitCamera(Target, NearPlane, FarPlane);

		if (AnimationState.bShowSkeleton)
		{
			if (const Skeleton* SkeletonAsset = GetAnimationClipSkeleton(AnimationState))
			{
				AddAnimationSkeletonPreview(Preview.View.DebugRender, *SkeletonAsset, AnimationState.Pose, AnimationState.SelectedJoint);
			}
		}
	}

	static bool SkeletonJointHasChildren(const Skeleton& SkeletonAsset, int JointIndex)
	{
		for (const SkeletonJoint& Joint : SkeletonAsset.Joints)
		{
			if (Joint.Parent == JointIndex)
				return true;
		}

		return false;
	}

	static void DrawAnimationSkeletonJointNode(HAnimationEditorState& AnimationState, const Skeleton& SkeletonAsset, int JointIndex)
	{
		const SkeletonJoint& Joint = SkeletonAsset.Joints[JointIndex];
		const bool bHasChildren = SkeletonJointHasChildren(SkeletonAsset, JointIndex);
		ImGuiTreeNodeFlags Flags = ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_OpenOnDoubleClick | ImGuiTreeNodeFlags_SpanAvailWidth;
		if (AnimationState.SelectedJoint == JointIndex)
			Flags |= ImGuiTreeNodeFlags_Selected;
		if (!bHasChildren)
			Flags |= ImGuiTreeNodeFlags_Leaf | ImGuiTreeNodeFlags_NoTreePushOnOpen;

		ImGui::PushID(JointIndex);
		const bool bOpen = ImGui::TreeNodeEx("Joint", Flags, "%s", Joint.Name.empty() ? "<unnamed>" : Joint.Name.c_str());
		if (ImGui::IsItemClicked())
			AnimationState.SelectedJoint = JointIndex;

		if (bOpen && bHasChildren)
		{
			for (int ChildIndex = 0; ChildIndex < (int)SkeletonAsset.Joints.size(); ChildIndex++)
			{
				if (SkeletonAsset.Joints[ChildIndex].Parent == JointIndex)
					DrawAnimationSkeletonJointNode(AnimationState, SkeletonAsset, ChildIndex);
			}
			ImGui::TreePop();
		}
		ImGui::PopID();
	}

	static void DrawAnimationSkeletonHierarchy(HAnimationEditorState& AnimationState, const Skeleton* SkeletonAsset)
	{
		if (SkeletonAsset == nullptr || SkeletonAsset->Joints.empty())
		{
			ImGui::TextDisabled("No skeleton.");
			return;
		}

		for (int JointIndex = 0; JointIndex < (int)SkeletonAsset->Joints.size(); JointIndex++)
		{
			if (SkeletonAsset->Joints[JointIndex].Parent < 0)
				DrawAnimationSkeletonJointNode(AnimationState, *SkeletonAsset, JointIndex);
		}
	}

	static void DrawAnimationSelectedJoint(HAnimationEditorState& AnimationState, const Skeleton* SkeletonAsset)
	{
		if (SkeletonAsset == nullptr || AnimationState.SelectedJoint < 0)
			return;

		assert(AnimationState.SelectedJoint < (int)SkeletonAsset->Joints.size());
		const SkeletonJoint& Joint = SkeletonAsset->Joints[AnimationState.SelectedJoint];
		Editor::SectionTitle("Selected Joint");
		Editor::PropertyText("Index", "%d", AnimationState.SelectedJoint);
		Editor::PropertyText("Name", "%s", Joint.Name.empty() ? "<unnamed>" : Joint.Name.c_str());
		Editor::PropertyText("Parent", "%d", Joint.Parent);
		Editor::PropertyText("Rest T", "%.3f %.3f %.3f", Joint.RestLocal.Position.X, Joint.RestLocal.Position.Y, Joint.RestLocal.Position.Z);
		Editor::PropertyText("Rest S", "%.3f %.3f %.3f", Joint.RestLocal.Scale.X, Joint.RestLocal.Scale.Y, Joint.RestLocal.Scale.Z);
	}

	static void DrawAnimationPreviewMeshList(HAnimationEditorState& AnimationState, EngineWorld& World)
	{
		Editor::SectionTitle("Preview Meshes");
		if (ImGui::Button(ICON_PLUS " Add Mesh"))
		{
			char* Path = nullptr;
			std::filesystem::path DefaultPath = std::filesystem::path(GCurrentProject->DataPath) / "Meshes";
			nfdresult_t Result = NFD_OpenDialog("cas", DefaultPath.make_preferred().string().c_str(), &Path);
			if (Result == NFD_OKAY)
			{
				AddAnimationPreviewMesh(AnimationState, World, Path);
				FrameAnimationPreviewCamera(AnimationState);
			}
		}

		if (AnimationState.PreviewMeshes.empty())
		{
			ImGui::TextDisabled("No preview meshes loaded.");
			return;
		}

		int RemoveIndex = -1;
		if (ImGui::BeginTable("AnimationPreviewMeshes", 5, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp))
		{
			ImGui::TableSetupColumn("Mesh", ImGuiTableColumnFlags_WidthStretch, 1.65f);
			ImGui::TableSetupColumn("Prims", ImGuiTableColumnFlags_WidthStretch, 0.45f);
			ImGui::TableSetupColumn("Joints", ImGuiTableColumnFlags_WidthStretch, 0.45f);
			ImGui::TableSetupColumn("Morphs", ImGuiTableColumnFlags_WidthStretch, 0.50f);
			ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthStretch, 0.35f);
			ImGui::TableHeadersRow();

			for (int MeshIndex = 0; MeshIndex < (int)AnimationState.PreviewMeshes.size(); MeshIndex++)
			{
				HAnimationPreviewMesh& PreviewMesh = AnimationState.PreviewMeshes[MeshIndex];
				assert(PreviewMesh.Mesh != nullptr);

				ImGui::TableNextRow();
				ImGui::TableNextColumn();
				ImGui::TextUnformatted(PreviewMesh.Path.empty() ? "<mesh>" : PreviewMesh.Path.c_str());
				ImGui::TableNextColumn();
				ImGui::Text("%d", (int)PreviewMesh.Mesh->Primitives.size());
				ImGui::TableNextColumn();
				const Skeleton* MeshSkeleton = PreviewMesh.Mesh->Skeleton.Get();
				ImGui::Text("%d", MeshSkeleton != nullptr ? (int)MeshSkeleton->Joints.size() : 0);
				ImGui::TableNextColumn();
				ImGui::Text("%d", (int)PreviewMesh.Mesh->Morphs.size());
				ImGui::TableNextColumn();
				ImGui::PushID(MeshIndex);
				if (ImGui::SmallButton(ICON_TRASH))
					RemoveIndex = MeshIndex;
				ImGui::PopID();
			}

			ImGui::EndTable();
		}

		if (RemoveIndex >= 0)
			RemoveAnimationPreviewMesh(AnimationState, World, (size_t)RemoveIndex);
	}

	static void DrawAnimationProperties(HAnimationEditorState& AnimationState, EngineWorld& World)
	{
		if (AnimationState.CurrentClip == nullptr)
		{
			Editor::EmptyState("No animation loaded", "Open one from the toolbar or Assets.");
			return;
		}

		const AnimClip& Clip = *AnimationState.CurrentClip;
		const Skeleton* SkeletonAsset = GetAnimationClipSkeleton(AnimationState);

		Editor::AssetHeader(ICON_FILM, DebugUI::Srgb(0x5DB55F), AnimationState.CurrentPath, "Unsaved animation");
		Editor::PropertyText("Duration", "%.3fs", Clip.Duration);
		Editor::PropertyText("Joint Tracks", "%d", (int)Clip.JointTracks.size());
		Editor::PropertyText("Morph Tracks", "%d", (int)Clip.MorphTracks.size());
		Editor::PropertyText("Keys", "%d", CountAnimationClipKeys(Clip));
		Editor::PropertyText("Skeleton", "%s", Clip.Skeleton.Path.empty() ? "<none>" : Clip.Skeleton.Path.c_str());
		Editor::PropertyText("Joints", "%d", SkeletonAsset != nullptr ? (int)SkeletonAsset->Joints.size() : 0);

		Editor::SectionTitle("Skeleton");
		if (ImGui::BeginChild("AnimationSkeletonHierarchy", ImVec2(0.0f, 240.0f), true))
			DrawAnimationSkeletonHierarchy(AnimationState, SkeletonAsset);
		ImGui::EndChild();

		DrawAnimationSelectedJoint(AnimationState, SkeletonAsset);

		ImGui::Separator();
		DrawAnimationPreviewMeshList(AnimationState, World);
	}

	static void DrawAnimationTimelineKey(ImDrawList* DrawList, const ImVec2& Center, float Size, ImU32 Fill, ImU32 Outline)
	{
		const ImVec2 Points[4] =
		{
			ImVec2(Center.x, Center.y - Size),
			ImVec2(Center.x + Size, Center.y),
			ImVec2(Center.x, Center.y + Size),
			ImVec2(Center.x - Size, Center.y),
		};
		DrawList->AddQuadFilled(Points[0], Points[1], Points[2], Points[3], Fill);
		DrawList->AddQuad(Points[0], Points[1], Points[2], Points[3], Outline, 1.0f);
	}

	template <typename KeyType>
	static void DrawAnimationTimelineKeys(ImDrawList* DrawList, const std::vector<KeyType>& Keys, float Duration, const ImVec2& Min, float Width, float Y, ImU32 Colour)
	{
		if (Duration <= 0.0f)
			return;

		for (const KeyType& Key : Keys)
		{
			const float X = Min.x + Math::Clamp(Key.Time / Duration, 0.0f, 1.0f) * Width;
			DrawAnimationTimelineKey(DrawList, ImVec2(X, Y), 4.5f, Colour, DebugUI::SrgbU32(0x0C0E12));
		}
	}

	static void DrawAnimationTimelineTrackBackground(ImDrawList* DrawList, const ImVec2& Min, const ImVec2& Max, int RowIndex)
	{
		const ImU32 Fill = (RowIndex % 2) == 0 ? DebugUI::SrgbU32(0x181B1F) : DebugUI::SrgbU32(0x1D2025);
		DrawList->AddRectFilled(Min, Max, Fill);
		DrawList->AddLine(ImVec2(Min.x, Max.y), Max, DebugUI::SrgbU32(0x2E3239), 1.0f);
	}

	static void DrawAnimationTimeline(HAnimationEditorState& AnimationState)
	{
		const float Duration = GetAnimationDuration(AnimationState);
		if (Editor::IconButton("##AnimRewind", ICON_SKIP_BACK, "Back to the start"))
		{
			AnimationState.Time = 0.0f;
			AnimationState.bPlaying = false;
		}
		ImGui::SameLine();
		if (Editor::IconButton("##AnimStepBack", ICON_STEP_BACK, "Previous frame (1/60 s)"))
			AnimationState.Time = Math::Clamp(AnimationState.Time - 1.0f / 60.0f, 0.0f, Duration);
		ImGui::SameLine();
		if (Editor::IconButton("##AnimPlayBack", ICON_REWIND, "Play backwards", AnimationState.bPlaying && AnimationState.Speed < 0.0f))
		{
			AnimationState.Speed = -Math::Max(Math::Abs(AnimationState.Speed), 1.0f);
			AnimationState.bPlaying = true;
		}
		ImGui::SameLine();
		if (Editor::IconButton("##AnimPlay", AnimationState.bPlaying ? ICON_PAUSE : ICON_PLAY, AnimationState.bPlaying ? "Pause" : "Play", AnimationState.bPlaying))
			AnimationState.bPlaying = !AnimationState.bPlaying;
		ImGui::SameLine();
		if (Editor::IconButton("##AnimPlayForward", ICON_FAST_FORWARD, "Play forwards", AnimationState.bPlaying && AnimationState.Speed > 0.0f))
		{
			AnimationState.Speed = Math::Max(Math::Abs(AnimationState.Speed), 1.0f);
			AnimationState.bPlaying = true;
		}
		ImGui::SameLine();
		if (Editor::IconButton("##AnimStepForward", ICON_STEP_FORWARD, "Next frame (1/60 s)"))
			AnimationState.Time = Math::Clamp(AnimationState.Time + 1.0f / 60.0f, 0.0f, Duration);
		ImGui::SameLine();
		if (Editor::IconButton("##AnimLoop", ICON_REFRESH, "Loop", AnimationState.bLoop))
			AnimationState.bLoop = !AnimationState.bLoop;
		ImGui::SameLine();
		Editor::ToolbarDivider();
		ImGui::SameLine();
		ImGui::SetNextItemWidth(130.0f);
		ImGui::SliderFloat("##Speed", &AnimationState.Speed, -4.0f, 4.0f, "Speed %.2fx");
		ImGui::SameLine();
		ImGui::SetNextItemWidth(260.0f);
		ImGui::SliderFloat("##Time", &AnimationState.Time, 0.0f, Math::Max(Duration, 0.001f), "%.3f s");
		ImGui::SameLine();
		ImGui::AlignTextToFramePadding();
		ImGui::PushFont(DebugUI::GetFont(DebugUI::EFont::Mono), 0.0f);
		Editor::TextFaint("/ %.3f s", Duration);
		ImGui::PopFont();

		ImGui::Spacing();
		if (AnimationState.CurrentClip == nullptr)
		{
			Editor::EmptyState("No tracks to show", "Open an animation to see its keys.");
			return;
		}

		const AnimClip& Clip = *AnimationState.CurrentClip;
		const int TrackCount = (int)(Clip.JointTracks.size() + Clip.MorphTracks.size());
		if (TrackCount == 0)
		{
			ImGui::TextDisabled("No tracks.");
			return;
		}

		if (ImGui::BeginChild("AnimationTimelineRows", ImVec2(0.0f, 0.0f), true, ImGuiWindowFlags_HorizontalScrollbar))
		{
			const float LabelWidth = 260.0f;
			const float RowHeight = 24.0f;
			const float HeaderHeight = 22.0f;
			const ImVec2 Available = ImGui::GetContentRegionAvail();
			const ImVec2 CanvasSize(
				Math::Max(Available.x, LabelWidth + 360.0f),
				Math::Max(Available.y, HeaderHeight + RowHeight * TrackCount));

			ImGui::InvisibleButton("##AnimationTimelineCanvas", CanvasSize, ImGuiButtonFlags_MouseButtonLeft);
			const bool bTimelineHovered = ImGui::IsItemHovered();
			const ImVec2 CanvasMin = ImGui::GetItemRectMin();
			const ImVec2 CanvasMax = ImGui::GetItemRectMax();
			const float TrackMinX = CanvasMin.x + LabelWidth;
			const float TrackWidth = Math::Max(1.0f, CanvasMax.x - TrackMinX - 8.0f);
			const float TrackMaxX = TrackMinX + TrackWidth;

			if (Duration > 0.0f && bTimelineHovered && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 0.0f))
			{
				const float MouseX = ImGui::GetIO().MousePos.x;
				if (MouseX >= TrackMinX && MouseX <= TrackMaxX)
				{
					AnimationState.Time = Math::Clamp((MouseX - TrackMinX) / TrackWidth, 0.0f, 1.0f) * Duration;
					AnimationState.bPlaying = false;
				}
			}

			ImDrawList* DrawList = ImGui::GetWindowDrawList();
			DrawList->AddRectFilled(CanvasMin, CanvasMax, DebugUI::SrgbU32(0x121418));
			DrawList->AddRectFilled(ImVec2(CanvasMin.x, CanvasMin.y), ImVec2(CanvasMax.x, CanvasMin.y + HeaderHeight), DebugUI::SrgbU32(0x1F2329));
			DrawList->AddText(ImVec2(CanvasMin.x + 8.0f, CanvasMin.y + 4.0f), DebugUI::SrgbU32(0xACB3BE), "Track");
			DrawList->AddText(ImVec2(TrackMinX + 4.0f, CanvasMin.y + 4.0f), DebugUI::SrgbU32(0xACB3BE), "Keys");
			DrawList->AddLine(ImVec2(TrackMinX, CanvasMin.y), ImVec2(TrackMinX, CanvasMax.y), DebugUI::SrgbU32(0x373D46), 1.0f);

			int RowIndex = 0;
			const auto DrawJointTrack = [&](const AnimJointTrack& Track)
			{
				const float RowY = CanvasMin.y + HeaderHeight + RowHeight * RowIndex;
				const ImVec2 RowMin(CanvasMin.x, RowY);
				const ImVec2 RowMax(CanvasMax.x, RowY + RowHeight);
				DrawAnimationTimelineTrackBackground(DrawList, RowMin, RowMax, RowIndex);

				const std::string Label = std::string(ICON_BONE " ") + (Track.JointName.empty() ? ("Joint " + std::to_string(Track.JointIndex)) : Track.JointName);
				DrawList->AddText(ImVec2(CanvasMin.x + 8.0f, RowY + 4.0f), DebugUI::SrgbU32(0xE0E5ED), Label.c_str());
				const float CenterY = RowY + RowHeight * 0.5f;
				DrawAnimationTimelineKeys(DrawList, Track.Translations, Duration, ImVec2(TrackMinX, RowY), TrackWidth, CenterY - 5.0f, DebugUI::SrgbU32(0xFFC254));
				DrawAnimationTimelineKeys(DrawList, Track.Rotations, Duration, ImVec2(TrackMinX, RowY), TrackWidth, CenterY, DebugUI::SrgbU32(0x60B0FF));
				DrawAnimationTimelineKeys(DrawList, Track.Scales, Duration, ImVec2(TrackMinX, RowY), TrackWidth, CenterY + 5.0f, DebugUI::SrgbU32(0x75DC7E));
				RowIndex++;
			};

			const auto DrawMorphTrack = [&](const AnimMorphTrack& Track)
			{
				const float RowY = CanvasMin.y + HeaderHeight + RowHeight * RowIndex;
				const ImVec2 RowMin(CanvasMin.x, RowY);
				const ImVec2 RowMax(CanvasMax.x, RowY + RowHeight);
				DrawAnimationTimelineTrackBackground(DrawList, RowMin, RowMax, RowIndex);

				const std::string Label = std::string(ICON_SLIDERS " ") + (Track.MorphName.empty() ? ("Morph " + std::to_string(Track.MorphIndex)) : Track.MorphName);
				DrawList->AddText(ImVec2(CanvasMin.x + 8.0f, RowY + 4.0f), DebugUI::SrgbU32(0xE0E5ED), Label.c_str());
				DrawAnimationTimelineKeys(DrawList, Track.Weights, Duration, ImVec2(TrackMinX, RowY), TrackWidth, RowY + RowHeight * 0.5f, DebugUI::SrgbU32(0xE17EFF));
				RowIndex++;
			};

			for (const AnimJointTrack& Track : Clip.JointTracks)
				DrawJointTrack(Track);
			for (const AnimMorphTrack& Track : Clip.MorphTracks)
				DrawMorphTrack(Track);

			if (Duration > 0.0f)
			{
				const float TimeX = TrackMinX + Math::Clamp(AnimationState.Time / Duration, 0.0f, 1.0f) * TrackWidth;
				DrawList->AddLine(ImVec2(TimeX, CanvasMin.y), ImVec2(TimeX, CanvasMax.y), DebugUI::SrgbU32(0xFF5C46), 2.0f);
			}
		}
		ImGui::EndChild();
	}

	void DrawAnimationWorkspace(EngineWorld& World, HAnimationEditorState& AnimationState, const HDocumentHost<HAnimationEditorState>& Host)
	{
		std::filesystem::path DefaultPath = std::filesystem::path(GCurrentProject->DataPath) / "Animations";
		std::filesystem::create_directories(DefaultPath);

		ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f, 6.0f));
		if (ImGui::Button(ICON_FOLDER_OPEN " Open"))
		{
			char* Path = nullptr;
			nfdresult_t Result = NFD_OpenDialog("canim", DefaultPath.make_preferred().string().c_str(), &Path);
			if (Result == NFD_OKAY)
			{
				const std::string RelativePath = AssetSystem::Get().MakePathRelativeToBakedFolder(Path);
				if (Host.Find(RelativePath) == nullptr)
				{
					if (AnimClip* LoadedClip = LoadAnimClipAssetFromFile(Path))
					{
						HAnimationEditorState& Document = Host.Create();
						Document.CurrentPath = RelativePath;
						ReplaceAnimationEditorClip(Document, LoadedClip);
						FrameAnimationPreviewCamera(Document);
					}
				}
			}
		}
		ImGui::PopStyleVar();

		ImGui::Spacing();
		const ImVec2 WorkspaceSize = ImGui::GetContentRegionAvail();
		const float TimelineHeight = Math::Clamp(WorkspaceSize.y * 0.32f, 190.0f, 300.0f);
		const float TopHeight = Math::Max(220.0f, WorkspaceSize.y - TimelineHeight - ImGui::GetStyle().ItemSpacing.y);

		if (ImGui::BeginChild("AnimationWorkspaceTop", ImVec2(0.0f, TopHeight), false, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse))
		{
			if (ImGui::BeginTable("AnimationWorkspaceLayout", 2, ImGuiTableFlags_Resizable | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_BordersInnerV, ImGui::GetContentRegionAvail()))
			{
				ImGui::TableSetupColumn("AnimationPreviewColumn", ImGuiTableColumnFlags_WidthStretch, 1.35f);
				ImGui::TableSetupColumn("AnimationPropertiesColumn", ImGuiTableColumnFlags_WidthStretch, 0.95f);
				ImGui::TableNextRow();

				ImGui::TableSetColumnIndex(0);
				if (BeginPreviewPanel("AnimationPreviewPanel"))
				{
					DrawPreviewImage(AnimationState.Preview, "Open an animation", "to see the preview.");

					if (BeginPreviewOverlay("##AnimationPreviewTools"))
					{
						if (Editor::IconButton("##ResetView", ICON_FOCUS, "Reset view"))
							FrameAnimationPreviewCamera(AnimationState);
						ImGui::SameLine();
						if (Editor::IconButton("##Skeleton", ICON_BONE, "Show skeleton", AnimationState.bShowSkeleton))
							AnimationState.bShowSkeleton = !AnimationState.bShowSkeleton;
						ImGui::SameLine();
						DrawPreviewLightingControls(AnimationState.Preview, "AnimationViewportRenderSettings");
					}
					EndPreviewOverlay();
				}
				ImGui::EndChild();

				ImGui::TableSetColumnIndex(1);
				if (ImGui::BeginChild("AnimationPropertiesPanel", ImVec2(0.0f, 0.0f), false))
					DrawAnimationProperties(AnimationState, World);
				ImGui::EndChild();

				ImGui::EndTable();
			}
		}
		ImGui::EndChild();

		if (ImGui::BeginChild("AnimationTimelinePanel", ImVec2(0.0f, 0.0f), true))
			DrawAnimationTimeline(AnimationState);
		ImGui::EndChild();
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Particle system editor

	static constexpr float       ParticlePreviewNearPlane    = 0.01f;
	// New particle systems are registered under "Particles.__EditorNew<N>" until saved.
	static constexpr const char* ParticleEditorTransientPrefix = "Particles.__EditorNew";

	static constexpr HPreviewOrbit ParticlePreviewOrbit = { .Yaw = 135.0f, .Pitch = -12.0f, .Distance = 4.0f };

	HParticleEditorState::HParticleEditorState()
	{
		Preview.Orbit = ParticlePreviewOrbit;
	}

	HParticleEmitterSettings* GetEditedParticleSettings(HParticleEditorState& ParticleState)
	{
		return ParticleState.CurrentSystem.Get();
	}

	static float MaxAbsComponent(const Vector3& Value)
	{
		return Math::Max(Math::Abs(Value.X), Math::Max(Math::Abs(Value.Y), Math::Abs(Value.Z)));
	}

	static float EstimateParticlePreviewRadius(const HParticleEmitterSettings& Settings)
	{
		float SpawnRadius = 0.0f;
		switch (Settings.Location.Shape)
		{
			case EParticleSpawnShape::Box:
				SpawnRadius = Settings.Location.Size.Length() * 0.5f;
				break;
			case EParticleSpawnShape::Circle:
			case EParticleSpawnShape::Sphere:
				SpawnRadius = Settings.Location.Radius;
				break;
			case EParticleSpawnShape::Point:
			default:
				break;
		}

		const float MaxLifetime = Math::Max(Settings.Lifetime.Min, Settings.Lifetime.Max);
		const Vector3 MaxVelocity(
			Math::Max(Math::Abs(Settings.Velocity.Min.X), Math::Abs(Settings.Velocity.Max.X)),
			Math::Max(Math::Abs(Settings.Velocity.Min.Y), Math::Abs(Settings.Velocity.Max.Y)),
			Math::Max(Math::Abs(Settings.Velocity.Min.Z), Math::Abs(Settings.Velocity.Max.Z)));
		const float TravelRadius = MaxVelocity.Length() * MaxLifetime;

		float MaxSize = Math::Max(MaxAbsComponent(Settings.Size.Min), MaxAbsComponent(Settings.Size.Max));
		for (const auto& Point : Settings.Size.Curve.Points)
		{
			MaxSize = Math::Max(MaxSize, MaxAbsComponent(Point.Value));
		}

		return Math::Max(1.5f, SpawnRadius + TravelRadius + MaxSize * 0.5f);
	}

	static float DefaultParticlePreviewDistance(const HParticleEmitterSettings& Settings)
	{
		return Math::Clamp(EstimateParticlePreviewRadius(Settings) * 2.25f, 2.5f, 80.0f);
	}

	static Vector3 GetParticlePreviewTarget()
	{
		return Vector3(0.0f, 0.7f, 0.0f);
	}

	static void GetParticlePreviewClipPlanes(const HParticleEditorState& ParticleState, float Distance, float& OutNearPlane, float& OutFarPlane)
	{
		const float Radius = Math::Max(ParticleState.PreviewSystemRadius, 1.0f);

		OutNearPlane = Math::Clamp(Radius * 0.02f, ParticlePreviewNearPlane, 2.0f);
		OutFarPlane  = Math::Max(32.0f, Distance + Radius * 10.0f);
	}

	// Zoom speed and range follow the size of the system.
	static void UpdateParticlePreviewZoomLimits(HParticleEditorState& ParticleState)
	{
		HPreviewOrbit& Orbit  = ParticleState.Preview.Orbit;
		const float    Radius = ParticleState.PreviewSystemRadius;

		Orbit.ZoomStep    = Math::Max(0.15f, Radius * 0.08f);
		Orbit.MinDistance = Math::Max(0.75f, Radius * 0.35f);
		Orbit.MaxDistance = Math::Max(Orbit.MinDistance + 1.0f, Radius * 8.0f);
	}

	// Particles only: sky and transparency over a cleared target, no G-buffer.
	static RenderGraphTextureRef BuildParticlePreviewGraph(RenderGraph& Graph, RenderView& View, DeferredRenderContext& DeferredContext)
	{
		UploadGPUSceneRG(Graph, View);

		TextureDesc2 DepthDesc;
		DepthDesc.Width = View.RenderSize.X;
		DepthDesc.Height = View.RenderSize.Y;
		DepthDesc.Format = TextureFormat::Depth32F;
		DepthDesc.Usage = TextureUsage::RenderTargetDepth;

		TextureDesc2 ColourDesc;
		ColourDesc.Width = View.RenderSize.X;
		ColourDesc.Height = View.RenderSize.Y;
		ColourDesc.Format = TextureFormat::RGBA16F;
		ColourDesc.Usage = TextureUsage::StorageSampled | TextureUsage::RenderTargetColor;

		SceneTextures Textures{ .History = DeferredContext.History };
		Textures.GBufferDS = Graph.CreateTexture(DepthDesc, "ParticlePreviewDepth");
		Textures.FinalBeforeTonemap = Graph.CreateTexture(ColourDesc, "ParticlePreviewHDR");

		RenderPassParameters ClearParameters;
		ClearParameters.ColorAttachments[0] = RenderPassAttachment{ AttachmentLoadOp::Clear, Textures.FinalBeforeTonemap };
		ClearParameters.DepthStencilAttachment = RenderPassAttachment{ AttachmentLoadOp::Clear, Textures.GBufferDS, AttachmentClearValue{ {}, 0.0f, 0 } };
		ClearParameters.ViewportSize = View.RenderSize;

		RenderPassDependencies ClearDependencies(Graph.Allocator);
		Graph.AddPass("ParticlePreviewClear", RenderGraphPassType::Raster, ClearParameters, ClearDependencies, [](RenderGraphContext& Context)
		{
		});

		RenderPrepareSkyLut(Graph, View, Textures, DeferredContext);
		RenderDeferredSky(Graph, View, Textures, DeferredContext, Textures.FinalBeforeTonemap);
		DeferredContext.BakedLighting.ReflectionCaptures = ReflectionCaptures::Prepare(Graph, View, true, false);
		RenderDeferredTransparency(Graph, View, Textures, DeferredContext);

		RenderGraphTextureRef TonemappedImage = TonemapPass(Graph, View, Textures.FinalBeforeTonemap);
		return TonemappedImage;
	}

	void DestroyParticleEditor(HParticleEditorState& ParticleState)
	{
		HPreviewViewport& Preview = ParticleState.Preview;
		if (Preview.IsInitialised() && Preview.Scene->Particles.IsValid(ParticleState.PreviewEmitterHandle))
		{
			Preview.Scene->DeleteParticleSystem(ParticleState.PreviewEmitterHandle);
		}

		ParticleState.PreviewEmitterHandle = {};
		Preview.Destroy();

		ParticleState.PreviewEmitter           = {};
		ParticleState.PreviewBoundSettings     = nullptr;
		ParticleState.PreviewBoundMaxParticles = -1;
	}

	static void ReleaseParticlePreviewContent(HParticleEditorState& ParticleState)
	{
		HPreviewViewport& Preview = ParticleState.Preview;
		if (Preview.IsInitialised() && Preview.Scene->Particles.IsValid(ParticleState.PreviewEmitterHandle))
		{
			Preview.Scene->DeleteParticleSystem(ParticleState.PreviewEmitterHandle);
		}
		ParticleState.PreviewEmitterHandle = {};
	}

	static void InitializeParticlePreview(HParticleEditorState& ParticleState, SPtr<DeviceVulkan> Device)
	{
		HPreviewViewport& Preview = ParticleState.Preview;
		if (Preview.IsInitialised())
		{
			return;
		}

		Preview.Initialise(Device);
		Preview.BuildGraph = BuildParticlePreviewGraph;
		ParticleState.PreviewEmitterHandle = {};
	}

	static void ResetParticlePreviewEmitter(HParticleEditorState& ParticleState)
	{
		ParticleState.PreviewEmitter = {};
		ParticleState.PreviewEmitter.Settings = ParticleState.CurrentSystem;
		ParticleState.PreviewEmitter.CurrentPosition = {};
		ParticleState.PreviewEmitter.CameraPosition = ParticleState.Preview.ViewCamera.Pos;
	}

	static void SyncParticlePreviewEmitter(HParticleEditorState& ParticleState)
	{
		if (!ParticleState.Preview.IsInitialised())
			return;

		HParticleEmitterSettings* CurrentSettings = GetEditedParticleSettings(ParticleState);
		const bool bEmitterHandleValid = ParticleState.Preview.Scene->Particles.IsValid(ParticleState.PreviewEmitterHandle);
		const bool bSettingsChanged =
			CurrentSettings != nullptr &&
			(ParticleState.PreviewBoundSettings != CurrentSettings ||
			 ParticleState.PreviewBoundMaxParticles != CurrentSettings->MaxParticles);
		// Without a settings change, the emitter was removed while another document had the preview.
		const bool bNeedsRecreate = CurrentSettings != nullptr && (!bEmitterHandleValid || bSettingsChanged);

		if (CurrentSettings == nullptr)
		{
			if (bEmitterHandleValid)
			{
				ParticleState.Preview.Scene->DeleteParticleSystem(ParticleState.PreviewEmitterHandle);
				ParticleState.PreviewEmitterHandle = {};
			}

			ParticleState.PreviewBoundSettings = nullptr;
			ParticleState.PreviewBoundMaxParticles = -1;
			ParticleState.PreviewSystemRadius = 2.0f;
			ParticleState.PreviewReferenceDistance = 4.0f;
			ParticleState.PreviewEmitter = {};
			return;
		}

		ParticleState.PreviewSystemRadius = EstimateParticlePreviewRadius(*CurrentSettings);

		if (bNeedsRecreate)
		{
			if (bEmitterHandleValid)
			{
				ParticleState.Preview.Scene->DeleteParticleSystem(ParticleState.PreviewEmitterHandle);
				ParticleState.PreviewEmitterHandle = {};
			}

			ResetParticlePreviewEmitter(ParticleState);
			ParticleState.PreviewEmitterHandle = ParticleState.Preview.Scene->AddParticleSystem(&ParticleState.PreviewEmitter);
			ParticleState.PreviewBoundSettings = CurrentSettings;
			ParticleState.PreviewBoundMaxParticles = CurrentSettings->MaxParticles;
			if (bSettingsChanged)
			{
				ParticleState.Preview.Orbit.Distance = DefaultParticlePreviewDistance(*CurrentSettings);
				ParticleState.PreviewReferenceDistance = ParticleState.Preview.Orbit.Distance;
				ParticleState.PreviewReferenceYaw = ParticleState.Preview.Orbit.Yaw;
				ParticleState.PreviewReferencePitch = ParticleState.Preview.Orbit.Pitch;
			}
		}
		else
		{
			ParticleState.PreviewEmitter.Settings = ParticleState.CurrentSystem;
		}
	}

	void UpdateParticlePreview(HParticleEditorState& ParticleState, SPtr<DeviceVulkan> Device, float DeltaTime)
	{
		InitializeParticlePreview(ParticleState, Device);
		SyncParticlePreviewEmitter(ParticleState);
		UpdateParticlePreviewZoomLimits(ParticleState);

		HPreviewViewport& Preview = ParticleState.Preview;
		const Vector3 Target = GetParticlePreviewTarget();
		const bool bFixedReference = ParticleState.PreviewBillboardMode == HParticleEditorState::EPreviewBillboardMode::FixedReference;

		float NearPlane = 0.0f;
		float FarPlane  = 0.0f;
		GetParticlePreviewClipPlanes(ParticleState, Preview.Orbit.Distance, NearPlane, FarPlane);

		Preview.BeginFrame();
		Preview.SetOrbitCamera(Target, NearPlane, FarPlane);

		if (bFixedReference)
		{
			Preview.ViewCamera.Rot = Vector3(-ParticleState.PreviewReferencePitch, ParticleState.PreviewReferenceYaw + 180.0f, 0.0f);
			Preview.View.CameraCur = Preview.ViewCamera;
		}

		if (GetEditedParticleSettings(ParticleState) == nullptr)
		{
			return;
		}

		// With a fixed reference, billboards face the captured camera rather than the orbiting one.
		Vector3 BillboardCameraPosition = Preview.ViewCamera.Pos;
		if (bFixedReference)
		{
			const float AspectRatio = Preview.RequestedSize.X / (float)Preview.RequestedSize.Y;
			GetParticlePreviewClipPlanes(ParticleState, ParticleState.PreviewReferenceDistance, NearPlane, FarPlane);

			Camera BillboardCamera;
			ConfigureOrbitCamera(BillboardCamera, Target, ParticleState.PreviewReferenceYaw, ParticleState.PreviewReferencePitch, ParticleState.PreviewReferenceDistance, AspectRatio, NearPlane, FarPlane);
			BillboardCameraPosition = BillboardCamera.Pos;
		}

		ParticleState.PreviewEmitter.Settings        = ParticleState.CurrentSystem;
		ParticleState.PreviewEmitter.CurrentPosition = {};
		ParticleState.PreviewEmitter.CameraPosition  = BillboardCameraPosition;
		ParticleState.PreviewEmitter.Update(DeltaTime);
	}

	static bool IsTransientParticleEditorPath(const std::string& Path)
	{
		return Path.starts_with(ParticleEditorTransientPrefix);
	}

	static void ResetParticleEditorAsset(HParticleEditorState& ParticleState)
	{
		ParticleState.PreviewEmitter = {};
		ParticleState.CurrentSystem = {};
		ParticleState.PreviewBoundSettings = nullptr;
		ParticleState.PreviewBoundMaxParticles = -1;
		ParticleState.Preview.Texture = nullptr;
	}

	static bool CreateTransientParticleAsset(HParticleEditorState& ParticleState)
	{
		ResetParticleEditorAsset(ParticleState);
		static int NextTransientIndex = 1;
		const std::string TransientPath = ParticleEditorTransientPrefix + std::to_string(NextTransientIndex++);
		return (bool)(ParticleState.CurrentSystem = AssetSystem::Get().RegisterAssetRef(new HParticleEmitterSettings(), TransientPath));
	}

	bool OpenParticleAsset(HParticleEditorState& ParticleState, const std::string& RelativePath)
	{
		ResetParticleEditorAsset(ParticleState);
		ParticleState.CurrentSystem.Path = RelativePath;
		ParticleState.CurrentSystem.Resolve();
		return GetEditedParticleSettings(ParticleState) != nullptr;
	}

	void DrawParticlesWorkspace(HParticleEditorState& ParticleState, const HDocumentHost<HParticleEditorState>& Host)
	{
		std::filesystem::path DefaultPath = std::filesystem::path(GCurrentProject->BasePath + "/Data/Particles/");

		ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f, 6.0f));
		if (ImGui::Button(ICON_PLUS " New"))
		{
			HParticleEditorState& Document = Host.Create();
			if (!CreateTransientParticleAsset(Document))
				Host.Close(Document);
		}
		ImGui::SameLine();
		if (ImGui::Button(ICON_FOLDER_OPEN " Open"))
		{
			char* Path = nullptr;
			nfdresult_t result = NFD_OpenDialog("par", DefaultPath.make_preferred().string().c_str(), &Path);
			if (result == NFD_OKAY)
			{
				const std::string RelativePath = AssetSystem::Get().MakePathRelativeToBakedFolder(Path);
				if (Host.Find(RelativePath) == nullptr)
				{
					HParticleEditorState& Document = Host.Create();
					if (!OpenParticleAsset(Document, RelativePath))
						Host.Close(Document);
				}
			}
		}

		ImGui::SameLine();
		if (ImGui::Button(ICON_SAVE " Save") && GetEditedParticleSettings(ParticleState))
		{
			std::string pathCorrect = IsTransientParticleEditorPath(ParticleState.CurrentSystem.Path) ? std::string() : ParticleState.CurrentSystem.Path;

			if (pathCorrect.empty())
			{
				char* Path = nullptr;
				nfdresult_t result = NFD_SaveDialog("par", DefaultPath.make_preferred().string().c_str(), &Path);
				if (result == NFD_OKAY)
				{
					std::string AbsolutePath = Path;
					if (!AbsolutePath.ends_with(".par")) AbsolutePath = AbsolutePath + ".par";
					pathCorrect = AssetSystem::Get().MakePathRelativeToBakedFolder(AbsolutePath);
				}
			}

			if (!pathCorrect.empty())
			{
				nlohmann::json json;
				Reflection_SerialiseStructJson((char*)GetEditedParticleSettings(ParticleState), Reflection::FindStruct<HParticleEmitterSettings>(), json);

				auto absPath = std::filesystem::path(GCurrentProject->DataPath) / pathCorrect;

				std::ofstream ofs(absPath);
				ofs << std::setw(4) << json;

				OpenParticleAsset(ParticleState, pathCorrect);
			}
		}
		ImGui::PopStyleVar();

		ImGui::Spacing();
		const ImVec2 WorkspaceSize = ImGui::GetContentRegionAvail();
		if (ImGui::BeginChild("ParticlesWorkspaceRoot", WorkspaceSize, false, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse))
		{
			if (ImGui::BeginTable("ParticlesWorkspaceLayout", 2, ImGuiTableFlags_Resizable | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_BordersInnerV, ImGui::GetContentRegionAvail()))
			{
				ImGui::TableSetupColumn("PreviewColumn", ImGuiTableColumnFlags_WidthStretch, 1.35f);
				ImGui::TableSetupColumn("PropertiesColumn", ImGuiTableColumnFlags_WidthStretch, 1.0f);
				ImGui::TableNextRow();

				ImGui::TableSetColumnIndex(0);
				if (BeginPreviewPanel("ParticlePreview"))
				{
					DrawPreviewImage(ParticleState.Preview, "Create or open a particle system", "to start the preview.", ParticleState.CurrentSystem.IsValid());

					if (BeginPreviewOverlay("##ParticlePreviewTools"))
					{
						if (Editor::IconButton("##ResetView", ICON_FOCUS, "Reset view"))
						{
							ParticleState.Preview.Orbit.Yaw = 135.0f;
							ParticleState.Preview.Orbit.Pitch = -12.0f;
							ParticleState.Preview.Orbit.Distance = GetEditedParticleSettings(ParticleState) ? DefaultParticlePreviewDistance(*GetEditedParticleSettings(ParticleState)) : 4.0f;
						}
						ImGui::SameLine();
						const bool bFixedReference = ParticleState.PreviewBillboardMode == HParticleEditorState::EPreviewBillboardMode::FixedReference;
						if (Editor::BeginDropdown("##Facing", ICON_CAMERA, bFixedReference ? "Fixed Facing" : "Live Facing", "Which camera billboards face"))
						{
							if (Editor::MenuItem(nullptr, "Live Facing", nullptr, !bFixedReference, true, true))
								ParticleState.PreviewBillboardMode = HParticleEditorState::EPreviewBillboardMode::FollowPreviewCamera;
							if (Editor::MenuItem(nullptr, "Fixed Facing", nullptr, bFixedReference, true, true) && !bFixedReference)
							{
								ParticleState.PreviewBillboardMode = HParticleEditorState::EPreviewBillboardMode::FixedReference;
								ParticleState.PreviewReferenceYaw = ParticleState.Preview.Orbit.Yaw;
								ParticleState.PreviewReferencePitch = ParticleState.Preview.Orbit.Pitch;
								ParticleState.PreviewReferenceDistance = ParticleState.Preview.Orbit.Distance;
							}
							ImGui::Separator();
							if (Editor::MenuItem(ICON_CAMERA, "Capture Current View", nullptr, false, bFixedReference))
							{
								ParticleState.PreviewReferenceYaw = ParticleState.Preview.Orbit.Yaw;
								ParticleState.PreviewReferencePitch = ParticleState.Preview.Orbit.Pitch;
								ParticleState.PreviewReferenceDistance = ParticleState.Preview.Orbit.Distance;
							}
							Editor::EndDropdown();
						}
					}
					EndPreviewOverlay();
				}
				ImGui::EndChild();

				ImGui::TableSetColumnIndex(1);
				if (GetEditedParticleSettings(ParticleState))
				{
					const bool bUnsaved = ParticleState.CurrentSystem.Path.empty() || IsTransientParticleEditorPath(ParticleState.CurrentSystem.Path);
					Editor::AssetHeader(ICON_SPARKLES, DebugUI::Srgb(0xB383F5), bUnsaved ? std::string() : ParticleState.CurrentSystem.Path, "Unsaved particle system");
				}
				else
					Editor::EmptyState("No particle system loaded", "Create a new one or open one from the toolbar or Assets.");

				if (ImGui::BeginChild("ParticlePropertiesPanel", ImVec2(0.0f, 0.0f), false))
				{
					if (GetEditedParticleSettings(ParticleState))
					{
						if (Editor::Reflection_EditStruct((char*)GetEditedParticleSettings(ParticleState), Reflection::FindStruct<HParticleEmitterSettings>()))
						{
							ParticleState.PreviewBoundMaxParticles = -1;
						}
					}
				}
				ImGui::EndChild();

				ImGui::EndTable();
			}
		}
		ImGui::EndChild();
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Audio editor

	// New events are registered under "Audio.__EditorNewEvent<N>" until saved.
	static constexpr const char* AudioEditorTransientPrefix = "Audio.__EditorNewEvent";
	static constexpr u32         AudioWaveformMaxColumns    = 4096;

	static ImVec4 GetAudioEditorColour()
	{
		return DebugUI::Srgb(0xF0876A);
	}

	static bool IsTransientAudioEditorPath(const std::string& Path)
	{
		return Path.starts_with(AudioEditorTransientPrefix);
	}

	// One preview plays at a time, whichever document started it.
	struct HAudioEditorPreview
	{
		HAudioEditorState* Owner = nullptr;
		HSoundHandle       Handle;
		const Sound*       Clip = nullptr;
		HSoundPlayback     Started;       // the event's playback when it started: volume and pitch follow edits
		double             LastTime = 0.0; // where it was last frame: did it end, or was it stopped?
	};
	static HAudioEditorPreview GAudioPreview;

	// The sound a document shows and plays: its own, or the event's clip picked last (or chosen to show).
	static const Sound* GetShownSound(const HAudioEditorState& AudioState)
	{
		if (const SoundEvent* Event = AudioState.CurrentEvent.Get())
		{
			if (AudioState.ShownClip >= 0 && AudioState.ShownClip < (int)Event->Clips.size())
			{
				if (const Sound* Clip = Event->Clips[AudioState.ShownClip].Clip.Get())
					return Clip;
			}
			return Event->GetFirstSound();
		}
		return AudioState.CurrentSound.Get();
	}

	static bool IsAudioPreviewPlaying(const HAudioEditorState& AudioState, EngineWorld& World)
	{
		return GAudioPreview.Owner == &AudioState && World.Audio.IsPlaying(GAudioPreview.Handle);
	}

	static void StopAudioPreview(EngineWorld& World)
	{
		World.Audio.Stop(GAudioPreview.Handle, 0.01f);
		GAudioPreview = {};
	}

	static int CountPlayableClips(const SoundEvent& Event)
	{
		int Count = 0;
		for (const HSoundEventClip& Entry : Event.Clips)
			Count += Entry.Clip.IsValid() && Entry.Clip->IsValid() ? 1 : 0;
		return Count;
	}

	// bTrigger: an event plays as the game plays it (a pick, its variation, limits), where the
	// listener is, from the start unless it has a single clip. Otherwise the shown sound plays on
	// from the playhead: sounds, and events after seeking.
	static void StartAudioPreview(HAudioEditorState& AudioState, EngineWorld& World, bool bTrigger)
	{
		StopAudioPreview(World);

		const SoundEvent* Event = AudioState.CurrentEvent.Get();
		if (Event != nullptr && bTrigger)
		{
			if (CountPlayableClips(*Event) != 1)
				AudioState.Cursor = 0.0f;

			HSoundPlay Play;
			Play.Position  = World.Audio.GetListener().Position;
			Play.StartTime = AudioState.Cursor;
			GAudioPreview.Handle = World.Audio.Play(AudioState.CurrentEvent, Play);
			if (!World.Audio.IsPlaying(GAudioPreview.Handle))
				return; // nothing to pick, or refused by its limit or cooldown

			AudioState.ShownClip  = Event->Runtime.LastPick;
			GAudioPreview.Owner   = &AudioState;
			GAudioPreview.Clip    = World.Audio.GetSound(GAudioPreview.Handle);
			GAudioPreview.Started = Event->Playback;
			GAudioPreview.LastTime = AudioState.Cursor;
			return;
		}

		const Sound* Clip = GetShownSound(AudioState);
		if (Clip == nullptr || !Clip->IsValid())
			return;

		if (AudioState.Cursor >= (float)Clip->GetDuration() - 0.001f)
			AudioState.Cursor = 0.0f;

		HSoundPlay Play;
		Play.StartTime = AudioState.Cursor;

		HSoundPlayback Playback;
		if (Event != nullptr)
		{
			// The clip shown, as the event plays it, without variation
			const auto Entry = std::find_if(Event->Clips.begin(), Event->Clips.end(), [Clip](const HSoundEventClip& Entry) { return Entry.Clip.Get() == Clip; });
			if (Entry == Event->Clips.end())
				return;

			Playback = Event->Playback;
			Playback.bSpatial = false;
			GAudioPreview.Handle = World.Audio.Play(Entry->Clip, Playback, Play);
		}
		else
		{
			Playback.Bus   = EAudioBus::UI;
			Playback.bLoop = AudioState.bLoopPreview;
			GAudioPreview.Handle = World.Audio.Play(AudioState.CurrentSound, Playback, Play);
		}

		GAudioPreview.Owner    = &AudioState;
		GAudioPreview.Clip     = Clip;
		GAudioPreview.Started  = Playback;
		GAudioPreview.LastTime = AudioState.Cursor;
	}

	// Every frame: the playhead follows the preview, which follows the event's volume and pitch and
	// the listener. A looped event preview plays the event again when it ends, a new pick each time.
	static void UpdateAudioPreview(EngineWorld& World)
	{
		HAudioEditorState* Owner = GAudioPreview.Owner;
		if (Owner == nullptr)
			return;

		// Ended, stopped by the world (Play In Editor clears it), or its sound changed
		if (!World.Audio.IsPlaying(GAudioPreview.Handle) || GetShownSound(*Owner) != GAudioPreview.Clip)
		{
			const bool bEnded = World.Audio.GetSound(GAudioPreview.Handle) == nullptr && GAudioPreview.Clip != nullptr
				&& GAudioPreview.LastTime + 0.1 >= GAudioPreview.Clip->GetDuration();
			StopAudioPreview(World);
			if (!Owner->bScrubbing && !Owner->bResumeAfterScrub)
				Owner->Cursor = 0.0f;
			if (bEnded && Owner->bLoopPreview && Owner->CurrentEvent.IsValid())
				StartAudioPreview(*Owner, World, true);
			return;
		}

		GAudioPreview.LastTime = World.Audio.GetPlaybackTime(GAudioPreview.Handle);
		if (!Owner->bScrubbing)
			Owner->Cursor = (float)GAudioPreview.LastTime;

		if (const SoundEvent* Event = Owner->CurrentEvent.Get())
		{
			World.Audio.SetVolume(GAudioPreview.Handle, Event->Playback.Volume / Math::Max(GAudioPreview.Started.Volume, 0.0001f));
			World.Audio.SetPitch(GAudioPreview.Handle, Event->Playback.Pitch / Math::Max(GAudioPreview.Started.Pitch, 0.01f));
			World.Audio.SetPosition(GAudioPreview.Handle, World.Audio.GetListener().Position);
		}
	}

	// Min and max of each column of frames, per channel, built again when the shown sound changes.
	static void UpdateAudioWaveform(HAudioEditorState& AudioState)
	{
		const Sound* Clip = GetShownSound(AudioState);
		if (Clip == AudioState.WaveformOf)
			return;

		AudioState.WaveformOf = Clip;
		for (int Channel = 0; Channel < 2; Channel++)
		{
			AudioState.WaveformMin[Channel].clear();
			AudioState.WaveformMax[Channel].clear();
		}
		if (Clip == nullptr || !Clip->IsValid())
			return;

		// Decoded for the picture, once: an encoded sound keeps no samples
		std::vector<i16> Decoded;
		if (Clip->IsEncoded() && !DecodeSoundToPCM(*Clip, Decoded))
			return;

		const u64  FrameCount = Clip->GetFrameCount();
		const u32  Channels   = Clip->Channels;
		const u32  Columns    = (u32)std::min<u64>(FrameCount, AudioWaveformMaxColumns);
		const i16* Samples    = Clip->IsEncoded() ? Decoded.data() : Clip->GetSamples();
		if (Clip->IsEncoded() && Decoded.size() < FrameCount * Channels)
			return;

		for (u32 Channel = 0; Channel < Channels; Channel++)
		{
			AudioState.WaveformMin[Channel].resize(Columns);
			AudioState.WaveformMax[Channel].resize(Columns);
		}

		for (u32 Column = 0; Column < Columns; Column++)
		{
			const u64 Begin = Column * FrameCount / Columns;
			const u64 End   = std::max(Begin + 1, (Column + 1) * FrameCount / Columns);
			for (u32 Channel = 0; Channel < Channels; Channel++)
			{
				i16 Min = INT16_MAX, Max = INT16_MIN;
				for (u64 Frame = Begin; Frame < End; Frame++)
				{
					const i16 Value = Samples[Frame * Channels + Channel];
					Min = std::min(Min, Value);
					Max = std::max(Max, Value);
				}
				AudioState.WaveformMin[Channel][Column] = Min / 32768.0f;
				AudioState.WaveformMax[Channel][Column] = Max / 32768.0f;
			}
		}
	}

	// 1:05.250, or 5.250 under a minute
	static std::string FormatAudioTime(double Seconds)
	{
		char Text[32];
		const int Minutes = (int)(Seconds / 60.0);
		if (Minutes > 0)
			snprintf(Text, sizeof(Text), "%d:%06.3f", Minutes, Seconds - Minutes * 60.0);
		else
			snprintf(Text, sizeof(Text), "%.3f", Seconds);
		return Text;
	}

	bool OpenAudioAsset(HAudioEditorState& AudioState, const std::string& RelativePath)
	{
		AudioState.CurrentSound = {};
		AudioState.CurrentEvent = {};
		AudioState.WaveformOf   = nullptr;
		AudioState.Cursor       = 0.0f;

		std::string Extension = std::filesystem::path(RelativePath).extension().string();
		std::transform(Extension.begin(), Extension.end(), Extension.begin(), [](unsigned char Character) { return (char)tolower(Character); });

		if (Extension == ".csnd")
		{
			AudioState.CurrentEvent.Path = RelativePath;
			AudioState.CurrentEvent.Resolve();
			return AudioState.CurrentEvent.IsValid();
		}

		// A .cas may be any asset: only a sound's opens here
		const std::string AbsolutePath = (std::filesystem::path(GCurrentProject->DataPath) / RelativePath).string();
		if (Extension == ".cas" && GetAssetTypeFromPath(AbsolutePath) != Reflection::FindStruct<Sound>())
			return false;

		AudioState.CurrentSound.Path = RelativePath;
		AudioState.CurrentSound.Resolve();
		return AudioState.CurrentSound.IsValid();
	}

	static bool CreateTransientSoundEvent(HAudioEditorState& AudioState)
	{
		AudioState.CurrentSound = {};
		AudioState.WaveformOf   = nullptr;
		AudioState.Cursor       = 0.0f;

		static int NextTransientIndex = 1;
		const std::string TransientPath = AudioEditorTransientPrefix + std::to_string(NextTransientIndex++);
		AudioState.CurrentEvent = AssetSystem::Get().RegisterAssetRef(new SoundEvent(), TransientPath);
		return AudioState.CurrentEvent.IsValid();
	}

	void DestroyAudioEditor(HAudioEditorState& AudioState, EngineWorld& World)
	{
		if (GAudioPreview.Owner == &AudioState)
			StopAudioPreview(World);

		AudioState.CurrentSound = {};
		AudioState.CurrentEvent = {};
		AudioState.WaveformOf   = nullptr;
	}

	// Opens a sound or event in its own document (or its tab, when already open).
	static void OpenAudioDocument(const HDocumentHost<HAudioEditorState>& Host, const std::string& RelativePath)
	{
		if (Host.Find(RelativePath) != nullptr)
			return;

		HAudioEditorState& Document = Host.Create();
		if (!OpenAudioAsset(Document, RelativePath))
		{
			Log::Error("Couldn't open %s as a sound or sound event", RelativePath.c_str());
			Host.Close(Document);
		}
	}

	static void DrawAudioToolbar(EngineWorld& World, HAudioEditorState& AudioState, const HDocumentHost<HAudioEditorState>& Host)
	{
		const std::filesystem::path DefaultPath = std::filesystem::path(GCurrentProject->DataPath) / "Audio";

		ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f, 6.0f));
		if (ImGui::Button(ICON_PLUS " New Event"))
		{
			HAudioEditorState& Document = Host.Create();
			if (!CreateTransientSoundEvent(Document))
				Host.Close(Document);
		}
		ImGui::SameLine();
		if (ImGui::Button(ICON_FOLDER_OPEN " Open"))
		{
			char* Path = nullptr;
			if (NFD_OpenDialog("csnd,cas,wav,ogg,mp3", DefaultPath.string().c_str(), &Path) == NFD_OKAY)
			{
				OpenAudioDocument(Host, AssetSystem::Get().MakePathRelativeToBakedFolder(Path));
				free(Path);
			}
		}
		ImGui::SameLine();
		if (ImGui::Button(ICON_IMPORT " Import"))
		{
			char* Path = nullptr;
			const std::filesystem::path SourceDefaultPath = std::filesystem::path(GCurrentProject->BasePath) / "DataSrc";
			if (NFD_OpenDialog("wav,ogg,mp3", SourceDefaultPath.string().c_str(), &Path) == NFD_OKAY)
			{
				const std::string SourcePath = Path;
				free(Path);

				// Mirrors DataSrc in Data; from elsewhere into Data/Audio
				std::filesystem::path ImportPath = AssetSystem::Get().IsPathInSourceFolder(SourcePath)
					? std::filesystem::path(GCurrentProject->DataPath) / AssetSystem::Get().MakePathRelativeToSourceFolder(SourcePath)
					: DefaultPath / std::filesystem::path(SourcePath).filename();
				ImportPath.replace_extension(".cas");

				std::unique_ptr<Sound> Imported(ImportSoundFromSource(SourcePath.c_str()));
				std::error_code Error;
				std::filesystem::create_directories(ImportPath.parent_path(), Error);
				if (Imported != nullptr && SaveSoundAsset(*Imported, ImportPath.string().c_str()))
				{
					const std::string RelativePath = AssetSystem::Get().MakePathRelativeToBakedFolder(ImportPath.string());
					AssetSystem::Get().ReloadAsset(RelativePath); // when a sound there is loaded already
					OpenAudioDocument(Host, RelativePath);
				}
			}
		}
		ImGui::SameLine();

		// Events save as JSON; sounds save their settings, and only as a .cas: a sound file in
		// Data has nowhere to keep them.
		SoundEvent* Event = AudioState.CurrentEvent.Get();
		Sound*      Clip  = AudioState.CurrentSound.Get();
		const bool  bCookedSound = Clip != nullptr && AudioState.CurrentSound.Path.ends_with(".cas");
		ImGui::BeginDisabled(Event == nullptr && !bCookedSound);
		if (ImGui::Button(ICON_SAVE " Save"))
		{
			if (Event != nullptr)
			{
				std::string RelativePath = IsTransientAudioEditorPath(AudioState.CurrentEvent.Path) ? std::string() : AudioState.CurrentEvent.Path;
				if (RelativePath.empty())
				{
					std::error_code Error;
					std::filesystem::create_directories(DefaultPath, Error);
					char* Path = nullptr;
					if (NFD_SaveDialog("csnd", DefaultPath.string().c_str(), &Path) == NFD_OKAY)
					{
						std::string AbsolutePath = Path;
						free(Path);
						if (!AbsolutePath.ends_with(".csnd"))
							AbsolutePath += ".csnd";
						RelativePath = AssetSystem::Get().MakePathRelativeToBakedFolder(AbsolutePath);
					}
				}

				if (!RelativePath.empty())
				{
					const std::filesystem::path AbsolutePath = std::filesystem::path(GCurrentProject->DataPath) / RelativePath;
					const bool bWasTransient = IsTransientAudioEditorPath(AudioState.CurrentEvent.Path);
					if (SaveSoundEventAsset(*Event, AbsolutePath.string().c_str()) && bWasTransient)
					{
						if (GAudioPreview.Owner == &AudioState)
							StopAudioPreview(World);
						OpenAudioAsset(AudioState, RelativePath);
					}
				}
			}
			else if (bCookedSound)
			{
				// Loaded again after: where its data is in the file may have moved
				StopAudioPreview(World);
				const std::filesystem::path AbsolutePath = std::filesystem::path(GCurrentProject->DataPath) / AudioState.CurrentSound.Path;
				if (SaveSoundAsset(*Clip, AbsolutePath.string().c_str()))
					AssetSystem::Get().ReloadAsset(AudioState.CurrentSound.Path);
				else
					Log::Error("Couldn't save sound %s", AbsolutePath.string().c_str());
			}
		}
		ImGui::EndDisabled();
		if (Clip != nullptr && !bCookedSound && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
			ImGui::SetTooltip("A sound file in Data plays as it is and has nowhere to keep settings.\nImport it from DataSrc into a .cas to change them.");
		ImGui::PopStyleVar();
	}

	// The waveform, channel above channel, with a time ruler and the playhead. Click or drag to
	// move the playhead; a playing preview carries on from where it is let go.
	static void DrawAudioWaveform(EngineWorld& World, HAudioEditorState& AudioState)
	{
		const Sound* Clip = GetShownSound(AudioState);
		if (Clip == nullptr || !Clip->IsValid() || AudioState.WaveformMin[0].empty())
		{
			Editor::EmptyState(AudioState.CurrentEvent.IsValid() ? "The event has no sounds" : "Open or import a sound",
				AudioState.CurrentEvent.IsValid() ? "Drop sounds here, or add clips in the properties." : "to see its waveform.");
			return;
		}

		const DebugUI::HTheme& Theme = DebugUI::GetTheme();
		const double Duration = Clip->GetDuration();

		const ImVec2 Origin = ImGui::GetCursorScreenPos();
		const ImVec2 Size   = ImGui::GetContentRegionAvail();
		if (Size.x < 8.0f || Size.y < 8.0f)
			return;

		ImGui::InvisibleButton("##Waveform", Size);
		const bool bHovered = ImGui::IsItemHovered();
		const bool bActive  = ImGui::IsItemActive();

		const float Padding = 12.0f;
		const float RulerHeight = ImGui::GetFontSize() + 8.0f;
		const float Left  = Origin.x + Padding;
		const float Width = Math::Max(1.0f, Size.x - Padding * 2.0f);
		const float Top   = Origin.y + RulerHeight;
		const float LanesHeight = Math::Max(1.0f, Size.y - RulerHeight - Padding);
		const auto TimeToX = [&](double Time) { return Left + (float)(Time / Duration) * Width; };
		const auto XToTime = [&](float X) { return std::clamp((double)(X - Left) / Width, 0.0, 1.0) * Duration; };

		// Scrubbing: the preview stops while dragging and resumes from the release
		if (bActive)
		{
			if (!AudioState.bScrubbing)
			{
				AudioState.bScrubbing = true;
				AudioState.bResumeAfterScrub = IsAudioPreviewPlaying(AudioState, World);
				if (AudioState.bResumeAfterScrub)
					StopAudioPreview(World);
			}
			AudioState.Cursor = (float)XToTime(ImGui::GetIO().MousePos.x);
		}
		else if (AudioState.bScrubbing)
		{
			AudioState.bScrubbing = false;
			if (AudioState.bResumeAfterScrub)
				StartAudioPreview(AudioState, World, false);
			AudioState.bResumeAfterScrub = false;
		}

		ImDrawList* DrawList = ImGui::GetWindowDrawList();
		const ImU32 RulerText  = ImGui::ColorConvertFloat4ToU32(Theme.TextFaint);
		const ImU32 RulerTick  = ImGui::ColorConvertFloat4ToU32(Theme.Border);
		const ImVec4 Colour    = GetAudioEditorColour();
		const ImU32 Played     = ImGui::ColorConvertFloat4ToU32(Colour);
		const ImU32 Unplayed   = ImGui::ColorConvertFloat4ToU32(ImVec4(Colour.x, Colour.y, Colour.z, 0.55f));

		// Ruler: a tick about every 80 pixels, at a round time
		static const double Steps[] = { 0.001, 0.002, 0.005, 0.01, 0.02, 0.05, 0.1, 0.2, 0.5, 1, 2, 5, 10, 15, 30, 60, 120, 300, 600 };
		double Step = Steps[std::size(Steps) - 1];
		for (double Candidate : Steps)
		{
			if (Candidate / Duration * Width >= 80.0f)
			{
				Step = Candidate;
				break;
			}
		}
		const int Decimals = Step < 0.01 ? 3 : (Step < 0.1 ? 2 : (Step < 1.0 ? 1 : 0));
		for (double Time = 0.0; Time <= Duration + Step * 0.001; Time += Step)
		{
			const float X = TimeToX(Time);
			DrawList->AddLine(ImVec2(X, Top - 5.0f), ImVec2(X, Top + LanesHeight), RulerTick, 1.0f);
			char Label[32];
			snprintf(Label, sizeof(Label), "%.*f s", Decimals, Time);
			if (X + 3.0f + ImGui::CalcTextSize(Label).x <= Origin.x + Size.x) // the last may not fit
				DrawList->AddText(ImVec2(X + 3.0f, Origin.y + 3.0f), RulerText, Label);
		}

		// Lanes: one per channel, each column's min to max
		const u32   Channels   = Clip->Channels;
		const float LaneHeight = LanesHeight / Channels;
		const u32   Columns    = (u32)AudioState.WaveformMin[0].size();
		const float CursorX    = TimeToX(AudioState.Cursor);
		for (u32 Channel = 0; Channel < Channels; Channel++)
		{
			const float LaneTop = Top + LaneHeight * Channel;
			const float Centre  = LaneTop + LaneHeight * 0.5f;
			const float Half    = LaneHeight * 0.45f;
			DrawList->AddLine(ImVec2(Left, Centre), ImVec2(Left + Width, Centre), RulerTick, 1.0f);

			const std::vector<float>& Mins = AudioState.WaveformMin[Channel];
			const std::vector<float>& Maxs = AudioState.WaveformMax[Channel];
			const int Pixels = (int)Width;
			for (int Pixel = 0; Pixel < Pixels; Pixel++)
			{
				const u32 Begin = (u32)((u64)Pixel * Columns / Pixels);
				const u32 End   = std::max(Begin + 1, (u32)((u64)(Pixel + 1) * Columns / Pixels));
				float Min = 1.0f, Max = -1.0f;
				for (u32 Column = Begin; Column < End && Column < Columns; Column++)
				{
					Min = std::min(Min, Mins[Column]);
					Max = std::max(Max, Maxs[Column]);
				}
				if (Max < Min)
					continue;

				const float X = Left + Pixel + 0.5f;
				// At least a pixel tall, so silence still reads as a line
				const float Y0 = Centre - Max * Half;
				const float Y1 = Math::Max(Centre - Min * Half, Y0 + 1.0f);
				DrawList->AddLine(ImVec2(X, Y0), ImVec2(X, Y1), X <= CursorX ? Played : Unplayed, 1.0f);
			}

			if (Channels > 1)
				DrawList->AddText(ImVec2(Left + 4.0f, LaneTop + 4.0f), RulerText, Channel == 0 ? "L" : "R");
		}

		// Hovered time, then the playhead over everything
		if (bHovered && !bActive)
		{
			const float X = std::clamp(ImGui::GetIO().MousePos.x, Left, Left + Width);
			DrawList->AddLine(ImVec2(X, Top), ImVec2(X, Top + LanesHeight), ImGui::ColorConvertFloat4ToU32(Theme.TextFaint), 1.0f);
			ImGui::SetTooltip("%s s", FormatAudioTime(XToTime(X)).c_str());
		}
		DrawList->AddLine(ImVec2(CursorX, Top - 5.0f), ImVec2(CursorX, Top + LanesHeight), DebugUI::SrgbU32(0xFF5C46), 2.0f);
		DrawList->AddTriangleFilled(ImVec2(CursorX - 5.0f, Top - 9.0f), ImVec2(CursorX + 5.0f, Top - 9.0f), ImVec2(CursorX, Top - 3.0f), DebugUI::SrgbU32(0xFF5C46));
	}

	static void DrawAudioTransport(EngineWorld& World, HAudioEditorState& AudioState)
	{
		const Sound* Clip     = GetShownSound(AudioState);
		const bool   bPlaying = IsAudioPreviewPlaying(AudioState, World);
		const double Duration = Clip != nullptr ? Clip->GetDuration() : 0.0;

		ImGui::BeginDisabled(Clip == nullptr || !Clip->IsValid());
		if (Editor::IconButton("##AudioToStart", ICON_SKIP_BACK, "Back to the start"))
		{
			AudioState.Cursor = 0.0f;
			if (bPlaying)
				StartAudioPreview(AudioState, World, false);
		}
		ImGui::SameLine();
		if (Editor::IconButton("##AudioPlay", bPlaying ? ICON_PAUSE : ICON_PLAY, bPlaying ? "Pause (Space)" : "Play (Space)", bPlaying))
		{
			if (bPlaying)
				StopAudioPreview(World); // the playhead stays where it was
			else
				StartAudioPreview(AudioState, World, true);
		}
		ImGui::SameLine();
		if (Editor::IconButton("##AudioStop", ICON_SQUARE, "Stop"))
		{
			if (bPlaying)
				StopAudioPreview(World);
			AudioState.Cursor = 0.0f;
		}
		ImGui::SameLine();
		const SoundEvent* Event = AudioState.CurrentEvent.Get();
		const char* LoopTooltip = Event == nullptr ? "Loop the preview"
			: (Event->Playback.bLoop ? "The event loops" : "Play the event again when it ends, a new pick each time");
		if (Editor::IconButton("##AudioLoop", ICON_REFRESH, LoopTooltip, AudioState.bLoopPreview || (Event != nullptr && Event->Playback.bLoop)))
		{
			AudioState.bLoopPreview = !AudioState.bLoopPreview;
			if (bPlaying && Event == nullptr) // a sound loops in its voice; an event is played again by the editor
				StartAudioPreview(AudioState, World, false);
		}
		ImGui::EndDisabled();

		ImGui::SameLine();
		Editor::ToolbarDivider();
		ImGui::SameLine();
		ImGui::AlignTextToFramePadding();
		ImGui::PushFont(DebugUI::GetFont(DebugUI::EFont::Mono), 0.0f);
		ImGui::TextUnformatted(FormatAudioTime(AudioState.Cursor).c_str());
		ImGui::SameLine();
		Editor::TextFaint("/ %s s", FormatAudioTime(Duration).c_str());
		ImGui::PopFont();

		if (Event != nullptr)
		{
			ImGui::SameLine();
			Editor::ToolbarDivider();
			ImGui::SameLine();
			ImGui::AlignTextToFramePadding();
			Editor::TextFaint("Plays on %s%s", GetAudioBusName(Event->Playback.Bus), Event->Playback.bSpatial ? ", spatial (previewed where the camera is)" : "");
		}

		// Space plays and pauses while the workspace has focus and no text field does
		if (Clip != nullptr && ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) && !ImGui::GetIO().WantTextInput && ImGui::IsKeyPressed(ImGuiKey_Space, false))
		{
			if (bPlaying)
				StopAudioPreview(World);
			else
				StartAudioPreview(AudioState, World, true);
		}
	}

	// Fields set the path of a reference only: load what each clip names now.
	static void ResolveSoundEventClips(SoundEvent& Event)
	{
		for (HSoundEventClip& Entry : Event.Clips)
		{
			const std::string Loaded = Entry.Clip.Record != nullptr ? Entry.Clip.Record->Path : std::string();
			if (Entry.Clip.Path == Loaded)
				continue;

			AssetRef<Sound> Clip(Entry.Clip.Path);
			if (!Clip.Path.empty())
				Clip.Resolve();
			Entry.Clip = std::move(Clip);
		}
	}

	static void DrawAudioBytes(const char* Label, double Bytes, const char* Note)
	{
		if (Bytes >= 1024.0 * 1024.0)
			Editor::PropertyText(Label, "%.2f MB%s", Bytes / (1024.0 * 1024.0), Note);
		else
			Editor::PropertyText(Label, "%.1f KB%s", Bytes / 1024.0, Note);
	}

	static void DrawSoundInfo(const Sound& Clip)
	{
		static const char* Formats[] = { "PCM", "ADPCM", "Vorbis" };
		static const char* Modes[]   = { "Decompressed on load", "Compressed in memory", "Streamed" };

		Editor::PropertyText("Sample Rate", "%u Hz", Clip.SampleRate);
		Editor::PropertyText("Channels", "%s", Clip.Channels == 1 ? "Mono" : "Stereo");
		Editor::PropertyText("Duration", "%s s", FormatAudioTime(Clip.GetDuration()).c_str());
		Editor::PropertyText("Frames", "%llu", (unsigned long long)Clip.GetFrameCount());

		const bool bCooked = !Clip.FilePath.empty() && Clip.FilePath.ends_with(".cas");
		if (bCooked)
		{
			Editor::PropertyText("Format", "%s, %s", Formats[(int)Clip.Format], Modes[(int)Clip.ImportSettings.LoadMode]);
			DrawAudioBytes("Stored", (double)Clip.Data.GetStoredSize(), "");
		}
		DrawAudioBytes("In Memory", (double)Clip.GetLoadedSize(), Clip.IsStreamed() ? " (read from disk as it plays)" : "");
		if (!Clip.SourcePath.empty())
			Editor::PropertyText("Source", "%s", Clip.SourcePath.c_str());
		if (bCooked && Clip.Source.GetStoredSize() > 0)
			DrawAudioBytes("Source Kept", (double)Clip.Source.GetStoredSize(), " (for importing again; not cooked)");
	}

	static void DrawAudioProperties(EngineWorld& World, HAudioEditorState& AudioState, const HDocumentHost<HAudioEditorState>& Host)
	{
		if (SoundEvent* Event = AudioState.CurrentEvent.Get())
		{
			const bool bUnsaved = IsTransientAudioEditorPath(AudioState.CurrentEvent.Path);
			Editor::AssetHeader(ICON_VOLUME, GetAudioEditorColour(), bUnsaved ? std::string() : AudioState.CurrentEvent.Path, "Unsaved sound event");

			if (ImGui::BeginChild("AudioPropertiesPanel", ImVec2(0.0f, 0.0f), false))
			{
				Editor::SectionTitle("Event");
				if (Editor::Reflection_EditStructContents((char*)Event, Reflection::FindStruct<SoundEvent>()))
					ResolveSoundEventClips(*Event);

				// The clip the waveform shows: picked by the last play, or chosen here
				Editor::SectionTitle("Sound");
				if (Event->Clips.empty())
				{
					Editor::TextFaint("No clips: add some above, or drop sounds on the waveform.");
				}
				else
				{
					const int Shown = Math::Clamp(AudioState.ShownClip, 0, (int)Event->Clips.size() - 1);
					const auto ClipName = [&](int Index)
					{
						const std::string& Path = Event->Clips[Index].Clip.Path;
						return std::to_string(Index) + ": " + (Path.empty() ? std::string("(none)") : std::filesystem::path(Path).filename().string());
					};
					Editor::PropertyLabel("Showing", "The clip the waveform shows. Playing the event shows the clip it picks.");
					ImGui::SetNextItemWidth(-1.0f);
					if (ImGui::BeginCombo("##ShownClip", ClipName(Shown).c_str()))
					{
						for (int Index = 0; Index < (int)Event->Clips.size(); Index++)
						{
							ImGui::PushID(Index);
							if (ImGui::Selectable(ClipName(Index).c_str(), Index == Shown))
								AudioState.ShownClip = Index;
							ImGui::PopID();
						}
						ImGui::EndCombo();
					}

					const HSoundEventClip& Entry = Event->Clips[Shown];
					if (const Sound* Clip = Entry.Clip.Get())
					{
						DrawSoundInfo(*Clip);
						ImGui::Spacing();
						if (ImGui::Button(ICON_EXTERNAL " Open Sound"))
							OpenAudioDocument(Host, Entry.Clip.Path);
					}
					else
						Editor::TextFaint("%s", Entry.Clip.Path.empty() ? "No sound picked for this clip." : "The sound couldn't be loaded.");
				}
			}
			ImGui::EndChild();
			return;
		}

		Sound* Clip = AudioState.CurrentSound.Get();
		if (Clip == nullptr)
		{
			Editor::EmptyState("No sound loaded", "Open or import one from the toolbar, or from Assets.");
			return;
		}

		Editor::AssetHeader(ICON_MUSIC, GetAudioEditorColour(), AudioState.CurrentSound.Path, "Unsaved sound");
		if (ImGui::BeginChild("AudioPropertiesPanel", ImVec2(0.0f, 0.0f), false))
		{
			Editor::SectionTitle("Sound");
			DrawSoundInfo(*Clip);

			Editor::SectionTitle("Settings");
			const bool bCooked = AudioState.CurrentSound.Path.ends_with(".cas");
			ImGui::BeginDisabled(!bCooked);
			Editor::Reflection_EditStructContents((char*)&Clip->Settings, Reflection::FindStruct<SoundSettings>());
			ImGui::EndDisabled();
			if (!bCooked)
				Editor::TextFaint("A sound file plays as it is: import it into a .cas for settings.");

			// Import settings: edited aside, applied by importing again from the source it keeps
			if (bCooked)
			{
				Editor::SectionTitle("Import");
				if (AudioState.PendingImportOf != Clip)
				{
					AudioState.PendingImportOf = Clip;
					AudioState.PendingImport   = Clip->ImportSettings;
				}
				Editor::Reflection_EditStructContents((char*)&AudioState.PendingImport, Reflection::FindStruct<SoundImportSettings>());

				const SoundImportSettings& Was = Clip->ImportSettings;
				const SoundImportSettings& Now = AudioState.PendingImport;
				const bool bChanged = Was.Format != Now.Format || Was.Quality != Now.Quality || Was.LoadMode != Now.LoadMode || Was.MaxSampleRate != Now.MaxSampleRate || Was.bForceMono != Now.bForceMono;

				ImGui::Spacing();
				if (ImGui::Button(bChanged ? ICON_REFRESH " Apply" : ICON_REFRESH " Reimport", bChanged))
				{
					StopAudioPreview(World);
					const std::string RelativePath = AudioState.CurrentSound.Path;
					const std::filesystem::path AbsolutePath = std::filesystem::path(GCurrentProject->DataPath) / RelativePath;
					std::unique_ptr<Sound> Imported(ReimportSound(*Clip, Now));
					if (Imported != nullptr && SaveSoundAsset(*Imported, AbsolutePath.string().c_str()))
						AssetSystem::Get().ReloadAsset(RelativePath); // Clip is gone after this
					else
						Log::Error("Couldn't import %s again", RelativePath.c_str());
				}
				else if (bChanged)
				{
					ImGui::SameLine();
					if (ImGui::Button("Revert"))
						AudioState.PendingImport = Clip->ImportSettings;
					Editor::TextFaint("Applying imports the sound again from its source.");
				}
			}
		}
		ImGui::EndChild();
	}

	void DrawAudioWorkspace(EngineWorld& World, HAudioEditorState& AudioState, const HDocumentHost<HAudioEditorState>& Host)
	{
		DrawAudioToolbar(World, AudioState, Host);
		UpdateAudioWaveform(AudioState);

		ImGui::Spacing();
		const ImGuiStyle& Style = ImGui::GetStyle();
		const ImVec2 WorkspaceSize = ImGui::GetContentRegionAvail();
		const float TransportHeight = ImGui::GetFrameHeight() + Style.WindowPadding.y * 2.0f;
		const float TopHeight = Math::Max(160.0f, WorkspaceSize.y - TransportHeight - Style.ItemSpacing.y);

		if (ImGui::BeginChild("AudioWorkspaceTop", ImVec2(0.0f, TopHeight), false, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse))
		{
			if (ImGui::BeginTable("AudioWorkspaceLayout", 2, ImGuiTableFlags_Resizable | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_BordersInnerV, ImGui::GetContentRegionAvail()))
			{
				ImGui::TableSetupColumn("AudioWaveformColumn", ImGuiTableColumnFlags_WidthStretch, 1.6f);
				ImGui::TableSetupColumn("AudioPropertiesColumn", ImGuiTableColumnFlags_WidthStretch, 1.0f);
				ImGui::TableNextRow();

				ImGui::TableSetColumnIndex(0);
				if (BeginPreviewPanel("AudioWaveformPanel"))
					DrawAudioWaveform(World, AudioState);
				ImGui::EndChild();

				// Sounds dropped on an event's waveform become its clips
				SoundEvent* Event = AudioState.CurrentEvent.Get();
				if (const Editor::HAssetDragPayload* Dragged = Editor::GetDraggedAsset();
					Event != nullptr && Dragged != nullptr && Dragged->Type == Reflection::FindStruct<Sound>() && ImGui::BeginDragDropTarget())
				{
					if (const Editor::HAssetDragPayload* Dropped = Editor::AcceptAssetDrop())
					{
						HSoundEventClip Entry;
						Entry.Clip.Path = Dropped->Path;
						Entry.Clip.Resolve();
						Event->Clips.push_back(std::move(Entry));
						AudioState.ShownClip = (int)Event->Clips.size() - 1;
					}
					ImGui::EndDragDropTarget();
				}

				ImGui::TableSetColumnIndex(1);
				DrawAudioProperties(World, AudioState, Host);

				ImGui::EndTable();
			}
		}
		ImGui::EndChild();

		if (ImGui::BeginChild("AudioTransportPanel", ImVec2(0.0f, 0.0f), ImGuiChildFlags_Borders, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse))
			DrawAudioTransport(World, AudioState);
		ImGui::EndChild();
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Documents

	// The open documents of one asset workspace, shown as tabs. Only the active document holds the
	// workspace's preview renderer (one GPU scene, render graph and renderer context, however many
	// documents are open); the others keep just their asset and editor state, and release their
	// content from the preview scene when they stop being active. Opening, switching and closing
	// requested while drawing are applied by ApplyRequests, before the next update.
	template <typename TState>
	class TAssetDocuments
	{
	public:
		const char* Icon         = "";
		const char* UntitledName = "Untitled";

		std::function<const char*(const TState&)> GetIcon;         // optional: an icon per document, instead of Icon
		std::function<std::string(const TState&)>  GetPath;         // relative asset path; empty when not saved
		std::function<void(TState&)>               ReleasePreview;  // editors with a preview: removes the document's scene content
		std::function<void(TState&, EngineWorld&)> DestroyDocument; // frees the document's asset

		// Drawn while no document is open: the editor's toolbar and empty states. Never updated or rendered.
		TState Placeholder;

	public:
		TState* GetActive()
		{
			return Active >= 0 ? Documents[Active].State.get() : nullptr;
		}

		TState& GetActiveOrPlaceholder()
		{
			TState* State = GetActive();
			return State != nullptr ? *State : Placeholder;
		}

		TState* Find(const std::string& RelativePath)
		{
			if (RelativePath.empty())
				return nullptr;

			const std::string Wanted = NormalisePath(RelativePath);
			for (int Index = 0; Index < (int)Documents.size(); Index++)
			{
				if (NormalisePath(GetPath(*Documents[Index].State)) == Wanted)
				{
					PendingActive = Index;
					return Documents[Index].State.get();
				}
			}
			return nullptr;
		}

		TState& Create()
		{
			Documents.push_back(HDocument{ std::make_unique<TState>(), NextId++ });
			PendingActive = (int)Documents.size() - 1;
			return *Documents.back().State;
		}

		void Close(TState& State)
		{
			for (const HDocument& Document : Documents)
			{
				if (Document.State.get() == &State)
					PendingClose.push_back(Document.Id);
			}
		}

		HDocumentHost<TState> MakeHost()
		{
			HDocumentHost<TState> Host;
			Host.Find   = [this](const std::string& RelativePath) { return Find(RelativePath); };
			Host.Create = [this]() -> TState& { return Create(); };
			Host.Close  = [this](TState& State) { Close(State); };
			return Host;
		}

		// The workspace's OpenAsset: activates the asset's tab, or loads it into a new one. A document
		// that fails to load is dropped at once.
		bool OpenAsset(EngineWorld& World, const std::string& RelativePath, const std::function<bool(TState&)>& Load)
		{
			if (Find(RelativePath) != nullptr)
				return true;

			const int PreviousPending = PendingActive;
			TState& State = Create();
			if (Load(State))
				return true;

			DestroyDocument(State, World);
			Documents.pop_back();
			PendingActive = PreviousPending;
			return false;
		}

		// Applies closing and switching requests; call before updating the active document.
		void ApplyRequests(EngineWorld& World)
		{
			for (u32 Id : PendingClose)
			{
				const int Index = FindIndex(Id);
				if (Index < 0)
					continue;

				if (Index == Active)
				{
					Deactivate();
					Active = -1;
				}

				DestroyDocument(*Documents[Index].State, World);
				Documents.erase(Documents.begin() + Index);

				if (Active > Index)
					Active--;
				if (PendingActive == Index)
					PendingActive = -1;
				else if (PendingActive > Index)
					PendingActive--;

				// Closing the active tab shows its neighbour.
				if (Active < 0 && PendingActive < 0 && !Documents.empty())
					PendingActive = Math::Min(Index, (int)Documents.size() - 1);
			}
			PendingClose.clear();

			if (PendingActive >= 0 && PendingActive != Active)
			{
				Deactivate();
				Active = PendingActive;
				if (HPreviewViewport* Preview = GetPreview(*GetActive()))
					Preview->TakeRenderer(IdleRenderer);
			}
			PendingActive = -1;

			// Nothing open: free the renderer's scene and render targets.
			if (Documents.empty() && IdleRenderer.IsInitialised())
				IdleRenderer.Destroy();
		}

		// A tab per document: click to switch, close button or middle click to close, path on hover.
		void DrawTabs()
		{
			if (Documents.empty())
				return;

			const int Shown = PendingActive >= 0 ? PendingActive : Active;
			const u32 ShownId = Shown >= 0 ? Documents[Shown].Id : 0;
			u32 SelectedId = 0;

			ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f, 5.0f));
			if (ImGui::BeginTabBar("##Documents", ImGuiTabBarFlags_FittingPolicyScroll | ImGuiTabBarFlags_DrawSelectedOverline))
			{
				for (int Index = 0; Index < (int)Documents.size(); Index++)
				{
					const HDocument& Document = Documents[Index];
					const std::string Path = GetPath(*Document.State);
					const std::string Name = Path.empty() ? std::string(UntitledName) : std::filesystem::path(Path).stem().string();
					const char* DocumentIcon = GetIcon ? GetIcon(*Document.State) : Icon;
					const std::string Label = std::string(DocumentIcon) + " " + Name + "###Document" + std::to_string(Document.Id);

					// ImGui keeps its own selection: follow ours when it was changed by opening or closing.
					const ImGuiTabItemFlags Flags = (Document.Id == ShownId && ShownId != LastShownId) ? ImGuiTabItemFlags_SetSelected : 0;
					bool bOpen = true;
					if (ImGui::BeginTabItem(Label.c_str(), &bOpen, Flags))
					{
						SelectedId = Document.Id;
						ImGui::EndTabItem();
					}
					if (ImGui::IsItemClicked(ImGuiMouseButton_Left))
						PendingActive = Index;
					if (!Path.empty() && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
						ImGui::SetTooltip("%s", Path.c_str());
					if (!bOpen)
						PendingClose.push_back(Document.Id);
				}
				ImGui::EndTabBar();
			}
			ImGui::PopStyleVar();
			LastShownId = SelectedId;
		}

		// At shutdown, while the device is alive.
		void DestroyAll(EngineWorld& World)
		{
			Deactivate();
			Active = -1;
			for (HDocument& Document : Documents)
				DestroyDocument(*Document.State, World);
			Documents.clear();
			DestroyDocument(Placeholder, World);
			IdleRenderer.Destroy();
		}

	private:
		struct HDocument
		{
			std::unique_ptr<TState> State;
			u32                     Id = 0;
		};

		static std::string NormalisePath(const std::string& Path)
		{
			return std::filesystem::path(Path).lexically_normal().generic_string();
		}

		static HPreviewViewport* GetPreview(TState& State)
		{
			if constexpr (requires { State.Preview; })
				return &State.Preview;
			else
				return nullptr;
		}

		int FindIndex(u32 Id) const
		{
			for (int Index = 0; Index < (int)Documents.size(); Index++)
			{
				if (Documents[Index].Id == Id)
					return Index;
			}
			return -1;
		}

		// The active document gives its preview content and renderer up.
		void Deactivate()
		{
			TState* Current = GetActive();
			if (Current == nullptr)
				return;

			if (HPreviewViewport* Preview = GetPreview(*Current))
			{
				if (Preview->IsInitialised() && ReleasePreview)
					ReleasePreview(*Current);
				IdleRenderer.TakeRenderer(*Preview);
			}
		}

	private:
		std::vector<HDocument> Documents;
		int Active        = -1;
		int PendingActive = -1;
		u32 NextId        = 1;
		u32 LastShownId   = 0;
		std::vector<u32> PendingClose;

		// Holds the renderer while no document is active.
		HPreviewViewport IdleRenderer;
	};

	template <typename TState>
	using HAssetDocumentsPtr = std::shared_ptr<TAssetDocuments<TState>>;

	// The content window of a document workspace: tabs, then the active document's editor.
	template <typename TState, typename TDrawFn>
	static void DrawDocumentWorkspace(TAssetDocuments<TState>& Docs, TDrawFn&& Draw)
	{
		Docs.DrawTabs();
		Draw(Docs.GetActiveOrPlaceholder(), Docs.MakeHost());
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Workspaces

	void RegisterAssetEditorWorkspaces()
	{
		auto AudioDocs = std::make_shared<TAssetDocuments<HAudioEditorState>>();
		AudioDocs->Icon         = ICON_VOLUME;
		AudioDocs->UntitledName = "New Sound Event";
		AudioDocs->GetIcon      = [](const HAudioEditorState& State) { return State.CurrentEvent.Path.empty() ? ICON_MUSIC : ICON_VOLUME; };
		AudioDocs->GetPath      = [](const HAudioEditorState& State)
		{
			if (!State.CurrentEvent.Path.empty())
				return IsTransientAudioEditorPath(State.CurrentEvent.Path) ? std::string() : State.CurrentEvent.Path;
			return State.CurrentSound.Path;
		};
		AudioDocs->DestroyDocument = [](HAudioEditorState& State, EngineWorld& World) { DestroyAudioEditor(State, World); };
		HEditorWorkspace Audio;
		Audio.Label      = ICON_VOLUME " Audio";
		Audio.AssetTypes = { Reflection::FindStruct<Sound>(), Reflection::FindStruct<SoundEvent>() };
		Audio.OpenAsset  = [AudioDocs](HEditorState&, EngineWorld& World, const std::string& Path)
		{
			return AudioDocs->OpenAsset(World, Path, [&](HAudioEditorState& State) { return OpenAudioAsset(State, Path); });
		};
		// No preview renderer: requests can be applied in the UI pass. The preview's playhead
		// follows while other workspaces are shown.
		Audio.UpdateAlways = [AudioDocs](HEditorState&, EngineWorld& World)
		{
			AudioDocs->ApplyRequests(World);
			UpdateAudioPreview(World);
		};
		Audio.Draw = [AudioDocs](HEditorState&, EngineWorld& World)
		{
			DrawDocumentWorkspace(*AudioDocs, [&](HAudioEditorState& State, const auto& Host) { DrawAudioWorkspace(World, State, Host); });
		};
		Audio.Destroy = [AudioDocs](HEditorState&, EngineWorld& World) { AudioDocs->DestroyAll(World); };
		RegisterEditorWorkspace(std::move(Audio));

		auto TextureDocs = std::make_shared<TAssetDocuments<HTextureEditorState>>();
		TextureDocs->Icon            = ICON_IMAGE;
		TextureDocs->UntitledName    = "Untitled Texture";
		TextureDocs->GetPath         = [](const HTextureEditorState& State) { return State.CurrentPath; };
		TextureDocs->DestroyDocument = [](HTextureEditorState& State, EngineWorld& World) { DestroyTextureEditorTexture(State, World.Device); };
		HEditorWorkspace Textures;
		Textures.Label      = ICON_IMAGE " Textures";
		Textures.AssetTypes = { Reflection::FindStruct<Texture2>() };
		Textures.OpenAsset  = [TextureDocs](HEditorState&, EngineWorld& World, const std::string& Path)
		{
			return TextureDocs->OpenAsset(World, Path, [&](HTextureEditorState& State) { return OpenTextureAsset(State, World.Device, Path); });
		};
		// No preview renderer: requests can be applied in the UI pass.
		Textures.UpdateAlways = [TextureDocs](HEditorState&, EngineWorld& World)
		{
			TextureDocs->ApplyRequests(World);
			FlushRetiredTextureEditorTextures(World.Device);
		};
		Textures.Draw = [TextureDocs](HEditorState&, EngineWorld& World)
		{
			DrawDocumentWorkspace(*TextureDocs, [&](HTextureEditorState& State, const auto& Host) { DrawTextureWorkspace(World, State, Host); });
		};
		Textures.Destroy = [TextureDocs](HEditorState&, EngineWorld& World)
		{
			TextureDocs->DestroyAll(World);
			FlushRetiredTextureEditorTextures(World.Device, true);
		};
		RegisterEditorWorkspace(std::move(Textures));

		auto MeshDocs = std::make_shared<TAssetDocuments<HMeshEditorState>>();
		MeshDocs->Icon            = ICON_BOX;
		MeshDocs->UntitledName    = "Untitled Mesh";
		MeshDocs->GetPath         = [](const HMeshEditorState& State) { return State.CurrentPath; };
		MeshDocs->ReleasePreview  = ReleaseMeshPreviewContent;
		MeshDocs->DestroyDocument = [](HMeshEditorState& State, EngineWorld& World) { DestroyMeshEditor(State, World); };
		HEditorWorkspace Meshes;
		Meshes.Label      = ICON_BOX " Meshes";
		Meshes.AssetTypes = { Reflection::FindStruct<Mesh2>() };
		Meshes.OpenAsset  = [MeshDocs](HEditorState&, EngineWorld& World, const std::string& Path)
		{
			return MeshDocs->OpenAsset(World, Path, [&](HMeshEditorState& State) { return OpenMeshAsset(State, World, Path); });
		};
		Meshes.Update = [MeshDocs](HEditorState&, EngineWorld& World)
		{
			MeshDocs->ApplyRequests(World);
			if (HMeshEditorState* State = MeshDocs->GetActive())
				UpdateMeshPreview(*State, World);
		};
		Meshes.Render = [MeshDocs](HEditorState&, EngineWorld&, VkSemaphore Wait)
		{
			HMeshEditorState* State = MeshDocs->GetActive();
			return State != nullptr && State->Preview.IsInitialised() ? State->Preview.Render(Wait) : Wait;
		};
		Meshes.Draw = [MeshDocs](HEditorState&, EngineWorld& World)
		{
			DrawDocumentWorkspace(*MeshDocs, [&](HMeshEditorState& State, const auto& Host) { DrawMeshWorkspace(World, State, Host); });
		};
		Meshes.Destroy = [MeshDocs](HEditorState&, EngineWorld& World) { MeshDocs->DestroyAll(World); };
		RegisterEditorWorkspace(std::move(Meshes));

		auto MaterialDocs = std::make_shared<TAssetDocuments<HMaterialEditorState>>();
		MaterialDocs->Icon            = ICON_CIRCLE;
		MaterialDocs->UntitledName    = "New Material";
		MaterialDocs->GetPath         = [](const HMaterialEditorState& State) { return State.CurrentMaterial.Path; };
		MaterialDocs->ReleasePreview  = ReleaseMaterialPreviewContent;
		MaterialDocs->DestroyDocument = [](HMaterialEditorState& State, EngineWorld&)
		{
			DestroyMaterialEditor(State);
			ResetMaterialEditorAsset(State);
		};
		HEditorWorkspace Materials;
		Materials.Label      = ICON_CIRCLE " Materials";
		Materials.AssetTypes = { Reflection::FindStruct<Material>() };
		Materials.OpenAsset  = [MaterialDocs](HEditorState&, EngineWorld& World, const std::string& Path)
		{
			return MaterialDocs->OpenAsset(World, Path, [&](HMaterialEditorState& State) { return OpenMaterialAsset(State, Path); });
		};
		Materials.Update = [MaterialDocs](HEditorState&, EngineWorld& World)
		{
			MaterialDocs->ApplyRequests(World);
			if (HMaterialEditorState* State = MaterialDocs->GetActive())
				UpdateMaterialPreview(*State, World);
		};
		Materials.Render = [MaterialDocs](HEditorState&, EngineWorld&, VkSemaphore Wait)
		{
			HMaterialEditorState* State = MaterialDocs->GetActive();
			return State != nullptr && State->Preview.IsInitialised() ? State->Preview.Render(Wait) : Wait;
		};
		Materials.Draw = [MaterialDocs](HEditorState&, EngineWorld& World)
		{
			DrawDocumentWorkspace(*MaterialDocs, [&](HMaterialEditorState& State, const auto& Host) { DrawMaterialWorkspace(World, State, Host); });
		};
		Materials.Destroy = [MaterialDocs](HEditorState&, EngineWorld& World) { MaterialDocs->DestroyAll(World); };
		RegisterEditorWorkspace(std::move(Materials));

		auto ParticleDocs = std::make_shared<TAssetDocuments<HParticleEditorState>>();
		ParticleDocs->Icon         = ICON_SPARKLES;
		ParticleDocs->UntitledName = "New Particle System";
		ParticleDocs->GetPath      = [](const HParticleEditorState& State)
		{
			return IsTransientParticleEditorPath(State.CurrentSystem.Path) ? std::string() : State.CurrentSystem.Path;
		};
		ParticleDocs->ReleasePreview  = ReleaseParticlePreviewContent;
		ParticleDocs->DestroyDocument = [](HParticleEditorState& State, EngineWorld&)
		{
			DestroyParticleEditor(State);
			ResetParticleEditorAsset(State);
		};
		HEditorWorkspace Particles;
		Particles.Label      = ICON_SPARKLES " Particles";
		Particles.AssetTypes = { Reflection::FindStruct<HParticleEmitterSettings>() };
		Particles.OpenAsset  = [ParticleDocs](HEditorState&, EngineWorld& World, const std::string& Path)
		{
			return ParticleDocs->OpenAsset(World, Path, [&](HParticleEditorState& State) { return OpenParticleAsset(State, Path); });
		};
		Particles.Update = [ParticleDocs](HEditorState& Editor, EngineWorld& World)
		{
			ParticleDocs->ApplyRequests(World);
			if (HParticleEditorState* State = ParticleDocs->GetActive())
				UpdateParticlePreview(*State, World.Device, Editor.DeltaTime);
		};
		Particles.Render = [ParticleDocs](HEditorState&, EngineWorld&, VkSemaphore Wait)
		{
			HParticleEditorState* State = ParticleDocs->GetActive();
			return State != nullptr && State->Preview.IsInitialised() && GetEditedParticleSettings(*State) ? State->Preview.Render(Wait) : Wait;
		};
		Particles.Draw = [ParticleDocs](HEditorState&, EngineWorld&)
		{
			DrawDocumentWorkspace(*ParticleDocs, [&](HParticleEditorState& State, const auto& Host) { DrawParticlesWorkspace(State, Host); });
		};
		Particles.Destroy = [ParticleDocs](HEditorState&, EngineWorld& World) { ParticleDocs->DestroyAll(World); };
		RegisterEditorWorkspace(std::move(Particles));

		auto AnimationDocs = std::make_shared<TAssetDocuments<HAnimationEditorState>>();
		AnimationDocs->Icon            = ICON_FILM;
		AnimationDocs->UntitledName    = "Untitled Animation";
		AnimationDocs->GetPath         = [](const HAnimationEditorState& State) { return State.CurrentPath; };
		AnimationDocs->ReleasePreview  = ReleaseAnimationPreviewContent;
		AnimationDocs->DestroyDocument = [](HAnimationEditorState& State, EngineWorld& World) { DestroyAnimationEditor(State, World); };
		HEditorWorkspace Animation;
		Animation.Label      = ICON_FILM " Animation";
		Animation.AssetTypes = { Reflection::FindStruct<AnimClip>() };
		Animation.OpenAsset  = [AnimationDocs](HEditorState&, EngineWorld& World, const std::string& Path)
		{
			return AnimationDocs->OpenAsset(World, Path, [&](HAnimationEditorState& State) { return OpenAnimationAsset(State, Path); });
		};
		Animation.Update = [AnimationDocs](HEditorState& Editor, EngineWorld& World)
		{
			AnimationDocs->ApplyRequests(World);
			if (HAnimationEditorState* State = AnimationDocs->GetActive())
				UpdateAnimationPreview(*State, World, Editor.DeltaTime);
		};
		Animation.Render = [AnimationDocs](HEditorState&, EngineWorld&, VkSemaphore Wait)
		{
			HAnimationEditorState* State = AnimationDocs->GetActive();
			return State != nullptr && State->Preview.IsInitialised() ? State->Preview.Render(Wait) : Wait;
		};
		Animation.Draw = [AnimationDocs](HEditorState&, EngineWorld& World)
		{
			DrawDocumentWorkspace(*AnimationDocs, [&](HAnimationEditorState& State, const auto& Host) { DrawAnimationWorkspace(World, State, Host); });
		};
		Animation.Destroy = [AnimationDocs](HEditorState&, EngineWorld& World) { AnimationDocs->DestroyAll(World); };
		RegisterEditorWorkspace(std::move(Animation));

		RegisterInputWorkspace();
	}

}
