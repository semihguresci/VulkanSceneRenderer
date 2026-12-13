# Device-free desktop validation. The CPU-only SDK never configures Slang.
set(_abi_dir "${SHADER_ABI_DIR}/$<CONFIG>")
set(_abi_inputs
    include/Container/common/CommonMath.h
    include/Container/common/CommonVulkan.h
    include/Container/utility/SceneData.h
    include/Container/utility/MaterialSamplerKey.h
    include/Container/renderer/lighting/LightPushConstants.h
    include/Container/renderer/lighting/EnvironmentPresentation.h
    include/Container/renderer/lighting/AtmosphereLutData.h
    include/Container/renderer/pipeline/RasterShaderInterface.h
    src/utility/SceneManager.cpp
    src/renderer/lighting/LightingManager.cpp
    src/renderer/lighting/DdgiManager.cpp
    src/renderer/resources/FrameResourceManager.cpp
    src/renderer/pipeline/GraphicsPipelineBuilder.cpp
    cmake/Shaders.cmake cmake/ShaderDependencies.cmake
    tests/validation/shader_abi/Contracts.cmake
    tests/validation/shader_abi/host.cpp tests/validation/shader_abi/HostTypes.h
    tests/validation/shader_abi/inventory.json tests/validation/shader_abi/evidence.py)
add_executable(shader_abi_host "${SHADER_ABI_SOURCE}/host.cpp")
target_include_directories(shader_abi_host PRIVATE "${CMAKE_SOURCE_DIR}/include")
target_link_libraries(shader_abi_host PRIVATE Dep_Math Dep_VulkanCore nlohmann_json::nlohmann_json)
target_compile_features(shader_abi_host PRIVATE cxx_std_23)
target_compile_definitions(shader_abi_host PRIVATE
    SHADER_ABI_BUILD_ID="${SHADER_ABI_BUILD_ID}" SHADER_ABI_CONFIG="$<CONFIG>")

# Include the effective flags in the manifest dependencies even when a build
# system would otherwise leave a linked host probe untouched.
set(_abi_flags "${CMAKE_CXX_FLAGS}")
foreach(_config IN ITEMS Debug Release RelWithDebInfo MinSizeRel)
    string(TOUPPER "${_config}" _upper)
    string(APPEND _abi_flags " $<$<CONFIG:${_config}>:${CMAKE_CXX_FLAGS_${_upper}}>")
endforeach()
file(GENERATE OUTPUT "${_abi_dir}/host-inputs.txt" CONTENT
"${SHADER_ABI_BUILD_ID}
$<CONFIG>
${CMAKE_CXX_COMPILER} ${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}
${_abi_flags};$<TARGET_PROPERTY:shader_abi_host,COMPILE_OPTIONS>
$<TARGET_PROPERTY:shader_abi_host,COMPILE_DEFINITIONS>
$<TARGET_PROPERTY:shader_abi_host,INCLUDE_DIRECTORIES>
${_abi_flags};$<TARGET_PROPERTY:VulkanSceneRenderer_renderer,COMPILE_OPTIONS>
$<TARGET_PROPERTY:VulkanSceneRenderer_renderer,COMPILE_DEFINITIONS>
${_abi_flags};$<TARGET_PROPERTY:VulkanSceneRenderer_scene,COMPILE_OPTIONS>
$<TARGET_PROPERTY:VulkanSceneRenderer_scene,COMPILE_DEFINITIONS>
$<JOIN:${_abi_inputs},\n>
" CONDITION "$<COMPILE_LANGUAGE:CXX>" TARGET shader_abi_host NEWLINE_STYLE UNIX)

set(_abi_modules)
set(_abi_recipes)
foreach(_name IN LISTS SHADER_ABI_VARIANTS)
    list(APPEND _abi_modules "${COMPILED_SHADERS_DIR}/${_name}")
    list(APPEND _abi_recipes "${SHADER_ABI_DIR}/recipes/${_name}.txt")
endforeach()
set(_abi_python "${Python3_EXECUTABLE}" -B)
add_custom_command(OUTPUT "${_abi_dir}/host.json"
    COMMAND ${_abi_python} "${SHADER_ABI_SOURCE}/evidence.py" host "${CMAKE_BINARY_DIR}"
            "$<CONFIG>" "$<TARGET_FILE:shader_abi_host>"
    DEPENDS shader_abi_host "${_abi_dir}/host-inputs.txt" ${_abi_inputs} ${_abi_recipes}
    VERBATIM)
set(_abi_args --build "${CMAKE_BINARY_DIR}" --config "$<CONFIG>")
set(_abi_identity --build-id "${SHADER_ABI_BUILD_ID}" --host "$<TARGET_FILE:shader_abi_host>" --cmake "${CMAKE_COMMAND}")
set(_abi_check ${_abi_python} "${SHADER_ABI_SOURCE}/check.py" ${_abi_args}
    ${_abi_identity})
# A standard desktop build must also leave all inputs available for CTest.
add_custom_target(shader_interface_inputs ALL
    DEPENDS "${_abi_dir}/host.json" ${_abi_modules})
add_custom_target(shader_interfaces
    COMMAND ${_abi_check}
    DEPENDS shader_interface_inputs
    COMMENT "Comparing compiled raster shaders and C++ layouts"
    VERBATIM)
add_test(NAME shader_interfaces COMMAND ${_abi_check})
add_test(NAME shader_interface_mutations
    COMMAND ${_abi_python} "${SHADER_ABI_SOURCE}/test_compiled_mutations.py" ${_abi_args})
add_test(NAME shader_interface_evidence
    COMMAND ${_abi_python} "${SHADER_ABI_SOURCE}/test_evidence.py" ${_abi_args}
        ${_abi_identity})
set_tests_properties(shader_interfaces shader_interface_mutations shader_interface_evidence
    PROPERTIES LABELS "renderer;shader-abi;cpu" TIMEOUT 180)
