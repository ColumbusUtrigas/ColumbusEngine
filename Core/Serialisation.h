#pragma once

#include "Core/Reflection.h"
#include "Core/Blob.h"
#include "Core/Guid.h"
#include "System/File.h"
using namespace Columbus;

#include "Lib/json/single_include/nlohmann/json.hpp"
#include <iostream>
#include <type_traits>
#include <functional>
#include <map>
#include <string_view>

static void Reflection_SerialiseFieldJson(char* Object, const Reflection::Field& Field, nlohmann::json& json)
{
	char* FieldData = Object + Field.Offset;

	switch (Field.Type)
	{
	case Reflection::FieldType::Bool:
		json[Field.Name] = *(bool*)FieldData;
		break;
	case Reflection::FieldType::Int:
		json[Field.Name] = *(int*)FieldData;
		break;
	case Reflection::FieldType::Float:
		json[Field.Name] = *(float*)FieldData;
		break;
	case Reflection::FieldType::String:
		json[Field.Name] = *(std::string*)FieldData;
		break;
	case Reflection::FieldType::Blob:
		COLUMBUS_ASSERT(false && "Blob fields are not supported by JSON serialisation");
		break;
	case Reflection::FieldType::Enum:
	{
		// By name ("Linear" of EAnimInterpolation::Linear); the number when the value has none
		const int Value = *(int*)FieldData;
		const Reflection::EnumField* EnumValue = Field.Enum != nullptr ? Field.Enum->FindFieldByValue(Value) : nullptr;
		if (EnumValue != nullptr)
		{
			const std::string_view Name = EnumValue->Name;
			const size_t Scope = Name.rfind("::");
			json[Field.Name] = std::string(Scope == std::string_view::npos ? Name : Name.substr(Scope + 2));
		}
		else
		{
			json[Field.Name] = Value;
		}
		break;
	}
	case Reflection::FieldType::Struct:
	{
		auto& sjson = json[Field.Name];

		for (const auto& SField : Field.Struct->Fields)
		{
			Reflection_SerialiseFieldJson(FieldData, SField, sjson);
		}
		break;
	}
	case Reflection::FieldType::Array:
	{
		auto& sjson = json[Field.Name];
		sjson = nlohmann::json::array();

		std::vector<char>* ArrayData = (std::vector<char>*)FieldData;

		u32 ElementSize = Field.Array->ElementField.Size;
		size_t NumElements = ElementSize == 0 ? 0 : (ArrayData->size() / ElementSize);
		size_t Offset = 0;

		for (size_t i = 0; i < NumElements; i++)
		{
			nlohmann::json elementJson;
			Reflection_SerialiseFieldJson(ArrayData->data() + Offset, Field.Array->ElementField, elementJson);
			sjson.push_back(elementJson[Field.Array->ElementField.Name]); // strip the name

			Offset += ElementSize;
		}
		break;
	}

	case Reflection::FieldType::AssetRef:
	{
		struct AssetRefBase
		{
			std::string Path;
			// actual T* is templated, but we don't need it here, it's shady as fuck
		};

		auto* ref = (AssetRefBase*)FieldData;

		// GUID===Path format
		json[Field.Name] = std::string(Field.Typeguid) + "===" + ref->Path;
		break;
	}
	case Reflection::FieldType::ThingRef:
	{
		struct ThingRefBase
		{
			HGuid Guid;
			// actual T* is templated, but we don't need it here, it's shady
		};

		auto* ref = (ThingRefBase*)FieldData;

		// TypeGuid===ThingGuid format
		json[Field.Name] = std::string(Field.Typeguid) + "===" + std::to_string((u64)ref->Guid);
		break;
	}
	}
}

// Fields that a JSON file doesn't have, usually as it was saved before they existed; they keep their
// defaults. Whoever reads a file hands one to the functions below and reports once, for all of it.
struct HMissingFields
{
	std::map<std::pair<std::string_view, std::string_view>, u32> Counts; // of type and field

	void Add(const Reflection::Struct& Type, const Reflection::Field& Field) { Counts[{ Type.Name, Field.Name }]++; }

	void Add(const HMissingFields& Other)
	{
		for (const auto& [Name, Count] : Other.Counts)
			Counts[Name] += Count;
	}

	void Report(const std::string& File) const
	{
		if (Counts.empty())
			return;
		std::string Names;
		for (const auto& [Name, Count] : Counts)
		{
			const std::string_view Type = Name.first.substr(Name.first.starts_with("Columbus::") ? 10 : 0);
			Names += (Names.empty() ? "" : ", ") + std::string(Type) + "." + std::string(Name.second);
			if (Count > 1)
				Names += " (" + std::to_string(Count) + ")";
		}
		Log::Message("%s was saved without these fields, which keep their defaults (%zu): %s", File.c_str(), Counts.size(), Names.c_str());
	}
};

static void Reflection_DeserialiseStructJson(char* Object, const Reflection::Struct* Struct, nlohmann::json& json, HMissingFields* Missing = nullptr);

static void Reflection_DeserialiseFieldInternalJson(char* FieldData, const Reflection::Field& Field, nlohmann::json& json, HMissingFields* Missing = nullptr)
{
	switch (Field.Type)
	{
	case Reflection::FieldType::Bool:
		*(bool*)FieldData = json;
		break;
	case Reflection::FieldType::Int:
		*(int*)FieldData = json;
		break;
	case Reflection::FieldType::Float:
		*(float*)FieldData = json;
		break;
	case Reflection::FieldType::String:
		*(std::string*)FieldData = json;
		break;
	case Reflection::FieldType::Blob:
	{
		COLUMBUS_ASSERT(false && "Blob fields are not supported by JSON serialisation");
		break;
	}
	case Reflection::FieldType::Enum:
	{
		// A name, or a number as files before names had
		if (!json.is_string())
		{
			*(int*)FieldData = json;
			break;
		}
		const std::string Name = json;
		bool bFound = false;
		for (const Reflection::EnumField& EnumValue : Field.Enum != nullptr ? Field.Enum->Fields : std::vector<Reflection::EnumField>{})
		{
			const std::string_view Full = EnumValue.Name;
			const size_t Scope = Full.rfind("::");
			if ((Scope == std::string_view::npos ? Full : Full.substr(Scope + 2)) == Name)
			{
				*(int*)FieldData = EnumValue.Value;
				bFound = true;
				break;
			}
		}
		if (!bFound)
			Log::Error("Enum field %s has no value %s", Field.Name, Name.c_str());
		break;
	}
	case Reflection::FieldType::Struct:
	{
		Reflection_DeserialiseStructJson(FieldData, Field.Struct, json, Missing);
		break;
	}

	case Reflection::FieldType::Array:
	{
		auto& sjson = json;
		if (!sjson.is_array())
		{
			Log::Error("Array field %s is not an array", Field.Name);
			break;
		}

		u32 ElementSize = Field.Array->ElementField.Size;
		u32 Offset = 0;

		// Replace the contents, as the binary loader does: the object may already hold elements.
		Field.Array->Clear(FieldData);
		for (auto& elementJson : sjson)
		{
			Field.Array->NewElement(FieldData);
			std::vector<char>* ArrayData = (std::vector<char>*)FieldData;

			Reflection_DeserialiseFieldInternalJson(ArrayData->data() + Offset, Field.Array->ElementField, elementJson, Missing);

			Offset += ElementSize;
		}
		break;
	}

	case Reflection::FieldType::AssetRef:
	{
		auto& sjson = json;

		std::string refString = sjson.get<std::string>();
		size_t delim = refString.find("===");

		if (delim == std::string::npos)
		{
			Log::Error("AssetRef field %s is malformed: %s", Field.Name, refString.c_str());
			break;
		}

		std::string guid = refString.substr(0, delim);
		std::string path = refString.substr(delim + 3);

		if (guid != Field.Typeguid)
		{
			Log::Error("AssetRef type GUID mismatch for field %s\nExpected: %s\nFound:   %s",
				Field.Name, Field.Typeguid, guid.c_str());
			break;
		}

		// Assign to the actual AssetRef<T>::Path
		struct AssetRefBase {
			std::string Path;
			// pointer unused here
		};

		((AssetRefBase*)FieldData)->Path = path;
		break;
	}
	case Reflection::FieldType::ThingRef:
	{
		auto& sjson = json;

		std::string refString = sjson.get<std::string>();
		size_t delim = refString.find("===");
		if (delim == std::string::npos)
		{
			Log::Error("ThingRef field %s is malformed: %s", Field.Name, refString.c_str());
			break;
		}

		std::string guid = refString.substr(0, delim);
		std::string thingGuidStr = refString.substr(delim + 3);

		if (guid != Field.Typeguid)
		{
			Log::Error("ThingRef type GUID mismatch for field %s\nExpected: %s\nFound:   %s",
				Field.Name, Field.Typeguid, guid.c_str());
			break;
		}
		HGuid thingGuid = (HGuid)std::stoull(thingGuidStr);
		struct ThingRefBase {
			HGuid Guid;
			// pointer unused here
		};
		((ThingRefBase*)FieldData)->Guid = thingGuid;
		break;
	}

	}
}


static void Reflection_SerialiseStructJson(char* Object, const Reflection::Struct* Struct, nlohmann::json& json, bool bWriteType = true)
{
	if (bWriteType)
	{
		json["0_type_guid"] = Struct->Guid;
		json["0_version"] = Struct->Version;
	}

	for (const auto& Field : Struct->Fields)
	{
		Reflection_SerialiseFieldJson(Object, Field, json);
	}
}

static void Reflection_DeserialiseStructJson(char* Object, const Reflection::Struct* Struct, nlohmann::json& json, HMissingFields* Missing)
{
	for (const auto& Field : Struct->Fields)
	{
		if (json.contains(Field.Name))
			Reflection_DeserialiseFieldInternalJson(Object + Field.Offset, Field, json[Field.Name], Missing);
		else if (Missing != nullptr)
			Missing->Add(*Struct, Field);
	}
}

template <typename T>
static void Reflection_SerialiseStructJson(T& Object, nlohmann::json& json, bool bWriteType = true)
{
	Reflection_SerialiseStructJson((char*)&Object, Reflection::FindStructTypeForObject<T>(Object), json, bWriteType);
}

template <typename T>
static void Reflection_DeserialiseStructJson(T& Object, nlohmann::json& json, HMissingFields* Missing = nullptr)
{
	Reflection_DeserialiseStructJson((char*)&Object, Reflection::FindStructTypeForObject<T>(Object), json, Missing);
}

template <typename T>
static T* Reflection_DeserialiseStructJson_NewInstance(nlohmann::json& json, HMissingFields* Missing = nullptr)
{
	if (!json.contains("0_type_guid") || !json["0_type_guid"].is_string())
		return nullptr;

	std::string Guid = json["0_type_guid"];
	const Reflection::Struct* Struct = Reflection::FindStructByGuid(Guid.c_str());
	if (Struct == nullptr || !Struct->Constructor)
		return nullptr; // a type this program doesn't have

	T* NewInstance = (T*)Struct->Constructor();

	Reflection_DeserialiseStructJson((char*)NewInstance, Struct, json, Missing);

	return NewInstance;
}

// -----------------------------------------------------------------------------
// Binary reflection serialisation
//
// Object stream layout:
// 1. ObjectHeader
// 2. Struct guid string
// 3. Repeated field records:
//    - FieldHeader
//    - Field name bytes
//    - Field payload bytes
//
// Payload rules:
// - bool/int/float/enum: raw POD bytes
// - native reflected structs: raw struct bytes
// - non-native reflected structs: nested object stream
// - strings: length + bytes
// - blobs: byte count + raw bytes
// - arrays of native elements: count + contiguous raw blob
// - arrays of non-native elements: count + per-element payloads
// - asset refs / thing refs: small tagged payloads using existing reflected info
//
// Procedure:
// - writer walks Reflection::Struct / Field metadata
// - loader resolves fields by name and skips unknown ones
// - native-binary types use Reflection::Struct::IsNativeBinary
// -----------------------------------------------------------------------------

bool Reflection_SerialiseStructBinary(DataStream& Stream, char* Object, const Reflection::Struct* Struct);
bool Reflection_DeserialiseStructBinary(DataStream& Stream, char* Object, const Reflection::Struct* Struct);

// A value met by Reflection_VisitStructBinary. Path is the dotted field path (Source.Width);
// array elements add no index, so every element of an array reports the same path.
struct ReflectionBinaryValue
{
	enum class EKind { Number, Text, AssetRef, ArrayCount };

	EKind Kind = EKind::Number;
	const std::string& Path;
	int ArrayDepth = 0;      // arrays enclosing the value; 0 for fields of the object itself
	double Number = 0.0;     // Bool, Int, Float, Enum, or the array's element count
	std::string_view Text;   // String, the enum value's short name, or the asset ref's path
};

// Walks a binary reflected object (positioned at its header) without loading it: blobs and
// arrays of native elements are skipped over, so this reads little more than the field headers
// of even a large mesh or texture. Fields missing from reflection are skipped. Outputs the
// object's registered type; false when the stream is not a readable reflected object.
bool Reflection_VisitStructBinary(DataStream& Stream, const Reflection::Struct*& OutStruct, const std::function<void(const ReflectionBinaryValue&)>& Visitor);

template <typename T>
static bool Reflection_SerialiseStructBinary(DataStream& Stream, T& Object)
{
	const Reflection::Struct* Struct = Reflection::FindStructTypeForObject<T>(Object);
	assert(Struct != nullptr);
	return Reflection_SerialiseStructBinary(Stream, (char*)&Object, Struct);
}

template <typename T>
static bool Reflection_DeserialiseStructBinary(DataStream& Stream, T& Object)
{
	const Reflection::Struct* Struct = Reflection::FindStructTypeForObject<T>(Object);
	assert(Struct != nullptr);
	return Reflection_DeserialiseStructBinary(Stream, (char*)&Object, Struct);
}
