# Copies package/ into the deploy folder, except that an existing F4SE/Plugins/4SMP/configs.json is kept: it holds the
# user's settings (21 December 2026: a build silently reset test switches the owner had just set).
# Usage: cmake -DSRC=<package dir> -DDST=<deploy dir> -P DeployPackage.cmake
file(GLOB_RECURSE _files RELATIVE "${SRC}" "${SRC}/*")
foreach(_rel IN LISTS _files)
	set(_to "${DST}/${_rel}")
	if(_rel STREQUAL "F4SE/Plugins/4SMP/configs.json" AND EXISTS "${_to}")
		continue()
	endif()
	get_filename_component(_dir "${_to}" DIRECTORY)
	file(MAKE_DIRECTORY "${_dir}")
	file(COPY_FILE "${SRC}/${_rel}" "${_to}" ONLY_IF_DIFFERENT)
endforeach()
