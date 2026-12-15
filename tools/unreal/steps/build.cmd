@echo off
cd /d "%~dp0"
for /f "usebackq delims=" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -property installationPath`) do set "VS=%%i"
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul
cl /nologo /Od /Zi /EHsc steps.cpp /link /DEBUG /INCREMENTAL:NO
cl /nologo /Od /Zi /EHsc /std:c++17 /D_CRT_SECURE_NO_WARNINGS stepprobe.cpp /link /DEBUG /INCREMENTAL:NO
