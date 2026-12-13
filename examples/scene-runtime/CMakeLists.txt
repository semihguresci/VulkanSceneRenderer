cmake_minimum_required(VERSION 3.23)
project(SceneHost LANGUAGES CXX)
find_package(VulkanSceneRenderer 1.0 CONFIG REQUIRED COMPONENTS Runtime)
add_executable(scene_runtime_host main.cpp)
target_link_libraries(scene_runtime_host PRIVATE VulkanSceneRenderer::Runtime)
add_custom_command(TARGET scene_runtime_host POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${VulkanSceneRenderer_RUNTIME_SHADER_DIR}"
        "$<TARGET_FILE_DIR:scene_runtime_host>/spv_shaders"
    VERBATIM)
