if(CONTAINER_RUNTIME_ONLY)
    if(NOT COMMAND cmake_file_api)
        message(FATAL_ERROR "The generated runtime graph test needs CMake 3.27 or newer")
    endif()
    cmake_file_api(QUERY API_VERSION 1 CODEMODEL 2)
    set(_runtime_profile --runtime-only)
    set(_runtime_manifest "${CMAKE_BINARY_DIR}/test_results/scene_runtime/$<CONFIG>/installed/host.json")
    add_test(NAME installed_scene_runtime COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_LIST_DIR}/../validation/installed_scene_runtime.py"
        --build "${CMAKE_BINARY_DIR}" "--config=$<CONFIG>" --cmake "${CMAKE_COMMAND}"
        --manifest "${_runtime_manifest}")
    set_tests_properties(installed_scene_runtime PROPERTIES
        FIXTURES_SETUP installed_scene_runtime LABELS "cpu;sdk;vulkan" TIMEOUT 600)
    add_test(NAME scene_runtime_gpu COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_LIST_DIR}/../validation/scene_runtime_regression.py"
        --host "$<TARGET_FILE:scene_runtime_host>" --shaders "${COMPILED_SHADERS_DIR}"
        --manifest "${_runtime_manifest}" --output "${CMAKE_BINARY_DIR}/test_results/scene_runtime/$<CONFIG>")
    set_tests_properties(scene_runtime_gpu PROPERTIES FIXTURES_REQUIRED installed_scene_runtime
        LABELS "gpu;sdk;vulkan" TIMEOUT 300 SKIP_RETURN_CODE 77)
endif()
if(Python3_Interpreter_FOUND AND COMMAND cmake_file_api)
    add_test(NAME scene_runtime_boundaries COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_LIST_DIR}/check_scene_runtime_boundary.py"
        --build "${CMAKE_BINARY_DIR}" "--config=$<CONFIG>" ${_runtime_profile})
    set_tests_properties(scene_runtime_boundaries PROPERTIES LABELS "cpu;vulkan;architecture")
endif()
