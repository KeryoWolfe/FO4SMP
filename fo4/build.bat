@echo off
rem 4SMP build: pulls the branch (and its submodules), sets up the newest Visual Studio's x64 tools if this
rem isn't already a Native Tools prompt, then builds the release preset (which deploys to FO4SMP_DEPLOY_DIR when set).
rem   build.bat            pull and build
rem   build.bat zip        pull, build and make the release archives (build\release\4SMP-V<n>.zip)
rem   build.bat nopull     build without pulling (add zip to also make the archives)
rem   build.bat clean      delete build\release first (a full rebuild; the deploy folders must be set again)
rem   an MSVC 14.4x (VS 2022 toolset; FSMP pins 14.44) is used when installed, else 14.51; set FO4SMP_MSVC=<version> to pick another
setlocal EnableExtensions
cd /d "%~dp0"

set "DO_PULL=1"
set "DO_ZIP=0"
set "DO_CLEAN=0"
for %%A in (%*) do (
	if /i "%%~A"=="nopull" set "DO_PULL=0"
	if /i "%%~A"=="zip" set "DO_ZIP=1"
	if /i "%%~A"=="clean" set "DO_CLEAN=1"
)

if not defined VCPKG_ROOT (
	echo [build] VCPKG_ROOT isn't set. Set it to your vcpkg folder in the system environment variables.
	goto :fail
)

rem --- Visual Studio's x64 tools (skipped in a Native Tools prompt)
where cl >nul 2>nul
if not errorlevel 1 goto :tools_ready
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" goto :no_vswhere
set "VSDIR="
for /f "usebackq delims=" %%I in (`call "%VSWHERE%" -latest -prerelease -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%I"
if not defined VSDIR goto :no_vs
echo [build] Setting up the x64 tools from %VSDIR%
rem MSVC 14.5x (VS 2026) builds a Bullet whose solver gives wrong answers: 21 December 2026, a captured blowup replayed
rem in the game reproduced the same 1e12 speeds from the same inputs, while Bullet built by GCC solves it to ~13 units/s.
rem FSMP pins 14.44 (VS 2022's toolset) for the same reason ("building the dependencies with 14.50 destabilised the
rem physics"), so 14.44 comes first; 14.51 (less broken than 14.52) is the fallback.
rem Any VS 2022 (v143, 14.4x) toolset will do; the newest installed one is picked (the installer may offer 14.41, not 14.44).
if not defined FO4SMP_MSVC for /d %%D in ("%VSDIR%\VC\Tools\MSVC\14.4*") do for /f "tokens=1,2 delims=." %%A in ("%%~nxD") do set "FO4SMP_MSVC=%%A.%%B"
if not defined FO4SMP_MSVC if exist "%VSDIR%\VC\Tools\MSVC\14.51.*" set "FO4SMP_MSVC=14.51"
set "VCVARS_VER="
if defined FO4SMP_MSVC set "VCVARS_VER=-vcvars_ver=%FO4SMP_MSVC%"
if defined FO4SMP_MSVC echo [build] MSVC toolset %FO4SMP_MSVC% requested
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" %VCVARS_VER% >nul
where cl >nul 2>nul
if errorlevel 1 goto :no_cl
:tools_ready

rem --- pull
if "%DO_PULL%"=="0" goto :pulled
echo [build] git pull
git pull --ff-only
if errorlevel 1 goto :pull_failed
git submodule update --init --recursive
if errorlevel 1 goto :fail
:pulled

rem --- configure (only when there's no build folder yet)
if "%DO_CLEAN%"=="0" goto :cleaned
if not exist "build\release" goto :cleaned
echo [build] Deleting build\release
rmdir /s /q "build\release"
:cleaned
if exist "build\release\CMakeCache.txt" goto :configured
echo [build] No build folder yet: configuring without a deploy folder.
echo [build] To deploy each build into a mod folder, configure once by hand instead:
echo [build]   cmake --preset release -DFO4SMP_DEPLOY_DIR="<mod folder>" -DFO4SMP_FALLOUT4_DIR="<Fallout 4 folder>"
cmake --preset release
if errorlevel 1 goto :fail
:configured

rem --- build
echo [build] cmake --build --preset release
cmake --build --preset release
if errorlevel 1 goto :build_failed
if "%DO_ZIP%"=="0" goto :done
echo [build] Making the release archives
cmake --build --preset release --target release_zip
if errorlevel 1 goto :fail
echo [build] Archives are in %CD%\build\release

:done
echo.
echo [build] Done. Built from:
git log -1 --oneline
echo [build] DLL: %CD%\build\release\4SMP.dll
endlocal
pause
exit /b 0

:no_vswhere
echo [build] Visual Studio's installer (vswhere.exe) wasn't found. Run this from an x64 Native Tools prompt.
goto :fail
:no_vs
echo [build] No Visual Studio with the C++ x64 tools was found.
goto :fail
:no_cl
echo [build] vcvars64.bat ran but cl.exe still isn't on PATH.
goto :fail
:pull_failed
echo [build] git pull failed (local changes, or the branch can't fast-forward). Nothing was built.
goto :fail
:build_failed
echo [build] The build failed; the errors are above.
goto :fail

:fail
echo.
echo [build] Stopped.
endlocal
pause
exit /b 1
