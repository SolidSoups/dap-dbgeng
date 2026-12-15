@echo off
cd /d "%~dp0"
for /f "usebackq delims=" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -property installationPath`) do set "VS=%%i"
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul
ml64 /nologo /c /Zi hot.asm
cl /nologo /O1 /Zi /EHs ce.cpp hot.obj /link /DEBUG /INCREMENTAL:NO
if exist probe.cpp cl /nologo /Od /Zi /EHsc /std:c++17 probe.cpp /link dbgeng.lib ole32.lib advapi32.lib
