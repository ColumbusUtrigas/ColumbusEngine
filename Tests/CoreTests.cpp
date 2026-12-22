#include "TestFramework.h"

#include "Common/Image/Image.h"
#include "Lib/bc7enc/rgbcx.h"
#include "Core/CVar.h"
#include "Core/Platform.h"
#include "Core/Reflection.h"
#include "Core/Serialisation.h"
#include "Core/Stacktrace.h"
#include "Graphics/World.h"
#include "System/Log.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <thread>
#include <vector>

using namespace Columbus;

///////////////////////////////////////////////////////////////////////////////////////////////////
// Fixtures

namespace
{

	struct TestInner
	{
		int Id = 0;
		Vector3 NativeVector;
		Quaternion NativeRotation;
		std::vector<Vector3> NativePath;
	};

	struct TestStruct
	{
		bool a = false;
		int b = 0;
		float c = 0.0f;
		std::string d;

		Vector3 NativeVector;
		Quaternion NativeRotation;
		Transform ReflectTransform;
		TestInner Nested;

		std::vector<int> NativeInts;
		std::vector<Vector3> NativeVectors;
		std::vector<TestInner> NestedArray;
	};

}

CREFLECT_DECLARE_STRUCT(TestInner, 1, "6E4304DF-11D9-42BB-A144-2FA7A49539B8")
CREFLECT_STRUCT_BEGIN(TestInner, "")
	CREFLECT_STRUCT_FIELD(int, Id, "")
	CREFLECT_STRUCT_FIELD(Columbus::Vector3, NativeVector, "")
	CREFLECT_STRUCT_FIELD(Columbus::Quaternion, NativeRotation, "")
	CREFLECT_STRUCT_FIELD_ARRAY(Columbus::Vector3, NativePath, "")
CREFLECT_STRUCT_END()

CREFLECT_DECLARE_STRUCT(TestStruct, 1, "F4DB659D-050E-49D4-AC30-7E68A3098484")
CREFLECT_STRUCT_BEGIN(TestStruct, "")
	CREFLECT_STRUCT_FIELD(bool, a, "")
	CREFLECT_STRUCT_FIELD(int, b, "")
	CREFLECT_STRUCT_FIELD(float, c, "")
	CREFLECT_STRUCT_FIELD(std::string, d, "")
	CREFLECT_STRUCT_FIELD(Columbus::Vector3, NativeVector, "")
	CREFLECT_STRUCT_FIELD(Columbus::Quaternion, NativeRotation, "")
	CREFLECT_STRUCT_FIELD(Columbus::Transform, ReflectTransform, "")
	CREFLECT_STRUCT_FIELD(TestInner, Nested, "")
	CREFLECT_STRUCT_FIELD_ARRAY(int, NativeInts, "")
	CREFLECT_STRUCT_FIELD_ARRAY(Columbus::Vector3, NativeVectors, "")
	CREFLECT_STRUCT_FIELD_ARRAY(TestInner, NestedArray, "")
CREFLECT_STRUCT_END()

static TestStruct MakeSerialisationFixture()
{
	TestStruct Value;
	Value.a = true;
	Value.b = 123;
	Value.c = 3.14f;
	Value.d = "hello";
	Value.NativeVector = { 1.0f, 2.0f, 3.0f };
	Value.NativeRotation = Quaternion(0.1f, 0.2f, 0.3f, 0.9f);
	Value.ReflectTransform.Position = { 10.0f, 20.0f, 30.0f };
	Value.ReflectTransform.Rotation = Quaternion(0.0f, 0.707f, 0.0f, 0.707f);
	Value.ReflectTransform.Scale = { 2.0f, 3.0f, 4.0f };
	Value.Nested.Id = 7;
	Value.Nested.NativeVector = { 4.0f, 5.0f, 6.0f };
	Value.Nested.NativeRotation = Quaternion(0.4f, 0.5f, 0.6f, 0.7f);
	Value.Nested.NativePath = { { 11.0f, 12.0f, 13.0f }, { 14.0f, 15.0f, 16.0f } };
	Value.NativeInts = { 10, 20, 30, 40 };
	Value.NativeVectors = { { 21.0f, 22.0f, 23.0f }, { 24.0f, 25.0f, 26.0f }, { 27.0f, 28.0f, 29.0f } };
	Value.NestedArray =
	{
		{ 100, { 31.0f, 32.0f, 33.0f }, Quaternion(0.0f, 0.0f, 0.0f, 1.0f), { { 41.0f, 42.0f, 43.0f }, { 44.0f, 45.0f, 46.0f } } },
		{ 200, { 34.0f, 35.0f, 36.0f }, Quaternion(0.2f, 0.3f, 0.4f, 0.8f), { { 47.0f, 48.0f, 49.0f } } },
	};
	return Value;
}

// Round trips must be exact: compare bit-for-bit values, not within a tolerance.
static bool Same(const Vector3& A, const Vector3& B)       { return A.X == B.X && A.Y == B.Y && A.Z == B.Z; }
static bool Same(const Quaternion& A, const Quaternion& B) { return A.X == B.X && A.Y == B.Y && A.Z == B.Z && A.W == B.W; }

static bool Same(const std::vector<Vector3>& A, const std::vector<Vector3>& B)
{
	if (A.size() != B.size())
		return false;
	for (size_t i = 0; i < A.size(); i++)
		if (!Same(A[i], B[i]))
			return false;
	return true;
}

static void CheckSame(const TestInner& Expected, const TestInner& Actual, const char* Context)
{
	CHECK_MSG(Expected.Id == Actual.Id, Context);
	CHECK_MSG(Same(Expected.NativeVector, Actual.NativeVector), Context);
	CHECK_MSG(Same(Expected.NativeRotation, Actual.NativeRotation), Context);
	CHECK_MSG(Same(Expected.NativePath, Actual.NativePath), Context);
}

static void CheckSame(const TestStruct& Expected, const TestStruct& Actual, const char* Context)
{
	CHECK_MSG(Expected.a == Actual.a && Expected.b == Actual.b && Expected.c == Actual.c && Expected.d == Actual.d, Context);
	CHECK_MSG(Same(Expected.NativeVector, Actual.NativeVector), Context);
	CHECK_MSG(Same(Expected.NativeRotation, Actual.NativeRotation), Context);
	CHECK_MSG(Same(Expected.ReflectTransform.Position, Actual.ReflectTransform.Position), Context);
	CHECK_MSG(Same(Expected.ReflectTransform.Rotation, Actual.ReflectTransform.Rotation), Context);
	CHECK_MSG(Same(Expected.ReflectTransform.Scale, Actual.ReflectTransform.Scale), Context);
	CheckSame(Expected.Nested, Actual.Nested, Context);
	CHECK_MSG(Expected.NativeInts == Actual.NativeInts, Context);
	CHECK_MSG(Same(Expected.NativeVectors, Actual.NativeVectors), Context);
	CHECK_MSG(Expected.NestedArray.size() == Actual.NestedArray.size(), Context);
	for (size_t i = 0; i < Expected.NestedArray.size() && i < Actual.NestedArray.size(); i++)
		CheckSame(Expected.NestedArray[i], Actual.NestedArray[i], Context);
}

///////////////////////////////////////////////////////////////////////////////////////////////////
// Texture cooking

TEST_CASE(Core, CompressedMipEdges)
{
	// The last few levels of a long, narrow road marking are smaller than a BC block.
	Image Source;
	Source.AllocImage(8, 32, 1, 1, TextureFormat::RGB8, ImageType::Image2D);
	std::fill_n(Source.Data, Source.GetFullSize(), 200);

	Image Mips;
	Image Cooked;
	ImageMips::GenerateImageMips(Source, Mips, {});
	REQUIRE_MSG(ImageCompression::CompressImage(Mips, Cooked, { TextureFormat::BC1 }), "BC1 compression failed");

	for (u32 Level = 0; Level < Cooked.MipMaps; ++Level)
	{
		const ImageMip Mip = Cooked.GetMip(Level, 0);

		for (u32 Y = 0; Y < Mip.Height; Y += 4)
		{
			for (u32 X = 0; X < Mip.Width; X += 4)
			{
				const u32 Block = (Y / 4) * ((Mip.Width + 3) / 4) + X / 4;
				u8 Pixels[16][4];
				rgbcx::unpack_bc1(Mip.Data + Block * 8, Pixels);

				for (u32 Row = 0; Row < 4 && Y + Row < Mip.Height; ++Row)
				{
					for (u32 Column = 0; Column < 4 && X + Column < Mip.Width; ++Column)
					{
						const u8 Red = Pixels[Row * 4 + Column][0];
						CHECK_MSG(Red >= 192 && Red <= 208, "constant colour changed in a compressed mip");
					}
				}
			}
		}
	}
}

///////////////////////////////////////////////////////////////////////////////////////////////////
// Serialisation

TEST_CASE(Core, SerialisationBinaryFileRoundTrip)
{
	const TestStruct Source = MakeSerialisationFixture();
	const std::string Path = (Testing::GetTempDirectory() / "serialisation.cas").string();

	{
		DataStream Stream = DataStream::CreateFromFile(Path.c_str(), "wb");
		REQUIRE_MSG(Stream.IsValid(), "cannot create the binary file");
		REQUIRE_MSG(Reflection_SerialiseStructBinary(Stream, Source), "binary write failed");
	}

	TestStruct Loaded;
	DataStream Stream = DataStream::CreateFromFile(Path.c_str(), "rb");
	REQUIRE_MSG(Stream.IsValid(), "cannot open the binary file");
	REQUIRE_MSG(Reflection_DeserialiseStructBinary(Stream, Loaded), "binary read failed");
	CheckSame(Source, Loaded, "binary file round trip");
}

TEST_CASE(Core, SerialisationBinaryMemoryMatchesFile)
{
	const TestStruct Source = MakeSerialisationFixture();
	const std::filesystem::path Path = Testing::GetTempDirectory() / "serialisation_memory.cas";

	{
		DataStream Stream = DataStream::CreateFromFile(Path.string().c_str(), "wb");
		REQUIRE_MSG(Stream.IsValid() && Reflection_SerialiseStructBinary(Stream, Source), "binary write failed");
	}

	std::vector<u8> FileBytes((size_t)std::filesystem::file_size(Path));
	{
		std::ifstream File(Path, std::ios::binary);
		File.read((char*)FileBytes.data(), (std::streamsize)FileBytes.size());
		REQUIRE_MSG(File.good(), "cannot read back the binary file");
	}

	std::vector<u8> MemoryBytes(FileBytes.size());
	DataStream MemoryWrite = DataStream::CreateFromMemory(MemoryBytes.data(), MemoryBytes.size());
	REQUIRE_MSG(Reflection_SerialiseStructBinary(MemoryWrite, Source), "memory write failed");
	CHECK_MSG(MemoryBytes == FileBytes, "memory and file streams must produce identical bytes");

	TestStruct Loaded;
	DataStream MemoryRead = DataStream::CreateFromMemory(MemoryBytes.data(), MemoryBytes.size());
	REQUIRE_MSG(Reflection_DeserialiseStructBinary(MemoryRead, Loaded), "memory read failed");
	CheckSame(Source, Loaded, "binary memory round trip");
}

TEST_CASE(Core, SerialisationJsonRoundTrip)
{
	const TestStruct Source = MakeSerialisationFixture();

	nlohmann::json Json;
	Reflection_SerialiseStructJson(Source, Json);

	TestStruct Loaded;
	Reflection_DeserialiseStructJson(Loaded, Json);
	CheckSame(Source, Loaded, "JSON round trip");

	nlohmann::json Resaved;
	Reflection_SerialiseStructJson(Loaded, Resaved);
	CHECK_MSG(Json == Resaved, "re-serialised JSON must match the original");
}

// Fields added to a type after a file was saved keep their defaults and are counted by type
TEST_CASE(Core, SerialisationJsonCountsMissingFields)
{
	TestStruct Source = MakeSerialisationFixture();
	Source.NestedArray.resize(3);

	nlohmann::json Json;
	Reflection_SerialiseStructJson(Source, Json);
	Json.erase("b");
	Json["Nested"].erase("Id");
	for (nlohmann::json& Element : Json["NestedArray"])
		Element.erase("Id");

	TestStruct Loaded;
	Loaded.b = 77;
	HMissingFields Missing;
	Reflection_DeserialiseStructJson(Loaded, Json, &Missing);
	CHECK_MSG(Loaded.b == 77 && Loaded.c == Source.c && Loaded.NestedArray.size() == 3, "the others are read");
	CHECK_MSG(Missing.Counts.size() == 2, "each field once");
	CHECK_MSG((Missing.Counts[{ "TestStruct", "b" }] == 1 && Missing.Counts[{ "TestInner", "Id" }] == 4), "with how often");
}

TEST_CASE(Core, RunCommandReadsOutput)
{
	std::vector<std::string> Lines;
	const int Result = RunCommand("echo one&& echo \"two words\" 1>&2&& exit 3", [&](const std::string& Line) { Lines.push_back(Line); });
	CHECK_MSG(Result == 3, "the command's exit code");
	REQUIRE_MSG(Lines.size() == 2, "a call per line, errors too");
	CHECK_MSG(Lines[0] == "one" && Lines[1].find("two words") != std::string::npos, "without line ends");
}

// Loading into an object that already holds data replaces its arrays (editor undo restores live objects).
TEST_CASE(Core, SerialisationJsonLoadReplacesArrays)
{
	const TestStruct Source = MakeSerialisationFixture();

	nlohmann::json Json;
	Reflection_SerialiseStructJson(Source, Json);

	TestStruct Loaded = MakeSerialisationFixture();
	Loaded.NativeInts = { 1, 2, 3, 4, 5, 6, 7 };
	Loaded.NativeVectors.clear();
	Loaded.NestedArray.push_back(Loaded.NestedArray.front());
	Loaded.Nested.NativePath = { { 9.0f, 9.0f, 9.0f } };

	Reflection_DeserialiseStructJson(Loaded, Json);
	CheckSame(Source, Loaded, "JSON load into a populated object");
}

TEST_CASE(Core, ReflectionLookupIgnoresConst)
{
	// FindStruct is only specialised for bare types; a const object must still resolve to its struct,
	// otherwise the serialise templates get a null struct (binary writes fail, JSON writes crash).
	const TestStruct Plain = MakeSerialisationFixture();
	CHECK_MSG(Reflection::FindStructTypeForObject(Plain) == Reflection::FindStruct<TestStruct>(), "const plain struct lookup");

	AVolume MutableVolume;
	const AVolume& Volume = MutableVolume;
	CHECK_MSG(Reflection::FindStructTypeForObject(Volume) == Reflection::FindStruct<AVolume>(), "const virtual struct lookup");

	const AThing* AsThing = &Volume;
	CHECK_MSG(Reflection::FindStructTypeForObject(*AsThing) == Reflection::FindStruct<AVolume>(), "const base reference resolves the dynamic type");
	CHECK_MSG(Reflection::Cast<const AVolume>(AsThing) == &Volume, "Cast to a const target type");
	CHECK_MSG(Reflection::Cast<const ALevelThing>(AsThing) == nullptr, "Cast to an unrelated const type");
}

///////////////////////////////////////////////////////////////////////////////////////////////////
// Transforms

static Vector3 TransformPoint(const Matrix& Transform, const Vector3& Point)
{
	return (Transform * Vector4(Point, 1.0f)).XYZ();
}

static bool NearlyEqual(float A, float B, float Epsilon = 0.001f)
{
	return fabsf(A - B) <= Epsilon;
}

static bool NearlyEqual(const Vector3& A, const Vector3& B, float Epsilon = 0.001f)
{
	return NearlyEqual(A.X, B.X, Epsilon) && NearlyEqual(A.Y, B.Y, Epsilon) && NearlyEqual(A.Z, B.Z, Epsilon);
}

static bool NearlyEqual(const Matrix& A, const Matrix& B, float Epsilon = 0.001f)
{
	for (int Row = 0; Row < 4; Row++)
		for (int Column = 0; Column < 4; Column++)
			if (!NearlyEqual(A.M[Row][Column], B.M[Row][Column], Epsilon))
				return false;
	return true;
}

static void ConfigureTransform(Transform& TransformToConfigure, const Vector3& Position, const Vector3& EulerDegrees, const Vector3& Scale)
{
	TransformToConfigure.Position = Position;
	TransformToConfigure.Rotation = Quaternion(EulerDegrees);
	TransformToConfigure.Scale = Scale;
	TransformToConfigure.Update();
}

TEST_CASE(Core, TransformConventions)
{
	Transform LocalTransform;
	ConfigureTransform(LocalTransform, Vector3(3.0f, -2.0f, 5.0f), Vector3(10.0f, 35.0f, -20.0f), Vector3(2.0f, 0.5f, 1.5f));

	Matrix ExpectedLocal(1.0f);
	ExpectedLocal.Scale(Vector3(2.0f, 0.5f, 1.5f));
	ExpectedLocal = Quaternion(Vector3(10.0f, 35.0f, -20.0f)).ToMatrix() * ExpectedLocal;
	ExpectedLocal.Translate(Vector3(3.0f, -2.0f, 5.0f));
	CHECK_MSG(NearlyEqual(LocalTransform.GetMatrix(), ExpectedLocal), "local transform should be T * R * S for column-vector use");

	const Vector3 LocalPoint(0.25f, -0.4f, 0.75f);
	const Vector3 WorldPoint = TransformPoint(LocalTransform.GetMatrix(), LocalPoint);
	const Vector3 RoundTripLocalPoint = TransformPoint(LocalTransform.GetWorldToLocalMatrix(), WorldPoint);
	CHECK_MSG(NearlyEqual(RoundTripLocalPoint, LocalPoint), "world-to-local matrix should invert local transform");

	AThing ParentThing;
	AThing ChildThing;
	ConfigureTransform(ParentThing.Trans, Vector3(1.0f, 2.0f, -3.0f), Vector3(0.0f, 45.0f, 0.0f), Vector3(1.25f, 0.75f, 1.5f));
	ConfigureTransform(ChildThing.Trans, Vector3(-0.5f, 0.25f, 2.0f), Vector3(15.0f, -30.0f, 5.0f), Vector3(0.5f, 2.0f, 1.0f));
	ChildThing.Parent = &ParentThing;
	ParentThing.Children.push_back(&ChildThing);
	ParentThing.bTransformDirty = true;
	ChildThing.bTransformDirty = true;

	const Matrix ExpectedChildWorld = ParentThing.Trans.GetMatrix() * ChildThing.Trans.GetMatrix();
	CHECK_MSG(NearlyEqual(ChildThing.GetWorldTransform().GetMatrix(), ExpectedChildWorld), "child world transform should be parent world * child local");

	Transform DesiredWorldTransform;
	ConfigureTransform(DesiredWorldTransform, Vector3(4.0f, 1.0f, -2.0f), Vector3(-5.0f, 20.0f, 10.0f), Vector3(1.0f, 0.75f, 1.5f));
	ChildThing.SetWorldTransform(DesiredWorldTransform);
	CHECK_MSG(NearlyEqual(ChildThing.GetWorldTransform().GetMatrix(), DesiredWorldTransform.GetMatrix()), "SetWorldTransform should preserve exact world matrix under a non-uniform rotated parent");

	// Stack things: unlink before they are destroyed.
	ChildThing.Parent = nullptr;
	ParentThing.Children.clear();
}

///////////////////////////////////////////////////////////////////////////////////////////////////
// Volumes

static void CheckVolumeContainment(const char* CaseName, const Transform& ParentLocalTransform, const Transform& VolumeLocalTransform, bool bUseParent)
{
	AThing ParentThing;
	AVolume Volume;

	ParentThing.Name = std::string(CaseName) + "_Parent";
	ParentThing.Trans = ParentLocalTransform;
	ParentThing.Trans.Update();
	ParentThing.bTransformDirty = true;

	Volume.Name = std::string(CaseName) + "_Volume";
	Volume.Trans = VolumeLocalTransform;
	Volume.Trans.Update();
	Volume.bTransformDirty = true;

	Matrix ExpectedWorldMatrix = Volume.Trans.GetMatrix();
	if (bUseParent)
	{
		Volume.Parent = &ParentThing;
		ParentThing.Children.push_back(&Volume);
		ExpectedWorldMatrix = ParentThing.Trans.GetMatrix() * Volume.Trans.GetMatrix();
	}

	const std::string Case(CaseName);
	CHECK_MSG(NearlyEqual(Volume.GetWorldTransform().GetMatrix(), ExpectedWorldMatrix), Case + ": volume world matrix should match parent * local");
	CHECK_MSG(NearlyEqual(Volume.GetWorldTransform().Position, TransformPoint(ExpectedWorldMatrix, Vector3(0.0f))), Case + ": volume world position should match expected center");

	// Unit box in local space: half extent 0.5 on each axis.
	CHECK_MSG(Volume.ContainsPoint(TransformPoint(ExpectedWorldMatrix, Vector3(0.0f, 0.0f, 0.0f))), Case + ": center should be inside");
	CHECK_MSG(Volume.ContainsPoint(TransformPoint(ExpectedWorldMatrix, Vector3(0.49f, 0.0f, 0.0f))), Case + ": local +X inside point should be inside");
	CHECK_MSG(Volume.ContainsPoint(TransformPoint(ExpectedWorldMatrix, Vector3(-0.49f, 0.0f, 0.0f))), Case + ": local -X inside point should be inside");
	CHECK_MSG(Volume.ContainsPoint(TransformPoint(ExpectedWorldMatrix, Vector3(0.0f, 0.0f, 0.49f))), Case + ": local +Z inside point should be inside");
	CHECK_MSG(!Volume.ContainsPoint(TransformPoint(ExpectedWorldMatrix, Vector3(0.55f, 0.0f, 0.0f))), Case + ": local +X outside point should be outside");
	CHECK_MSG(!Volume.ContainsPoint(TransformPoint(ExpectedWorldMatrix, Vector3(0.0f, 0.0f, 0.55f))), Case + ": local +Z outside point should be outside");

	Volume.Parent = nullptr;
	ParentThing.Children.clear();
}

TEST_CASE(Core, VolumeContainmentUnderParentTransforms)
{
	Transform IdentityParent;
	ConfigureTransform(IdentityParent, Vector3(0.0f), Vector3(0.0f), Vector3(1.0f));

	Transform LocalVolume;
	ConfigureTransform(LocalVolume, Vector3(0.0f), Vector3(0.0f), Vector3(2.0f, 1.0f, 0.5f));
	CheckVolumeContainment("NoParent_NonUniformVolume", IdentityParent, LocalVolume, false);

	Transform MovedParent;
	ConfigureTransform(MovedParent, Vector3(3.0f, 0.0f, -2.0f), Vector3(0.0f), Vector3(1.0f));
	ConfigureTransform(LocalVolume, Vector3(1.25f, 0.0f, 0.75f), Vector3(0.0f), Vector3(2.0f, 1.0f, 0.5f));
	CheckVolumeContainment("MovedParent_OffsetVolume", MovedParent, LocalVolume, true);

	Transform RotatedParent45;
	ConfigureTransform(RotatedParent45, Vector3(3.0f, 0.0f, -2.0f), Vector3(0.0f, 45.0f, 0.0f), Vector3(1.0f));
	ConfigureTransform(LocalVolume, Vector3(1.25f, 0.0f, 0.75f), Vector3(0.0f), Vector3(2.0f, 1.0f, 0.5f));
	CheckVolumeContainment("ParentYaw45_OffsetVolume", RotatedParent45, LocalVolume, true);

	Transform RotatedParent45ChildRotated;
	ConfigureTransform(RotatedParent45ChildRotated, Vector3(-4.0f, 0.0f, 2.0f), Vector3(0.0f, 45.0f, 0.0f), Vector3(1.0f));
	ConfigureTransform(LocalVolume, Vector3(0.5f, 0.0f, -1.5f), Vector3(0.0f, -25.0f, 0.0f), Vector3(1.5f, 1.0f, 0.35f));
	CheckVolumeContainment("ParentYaw45_ChildYawMinus25_NarrowVolume", RotatedParent45ChildRotated, LocalVolume, true);

	Transform RotatedScaledParent;
	ConfigureTransform(RotatedScaledParent, Vector3(1.0f, 0.0f, 2.0f), Vector3(0.0f, 45.0f, 0.0f), Vector3(1.25f, 1.0f, 0.75f));
	ConfigureTransform(LocalVolume, Vector3(0.25f, 0.0f, 1.0f), Vector3(0.0f), Vector3(1.0f, 2.0f, 0.4f));
	CheckVolumeContainment("ParentYaw45_NonUniformParent_UnrotatedChild", RotatedScaledParent, LocalVolume, true);

	ConfigureTransform(LocalVolume, Vector3(0.25f, 0.0f, 1.0f), Vector3(0.0f, 15.0f, 0.0f), Vector3(1.0f, 2.0f, 0.4f));
	CheckVolumeContainment("ParentYaw45_NonUniformParent_ChildYaw15", RotatedScaledParent, LocalVolume, true);
}

///////////////////////////////////////////////////////////////////////////////////////////////////
// Log

// Messages from other threads reach the buffer when the main thread next reads it
TEST_CASE(Core, LogFromWorkerThreads)
{
	const size_t Before = Log::GetData().size();
	std::vector<std::thread> Workers;
	for (int Worker = 0; Worker < 4; Worker++)
		Workers.emplace_back([Worker]() { for (int i = 0; i < 50; i++) Log::Message("log test worker %d message %d", Worker, i); });
	for (std::thread& Worker : Workers)
		Worker.join();

	const std::vector<Log::Msg>& Messages = Log::GetData();
	CHECK_MSG(Messages.size() == Before + 200, "every worker message arrives");
	CHECK(Messages.back().text.starts_with("log test worker") && Messages.back().type == Log::Type_Message);
}

///////////////////////////////////////////////////////////////////////////////////////////////////
// Console

static ConsoleVariable<int>   GTestConsoleInt("test.ConsoleInt", "A console test variable", 3);
static ConsoleVariable<bool>  GTestConsoleBool("test.ConsoleBool", "A console test variable", true);
static ConsoleVariable<float> GTestConsoleFloat("test.ConsoleFloat", "A console test variable", 0.5f);

static const Log::Msg& LastLogMessage()
{
	return Log::GetData().back();
}

// "name value" sets a variable as its type reads it; a bad value leaves it and fails
TEST_CASE(Core, ConsoleSetsVariables)
{
	REQUIRE(ConsoleVariableSystem::Execute("test.consoleint 5"));
	CHECK(GTestConsoleInt.GetValue() == 5);
	CHECK(LastLogMessage().text == "test.ConsoleInt = 5");

	const size_t Before = Log::GetData().size();
	CHECK(!ConsoleVariableSystem::Execute("test.ConsoleInt five"));
	CHECK(GTestConsoleInt.GetValue() == 5);
	CHECK(LastLogMessage().type == Log::Type_Error);
	REQUIRE(Log::GetData().size() >= Before + 2);
	CHECK_MSG(Log::GetData()[Before].type == Log::Type_Command && Log::GetData()[Before].text == "test.ConsoleInt five", "the line is echoed first");

	CHECK(ConsoleVariableSystem::Execute("test.ConsoleBool off"));
	CHECK(GTestConsoleBool.GetValue() == false);
	CHECK(ConsoleVariableSystem::Execute("test.ConsoleFloat 0.25"));
	CHECK(GTestConsoleFloat.GetValue() == 0.25f);

	CHECK(ConsoleVariableSystem::Execute("test.ConsoleInt"));
	CHECK(LastLogMessage().text == "test.ConsoleInt = 5 (default 3)");
	CHECK(!ConsoleVariableSystem::Execute("test.NoSuchVariable 1"));

	ConsoleVariableSystem::Execute("test.ConsoleInt 3");
	ConsoleVariableSystem::Execute("test.ConsoleBool 1");
	ConsoleVariableSystem::Execute("test.ConsoleFloat 0.5");
}

// Names starting with the text come first, then those containing it; variables carry their values
TEST_CASE(Core, ConsoleCompletions)
{
	ConsoleCommand Command("consoletestcmd", "A console test command", [](std::span<const std::string>) {});

	const auto Matches = ConsoleVariableSystem::GetCompletions("consoletest");
	REQUIRE(!Matches.empty());
	CHECK(Matches[0].Name == "consoletestcmd" && Matches[0].bCommand);

	const auto Contains = ConsoleVariableSystem::GetCompletions("CONSOLEINT");
	REQUIRE(Contains.size() == 1);
	CHECK(Contains[0].Name == "test.ConsoleInt" && Contains[0].Type == "int" && Contains[0].Value == "3" && !Contains[0].bChanged);

	ConsoleVariableSystem::Execute("test.ConsoleInt 7");
	const auto Changed = ConsoleVariableSystem::FindEntry("test.consoleint");
	REQUIRE(Changed.has_value());
	CHECK(Changed->Value == "7" && Changed->Default == "3" && Changed->bChanged);
	ConsoleVariableSystem::Execute("test.ConsoleInt 3");

	const auto Prefix = ConsoleVariableSystem::GetCompletions("test.console");
	REQUIRE(Prefix.size() >= 3);
	CHECK_MSG(Prefix[0].Name == "test.ConsoleBool" && Prefix[1].Name == "test.ConsoleFloat" && Prefix[2].Name == "test.ConsoleInt", "alphabetical");
	CHECK(ConsoleVariableSystem::GetCompletions("").size() >= Prefix.size());
}

// Commands exist while their object does, get their words (quotes keep spaces), and cannot take a taken name
TEST_CASE(Core, ConsoleCommands)
{
	std::vector<std::string> Received;
	{
		ConsoleCommand Command("consoletestargs", "A console test command", [&Received](std::span<const std::string> Args)
		{
			Received.assign(Args.begin(), Args.end());
		});
		CHECK(ConsoleVariableSystem::Execute("ConsoleTestArgs one  \"two words\" three"));
		REQUIRE(Received.size() == 3);
		CHECK(Received[0] == "one" && Received[1] == "two words" && Received[2] == "three");
	}
	CHECK_MSG(!ConsoleVariableSystem::Execute("consoletestargs"), "gone with its object");

	bool bRan = false;
	ConsoleCommand Taken("test.ConsoleInt", "Takes a variable's name", [&bRan](std::span<const std::string>) { bRan = true; });
	CHECK(LastLogMessage().type == Log::Type_Error);
	ConsoleVariableSystem::Execute("test.ConsoleInt");
	CHECK_MSG(!bRan, "the variable keeps the name");

	CHECK(ConsoleVariableSystem::FindEntry("help").has_value());
}

// What a crash report has: functions by name. Other users of DbgHelp in the process (profilers) can break it
TEST_CASE(Core, StacktraceNamesFunctions)
{
	const size_t First = Log::GetData().size();
	WriteStacktraceToLog();
	const std::vector<Log::Msg>& Messages = Log::GetData();
	CHECK(std::any_of(Messages.begin() + First, Messages.end(), [](const Log::Msg& Message) { return Message.text.find(" main ") != std::string::npos; }));
}
