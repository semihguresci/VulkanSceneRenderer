add_executable(vulkan_context_lifecycle "${CMAKE_CURRENT_LIST_DIR}/vulkan_context_lifecycle.cpp")
target_link_libraries(vulkan_context_lifecycle PRIVATE VulkanSceneRenderer_vulkan_context)
container_stage_vulkan_loader_runtime(vulkan_context_lifecycle)

if(CONTAINER_VULKAN_CONTEXT_ONLY)
    if(NOT COMMAND cmake_file_api)
        message(FATAL_ERROR "Vulkan context boundary tests require CMake 3.27 or newer")
    endif()
    cmake_file_api(QUERY API_VERSION 1 CODEMODEL 2)
    set(_context_profile --context-only)
endif()
if(Python3_Interpreter_FOUND)
    if(COMMAND cmake_file_api)
        add_test(NAME vulkan_context_boundaries COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_LIST_DIR}/check_vulkan_context_boundary.py"
            --build "${CMAKE_BINARY_DIR}" "--config=$<CONFIG>" ${_context_profile})
        set_tests_properties(vulkan_context_boundaries PROPERTIES LABELS "vulkan;cpu;architecture")
    endif()
    add_test(NAME vulkan_context_lifecycle COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_LIST_DIR}/../validation/vulkan_context_runtime_regression.py"
        --host "$<TARGET_FILE:vulkan_context_lifecycle>"
        --output "${CMAKE_BINARY_DIR}/test_results/vulkan_context/$<CONFIG>")
    set_tests_properties(vulkan_context_lifecycle PROPERTIES
        SKIP_RETURN_CODE 77 LABELS "vulkan;gpu;offscreen" TIMEOUT 180)
    if(WIN32)
        set_tests_properties(vulkan_context_lifecycle PROPERTIES ENVIRONMENT_MODIFICATION
            "PATH=path_list_prepend:$<TARGET_FILE_DIR:spdlog::spdlog>;PATH=path_list_prepend:$<TARGET_FILE_DIR:fmt::fmt>")
    endif()
endif()
