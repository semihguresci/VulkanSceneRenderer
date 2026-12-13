include_guard(GLOBAL)
include("${CMAKE_CURRENT_LIST_DIR}/SelectedDependencyCatalog.cmake")

# Look for a notice only alongside the selected package, never in another
# prefix that might contain a different release.
set(_active_index "{\"libraries\":[]}")
set(_active_notice_directory "${CMAKE_BINARY_DIR}/third_party_licenses")
file(MAKE_DIRECTORY "${_active_notice_directory}")

function(_container_stage_active_notice name package_dir)
    find_file(_notice NAMES copyright PATHS
        "${package_dir}"
        "${package_dir}/../share/${name}"
        "${package_dir}/../../../share/${name}"
        "${package_dir}/../../share/${name}"
        NO_DEFAULT_PATH NO_CACHE)
    if(NOT _notice)
        container_selected_library("${name}" _library)
        string(JSON version GET "${_library}" version)
        message(FATAL_ERROR "Selected ${name} ${version} package lacks its authentic notice")
    endif()
    container_stage_selected_notice("${name}" "${_notice}" _row)
    string(JSON version GET "${_row}" version)
    string(JSON _length LENGTH "${_active_index}" libraries)
    string(JSON _active_index SET "${_active_index}" libraries ${_length} "${_row}")
    set(_active_index "${_active_index}" PARENT_SCOPE)
    message(STATUS "Selected ${name} ${version}: ${package_dir}")
endfunction()

# Keep find_package results in the caller's scope. Package spelling (notably
# MaterialX) can differ from the port name used by share/<name>/copyright.
macro(_container_select_active_package active_name)
    container_find_selected_package("${active_name}")
    container_selected_library("${active_name}" _active_library)
    string(JSON _active_package GET "${_active_library}" package)
    _container_stage_active_notice("${active_name}" "${${_active_package}_DIR}")
endmacro()

_container_select_active_package(fmt)
_container_select_active_package(spdlog)
if(CONTAINER_VULKAN_CONTEXT_ONLY)
    return()
endif()

if(NOT CONTAINER_RUNTIME_ONLY)
    _container_select_active_package(glfw3)
    _container_select_active_package(imgui)
    include("${CMAKE_CURRENT_LIST_DIR}/ImGuiHeaders.cmake")
endif()
_container_select_active_package(materialx)
_container_select_active_package(miniz)

# stb has no versioned package config. Verify the implementation headers in
# the discovered include directory against the catalog's upstream snapshot.
find_path(STB_INCLUDE_DIRS stb_image.h PATH_SUFFIXES include REQUIRED)
container_check_selected_headers(stb "${STB_INCLUDE_DIRS}")
_container_stage_active_notice(stb "${STB_INCLUDE_DIRS}")
file(WRITE "${_active_notice_directory}/selected-active-dependencies.json" "${_active_index}\n")
