#include "Serialisation.h"
#include <climits>
#include <cstring>

namespace
{
	struct ReflectionBinaryObjectHeader
	{
		unsigned int Magic = 'ROBJ';
		unsigned int FormatVersion = 1;
		unsigned int TypeVersion = 0;
		unsigned int FieldCount = 0;
	};

	struct ReflectionBinaryFieldHeader
	{
		unsigned int FieldNameLength = 0;
		unsigned int FieldType = 0;
		unsigned int PayloadSize = 0;
	};

	template<typename T>
	static bool StreamPatchPod(Columbus::DataStream& Stream, u64 Offset, const T& Value)
	{
		u64 Current = Stream.Tell();
		Stream.SeekSet(Offset);
		bool Result = Stream.Write(Value);
		Stream.SeekSet(Current);
		assert(Result);
		return Result;
	}

#define REFLECTION_BINARY_ENSURE(Expression) \
	do \
	{ \
		const bool bReflectionBinaryOk = !!(Expression); \
		assert(bReflectionBinaryOk); \
		if (!bReflectionBinaryOk) return false; \
	} while (false)

	static bool ReflectionBinary_WriteString(Columbus::DataStream& Stream, const std::string& Value)
	{
		unsigned int Length = (unsigned int)Value.size();
		REFLECTION_BINARY_ENSURE(Stream.Write(Length));

		if (Length > 0)
		{
			REFLECTION_BINARY_ENSURE(Stream.WriteBytes(Value.data(), Length));
		}
		return true;
	}

	static bool ReflectionBinary_ReadString(Columbus::DataStream& Stream, std::string& OutValue)
	{
		unsigned int Length = 0;
		REFLECTION_BINARY_ENSURE(Stream.Read(Length));

		OutValue.resize(Length);
		if (Length > 0)
		{
			REFLECTION_BINARY_ENSURE(Stream.ReadBytes(OutValue.data(), Length));
		}

		return true;
	}

	static bool ReflectionBinary_IsFieldNativeBinary(const Reflection::Field& Field)
	{
		switch (Field.Type)
		{
		case Reflection::FieldType::Bool:
		case Reflection::FieldType::Int:
		case Reflection::FieldType::Float:
		case Reflection::FieldType::Enum:
			return true;
		case Reflection::FieldType::Struct:
			return Field.Struct && Field.Struct->IsNativeBinary;
		default:
			return false;
		}
	}

	static const Reflection::Field* ReflectionBinary_FindFieldByName(const Reflection::Struct* Struct, const std::string& FieldName)
	{
		for (const Reflection::Field& Field : Struct->Fields)
		{
			if (FieldName == Field.Name)
				return &Field;
		}

		return nullptr;
	}

	static bool Reflection_SerialiseFieldBinaryPayload(Columbus::DataStream& Stream, char* FieldData, const Reflection::Field& Field);
	static bool Reflection_DeserialiseStructBinaryPayload(Columbus::DataStream& Stream, char* Object, const Reflection::Struct* Struct, unsigned int PayloadSize);

	static bool Reflection_SerialiseFieldBinaryPayload(Columbus::DataStream& Stream, char* FieldData, const Reflection::Field& Field)
	{
		switch (Field.Type)
		{
		case Reflection::FieldType::Bool:
			REFLECTION_BINARY_ENSURE(Stream.Write(*(bool*)FieldData));
			return true;
		case Reflection::FieldType::Int:
			REFLECTION_BINARY_ENSURE(Stream.Write(*(int*)FieldData));
			return true;
		case Reflection::FieldType::Float:
			REFLECTION_BINARY_ENSURE(Stream.Write(*(float*)FieldData));
			return true;
		case Reflection::FieldType::Enum:
			REFLECTION_BINARY_ENSURE(Stream.Write(*(int*)FieldData));
			return true;
		case Reflection::FieldType::String:
			return ReflectionBinary_WriteString(Stream, *(std::string*)FieldData);
		case Reflection::FieldType::Blob:
		{
			Columbus::Blob& Blob = *(Columbus::Blob*)FieldData;
			// A deferred blob still in its file must be loaded before it is written, or it is lost
			REFLECTION_BINARY_ENSURE(!Blob.IsInFile());
			unsigned int ByteCount = (unsigned int)Blob.Size();
			REFLECTION_BINARY_ENSURE(Stream.Write(ByteCount));

			if (ByteCount > 0)
			{
				REFLECTION_BINARY_ENSURE(Stream.WriteBytes(Blob.Data(), ByteCount));
			}
			return true;
		}
		case Reflection::FieldType::Struct:
		{
			if (Field.Struct && Field.Struct->IsNativeBinary)
			{
				REFLECTION_BINARY_ENSURE(Stream.WriteBytes(FieldData, (unsigned int)Field.Size));
				return true;
			}
			return Reflection_SerialiseStructBinary(Stream, FieldData, Field.Struct);
		}
		case Reflection::FieldType::Array:
		{
			std::vector<char>* ArrayData = (std::vector<char>*)FieldData;
			unsigned int ElementSize = (unsigned int)Field.Array->ElementField.Size;
			unsigned int ElementCount = ElementSize == 0 ? 0 : (unsigned int)(ArrayData->size() / ElementSize);
			REFLECTION_BINARY_ENSURE(Stream.Write(ElementCount));

			if (ElementCount > 0 && ReflectionBinary_IsFieldNativeBinary(Field.Array->ElementField))
			{
				REFLECTION_BINARY_ENSURE(Stream.WriteBytes(ArrayData->data(), ElementCount * ElementSize));
				return true;
			}

			for (unsigned int i = 0; i < ElementCount; ++i)
			{
				char* ElementPtr = ArrayData->data() + i * ElementSize;
				u64 PayloadHeaderOffset = Stream.Tell();
				unsigned int ElementPayloadSize = 0;
				REFLECTION_BINARY_ENSURE(Stream.Write(ElementPayloadSize));

				u64 PayloadBegin = Stream.Tell();
				if (!Reflection_SerialiseFieldBinaryPayload(Stream, ElementPtr, Field.Array->ElementField))
					return false;

				ElementPayloadSize = (unsigned int)(Stream.Tell() - PayloadBegin);
				if (!StreamPatchPod(Stream, PayloadHeaderOffset, ElementPayloadSize))
					return false;
			}
			return true;
		}
		case Reflection::FieldType::AssetRef:
		{
			struct AssetRefBase
			{
				std::string Path;
			};

			AssetRefBase* Ref = (AssetRefBase*)FieldData;
			return ReflectionBinary_WriteString(Stream, Field.Typeguid ? Field.Typeguid : "") && ReflectionBinary_WriteString(Stream, Ref->Path);
		}
		case Reflection::FieldType::ThingRef:
		{
			struct ThingRefBase
			{
				HGuid Guid;
			};

			ThingRefBase* Ref = (ThingRefBase*)FieldData;
			if (!ReflectionBinary_WriteString(Stream, Field.Typeguid ? Field.Typeguid : ""))
				return false;
			REFLECTION_BINARY_ENSURE(Stream.Write((u64)Ref->Guid));
			return true;
		}
		}

		assert(false);
		return false;
	}

	static bool Reflection_DeserialiseFieldBinaryPayload(Columbus::DataStream& Stream, char* FieldData, const Reflection::Field& Field, unsigned int PayloadSize)
	{
		u64 PayloadBegin = Stream.Tell();

		switch (Field.Type)
		{
		case Reflection::FieldType::Bool:
			REFLECTION_BINARY_ENSURE(PayloadSize == sizeof(bool));
			REFLECTION_BINARY_ENSURE(Stream.Read(*(bool*)FieldData));
			return true;
		case Reflection::FieldType::Int:
			REFLECTION_BINARY_ENSURE(PayloadSize == sizeof(int));
			REFLECTION_BINARY_ENSURE(Stream.Read(*(int*)FieldData));
			return true;
		case Reflection::FieldType::Float:
			REFLECTION_BINARY_ENSURE(PayloadSize == sizeof(float));
			REFLECTION_BINARY_ENSURE(Stream.Read(*(float*)FieldData));
			return true;
		case Reflection::FieldType::Enum:
			REFLECTION_BINARY_ENSURE(PayloadSize == sizeof(int));
			REFLECTION_BINARY_ENSURE(Stream.Read(*(int*)FieldData));
			return true;
		case Reflection::FieldType::String:
			return ReflectionBinary_ReadString(Stream, *(std::string*)FieldData);
		case Reflection::FieldType::Blob:
		{
			Columbus::Blob& Blob = *(Columbus::Blob*)FieldData;
			unsigned int ByteCount = 0;
			REFLECTION_BINARY_ENSURE(Stream.Read(ByteCount));

			if (Blob.bDeferred)
			{
				// Left in the file: where it is
				Blob.Bytes.clear();
				Blob.FileOffset = Stream.Tell();
				Blob.FileSize   = ByteCount;
				REFLECTION_BINARY_ENSURE(Blob.FileOffset + ByteCount <= Stream.GetSize());
				Stream.SeekSet(Blob.FileOffset + ByteCount);
				return true;
			}

			Blob.FileOffset = 0;
			Blob.FileSize   = 0;
			Blob.Bytes.resize(ByteCount);
			if (ByteCount > 0)
			{
				REFLECTION_BINARY_ENSURE(Stream.ReadBytes(Blob.Data(), ByteCount));
			}
			return true;
		}
		case Reflection::FieldType::Struct:
			if (Field.Struct && Field.Struct->IsNativeBinary)
			{
				REFLECTION_BINARY_ENSURE(PayloadSize == (unsigned int)Field.Size);
				REFLECTION_BINARY_ENSURE(Stream.ReadBytes(FieldData, PayloadSize));
				return true;
			}
			return Reflection_DeserialiseStructBinaryPayload(Stream, FieldData, Field.Struct, PayloadSize);
		case Reflection::FieldType::Array:
		{
			Field.Array->Clear(FieldData);

			unsigned int ElementCount = 0;
			REFLECTION_BINARY_ENSURE(Stream.Read(ElementCount));

			unsigned int ElementSize = (unsigned int)Field.Array->ElementField.Size;
			if (ElementCount > 0 && ReflectionBinary_IsFieldNativeBinary(Field.Array->ElementField))
			{
				std::vector<char>* ArrayData = (std::vector<char>*)FieldData;
				ArrayData->resize(ElementCount * ElementSize);
				REFLECTION_BINARY_ENSURE(Stream.ReadBytes(ArrayData->data(), ElementCount * ElementSize));
			}
			else
			{
				for (unsigned int i = 0; i < ElementCount; ++i)
				{
					unsigned int ElementPayloadSize = 0;
					REFLECTION_BINARY_ENSURE(Stream.Read(ElementPayloadSize));

					Field.Array->NewElement(FieldData);
					std::vector<char>* ArrayData = (std::vector<char>*)FieldData;
					char* ElementPtr = ArrayData->data() + i * ElementSize;

					if (!Reflection_DeserialiseFieldBinaryPayload(Stream, ElementPtr, Field.Array->ElementField, ElementPayloadSize))
						return false;
				}
			}
			break;
		}
		case Reflection::FieldType::AssetRef:
		{
			struct AssetRefBase
			{
				std::string Path;
			};

			std::string TypeGuid;
			if (!ReflectionBinary_ReadString(Stream, TypeGuid))
				return false;
			REFLECTION_BINARY_ENSURE(Field.Typeguid == nullptr || TypeGuid == Field.Typeguid);

			return ReflectionBinary_ReadString(Stream, ((AssetRefBase*)FieldData)->Path);
		}
		case Reflection::FieldType::ThingRef:
		{
			struct ThingRefBase
			{
				HGuid Guid;
			};

			std::string TypeGuid;
			if (!ReflectionBinary_ReadString(Stream, TypeGuid))
				return false;
			REFLECTION_BINARY_ENSURE(Field.Typeguid == nullptr || TypeGuid == Field.Typeguid);

			u64 Value = 0;
			REFLECTION_BINARY_ENSURE(Stream.Read(Value));

			((ThingRefBase*)FieldData)->Guid = (HGuid)Value;
			break;
		}
		}

		REFLECTION_BINARY_ENSURE(Stream.Tell() - PayloadBegin == PayloadSize);
		return true;
	}

	static bool Reflection_DeserialiseStructBinaryPayload(Columbus::DataStream& Stream, char* Object, const Reflection::Struct* Struct, unsigned int PayloadSize)
	{
		u64 PayloadBegin = Stream.Tell();

		ReflectionBinaryObjectHeader Header;
		REFLECTION_BINARY_ENSURE(Stream.Read(Header));
		REFLECTION_BINARY_ENSURE(Header.Magic == 'ROBJ');
		REFLECTION_BINARY_ENSURE(Header.FormatVersion == 1);

		std::string StoredStructGuid;
		if (!ReflectionBinary_ReadString(Stream, StoredStructGuid))
			return false;
		REFLECTION_BINARY_ENSURE(Struct->Guid == nullptr || StoredStructGuid == Struct->Guid);

		for (unsigned int i = 0; i < Header.FieldCount; ++i)
		{
			ReflectionBinaryFieldHeader StoredField;
			REFLECTION_BINARY_ENSURE(Stream.Read(StoredField));

			std::string StoredFieldName;
			StoredFieldName.resize(StoredField.FieldNameLength);
			if (StoredField.FieldNameLength > 0)
			{
				REFLECTION_BINARY_ENSURE(Stream.ReadBytes(StoredFieldName.data(), StoredField.FieldNameLength));
			}

			const Reflection::Field* Field = ReflectionBinary_FindFieldByName(Struct, StoredFieldName);
			if (Field == nullptr)
			{
				REFLECTION_BINARY_ENSURE(StoredField.PayloadSize <= INT_MAX);
				Stream.SeekCur((i32)StoredField.PayloadSize);
				continue;
			}

			REFLECTION_BINARY_ENSURE(StoredField.FieldType == (unsigned int)Field->Type);
			if (!Reflection_DeserialiseFieldBinaryPayload(Stream, Object + Field->Offset, *Field, StoredField.PayloadSize))
				return false;
		}

		REFLECTION_BINARY_ENSURE(Stream.Tell() - PayloadBegin == PayloadSize);
		return true;
	}
}

bool Reflection_SerialiseStructBinary(DataStream& Stream, char* Object, const Reflection::Struct* Struct)
{
	if (!Stream.IsValid())
		return false;

	REFLECTION_BINARY_ENSURE(Struct != nullptr);

	ReflectionBinaryObjectHeader Header;
	Header.TypeVersion = (unsigned int)Struct->Version;
	u64 HeaderOffset = Stream.Tell();
	REFLECTION_BINARY_ENSURE(Stream.Write(Header));
	unsigned int FieldCount = 0;

	if (!ReflectionBinary_WriteString(Stream, Struct->Guid ? Struct->Guid : ""))
		return false;

	for (const Reflection::Field& Field : Struct->Fields)
	{
		ReflectionBinaryFieldHeader HeaderField;
		HeaderField.FieldNameLength = (unsigned int)strlen(Field.Name);
		HeaderField.FieldType = (unsigned int)Field.Type;
		u64 FieldHeaderOffset = Stream.Tell();
		REFLECTION_BINARY_ENSURE(Stream.Write(HeaderField));
		if (HeaderField.FieldNameLength > 0)
		{
			REFLECTION_BINARY_ENSURE(Stream.WriteBytes(Field.Name, HeaderField.FieldNameLength));
		}

		u64 PayloadBegin = Stream.Tell();
		if (!Reflection_SerialiseFieldBinaryPayload(Stream, Object + Field.Offset, Field))
			return false;

		HeaderField.PayloadSize = (unsigned int)(Stream.Tell() - PayloadBegin);
		if (!StreamPatchPod(Stream, FieldHeaderOffset, HeaderField))
			return false;

		++FieldCount;
	}

	Header.FieldCount = FieldCount;
	return StreamPatchPod(Stream, HeaderOffset, Header);
}

bool Reflection_DeserialiseStructBinary(DataStream& Stream, char* Object, const Reflection::Struct* Struct)
{
	if (!Stream.IsValid())
		return false;

	REFLECTION_BINARY_ENSURE(Struct != nullptr);
	return Reflection_DeserialiseStructBinaryPayload(Stream, Object, Struct, (unsigned int)(Stream.GetSize() - Stream.Tell()));
}

///////////////////////////////////////////////////////////////////////////////////////////////////
// Visiting binary objects without loading them

namespace
{
	// Unlike the loader above, the visitor reads files it knows nothing about (an asset index
	// scans whole folders), so a malformed object fails quietly instead of asserting.
	struct HBinaryVisit
	{
		Columbus::DataStream& Stream;
		const std::function<void(const ReflectionBinaryValue&)>& Visitor;
	};

	static bool VisitReadString(HBinaryVisit& Visit, u64 End, std::string& Out)
	{
		unsigned int Length = 0;
		if (!Visit.Stream.Read(Length) || Length > End - Visit.Stream.Tell())
			return false;
		Out.resize(Length);
		return Length == 0 || Visit.Stream.ReadBytes(Out.data(), Length);
	}

	static std::string VisitChildPath(const std::string& Path, const char* Name)
	{
		return Path.empty() ? std::string(Name) : Path + "." + Name;
	}

	static void VisitNumber(HBinaryVisit& Visit, const std::string& Path, int ArrayDepth, double Number, std::string_view Text = {})
	{
		Visit.Visitor(ReflectionBinaryValue{ ReflectionBinaryValue::EKind::Number, Path, ArrayDepth, Number, Text });
	}

	static void VisitScalar(HBinaryVisit& Visit, const char* Data, const Reflection::Field& Field, const std::string& Path, int ArrayDepth)
	{
		switch (Field.Type)
		{
		case Reflection::FieldType::Bool:
			VisitNumber(Visit, Path, ArrayDepth, *(const bool*)Data ? 1.0 : 0.0);
			break;
		case Reflection::FieldType::Int:
			if (strcmp(Field.Typename, "u32") == 0 || strcmp(Field.Typename, "unsigned int") == 0)
				VisitNumber(Visit, Path, ArrayDepth, (double)*(const unsigned int*)Data);
			else
				VisitNumber(Visit, Path, ArrayDepth, (double)*(const int*)Data);
			break;
		case Reflection::FieldType::Float:
			VisitNumber(Visit, Path, ArrayDepth, (double)*(const float*)Data);
			break;
		case Reflection::FieldType::Enum:
		{
			const int Value = *(const int*)Data;
			const auto* Entry = Field.Enum ? Field.Enum->FindFieldByValue(Value) : nullptr;
			std::string_view Name = Entry ? std::string_view(Entry->Name) : std::string_view();
			const size_t Separator = Name.rfind("::");
			if (Separator != std::string_view::npos)
				Name = Name.substr(Separator + 2);
			VisitNumber(Visit, Path, ArrayDepth, (double)Value, Name);
			break;
		}
		case Reflection::FieldType::Struct:
			// Fields of a native struct, read from its raw bytes
			if (Field.Struct && Field.Struct->IsNativeBinary)
			{
				for (const Reflection::Field& Child : Field.Struct->Fields)
				{
					if (Child.Offset + Child.Size <= (size_t)Field.Size)
						VisitScalar(Visit, Data + Child.Offset, Child, VisitChildPath(Path, Child.Name), ArrayDepth);
				}
			}
			break;
		default:
			break;
		}
	}

	static bool VisitStructPayload(HBinaryVisit& Visit, const Reflection::Struct* Struct, const std::string& Path, int ArrayDepth, u64 End, const Reflection::Struct** OutStoredType);

	// Reads one field's payload, which ends at End; the caller seeks to End afterwards.
	static bool VisitFieldPayload(HBinaryVisit& Visit, const Reflection::Field& Field, const std::string& Path, int ArrayDepth, u64 End)
	{
		Columbus::DataStream& Stream = Visit.Stream;
		const u64 PayloadSize = End - Stream.Tell();

		switch (Field.Type)
		{
		case Reflection::FieldType::Bool:
		case Reflection::FieldType::Int:
		case Reflection::FieldType::Float:
		case Reflection::FieldType::Enum:
		{
			char Value[sizeof(int)] = {};
			const u64 Size = Field.Type == Reflection::FieldType::Bool ? sizeof(bool) : sizeof(int);
			if (PayloadSize != Size || !Stream.ReadBytes(Value, Size))
				return false;
			VisitScalar(Visit, Value, Field, Path, ArrayDepth);
			return true;
		}
		case Reflection::FieldType::String:
		{
			std::string Value;
			if (!VisitReadString(Visit, End, Value))
				return false;
			Visit.Visitor(ReflectionBinaryValue{ ReflectionBinaryValue::EKind::Text, Path, ArrayDepth, 0.0, Value });
			return true;
		}
		case Reflection::FieldType::Struct:
			if (!Field.Struct)
				return false;
			if (Field.Struct->IsNativeBinary)
			{
				if (PayloadSize != (u64)Field.Size || PayloadSize > 4096)
					return false;
				std::vector<char> Bytes(PayloadSize);
				if (!Stream.ReadBytes(Bytes.data(), PayloadSize))
					return false;
				VisitScalar(Visit, Bytes.data(), Field, Path, ArrayDepth);
				return true;
			}
			return VisitStructPayload(Visit, Field.Struct, Path, ArrayDepth, End, nullptr);
		case Reflection::FieldType::Array:
		{
			unsigned int Count = 0;
			if (!Field.Array || !Stream.Read(Count))
				return false;
			Visit.Visitor(ReflectionBinaryValue{ ReflectionBinaryValue::EKind::ArrayCount, Path, ArrayDepth, (double)Count, {} });

			// Native elements are one contiguous block, and there is nothing to report inside them
			const Reflection::Field& Element = Field.Array->ElementField;
			if (Count == 0 || ReflectionBinary_IsFieldNativeBinary(Element) || Element.Type == Reflection::FieldType::Blob)
				return true;

			for (unsigned int i = 0; i < Count; ++i)
			{
				unsigned int ElementSize = 0;
				if (!Stream.Read(ElementSize) || ElementSize > End - Stream.Tell())
					return false;
				const u64 ElementEnd = Stream.Tell() + ElementSize;
				if (!VisitFieldPayload(Visit, Element, Path, ArrayDepth + 1, ElementEnd))
					return false;
				Stream.SeekSet(ElementEnd);
			}
			return true;
		}
		case Reflection::FieldType::AssetRef:
		{
			std::string TypeGuid, AssetPath;
			if (!VisitReadString(Visit, End, TypeGuid) || !VisitReadString(Visit, End, AssetPath))
				return false;
			Visit.Visitor(ReflectionBinaryValue{ ReflectionBinaryValue::EKind::AssetRef, Path, ArrayDepth, 0.0, AssetPath });
			return true;
		}
		case Reflection::FieldType::Blob:
		case Reflection::FieldType::ThingRef:
			return true;
		}
		return true;
	}

	static bool VisitStructPayload(HBinaryVisit& Visit, const Reflection::Struct* Struct, const std::string& Path, int ArrayDepth, u64 End, const Reflection::Struct** OutStoredType)
	{
		Columbus::DataStream& Stream = Visit.Stream;

		ReflectionBinaryObjectHeader Header;
		if (End - Stream.Tell() < sizeof(Header) || !Stream.Read(Header) || Header.Magic != 'ROBJ' || Header.FormatVersion != 1)
			return false;

		std::string StoredGuid;
		if (!VisitReadString(Visit, End, StoredGuid))
			return false;
		if (Struct == nullptr)
			Struct = Reflection::FindStructByGuid(StoredGuid.c_str());
		else if (Struct->Guid != nullptr && StoredGuid != Struct->Guid)
			return false;
		if (OutStoredType)
			*OutStoredType = Struct;
		if (Struct == nullptr)
			return false;

		std::string FieldName;
		for (unsigned int i = 0; i < Header.FieldCount; ++i)
		{
			ReflectionBinaryFieldHeader StoredField;
			if (End - Stream.Tell() < sizeof(StoredField) || !Stream.Read(StoredField) || StoredField.FieldNameLength > End - Stream.Tell())
				return false;
			FieldName.resize(StoredField.FieldNameLength);
			if (StoredField.FieldNameLength > 0 && !Stream.ReadBytes(FieldName.data(), StoredField.FieldNameLength))
				return false;
			if (StoredField.PayloadSize > End - Stream.Tell())
				return false;

			const u64 PayloadEnd = Stream.Tell() + StoredField.PayloadSize;
			const Reflection::Field* Field = ReflectionBinary_FindFieldByName(Struct, FieldName);
			if (Field != nullptr && StoredField.FieldType == (unsigned int)Field->Type)
			{
				if (!VisitFieldPayload(Visit, *Field, VisitChildPath(Path, Field->Name), ArrayDepth, PayloadEnd))
					return false;
			}
			Stream.SeekSet(PayloadEnd);
		}
		return true;
	}
}

bool Reflection_VisitStructBinary(DataStream& Stream, const Reflection::Struct*& OutStruct, const std::function<void(const ReflectionBinaryValue&)>& Visitor)
{
	OutStruct = nullptr;
	if (!Stream.IsValid())
		return false;

	HBinaryVisit Visit{ Stream, Visitor };
	return VisitStructPayload(Visit, nullptr, std::string(), 0, Stream.GetSize(), &OutStruct);
}

#undef REFLECTION_BINARY_ENSURE
