cmake_minimum_required(VERSION 3.20)
project(FpkPacker LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)

find_package(Qt6 REQUIRED COMPONENTS Widgets Network Svg)

add_executable(FpkPacker WIN32
    main.cpp
    MainWindow.cpp
    IconProcessor.cpp
    ManifestEditor.cpp
    FnpackManager.cpp
    resources/resources.qrc
)

target_include_directories(FpkPacker PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

target_link_libraries(FpkPacker PRIVATE Qt6::Widgets Qt6::Network Qt6::Svg)

if (MSVC)
    # 源码为 UTF-8，保证中文字面量在 MSVC 下正确编译
    target_compile_options(FpkPacker PRIVATE /utf-8)
endif()

set_target_properties(FpkPacker PROPERTIES
    WIN32_EXECUTABLE TRUE
    OUTPUT_NAME "FpkPacker"
)