cmake_minimum_required(VERSION 3.16)
project(qt6_terminal_filetree LANGUAGES CXX)


set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)


find_package(Qt6 REQUIRED COMPONENTS Widgets)

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
set(CMAKE_AUTOUIC ON)

add_executable(qt6_terminal_filetree
    src/main.cpp
    src/components/MainWindow.cpp
    src/components/TerminalWidget.cpp
    src/components/FileTreeWidget.cpp
)


target_include_directories(${PROJECT_NAME} PRIVATE
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/src/components
)

target_link_libraries(qt6_terminal_filetree PRIVATE Qt6::Widgets)