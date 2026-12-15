# Install-time script, see assets/CMakeLists.txt
# Having no asset directory is fine. An incomplete one is an error, as that is
# either a broken package or the wrong directory, which would be copied whole.

if(NOT EXISTS "${SRB2_ASSET_DIRECTORY}")
	message(WARNING "No game assets at ${SRB2_ASSET_DIRECTORY}, installing without them.")
else()
	set(SRB2_ASSET_MISSING "")
	foreach(SRB2_ASSET ${SRB2_ASSET_REQUIRED})
		if(NOT EXISTS "${SRB2_ASSET_DIRECTORY}/${SRB2_ASSET}")
			set(SRB2_ASSET_MISSING "${SRB2_ASSET_MISSING} ${SRB2_ASSET}")
		endif()
	endforeach()

	if(SRB2_ASSET_MISSING)
		message(FATAL_ERROR "Not installing assets from ${SRB2_ASSET_DIRECTORY}, it is missing:${SRB2_ASSET_MISSING}")
	endif()
endif()
