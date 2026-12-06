# Portable replacement for patches/apply.sh, used where /bin/sh is not available (Windows).
#
#   cmake -DGIT_EXECUTABLE=<git> -DPATCH_DIRS=<dir1>|<dir2> -P ApplyPatches.cmake
#
# Run in the source directory to patch. Patches from each directory are applied in name order with
# `git apply`; a patch that is already applied is skipped, so re-running the configure step is harmless.

if(NOT GIT_EXECUTABLE)
	find_program(GIT_EXECUTABLE git REQUIRED)
endif()

string(REPLACE "|" ";" _dirs "${PATCH_DIRS}")
foreach(_dir IN LISTS _dirs)
	file(GLOB _patches "${_dir}/*.patch")
	list(SORT _patches)
	foreach(_patch IN LISTS _patches)
		execute_process(
			COMMAND "${GIT_EXECUTABLE}" apply --reverse --check "${_patch}"
			RESULT_VARIABLE _already_applied
			OUTPUT_QUIET ERROR_QUIET)
		if(_already_applied EQUAL 0)
			message(STATUS "Patch already applied: ${_patch}")
			continue()
		endif()

		execute_process(
			COMMAND "${GIT_EXECUTABLE}" apply --whitespace=nowarn "${_patch}"
			RESULT_VARIABLE _result)
		if(NOT _result EQUAL 0)
			message(FATAL_ERROR "Failed to apply ${_patch}")
		endif()
		message(STATUS "Applied ${_patch}")
	endforeach()
endforeach()
