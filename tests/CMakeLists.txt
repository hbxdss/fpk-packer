cmake_minimum_required(VERSION 3.20)
project(FpkPackerTests LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)

find_package(Qt6 REQUIRED COMPONENTS Widgets Network Svg)

set(SRC_DIR ${CMAKE_CURRENT_SOURCE_DIR}/..)

add_executable(FpkPackerTests
    logic_test.cpp
    ${SRC_DIR}/MainWindow.cpp
    ${SRC_DIR}/FnpackManager.cpp
    ${SRC_DIR}/ManifestEditor.cpp
    ${SRC_DIR}/IconProcessor.cpp
    ${SRC_DIR}/resources/resources.qrc
)

target_include_directories(FpkPackerTests PRIVATE ${SRC_DIR})
target_link_libraries(FpkPackerTests PRIVATE Qt6::Widgets Qt6::Network Qt6::Svg)

if (MSVC)
    target_compile_options(FpkPackerTests PRIVATE /utf-8)
endif()

# 测试替身：模拟 fnpack.exe，仅用于自检
add_executable(StubFnpack stub_fnpack.cpp)
set_target_properties(StubFnpack PROPERTIES OUTPUT_NAME "fnpack")
if (MSVC)
    target_compile_options(StubFnpack PRIVATE /utf-8)
endif()