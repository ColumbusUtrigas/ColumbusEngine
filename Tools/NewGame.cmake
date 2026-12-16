# Creates a new game project from Templates/Game: a game and its editor, building with this engine.
#
#   cmake -DNAME=<Name> [-DDEST=<folder>] [-DGIT=OFF] [-DCONFIGURE=OFF] -P <engine>/Tools/NewGame.cmake
#
# NAME       the game's class and programs (<Name>, <Name>Editor): a C++ identifier
# DEST       the folder the project folder goes in; default: next to the engine
# GIT        run git init in the new project (default ON, when git is found)
# CONFIGURE  generate its build files into <project>/ProjectFiles (default ON)
#
# Template files ending in .in have @NAME@ and @ENGINE_DIR@ (the engine, relative to the project)
# filled in and lose the .in; __NAME__ in a file name becomes the name. Everything else is copied.

cmake_minimum_required(VERSION 3.20)

if(NOT DEFINED NAME OR NAME STREQUAL "")
    message(FATAL_ERROR "Usage: cmake -DNAME=<Name> [-DDEST=<folder>] [-DGIT=OFF] [-DCONFIGURE=OFF] -P ${CMAKE_CURRENT_LIST_FILE}")
endif()
if(NOT NAME MATCHES "^[A-Za-z_][A-Za-z0-9_]*$")
    message(FATAL_ERROR "NAME must be a C++ identifier (letters, digits, _), got '${NAME}'")
endif()
if(NOT DEFINED GIT)
    set(GIT ON)
endif()
if(NOT DEFINED CONFIGURE)
    set(CONFIGURE ON)
endif()

get_filename_component(ENGINE_ROOT "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
if(NOT DEFINED DEST OR DEST STREQUAL "")
    get_filename_component(DEST "${ENGINE_ROOT}/.." ABSOLUTE)
else()
    get_filename_component(DEST "${DEST}" ABSOLUTE)
endif()

set(PROJECT_DIR "${DEST}/${NAME}")
set(TEMPLATE_DIR "${ENGINE_ROOT}/Templates/Game")
if(EXISTS "${PROJECT_DIR}")
    message(FATAL_ERROR "${PROJECT_DIR} already exists")
endif()

file(RELATIVE_PATH ENGINE_DIR "${PROJECT_DIR}" "${ENGINE_ROOT}")

file(GLOB_RECURSE TemplateFiles LIST_DIRECTORIES false RELATIVE "${TEMPLATE_DIR}" "${TEMPLATE_DIR}/*")
foreach(File IN LISTS TemplateFiles)
    string(REPLACE "__NAME__" "${NAME}" Target "${File}")
    if(Target MATCHES "\\.in$")
        string(REGEX REPLACE "\\.in$" "" Target "${Target}")
        configure_file("${TEMPLATE_DIR}/${File}" "${PROJECT_DIR}/${Target}" @ONLY)
    else()
        configure_file("${TEMPLATE_DIR}/${File}" "${PROJECT_DIR}/${Target}" COPYONLY)
    endif()
endforeach()
message(STATUS "Created ${PROJECT_DIR}")

if(GIT)
    find_program(GIT_EXECUTABLE git)
    if(GIT_EXECUTABLE)
        execute_process(COMMAND "${GIT_EXECUTABLE}" init --quiet WORKING_DIRECTORY "${PROJECT_DIR}" RESULT_VARIABLE GitResult)
        if(GitResult EQUAL 0)
            message(STATUS "git init: done")
        else()
            message(WARNING "git init failed (${GitResult})")
        endif()
    else()
        message(STATUS "git not found: no repository made")
    endif()
endif()

if(CONFIGURE)
    message(STATUS "Generating build files in ${PROJECT_DIR}/ProjectFiles ...")
    execute_process(COMMAND "${CMAKE_COMMAND}" -S "${PROJECT_DIR}" -B "${PROJECT_DIR}/ProjectFiles" RESULT_VARIABLE ConfigureResult)
    if(NOT ConfigureResult EQUAL 0)
        message(FATAL_ERROR "Generating build files failed (${ConfigureResult}). The project is in ${PROJECT_DIR}: fix and run cmake -S . -B ProjectFiles there.")
    endif()
endif()

message("
${NAME} is ready in ${PROJECT_DIR}

  Build:   cmake --build \"${PROJECT_DIR}/ProjectFiles\" --config Debug --target ${NAME}Editor ${NAME}
  Editor:  ${PROJECT_DIR}/Binaries/Debug/${NAME}Editor     (opens Levels/Main.clvl; Play with Alt+P)
  Game:    ${PROJECT_DIR}/Binaries/Debug/${NAME}

  The game is Source/${NAME}.h/.cpp; the start level is set in Project.json.
")
