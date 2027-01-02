@echo off
rem =============================================================
rem xrtc build script for Windows
rem   - Builds the xrtc static library and the demos (demo/demo_web,
rem     demo/demo_mediasoup) with the Visual Studio generator detected from the installed Visual Studio major
rem     version (VS 2026 / VS 2022 / VS 2019).
rem   - Default config is Release. Pass another config as the
rem     first argument, e.g.:  build_windows.bat Debug
rem     The generator may be forced with the second argument, e.g.:
rem       build_windows.bat Release "Visual Studio 17 2022"
rem   - Missing 3rdpart deps are downloaded automatically by the
rem     CMake configure step.
rem   - Extra configure flags may be passed through the environment, e.g.
rem     pin the VS 2022 compiler while using the VS 2026 generator:
rem       set XRTC_CMAKE_EXTRA=-T v143
rem
rem NOTE: keep this file ASCII-only. cmd.exe reads .bat with the OEM
rem       codepage (936 on zh-CN), so UTF-8 Chinese comments get
rem       mis-decoded and swallow the following byte, which breaks
rem       parsing of quotes/parentheses on the next lines.
rem =============================================================
setlocal

set "CONFIG=Release"
if not "%~1"=="" set "CONFIG=%~1"

set "SCRIPT_DIR=%~dp0"
set "BUILD_DIR=%SCRIPT_DIR%build"

rem ---- Detect the installed Visual Studio and pick its generator. --------
rem Hardcoding "Visual Studio 17 2022" fails with
rem   "Generator ... could not find any instance of Visual Studio"
rem on machines that only have VS 2026 (or BuildTools). vswhere hides
rem prerelease instances unless -prerelease is given (VS 2026 Insiders).
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" set "VSWHERE=%ProgramFiles%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%BUILD_DIR%" mkdir "%BUILD_DIR%"
set "VSINFO=%BUILD_DIR%\_vs_major.txt"
set "VS_MAJOR="
if not exist "%VSWHERE%" goto :vs_detected
rem productLineVersion is the bare major version (17 / 18 / ...). Read it
rem through a file: a for /f set clause would break on the parentheses in
rem "%ProgramFiles(x86)%".
"%VSWHERE%" -prerelease -products * -latest -property productLineVersion > "%VSINFO%" 2>nul
set /p VS_MAJOR=<"%VSINFO%"
del "%VSINFO%" >nul 2>&1
:vs_detected

set "GENERATOR="
if "%VS_MAJOR%"=="18" set "GENERATOR=Visual Studio 18 2026"
if "%VS_MAJOR%"=="17" set "GENERATOR=Visual Studio 17 2022"
if "%VS_MAJOR%"=="16" set "GENERATOR=Visual Studio 16 2019"
if not "%~2"=="" set "GENERATOR=%~2"
if defined GENERATOR goto :gen_ready
echo [WARN] unsupported Visual Studio major version "%VS_MAJOR%",
echo        letting CMake pick its default generator. Force one with:
echo            build_windows.bat Release "Visual Studio 17 2022"
:gen_ready

echo ==========================================
echo  xrtc build script
echo  Config:    %CONFIG%
echo  Generator: %GENERATOR%
echo  Build dir: %BUILD_DIR%
echo ==========================================

rem ---- A stale cache configured with another generator makes CMake --------
rem error out, so drop it before reconfiguring. The pattern has to be
rem composed first: "%GENERATOR$" would never expand (no closing percent)
rem and the compare would then wipe a perfectly good cache every run.
set "CACHE_FILE=%BUILD_DIR%\CMakeCache.txt"
set "CACHE_LINE=CMAKE_GENERATOR:INTERNAL=%GENERATOR%"
if not exist "%CACHE_FILE%" goto :do_configure
if not defined GENERATOR goto :do_configure
findstr /r /c:"^%CACHE_LINE%$" "%CACHE_FILE%" >nul 2>&1
if not errorlevel 1 goto :do_configure
echo [INFO] generator changed, clearing the build directory cache.
cmake -E rm -rf "%CACHE_FILE%" "%BUILD_DIR%\CMakeFiles"
:do_configure

if defined GENERATOR goto :configure_gen
cmake -S "%SCRIPT_DIR%." -B "%BUILD_DIR%" -DXRTC_BUILD_TESTS=OFF %XRTC_CMAKE_EXTRA%
if errorlevel 1 goto :fail
goto :do_build

:configure_gen
cmake -S "%SCRIPT_DIR%." -B "%BUILD_DIR%" -G "%GENERATOR%" -A x64 -DXRTC_BUILD_TESTS=OFF %XRTC_CMAKE_EXTRA%
if errorlevel 1 goto :fail

:do_build
cmake --build "%BUILD_DIR%" --config %CONFIG%
if errorlevel 1 goto :fail

echo.
echo ==========================================
echo  Build success (%CONFIG%)
echo ==========================================
exit /b 0

:fail
echo [ERROR] Build failed.
exit /b 1
