# Script mode (cmake -P): deletes every file under DIR that is not listed in LIST_FILE (one absolute
# path per line), then any folder left empty. The Shaders target runs it so binaries of shaders
# that were renamed or deleted stop shipping.
#
# Inputs: DIR (the folder to prune), LIST_FILE (the files to keep).

file(STRINGS "${LIST_FILE}" Keep)
set(KeepNormalised "")
foreach(Path IN LISTS Keep)
	cmake_path(NORMAL_PATH Path OUTPUT_VARIABLE Normal)
	list(APPEND KeepNormalised "${Normal}")
endforeach()

file(GLOB_RECURSE Existing LIST_DIRECTORIES false "${DIR}/*")
foreach(Path IN LISTS Existing)
	cmake_path(NORMAL_PATH Path OUTPUT_VARIABLE Normal)
	if (NOT Normal IN_LIST KeepNormalised)
		message(STATUS "Removing stale ${Normal}")
		file(REMOVE "${Path}")
	endif()
endforeach()

# Deepest folders first, so parents emptied by their children go too.
file(GLOB_RECURSE Folders LIST_DIRECTORIES true "${DIR}/*")
list(REVERSE Folders)
foreach(Folder IN LISTS Folders)
	if (IS_DIRECTORY "${Folder}")
		file(GLOB Children "${Folder}/*")
		if (NOT Children)
			file(REMOVE_RECURSE "${Folder}")
		endif()
	endif()
endforeach()
