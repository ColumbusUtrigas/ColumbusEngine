#pragma once

// Engine regression tests. Each TEST_CASE registers itself; EngineTests runs them by suite.
//
//   EngineTests                    run every suite except explicit ones
//   EngineTests --suite World      run one suite (repeatable)
//   EngineTests --filter Prefab    run cases whose "Suite.Case" name contains the text
//   EngineTests --list             list cases
//   EngineTests --keep-temp        keep the temporary directory for inspection
//
// No exceptions: REQUIRE reports and returns from the enclosing void function, CHECK reports and
// continues. Use CHECK where the rest of the function must still run, such as cleanup.

#include "Core/Core.h"

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace Columbus
{
	class DeviceVulkan;
	class InstanceVulkan;
	struct EngineWorld;
}

namespace Columbus::Testing
{

	using TestFn = void (*)();

	struct HTestCase
	{
		const char* Suite;
		const char* Name;
		TestFn      Fn;
		bool        bExplicit; // runs only when its suite or name is selected
	};

	std::vector<HTestCase>& GetTestCases();

	struct HTestRegistrar
	{
		HTestRegistrar(const char* Suite, const char* Name, TestFn Fn, bool bExplicit = false)
		{
			GetTestCases().push_back({ Suite, Name, Fn, bExplicit });
		}
	};

	void ReportFailure(const char* File, int Line, const char* Expression, const std::string& Message);

	// Directory of the test executable, which holds PrecompiledShaders. Also the working directory.
	const std::filesystem::path& GetExecutableDirectory();

	// Created for the run and removed afterwards unless --keep-temp is given.
	const std::filesystem::path& GetTempDirectory();

	// One Vulkan device shared by every GPU case, created on first use.
	SPtr<DeviceVulkan> GetDevice();
	InstanceVulkan&    GetInstance();

	// Runs at the end of the run in reverse order, before the device is destroyed.
	void AddShutdownCallback(std::function<void()> Callback);

	// One editor world, with a project whose data folder is in the temporary directory. Created on
	// first use and shared by every case that needs a world; cases clear it as they need.
	EngineWorld& GetTestWorld();

}

#define COLUMBUS_TEST_CONCAT_INNER(A, B) A##B
#define COLUMBUS_TEST_CONCAT(A, B) COLUMBUS_TEST_CONCAT_INNER(A, B)

#define COLUMBUS_TEST_CASE_IMPL(Suite, Name, bExplicit) \
	static void COLUMBUS_TEST_CONCAT(Test_##Suite##_, Name)(); \
	static ::Columbus::Testing::HTestRegistrar COLUMBUS_TEST_CONCAT(Registrar_##Suite##_, Name)(#Suite, #Name, &COLUMBUS_TEST_CONCAT(Test_##Suite##_, Name), bExplicit); \
	static void COLUMBUS_TEST_CONCAT(Test_##Suite##_, Name)()

#define TEST_CASE(Suite, Name)          COLUMBUS_TEST_CASE_IMPL(Suite, Name, false)
#define TEST_CASE_EXPLICIT(Suite, Name) COLUMBUS_TEST_CASE_IMPL(Suite, Name, true)

#define CHECK_MSG(Condition, Message) \
	do { if (!(Condition)) ::Columbus::Testing::ReportFailure(__FILE__, __LINE__, #Condition, (Message)); } while (0)

#define REQUIRE_MSG(Condition, Message) \
	do { if (!(Condition)) { ::Columbus::Testing::ReportFailure(__FILE__, __LINE__, #Condition, (Message)); return; } } while (0)

// For functions that return a value: reports and returns Value.
#define REQUIRE_OR_RETURN(Condition, Message, Value) \
	do { if (!(Condition)) { ::Columbus::Testing::ReportFailure(__FILE__, __LINE__, #Condition, (Message)); return Value; } } while (0)

#define CHECK(Condition)   CHECK_MSG(Condition, "")
#define REQUIRE(Condition) REQUIRE_MSG(Condition, "")
