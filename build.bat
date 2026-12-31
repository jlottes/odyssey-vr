@echo off
setlocal
cd /d "%~dp0"
rem Builds the mod (dxgi.dll and openxr_loader.dll) into out\.
rem   build.bat                         build only
rem   build.bat install                 ...and copy the two files into the game's folder
rem   build.bat install "D:\Games\Assassins Creed Odyssey"
rem   build.bat nopause ...             do not wait for a key at the end (for scripts)
rem The full output goes to build_output.txt. Needs Visual Studio 2022 or its Build Tools with
rem the C++ workload (which brings CMake and Ninja).

set "PAUSE=pause"
if /i "%~1"=="nopause" (
    set "PAUSE=rem"
    shift
)
set "INSTALL="
if /i "%~1"=="install" set "INSTALL=1"
set "GAME=%~2"
if "%GAME%"=="" set "GAME=C:\Program Files (x86)\Steam\steamapps\common\Assassins Creed Odyssey"

set "LOG=%~dp0build_output.txt"
echo Build started %DATE% %TIME% > "%LOG%"

rem The compiler: a command prompt that already has it (cl on the path), or the newest Visual Studio.
where cl >nul 2>&1
if not errorlevel 1 goto :have_compiler
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" goto :fail_vs
set "VSDIR="
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if "%VSDIR%"=="" goto :fail_vs
if not exist "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" goto :fail_vs
echo Setting up the compiler environment...
rem (Its output is kept away from the log: it can leave a process holding the file.)
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1
:have_compiler
where cmake >> "%LOG%" 2>&1
if errorlevel 1 goto :fail_tools
where ninja >> "%LOG%" 2>&1
if errorlevel 1 goto :fail_tools

echo Configuring...
echo [configure] >> "%LOG%"
cmake -S . -B build -G Ninja -Wno-dev -DCMAKE_BUILD_TYPE=Release -DHOOK_METHOD=dxgi -DSIGNATURE_SCAN=ON "-DCMAKE_CXX_FLAGS=/EHsc /Zc:__cplusplus /utf-8 /DWIN32_LEAN_AND_MEAN /DNOMINMAX /D_DISABLE_CONSTEXPR_MUTEX_CONSTRUCTOR" >> "%LOG%" 2>&1
if errorlevel 1 goto :fail_configure

echo Building (a few minutes the first time)...
echo [build] >> "%LOG%"
cmake --build build --target anvil_vr_Odyssey openxr_loader >> "%LOG%" 2>&1
if errorlevel 1 goto :fail_build
if not exist "build\bin\Odyssey\dxgi.dll" goto :fail_build

if not exist out mkdir out
copy /y "build\bin\Odyssey\dxgi.dll" out\ >> "%LOG%" 2>&1
for /r build %%f in (openxr_loader.dll) do if exist "%%f" copy /y "%%f" out\ >> "%LOG%" 2>&1
if not exist "out\openxr_loader.dll" goto :fail_build
echo BUILD OK >> "%LOG%"

if not defined INSTALL goto :built
if not exist "%GAME%\ACOdyssey.exe" goto :no_game
echo Installing into "%GAME%"...
echo [install] >> "%LOG%"
copy /y "out\dxgi.dll" "%GAME%\dxgi.dll" >> "%LOG%" 2>&1
if errorlevel 1 goto :fail_install
copy /y "out\openxr_loader.dll" "%GAME%\openxr_loader.dll" >> "%LOG%" 2>&1
if errorlevel 1 goto :fail_install
echo.
echo SUCCESS. Built and installed into the game's folder.
echo SUCCESS (installed) >> "%LOG%"
%PAUSE%
exit /b 0

:built
echo.
echo SUCCESS. The mod's two files are in the "out" folder: copy them next to ACOdyssey.exe,
echo or run "build.bat install".
echo SUCCESS (not installed) >> "%LOG%"
%PAUSE%
exit /b 0

:no_game
echo.
echo Built (see the "out" folder), but ACOdyssey.exe was not found in
echo   "%GAME%"
echo Give the game's folder: build.bat install "D:\...\Assassins Creed Odyssey"
echo SUCCESS (not installed: game folder not found) >> "%LOG%"
%PAUSE%
exit /b 0

:fail_install
echo.
echo Built, but the files could NOT be copied into the game's folder.
echo Is the game still running? Close it and run this again.
echo INSTALL FAILED >> "%LOG%"
%PAUSE%
exit /b 1

:fail_vs
echo Visual Studio 2022 (or its Build Tools) with the C++ workload was not found.
echo Visual Studio with C++ not found >> "%LOG%"
goto :fail
:fail_tools
echo cmake or ninja was not found. They come with Visual Studio's "C++ CMake tools".
echo cmake or ninja not found >> "%LOG%"
goto :fail
:fail_configure
echo FAILED while configuring - see build_output.txt
goto :fail
:fail_build
echo FAILED while building - see build_output.txt
goto :fail
:fail
echo FAILED >> "%LOG%"
%PAUSE%
exit /b 1
