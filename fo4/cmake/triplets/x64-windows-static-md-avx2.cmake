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

# The dependencies are built with the same MSVC toolset as the plugin: build.bat's FO4SMP_MSVC (e.g. 14.44), or else the
# toolset the prompt was set up with (vcvars64.bat sets VCToolsVersion, e.g. 14.44.35207). 21 December 2026: a build
# configured from a prompt set up with -vcvars_ver=14.44 still got Bullet from 14.52 (vcpkg picks the newest toolset
# unless told), and the physics got worse.
set(_fo4smp_msvc "")
if(DEFINED ENV{FO4SMP_MSVC})
	set(_fo4smp_msvc "$ENV{FO4SMP_MSVC}")
elseif(DEFINED ENV{VCToolsVersion} AND "$ENV{VCToolsVersion}" MATCHES "^([0-9]+\\.[0-9]+)")
	set(_fo4smp_msvc "${CMAKE_MATCH_1}")
endif()
if(_fo4smp_msvc)
	set(VCPKG_PLATFORM_TOOLSET_VERSION "${_fo4smp_msvc}")
	if(_fo4smp_msvc MATCHES "^14\\.4")
		set(VCPKG_PLATFORM_TOOLSET v143)  # VS 2022's toolset family, installed side by side in VS 2026 (as FSMP's pin)
	endif()
endif()
