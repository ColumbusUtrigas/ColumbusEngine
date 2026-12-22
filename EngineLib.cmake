# define shader-related variables
if (LINUX)
	set(DXC_PATH "${CMAKE_CURRENT_SOURCE_DIR}/Lib/dxc/linux/bin/dxc")
elseif (WIN32)
	set(DXC_PATH "${CMAKE_CURRENT_SOURCE_DIR}/Lib/dxc/windows/bin/x64/dxc.exe")
endif()
set(SPIRV_OUTPUT_DIR "${BINARIES_DIR}/PrecompiledShaders/")

include(CommonFunctions.cmake)

# platfrom stuff
if (UNIX AND NOT APPLE)
	set(LINUX TRUE)
endif()

set(TARGET ColumbusEngine)

########## COLUMBUS ENGINE ############
add_compile_options(/MP) # enables multithreaded compilation
add_library(${TARGET} STATIC)
set_target_properties(${TARGET} PROPERTIES
	CXX_STANDARD 20
	CXX_STANDARD_REQUIRED YES
	CXX_EXTENSIONS NO
)
set_target_properties(ColumbusEngine PROPERTIES FOLDER "Engine")

target_compile_definitions(${TARGET} PUBLIC
	COLUMBUS_CMAKE_COMMAND="${CMAKE_COMMAND}"
	COLUMBUS_CMAKE_BINARY_DIR="${CMAKE_BINARY_DIR}"
	COLUMBUS_CMAKE_BUILD_CONFIG="$<CONFIG>"
)

# Games and editors: Windows opens no console for them. They log to EngineLog.txt and the editor's log
# panel, and still print when their output is redirected or for --cli (Log::AttachTerminal). They have a
# plain main(), hence the entry point.
function(target_no_console TO_TARGET)
    set_target_properties(${TO_TARGET} PROPERTIES WIN32_EXECUTABLE ON)
    if(MSVC)
        target_link_options(${TO_TARGET} PRIVATE /ENTRY:mainCRTStartup)
    endif()
endfunction()

function(target_include_engine_directories TO_TARGET)
    target_include_directories(${TO_TARGET} PUBLIC ./)
    target_include_directories(${TO_TARGET} PUBLIC ./Lib/)
    target_include_directories(${TO_TARGET} PUBLIC ./Lib/json/single_include/nlohmann/)
    target_include_directories(${TO_TARGET} PUBLIC ./Lib/MiniMP3)
    target_include_directories(${TO_TARGET} PUBLIC SYSTEM ./Lib/STB/)
    target_include_directories(${TO_TARGET} PUBLIC ./Lib/ZSTD/Include/)
    target_include_directories(${TO_TARGET} PUBLIC ./Lib/bullet3/src)
    target_include_directories(${TO_TARGET} PUBLIC ./Lib/GLM)

    if(WIN32)
        target_include_directories(${TO_TARGET} PUBLIC ./Lib/LibTIFF/Include)
        target_include_directories(${TO_TARGET} PUBLIC ./Lib/WinPixEventRuntime/Include)

        target_include_directories(${TO_TARGET} PUBLIC $ENV{VULKAN_SDK}/Include)
    endif()
endfunction()

target_include_engine_directories(${TARGET})
add_dir_to_target(${TARGET} Audio)
add_dir_to_target(${TARGET} Animation)
add_dir_to_target_recurse(${TARGET} Common)
add_dir_to_target(${TARGET} Core)
if(LINUX)
	add_dir_to_target(${TARGET} Core/Linux)
elseif(WIN32)
	add_dir_to_target(${TARGET} Core/Windows)
endif()

add_dir_to_target(${TARGET} Graphics)
add_dir_to_target(${TARGET} Graphics/Vulkan)
add_dir_to_target_recurse(${TARGET} Graphics/Particles)
add_dir_to_target_recurse(${TARGET} Graphics/RenderPasses)
add_dir_to_target(${TARGET} Graphics/Core)

add_dir_to_target(${TARGET} Game)
add_dir_to_target(${TARGET} Input)
add_dir_to_target(${TARGET} Math)
add_dir_to_target(${TARGET} Physics)
add_dir_to_target(${TARGET} Profiling)
add_dir_to_target(${TARGET} Scene)
add_dir_to_target(${TARGET} System)
add_dir_to_target(${TARGET} UI)

# Engine resources compiled into the library: UI fonts and icons (Resources/Licenses lists their licences).
file(GLOB_RECURSE ENGINE_RESOURCE_FILES CONFIGURE_DEPENDS RELATIVE "${CMAKE_CURRENT_SOURCE_DIR}/Resources"
	"${CMAKE_CURRENT_SOURCE_DIR}/Resources/Fonts/*.ttf"
	"${CMAKE_CURRENT_SOURCE_DIR}/Resources/Icons/*.svg")
embed_files(${TARGET} EngineFiles "${CMAKE_CURRENT_SOURCE_DIR}/Resources" ${ENGINE_RESOURCE_FILES})

if (LINUX)
	target_compile_options(${TARGET} PUBLIC -O0 -g)

	# target_compile_options(${TARGET} PUBLIC -fsanitize=address)
	# target_link_libraries(${TARGET} asan)

	target_link_libraries(${TARGET} png tiff jpeg
		${BULLET_LIB} pthread zstd vulkan)
	target_link_libraries(${TARGET} unwind dw)
elseif(WIN32)
	target_link_directories(${TARGET} PUBLIC
		./Lib/ZSTD/lib
		./Lib/LibTIFF/lib/x64
		./Lib/WinPixEVentRuntime/bin/x64
		$ENV{VULKAN_SDK}/Lib
	)
	target_link_libraries(${TARGET} zstd tiff bullet WinPixEventRuntime)
	target_link_libraries(${TARGET} vulkan-1)
endif()

target_link_libraries(${TARGET} SDL3::SDL3) # public: games and the editor use its headers
target_link_libraries(${TARGET} bc7enc)
target_link_libraries(${TARGET} vorbis)
target_link_libraries(${TARGET} CMP_Compressonator)
target_link_libraries(${TARGET} nfd)
target_link_libraries(${TARGET} imgui)
target_link_libraries(${TARGET} implot)
target_link_libraries(${TARGET} xatlas)
target_link_libraries(${TARGET} meshoptimizer)
target_link_libraries(${TARGET} sqlite3)
target_link_libraries(${TARGET} spirv_reflect)
target_link_libraries(${TARGET} tracy) # its definitions reach the editor and the games
target_link_libraries(${TARGET} ShaderBytecode)
target_link_libraries(${TARGET} ffx_backend_vk_x64)
target_link_libraries(${TARGET} ffx_dof_x64)
target_link_libraries(${TARGET} ffx_blur_x64)
target_link_libraries(${TARGET} ffx_denoiser_x64)

add_subdirectory(Lib)
add_subdirectory(ShaderBytecode)
add_subdirectory(ShaderCompiler)

add_subdirectory(Shaders)
add_dependencies(Shaders ShaderCompiler)
# Deploy shaders for the active configuration whenever an engine consumer is built.
add_dependencies(ColumbusEngine Shaders)

########## COLUMBUS EDITOR ############
# The editor application as a library: shell and main loop, level and asset editors, panels and the
# --cli commands. A game's editor executable links it, registers its own workspaces and debug
# drawers, then calls RunEditorCLI / RunEditor (see Editor/EditorShell.h).
add_library(ColumbusEditor STATIC)
set_target_properties(ColumbusEditor PROPERTIES
	CXX_STANDARD 20
	CXX_STANDARD_REQUIRED YES
	CXX_EXTENSIONS NO
	FOLDER "Engine"
)
add_dir_to_target(ColumbusEditor Editor)
target_link_libraries(ColumbusEditor PUBLIC ColumbusEngine)
if (WIN32)
	target_link_libraries(ColumbusEditor PUBLIC dwmapi) # editor window frame
endif()
target_include_engine_directories(ColumbusEditor)

# Engine regression tests: one executable, one CTest test per suite (see Tests/TestFramework.h).
# Build and run everything with the RunEngineTests target, or build EngineTests and run
# `ctest -C <config> [-L cpu|gpu]` in the build directory.
add_executable(EngineTests EXCLUDE_FROM_ALL
    Tests/TestFramework.h
    Tests/TestMain.cpp
    Tests/CoreTests.cpp
    Tests/WorldTests.cpp
    Tests/RenderingTests.cpp
    Tests/RenderGraphTests.cpp
    Tests/EditorTests.cpp
    Tests/InputTests.cpp
    Tests/AudioTests.cpp
    Tests/AudioStreamTests.cpp
    Tests/AudioBench.cpp
    Tests/AsyncIOTests.cpp
    Tests/TaskTests.cpp
)
target_link_libraries(EngineTests PRIVATE ColumbusEditor)
target_include_engine_directories(EngineTests)
set_target_properties(EngineTests PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED YES FOLDER "Engine/Tests")

set(ENGINE_TEST_CPU_SUITES Core Rendering Editor Input Audio AsyncIO Tasks)
set(ENGINE_TEST_GPU_SUITES World RenderGraph EditorWorld)
foreach(Suite IN LISTS ENGINE_TEST_CPU_SUITES ENGINE_TEST_GPU_SUITES)
    add_test(NAME Engine.${Suite} COMMAND EngineTests --suite ${Suite} WORKING_DIRECTORY $<TARGET_FILE_DIR:EngineTests>)
    if(Suite IN_LIST ENGINE_TEST_GPU_SUITES)
        set_tests_properties(Engine.${Suite} PROPERTIES LABELS gpu)
    else()
        set_tests_properties(Engine.${Suite} PROPERTIES LABELS cpu)
    endif()
endforeach()

add_custom_target(RunEngineTests
    COMMAND ${CMAKE_CTEST_COMMAND} -C $<CONFIG> --output-on-failure -R "^Engine\\."
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
    DEPENDS EngineTests
    USES_TERMINAL
)
set_target_properties(RunEngineTests PROPERTIES FOLDER "Engine/Tests")
