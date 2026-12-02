cmake_minimum_required(VERSION 3.23)
project(ContainerCaptureExample LANGUAGES CXX)

find_package(ContainerCapture 1 CONFIG REQUIRED)

add_executable(capture_example main.cpp)
target_link_libraries(capture_example PRIVATE ContainerCapture::Client)
string(REPLACE "\\" "\\\\" _capture_renderer "${ContainerCapture_RENDERER}")
string(REPLACE "\"" "\\\"" _capture_renderer "${_capture_renderer}")
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/capture_runtime.h.in"
    "${CMAKE_CURRENT_BINARY_DIR}/capture_runtime.h" @ONLY)
target_include_directories(capture_example PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
if(MSVC)
    target_compile_options(capture_example PRIVATE /utf-8)
endif()
