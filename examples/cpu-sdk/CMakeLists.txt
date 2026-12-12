cmake_minimum_required(VERSION 3.23)
project(CpuSdkExample LANGUAGES CXX)

find_package(VulkanSceneRenderer 1.0 CONFIG REQUIRED COMPONENTS Foundation ReviewProject Clock Drive)
find_package(nlohmann_json 3.12.0 EXACT CONFIG REQUIRED)

add_executable(cpu_sdk_example main.cpp version.cpp)
set_target_properties(cpu_sdk_example PROPERTIES UNITY_BUILD OFF)
target_compile_features(cpu_sdk_example PRIVATE cxx_std_23)
target_link_libraries(cpu_sdk_example PRIVATE
    nlohmann_json::nlohmann_json
    VulkanSceneRenderer::Foundation
    VulkanSceneRenderer::ReviewProject
    VulkanSceneRenderer::Clock
    VulkanSceneRenderer::Drive)

configure_file(inspection.gltf cpu-sdk-data/inspection.gltf COPYONLY)
enable_testing()
add_test(NAME cpu_sdk_example COMMAND cpu_sdk_example)
