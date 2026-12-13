# Only included by the CPU profile with tests enabled.
if(NOT COMMAND cmake_file_api)
    message(FATAL_ERROR "CPU boundary tests require CMake 3.27 or newer for cmake_file_api")
endif()
cmake_file_api(QUERY API_VERSION 1 CODEMODEL 2)

# A single final link exposes the runtime dependencies of all the static modules
# in the File API, including those without a separate command-line tool.
add_executable(cpu_header_consumer "${CMAKE_CURRENT_LIST_DIR}/cpu_header_consumer.cpp")
add_test(NAME cpu_header_consumer COMMAND cpu_header_consumer)

# Compile headers one at a time against only their owning target's public usage
# requirements. A graphics SDK already present on the host must not mask a leak.
function(check_cpu_headers module)
    set(target cpu_headers_${module})
    add_library(${target} OBJECT)
    set_target_properties(${target} PROPERTIES UNITY_BUILD OFF DISABLE_PRECOMPILE_HEADERS ON)
    target_link_libraries(${target} PRIVATE VulkanSceneRenderer_${module})
    foreach(header IN LISTS ARGN)
        set(source "${CMAKE_CURRENT_BINARY_DIR}/cpu-headers/${header}.cpp")
        file(GENERATE OUTPUT "${source}" CONTENT
"#include <Container/${header}.h>
#if defined(VK_VERSION_1_0) || defined(VMA_VULKAN_VERSION) || defined(IMGUI_VERSION) || defined(GLFW_VERSION_MAJOR)
#error Graphics headers reached CPU public header ${header}
#endif
")
        target_sources(${target} PRIVATE "${source}")
    endforeach()
    target_link_libraries(cpu_header_consumer PRIVATE ${target} VulkanSceneRenderer_${module})
endfunction()

check_cpu_headers(launch launch/LaunchRequest)
check_cpu_headers(fingerprint utility/ContentFingerprint utility/DerivedAssetCache utility/PersistentPipelineCache)
check_cpu_headers(review_project utility/ReviewProject utility/ReviewProjectRecovery
    utility/BimConstructionSchedule utility/InspectionCharacteristics)
check_cpu_headers(robotics_clock robotics/SimClock)
check_cpu_headers(robotics_scene geometry/Vertex geometry/Mesh geometry/Model geometry/DotBimLoader
    robotics/RoboticsScene robotics/RoboticsSceneManifest robotics/BimSceneSourceManifest robotics/BimSensorLabels)
check_cpu_headers(robotics_collision_geometry robotics/BimCollisionGeometry robotics/BimWalkability
    robotics/BimNavigationMap)
check_cpu_headers(robotics_usd robotics/RoboticsOpenUsd)
check_cpu_headers(robotics_drive robotics/DifferentialDrive robotics/DifferentialDriveActuation)
check_cpu_headers(robotics_sensors robotics/SensorCamera robotics/DriveSensors robotics/RaycastLidar
    robotics/GltfSensorLabels)
check_cpu_headers(robotics_dataset robotics/RoboticsDataset)
check_cpu_headers(robotics_twin robotics/TwinTelemetry robotics/TwinIngest)

add_test(NAME robotics_module_boundaries
    COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_LIST_DIR}/check_module_boundaries.py"
        --build "${CMAKE_BINARY_DIR}" "--config=$<CONFIG>" --physics 0 --urdf 0 --cpu-only)
add_test(NAME robotics_module_boundaries_negative
    COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_LIST_DIR}/test_module_boundaries.py"
        --build "${CMAKE_BINARY_DIR}" "--config=$<CONFIG>")
set_tests_properties(cpu_header_consumer robotics_module_boundaries robotics_module_boundaries_negative
    PROPERTIES LABELS "cpu;robotics;boundaries" TIMEOUT 30)
