# 4SMP's vcpkg triplet: static dependencies, dynamic CRT, AVX2 (as FSMP's), built with whatever MSVC
# toolset the build prompt uses.
#
# FSMP's own triplets (../../cmake/triplets) also pin the dependency compiler to MSVC 14.44, so that
# dependencies and the plugin can't be built by different compilers on a machine with several Visual
# Studios. That pin fails outright where 14.44 isn't installed (VS 2026 ships 14.5x). Unpinned, vcpkg uses
# the newest installed toolset; build from that same Visual Studio's x64 Native Tools prompt so the plugin
# matches.
set(VCPKG_TARGET_ARCHITECTURE x64)
set(VCPKG_CRT_LINKAGE dynamic)
set(VCPKG_LIBRARY_LINKAGE static)

string(APPEND VCPKG_CXX_FLAGS " /arch:AVX2")
string(APPEND VCPKG_C_FLAGS " /arch:AVX2")

# build.bat's FO4SMP_MSVC (e.g. 14.51) pins the dependencies to the same toolset as the plugin.
if(DEFINED ENV{FO4SMP_MSVC})
	set(VCPKG_PLATFORM_TOOLSET_VERSION "$ENV{FO4SMP_MSVC}")
	if("$ENV{FO4SMP_MSVC}" MATCHES "^14\\.4")
		set(VCPKG_PLATFORM_TOOLSET v143)  # VS 2022's toolset family, installed side by side in VS 2026 (as FSMP's pin)
	endif()
endif()
