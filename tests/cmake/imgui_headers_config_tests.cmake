cmake_minimum_required(VERSION 3.23)

if(NOT DEFINED TEST_WORK_DIR OR TEST_WORK_DIR STREQUAL "")
    message(FATAL_ERROR "TEST_WORK_DIR is required for the ImGui header fixture.")
endif()

get_filename_component(imgui_headers_module "${CMAKE_CURRENT_LIST_DIR}/../../cmake/ImGuiHeaders.cmake" ABSOLUTE)
set(fixture "${TEST_WORK_DIR}/fixture")
set(docking_prefix "${TEST_WORK_DIR}/selected docking prefix")
set(aggregate_prefix "${TEST_WORK_DIR}/aggregate prefix")
file(MAKE_DIRECTORY "${fixture}")

function(write_imgui_prefix prefix marker has_docking)
    set(package "${prefix}/lib/cmake/imgui")
    set(headers "${prefix}/include")
    file(MAKE_DIRECTORY "${package}" "${headers}")
    file(WRITE "${package}/imgui-config.cmake" [=[
get_filename_component(_prefix "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)
add_library(imgui::imgui INTERFACE IMPORTED)
set_target_properties(imgui::imgui PROPERTIES INTERFACE_INCLUDE_DIRECTORIES "${_prefix}/include")
]=])
    file(WRITE "${package}/imgui-config-version.cmake" [=[
set(PACKAGE_VERSION "1.93.0")
if(PACKAGE_FIND_VERSION STREQUAL PACKAGE_VERSION)
    set(PACKAGE_VERSION_EXACT TRUE)
    set(PACKAGE_VERSION_COMPATIBLE TRUE)
endif()
]=])

    set(docking "")
    if(has_docking)
        set(docking "#define IMGUI_HAS_DOCK\n")
    endif()
    file(WRITE "${headers}/imgui.h"
        "#pragma once\n#include \"imconfig.h\"\n#define IMGUI_VERSION \"1.93.0\"\n#define IMGUI_VERSION_NUM 19300\n${docking}#define FIXTURE_IMGUI_${marker}\n")
    file(WRITE "${headers}/imconfig.h" "#pragma once\n#define FIXTURE_IMCONFIG_${marker}\n")
    foreach(part IN ITEMS internal stdlib impl_glfw impl_vulkan)
        string(TOUPPER "${part}" upper_part)
        file(WRITE "${headers}/imgui_${part}.h"
            "#pragma once\n#include \"imgui.h\"\n#define FIXTURE_IMGUI_${upper_part}_${marker}\n")
    endforeach()
endfunction()

write_imgui_prefix("${docking_prefix}" DOCKING TRUE)
write_imgui_prefix("${aggregate_prefix}" AGGREGATE FALSE)

file(WRITE "${fixture}/probe.cpp" [=[
#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_stdlib.h>
#include <imgui_impl_glfw.h>
#include <imgui_impl_vulkan.h>

#if defined(FIXTURE_IMGUI_AGGREGATE) || defined(FIXTURE_IMCONFIG_AGGREGATE) || \
    defined(FIXTURE_IMGUI_INTERNAL_AGGREGATE) || defined(FIXTURE_IMGUI_STDLIB_AGGREGATE) || \
    defined(FIXTURE_IMGUI_IMPL_GLFW_AGGREGATE) || defined(FIXTURE_IMGUI_IMPL_VULKAN_AGGREGATE)
#error The aggregate prefix shadowed the selected ImGui headers
#endif

#if IMGUI_VERSION_NUM != 19300 || !defined(IMGUI_HAS_DOCK) || !defined(FIXTURE_IMGUI_DOCKING) || \
    !defined(FIXTURE_IMCONFIG_DOCKING) || !defined(FIXTURE_IMGUI_INTERNAL_DOCKING) || \
    !defined(FIXTURE_IMGUI_STDLIB_DOCKING) || !defined(FIXTURE_IMGUI_IMPL_GLFW_DOCKING) || \
    !defined(FIXTURE_IMGUI_IMPL_VULKAN_DOCKING)
#error Expected the complete selected docking header set
#endif
]=])

file(WRITE "${fixture}/CMakeLists.txt" [=[
cmake_minimum_required(VERSION 3.23)
project(ImGuiHeaderFixture LANGUAGES CXX)
find_package(imgui 1.93.0 EXACT CONFIG REQUIRED)
include("${IMGUI_HEADERS_MODULE}")

add_library(aggregate INTERFACE)
target_include_directories(aggregate INTERFACE "${AGGREGATE_PREFIX}/include")
# An unrelated imported dependency can preserve the original selected path's
# SYSTEM classification even when its own target is given normal precedence.
add_library(aggregate_system INTERFACE IMPORTED)
target_include_directories(aggregate_system SYSTEM INTERFACE "${DOCKING_PREFIX}/include")

foreach(target IN ITEMS preferred_headers original_include_order)
    add_library(${target} OBJECT EXCLUDE_FROM_ALL probe.cpp)
    target_link_libraries(${target} PRIVATE aggregate aggregate_system imgui::imgui)
endforeach()
container_prefer_imgui_headers(preferred_headers)
]=])

function(configure_imgui_fixture prefix build)
    execute_process(COMMAND "${CMAKE_COMMAND}" -S "${fixture}" -B "${build}"
        "-DCMAKE_BUILD_TYPE:STRING=Release" "-DCMAKE_TRY_COMPILE_CONFIGURATION:STRING=Release"
        "-Dimgui_DIR:PATH=${prefix}/lib/cmake/imgui"
        "-DIMGUI_HEADERS_MODULE:FILEPATH=${imgui_headers_module}"
        "-DAGGREGATE_PREFIX:PATH=${aggregate_prefix}" "-DDOCKING_PREFIX:PATH=${docking_prefix}"
        ${TEST_CMAKE_ARGS}
        RESULT_VARIABLE result OUTPUT_VARIABLE stdout ERROR_VARIABLE stderr)
    set(configure_result "${result}" PARENT_SCOPE)
    set(configure_log "${stdout}\n${stderr}" PARENT_SCOPE)
endfunction()

set(docking_build "${TEST_WORK_DIR}/docking")
configure_imgui_fixture("${docking_prefix}" "${docking_build}")
if(NOT configure_result EQUAL 0)
    message(FATAL_ERROR "Selected docking package did not configure:\n${configure_log}")
endif()

execute_process(COMMAND "${CMAKE_COMMAND}" --build "${docking_build}" --config Release --target original_include_order
    RESULT_VARIABLE original_result OUTPUT_VARIABLE original_stdout ERROR_VARIABLE original_stderr)
if(original_result EQUAL 0 OR NOT "${original_stdout}\n${original_stderr}" MATCHES
        "aggregate prefix shadowed the selected ImGui headers")
    message(FATAL_ERROR "The original include order did not reproduce header shadowing:\n${original_stdout}\n${original_stderr}")
endif()

execute_process(COMMAND "${CMAKE_COMMAND}" --build "${docking_build}" --config Release --target preferred_headers
    RESULT_VARIABLE preferred_result OUTPUT_VARIABLE preferred_stdout ERROR_VARIABLE preferred_stderr)
if(NOT preferred_result EQUAL 0)
    message(FATAL_ERROR "The selected docking headers did not compile:\n${preferred_stdout}\n${preferred_stderr}")
endif()

configure_imgui_fixture("${aggregate_prefix}" "${TEST_WORK_DIR}/non-docking")
if(configure_result EQUAL 0 OR NOT configure_log MATCHES "IMGUI_HAS_DOCK" OR NOT configure_log MATCHES "imgui_DIR")
    message(FATAL_ERROR "Selecting a non-docking ImGui package lacked the expected diagnostic:\n${configure_log}")
endif()
