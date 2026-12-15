@echo off
cd /d "%~dp0"
for /f "usebackq delims=" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -property installationPath`) do set "VS=%%i"
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul
ml64 /nologo /c /Zi hot.asm
cl /nologo /O1 /Zi /EHs ce.cpp hot.obj /link /DEBUG /INCREMENTAL:NO
if exist probe.cpp cl /nologo /Od /Zi /EHsc /std:c++17 probe.cpp /link dbgeng.lib ole32.lib advapi32.lib
rem Calls by name (names.py): /Ob0 keeps a copy of every function in a class body
cl /nologo /O1 /Zi /EHsc /LD /DNAMES_LIB names_lib.cpp /Fdnames_lib_c.pdb /link /DEBUG /INCREMENTAL:NO
cl /nologo /c /O2 /Ob2 /Zi /EHsc names_opt.cpp /Fdnames_c.pdb
cl /nologo /Od /Ob0 /Zi /EHsc /std:c++17 names.cpp names_opt.obj names_lib.lib /Fdnames_c.pdb /link /DEBUG /INCREMENTAL:NO
