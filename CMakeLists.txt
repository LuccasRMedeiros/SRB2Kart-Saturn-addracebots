cmake_minimum_required(VERSION 3.5)
# DO NOT CHANGE THIS SRB2 STRING! Some variable names depend on this string.
# Version change is fine.
project(SRB2
	VERSION 1.6
	LANGUAGES C)

# CMake generates Makefiles in the build directory and in its src and assets subdirectories.
# None of those may be a source directory, or the real Makefiles would be overwritten.
if(EXISTS "${PROJECT_BINARY_DIR}/CMakeLists.txt"
	OR EXISTS "${PROJECT_BINARY_DIR}/src/CMakeLists.txt"
	OR EXISTS "${PROJECT_BINARY_DIR}/assets/CMakeLists.txt")
	message(FATAL_ERROR "In-source builds will bring you a world of pain. Please make a separate directory to invoke CMake from.")
endif()

# Set up CMAKE path
set(CMAKE_MODULE_PATH ${CMAKE_MODULE_PATH} "${CMAKE_SOURCE_DIR}/cmake/Modules/")

### Useful functions

# Prepend sources with current source directory
function(prepend_sources SOURCE_FILES)
	foreach(SOURCE_FILE ${${SOURCE_FILES}})
		set(MODIFIED ${MODIFIED} ${CMAKE_CURRENT_SOURCE_DIR}/${SOURCE_FILE})
	endforeach()
	set(${SOURCE_FILES} ${MODIFIED} PARENT_SCOPE)
endfunction()

# Macro to add OSX framework
macro(add_framework fwname appname)
	find_library(FRAMEWORK_${fwname}
	NAMES ${fwname}
	PATHS ${CMAKE_OSX_SYSROOT}/System/Library
		${CMAKE_OSX_SYSROOT}/Library
		/System/Library
		/Library
	ATH_SUFFIXES Frameworks
	NO_DEFAULT_PATH)
    if( ${FRAMEWORK_${fwname}} STREQUAL FRAMEWORK_${fwname}-NOTFOUND)
        MESSAGE(ERROR ": Framework ${fwname} not found")
    else()
        TARGET_LINK_LIBRARIES(${appname} PRIVATE "${FRAMEWORK_${fwname}}/${fwname}")
        MESSAGE(STATUS "Framework ${fwname} found at ${FRAMEWORK_${fwname}}")
    endif()
endmacro()

# Macro to copy Windows DLLs to Debug/Release folder for easy debugging
# Note: this is general purpose, we could copy anything. Just using for DLLs on MSVC though
macro(copy_files_to_build_dir target dlllist_var)
	if(MSVC)
		# http://stackoverflow.com/a/26983405/3064195
		foreach(dlllist_item ${${dlllist_var}})
			get_filename_component(dllname ${dlllist_item} NAME)
			add_custom_command(TARGET ${target} POST_BUILD
				COMMAND ${CMAKE_COMMAND} -E copy_if_different
				${dlllist_item}
				$<TARGET_FILE_DIR:${target}>/${dllname}
			)
		endforeach()
	endif()
endmacro()

# Optimized build unless asked otherwise, like the Makefile
if(NOT CMAKE_CONFIGURATION_TYPES AND NOT CMAKE_BUILD_TYPE)
	set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type: Release, Debug, RelWithDebInfo or MinSizeRel" FORCE)
endif()

# bitness check
set(SRB2_SYSTEM_BITS 0)
if(CMAKE_SIZEOF_VOID_P EQUAL 8)
	message(STATUS "Target is 64-bit")
	set(SRB2_SYSTEM_BITS 64)
endif()
if(CMAKE_SIZEOF_VOID_P EQUAL 4)
	message(STATUS "Target is 32-bit")
	set(SRB2_SYSTEM_BITS 32)
endif()
if(${SRB2_SYSTEM_BITS} EQUAL 0)
	message(STATUS "Target bitness is unknown")
endif()

# OS macros
if (UNIX)
	add_definitions(-DUNIXCOMMON)
endif()

if(${CMAKE_SYSTEM} MATCHES "Linux")
	add_definitions(-DLINUX)
	if(${SRB2_SYSTEM_BITS} EQUAL 64)
		add_definitions(-DLINUX64)
	endif()
endif()

if(${CMAKE_SYSTEM} MATCHES "Darwin")
	add_definitions(-DMACOSX)
endif()

# Use the same bin/<platform>/<config> layout and EXE names as the Makefile,
# but inside the build directory so that Make's binaries aren't overwritten.
set(SRB2_BIN_DIR "${CMAKE_BINARY_DIR}/bin")
set(SRB2_DEFAULT_EXE_NAME srb2kart)

if(UNIX)
	set(SRB2_DEFAULT_EXE_NAME lsdl2srb2kart)
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
	if(SRB2_SYSTEM_BITS EQUAL 64)
		set(SRB2_BIN_DIR "${SRB2_BIN_DIR}/Linux64")
	else()
		set(SRB2_BIN_DIR "${SRB2_BIN_DIR}/Linux")
	endif()
elseif(CMAKE_SYSTEM_NAME STREQUAL "FreeBSD")
	set(SRB2_BIN_DIR "${SRB2_BIN_DIR}/FreeBSD")
elseif(MINGW)
	set(SRB2_DEFAULT_EXE_NAME srb2kart-saturn)
	if(SRB2_SYSTEM_BITS EQUAL 64)
		set(SRB2_BIN_DIR "${SRB2_BIN_DIR}/Mingw64")
	else()
		set(SRB2_BIN_DIR "${SRB2_BIN_DIR}/Mingw")
	endif()
endif()

# Multi-config generators append the config by themselves
if(CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
	set(SRB2_BIN_DIR "${SRB2_BIN_DIR}/${CMAKE_BUILD_TYPE}")
endif()

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${SRB2_BIN_DIR}")
set(CMAKE_PDB_OUTPUT_DIRECTORY "${SRB2_BIN_DIR}")

# Set EXE names so the assets CMakeLists can refer to its target
set(SRB2_SDL2_EXE_NAME ${SRB2_DEFAULT_EXE_NAME} CACHE STRING "Executable binary output name")
set(SRB2_WIN_EXE_NAME srb2kartdd CACHE STRING "Executable binary output name for DirectDraw build")

include_directories(${CMAKE_CURRENT_BINARY_DIR}/src)

add_subdirectory(src)
add_subdirectory(assets)


## comprevision.h generation
# This runs on every build, as the commit can change without CMake being run again.
# The header is only rewritten when the branch, commit or sources differ.
set(GIT_EXECUTABLE "git" CACHE FILEPATH "Path to git binary")
add_custom_target(SRB2Revision
	COMMAND ${CMAKE_COMMAND}
		"-DGIT_EXECUTABLE=${GIT_EXECUTABLE}"
		"-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
		"-DOUTPUT_FILE=${CMAKE_CURRENT_BINARY_DIR}/src/comprevision.h"
		-P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/GenerateRevision.cmake"
	BYPRODUCTS "${CMAKE_CURRENT_BINARY_DIR}/src/comprevision.h"
	COMMENT "Checking Git revision"
	VERBATIM
)
if(TARGET SRB2SDL2) # not created when SDL2 is missing
	add_dependencies(SRB2SDL2 SRB2Revision)
endif()

## config.h generation
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/src/config.h.in ${CMAKE_CURRENT_BINARY_DIR}/src/config.h)

##### PACKAGE CONFIGURATION #####

if(${CMAKE_SYSTEM} MATCHES "Windows")
	set(CPACK_GENERATOR "ZIP")
endif()
if(${CMAKE_SYSTEM} MATCHES "Linux")
	set(CPACK_GENERATOR "TGZ")
endif()
if(${CMAKE_SYSTEM} MATCHES "Darwin")
	set(CPACK_GENERATOR "DragNDrop")
endif()

set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "Sonic Robo Blast 2 Kart" CACHE STRING "Program name for display purposes")
set(CPACK_PACKAGE_VENDOR "Kart Krew" CACHE STRING "Vendor name for display purposes")
#set(CPACK_PACKAGE_DESCRIPTION_FILE )
set(CPACK_RESOURCE_FILE_LICENSE "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE")
set(CPACK_PACKAGE_VERSION_MAJOR ${SRB2_VERSION_MAJOR})
set(CPACK_PACKAGE_VERSION_MINOR ${SRB2_VERSION_MINOR})
set(CPACK_PACKAGE_VERSION_PATCH ${SRB2_VERSION_PATCH})
set(CPACK_PACKAGE_INSTALL_DIRECTORY "CMake ${CMAKE_VERSION_MAJOR}.${CMAKE_VERSION_MINOR}")
include(CPack)
