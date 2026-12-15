@echo off
cd /d "%~dp0"
for /f "usebackq delims=" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -property installationPath`) do set "VS=%%i"
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul
for /L %%n in (1,1,20) do (
    >file%%n.cpp echo int File%%n^(int Round^)
    >>file%%n.cpp echo {
    >>file%%n.cpp echo     int Local = Round + %%n;
    >>file%%n.cpp echo     return Local;
    >>file%%n.cpp echo }
)
cl /nologo /Od /Zi /EHsc human.cpp file*.cpp /link /DEBUG /INCREMENTAL:NO
