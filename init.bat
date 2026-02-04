@echo off
REM Create root files
type nul > CMakeLists.txt

REM Create src directory
mkdir src

REM Create source files
type nul > src\main.cpp
type nul > src\MainWindow.h
type nul > src\MainWindow.cpp
type nul > src\TerminalWidget.h
type nul > src\TerminalWidget.cpp
type nul > src\FileTreeWidget.h
type nul > src\FileTreeWidget.cpp

echo Project structure created successfully.
pause
