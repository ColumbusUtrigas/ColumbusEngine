#include <Editor/CommonUI.h>
#include "Editor/AssetThumbnails.h"
#include "Graphics/UIIcons.h"
#include <Core/Reflection.h>
#include <Core/Serialisation.h>
#include <Core/Util.h>
#include <Math/InterpolationCurve.h>
#include <Math/Quaternion.h>
#include <Math/Vector2.h>
#include <Math/Vector3.h>
#include <Math/Vector4.h>
#include <Scene/Project.h>
#include <Graphics/DebugUI.h>
#include <Graphics/World.h>
#include <imgui_internal.h>
#include <Lib/imgui/misc/cpp/imgui_stdlib.h>
#include <Lib/implot/implot.h>
#include <Lib/nativefiledialog/src/include/nfd.h>

#include <cfloat>
#include <climits>
#include <cstdarg>
#include <cctype>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <type_traits>
#include <unordered_map>


namespace Columbus::Editor
{
	_CommonUISettings CommonUISettings;
	std::function<void(const std::string& Path, const Reflection::Struct* Type)> OnOpenAssetRequested;
	std::function<void(const std::string& Path)> OnRevealAssetRequested;
	HAssetThumbnails* AssetThumbnails = nullptr;

	void SetAssetDragPayload(const Reflection::Struct* Type, const std::string& Path)
	{
		HAssetDragPayload Payload;
		Payload.Type = Type;
		snprintf(Payload.Path, sizeof(Payload.Path), "%s", Path.c_str());
		ImGui::SetDragDropPayload(AssetDragPayloadType, &Payload, sizeof(Payload));
	}

	const HAssetDragPayload* GetDraggedAsset()
	{
		const ImGuiPayload* Payload = ImGui::GetDragDropPayload();
		return Payload != nullptr && Payload->IsDataType(AssetDragPayloadType) ? static_cast<const HAssetDragPayload*>(Payload->Data) : nullptr;
	}

	const HAssetDragPayload* AcceptAssetDrop(ImGuiDragDropFlags Flags)
	{
		const ImGuiPayload* Payload = ImGui::AcceptDragDropPayload(AssetDragPayloadType, Flags);
		return Payload != nullptr && Payload->IsDelivery() ? static_cast<const HAssetDragPayload*>(Payload->Data) : nullptr;
	}

	// Asset types with thumbnails (see HAssetThumbnails)
	static bool HasAssetThumbnailType(const Reflection::Struct* Type)
	{
		return Type == Reflection::FindStruct<Texture2>() || Type == Reflection::FindStruct<Material>()
			|| Type == Reflection::FindStruct<Mesh2>() || Type == Reflection::FindStruct<HLevel>();
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Helper for UI property metadata
	struct FieldUIMetadata
	{
		bool NoEdit = false;
		bool Hidden = false;
		bool NoArrayResize = false;
		bool CommitOnEnter = false;
		bool Logarithmic   = false; // a slider with room for small values, to five decimals
		bool HasSliderLimits = false;
		float SliderMin = 0.0f;
		float SliderMax = 0.0f;
		bool IsPicker = false;
		bool IsColor = false;
		bool IsHDR = false;
		bool UseChannelColours = false;
		bool IsGradient = false;

		// Min(x) Max(x): the value is kept within them (drags and sliders)
		bool HasMin = false;
		bool HasMax = false;
		float Min = 0.0f;
		float Max = 0.0f;
		std::string Units;   // Units(dB): shown after the value
		std::string Tooltip; // Tooltip(text): on the label; the text cannot hold ')'
		std::string ShowIf;  // ShowIf(Field=Value): shown only while the sibling enum or bool Field has Value
	};

	// The text inside Name(...) in Meta, where Name starts a word ("Min(" is not found in "SliderMin(").
	static bool FindFieldMetadataArgument(const std::string& Meta, const char* Name, std::string& OutArgument)
	{
		const size_t NameLength = strlen(Name);
		for (size_t At = Meta.find(Name); At != std::string::npos; At = Meta.find(Name, At + 1))
		{
			if (At > 0 && isalpha((unsigned char)Meta[At - 1]))
				continue;
			const size_t Begin = At + NameLength;
			const size_t End = Meta.find(')', Begin);
			if (End == std::string::npos)
				return false;
			OutArgument = Meta.substr(Begin, End - Begin);
			return true;
		}
		return false;
	}

	static FieldUIMetadata ParseFieldMetadata(const char* InMeta)
	{
		FieldUIMetadata Result;

		if (!InMeta)
			return Result;

		// The tooltip's text is not read for flags
		std::string MetaText = InMeta;
		if (FindFieldMetadataArgument(MetaText, "Tooltip(", Result.Tooltip))
		{
			const size_t At = MetaText.find("Tooltip(");
			MetaText.erase(At, MetaText.find(')', At) - At + 1);
		}
		const char* Meta = MetaText.c_str();

		FindFieldMetadataArgument(MetaText, "ShowIf(", Result.ShowIf);

		std::string Argument;
		if (FindFieldMetadataArgument(MetaText, "Min(", Argument))
		{
			Result.HasMin = true;
			Result.Min = (float)atof(Argument.c_str());
		}
		if (FindFieldMetadataArgument(MetaText, "Max(", Argument))
		{
			Result.HasMax = true;
			Result.Max = (float)atof(Argument.c_str());
		}
		FindFieldMetadataArgument(MetaText, "Units(", Result.Units);

		// Parse slider limits
		const char* SliderMin = strstr(Meta, "SliderMin(");
		if (SliderMin)
		{
			SliderMin += 10; // Skip "SliderMin("
			Result.SliderMin = (float)atof(SliderMin);
			Result.HasSliderLimits = true;
		}

		const char* SliderMax = strstr(Meta, "SliderMax(");
		if (SliderMax)
		{
			SliderMax += 10; // Skip "SliderMax("
			Result.SliderMax = (float)atof(SliderMax);
			Result.HasSliderLimits = true;
		}

		// Parse flags
		Result.NoEdit = strstr(Meta, "Noedit") != nullptr;
		Result.Hidden = strstr(Meta, "Hidden") != nullptr;
		Result.NoArrayResize = strstr(Meta, "NoArrayResize") != nullptr;
		Result.CommitOnEnter = strstr(Meta, "EnterCommits") != nullptr;
		Result.Logarithmic   = strstr(Meta, "Logarithmic") != nullptr;
		Result.IsPicker = strstr(Meta, "Picker") != nullptr;
		Result.IsColor = strstr(Meta, "Colour") != nullptr && strstr(Meta, "ColourChannels") == nullptr;
		Result.IsHDR = strstr(Meta, "HDR") != nullptr;
		Result.UseChannelColours = strstr(Meta, "ColourChannels") != nullptr;
		Result.IsGradient = strstr(Meta, "Gradient") != nullptr;

		return Result;
	}

	// "ShadowDepthBias" -> "Shadow Depth Bias", "RTGIDenoise" -> "RTGI Denoise": words split at case changes.
	static const char* GetDisplayName(const char* Name)
	{
		static std::unordered_map<const char*, std::string> Cache;
		auto Found = Cache.find(Name);
		if (Found != Cache.end())
			return Found->second.c_str();

		std::string Display;
		const size_t Length = strlen(Name);
		size_t First = 0;
		// Boolean prefix: "bEmit" -> "Emit"
		if (Length > 1 && Name[0] == 'b' && isupper((unsigned char)Name[1]))
			First = 1;
		for (size_t Index = First; Index < Length; Index++)
		{
			const char C = Name[Index];
			if (C == '_')
			{
				if (!Display.empty() && Display.back() != ' ')
					Display += ' ';
				continue;
			}
			if (Index > First && isupper((unsigned char)C))
			{
				const char Previous = Name[Index - 1];
				const char Next = Index + 1 < Length ? Name[Index + 1] : '\0';
				const char AfterNext = Index + 2 < Length ? Name[Index + 2] : '\0';
				// A plural acronym stays whole: "LightmapUVs" -> "Lightmap UVs"
				const bool bPluralAcronym = Next == 's' && !islower((unsigned char)AfterNext);
				if (islower((unsigned char)Previous) || isdigit((unsigned char)Previous)
					|| (isupper((unsigned char)Previous) && islower((unsigned char)Next) && !bPluralAcronym))
					Display += ' ';
			}
			Display += C;
		}
		return Cache.emplace(Name, std::move(Display)).first->second.c_str();
	}

	// "LightType::Point" -> "Point"
	static const char* GetEnumValueDisplayName(const char* Name)
	{
		const char* Separator = strrchr(Name, ':');
		return Separator != nullptr ? Separator + 1 : Name;
	}


	///////////////////////////////////////////////////////////////////////////////////////////////
	// Custom UI specialisations for reflected types

	struct CurvePlotViewState
	{
		float MinValue = -1.0f;
		float MaxValue = 1.0f;
		bool bInitialised = false;
		bool bWasDraggingPoint = false;
	};

	struct CurveEditorState
	{
		int SelectedIndex = -1;
		int ActiveGradientStop = -1;
		CurvePlotViewState PlotView;
	};

	static std::unordered_map<ImGuiID, CurveEditorState> GCurveEditorStates;
	static ImGuiID GActiveCurveEditorId = 0;

	static constexpr const char* GVectorChannelLabels[] = { "X", "Y", "Z", "W" };
	static constexpr const char* GColorChannelLabels[] = { "R", "G", "B", "A" };

	static ImPlotSpec MakeCurveLineSpec(const ImVec4& Colour, float Weight, ImPlotItemFlags Flags = 0)
	{
		ImPlotSpec Spec;
		Spec.LineColor = Colour;
		Spec.LineWeight = Weight;
		Spec.Flags = Flags;
		return Spec;
	}

	static ImVec4 GetCurveChannelColor(int Component, bool bIsColorCurve)
	{
		const DebugUI::HTheme& Theme = DebugUI::GetTheme();
		switch (Component)
		{
			case 0: return Theme.AxisX;
			case 1: return Theme.AxisY;
			case 2: return Theme.AxisZ;
			default: return bIsColorCurve ? Theme.Text : Theme.AxisW;
		}
	}

	static ImVec4 ToImVec4(const Vector3& Value)
	{
		return ImVec4(Value.X, Value.Y, Value.Z, 1.0f);
	}

	static ImVec4 ToImVec4(const Vector4& Value)
	{
		return ImVec4(Value.X, Value.Y, Value.Z, Value.W);
	}

	static ImVec4 GetAxisColour(int Component)
	{
		const DebugUI::HTheme& Theme = DebugUI::GetTheme();
		switch (Component)
		{
			case 0: return Theme.AxisX;
			case 1: return Theme.AxisY;
			case 2: return Theme.AxisZ;
			default: return Theme.AxisW;
		}
	}

	// A float field; Color draws an axis bar on its left edge.
	static bool DrawStyledFloatField(const char* Label, float& Value, const ImVec4* Color, bool bDragEdit)
	{
		const bool Changed = bDragEdit
			? ImGui::DragFloat(Label, &Value, 0.01f, 0.0f, 0.0f, "%.3f")
			: ImGui::InputFloat(Label, &Value, 0.0f, 0.0f, "%.3f");

		if (Color)
		{
			const ImVec2 Min = ImGui::GetItemRectMin();
			const ImVec2 Max = ImGui::GetItemRectMax();
			ImGui::GetWindowDrawList()->AddRectFilled(Min, ImVec2(Min.x + 3.0f, Max.y), ImGui::GetColorU32(*Color),
				ImGui::GetStyle().FrameRounding, ImDrawFlags_RoundCornersLeft);
		}

		return Changed;
	}

	// The components side by side in the value column of a property row labelled Label (none when empty).
	static bool DrawInlineFloatComponents(const char* Label, float* Values, int ComponentCount, const char* const* ComponentLabels, bool bUseChannelColours, bool bDragEdit, bool bIsColorSemantic = false)
	{
		bool Changed = false;
		if (Label && Label[0] != '\0')
			PropertyLabel(GetDisplayName(Label));
		ImGui::PushID(Label ? Label : "InlineFloatComponents");

		const float Spacing = ImGui::GetStyle().ItemInnerSpacing.x;
		const float TotalWidth = ImGui::CalcItemWidth();
		GImGui->NextItemData.HasFlags &= ~ImGuiNextItemDataFlags_HasWidth;
		const float ComponentWidth = IM_TRUNC((TotalWidth - Spacing * (ComponentCount - 1)) / ComponentCount);
		for (int Component = 0; Component < ComponentCount; Component++)
		{
			ImGui::PushID(Component);
			if (Component > 0)
				ImGui::SameLine(0.0f, Spacing);

			const bool bLast = Component == ComponentCount - 1;
			ImGui::SetNextItemWidth(bLast ? TotalWidth - (ComponentWidth + Spacing) * (ComponentCount - 1) : ComponentWidth);
			const ImVec4 Color = bIsColorSemantic ? GetCurveChannelColor(Component, true) : GetAxisColour(Component);
			const ImVec4* ColorPtr = bUseChannelColours ? &Color : nullptr;
			std::string ComponentId = std::string("##") + ComponentLabels[Component];
			Changed |= DrawStyledFloatField(ComponentId.c_str(), Values[Component], ColorPtr, bDragEdit);
			if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
				ImGui::SetTooltip("%s", ComponentLabels[Component]);
			ImGui::PopID();
		}

		ImGui::PopID();
		return Changed;
	}

	static std::string GetArrayElementHeaderLabel(const Reflection::Struct* Struct, const void* ElementData, int Index)
	{
		std::string DisplayLabel;
		if (Struct && Struct->ArrayElementLabel)
		{
			DisplayLabel = Struct->ArrayElementLabel(ElementData, Index);
		}

		if (DisplayLabel.empty())
		{
			const char* StructName = Struct && Struct->Name ? Struct->Name : "Element";
			DisplayLabel = std::string(StructName) + " " + std::to_string(Index);
		}

		DisplayLabel += "##ArrayElement";
		DisplayLabel += std::to_string(Index);
		return DisplayLabel;
	}

	static float& GetCurveValueComponent(float& Value, int Component)
	{
		return Value;
	}

	static const float& GetCurveValueComponent(const float& Value, int Component)
	{
		return Value;
	}

	static float& GetCurveValueComponent(Vector2& Value, int Component)
	{
		return Component == 0 ? Value.X : Value.Y;
	}

	static const float& GetCurveValueComponent(const Vector2& Value, int Component)
	{
		return Component == 0 ? Value.X : Value.Y;
	}

	static float& GetCurveValueComponent(Vector3& Value, int Component)
	{
		switch (Component)
		{
			case 0: return Value.X;
			case 1: return Value.Y;
			default: return Value.Z;
		}
	}

	static const float& GetCurveValueComponent(const Vector3& Value, int Component)
	{
		switch (Component)
		{
			case 0: return Value.X;
			case 1: return Value.Y;
			default: return Value.Z;
		}
	}

	static float& GetCurveValueComponent(Vector4& Value, int Component)
	{
		switch (Component)
		{
			case 0: return Value.X;
			case 1: return Value.Y;
			case 2: return Value.Z;
			default: return Value.W;
		}
	}

	static const float& GetCurveValueComponent(const Vector4& Value, int Component)
	{
		switch (Component)
		{
			case 0: return Value.X;
			case 1: return Value.Y;
			case 2: return Value.Z;
			default: return Value.W;
		}
	}

	template <typename ValueType>
	static constexpr int GetCurveComponentCount()
	{
		if constexpr (std::is_same_v<ValueType, float>)
			return 1;
		else if constexpr (std::is_same_v<ValueType, Vector2>)
			return 2;
		else if constexpr (std::is_same_v<ValueType, Vector3>)
			return 3;
		else
			return 4;
	}

	template <typename ValueType>
	static const char* GetCurveNumericChannelLabel(int Component)
	{
		if constexpr (std::is_same_v<ValueType, float>)
			return "Value";
		else if constexpr (std::is_same_v<ValueType, Vector2>)
			return GVectorChannelLabels[Component];
		else if constexpr (std::is_same_v<ValueType, Vector3>)
			return GVectorChannelLabels[Component];
		else
			return GVectorChannelLabels[Component];
	}

	template <typename ValueType>
	static bool DrawCurveValueEditor(ValueType& Value, bool bIsColorCurve)
	{
		bool bChanged = false;
		const int ComponentCount = GetCurveComponentCount<ValueType>();

		for (int Component = 0; Component < ComponentCount; Component++)
		{
			if (Component > 0)
				ImGui::SameLine();

			ImGui::PushItemWidth(110.0f);
			float& ComponentValue = GetCurveValueComponent(Value, Component);
			const ImVec4 ChannelColor = GetCurveChannelColor(Component, bIsColorCurve);
			bChanged |= DrawStyledFloatField(GetCurveNumericChannelLabel<ValueType>(Component), ComponentValue, &ChannelColor, true);
			ImGui::PopItemWidth();
		}

		return bChanged;
	}

	static void UpdateCurvePlotViewRange(CurvePlotViewState& View, float TargetMin, float TargetMax, bool bAllowChange)
	{
		if (!View.bInitialised)
		{
			View.MinValue = TargetMin;
			View.MaxValue = TargetMax;
			View.bInitialised = true;
			return;
		}

		if (bAllowChange)
		{
			View.MinValue = TargetMin;
			View.MaxValue = TargetMax;
		}
	}

	template <typename CurveType>
	static void ComputeCurveValueRange(const CurveType& Curve, float& OutMinValue, float& OutMaxValue)
	{
		using CurveValueType = std::decay_t<decltype(std::declval<CurveType>().Points[0].Value)>;
		const int ComponentCount = GetCurveComponentCount<CurveValueType>();

		OutMinValue = FLT_MAX;
		OutMaxValue = -FLT_MAX;

		for (const auto& Point : Curve.Points)
		{
			for (int Component = 0; Component < ComponentCount; Component++)
			{
				const float Value = GetCurveValueComponent(Point.Value, Component);
				OutMinValue = std::min(OutMinValue, Value);
				OutMaxValue = std::max(OutMaxValue, Value);
			}
		}

		if (OutMinValue == FLT_MAX || OutMaxValue == -FLT_MAX)
		{
			OutMinValue = -1.0f;
			OutMaxValue = 1.0f;
			return;
		}

		if (fabsf(OutMaxValue - OutMinValue) < 0.1f)
		{
			OutMinValue -= 0.5f;
			OutMaxValue += 0.5f;
		}
		else
		{
			const float Padding = (OutMaxValue - OutMinValue) * 0.15f;
			OutMinValue -= Padding;
			OutMaxValue += Padding;
		}
	}

	template <typename CurveType>
	static int FindClosestCurvePointIndex(const CurveType& Curve, float Key)
	{
		if (Curve.Points.empty())
			return -1;

		int BestIndex = 0;
		float BestDistance = fabsf(Curve.Points[0].Key - Key);
		for (int i = 1; i < (int)Curve.Points.size(); i++)
		{
			const float Distance = fabsf(Curve.Points[i].Key - Key);
			if (Distance < BestDistance)
			{
				BestDistance = Distance;
				BestIndex = i;
			}
		}

		return BestIndex;
	}

	template <typename CurveType>
	static int AddCurvePoint(CurveType& Curve, int SelectedIndex)
	{
		float NewKey = 0.5f;
		if (!Curve.Points.empty())
		{
			if (SelectedIndex >= 0 && SelectedIndex < (int)Curve.Points.size())
			{
				if (SelectedIndex + 1 < (int)Curve.Points.size())
					NewKey = 0.5f * (Curve.Points[SelectedIndex].Key + Curve.Points[SelectedIndex + 1].Key);
				else if (SelectedIndex > 0)
					NewKey = 0.5f * (Curve.Points[SelectedIndex].Key + 1.0f);
				else
					NewKey = std::clamp(Curve.Points[SelectedIndex].Key + 0.1f, 0.0f, 1.0f);
			}
		}

		const auto NewValue = Curve.Interpolate(NewKey);
		Curve.Points.emplace_back(NewKey, NewValue);
		Curve.Sort();
		return FindClosestCurvePointIndex(Curve, NewKey);
	}

	template <typename CurveType>
	static void RemoveCurvePoint(CurveType& Curve, int& SelectedIndex)
	{
		if (SelectedIndex < 0 || SelectedIndex >= (int)Curve.Points.size())
			return;

		Curve.RemovePoint((size_t)SelectedIndex);
		if (Curve.Points.empty())
			SelectedIndex = -1;
		else if (SelectedIndex >= (int)Curve.Points.size())
			SelectedIndex = (int)Curve.Points.size() - 1;
	}

	template <typename CurveType>
	static void SetFlatCurvePreset(CurveType& Curve, int& SelectedIndex)
	{
		using CurveValueType = std::decay_t<decltype(std::declval<CurveType>().Points[0].Value)>;
		Curve.Points.clear();
		Curve.Points.emplace_back(0.0f, CurveValueType(1.0f));
		Curve.Points.emplace_back(1.0f, CurveValueType(1.0f));
		SelectedIndex = 0;
	}

	template <typename CurveType>
	static void FitCurvePlotView(CurveType& Curve, CurveEditorState& State)
	{
		float FitMin = -1.0f;
		float FitMax = 1.0f;
		ComputeCurveValueRange(Curve, FitMin, FitMax);
		UpdateCurvePlotViewRange(State.PlotView, FitMin, FitMax, true);
	}

	static const char* GetCurveInterpolationModeLabel(EInterpolationCurveMode Mode)
	{
		switch (Mode)
		{
			case EInterpolationCurveMode::Linear:   return "Linear";
			case EInterpolationCurveMode::Bezier:   return "Bezier";
			case EInterpolationCurveMode::Constant: return "Constant";
			default:                                return "Linear";
		}
	}

	template <typename CurveType>
	static bool DrawCurveEditorToolbar(const char* RemoveLabel, const char* FlatPresetLabel, CurveType& Curve, CurveEditorState& State, ImGuiID EditorId)
	{
		bool Changed = false;

		ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f, 6.0f));

		if (ImGui::Button(ICON_PLUS " Add Point"))
		{
			GActiveCurveEditorId = EditorId;
			State.SelectedIndex = AddCurvePoint(Curve, State.SelectedIndex);
			FitCurvePlotView(Curve, State);
			Changed = true;
		}
		ImGui::SameLine();
		if (ImGui::Button(RemoveLabel))
		{
			GActiveCurveEditorId = EditorId;
			RemoveCurvePoint(Curve, State.SelectedIndex);
			FitCurvePlotView(Curve, State);
			Changed = true;
		}
		ImGui::SameLine();
		if (ImGui::Button(FlatPresetLabel))
		{
			GActiveCurveEditorId = EditorId;
			SetFlatCurvePreset(Curve, State.SelectedIndex);
			FitCurvePlotView(Curve, State);
			Changed = true;
		}
		ImGui::SameLine();
		ImGui::SetNextItemWidth(160.0f);
		int ModeIndex = (int)Curve.Mode;
		if (ImGui::Combo("##InterpolationMode", &ModeIndex, "Linear\0Bezier\0Constant\0"))
		{
			GActiveCurveEditorId = EditorId;
			Curve.Mode = (EInterpolationCurveMode)ModeIndex;
			Changed = true;
		}
		ImGui::SameLine();
		ImGui::TextDisabled("%s", GetCurveInterpolationModeLabel(Curve.Mode));
		ImGui::SameLine();
		if (ImGui::Button(ICON_MAXIMIZE " Fit"))
		{
			GActiveCurveEditorId = EditorId;
			FitCurvePlotView(Curve, State);
		}

		ImGui::PopStyleVar();
		return Changed;
	}

	template <typename CurveType>
	static bool HandleCurveDeleteShortcut(CurveType& Curve, CurveEditorState& State, ImGuiID EditorId)
	{
		if (GActiveCurveEditorId != EditorId
			|| !ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows)
			|| State.SelectedIndex < 0
			|| State.SelectedIndex >= (int)Curve.Points.size()
			|| ImGui::IsAnyItemActive()
			|| !ImGui::IsKeyPressed(ImGuiKey_Delete, false))
		{
			return false;
		}

		RemoveCurvePoint(Curve, State.SelectedIndex);
		FitCurvePlotView(Curve, State);
		return true;
	}

	static void DrawColorGradientStopHandle(ImDrawList* DrawList, const ImRect& BarRect, const ImVec4& Color, float Key, bool bSelected)
	{
		const float HandleX = ImLerp(BarRect.Min.x, BarRect.Max.x, Key);
		const ImVec2 Tip(HandleX, BarRect.Max.y + 4.0f);
		const ImVec2 Left(HandleX - 7.0f, BarRect.Max.y + 18.0f);
		const ImVec2 Right(HandleX + 7.0f, BarRect.Max.y + 18.0f);
		const ImVec2 SquareMin(HandleX - 6.0f, BarRect.Max.y + 18.0f);
		const ImVec2 SquareMax(HandleX + 6.0f, BarRect.Max.y + 30.0f);

		const ImU32 FillColor = ImGui::ColorConvertFloat4ToU32(Color);
		const ImU32 BorderColor = ImGui::GetColorU32(bSelected ? DebugUI::Srgb(0xFFFFFF) : DebugUI::Srgb(0x141414));
		const float Thickness = bSelected ? 2.0f : 1.0f;

		DrawList->AddTriangleFilled(Tip, Left, Right, FillColor);
		DrawList->AddRectFilled(SquareMin, SquareMax, FillColor, 2.0f);
		DrawList->AddTriangle(Tip, Left, Right, BorderColor, Thickness);
		DrawList->AddRect(SquareMin, SquareMax, BorderColor, 2.0f, 0, Thickness);
	}

	template <typename CurveType>
	static int FindHoveredColorGradientStop(const CurveType& Curve, const ImRect& BarRect, const ImVec2& MousePosition)
	{
		for (int PointIndex = 0; PointIndex < (int)Curve.Points.size(); PointIndex++)
		{
			const float HandleX = ImLerp(BarRect.Min.x, BarRect.Max.x, Curve.Points[PointIndex].Key);
			const ImRect HitRect(
				ImVec2(HandleX - 9.0f, BarRect.Max.y + 2.0f),
				ImVec2(HandleX + 9.0f, BarRect.Max.y + 32.0f));
			if (HitRect.Contains(MousePosition))
				return PointIndex;
		}

		return -1;
	}

	template <typename CurveType>
	static bool DrawNumericInterpolationCurveEditor(CurveType& Curve, const Reflection::Field& Field, CurveEditorState& State, ImGuiID EditorId)
	{
		using CurveValueType = std::decay_t<decltype(std::declval<CurveType>().Points[0].Value)>;
		constexpr float PointKeyPadding = 0.001f;
		const int ComponentCount = GetCurveComponentCount<CurveValueType>();

		if (State.SelectedIndex < 0 && !Curve.Points.empty())
			State.SelectedIndex = 0;

		bool Changed = false;
		ImGui::SeparatorText(Field.Name);
		Changed |= DrawCurveEditorToolbar(ICON_TRASH " Remove Point", ICON_MINUS " Flat 1", Curve, State, EditorId);
		Changed |= HandleCurveDeleteShortcut(Curve, State, EditorId);

		if (State.SelectedIndex >= (int)Curve.Points.size())
			State.SelectedIndex = (int)Curve.Points.size() - 1;

		float RangeMin = -1.0f;
		float RangeMax = 1.0f;
		ComputeCurveValueRange(Curve, RangeMin, RangeMax);
		UpdateCurvePlotViewRange(State.PlotView, RangeMin, RangeMax, false);

		if (ImPlot::BeginPlot("##CurvePlot", ImVec2(-1.0f, 220.0f), ImPlotFlags_NoMenus))
		{
			ImPlot::SetupAxes("Time", "Value");
			ImPlot::SetupAxesLimits(0.0, 1.0, State.PlotView.MinValue, State.PlotView.MaxValue, ImPlotCond_Always);
			ImPlot::SetupLegend(ImPlotLocation_NorthWest, ImPlotLegendFlags_NoMenus);

			std::vector<double> Xs(Curve.Points.size());
			std::vector<double> Ys(Curve.Points.size());
			bool bAnyPointHeld = false;

			if (State.SelectedIndex >= 0 && State.SelectedIndex < (int)Curve.Points.size())
			{
				const double HighlightXs[2] = { Curve.Points[State.SelectedIndex].Key, Curve.Points[State.SelectedIndex].Key };
				const double HighlightYs[2] = { State.PlotView.MinValue, State.PlotView.MaxValue };
				ImPlot::PlotLine("##SelectedKeyLine", HighlightXs, HighlightYs, 2, MakeCurveLineSpec(DebugUI::Srgb(0xFFFFFF, 0.18f), 1.0f, ImPlotLineFlags_NoClip));
			}

			for (int Component = 0; Component < ComponentCount; Component++)
			{
				for (int PointIndex = 0; PointIndex < (int)Curve.Points.size(); PointIndex++)
				{
					Xs[PointIndex] = Curve.Points[PointIndex].Key;
					Ys[PointIndex] = GetCurveValueComponent(Curve.Points[PointIndex].Value, Component);
				}

				if (Curve.Points.size() >= 2)
				{
					if (Curve.Mode == EInterpolationCurveMode::Linear)
					{
						ImPlot::PlotLine(GetCurveNumericChannelLabel<CurveValueType>(Component), Xs.data(), Ys.data(), (int)Curve.Points.size(), MakeCurveLineSpec(GetCurveChannelColor(Component, false), 2.0f));
					}
					else if (Curve.Mode == EInterpolationCurveMode::Constant)
					{
						std::vector<double> StepXs;
						std::vector<double> StepYs;
						StepXs.reserve(Curve.Points.size() * 2);
						StepYs.reserve(Curve.Points.size() * 2);

						StepXs.push_back(Xs[0]);
						StepYs.push_back(Ys[0]);
						for (int PointIndex = 1; PointIndex < (int)Curve.Points.size(); PointIndex++)
						{
							StepXs.push_back(Xs[PointIndex]);
							StepYs.push_back(Ys[PointIndex - 1]);
							StepXs.push_back(Xs[PointIndex]);
							StepYs.push_back(Ys[PointIndex]);
						}

						ImPlot::PlotLine(GetCurveNumericChannelLabel<CurveValueType>(Component), StepXs.data(), StepYs.data(), (int)StepXs.size(), MakeCurveLineSpec(GetCurveChannelColor(Component, false), 2.0f));
					}
					else
					{
						const int SampleCount = 96;
						std::vector<double> SampleXs(SampleCount);
						std::vector<double> SampleYs(SampleCount);
						for (int SampleIndex = 0; SampleIndex < SampleCount; SampleIndex++)
						{
							const float T = SampleCount > 1 ? (float)SampleIndex / (float)(SampleCount - 1) : 0.0f;
							SampleXs[SampleIndex] = T;
							SampleYs[SampleIndex] = GetCurveValueComponent(Curve.Interpolate(T), Component);
						}

						ImPlot::PlotLine(GetCurveNumericChannelLabel<CurveValueType>(Component), SampleXs.data(), SampleYs.data(), SampleCount, MakeCurveLineSpec(GetCurveChannelColor(Component, false), 2.0f));
					}
				}

				for (int PointIndex = 0; PointIndex < (int)Curve.Points.size(); PointIndex++)
				{
					double Key = Curve.Points[PointIndex].Key;
					double Value = GetCurveValueComponent(Curve.Points[PointIndex].Value, Component);
					bool bClicked = false;
					bool bHeld = false;
					const int DragPointId = (int)(EditorId + (ImGuiID)(PointIndex * 8 + Component + 1));
					ImPlot::DragPoint(
						DragPointId,
						&Key,
						&Value,
						GetCurveChannelColor(Component, false),
						PointIndex == State.SelectedIndex ? 7.0f : 5.0f,
						ImPlotDragToolFlags_NoFit,
						&bClicked,
						nullptr,
						&bHeld);

					if (bClicked || bHeld)
					{
						GActiveCurveEditorId = EditorId;
						const float MinKey = PointIndex > 0 ? Curve.Points[PointIndex - 1].Key + PointKeyPadding : 0.0f;
						const float MaxKey = PointIndex + 1 < (int)Curve.Points.size() ? Curve.Points[PointIndex + 1].Key - PointKeyPadding : 1.0f;
						Curve.Points[PointIndex].Key = (float)std::clamp(Key, (double)MinKey, (double)MaxKey);
						GetCurveValueComponent(Curve.Points[PointIndex].Value, Component) = (float)Value;
						State.SelectedIndex = PointIndex;
						Changed = true;
					}

					bAnyPointHeld |= bHeld;
				}
			}

			if (ImPlot::IsPlotHovered())
			{
				if (ImGui::IsMouseClicked(ImGuiMouseButton_Left))
					GActiveCurveEditorId = EditorId;

				if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
				{
					GActiveCurveEditorId = EditorId;
					const ImPlotPoint MousePlotPosition = ImPlot::GetPlotMousePos();
					const float NewKey = std::clamp((float)MousePlotPosition.x, 0.0f, 1.0f);
					auto NewValue = Curve.Interpolate(NewKey);

					if constexpr (std::is_same_v<CurveValueType, float>)
					{
						NewValue = (float)MousePlotPosition.y;
					}
					else
					{
						int ClosestComponent = 0;
						float BestDistance = fabsf(GetCurveValueComponent(NewValue, 0) - (float)MousePlotPosition.y);
						for (int Component = 1; Component < ComponentCount; Component++)
						{
							const float Distance = fabsf(GetCurveValueComponent(NewValue, Component) - (float)MousePlotPosition.y);
							if (Distance < BestDistance)
							{
								BestDistance = Distance;
								ClosestComponent = Component;
							}
						}

						GetCurveValueComponent(NewValue, ClosestComponent) = (float)MousePlotPosition.y;
					}

					Curve.Points.emplace_back(NewKey, NewValue);
					Curve.Sort();
					State.SelectedIndex = FindClosestCurvePointIndex(Curve, NewKey);
					FitCurvePlotView(Curve, State);
					Changed = true;
				}
			}

			if (!bAnyPointHeld && State.PlotView.bWasDraggingPoint)
				FitCurvePlotView(Curve, State);

			State.PlotView.bWasDraggingPoint = bAnyPointHeld;
			ImPlot::EndPlot();
		}

		if (State.SelectedIndex >= 0 && State.SelectedIndex < (int)Curve.Points.size())
		{
			auto& Point = Curve.Points[State.SelectedIndex];
			ImGui::Spacing();
			ImGui::TextDisabled("Selected point %d", State.SelectedIndex);

			const float MinKey = State.SelectedIndex > 0 ? Curve.Points[State.SelectedIndex - 1].Key + PointKeyPadding : 0.0f;
			const float MaxKey = State.SelectedIndex + 1 < (int)Curve.Points.size() ? Curve.Points[State.SelectedIndex + 1].Key - PointKeyPadding : 1.0f;
			bool bPointChanged = false;
			bPointChanged |= ImGui::SliderFloat("Time", &Point.Key, MinKey, MaxKey, "%.3f");
			bPointChanged |= DrawCurveValueEditor(Point.Value, false);
			if (bPointChanged)
			{
				GActiveCurveEditorId = EditorId;
				FitCurvePlotView(Curve, State);
				Changed = true;
			}
		}

		return Changed;
	}

	template <typename CurveType>
	static bool DrawGradientInterpolationCurveEditor(CurveType& Curve, const Reflection::Field& Field, CurveEditorState& State, ImGuiID EditorId)
	{
		using CurveValueType = std::decay_t<decltype(std::declval<CurveType>().Points[0].Value)>;

		if (State.SelectedIndex < 0 && !Curve.Points.empty())
			State.SelectedIndex = 0;

		bool Changed = false;
		ImGui::SeparatorText(Field.Name);
		Changed |= DrawCurveEditorToolbar(ICON_TRASH " Remove Stop", ICON_MINUS " Flat 1", Curve, State, EditorId);
		Changed |= HandleCurveDeleteShortcut(Curve, State, EditorId);

		const float Width = ImGui::GetContentRegionAvail().x;
		ImGui::InvisibleButton("GradientCanvas", ImVec2(Width, 58.0f));
		const ImVec2 CanvasMin = ImGui::GetItemRectMin();
		const ImVec2 CanvasMax = ImGui::GetItemRectMax();
		const ImRect BarRect(CanvasMin, ImVec2(CanvasMax.x, CanvasMin.y + 30.0f));
		ImDrawList* DrawList = ImGui::GetWindowDrawList();

		const int SegmentCount = 96;
		for (int Segment = 0; Segment < SegmentCount; Segment++)
		{
			const float T0 = (float)Segment / (float)SegmentCount;
			const float T1 = (float)(Segment + 1) / (float)SegmentCount;
			const ImVec4 C0 = ToImVec4(Curve.Interpolate(T0));
			const ImVec4 C1 = ToImVec4(Curve.Interpolate(T1));
			const float X0 = ImLerp(BarRect.Min.x, BarRect.Max.x, T0);
			const float X1 = ImLerp(BarRect.Min.x, BarRect.Max.x, T1);
			DrawList->AddRectFilledMultiColor(
				ImVec2(X0, BarRect.Min.y),
				ImVec2(X1, BarRect.Max.y),
				ImGui::ColorConvertFloat4ToU32(C0),
				ImGui::ColorConvertFloat4ToU32(C1),
				ImGui::ColorConvertFloat4ToU32(C1),
				ImGui::ColorConvertFloat4ToU32(C0));
		}

		DrawList->AddRect(BarRect.Min, BarRect.Max, ImGui::GetColorU32(DebugUI::Srgb(0x404040)), 6.0f, 0, 1.5f);

		const bool bCanvasHovered = ImGui::IsItemHovered();
		if (bCanvasHovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
		{
			GActiveCurveEditorId = EditorId;
			const float T = std::clamp((ImGui::GetIO().MousePos.x - BarRect.Min.x) / std::max(BarRect.GetWidth(), 1.0f), 0.0f, 1.0f);
			Curve.Points.emplace_back(T, Curve.Interpolate(T));
			Curve.Sort();
			State.SelectedIndex = FindClosestCurvePointIndex(Curve, T);
			Changed = true;
		}

		const ImVec2 MousePosition = ImGui::GetIO().MousePos;
		const int HoveredPoint = FindHoveredColorGradientStop(Curve, BarRect, MousePosition);
		if (HoveredPoint >= 0 && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
		{
			GActiveCurveEditorId = EditorId;
			State.SelectedIndex = HoveredPoint;
			State.ActiveGradientStop = HoveredPoint;
		}
		else if (bCanvasHovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
		{
			GActiveCurveEditorId = EditorId;
			State.ActiveGradientStop = -1;
		}

		if (State.ActiveGradientStop >= 0 && ImGui::IsMouseDown(ImGuiMouseButton_Left))
		{
			const float T = std::clamp((MousePosition.x - BarRect.Min.x) / std::max(BarRect.GetWidth(), 1.0f), 0.0f, 1.0f);
			Curve.Points[State.ActiveGradientStop].Key = T;
			Curve.Sort();
			State.SelectedIndex = FindClosestCurvePointIndex(Curve, T);
			State.ActiveGradientStop = State.SelectedIndex;
			Changed = true;
		}
		else if (!ImGui::IsMouseDown(ImGuiMouseButton_Left))
		{
			State.ActiveGradientStop = -1;
		}

		for (int PointIndex = 0; PointIndex < (int)Curve.Points.size(); PointIndex++)
		{
			DrawColorGradientStopHandle(DrawList, BarRect, ToImVec4(Curve.Points[PointIndex].Value), Curve.Points[PointIndex].Key, PointIndex == State.SelectedIndex);
		}

		if (State.SelectedIndex >= (int)Curve.Points.size())
			State.SelectedIndex = (int)Curve.Points.size() - 1;

		if (State.SelectedIndex >= 0 && State.SelectedIndex < (int)Curve.Points.size())
		{
			ImGui::Spacing();
			ImGui::TextDisabled("Selected stop %d", State.SelectedIndex);

			float SelectedKey = Curve.Points[State.SelectedIndex].Key;
			if (ImGui::SliderFloat("Stop Time", &SelectedKey, 0.0f, 1.0f, "%.3f"))
			{
				GActiveCurveEditorId = EditorId;
				Curve.Points[State.SelectedIndex].Key = SelectedKey;
				Curve.Sort();
				State.SelectedIndex = FindClosestCurvePointIndex(Curve, SelectedKey);
				Changed = true;
			}

			if constexpr (std::is_same_v<CurveValueType, Vector3>)
			{
				if (ImGui::ColorEdit3("Colour", &Curve.Points[State.SelectedIndex].Value.X, ImGuiColorEditFlags_Float))
				{
					GActiveCurveEditorId = EditorId;
					Changed = true;
				}
			}
			else
			{
				if (ImGui::ColorEdit4("Colour", &Curve.Points[State.SelectedIndex].Value.X, ImGuiColorEditFlags_Float | ImGuiColorEditFlags_AlphaBar))
				{
					GActiveCurveEditorId = EditorId;
					Changed = true;
				}
			}
		}

		return Changed;
	}

	template <typename CurveType>
	static bool ImGui_EditInterpolationCurve(char* Object, const Reflection::Field& Field, int Depth)
	{
		using CurveValueType = std::decay_t<decltype(std::declval<CurveType>().Points[0].Value)>;
		(void)Depth;

		CurveType& Curve = *reinterpret_cast<CurveType*>(Object);
		const FieldUIMetadata Meta = ParseFieldMetadata(Field.Meta);

		ImGui::PushID((void*)Object);
		ImGui::PushID(Field.Name);
		const ImGuiID EditorId = ImGui::GetID("InterpolationCurveEditor");
		CurveEditorState& State = GCurveEditorStates[EditorId];
		if (!State.PlotView.bInitialised)
			FitCurvePlotView(Curve, State);
		ImGui::PushID((int)EditorId);

		bool Changed = false;
		if constexpr (std::is_same_v<CurveValueType, Vector3> || std::is_same_v<CurveValueType, Vector4>)
		{
			if (Meta.IsGradient)
				Changed = DrawGradientInterpolationCurveEditor(Curve, Field, State, EditorId);
			else
				Changed = DrawNumericInterpolationCurveEditor(Curve, Field, State, EditorId);
		}
		else
		{
			Changed = DrawNumericInterpolationCurveEditor(Curve, Field, State, EditorId);
		}

		ImGui::PopID();
		ImGui::PopID();
		ImGui::PopID();
		return Changed;
	}

	bool ImGui_EditVector2(char* Object, const Reflection::Field& Field, int Depth)
	{
		return DrawInlineFloatComponents(Field.Name, (float*)Object, 2, GVectorChannelLabels, true, true);
	}

	bool ImGui_EditVector3(char* Object, const Reflection::Field& Field, int Depth)
	{
		auto Meta = ParseFieldMetadata(Field.Meta);

		if (Meta.IsColor)
		{
			ImGuiColorEditFlags Flags = ImGuiColorEditFlags_Float;
			if (Meta.IsHDR)
				Flags |= ImGuiColorEditFlags_HDR;

			PropertyLabel(GetDisplayName(Field.Name));
			return ImGui::ColorEdit3("##value", (float*)Object, Flags);
		}

		return DrawInlineFloatComponents(Field.Name, (float*)Object, 3, GVectorChannelLabels, true, true);
	}

	bool ImGui_EditVector4(char* Object, const Reflection::Field& Field, int Depth)
	{
		auto Meta = ParseFieldMetadata(Field.Meta);

		if (Meta.IsColor)
		{
			ImGuiColorEditFlags Flags = ImGuiColorEditFlags_Float;
			if (Meta.IsHDR)
				Flags |= ImGuiColorEditFlags_HDR;

			PropertyLabel(GetDisplayName(Field.Name));
			return ImGui::ColorEdit4("##value", (float*)Object, Flags);
		}

		return DrawInlineFloatComponents(Field.Name, (float*)Object, 4, GVectorChannelLabels, true, true);
	}

	bool ImGui_EditQuaternion(char* Object, const Reflection::Field& Field, int Depth)
	{
		Quaternion* Quat = (Quaternion*)Object;
		Vector3 Euler = Quat->Euler();
		bool Changed = DrawInlineFloatComponents(Field.Name, (float*)&Euler, 3, GVectorChannelLabels, true, true);
		if (Changed)
		{
			*Quat = Quaternion(Euler);
		}
		return Changed;
	}

	// The named layers in a mask; one with most set as "All except ..." (unnamed bits left out)
	static std::string JoinCollisionLayerNames(u32 Layers)
	{
		if (Layers == 0)
			return "None";
		if (Layers == ECollisionLayer::All)
			return "All";

		const std::vector<std::string>& Names = GetCollisionLayerNames();
		const bool bExcept = __popcnt(Layers) > 16;
		std::string Text;
		for (u32 Bit = 0; Bit < 32; Bit++)
		{
			const bool bSet = (Layers & (1u << Bit)) != 0;
			if (bSet != bExcept && Bit < Names.size() && !Names[Bit].empty())
				Text += (Text.empty() ? "" : ", ") + Names[Bit];
		}
		return bExcept ? (Text.empty() ? std::string("All") : "All except " + Text) : (Text.empty() ? std::string("Unnamed layers") : Text);
	}

	// Layer bits as a dropdown of the project's named layers, ticked
	static bool EditCollisionLayerBits(const char* Label, const char* Tooltip, u32& Bits)
	{
		bool bChanged = false;
		ImGui::PushID(Label);
		PropertyLabel(Label, Tooltip);
		ImGui::SetNextItemWidth(-FLT_MIN);
		if (ImGui::BeginCombo("##Bits", JoinCollisionLayerNames(Bits).c_str()))
		{
			const std::vector<std::string>& Names = GetCollisionLayerNames();
			for (u32 Bit = 0; Bit < 32; Bit++)
			{
				const u32 Flag = 1u << Bit;
				if (Names[Bit].empty() || Flag == ECollisionLayer::EditorPicking)
					continue;
				ImGui::PushID((int)Bit);
				bool bSet = (Bits & Flag) != 0;
				if (ImGui::Checkbox(Names[Bit].c_str(), &bSet))
				{
					Bits = bSet ? (Bits | Flag) : (Bits & ~Flag);
					bChanged = true;
				}
				ImGui::PopID();
			}
			ImGui::EndCombo();
		}
		ImGui::PopID();
		return bChanged;
	}

	// A collision profile picked by name from the project's, or the body's own layers
	bool ImGui_EditCollisionFilter(char* Object, const Reflection::Field& Field, int Depth)
	{
		HCollisionFilter& Filter = *reinterpret_cast<HCollisionFilter*>(Object);
		bool bChanged = false;

		ImGui::PushID("CollisionFilter");
		PropertyLabel(GetDisplayName(Field.Name), "A collision profile from the project: what the body is, what it collides with and which queries find it (Sound blocks sound). Auto picks by motion type: WorldStatic, WorldKinematic or PhysicsProp.");
		ImGui::SetNextItemWidth(-FLT_MIN);
		const std::string Preview = Filter.bCustom ? std::string("Custom") : (Filter.Profile.empty() ? std::string("Auto") : Filter.Profile);
		if (ImGui::BeginCombo("##Profile", Preview.c_str(), ImGuiComboFlags_HeightLargest))
		{
			const auto Item = [&](const char* Name, bool bSelected, const HCollisionProfile* Profile)
			{
				const bool bClicked = ImGui::Selectable(Name, bSelected);
				if (Profile != nullptr && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort))
					ImGui::SetTooltip("Is: %s\nCollides with: %s", JoinCollisionLayerNames(Profile->Layers).c_str(), JoinCollisionLayerNames(Profile->CollidesWith).c_str());
				return bClicked;
			};

			if (Item("Auto", !Filter.bCustom && (Filter.Profile.empty() || Filter.Profile == "Auto"), nullptr))
			{
				Filter.bCustom = false;
				Filter.Profile = "Auto";
				bChanged = true;
			}
			const std::vector<HCollisionProfile>& Profiles = GetCollisionProfiles();
			for (size_t i = 0; i < Profiles.size(); i++)
			{
				ImGui::PushID((int)i);
				if (Item(Profiles[i].Name.c_str(), !Filter.bCustom && Filter.Profile == Profiles[i].Name, &Profiles[i]))
				{
					Filter.bCustom = false;
					Filter.Profile = Profiles[i].Name;
					bChanged = true;
				}
				ImGui::PopID();
			}
			ImGui::Separator();
			if (Item("Custom (pick layers)", Filter.bCustom, nullptr) && !Filter.bCustom)
			{
				// Starting from the profile it had
				const HCollisionProfile* Was = FindCollisionProfile(Filter.Profile);
				if (Was == nullptr)
					Was = FindCollisionProfile("WorldStatic");
				if (Was != nullptr)
				{
					Filter.Layers       = Was->Layers;
					Filter.CollidesWith = Was->CollidesWith;
				}
				Filter.bCustom = true;
				bChanged = true;
			}
			ImGui::EndCombo();
		}

		if (Filter.bCustom)
		{
			ImGui::Indent();
			bChanged |= EditCollisionLayerBits("Layers", "What it is, and the queries that find it", Filter.Layers);
			bChanged |= EditCollisionLayerBits("Collides With", "The layers it physically collides with", Filter.CollidesWith);
			ImGui::Unindent();
		}
		else if (!Filter.Profile.empty() && Filter.Profile != "Auto" && FindCollisionProfile(Filter.Profile) == nullptr)
		{
			TextFaint("No profile %s in the project: Auto is used", Filter.Profile.c_str());
		}
		ImGui::PopID();
		return bChanged;
	}

	// Decal layers as a dropdown of the project's 8 named layers (unnamed ones as "Layer N"), ticked
	bool ImGui_EditDecalLayers(char* Object, const Reflection::Field& Field, int Depth)
	{
		HDecalLayers& Layers = *reinterpret_cast<HDecalLayers*>(Object);
		const std::vector<std::string>& Names = GetDecalLayerNames();
		const auto LayerName = [&](u32 Bit) { return Names[Bit].empty() ? "Layer " + std::to_string(Bit) : Names[Bit]; };

		std::string Preview;
		for (u32 Bit = 0; Bit < HDecalLayers::Count; Bit++)
		{
			if ((Layers.Mask & (1u << Bit)) != 0)
				Preview += (Preview.empty() ? "" : ", ") + LayerName(Bit);
		}
		if (Preview.empty())
			Preview = "None";

		bool bChanged = false;
		ImGui::PushID("DecalLayers");
		ImGui::PushID(Field.Name);
		const FieldUIMetadata Metadata = ParseFieldMetadata(Field.Meta);
		PropertyLabel(GetDisplayName(Field.Name), Metadata.Tooltip.empty() ? nullptr : Metadata.Tooltip.c_str());
		ImGui::SetNextItemWidth(-FLT_MIN);
		if (ImGui::BeginCombo("##Layers", Preview.c_str()))
		{
			for (u32 Bit = 0; Bit < HDecalLayers::Count; Bit++)
			{
				ImGui::PushID((int)Bit);
				const u32 Flag = 1u << Bit;
				bool bSet = (Layers.Mask & Flag) != 0;
				if (ImGui::Checkbox(LayerName(Bit).c_str(), &bSet))
				{
					Layers.Mask = bSet ? (Layers.Mask | Flag) : (Layers.Mask & ~Flag);
					bChanged = true;
				}
				ImGui::PopID();
			}
			ImGui::EndCombo();
		}
		ImGui::PopID();
		ImGui::PopID();
		return bChanged;
	}

	CREFLECT_STRUCT_CUSTOM_UI(HCollisionFilter, ImGui_EditCollisionFilter);
	CREFLECT_STRUCT_CUSTOM_UI(HDecalLayers, ImGui_EditDecalLayers);
	CREFLECT_STRUCT_CUSTOM_UI(Vector2, ImGui_EditVector2);
	CREFLECT_STRUCT_CUSTOM_UI(Vector3, ImGui_EditVector3);
	CREFLECT_STRUCT_CUSTOM_UI(Vector4, ImGui_EditVector4);
	CREFLECT_STRUCT_CUSTOM_UI(Quaternion, ImGui_EditQuaternion);
	CREFLECT_STRUCT_CUSTOM_UI(InterpolationCurveFloat1, ImGui_EditInterpolationCurve<InterpolationCurveFloat1>);
	CREFLECT_STRUCT_CUSTOM_UI(InterpolationCurveFloat2, ImGui_EditInterpolationCurve<InterpolationCurveFloat2>);
	CREFLECT_STRUCT_CUSTOM_UI(InterpolationCurveFloat3, ImGui_EditInterpolationCurve<InterpolationCurveFloat3>);
	CREFLECT_STRUCT_CUSTOM_UI(InterpolationCurveFloat4, ImGui_EditInterpolationCurve<InterpolationCurveFloat4>);

	// Custom UI specialisations for reflected types
	///////////////////////////////////////////////////////////////////////////////////////////////


	void FlagButton(const char* name, bool& enabled, const char* tooltip)
	{
		if (ImGui::Button(name, enabled))
			enabled = !enabled;

		if (tooltip != NULL)
			ShowTooltipDelayed(CommonUISettings.TooltipDelay, tooltip);
	}

	bool ToolButton(const char* label, int* v, int v_button, const ImVec2& size, const char* tooltip)
	{
		const bool pressed = ImGui::Button(label, *v == v_button, false, size);
		if (pressed)
			*v = v_button;

		if (tooltip != NULL)
			ShowTooltipDelayed(CommonUISettings.TooltipDelay, tooltip);

		return pressed;
	}

	void ToggleButton(const char* label, bool* v, const char* tooltip)
	{
		ImVec2 p = ImGui::GetCursorScreenPos();
		ImDrawList* draw_list = ImGui::GetWindowDrawList();

		float height = ImGui::GetFrameHeight();
		float width = height * 1.55f;
		float radius = height * 0.50f;

		ImGui::InvisibleButton(label, ImVec2(width, height));
		if (ImGui::IsItemClicked())
			*v = !*v;

		if (tooltip != NULL)
			ShowTooltipDelayed(CommonUISettings.TooltipDelay, tooltip);

		float t = *v ? 1.0f : 0.0f;

		ImGuiContext& g = *GImGui;
		float ANIM_SPEED = 0.08f;
		if (g.LastActiveId == g.CurrentWindow->GetID(label))// && g.LastActiveIdTimer < ANIM_SPEED)
		{
			float t_anim = ImSaturate(g.LastActiveIdTimer / ANIM_SPEED);
			t = *v ? (t_anim) : (1.0f - t_anim);
		}

		ImU32 col_bg;
		if (ImGui::IsItemHovered())
			col_bg = ImGui::GetColorU32(ImLerp(DebugUI::Srgb(0xC7C7C7), DebugUI::Srgb(0xA3D457), t));
		else
			col_bg = ImGui::GetColorU32(ImLerp(DebugUI::Srgb(0xD9D9D9), DebugUI::Srgb(0x8FD442), t));

		draw_list->AddRectFilled(p, ImVec2(p.x + width, p.y + height), col_bg, height * 0.5f);
		draw_list->AddCircleFilled(ImVec2(p.x + radius + t * (width - radius * 2.0f), p.y + radius), radius - 1.5f, IM_COL32(255, 255, 255, 255));
	}

	void ShowTooltipDelayed(float delay, const char* fmt, ...)
	{
		va_list args;
		va_start(args, fmt);

		if (ImGui::IsItemHovered() && GImGui->HoveredIdTimer > delay)
		{
			ImGui::SetTooltipV(fmt, args);
		}

		va_end(args);
	}

	const char* GetFileIcon(const std::string& ext)
	{
		std::string e = str_tolower(ext);

		if (e == "bmp" || e == "jpg" || e == "jpeg" || e == "png" || e == "tga" || e == "tif" || e == "tiff") return ICON_IMAGE;
		if (e == "wav" || e == "mp3" || e == "ogg") return ICON_MUSIC;
		if (e == "json" || e == "glsl" || e == "hlsl" || e == "csl") return ICON_BRACES;
		if (e == "hdr" || e == "exr") return ICON_IMAGE;
		if (e == "scene") return ICON_FILE_TEXT;
		if (e == "lig") return ICON_LIGHTBULB;
		if (e == "mat") return ICON_CIRCLE;
		if (e == "par") return ICON_SPARKLES;
		if (e == "cinput") return ICON_GAMEPAD;
		if (e == "cmf" || e == "obj" || e == "dae" || e == "fbx") return ICON_BOX;
		if (e == "ttf") return ICON_TYPE;

		return ICON_FILE;
	}

	struct InternalModalWindow
	{
		std::string Name;
		std::function<bool()> DrawCallback;
	};

	static std::vector<InternalModalWindow> ModalWindowsList;

	void ShowModalWindow(const char* Name, std::function<bool()> DrawCallback)
	{
		ModalWindowsList.push_back(InternalModalWindow
		{
			.Name = Name,
			.DrawCallback = DrawCallback,
		});
	}

	void TickAllModalWindows()
	{
		for (int i = 0; i < (int)ModalWindowsList.size(); i++)
		{
			InternalModalWindow& Window = ModalWindowsList[i];
			bool Open = true;
			bool WasClosed = false;

			ImVec2 Size(500, 250);

			ImGui::OpenPopup(Window.Name.c_str());
			ImGui::SetNextWindowPosCenter(ImGuiCond_Always);
			ImGui::SetNextWindowSize(ImVec2(Size.x, Size.y));
			if (ImGui::BeginPopupModal(Window.Name.c_str(), &Open, ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize))
			{
				if (Window.DrawCallback())
				{
					ModalWindowsList.erase(ModalWindowsList.begin() + i--);
					WasClosed = true;
				}

				ImGui::EndPopup();
			}

			if (!Open && !WasClosed)
			{
				ModalWindowsList.erase(ModalWindowsList.begin() + i--);
			}
		}
	}

	void ShowMessageBox(const char* Name, const char* Text, MessageBoxCallbacks Callbacks)
	{
		std::string TextStr = Text;

		ShowModalWindow(Name, [TextStr, Callbacks]() -> bool
		{
			ImVec2 Size = ImGui::GetContentRegionAvail();
			if (ImGui::BeginChild("TextField##MessageBox", ImVec2(Size.x, Size.y - 30)))
			{
				ImGui::TextWrapped("%s", TextStr.c_str());
			}
			ImGui::EndChild();

			bool Result = false;

			if (ImGui::BeginChild("Buttons##MessageBox"))
			{
				if (ImGui::Button("Cancel"))
				{
					if (Callbacks.OnCancel)
						Callbacks.OnCancel();
					Result = true;
				}
				ImGui::SameLine();
				if (ImGui::Button("No"))
				{
					if (Callbacks.OnNo)
						Callbacks.OnNo();
					Result = true;
				}
				ImGui::SameLine();
				if (ImGui::Button("Yes"))
				{
					if (Callbacks.OnYes)
						Callbacks.OnYes();
					Result = true;
				}
			}
			ImGui::EndChild();

			return Result;
		});
	}


	///////////////////////////////////////////////////////////////////////////////////////////////
	// Styled widgets

	static ImU32 ThemeU32(const ImVec4& Colour, float AlphaScale = 1.0f)
	{
		return ImGui::GetColorU32(ImVec4(Colour.x, Colour.y, Colour.z, Colour.w * AlphaScale));
	}

	static float GetIconSlotWidth()
	{
		return IM_TRUNC(ImGui::GetFontSize() * 1.35f);
	}

	bool MenuItem(const char* Icon, const char* Label, const char* Shortcut, bool bChecked, bool bEnabled, bool bRadio)
	{
		ImGuiWindow* Window = ImGui::GetCurrentWindow();
		if (Window->SkipItems)
			return false;
		if (Window->DC.LayoutType == ImGuiLayoutType_Horizontal)
			return ImGui::MenuItem(Label, Shortcut, bChecked, bEnabled);

		ImGuiContext& G = *GImGui;
		ImGuiStyle& Style = G.Style;
		const DebugUI::HTheme& Theme = DebugUI::GetTheme();
		const char* LabelEnd = ImGui::FindRenderedTextEnd(Label);
		const ImVec2 LabelSize = ImGui::CalcTextSize(Label, LabelEnd, false);

		ImFont* Mono = DebugUI::GetFont(DebugUI::EFont::Mono);
		float ShortcutWidth = 0.0f;
		if (Shortcut && Shortcut[0])
		{
			ImGui::PushFont(Mono, 0.0f);
			ShortcutWidth = ImGui::CalcTextSize(Shortcut).x;
			ImGui::PopFont();
		}

		const float SlotWidth = GetIconSlotWidth();
		ImGuiMenuColumns* Columns = &Window->DC.MenuColumns;
		const float MinWidth = Columns->DeclColumns(SlotWidth, LabelSize.x, ShortcutWidth, 0.0f);
		const float StretchWidth = ImMax(0.0f, ImGui::GetContentRegionAvail().x - MinWidth);
		const ImVec2 TextPos(Window->DC.CursorPos.x, Window->DC.CursorPos.y + Window->DC.CurrLineTextBaseOffset);

		ImGui::PushID(Label);
		if (!bEnabled)
			ImGui::BeginDisabled();
		const float BackupRounding = Style.SelectableRounding;
		Style.SelectableRounding = Style.MenuItemRounding;
		const ImGuiSelectableFlags Flags = (ImGuiSelectableFlags)ImGuiSelectableFlags_SelectOnRelease
			| (ImGuiSelectableFlags)ImGuiSelectableFlags_SetNavIdOnHover | ImGuiSelectableFlags_SpanAvailWidth;
		const bool bPressed = ImGui::Selectable("", false, Flags, ImVec2(MinWidth, LabelSize.y));
		Style.SelectableRounding = BackupRounding;

		if (G.LastItemData.StatusFlags & ImGuiItemStatusFlags_Visible)
		{
			ImDrawList* Draw = Window->DrawList;
			const float FontSize = G.FontSize;
			const ImVec2 SlotCentre(TextPos.x + Columns->OffsetIcon + SlotWidth * 0.5f, TextPos.y + FontSize * 0.5f);
			if (Icon && Icon[0])
			{
				const ImVec2 IconSize = ImGui::CalcTextSize(Icon);
				ImGui::PushStyleColor(ImGuiCol_Text, bChecked ? Theme.Accent : Theme.TextDim);
				ImGui::RenderText(ImVec2(IM_TRUNC(SlotCentre.x - IconSize.x * 0.5f), TextPos.y), Icon);
				ImGui::PopStyleColor();
			}
			else if (bChecked && bRadio)
			{
				Draw->AddCircleFilled(SlotCentre, FontSize * 0.2f, ThemeU32(Theme.Accent));
			}
			else if (bChecked)
			{
				const float MarkSize = FontSize * 0.8f;
				ImGui::RenderCheckMark(Draw, ImVec2(SlotCentre.x - MarkSize * 0.5f, SlotCentre.y - MarkSize * 0.5f), ThemeU32(Theme.Accent), MarkSize);
			}
			else if (bRadio)
			{
				Draw->AddCircle(SlotCentre, FontSize * 0.22f, ThemeU32(Theme.TextFaint), 0, 1.0f);
			}

			ImGui::RenderText(ImVec2(TextPos.x + Columns->OffsetLabel, TextPos.y), Label, LabelEnd, false);

			if (ShortcutWidth > 0.0f)
			{
				ImGui::PushFont(Mono, 0.0f);
				ImGui::PushStyleColor(ImGuiCol_Text, Theme.TextFaint);
				ImGui::RenderText(ImVec2(TextPos.x + Columns->OffsetShortcut + StretchWidth, TextPos.y), Shortcut, nullptr, false);
				ImGui::PopStyleColor();
				ImGui::PopFont();
			}
		}

		if (!bEnabled)
			ImGui::EndDisabled();
		ImGui::PopID();
		return bPressed;
	}

	bool BeginMenu(const char* Icon, const char* Label, bool bEnabled)
	{
		return ImGui::BeginMenuEx(Label, Icon, bEnabled);
	}

	void MenuSection(const char* Label)
	{
		char Upper[128];
		size_t Length = 0;
		for (; Label[Length] != '\0' && Length < sizeof(Upper) - 1; Length++)
			Upper[Length] = (char)toupper((unsigned char)Label[Length]);
		Upper[Length] = '\0';

		if (ImGui::GetCursorPosY() > ImGui::GetStyle().WindowPadding.y + 1.0f)
			ImGui::Spacing();
		ImGui::PushFont(DebugUI::GetFont(DebugUI::EFont::Bold), ImGui::GetStyle().FontSizeBase * 0.82f);
		ImGui::PushStyleColor(ImGuiCol_Text, DebugUI::GetTheme().TextFaint);
		ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 4.0f);
		ImGui::TextUnformatted(Upper);
		ImGui::PopStyleColor();
		ImGui::PopFont();
	}

	// Width kept free at the end of property rows, for buttons after the value.
	static float GPropertyTrailingWidth = 0.0f;

	void PropertyLabel(const char* Label, const char* Tooltip)
	{
		ImGuiWindow* Window = ImGui::GetCurrentWindow();
		if (Window->SkipItems)
			return;

		const ImGuiStyle& Style = ImGui::GetStyle();
		const float ContentWidth = Window->WorkRect.Max.x - Window->WorkRect.Min.x;
		const float ValueX = Window->WorkRect.Min.x + IM_TRUNC(ImClamp(ContentWidth * 0.36f, 72.0f, 180.0f));
		const ImVec2 Min = Window->DC.CursorPos;
		const float LabelWidth = ImMax(24.0f, ValueX - Min.x - Style.ItemSpacing.x);
		const float Height = ImGui::GetFrameHeight();

		const char* LabelEnd = ImGui::FindRenderedTextEnd(Label);
		const ImVec2 TextSize = ImGui::CalcTextSize(Label, LabelEnd);
		ImGui::AlignTextToFramePadding(); // values drawn as text line up with the label
		ImGui::Dummy(ImVec2(LabelWidth, Height));
		const bool bTruncated = TextSize.x > LabelWidth;
		if ((bTruncated || Tooltip) && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort))
		{
			if (Tooltip)
				ImGui::SetTooltip("%s", Tooltip);
			else
				ImGui::SetTooltip("%.*s", (int)(LabelEnd - Label), Label);
		}

		const ImVec2 TextMin(Min.x, Min.y + Style.FramePadding.y);
		const ImVec2 TextMax(Min.x + LabelWidth, Min.y + Height);
		ImGui::PushStyleColor(ImGuiCol_Text, DebugUI::GetTheme().TextDim);
		ImGui::RenderTextEllipsis(Window->DrawList, TextMin, TextMax, TextMax.x, Label, LabelEnd, &TextSize);
		ImGui::PopStyleColor();

		ImGui::SameLine(0.0f, Style.ItemSpacing.x);
		ImGui::SetNextItemWidth(GPropertyTrailingWidth > 0.0f ? -GPropertyTrailingWidth : -FLT_MIN);
	}

	bool SectionHeader(const char* Label, bool bDefaultOpen)
	{
		const DebugUI::HTheme& Theme = DebugUI::GetTheme();
		ImGui::PushStyleColor(ImGuiCol_Header, Theme.Header);
		ImGui::PushStyleColor(ImGuiCol_HeaderHovered, Theme.Hover);
		ImGui::PushStyleColor(ImGuiCol_HeaderActive, Theme.Hover);
		ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(6.0f, 5.0f));
		ImGui::PushFont(DebugUI::GetFont(DebugUI::EFont::Bold), 0.0f);
		ImGuiTreeNodeFlags Flags = ImGuiTreeNodeFlags_Framed | ImGuiTreeNodeFlags_NoTreePushOnOpen | ImGuiTreeNodeFlags_SpanAvailWidth;
		if (bDefaultOpen)
			Flags |= ImGuiTreeNodeFlags_DefaultOpen;
		const bool bOpen = ImGui::TreeNodeEx(Label, Flags);
		ImGui::PopFont();
		ImGui::PopStyleVar();
		ImGui::PopStyleColor(3);
		return bOpen;
	}

	bool Chip(const char* Label, bool bActive, const ImVec4* DotColour, int Count)
	{
		ImGuiWindow* Window = ImGui::GetCurrentWindow();
		if (Window->SkipItems)
			return false;

		const DebugUI::HTheme& Theme = DebugUI::GetTheme();
		const ImGuiID Id = Window->GetID(Label);
		const char* LabelEnd = ImGui::FindRenderedTextEnd(Label);
		const ImVec2 LabelSize = ImGui::CalcTextSize(Label, LabelEnd);
		char CountText[16] = "";
		if (Count >= 0)
			ImFormatString(CountText, sizeof(CountText), "%d", Count);
		const float CountWidth = Count >= 0 ? ImGui::CalcTextSize(CountText).x : 0.0f;

		const float Padding = 9.0f;
		const float DotSpace = DotColour ? 11.0f : 0.0f;
		const float Height = ImGui::GetFrameHeight() - 2.0f;
		const ImVec2 Size(Padding * 2.0f + DotSpace + LabelSize.x + (Count >= 0 ? CountWidth + 6.0f : 0.0f), Height);
		const ImVec2 Pos = Window->DC.CursorPos;
		const ImRect Rect(Pos, ImVec2(Pos.x + Size.x, Pos.y + Size.y));
		ImGui::ItemSize(Size, 0.0f);
		if (!ImGui::ItemAdd(Rect, Id))
			return false;

		bool bHovered = false, bHeld = false;
		const bool bPressed = ImGui::ButtonBehavior(Rect, Id, &bHovered, &bHeld);
		const ImVec4 Fill = bActive ? Theme.AccentSoft : bHovered ? Theme.Hover : Theme.Field;
		Window->DrawList->AddRectFilled(Rect.Min, Rect.Max, ThemeU32(Fill), Height * 0.5f);
		if (bActive)
			Window->DrawList->AddRect(Rect.Min, Rect.Max, ThemeU32(Theme.Accent, 0.55f), Height * 0.5f);

		float X = Rect.Min.x + Padding;
		const float CentreY = (Rect.Min.y + Rect.Max.y) * 0.5f;
		if (DotColour)
		{
			Window->DrawList->AddCircleFilled(ImVec2(X + 3.5f, CentreY), 3.5f, ThemeU32(*DotColour));
			X += DotSpace;
		}
		const float TextY = IM_TRUNC(CentreY - LabelSize.y * 0.5f);
		Window->DrawList->AddText(ImVec2(X, TextY), ThemeU32(bActive || bHovered ? Theme.Text : Theme.TextDim), Label, LabelEnd);
		X += LabelSize.x + 6.0f;
		if (Count >= 0)
			Window->DrawList->AddText(ImVec2(X, TextY), ThemeU32(bActive ? Theme.TextDim : Theme.TextFaint), CountText);
		ImGui::RenderNavCursor(Rect, Id);
		return bPressed;
	}

	bool SearchField(const char* Id, std::string& Text, const char* Hint, float Width)
	{
		const ImGuiStyle& Style = ImGui::GetStyle();
		const float IconWidth = ImGui::CalcTextSize(ICON_SEARCH).x;
		ImGui::SetNextItemWidth(Width == 0.0f ? -FLT_MIN : Width);
		ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(Style.FramePadding.x + IconWidth + 6.0f, Style.FramePadding.y));
		const bool bChanged = ImGui::InputTextWithHint(Id, Hint, &Text);
		ImGui::PopStyleVar();

		const ImVec2 Min = ImGui::GetItemRectMin();
		ImGui::GetWindowDrawList()->AddText(ImVec2(Min.x + Style.FramePadding.x, Min.y + Style.FramePadding.y),
			ThemeU32(DebugUI::GetTheme().TextFaint), ICON_SEARCH);
		if (ImGui::IsItemActive() && ImGui::IsKeyPressed(ImGuiKey_Escape) && !Text.empty())
		{
			Text.clear();
			return true;
		}
		return bChanged;
	}

	bool IconButton(const char* Id, const char* Icon, const char* Tooltip, bool bActive, float Size)
	{
		const DebugUI::HTheme& Theme = DebugUI::GetTheme();
		const float Side = Size > 0.0f ? Size : ImGui::GetFrameHeight();
		ImGui::PushStyleColor(ImGuiCol_Button, bActive ? Theme.Accent : ImVec4(0, 0, 0, 0));
		ImGui::PushStyleColor(ImGuiCol_ButtonHovered, bActive ? Theme.AccentHover : Theme.Hover);
		ImGui::PushStyleColor(ImGuiCol_ButtonActive, bActive ? Theme.AccentHover : Theme.AccentSoft);
		const bool bPressed = ImGui::Button(Id, ImVec2(Side, Side));
		ImGui::PopStyleColor(3);

		const bool bHovered = ImGui::IsItemHovered();
		const ImVec2 Min = ImGui::GetItemRectMin();
		const ImVec2 Max = ImGui::GetItemRectMax();
		const ImVec2 IconSize = ImGui::CalcTextSize(Icon);
		const ImVec4 Colour = bActive ? ImVec4(1, 1, 1, 1) : bHovered ? Theme.Text : Theme.TextDim;
		ImGui::GetWindowDrawList()->AddText(ImVec2(IM_TRUNC((Min.x + Max.x - IconSize.x) * 0.5f), IM_TRUNC((Min.y + Max.y - IconSize.y) * 0.5f)),
			ThemeU32(Colour), Icon);
		if (Tooltip && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort | ImGuiHoveredFlags_AllowWhenDisabled))
			ImGui::SetTooltip("%s", Tooltip);
		return bPressed;
	}

	bool Segmented(const char* Id, int& Value, const char* const* Icons, const char* const* Tooltips, int Count)
	{
		const DebugUI::HTheme& Theme = DebugUI::GetTheme();
		const float Inset = 2.0f;
		const float Side = ImGui::GetFrameHeight() - Inset * 2.0f;
		const ImVec2 Start = ImGui::GetCursorScreenPos();
		const ImVec2 End(Start.x + Count * Side + Inset * 2.0f, Start.y + Side + Inset * 2.0f);
		ImGui::GetWindowDrawList()->AddRectFilled(Start, End, ThemeU32(Theme.Field), ImGui::GetStyle().FrameRounding + Inset);

		bool bChanged = false;
		ImGui::PushID(Id);
		ImGui::BeginGroup();
		ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, 0.0f));
		ImGui::SetCursorScreenPos(ImVec2(Start.x + Inset, Start.y + Inset));
		for (int Index = 0; Index < Count; Index++)
		{
			if (Index > 0)
				ImGui::SameLine();
			ImGui::PushID(Index);
			if (IconButton("##Segment", Icons[Index], Tooltips ? Tooltips[Index] : nullptr, Value == Index, Side) && Value != Index)
			{
				Value = Index;
				bChanged = true;
			}
			ImGui::PopID();
		}
		ImGui::PopStyleVar();
		ImGui::SetCursorScreenPos(Start);
		ImGui::Dummy(ImVec2(End.x - Start.x, End.y - Start.y));
		ImGui::EndGroup();
		ImGui::PopID();
		return bChanged;
	}

	bool BeginDropdown(const char* Id, const char* Icon, const char* Label, const char* Tooltip)
	{
		ImGuiWindow* Window = ImGui::GetCurrentWindow();
		if (Window->SkipItems)
			return false;

		const DebugUI::HTheme& Theme = DebugUI::GetTheme();
		const ImGuiStyle& Style = ImGui::GetStyle();
		ImGui::PushID(Id);
		const ImGuiID ButtonId = Window->GetID("##Button");
		const ImGuiID PopupId = Window->GetID("##Dropdown");

		const float IconWidth = Icon && Icon[0] ? ImGui::CalcTextSize(Icon).x + 5.0f : 0.0f;
		const float LabelWidth = Label && Label[0] ? ImGui::CalcTextSize(Label).x : 0.0f;
		const float ChevronWidth = ImGui::CalcTextSize(ICON_CHEVRON_DOWN).x;
		const float Height = ImGui::GetFrameHeight();
		const float Width = Style.FramePadding.x * 2.0f + IconWidth + LabelWidth + (LabelWidth > 0.0f ? 4.0f : 0.0f) + ChevronWidth * 0.8f;
		const ImVec2 Pos = Window->DC.CursorPos;
		const ImRect Rect(Pos, ImVec2(Pos.x + Width, Pos.y + Height));
		ImGui::ItemSize(Rect.GetSize(), Style.FramePadding.y);
		const bool bButtonVisible = ImGui::ItemAdd(Rect, ButtonId);
		if (bButtonVisible)
		{
			bool bHovered = false, bHeld = false;
			const bool bPopupOpen = ImGui::IsPopupOpen(PopupId, ImGuiPopupFlags_None);
			if (ImGui::ButtonBehavior(Rect, ButtonId, &bHovered, &bHeld) && !bPopupOpen)
				ImGui::OpenPopupEx(PopupId);

			if (bHovered || bHeld || bPopupOpen)
				Window->DrawList->AddRectFilled(Rect.Min, Rect.Max, ThemeU32(bPopupOpen ? Theme.Field : Theme.Hover), Style.FrameRounding);

			float X = Rect.Min.x + Style.FramePadding.x;
			const float TextY = Rect.Min.y + Style.FramePadding.y;
			if (IconWidth > 0.0f)
			{
				Window->DrawList->AddText(ImVec2(X, TextY), ThemeU32(Theme.TextDim), Icon);
				X += IconWidth;
			}
			if (LabelWidth > 0.0f)
			{
				Window->DrawList->AddText(ImVec2(X, TextY), ThemeU32(Theme.Text), Label);
				X += LabelWidth + 4.0f;
			}
			ImGui::PushFont(nullptr, Style.FontSizeBase * 0.8f);
			Window->DrawList->AddText(ImVec2(X, TextY + Style.FontSizeBase * 0.12f), ThemeU32(Theme.TextFaint), ICON_CHEVRON_DOWN);
			ImGui::PopFont();
			if (Tooltip && !bPopupOpen && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort))
				ImGui::SetTooltip("%s", Tooltip);
		}
		// The popup is a window of its own: leave the button's ID scope first.
		ImGui::PopID();
		if (!bButtonVisible)
			return false;

		ImGui::SetNextWindowPos(ImVec2(Rect.Min.x, Rect.Max.y + 4.0f), ImGuiCond_Appearing);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(6.0f, 6.0f));
		ImGui::PushStyleColor(ImGuiCol_Border, Theme.PopupBorder);
		const bool bOpen = ImGui::BeginPopupEx(PopupId, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoSavedSettings);
		ImGui::PopStyleColor();
		ImGui::PopStyleVar();
		if (bOpen)
			ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8.0f, 7.0f));
		return bOpen;
	}

	void EndDropdown()
	{
		ImGui::PopStyleVar();
		ImGui::EndPopup();
	}

	void TextFaint(const char* Fmt, ...)
	{
		va_list Args;
		va_start(Args, Fmt);
		ImGui::PushStyleColor(ImGuiCol_Text, DebugUI::GetTheme().TextFaint);
		ImGui::TextV(Fmt, Args);
		ImGui::PopStyleColor();
		va_end(Args);
	}

	void SectionTitle(const char* Label)
	{
		ImGui::Spacing();
		ImGui::PushFont(DebugUI::GetFont(DebugUI::EFont::Bold), 0.0f);
		ImGui::PushStyleColor(ImGuiCol_Text, DebugUI::GetTheme().TextDim);
		ImGui::PushStyleColor(ImGuiCol_Separator, DebugUI::GetTheme().Border);
		ImGui::SeparatorText(Label);
		ImGui::PopStyleColor(2);
		ImGui::PopFont();
	}

	void PropertyText(const char* Label, const char* Fmt, ...)
	{
		PropertyLabel(Label);
		va_list Args;
		va_start(Args, Fmt);
		ImGui::TextV(Fmt, Args);
		va_end(Args);
	}

	void AssetHeader(const char* Icon, const ImVec4& Colour, const std::string& Path, const char* UnsavedName)
	{
		const DebugUI::HTheme& Theme = DebugUI::GetTheme();
		const float IconSize = ImGui::GetFontSize() * 1.3f;
		const bool bSaved = !Path.empty();
		const std::string Name = bSaved ? std::filesystem::path(Path).stem().string() : UnsavedName;

		ImGui::BeginGroup();
		ImGui::PushFont(nullptr, IconSize);
		ImGui::TextColored(Colour, "%s", Icon);
		ImGui::PopFont();
		ImGui::SameLine(0.0f, 8.0f);
		ImGui::BeginGroup();
		ImGui::PushFont(DebugUI::GetFont(DebugUI::EFont::Bold), 0.0f);
		ImGui::TextUnformatted(Name.c_str());
		ImGui::PopFont();
		if (bSaved)
			TextFaint("%s", Path.c_str());
		else
			TextFaint("Not saved yet");
		ImGui::EndGroup();
		ImGui::EndGroup();
		if (bSaved && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
			ImGui::SetTooltip("%s", Path.c_str());

		ImGui::Spacing();
		ImGui::PushStyleColor(ImGuiCol_Separator, Theme.Border);
		ImGui::Separator();
		ImGui::PopStyleColor();
	}

	void EmptyState(const char* Title, const char* Hint)
	{
		const DebugUI::HTheme& Theme = DebugUI::GetTheme();
		const ImVec2 Avail = ImGui::GetContentRegionAvail();
		const ImVec2 Start = ImGui::GetCursorScreenPos();
		const float LineHeight = ImGui::GetTextLineHeightWithSpacing();
		const float TotalHeight = Hint ? LineHeight * 2.0f : LineHeight;
		const float Top = Start.y + Math::Max(0.0f, (Math::Min(Avail.y, 320.0f) - TotalHeight) * 0.5f);

		ImDrawList* DrawList = ImGui::GetWindowDrawList();
		const ImVec2 TitleSize = ImGui::CalcTextSize(Title);
		DrawList->AddText(ImVec2(Start.x + (Avail.x - TitleSize.x) * 0.5f, Top), ImGui::GetColorU32(Theme.TextDim), Title);
		if (Hint)
		{
			const ImVec2 HintSize = ImGui::CalcTextSize(Hint);
			DrawList->AddText(ImVec2(Start.x + (Avail.x - HintSize.x) * 0.5f, Top + LineHeight), ImGui::GetColorU32(Theme.TextFaint), Hint);
		}
		ImGui::Dummy(ImVec2(Avail.x, Top - Start.y + TotalHeight));
	}

	static std::unordered_map<ImGuiID, ImVec2> GOverlayPanelSizes;

	bool BeginOverlayPanel(const char* Id, const ImVec2& Anchor, const ImVec2& Pivot)
	{
		const DebugUI::HTheme& Theme = DebugUI::GetTheme();
		const ImGuiID PanelId = ImGui::GetID(Id);
		const auto Found = GOverlayPanelSizes.find(PanelId);
		const ImVec2 LastSize = Found != GOverlayPanelSizes.end() ? Found->second : ImVec2(0, 0);
		ImGui::SetCursorScreenPos(ImVec2(IM_TRUNC(Anchor.x - LastSize.x * Pivot.x), IM_TRUNC(Anchor.y - LastSize.y * Pivot.y)));

		ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(Theme.Panel.x, Theme.Panel.y, Theme.Panel.z, 0.94f));
		ImGui::PushStyleColor(ImGuiCol_Border, Theme.PopupBorder);
		ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 8.0f);
		ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(4.0f, 4.0f));
		const bool bVisible = ImGui::BeginChild(Id, ImVec2(0, 0),
			ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeX | ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding,
			ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoSavedSettings);
		ImGui::PopStyleVar(3);
		ImGui::PopStyleColor(2);
		ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(2.0f, 2.0f));
		GOverlayPanelSizes[PanelId] = ImGui::GetWindowSize();
		return bVisible;
	}

	void EndOverlayPanel()
	{
		ImGui::PopStyleVar();
		ImGui::EndChild();
	}

	void ToolbarDivider()
	{
		ImGui::SameLine(0.0f, 6.0f);
		const ImVec2 Pos = ImGui::GetCursorScreenPos();
		const float Height = ImGui::GetFrameHeight();
		ImGui::GetWindowDrawList()->AddLine(ImVec2(Pos.x, Pos.y + 5.0f), ImVec2(Pos.x, Pos.y + Height - 5.0f), ThemeU32(DebugUI::GetTheme().Border));
		ImGui::Dummy(ImVec2(1.0f, Height));
		ImGui::SameLine(0.0f, 6.0f);
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Editing of reflected objects

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Field clipboard

	static constexpr const char* FieldClipboardKey = "ColumbusField";

	// A copied value pastes into fields with the same signature: the same kind of field, and for
	// structs, enums, asset and thing references the same type.
	static std::string GetFieldTypeSignature(const Reflection::Field& Field)
	{
		switch (Field.Type)
		{
		case Reflection::FieldType::Bool:     return "bool";
		case Reflection::FieldType::Int:      return "int";
		case Reflection::FieldType::Float:    return "float";
		case Reflection::FieldType::String:   return "string";
		case Reflection::FieldType::Enum:     return std::string("enum:") + (Field.Enum && Field.Enum->Guid ? Field.Enum->Guid : Field.Typename);
		case Reflection::FieldType::Struct:   return std::string("struct:") + (Field.Struct ? Field.Struct->Guid : Field.Typename);
		case Reflection::FieldType::AssetRef: return std::string("asset:") + Field.Typeguid;
		case Reflection::FieldType::ThingRef: return std::string("thing:") + Field.Typeguid;
		case Reflection::FieldType::Array:    return Field.Array ? "array<" + GetFieldTypeSignature(Field.Array->ElementField) + ">" : std::string();
		default:                              return std::string();
		}
	}

	static bool IsFieldCopyable(const Reflection::Field& Field)
	{
		switch (Field.Type)
		{
		case Reflection::FieldType::Blob:
			return false;
		case Reflection::FieldType::Struct:
			if (Field.Struct == nullptr)
				return false;
			for (const Reflection::Field& StructField : Field.Struct->Fields)
			{
				if (!IsFieldCopyable(StructField))
					return false;
			}
			return true;
		case Reflection::FieldType::Array:
			return Field.Array != nullptr && IsFieldCopyable(Field.Array->ElementField);
		default:
			return true;
		}
	}

	// "TypeGuid===Value", as reference fields save; thing GUIDs must parse as u64.
	static bool IsTypedRefText(const nlohmann::json& Json, const char* TypeGuid, bool bThingGuid)
	{
		if (!Json.is_string())
			return false;

		const std::string& Text = Json.get_ref<const std::string&>();
		const size_t Delimiter = Text.find("===");
		if (Delimiter == std::string::npos || Text.compare(0, Delimiter, TypeGuid) != 0)
			return false;
		if (!bThingGuid)
			return true;

		const std::string Digits = Text.substr(Delimiter + 3);
		if (Digits.empty() || Digits.size() > 20 || Digits.find_first_not_of("0123456789") != std::string::npos)
			return false;
		return Digits.size() < 20 || Digits <= "18446744073709551615";
	}

	// The loader converts values without checking them, and a mismatch would abort: check first.
	static bool IsJsonValueOfField(const nlohmann::json& Json, const Reflection::Field& Field)
	{
		switch (Field.Type)
		{
		case Reflection::FieldType::Bool:     return Json.is_boolean();
		case Reflection::FieldType::Int:
		case Reflection::FieldType::Enum:     return Json.is_number_integer();
		case Reflection::FieldType::Float:    return Json.is_number();
		case Reflection::FieldType::String:   return Json.is_string();
		case Reflection::FieldType::AssetRef: return IsTypedRefText(Json, Field.Typeguid, false);
		case Reflection::FieldType::ThingRef: return IsTypedRefText(Json, Field.Typeguid, true);
		case Reflection::FieldType::Struct:
			if (!Json.is_object() || Field.Struct == nullptr)
				return false;
			for (const Reflection::Field& StructField : Field.Struct->Fields)
			{
				const auto Value = Json.find(StructField.Name);
				if (Value != Json.end() && !IsJsonValueOfField(*Value, StructField))
					return false;
			}
			return true;
		case Reflection::FieldType::Array:
			if (!Json.is_array() || Field.Array == nullptr)
				return false;
			for (const nlohmann::json& Element : Json)
			{
				if (!IsJsonValueOfField(Element, Field.Array->ElementField))
					return false;
			}
			return true;
		default:
			return false;
		}
	}

	static bool ParseFieldClipboardText(const Reflection::Field& Field, const std::string& Text, nlohmann::json& OutValue)
	{
		if (!IsFieldCopyable(Field))
			return false;

		const nlohmann::json Json = nlohmann::json::parse(Text, nullptr, false);
		if (Json.is_discarded() || !Json.is_object())
			return false;

		const auto Entry = Json.find(FieldClipboardKey);
		if (Entry == Json.end() || !Entry->is_object())
			return false;

		const auto Type = Entry->find("Type");
		const auto Value = Entry->find("Value");
		if (Type == Entry->end() || Value == Entry->end() || !Type->is_string() || Type->get_ref<const std::string&>() != GetFieldTypeSignature(Field))
			return false;
		if (!IsJsonValueOfField(*Value, Field))
			return false;

		OutValue = *Value;
		return true;
	}

	// Pasted references point at the things with their GUIDs in the open world, if any.
	static void RebindPastedThingReferences(char* FieldData, const Reflection::Field& Field)
	{
		if (Field.Type == Reflection::FieldType::ThingRef)
		{
			ThingRef<AThing>* Ref = reinterpret_cast<ThingRef<AThing>*>(FieldData);
			EngineWorld* World = GCurrentProject ? GCurrentProject->World : nullptr;
			AThing* Target = World && Ref->Guid.IsValid() ? World->FindThingByGuid(Ref->Guid) : nullptr;
			const Reflection::Struct* ExpectedType = Reflection::FindStructByGuid(Field.Typeguid);
			Ref->Thing = Target && ExpectedType && Reflection::HasParentType(Target->GetTypeVirtual(), ExpectedType) ? Target : nullptr;
			return;
		}

		if (Field.Type == Reflection::FieldType::Struct && Field.Struct != nullptr)
		{
			for (const Reflection::Field& StructField : Field.Struct->Fields)
				RebindPastedThingReferences(FieldData + StructField.Offset, StructField);
			return;
		}

		if (Field.Type == Reflection::FieldType::Array && Field.Array != nullptr && Field.Array->ElementField.Size > 0)
		{
			std::vector<char>* ArrayData = (std::vector<char>*)FieldData;
			const size_t ElementSize = (size_t)Field.Array->ElementField.Size;
			for (size_t Offset = 0; Offset + ElementSize <= ArrayData->size(); Offset += ElementSize)
				RebindPastedThingReferences(ArrayData->data() + Offset, Field.Array->ElementField);
		}
	}

	std::string Reflection_CopyFieldText(char* Object, const Reflection::Field& Field)
	{
		if (!IsFieldCopyable(Field))
			return std::string();

		nlohmann::json Saved;
		Reflection_SerialiseFieldJson(Object, Field, Saved);

		nlohmann::json Entry;
		Entry["Type"] = GetFieldTypeSignature(Field);
		Entry["Value"] = Saved[Field.Name];

		nlohmann::json Json;
		Json[FieldClipboardKey] = Entry;
		return Json.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
	}

	bool Reflection_CanPasteFieldText(const Reflection::Field& Field, const std::string& Text)
	{
		nlohmann::json Value;
		return ParseFieldClipboardText(Field, Text, Value);
	}

	bool Reflection_PasteFieldText(char* Object, const Reflection::Field& Field, const std::string& Text)
	{
		nlohmann::json Value;
		if (!ParseFieldClipboardText(Field, Text, Value))
			return false;

		char* FieldData = Object + Field.Offset;
		Reflection_DeserialiseFieldInternalJson(FieldData, Field, Value);
		RebindPastedThingReferences(FieldData, Field);
		return true;
	}

	// One right-click menu per click: nested fields are drawn, and checked, before the struct around them.
	static int GFieldMenuOpenedFrame = -1;

	// For the field just drawn as the last item (its group). Leaves the click to a widget that opened
	// its own popup with it, such as a colour picker.
	static bool DrawFieldClipboardMenu(char* Object, const Reflection::Field& Field, int PopupsBeforeField)
	{
		ImGui::PushID(Field.Name);
		const ImGuiID PopupId = ImGui::GetID("##FieldClipboard");

		const bool bWidgetOpenedPopup = ImGui::GetCurrentContext()->OpenPopupStack.Size > PopupsBeforeField;
		if (!bWidgetOpenedPopup && GFieldMenuOpenedFrame != ImGui::GetFrameCount()
			&& ImGui::IsMouseReleased(ImGuiMouseButton_Right) && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenBlockedByPopup))
		{
			ImGui::OpenPopupEx(PopupId);
			GFieldMenuOpenedFrame = ImGui::GetFrameCount();
		}

		bool bPasted = false;
		if (ImGui::BeginPopupEx(PopupId, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoSavedSettings))
		{
			ImGui::TextDisabled("%s", Field.Name);
			ImGui::Separator();

			const bool bCopyable = IsFieldCopyable(Field);
			if (ImGui::MenuItem(ICON_COPY " Copy", nullptr, false, bCopyable))
				ImGui::SetClipboardText(Reflection_CopyFieldText(Object, Field).c_str());

			const char* Clipboard = ImGui::GetClipboardText();
			const bool bEditable = !ParseFieldMetadata(Field.Meta).NoEdit;
			const bool bCanPaste = bCopyable && bEditable && Clipboard != nullptr && Reflection_CanPasteFieldText(Field, Clipboard);
			if (ImGui::MenuItem(ICON_PASTE " Paste", nullptr, false, bCanPaste))
				bPasted = Reflection_PasteFieldText(Object, Field, Clipboard);

			ImGui::EndPopup();
		}

		ImGui::PopID();
		return bPasted;
	}

	///////////////////////////////////////////////////////////////////////////////////////////////
	// Field widgets

	static bool EditObjectFieldWidget(char* Object, const Reflection::Field& Field, int Depth);

	bool Reflection_EditObjectField(char* Object, const Reflection::Field& Field, int Depth)
	{
		const int PopupsBeforeField = ImGui::GetCurrentContext()->OpenPopupStack.Size;

		ImGui::BeginGroup();
		ImGui::PushID(Field.Name);
		bool bChanged = EditObjectFieldWidget(Object, Field, Depth);
		ImGui::PopID();
		ImGui::EndGroup();

		bChanged |= DrawFieldClipboardMenu(Object, Field, PopupsBeforeField);
		return bChanged;
	}

	static bool EditObjectFieldWidget(char* Object, const Reflection::Field& Field, int Depth)
	{
		char* FieldData = Object + Field.Offset;

		auto Metadata = ParseFieldMetadata(Field.Meta);

		switch (Field.Type)
		{
		case Reflection::FieldType::Bool:
			PropertyLabel(GetDisplayName(Field.Name), Metadata.Tooltip.empty() ? nullptr : Metadata.Tooltip.c_str());
			if (Metadata.NoEdit)
			{
				bool bValue = *(bool*)FieldData;
				ImGui::BeginDisabled();
				ImGui::Checkbox("##value", &bValue);
				ImGui::EndDisabled();
				return false;
			}
			return ImGui::Checkbox("##value", (bool*)FieldData);
		case Reflection::FieldType::Int:
		{
			PropertyLabel(GetDisplayName(Field.Name), Metadata.Tooltip.empty() ? nullptr : Metadata.Tooltip.c_str());
			int* Value = (int*)FieldData;
			const std::string Format = Metadata.Units.empty() ? std::string("%d") : "%d " + Metadata.Units;
			if (Metadata.NoEdit)
			{
				ImGui::Text(Format.c_str(), *Value);
				return false;
			}

			const int Min = Metadata.HasMin ? (int)Metadata.Min : 0;
			const int Max = Metadata.HasMax ? (int)Metadata.Max : 0;
			const auto Clamp = [&]()
			{
				const int Before = *Value;
				if (Metadata.HasMin && *Value < Min) *Value = Min;
				if (Metadata.HasMax && *Value > Max) *Value = Max;
				return *Value != Before;
			};
			if (Metadata.CommitOnEnter)
			{
				ImGui::InputInt("##value", Value, 1, 100, ImGuiInputTextFlags_EnterReturnsTrue);
				const bool bClamped = Clamp();
				return ImGui::IsItemDeactivatedAfterEdit() || bClamped;
			}
			// DragInt takes no bound on one side only: the other is the type's
			const bool bChanged = ImGui::DragInt("##value", Value, 1.0f, Metadata.HasMin ? Min : INT_MIN, Metadata.HasMax ? Max : INT_MAX, Format.c_str(), ImGuiSliderFlags_AlwaysClamp);
			return Clamp() || bChanged;
		}
		case Reflection::FieldType::Float:
		{
			PropertyLabel(GetDisplayName(Field.Name), Metadata.Tooltip.empty() ? nullptr : Metadata.Tooltip.c_str());
			float* Value = (float*)FieldData;
			// ImGui rounds what it edits to the decimals it shows
			const std::string Format = std::string(Metadata.Logarithmic ? "%.5f" : "%.3f") + (Metadata.Units.empty() ? "" : " " + Metadata.Units);
			if (Metadata.NoEdit)
			{
				ImGui::Text(Format.c_str(), *Value);
				return false;
			}

			const auto Clamp = [&]()
			{
				const float Before = *Value;
				if (Metadata.HasMin && *Value < Metadata.Min) *Value = Metadata.Min;
				if (Metadata.HasMax && *Value > Metadata.Max) *Value = Metadata.Max;
				return *Value != Before;
			};

			bool bChanged;
			if (Metadata.HasSliderLimits)
				bChanged = ImGui::SliderFloat("##value", Value, Metadata.SliderMin, Metadata.SliderMax, Format.c_str(), Metadata.Logarithmic ? ImGuiSliderFlags_Logarithmic : ImGuiSliderFlags_None);
			else if (Metadata.HasMin || Metadata.HasMax)
				bChanged = ImGui::DragFloat("##value", Value, 0.01f, Metadata.HasMin ? Metadata.Min : -FLT_MAX, Metadata.HasMax ? Metadata.Max : FLT_MAX, Format.c_str(), ImGuiSliderFlags_AlwaysClamp);
			else
				bChanged = ImGui::DragFloat("##value", Value, 0.01f, 0.0f, 0.0f, Format.c_str());
			// Typed values (Ctrl+click) can pass a slider's range: Min and Max hold anyway
			return Clamp() || bChanged;
		}
		case Reflection::FieldType::String:
		{
			std::string* Value = (std::string*)FieldData;
			PropertyLabel(GetDisplayName(Field.Name), Metadata.Tooltip.empty() ? nullptr : Metadata.Tooltip.c_str());
			if (strstr(Field.Meta, "Picker"))
			{
				ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - ImGui::GetFrameHeight() - ImGui::GetStyle().ItemSpacing.x);
				ImGui::InputText("##value", Value, ImGuiInputTextFlags_ReadOnly);
				ImGui::SameLine();
				if (IconButton("##pick", ICON_ELLIPSIS, "Choose a level"))
				{
					char* path = nullptr;
					if (NFD_OpenDialog("clvl", nullptr, &path) == NFD_OKAY)
					{
						Value->assign(path);
						free(path);
						return true;
					}
				}
				return false;
			}
			if (Metadata.NoEdit)
			{
				ImGui::TextUnformatted(Value->c_str());
				return false;
			}
			return ImGui::InputText("##value", Value);
		}

		case Reflection::FieldType::Blob:
		{
			Blob* DataBlob = reinterpret_cast<Blob*>(FieldData);
			double HumanisedSize = 0.0;
			const char* Units = HumanizeBytes(DataBlob->Size(), HumanisedSize);
			PropertyLabel(GetDisplayName(Field.Name), Metadata.Tooltip.empty() ? nullptr : Metadata.Tooltip.c_str());
			ImGui::Text("%.2f %s", HumanisedSize, Units);
			ImGui::SameLine();
			TextFaint("%llu bytes", (unsigned long long)DataBlob->Size());
			return false;
		}

		case Reflection::FieldType::Array:
		{
			std::vector<char>* ArrayData = (std::vector<char>*)FieldData;
			Reflection::ArrayData* Array = Field.Array;
			const bool bAllowArrayResize = !Metadata.NoArrayResize;

			u32 ElementSize = Array->ElementField.Size;
			u32 NumElements = (u32)ArrayData->size() / ElementSize;

			bool Result = false;
			if (ImGui::TreeNodeEx(Field.Name, ImGuiTreeNodeFlags_DefaultOpen | ImGuiTreeNodeFlags_FramePadding))
			{
				ImDrawList* DrawList = ImGui::GetWindowDrawList();
				const float ChildIndentation = 5.0f;
				ImGui::Indent(ChildIndentation);
				const ImVec2 ChildRegionStart = ImGui::GetCursorScreenPos();
				const float GuideX = ChildRegionStart.x - ImGui::GetTreeNodeToLabelSpacing() * 0.5f;

				if (NumElements == 0)
				{
					ImGui::TextDisabled("Empty array");
				}

				i32 ElementToRemove = -1;

				u32 Offset = 0;
				for (u32 i = 0; i < NumElements; i++)
				{
					ImGui::PushID(i);

					char* ElementData = ArrayData->data() + Offset;
					const Reflection::Field& ElementField = Array->ElementField;
					bool bElementChanged = false;

					if (ElementField.Type == Reflection::FieldType::Struct && ElementField.Struct && !ElementField.Struct->CustomUI)
					{
						std::string HeaderLabel = GetArrayElementHeaderLabel(ElementField.Struct, ElementData, i);
						bool bOpen = ImGui::TreeNodeEx(HeaderLabel.c_str(), ImGuiTreeNodeFlags_DefaultOpen | ImGuiTreeNodeFlags_NoTreePushOnOpen | ImGuiTreeNodeFlags_FramePadding);
						if (bAllowArrayResize)
						{
							ImGui::SameLine(ImGui::GetContentRegionMax().x - ImGui::GetFrameHeight());
							if (IconButton("##remove", ICON_TRASH, "Remove element"))
								ElementToRemove = i;
						}

						if (bOpen)
						{
							const float TreeContentIndentation = ImGui::GetTreeNodeToLabelSpacing();
							ImGui::Indent(TreeContentIndentation);
							for (const Reflection::Field& StructField : ElementField.Struct->Fields)
							{
								if (ParseFieldMetadata(StructField.Meta).Hidden)
									continue;
								bElementChanged |= Reflection_EditObjectField(ElementData, StructField, Depth + 1);
							}
							ImGui::Unindent(TreeContentIndentation);
						}
					}
					else
					{
						if (bAllowArrayResize)
							GPropertyTrailingWidth = ImGui::GetFrameHeight() + ImGui::GetStyle().ItemSpacing.x;
						bElementChanged |= Reflection_EditObjectField(ElementData, ElementField, Depth + 1);
						GPropertyTrailingWidth = 0.0f;
						if (bAllowArrayResize)
						{
							ImGui::SameLine();
							if (IconButton("##remove", ICON_TRASH, "Remove element"))
								ElementToRemove = i;
						}
					}
					Result |= bElementChanged;

					ImGui::PopID();

					Offset += ElementSize;
				}
				if (bAllowArrayResize && ImGui::SmallButton(ICON_PLUS " Add Element"))
				{
					Array->NewElement(FieldData);
					Result = true;
				}

				if (ElementToRemove > -1)
				{
					Array->DeleteElement(FieldData, ElementToRemove);
					Result = true;
				}

				const ImVec2 ChildRegionEnd = ImGui::GetItemRectMax();
				if (ChildRegionEnd.y > ChildRegionStart.y)
				{
					ImVec4 GuideColour = ImGui::GetStyleColorVec4(ImGuiCol_Separator);
					GuideColour.w *= 0.65f;
					DrawList->AddLine(
						ImVec2(GuideX, ChildRegionStart.y),
						ImVec2(GuideX, ChildRegionEnd.y),
						ImGui::GetColorU32(GuideColour),
						1.0f);
				}

				ImGui::Unindent(ChildIndentation);
				ImGui::TreePop();
			}
			return Result;
		}
		break;

		case Reflection::FieldType::Enum:
		{
			int EnumValue = *(int*)FieldData;

			const Reflection::Enum* Enum = Field.Enum;
			const Reflection::EnumField* EnumField = Enum->FindFieldByValue(EnumValue);
			int Idx = EnumField->Index;

			PropertyLabel(GetDisplayName(Field.Name), Metadata.Tooltip.empty() ? nullptr : Metadata.Tooltip.c_str());
			bool Result = ImGui::Combo("##value", &Idx, [](void* data, int idx) -> const char*
				{
					return GetEnumValueDisplayName(((Reflection::Enum*)data)->Fields[idx].Name);
				}, (void*)Enum, (int)Enum->Fields.size());

			*((int*)(FieldData)) = Enum->Fields[Idx].Value;

			return Result;
		}
		break;


		case Reflection::FieldType::Struct:
		{
			const Reflection::Struct* Struct = Field.Struct;
			float Indentation = Depth * 5.0f;
			bool Result = false;

			if (Struct->CustomUI)
			{
				Result = Struct->CustomUI(FieldData, Field, Depth + 1);
			}
			else
			{
				if (SectionHeader(GetDisplayName(Field.Name), Depth == 0))
				{
					for (const auto& SField : Struct->Fields)
					{
						ImGui::Indent(Indentation);
						ImGui::PushID(SField.Name);
						Result |= Reflection_EditObjectField(FieldData, SField, Depth + 1);
						ImGui::PopID();
						ImGui::Unindent(Indentation);
					}
				}
			}

			return Result;
		}
		break;

		case Reflection::FieldType::AssetRef:
		{
			struct AssetRefBase
			{
				std::string Path;
				AssetRecord* Record = nullptr;
			};

			AssetRefBase* AssetRef = reinterpret_cast<AssetRefBase*>(FieldData);
			char ButtonBuf[512]{};
			snprintf(ButtonBuf, 512, "##select_%s", Field.Name);
			char ClearButtonBuf[512]{};
			snprintf(ClearButtonBuf, 512, "##clear_%s", Field.Name);
			char OpenButtonBuf[512]{};
			snprintf(OpenButtonBuf, 512, "##open_%s", Field.Name);
			char RevealButtonBuf[512]{};
			snprintf(RevealButtonBuf, 512, "##reveal_%s", Field.Name);
			const Reflection::Struct* AssetType = Reflection::FindStructByGuid(Field.Typeguid);
			const bool bCanOpen = !AssetRef->Path.empty() && OnOpenAssetRequested;
			const bool bCanReveal = !AssetRef->Path.empty() && OnRevealAssetRequested;
			bool bChanged = false;

			const ImGuiStyle& Style = ImGui::GetStyle();
			const float SquareButtonSize = ImGui::GetFrameHeight();
			const float ButtonsWidth = SquareButtonSize * 4.0f + Style.ItemInnerSpacing.x * 3.0f;
			PropertyLabel(GetDisplayName(Field.Name), Metadata.Tooltip.empty() ? nullptr : Metadata.Tooltip.c_str());

			// The thumbnail, larger on hover, for types that have them
			const bool bThumbnail = AssetThumbnails != nullptr && HasAssetThumbnailType(AssetType);
			if (bThumbnail)
			{
				const ImTextureID Thumbnail = AssetRef->Path.empty() ? ImTextureID{} : AssetThumbnails->Get(AssetRef->Path);
				const ImVec2 Min = ImGui::GetCursorScreenPos();
				const ImVec2 Max(Min.x + SquareButtonSize, Min.y + SquareButtonSize);
				ImGui::Dummy(ImVec2(SquareButtonSize, SquareButtonSize));
				if (Thumbnail != ImTextureID{})
					ImGui::GetWindowDrawList()->AddImageRounded(Thumbnail, Min, Max, ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, Style.FrameRounding);
				else
					ImGui::GetWindowDrawList()->AddRectFilled(Min, Max, ImGui::GetColorU32(ImGuiCol_FrameBg), Style.FrameRounding);
				if (Thumbnail != ImTextureID{} && ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip) && ImGui::BeginTooltip())
				{
					ImGui::Image(Thumbnail, ImVec2(256.0f, 256.0f));
					ImGui::TextUnformatted(AssetRef->Path.c_str());
					ImGui::EndTooltip();
				}
				ImGui::SameLine(0.0f, Style.ItemInnerSpacing.x);
			}

			std::string DisplayPath = AssetRef->Path;
			ImGui::SetNextItemWidth(std::max(40.0f, ImGui::GetContentRegionAvail().x - ButtonsWidth - Style.ItemInnerSpacing.x));
			ImGui::InputTextWithHint("##path", "None", &DisplayPath, ImGuiInputTextFlags_ReadOnly);
			if (!AssetRef->Path.empty() && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
				ImGui::SetTooltip("%s", AssetRef->Path.c_str());

			// An asset of this type dragged from the Assets panel
			if (const HAssetDragPayload* Dragged = GetDraggedAsset(); Dragged != nullptr && Dragged->Type == AssetType && ImGui::BeginDragDropTarget())
			{
				if (const HAssetDragPayload* Dropped = AcceptAssetDrop())
				{
					AssetRef->Path = Dropped->Path;
					bChanged = true;
				}
				ImGui::EndDragDropTarget();
			}
			ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(Style.ItemInnerSpacing.x, Style.ItemSpacing.y));
			ImGui::SameLine();

			if (IconButton(ButtonBuf, ICON_ELLIPSIS, "Select asset", false, SquareButtonSize))
			{
				char* path = nullptr;

				const char* AssetExts = "";
				if (AssetSystem::Get().AssetExtensions.contains(AssetType))
				{
					AssetExts = AssetSystem::Get().AssetExtensions[AssetType];
				}

				if (NFD_OpenDialog(AssetExts, nullptr, &path) == NFD_OKAY)
				{
					if (!AssetSystem::Get().IsPathInBakedFolder(path))
					{
						const auto& AssetBasePath = AssetSystem::Get().DataPath;

						char ErrorBuf[4096]{ 0 };
						snprintf(ErrorBuf, 4096, "Cannot choose asset (%s) - any referenced asset has to be under project's Data folder (%s)", path, AssetBasePath.c_str());

						Editor::ShowMessageBox("Asset Reference Error", ErrorBuf, {});
						Log::Error(ErrorBuf);
					}
					else
					{
						AssetRef->Path = AssetSystem::Get().MakePathRelativeToBakedFolder(path);
						bChanged = true;
					}
				}
			}
			ImGui::SameLine();
			if (IconButton(ClearButtonBuf, ICON_X, "Clear reference", false, SquareButtonSize))
			{
				struct AssetRefMutableBase
				{
					std::string Path;
					AssetRecord* Record = nullptr;
					void Unload()
					{
						AssetSystem::Get().UnloadAssetRaw(Record ? Record->Asset : nullptr);
						Record = nullptr;
					}
				};

				AssetRefMutableBase* MutableRef = reinterpret_cast<AssetRefMutableBase*>(FieldData);
				MutableRef->Unload();
				MutableRef->Path.clear();
				bChanged = true;
			}
			ImGui::SameLine();
			ImGui::BeginDisabled(!bCanReveal);
			if (IconButton(RevealButtonBuf, ICON_SEARCH, "Reveal in asset browser", false, SquareButtonSize))
			{
				OnRevealAssetRequested(AssetRef->Path);
			}
			ImGui::EndDisabled();
			ImGui::SameLine();
			ImGui::BeginDisabled(!bCanOpen);
			if (IconButton(OpenButtonBuf, ICON_EXTERNAL, "Open in editor", false, SquareButtonSize))
			{
				OnOpenAssetRequested(AssetRef->Path, AssetType);
			}
			ImGui::EndDisabled();
			ImGui::PopStyleVar();

			if (AssetType == Reflection::FindStruct<Texture2>())
			{
				Columbus::AssetRef<Texture2> PreviewRef;
				Texture2* PreviewTexture = AssetRef->Record ? static_cast<Texture2*>(AssetRef->Record->Asset) : nullptr;

				if (!PreviewTexture && !AssetRef->Path.empty() && AssetSystem::Get().HasPath(AssetRef->Path))
				{
					PreviewRef = AssetSystem::Get().GetRefByPath<Texture2>(AssetRef->Path);
					PreviewTexture = PreviewRef.Get();
				}

				if (PreviewTexture)
				{
					const TextureDesc2& Desc = PreviewTexture->GetDesc();
					const std::string AssetName = AssetRef->Path.empty()
						? std::string("Texture")
						: std::filesystem::path(AssetRef->Path).filename().string();
					const float FitZoomX = 96.0f / (float)Math::Max(1u, Desc.Width);
					const float FitZoomY = 96.0f / (float)Math::Max(1u, Desc.Height);
					DebugUI::TextureWidgetSettings PreviewSettings;
					PreviewSettings.ShowCheckerboard = false;
					PreviewSettings.Zoom = std::min(1.0f, std::min(FitZoomX, FitZoomY));

					ImGui::BeginChild((std::string("##TexturePreview") + Field.Name).c_str(), ImVec2(0.0f, 124.0f), true, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
					DebugUI::TextureWidget(PreviewTexture, Vector2(96.0f, 96.0f), PreviewSettings);
					ImGui::SameLine();
					ImGui::BeginGroup();
					ImGui::TextUnformatted(AssetName.c_str());
					ImGui::TextDisabled("%u x %u", Desc.Width, Desc.Height);
					ImGui::TextDisabled("%s", AssetRef->Path.c_str());
					ImGui::EndGroup();
					ImGui::EndChild();
				}
			}
			return bChanged;
		}

		case Reflection::FieldType::ThingRef:
		{
			ThingRef<AThing>* Ref = reinterpret_cast<ThingRef<AThing>*>(FieldData);

			// Get all things in the world
			std::vector<AThing*> things;
			if (GCurrentProject && GCurrentProject->World)
			{
				for (AThing* thing : GCurrentProject->World->AllThings)
				{
					if (Reflection::HasParentType(thing->GetTypeVirtual(), Reflection::FindStructByGuid(Field.Typeguid)))
					{
						things.push_back(thing);
					}
				}
			}

			// Build display names
			std::vector<std::string> thingNames;
			int currentIdx = -1;
			for (size_t i = 0; i < things.size(); ++i)
			{
				const auto& thing = things[i];
				thingNames.push_back(thing->Name + " (" + std::to_string((u64)thing->Guid) + ")");
				if (Ref->Thing == thing)
					currentIdx = static_cast<int>(i);
			}

			// Add "None" option
			thingNames.insert(thingNames.begin(), "None");
			if (currentIdx == -1)
				currentIdx = 0;
			else
				currentIdx += 1;

			bool changed = false;
			PropertyLabel(GetDisplayName(Field.Name), Metadata.Tooltip.empty() ? nullptr : Metadata.Tooltip.c_str());
			if (ImGui::Combo("##value", &currentIdx,
				[](void* data, int idx) -> const char* {
					auto& names = *static_cast<std::vector<std::string>*>(data);
					return names[idx].c_str();
				}, &thingNames, static_cast<int>(thingNames.size())))
			{
				if (currentIdx == 0)
				{
					Ref->Thing = nullptr;
					Ref->Guid = 0;
				}
				else
				{
					Ref->Thing = things[currentIdx - 1];
					Ref->Guid = Ref->Thing->Guid;
				}
				changed = true;
			}
			return changed;
		}

		default:
			ImGui::LabelText("Unsupported Type", "%s %s", Field.Typename, Field.Name);
			break;
		}

		return false;
	}

	static bool StructHasFieldNamed(const Reflection::Struct* Struct, const char* Name)
	{
		for (const auto& Field : Struct->Fields)
		{
			if (strcmp(Field.Name, Name) == 0)
				return true;
		}
		return false;
	}

	// ShowIf(Field=Value): Value is an enum entry name without its type ("Clearcoat") or true/false.
	// A condition naming no enum or bool field of Struct shows the field.
	static bool IsShowIfConditionMet(const char* Object, const Reflection::Struct* Struct, const std::string& Condition)
	{
		const size_t Equals = Condition.find('=');
		if (Equals == std::string::npos)
			return true;

		const std::string FieldName = Condition.substr(0, Equals);
		const std::string Value     = Condition.substr(Equals + 1);

		for (const auto& Field : Struct->Fields)
		{
			if (FieldName != Field.Name)
				continue;

			if (Field.Type == Reflection::FieldType::Bool)
			{
				const bool FieldValue = *(const bool*)(Object + Field.Offset);
				return FieldValue == (Value == "true");
			}

			if (Field.Type == Reflection::FieldType::Enum && Field.Enum != nullptr)
			{
				const Reflection::EnumField* Entry = Field.Enum->FindFieldByValue(*(const int*)(Object + Field.Offset));
				if (Entry == nullptr)
					return false;

				const char* Separator = strrchr(Entry->Name, ':');
				const char* EntryName = Separator != nullptr ? Separator + 1 : Entry->Name;
				return Value == EntryName;
			}

			return true;
		}

		return true;
	}

	bool Reflection_EditStructContents(char* Object, const Reflection::Struct* Struct, int Depth, const Reflection::Struct* EditableFieldsFrom)
	{
		bool AnyFieldChanged = false;

		for (const auto& Field : Struct->Fields)
		{
			const FieldUIMetadata Meta = ParseFieldMetadata(Field.Meta);
			if (Meta.Hidden)
				continue;

			if (!Meta.ShowIf.empty() && !IsShowIfConditionMet(Object, Struct, Meta.ShowIf))
				continue;

			const bool bReadOnly = EditableFieldsFrom != nullptr && !StructHasFieldNamed(EditableFieldsFrom, Field.Name);
			ImGui::BeginDisabled(bReadOnly);
			AnyFieldChanged |= Reflection_EditObjectField(Object, Field, Depth);
			ImGui::EndDisabled();
		}

		if (AnyFieldChanged && Struct->ChangeNotify)
		{
			Struct->ChangeNotify(Object);
		}

		return AnyFieldChanged;
	}

	bool Reflection_EditStruct(char* Object, const Reflection::Struct* Struct, const Reflection::Struct* EditableFieldsFrom)
	{
		TextFaint("%s  v%i", Struct->Name, Struct->Version);
		if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
			ImGui::SetTooltip("%s", Struct->Guid);

		return Reflection_EditStructContents(Object, Struct, 0, EditableFieldsFrom);
	}

	// Editing of reflected objects
	///////////////////////////////////////////////////////////////////////////////////////////////
}

namespace ImGui
{
	void SetNextWindowPosCenter(ImGuiCond cond)
	{
		auto DisplaySize = ImGui::GetIO().DisplaySize;
		auto Center = ImVec2(DisplaySize.x / 2, DisplaySize.y / 2);
		ImGui::SetNextWindowPos(Center, cond, ImVec2(0.5f, 0.5f));
	}

	bool TreeNodeSized(const char* label, ImVec2 size, ImGuiTreeNodeFlags flags)
	{
		ImGuiWindow* window = GetCurrentWindow();
		float LineSizeY = window->DC.CurrLineSize.y;
		float LineBaseOffset = window->DC.CurrLineTextBaseOffset;

		ImVec2 Size = size;

		if (Size.x == 0) Size.x = Columbus::Editor::CommonUISettings.TreeNodeSize.x;
		if (Size.y == 0) Size.y = Columbus::Editor::CommonUISettings.TreeNodeSize.y;

		if (Size.x < 0) Size.x += GetContentRegionAvail().x;
		if (Size.y < 0) Size.y += GetContentRegionAvail().y;

		bool Open = false;
		if (ImGui::BeginChild("TreeNode", Size))
		{
			window = GetCurrentWindow();
			window->DC.CurrLineSize.y = LineSizeY;
			window->DC.CurrLineTextBaseOffset = LineBaseOffset;

			Open = ImGui::TreeNodeEx(label, flags);
		}
		ImGui::EndChild();

		return Open;
	}

	bool Button(const char* label, bool activated, bool hover_col_change, const ImVec2& size)
	{
		auto active = ImGui::GetStyle().Colors[ImGuiCol_ButtonActive];
		auto passive = ImGui::GetStyle().Colors[ImGuiCol_Button];
		auto current = activated ? active : passive;

		if (!hover_col_change)
			ImGui::PushStyleColor(ImGuiCol_ButtonHovered, current);

		ImGui::PushStyleColor(ImGuiCol_Button, current);
		bool result = ImGui::Button(label, size);
		ImGui::PopStyleColor();

		if (!hover_col_change)
			ImGui::PopStyleColor();

		return result;
	}

}
