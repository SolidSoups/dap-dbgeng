@echo off
cd /d "%~dp0"
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul
cl /nologo /EHsc /std:c++17 /O1 /I"C:\Program Files\Microsoft Visual Studio\18\Community\DIA SDK\include" imp.cpp /link dbghelp.lib ole32.lib oleaut32.lib advapi32.lib "C:\Program Files\Microsoft Visual Studio\18\Community\DIA SDK\lib\amd64\diaguids.lib"
