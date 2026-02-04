@echo off
setlocal

RMDIR /S /Q "build/win32"

REM Configure project
cmake -S . -B build/win32 -G "MinGW Makefiles" -DCMAKE_BUILD_TYPE=Debug

REM Build project
cmake --build build/win32

@REM REM Optional: pause so you can see errors/output
@REM pause
