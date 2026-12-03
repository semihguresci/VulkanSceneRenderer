include_guard(GLOBAL)

get_target_property(_imgui_include_dirs imgui::imgui INTERFACE_INCLUDE_DIRECTORIES)
set(CONTAINER_IMGUI_HEADER_DIR "${CMAKE_BINARY_DIR}/generated/imgui-headers")

# Keep these lookup paths distinct from package prefixes. CMake can classify a
# shared prefix as a system include through any other imported dependency.
foreach(_imgui_name IN ITEMS imgui.h imgui_internal.h imgui_stdlib.h imgui_impl_glfw.h imgui_impl_vulkan.h)
    unset(_imgui_header)
    find_file(_imgui_header NAMES "${_imgui_name}" PATHS ${_imgui_include_dirs}
        NO_DEFAULT_PATH NO_CACHE NO_CMAKE_FIND_ROOT_PATH)
    if(NOT _imgui_header)
        message(FATAL_ERROR "The selected imgui::imgui package does not export ${_imgui_name}. Check imgui_DIR.")
    endif()
    if(_imgui_name STREQUAL "imgui.h")
        file(STRINGS "${_imgui_header}" _imgui_docking
            REGEX "^[ \t]*#[ \t]*define[ \t]+IMGUI_HAS_DOCK([ \t]|$)" LIMIT_COUNT 1)
        if(NOT _imgui_docking)
            message(FATAL_ERROR
                "Selected ImGui header ${_imgui_header} lacks IMGUI_HAS_DOCK. Set imgui_DIR to the docking package supplied by the project's vcpkg overlay.")
        endif()
    endif()
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_imgui_header}")
    file(CONFIGURE OUTPUT "${CONTAINER_IMGUI_HEADER_DIR}/${_imgui_name}"
        CONTENT "#pragma once\n#include \"${_imgui_header}\"\n" @ONLY NEWLINE_STYLE UNIX)
endforeach()

function(container_prefer_imgui_headers target)
    target_include_directories(${target} BEFORE PRIVATE "${CONTAINER_IMGUI_HEADER_DIR}")
endfunction()
