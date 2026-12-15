## Assets Target Configuration ##

# For prepending the current source path, later
FUNCTION(PREPEND var prefix)
   SET(listVar "")
   FOREACH(f ${ARGN})
      LIST(APPEND listVar "${prefix}/${f}")
   ENDFOREACH(f)
   SET(${var} "${listVar}" PARENT_SCOPE)
ENDFUNCTION(PREPEND)

set(SRB2_ASSET_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/installer"
	CACHE STRING "Path to directory that contains all asset files for the installer. Not needed to build. Empty to never install assets.")

# Their hashes are in src/config.h.in
set(SRB2_ASSET_REQUIRED
	srb2.srb
	gfx.kart
	textures.kart
	chars.kart
	maps.kart
)

set(SRB2_ASSET_DOCS
"README.txt;\
HISTORY.txt;\
LICENSE.txt;\
LICENSE-3RD-PARTY.txt"
	CACHE STRING "Documentation filenames. In OS X, these are packaged separately from other assets. No spaces between entries!"
)

# Installation

# This has to return early: with an empty path, install(DIRECTORY) would copy from "/"
if("${SRB2_ASSET_DIRECTORY}" STREQUAL "")
	return()
endif()

get_filename_component(SRB2_ASSET_DIRECTORY "${SRB2_ASSET_DIRECTORY}" ABSOLUTE)
PREPEND(SRB2_ASSET_DOCS ${SRB2_ASSET_DIRECTORY} ${SRB2_ASSET_DOCS})

# Checked at install time, as assets may be added after configuring
install(CODE "set(SRB2_ASSET_DIRECTORY \"${SRB2_ASSET_DIRECTORY}\")
set(SRB2_ASSET_REQUIRED \"${SRB2_ASSET_REQUIRED}\")")
install(SCRIPT "${CMAKE_SOURCE_DIR}/cmake/CheckAssets.cmake")

if(${CMAKE_SYSTEM} MATCHES Darwin)
	get_target_property(outname SRB2SDL2 OUTPUT_NAME)
	install(DIRECTORY "${SRB2_ASSET_DIRECTORY}/"
		DESTINATION "${outname}.app/Contents/Resources"
		OPTIONAL
	)
	install(FILES ${SRB2_ASSET_DOCS}
		DESTINATION .
		OPTIONAL
	)
else()
	install(DIRECTORY "${SRB2_ASSET_DIRECTORY}/"
		DESTINATION .
		OPTIONAL
	)
	# Docs are assumed to be located in SRB2_ASSET_DIRECTORY, so don't install again
	#install(FILES ${SRB2_ASSET_DOCS}
	#	DESTINATION .
	#	OPTIONAL
	#)
endif()
