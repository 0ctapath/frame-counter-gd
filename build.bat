@echo off
setlocal
cd /d "%~dp0"
title FrameHUD - Geode Build (Ninja)

echo ========================================
echo      FrameHUD - Geode build (Ninja)
echo ========================================
echo.

where geode >nul 2>nul
if errorlevel 1 goto :missing_cli

if not defined GEODE_SDK goto :missing_sdk
if not exist "%GEODE_SDK%\CMakeLists.txt" goto :invalid_sdk

where cmake >nul 2>nul
if errorlevel 1 goto :missing_cmake
where clang >nul 2>nul
if errorlevel 1 goto :missing_clang
where ninja >nul 2>nul
if errorlevel 1 goto :missing_ninja
where git >nul 2>nul
if errorlevel 1 goto :missing_git

rem Clear conflicting environment overrides such as CMAKE_GENERATOR=NMake Makefiles.
set "CMAKE_GENERATOR="
set "CMAKE_GENERATOR_PLATFORM="
set "CMAKE_GENERATOR_TOOLSET="

echo Geode CLI:
geode --version
echo.
echo CMake:
cmake --version
echo.
echo Clang:
clang --version
echo.
echo Ninja:
ninja --version
echo.
echo Installing/updating Geode prebuilt binaries...
geode sdk install-binaries
if errorlevel 1 goto :build_failed

rem Remove the old CMake cache because it was configured with NMake Makefiles.
if exist "build" (
    echo.
    echo Removing old build folder to clear the incompatible CMake generator cache...
    rmdir /s /q "build"
    if exist "build" goto :clean_failed
)

echo.
echo Building FrameHUD with the Ninja generator...
geode build --ninja
if errorlevel 1 goto :build_failed

echo.
echo ========================================
echo Build command completed successfully.
echo Looking for generated .geode package(s):
echo ========================================
set "FOUND_PACKAGE="
for /r %%F in (*.geode) do (
    echo %%F
    set "FOUND_PACKAGE=1"
)
if not defined FOUND_PACKAGE echo No .geode file found under this folder. Check the build output above.
echo.
echo Press any key to close this window.
pause >nul
exit /b 0

:missing_cli
echo ERROR: Geode CLI was not found on PATH.
echo Install it using the official Geode CLI instructions, then reopen your terminal.
goto :failed

:missing_sdk
echo ERROR: GEODE_SDK is not set in this terminal.
echo Run: geode sdk install
echo Then close this terminal, open a NEW one, and run this build script again.
goto :failed

:invalid_sdk
echo ERROR: GEODE_SDK does not point to a valid Geode SDK folder:
echo %GEODE_SDK%
echo Run: geode sdk install, then reopen your terminal.
goto :failed

:missing_cmake
echo ERROR: CMake was not found on PATH. Install CMake 3.29 or newer and reopen the terminal.
goto :failed

:missing_clang
echo ERROR: Clang was not found on PATH.
echo Install LLVM/Clang, then reopen the terminal.
echo Geode's Windows guide recommends: scoop install llvm ninja
goto :failed

:missing_ninja
echo ERROR: Ninja was not found on PATH.
echo Install Ninja, then reopen the terminal.
echo Geode's Windows guide recommends: scoop install llvm ninja
goto :failed

:missing_git
echo ERROR: Git was not found on PATH. Install Git for Windows and reopen the terminal.
goto :failed

:clean_failed
echo ERROR: Could not remove the old build folder.
echo Close any IDE or terminal using files in that folder, then delete the build folder manually.
goto :failed

:build_failed
echo.
echo ERROR: The Geode build failed. Copy the error text above so it can be diagnosed.
goto :failed

:failed
echo.
pause
exit /b 1
