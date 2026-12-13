# The installed boundary is a small C++ facade over the same archive the
# editor uses. Only the two production geometry stages are needed by this host.
set(_runtime_shaders
    "${COMPILED_SHADERS_DIR}/geometry_debug.vert.spv"
    "${COMPILED_SHADERS_DIR}/geometry_debug.frag.spv")
add_custom_target(scene_runtime_shaders DEPENDS ${_runtime_shaders})
add_library(VulkanSceneRenderer_scene_runtime SHARED src/renderer/runtime/SceneRuntime.cpp)
add_library(VulkanSceneRenderer::Runtime ALIAS VulkanSceneRenderer_scene_runtime)
target_compile_features(VulkanSceneRenderer_scene_runtime PUBLIC cxx_std_23)
target_include_directories(VulkanSceneRenderer_scene_runtime PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>")
target_compile_definitions(VulkanSceneRenderer_scene_runtime PRIVATE CONTAINER_BUILD_SCENE_RUNTIME)
target_link_libraries(VulkanSceneRenderer_scene_runtime PRIVATE VulkanSceneRenderer_runtime)
add_dependencies(VulkanSceneRenderer_scene_runtime scene_runtime_shaders)
container_stage_runtime_dlls(VulkanSceneRenderer_scene_runtime)
add_executable(scene_runtime_host examples/scene-runtime/main.cpp)
target_link_libraries(scene_runtime_host PRIVATE VulkanSceneRenderer::Runtime)
if(CONTAINER_RUNTIME_ONLY)
    include("${CMAKE_CURRENT_LIST_DIR}/InstallSceneRuntime.cmake")
else()
    # Keep the independent host and its DLL out of the desktop package.
    set_target_properties(scene_runtime_host VulkanSceneRenderer_scene_runtime PROPERTIES
        EXCLUDE_FROM_ALL TRUE RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/scene-runtime")
endif()
