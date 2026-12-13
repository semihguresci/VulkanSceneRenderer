# Header-only core dependencies. Versions and source archives are also pinned by
# scoped overlay ports; unrelated vcpkg registry versions stay unchanged.
include_guard(GLOBAL)
include("${CMAKE_CURRENT_LIST_DIR}/SelectedDependencyCatalog.cmake")
find_package(glm 1.0.3 EXACT CONFIG REQUIRED)

if(NOT TARGET glm::glm-header-only OR NOT TARGET glm::glm)
    message(FATAL_ERROR "The pinned GLM package must export its header-only target")
endif()

function(container_core_include target header output)
    get_target_property(directories ${target} INTERFACE_INCLUDE_DIRECTORIES)
    set(selected "")
    foreach(directory IN LISTS directories)
        if(EXISTS "${directory}/${header}")
            get_filename_component(directory "${directory}" REALPATH)
            if(selected AND NOT selected STREQUAL directory)
                message(FATAL_ERROR "Ambiguous selected core header ${header}")
            endif()
            set(selected "${directory}")
        endif()
    endforeach()
    if(NOT selected)
        message(FATAL_ERROR "The installed ${target} target does not expose ${header}")
    endif()
    set(${output} "${selected}" PARENT_SCOPE)
    # Ordinary include precedence is deliberate: SDKs and aggregate package
    # prefixes can contain older GLM/VMA headers alongside unrelated libraries.
    get_target_property(imported ${target} IMPORTED)
    if(imported)
        set_property(TARGET ${target} PROPERTY IMPORTED_NO_SYSTEM TRUE)
    endif()
endfunction()

function(container_check_core_file path expected)
    if(NOT EXISTS "${path}")
        message(FATAL_ERROR "The selected core library file is missing: ${path}")
    endif()
    file(READ "${path}" contents)
    string(REPLACE "\r\n" "\n" contents "${contents}")
    string(SHA256 actual "${contents}")
    if(NOT actual STREQUAL expected)
        message(FATAL_ERROR "The selected core library file is outside its release pin: ${path}")
    endif()
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${path}")
endfunction()

container_core_include(glm::glm-header-only glm/detail/setup.hpp CONTAINER_GLM_INCLUDE_DIR)
container_check_core_file("${CONTAINER_GLM_INCLUDE_DIR}/glm/detail/setup.hpp"
    "78c7278cc214b6ce75c5648f5afc65dd36488bf65abfd6aac8171b0439e98a10")

function(container_stage_core_notice include_dir package filename expected)
    # Support upstream include/ and the vcpkg Windows include/vma layout.
    find_file(notice copyright NO_CACHE NO_DEFAULT_PATH PATHS
        "${include_dir}/../share/${package}" "${include_dir}/../../share/${package}")
    if(NOT notice)
        message(FATAL_ERROR "The selected ${package} prefix lacks share/${package}/copyright")
    endif()
    container_check_core_file("${notice}" "${expected}")
    file(READ "${notice}" contents)
    string(REPLACE "\r\n" "\n" contents "${contents}")
    file(CONFIGURE OUTPUT "${CMAKE_BINARY_DIR}/third_party_licenses/${filename}"
        CONTENT "${contents}" @ONLY NEWLINE_STYLE LF)
endfunction()
container_stage_core_notice("${CONTAINER_GLM_INCLUDE_DIR}" glm GLM-1.0.3-LICENSE.txt
    "62d2d642c7d054d4fb4c9b42faad617d6c88fcd91e317f8035aa9f277cc159c3")
set(CONTAINER_GLM_VERSION "1.0.3" CACHE INTERNAL "Verified selected GLM release" FORCE)
message(STATUS "Verified GLM ${CONTAINER_GLM_VERSION}: ${CONTAINER_GLM_INCLUDE_DIR}")

# -- Dep_Math: GLM with project-wide defines --------------------------------
add_library(Dep_Math INTERFACE)
target_include_directories(Dep_Math BEFORE INTERFACE "$<BUILD_INTERFACE:${CONTAINER_GLM_INCLUDE_DIR}>")
target_link_libraries(Dep_Math INTERFACE glm::glm-header-only)
target_compile_definitions(Dep_Math INTERFACE
    GLM_FORCE_COLUMN_MAJOR
    GLM_FORCE_DEPTH_ZERO_TO_ONE
    GLM_FORCE_RADIANS
)

# Derive the include root from the selected target, then verify every pinned
# header and the notice from that same prefix.
function(_container_verify_selected_core name header key out_row)
    container_selected_library("${name}" library)
    string(JSON target GET "${library}" target)
    string(JSON version GET "${library}" version)
    container_core_include("${target}" "${header}" include_dir)
    container_check_selected_headers("${name}" "${include_dir}")
    find_file(notice copyright NO_CACHE NO_DEFAULT_PATH PATHS "${include_dir}/../share/${name}")
    if(NOT notice)
        message(FATAL_ERROR "The selected ${name} prefix lacks its authentic copyright")
    endif()
    container_stage_selected_notice("${name}" "${notice}" row)
    set(CONTAINER_${key}_INCLUDE_DIR "${include_dir}" PARENT_SCOPE)
    set(CONTAINER_${key}_VERSION "${version}" CACHE INTERNAL "Verified selected ${name} release" FORCE)
    set(${out_row} "${row}" PARENT_SCOPE)
endfunction()

container_find_selected_package(nlohmann-json)
_container_verify_selected_core(nlohmann-json nlohmann/json.hpp JSON _container_json_row)

if(CONTAINER_CPU_ONLY)
    return()
endif()

find_package(VulkanMemoryAllocator 3.5.0 EXACT CONFIG REQUIRED)
if(TARGET GPUOpen::VulkanMemoryAllocator)
    set(VMA_TARGET GPUOpen::VulkanMemoryAllocator)
elseif(TARGET VulkanMemoryAllocator::VulkanMemoryAllocator)
    set(VMA_TARGET VulkanMemoryAllocator::VulkanMemoryAllocator)
elseif(TARGET VulkanMemoryAllocator::Headers)
    set(VMA_TARGET VulkanMemoryAllocator::Headers)
else()
    message(FATAL_ERROR "The pinned VMA package has no supported imported target")
endif()
container_core_include(${VMA_TARGET} vk_mem_alloc.h CONTAINER_VMA_INCLUDE_DIR)
container_check_core_file("${CONTAINER_VMA_INCLUDE_DIR}/vk_mem_alloc.h"
    "41a5897caee36a46d636873a1f6a2518371d4d419cd299d40457e63bde64ecea")
container_stage_core_notice("${CONTAINER_VMA_INCLUDE_DIR}" vulkan-memory-allocator VMA-3.5.0-LICENSE.txt
    "52df2c03d6cfc9ffec13c9d3626c530fc9ce0cbe41d5ea3d10cd46edeb1aeb38")
set(CONTAINER_VMA_VERSION "3.5.0" CACHE INTERNAL "Verified selected VMA release" FORCE)
message(STATUS "Verified VMA ${CONTAINER_VMA_VERSION}: ${CONTAINER_VMA_INCLUDE_DIR}")

if(CONTAINER_VULKAN_CONTEXT_ONLY)
    return()
endif()

container_find_selected_package(entt)
_container_verify_selected_core(entt entt/config/version.h ENTT _container_entt_row)
file(CONFIGURE OUTPUT "${CMAKE_BINARY_DIR}/selected-ecs-json-dependencies.json"
    CONTENT "{\"libraries\":[${_container_entt_row},${_container_json_row}]}\n" @ONLY)
