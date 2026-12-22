# exported libraries:
# - bc7enc
# - CMP_Compressonator
# - spirv_reflect
# - imgui
# - implot
# - xatlas
# - meshoptimizer
# - nfd
# - bullet
# - sqlite3
# - vorbis
# - tracy

########## SPIRV-REFLECT ############
file(GLOB SPIRV_REFLECT_SRC
	SPIRV-Reflect/spirv_reflect.h
	SPIRV-Reflect/spirv_reflect.c)

add_library(spirv_reflect STATIC ${SPIRV_REFLECT_SRC})
target_include_directories(spirv_reflect PUBLIC ./SPIRV-Reflect)
set_target_properties(spirv_reflect PROPERTIES FOLDER "Lib")

########## SDL3 ##########
# Built from source (Lib/SDL3, an SDL release without its docs, tests and platform projects), as a
# static library: windows, events, input devices, haptics and audio.
set(SDL_SHARED OFF CACHE BOOL "" FORCE)
set(SDL_STATIC ON CACHE BOOL "" FORCE)
set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
set(SDL_TESTS OFF CACHE BOOL "" FORCE)
set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
set(SDL_INSTALL OFF CACHE BOOL "" FORCE)
add_subdirectory(SDL3 EXCLUDE_FROM_ALL)
set_target_properties(SDL3-static PROPERTIES FOLDER "Lib")

########## IMGUI SDL3 VK ##########
file(GLOB IMGUI_SRC
	imgui/imgui.h
	imgui/*.cpp
	imgui/misc/cpp/*.cpp
	imgui/backends/imgui_impl_sdl3.cpp
	imgui/backends/imgui_impl_vulkan.cpp
	ImGuizmo/src/ImGuizmo.cpp)

add_library(imgui STATIC ${IMGUI_SRC})
target_include_directories(imgui PUBLIC imgui)
set_target_properties(imgui PROPERTIES FOLDER "Lib")

target_link_libraries(imgui PUBLIC SDL3::SDL3)
if(WIN32)
	target_include_directories(imgui PUBLIC $ENV{VULKAN_SDK}/Include)
endif()

########## IMPLOT ##########
file(GLOB IMPLOT_SRC
	implot/implot.h
	implot/implot_internal.h
	implot/implot.cpp
	implot/implot_items.cpp
)
add_library(implot STATIC ${IMPLOT_SRC})
target_include_directories(implot PUBLIC imgui)
target_link_libraries(implot imgui)
set_target_properties(implot PROPERTIES FOLDER "Lib")

########## XATLAS ##########
file(GLOB XATLAS_SRC xatlas/xatlas.h xatlas/xatlas.cpp)
add_library(xatlas STATIC ${XATLAS_SRC})
set_target_properties(xatlas PROPERTIES FOLDER "Lib")

########## MESHOPTIMIZER ##########
file(GLOB MESHOPTIMIZER_SRC meshoptimizer/*.h meshoptimizer/*.cpp)
add_library(meshoptimizer STATIC ${MESHOPTIMIZER_SRC})
set_target_properties(meshoptimizer PROPERTIES FOLDER "Lib")

########## TRACY ##########
# The client of the Tracy profiler (Lib/Tracy, a release's public folder). It waits, idle, for the
# viewer of the same version, tracy-profiler.exe, and only listens on this machine. Markers are in
# Profiling/Profiling.h. Turn it off for builds that are given to players.
option(COLUMBUS_TRACY "Build with the Tracy profiler client" ON)
if(COLUMBUS_TRACY)
	add_library(tracy STATIC Tracy/public/TracyClient.cpp)
	target_include_directories(tracy PUBLIC Tracy/public)
	target_compile_definitions(tracy PUBLIC
		TRACY_ENABLE
		TRACY_ON_DEMAND         # nothing is recorded while no viewer is connected
		TRACY_ONLY_LOCALHOST
		TRACY_NO_CRASH_HANDLER  # the engine has its own
		TRACY_NO_CALLSTACK      # its symbols would take DbgHelp from the engine's crash stack traces
	)
	set_target_properties(tracy PROPERTIES FOLDER "Lib" CXX_STANDARD 20)
	if(WIN32)
		target_link_libraries(tracy PUBLIC ws2_32 advapi32 user32)
	endif()
else()
	add_library(tracy INTERFACE)
endif()

########## NFD ##########
if(LINUX)
	file(GLOB NFD_SRC
		nativefiledialog/src/nfd_gtk.c
		nativefiledialog/src/common.h
		nativefiledialog/src/nfd_common.h
		nativefiledialog/src/nfd_common.c)

	add_library(nfd STATIC ${NFD_SRC})
	find_package(PkgConfig REQUIRED)
	pkg_check_modules(GTK3 REQUIRED gtk+-3.0)

	target_include_directories(nfd PRIVATE nativefiledialog/src/include)
	target_include_directories(nfd PRIVATE ${GTK3_INCLUDE_DIRS})
	target_link_directories(nfd PRIVATE ${GTK3_LIBRARY_DIRS})
	target_link_libraries(nfd ${GTK3_LIBRARIES})
elseif(WIN32)
	file(GLOB NFD_SRC
		nativefiledialog/src/nfd_win.cpp
		nativefiledialog/src/common.h
		nativefiledialog/src/nfd_common.h
		nativefiledialog/src/nfd_common.c)
	add_library(nfd STATIC ${NFD_SRC})
	target_include_directories(nfd PRIVATE nativefiledialog/src/include)
	target_link_libraries(nfd comctl32)
endif()
set_target_properties(nfd PROPERTIES FOLDER "Lib")

########## SQLITE ##########
# Used by the editor and CLI for the asset index (Scene/AssetIndex.h); include as <sqlite/sqlite3.h>.
add_library(sqlite3 STATIC sqlite/sqlite3.c sqlite/sqlite3.h)
target_compile_definitions(sqlite3 PRIVATE
	SQLITE_DQS=0
	SQLITE_DEFAULT_MEMSTATUS=0
	SQLITE_DEFAULT_WAL_SYNCHRONOUS=1
	SQLITE_OMIT_DEPRECATED
	SQLITE_OMIT_LOAD_EXTENSION
	SQLITE_ENABLE_FTS5)
if(MSVC)
	target_compile_options(sqlite3 PRIVATE /W0)
endif()
if(LINUX)
	target_link_libraries(sqlite3 pthread)
endif()
set_target_properties(sqlite3 PROPERTIES FOLDER "Lib")

########## VORBIS ENCODER ##########
# libogg and libvorbis (BSD, xiph.org), for encoding sounds at import (Audio/SoundImport.cpp).
# Decoding is stb_vorbis. The game links nothing of it: only import code references it.
file(GLOB VORBIS_SRC
	Vorbis/ogg/src/*.c
	Vorbis/vorbis/lib/*.c
)
add_library(vorbis STATIC ${VORBIS_SRC})
target_include_directories(vorbis PUBLIC Vorbis/ogg/include Vorbis/vorbis/include)
target_include_directories(vorbis PRIVATE Vorbis/vorbis/lib)
if(MSVC)
	target_compile_options(vorbis PRIVATE /W0)
	target_compile_definitions(vorbis PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
set_target_properties(vorbis PROPERTIES FOLDER "Lib")

########## BC7ENC ##########
file(GLOB BC7ENC_SRC
	bc7enc/bc7decomp.cpp
	bc7enc/bc7decomp.h
	bc7enc/bc7enc.c
	bc7enc/bc7enc.h
	bc7enc/dds_defs.h
	bc7enc/rgbcx.h
	bc7enc/rgbcx_table4.h
	bc7enc/rgbcx_impl.cpp
)
add_library(bc7enc STATIC ${BC7ENC_SRC})
set_target_properties(bc7enc PROPERTIES FOLDER "Lib")

########## BULLET PHYSICS #############
dir_to_var_recurse(bullet3/src/BulletCollision BULLET_COLLISION_SRC)
dir_to_var_recurse(bullet3/src/BulletDynamics BULLET_DYNAMICS_SRC)
dir_to_var_recurse(bullet3/src/LinearMath BULLET_MATH_SRC)
set(BULLET_SRC ${BULLET_COLLISION_SRC} ${BULLET_DYNAMICS_SRC} ${BULLET_MATH_SRC})
add_library(bullet STATIC ${BULLET_SRC})
target_include_directories(bullet PRIVATE bullet3/src)
target_compile_definitions(bullet PRIVATE BT_THREADSAFE)
set(BULLET_LIB bullet)
set_target_properties(bullet PROPERTIES FOLDER "Lib")

#set(BUILD_BULLET2_DEMOS OFF CACHE BOOL "Bullet build 2 demos" FORCE)
#set(BUILD_BULLET3       OFF CACHE BOOL "Bullet build 3" FORCE)
#set(BUILD_CLSOCKET      OFF CACHE BOOL "Bullet build cl socket" FORCE)
#set(BUILD_CPU_DEMOS     OFF CACHE BOOL "Bullet build cpu demos" FORCE)
#set(BUILD_ENET          OFF CACHE BOOL "Bullet build  enet" FORCE)
#set(BUILD_EXTRAS        OFF CACHE BOOL "Bullet build extras" FORCE)
#set(BUILD_OPENGL3_DEMOS OFF CACHE BOOL "Bullet build opengl3 demos" FORCE)
#set(BUILD_UNIT_TESTS    OFF CACHE BOOL "Bullet build unit tests" FORCE)

#set(USE_DOUBLE_PRECISION                    OFF CACHE BOOL "Bullet use double precision" FORCE)
#set(USE_GRAPHICAL_BENCHMARK                 OFF CACHE BOOL "Bullet use Graphical Benchmark" FORCE)
#set(BUILD_SHARED_LIBS                       OFF CACHE BOOL "Bullet use shared libraries" FORCE)
#set(USE_SOFT_BODY_MULTI_BODY_DYNAMICS_WORLD ON  CACHE BOOL "Bullet use btSoftMultiBodyDynamicsWorld" FORCE)
#set(BULLET2_MULTITHREADING                  ON  CACHE BOOL "Bullet 2 multithread" FORCE)
#set(USE_GLUT                                OFF CACHE BOOL "Bullet use glut" FORCE)
#set(INSTALL_CMAKE_FILES                     OFF CACHE BOOL "Bullet install cmake files" FORCE)
#set(USE_MSVC_RUNTIME_LIBRARY_DLL            OFF CACHE BOOL "Bullet msvc runtime library dll" FORCE)

#set(CMAKE_DEBUG_POSTFIX          "" CACHE STRING "Bullet Adds a postfix for debug-built libraries.")
#set(CMAKE_MINSIZEREL_POSTFIX     "" CACHE STRING "Bullet Adds a postfix for MinsizeRelease-built libraries.")
#set(CMAKE_RELWITHDEBINFO_POSTFIX "" CACHE STRING "Bullet Adds a postfix for ReleaseWithDebug-built libraries.")

#add_subdirectory(bullet3)
#set_target_properties(BulletCollision PROPERTIES FOLDER Bullet)
#set_target_properties(BulletDynamics  PROPERTIES FOLDER Bullet)
#set_target_properties(LinearMath      PROPERTIES FOLDER Bullet)
#set_target_properties(Bullet3Common      PROPERTIES FOLDER Bullet)
#set_target_properties(BulletInverseDynamics      PROPERTIES FOLDER Bullet)
#set_target_properties(BulletSoftBody      PROPERTIES FOLDER Bullet)

### Compressonator
set(PROJECT_FOLDER_SDK_LIBS "Lib/Compressonator")
get_filename_component(PROJECT_SOURCE_DIR "./compressonator" ABSOLUTE)
add_subdirectory(compressonator/cmp_core/)
add_subdirectory(compressonator/cmp_compressonatorlib/)

### FidelityFX
set(FFX_API_BACKEND "VK_X64")
set(FFX_AUTO_COMPILE_SHADERS ON)
set(FFX_BLUR ON)
set(FFX_DOF ON)
set(FFX_DENOISER ON)
add_subdirectory_with_folder("Lib/FidelityFX" FidelityFX-SDK/sdk/)
