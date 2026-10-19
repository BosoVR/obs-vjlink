@echo off
rem Builds effect_preview.exe next to this file (needs VS 2022 Build Tools)
setlocal
set HERE=%~dp0
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
if not exist "%HERE%obj" mkdir "%HERE%obj"
cl /nologo /O2 /EHsc /std:c++17 /utf-8 /W3 /D_CRT_SECURE_NO_WARNINGS /DCJSON_HIDE_SYMBOLS ^
   /I"%HERE%..\..\src" /Fo"%HERE%obj\\" /Fe"%HERE%effect_preview.exe" ^
   "%HERE%effect_preview.cpp" "%HERE%..\..\src\presets\cjson\cJSON.c" || exit /b 1
