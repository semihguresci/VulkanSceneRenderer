# CMakeLists.txt in project-root
cmake_minimum_required(VERSION 3.23)

# Ensure MSVC targets link the correct C runtime (DLL variant).
# Required for VS 2026+ / MSVC 19.50+ where auto-linking may not
# inject the CRT libs unless the policy is explicitly set.
cmake_policy(SET CMP0091 NEW)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")

# Validate the selected ports before the toolchain can install them.
include(cmake/CheckSelectedDependencies.cmake)
# vcpkg resolves manifest features during project(), before dependencies load.
include(cmake/Options.cmake)
if(CONTAINER_VULKAN_CONTEXT_ONLY)
    set(VCPKG_MANIFEST_NO_DEFAULT_FEATURES ON)
    list(APPEND VCPKG_MANIFEST_FEATURES vulkan-context)
elseif(CONTAINER_RUNTIME_ONLY)
    set(VCPKG_MANIFEST_NO_DEFAULT_FEATURES ON)
    list(APPEND VCPKG_MANIFEST_FEATURES vulkan-context renderer)
    if(ENABLE_OPENVDB)
        list(APPEND VCPKG_MANIFEST_FEATURES openvdb)
    endif()
elseif(CONTAINER_CPU_ONLY)
    set(VCPKG_MANIFEST_NO_DEFAULT_FEATURES ON)
    if(ENABLE_TESTS)
        list(APPEND VCPKG_MANIFEST_FEATURES tests)
    endif()
elseif(ENABLE_OPENVDB)
    list(APPEND VCPKG_MANIFEST_FEATURES openvdb)
    list(REMOVE_DUPLICATES VCPKG_MANIFEST_FEATURES)
endif()

project(VulkanSceneRenderer)

# Set the C++ standard
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_SOURCE_DIR}/cmake")

if(CONTAINER_CPU_ONLY)
    if(BUILD_SHARED_LIBS)
        message(FATAL_ERROR "The CPU SDK supports static libraries. Configure with -DBUILD_SHARED_LIBS=OFF.")
    endif()
    include(cmake/CoreLibraryDependencies.cmake)
    if(MSVC)
        add_compile_options(/utf-8 /bigobj)
        add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN)
    endif()
    add_subdirectory(src)
    include(cmake/CpuSdk.cmake)
    if(ENABLE_TESTS)
        enable_testing()
        find_package(Python3 3.10 COMPONENTS Interpreter REQUIRED)
        include(tests/TestDependencies.cmake)
        include(tests/CpuComponents.cmake)
        include(tests/robotics/CpuBoundaries.cmake)
        add_test(NAME installed_cpu_sdk
            COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_SOURCE_DIR}/tests/validation/installed_cpu_sdk.py"
                --build "${CMAKE_BINARY_DIR}" "--config=$<CONFIG>"
                --cmake "${CMAKE_COMMAND}" --ctest "${CMAKE_CTEST_COMMAND}"
                --glm-dir "${glm_DIR}" --json-dir "${nlohmann_json_DIR}")
        set_tests_properties(installed_cpu_sdk PROPERTIES LABELS "cpu;sdk" TIMEOUT 600)
    endif()
    return()
endif()

# Both scene profiles expose a shared library backed by static archives.
# Set PIC before adding dependency targets as well as our own libraries.
if(NOT CONTAINER_VULKAN_CONTEXT_ONLY)
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)
endif()
if(CONTAINER_RUNTIME_ONLY AND BUILD_SHARED_LIBS)
    message(FATAL_ERROR "The scene runtime exports one shared library. Use -DBUILD_SHARED_LIBS=OFF for its implementation archives.")
endif()

# Include third-party dependencies
include(cmake/Dependencies.cmake)
if(CONTAINER_VULKAN_CONTEXT_ONLY AND MSVC)
    add_compile_options(/utf-8 /bigobj)
endif()

add_subdirectory(src)
if(CONTAINER_VULKAN_CONTEXT_ONLY)
    if(ENABLE_TESTS)
        enable_testing()
        find_package(Python3 3.10 COMPONENTS Interpreter REQUIRED)
        include(tests/platform/VulkanContext.cmake)
    endif()
    return()
endif()

# Shader compilation and asset generation (modular includes)
include(cmake/Shaders.cmake)
include(cmake/SceneRuntime.cmake)
if(CONTAINER_RUNTIME_ONLY)
    if(ENABLE_TESTS)
        enable_testing()
        find_package(Python3 3.10 COMPONENTS Interpreter REQUIRED)
        include(tests/platform/SceneRuntime.cmake)
    endif()
    return()
endif()
include(cmake/Assets.cmake)

# Main executable
add_executable(${PROJECT_NAME} main.cpp)

target_link_libraries(${PROJECT_NAME} PRIVATE
    VulkanSceneRenderer_launch
    VulkanSceneRenderer_Core
    VulkanSceneRenderer_a2ui
    VulkanSceneRenderer_robotics_sensors
    VulkanSceneRenderer_robotics_twin
)
container_stage_runtime_dlls(${PROJECT_NAME})
container_stage_fsr_runtime(${PROJECT_NAME})
container_stage_dlss_runtime(${PROJECT_NAME})
function(container_write_windows_build_identity target component)
    if(NOT WIN32)
        return()
    endif()
    set(identity "${CMAKE_BINARY_DIR}/release_identity/$<CONFIG>/${component}.json")
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND ${CMAKE_COMMAND}
            "-DEXECUTABLE=$<TARGET_FILE:${target}>"
            "-DCONFIGURATION=$<CONFIG>"
            "-DCOMPONENT=${component}"
            "-DCATALOG_SHA256=${CONTAINER_SELECTED_CATALOG_SHA256}"
            "-DREVISION_FILE=${CMAKE_BINARY_DIR}/src/RendererBuildRevision.txt"
            "-DOUTPUT_FILE=${identity}"
            -P "${CMAKE_SOURCE_DIR}/cmake/WriteWindowsBuildIdentity.cmake"
        BYPRODUCTS "${identity}"
        VERBATIM)
endfunction()
container_write_windows_build_identity(${PROJECT_NAME} renderer)
if(TARGET ContainerDracoWorker)
    add_dependencies(${PROJECT_NAME} ContainerDracoWorker)
    add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:ContainerDracoWorker>"
            "$<TARGET_FILE_DIR:${PROJECT_NAME}>/ContainerDracoWorker$<TARGET_FILE_SUFFIX:ContainerDracoWorker>"
        VERBATIM)
endif()
if(ENABLE_OPENVDB OR ENABLE_NANOVDB_IO)
    add_dependencies(${PROJECT_NAME} OpenVdbTool)
endif()
add_dependencies(${PROJECT_NAME} OpenVdbTransportRender)

target_include_directories(${PROJECT_NAME} PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

# Wire asset dependencies to the executable
if(TARGET shaders)
    add_dependencies(${PROJECT_NAME} shaders)
endif()
add_dependencies(${PROJECT_NAME} copy_materials)
add_dependencies(${PROJECT_NAME} generate_models)
if(TARGET copy_hdr)
    add_dependencies(${PROJECT_NAME} copy_hdr)
endif()

# Multi-configuration generators place the executable in Debug/Release while
# asset producers write to the build root. Stage assets on every build so shader
# changes are copied even when the executable does not need to be relinked.
if(CMAKE_CONFIGURATION_TYPES)
    add_custom_target(stage_runtime_assets
        COMMAND ${CMAKE_COMMAND} -E copy_directory
                "${COMPILED_SHADERS_DIR}"
                "$<TARGET_FILE_DIR:${PROJECT_NAME}>/spv_shaders"
        COMMAND ${CMAKE_COMMAND} -E copy_directory
                "${CMAKE_BINARY_DIR}/materials"
                "$<TARGET_FILE_DIR:${PROJECT_NAME}>/materials"
        COMMAND ${CMAKE_COMMAND} -E copy_directory
                "${MODELS_OUTPUT_DIR}"
                "$<TARGET_FILE_DIR:${PROJECT_NAME}>/models"
        COMMENT "Staging runtime assets beside the executable"
        VERBATIM
    )
    add_dependencies(stage_runtime_assets shaders copy_materials generate_models)
    add_dependencies(stage_runtime_assets OpenVdbTransportRender)
    if(TARGET copy_hdr)
        add_dependencies(stage_runtime_assets copy_hdr)
        add_custom_command(TARGET stage_runtime_assets POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_directory
                    "${CMAKE_BINARY_DIR}/hdr"
                    "$<TARGET_FILE_DIR:${PROJECT_NAME}>/hdr"
            VERBATIM
        )
    endif()
    add_dependencies(${PROJECT_NAME} stage_runtime_assets)
endif()

include(cmake/LocalCapture.cmake)
if(WIN32 AND MSVC)
    # CMake merges manifest sources with the linker-generated UAC manifest.
    target_sources(${PROJECT_NAME} PRIVATE cmake/WindowsLongPathAware.manifest)
    target_sources(ContainerCapture PRIVATE cmake/WindowsLongPathAware.manifest)
endif()
add_dependencies(ContainerCapture container_renderer_build_revision)
target_include_directories(ContainerCapture PRIVATE "${CMAKE_BINARY_DIR}/src")
target_compile_definitions(ContainerCapture PRIVATE CONTAINER_BUILD_CONFIG="$<CONFIG>")
container_write_windows_build_identity(ContainerCapture capture-cli)
target_link_libraries(VulkanSceneRenderer_renderer PRIVATE ContainerCaptureClient)

# Include the tests configuration
if(ENABLE_TESTS)
    include(${CMAKE_SOURCE_DIR}/tests/CMakeLists.tests.cmake)
    if(Python3_Interpreter_FOUND AND COMMAND cmake_file_api)
        cmake_file_api(QUERY API_VERSION 1 CODEMODEL 2)
        add_test(NAME robotics_module_boundaries
            COMMAND "${Python3_EXECUTABLE}" -B
                "${CMAKE_SOURCE_DIR}/tests/robotics/check_module_boundaries.py"
                --build "${CMAKE_BINARY_DIR}" "--config=$<CONFIG>"
                --physics "$<BOOL:${ENABLE_PHYSICS}>" --urdf "$<BOOL:${ENABLE_ROBOTICS_URDF}>")
        set_tests_properties(robotics_module_boundaries PROPERTIES LABELS "cpu;robotics")
    endif()
endif()




