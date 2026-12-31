@echo off
rem Builds markerpaint_test.exe into %1 (a folder outside the source).
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" > nul
cd /d "%~1"
cl /nologo /std:c++20 /EHsc /O2 /utf-8 /DNOMINMAX /DSPDLOG_HEADER_ONLY /I"%~dp0..\..\extern\vrframework\include" /I"%~2" "%~dp0main.cpp" "%~dp0..\..\extern\vrframework\src\vr\MarkerPaint.cpp" /Fe:markerpaint_test.exe /link d3d11.lib d3dcompiler.lib
