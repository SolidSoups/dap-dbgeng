@echo off
rem Builds the release adapter: build\windows-x64-release\src\dap-dbgeng.exe
rem `build.cmd wip` builds the adapter and the unit tests in build\wip instead, next to the one Neovim runs.
rem Needs Visual Studio 2022 or newer with "Desktop development with C++" (which brings CMake, Ninja and vcpkg).
rem Works from cmd, PowerShell, Git Bash (cmd //c build.cmd) or a double-click.
setlocal
cd /d "%~dp0"

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" (
    echo vswhere.exe not found. Install Visual Studio with the "Desktop development with C++" workload.
    exit /b 1
)
set "VS="
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS=%%i"
if not defined VS (
    echo No Visual Studio with the C++ x64 tools found. Add "Desktop development with C++" in the Visual Studio Installer.
    exit /b 1
)
echo Visual Studio: %VS%

call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1

rem The vcpkg that ships with this Visual Studio, unless VCPKG_ROOT points at your own
if not defined VCPKG_ROOT set "VCPKG_ROOT=%VS%\VC\vcpkg"
if not exist "%VCPKG_ROOT%\scripts\buildsystems\vcpkg.cmake" (
    echo vcpkg not found at "%VCPKG_ROOT%". Add "vcpkg package manager" in the Visual Studio Installer, or set VCPKG_ROOT.
    exit /b 1
)
echo vcpkg: %VCPKG_ROOT%

rem The CMake and Ninja that ship with Visual Studio
set "PATH=%VS%\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja;%VS%\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin;%PATH%"

set "OUT=windows-x64-release"
set "TARGETS=dap-dbgeng"
if not "%~1"=="" (
    set "OUT=%~1"
    set "TARGETS=dap-dbgeng dap-dbgeng-tests test_launch test_attach test_struct_1 test_exception_1 test_data_1"
)
cmake --preset windows-x64-release -B build/%OUT% || exit /b 1
cmake --build build/%OUT% --target %TARGETS% || exit /b 1
echo.
echo Built: %CD%\build\%OUT%\src\dap-dbgeng.exe
