# Build-time script, see the SRB2Revision target
# Expects GIT_EXECUTABLE, SOURCE_DIR and OUTPUT_FILE

include("${CMAKE_CURRENT_LIST_DIR}/Modules/GitUtilities.cmake")

git_commit_summary(SRB2_COMP_REVISION "${SOURCE_DIR}")
git_current_branch(SRB2_COMP_BRANCH "${SOURCE_DIR}")

# Same fallbacks as comptime.sh
if("${SRB2_COMP_REVISION}" STREQUAL "")
	set(SRB2_COMP_REVISION "illegal")
	set(SRB2_COMP_BRANCH "Unknown")
elseif("${SRB2_COMP_BRANCH}" STREQUAL "")
	set(SRB2_COMP_BRANCH "HEAD") # detached
endif()

# comptime.c holds the build date, so it has to be recompiled when any source changes.
# comptime.h is left out, the Makefile rewrites it on every build.
file(GLOB_RECURSE sources "${SOURCE_DIR}/src/*.c" "${SOURCE_DIR}/src/*.h")
list(REMOVE_ITEM sources "${SOURCE_DIR}/src/comptime.h")
set(hashes "")
foreach(source ${sources})
	if(EXISTS "${source}") # editor lock files can be dangling links
		file(MD5 "${source}" hash)
		set(hashes "${hashes}${source}${hash}")
	endif()
endforeach()
string(MD5 SRB2_SOURCE_HASH "${hashes}")

# These end up in C strings. ESCAPE_QUOTES handles the quotes, but not backslashes.
string(REPLACE "\\" "\\\\" SRB2_COMP_REVISION "${SRB2_COMP_REVISION}")
configure_file("${SOURCE_DIR}/src/comprevision.h.in" "${OUTPUT_FILE}" @ONLY ESCAPE_QUOTES)
