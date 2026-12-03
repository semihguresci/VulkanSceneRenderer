if(NOT DEFINED PROJECT_SOURCE_DIR_FOR_TEST OR PROJECT_SOURCE_DIR_FOR_TEST STREQUAL "")
    message(FATAL_ERROR "PROJECT_SOURCE_DIR_FOR_TEST must point at the repository root.")
endif()

if(NOT DEFINED TEST_WORK_DIR OR TEST_WORK_DIR STREQUAL "")
    set(TEST_WORK_DIR "${CMAKE_CURRENT_BINARY_DIR}/shaders_incremental_config_tests")
endif()
file(TO_CMAKE_PATH "${TEST_WORK_DIR}" TEST_WORK_DIR)

set(shader_cmake "${PROJECT_SOURCE_DIR_FOR_TEST}/cmake/Shaders.cmake")
if(NOT EXISTS "${shader_cmake}")
    message(FATAL_ERROR "Expected shader script at ${shader_cmake}.")
endif()

file(REMOVE_RECURSE "${TEST_WORK_DIR}")
file(MAKE_DIRECTORY
    "${TEST_WORK_DIR}/fixture/shaders"
    "${TEST_WORK_DIR}/fixture/tests/shaders"
    "${TEST_WORK_DIR}/fixture/include/Container/renderer/debug"
    "${TEST_WORK_DIR}/explicit compiler"
    "${TEST_WORK_DIR}/fake-vulkan/Bin"
    "${TEST_WORK_DIR}/path-compiler")

file(TO_CMAKE_PATH "${shader_cmake}" shader_cmake_for_include)
file(WRITE "${TEST_WORK_DIR}/fixture/CMakeLists.txt"
    "cmake_minimum_required(VERSION 3.23)\n"
    "project(ShaderFixture LANGUAGES NONE)\n"
    "include(\"${shader_cmake_for_include}\")\n")

file(WRITE "${TEST_WORK_DIR}/fixture/shaders/gbuffer.slang"
    "void vertMain() {}\n"
    "void fragMain() {}\n")
file(WRITE "${TEST_WORK_DIR}/fixture/shaders/forward_opaque.slang"
    "void vertMain() {}\n"
    "void fragMain() {}\n")
foreach(shader IN ITEMS surface_normals wireframe_fallback normal_validation)
    file(WRITE "${TEST_WORK_DIR}/fixture/shaders/${shader}.slang"
        "void vertMain() {}\nvoid geomMain() {}\nvoid fragMain() {}\n")
endforeach()
file(WRITE "${TEST_WORK_DIR}/fixture/shaders/reference_pathtrace.slang"
    "void computeMain() {}\nvoid raygenMain() {}\nvoid missMain() {}\nvoid closestHitMain() {}\nvoid anyHitMain() {}\n")
file(WRITE "${TEST_WORK_DIR}/fixture/shaders/reference_restir.slang"
    "void restirPrepareMain() {}\n")
file(WRITE "${TEST_WORK_DIR}/fixture/shaders/brdf_common.slang"
    "float fixtureCommon() { return 1.0; }\n")
file(WRITE "${TEST_WORK_DIR}/fixture/include/Container/renderer/debug/SelectionStrokeKernel.h" "// fixture\n")
foreach(shader IN ITEMS deferred_directional point_light tiled_lighting wireframe_debug forward_transparent forward_sky geometry_debug gaussian_splats)
    file(WRITE "${TEST_WORK_DIR}/fixture/shaders/${shader}.slang"
        "void vertMain() {}\nvoid fragMain() {}\n")
endforeach()
foreach(shader IN ITEMS screen_reflections hiz_generate volumetric_fog tile_light_cull oit_native_compose_msaa openvdb_volume)
    file(WRITE "${TEST_WORK_DIR}/fixture/shaders/${shader}.slang" "void computeMain() {}\n")
endforeach()
foreach(shader IN ITEMS scene_texture_sampling camera_projection light_edit lighting_scratch)
    file(WRITE "${TEST_WORK_DIR}/fixture/tests/shaders/${shader}_contract.slang" "void computeMain() {}\n")
endforeach()

set(invocation_log "${TEST_WORK_DIR}/slangc_invocations.txt")
set(fake_driver "${TEST_WORK_DIR}/fake_compile.cmake")
file(WRITE "${fake_driver}" [=[
cmake_minimum_required(VERSION 3.23)
set(arguments)
math(EXPR last_argument "${CMAKE_ARGC} - 1")
foreach(index RANGE 4 ${last_argument})
    list(APPEND arguments "${CMAKE_ARGV${index}}")
endforeach()
string(JOIN " " invocation ${arguments})
file(LOCK "$ENV{FAKE_SLANGC_LOG}.lock" TIMEOUT 20)
file(APPEND "$ENV{FAKE_SLANGC_LOG}" "${invocation}\n")
file(LOCK "$ENV{FAKE_SLANGC_LOG}.lock" RELEASE)
list(GET arguments 0 source)
set(output "")
set(depfile "")
set(reflection "")
set(destination "")
foreach(argument IN LISTS arguments)
    if(destination)
        set(${destination} "${argument}")
        set(destination "")
    elseif(argument STREQUAL "-o")
        set(destination output)
    elseif(argument STREQUAL "-depfile")
        set(destination depfile)
    elseif(argument STREQUAL "-reflection-json")
        set(destination reflection)
    endif()
endforeach()
if(NOT output OR NOT depfile)
    message(FATAL_ERROR "Fake compiler requires output and depfile arguments")
endif()
file(WRITE "${output}" "fixture SPIR-V\n")
file(TO_CMAKE_PATH "${source}" source)
string(REPLACE " " "\\ " source "${source}")
file(WRITE "${depfile}" "${output}: ${source}\n")
if(reflection)
    file(WRITE "${reflection}" "{}\n")
endif()
]=])

if(WIN32)
    set(fake_slangc "${TEST_WORK_DIR}/explicit compiler/slangc.cmd")
    set(sdk_slangc "${TEST_WORK_DIR}/fake-vulkan/Bin/slangc.exe")
    set(path_slangc "${TEST_WORK_DIR}/path-compiler/slangc.exe")
    file(WRITE "${fake_slangc}"
        "@echo off\r\n"
        "\"${CMAKE_COMMAND}\" -P \"${fake_driver}\" -- %*\r\n"
        "exit /b %ERRORLEVEL%\r\n")
else()
    set(fake_slangc "${TEST_WORK_DIR}/explicit compiler/slangc")
    set(sdk_slangc "${TEST_WORK_DIR}/fake-vulkan/Bin/slangc")
    set(path_slangc "${TEST_WORK_DIR}/path-compiler/slangc")
    file(WRITE "${fake_slangc}"
        "#!/bin/sh\n"
        "exec \"${CMAKE_COMMAND}\" -P \"${fake_driver}\" -- \"$@\"\n")
    file(CHMOD "${fake_slangc}"
        PERMISSIONS
            OWNER_READ OWNER_WRITE OWNER_EXECUTE
            GROUP_READ GROUP_EXECUTE
            WORLD_READ WORLD_EXECUTE)
endif()

# Selection-only fallback compilers deliberately fail on shader arguments if
# invoked. Windows find_program discovers .exe files rather than .cmd wrappers;
# a renamed CMake executable is sufficient for these configuration-only cases.
# The incremental build must actually use the explicit compiler to succeed.
foreach(fallback_compiler IN ITEMS "${sdk_slangc}" "${path_slangc}")
    if(WIN32)
        file(COPY_FILE "${CMAKE_COMMAND}" "${fallback_compiler}")
    else()
        file(WRITE "${fallback_compiler}" "#!/bin/sh\nexit 91\n")
        file(CHMOD "${fallback_compiler}"
            PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE
                GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
    endif()
endforeach()

function(count_slang_invocations output_var)
    if(EXISTS "${invocation_log}")
        file(STRINGS "${invocation_log}" invocations)
        list(LENGTH invocations count)
    else()
        set(count 0)
    endif()
    set(${output_var} "${count}" PARENT_SCOPE)
endfunction()

function(expect_output_invocations expected_count)
    file(STRINGS "${invocation_log}" invocations)
    foreach(expected_output IN LISTS ARGN)
        set(count 0)
        foreach(invocation IN LISTS invocations)
            string(FIND "${invocation}" "${expected_output}" output_position)
            if(NOT output_position EQUAL -1)
                math(EXPR count "${count} + 1")
            endif()
        endforeach()
        if(NOT count EQUAL expected_count)
            message(FATAL_ERROR
                "Expected ${expected_output} to compile ${expected_count} times, "
                "but observed ${count} invocations.")
        endif()
    endforeach()
endfunction()

set(ENV{VULKAN_SDK} "${TEST_WORK_DIR}/fake-vulkan")
set(ENV{FAKE_SLANGC_LOG} "${invocation_log}")

function(configure_shader_fixture build_directory expected_compiler)
    set(configure_command "${CMAKE_COMMAND}"
        -S "${TEST_WORK_DIR}/fixture" -B "${build_directory}" ${ARGN})
    if(DEFINED TEST_CMAKE_GENERATOR AND NOT TEST_CMAKE_GENERATOR STREQUAL "")
        list(APPEND configure_command -G "${TEST_CMAKE_GENERATOR}")
    endif()
    if(DEFINED TEST_CMAKE_MAKE_PROGRAM AND NOT TEST_CMAKE_MAKE_PROGRAM STREQUAL "")
        list(APPEND configure_command "-DCMAKE_MAKE_PROGRAM:FILEPATH=${TEST_CMAKE_MAKE_PROGRAM}")
    endif()

    execute_process(COMMAND ${configure_command}
        RESULT_VARIABLE configure_result OUTPUT_VARIABLE configure_stdout
        ERROR_VARIABLE configure_stderr)
    if(NOT configure_result EQUAL 0)
        message(FATAL_ERROR
            "Expected shader fixture project to configure.\n"
            "stdout:\n${configure_stdout}\n"
            "stderr:\n${configure_stderr}")
    endif()
    file(STRINGS "${build_directory}/CMakeCache.txt" compiler_cache
        REGEX "^SLANGC_EXECUTABLE:FILEPATH=")
    if(NOT compiler_cache STREQUAL "SLANGC_EXECUTABLE:FILEPATH=${expected_compiler}")
        message(FATAL_ERROR "Expected compiler ${expected_compiler}, got ${compiler_cache}")
    endif()
    string(FIND "${configure_stdout}" "Slang compiler: ${expected_compiler}" compiler_log)
    if(compiler_log EQUAL -1)
        message(FATAL_ERROR "Chosen Slang compiler was not logged: ${configure_stdout}")
    endif()
endfunction()

configure_shader_fixture("${TEST_WORK_DIR}/build" "${fake_slangc}"
    "-DSLANGC_EXECUTABLE:FILEPATH=${fake_slangc}")
# Omit -D on a second configure to prove the existing selection survives too.
configure_shader_fixture("${TEST_WORK_DIR}/build" "${fake_slangc}")
configure_shader_fixture("${TEST_WORK_DIR}/sdk-fallback" "${sdk_slangc}")
configure_shader_fixture("${TEST_WORK_DIR}/empty-fallback" "${sdk_slangc}"
    "-DSLANGC_EXECUTABLE:FILEPATH=")

set(ENV{VULKAN_SDK} "${TEST_WORK_DIR}/missing-vulkan")
set(saved_path "$ENV{PATH}")
if(WIN32)
    set(ENV{PATH} "${TEST_WORK_DIR}/path-compiler;$ENV{PATH}")
else()
    set(ENV{PATH} "${TEST_WORK_DIR}/path-compiler:$ENV{PATH}")
endif()
configure_shader_fixture("${TEST_WORK_DIR}/path-fallback" "${path_slangc}")
set(ENV{PATH} "${saved_path}")
set(ENV{VULKAN_SDK} "${TEST_WORK_DIR}/fake-vulkan")

execute_process(
    COMMAND "${CMAKE_COMMAND}" --build "${TEST_WORK_DIR}/build" --target shaders
    RESULT_VARIABLE first_build_result
    OUTPUT_VARIABLE first_build_stdout
    ERROR_VARIABLE first_build_stderr
)
if(NOT first_build_result EQUAL 0)
    message(FATAL_ERROR
        "Expected first shader build to succeed.\n"
        "stdout:\n${first_build_stdout}\n"
        "stderr:\n${first_build_stderr}")
endif()

set(spv_dir "${TEST_WORK_DIR}/build/spv_shaders")
set(forward_opaque_outputs
    forward_opaque.vert.spv
    forward_opaque.frag.spv
    forward_opaque_ray.frag.spv
    forward_opaque_no_ddgi.frag.spv
    forward_opaque_ray_no_ddgi.frag.spv
    forward_opaque_ssr.frag.spv
    forward_opaque_ssr_no_ddgi.frag.spv
    forward_opaque_ssr_ray.frag.spv
    forward_opaque_ssr_ray_no_ddgi.frag.spv)
set(expected_outputs
        gbuffer.vert.spv
        gbuffer.frag.spv
        wireframe_debug.vert.spv
        wireframe_debug.frag.spv
        wireframe_fallback.vert.spv
        wireframe_fallback.geom.spv
        wireframe_fallback.frag.spv
        bim_floor_plan_display_depth.frag.spv
        bim_section_grid_display_depth.frag.spv
        bim_native_oit.frag.spv
        bim_native_oit_msaa.frag.spv
        bim_issue_marker_oit.frag.spv
        bim_issue_marker_oit_msaa.frag.spv
        ${forward_opaque_outputs}
        forward_sky.vert.spv
        forward_sky.frag.spv
        forward_sky_ssr.frag.spv
        forward_transparent.vert.spv
        forward_transparent.frag.spv
        forward_transparent_msaa.frag.spv
        gaussian_splats.vert.spv
        gaussian_splats.frag.spv
        gaussian_splats_msaa.vert.spv
        gaussian_splats_msaa.frag.spv
        geometry_debug.vert.spv
        geometry_debug.frag.spv
        geometry_debug_oit.frag.spv
        geometry_debug_oit_msaa.frag.spv
        normal_validation.vert.spv
        normal_validation.geom.spv
        normal_validation.frag.spv
        normal_validation_oit.frag.spv
        normal_validation_oit_msaa.frag.spv
        surface_normals.vert.spv
        surface_normals.geom.spv
        surface_normals.frag.spv
        surface_normals_oit.frag.spv
        surface_normals_oit_msaa.frag.spv
        surface_normals_oit_msaa.geom.spv
        tile_light_cull.comp.spv
        tile_light_cull_msaa.comp.spv
        oit_native_compose_msaa.comp.spv
        oit_native_compose_msaa_layers.comp.spv
        screen_reflections.comp.spv
        screen_reflections_ray.comp.spv
        screen_reflections_msaa.comp.spv
        screen_reflections_msaa_ray.comp.spv
        screen_reflections_forward.comp.spv
        screen_reflections_forward_ray.comp.spv
        screen_reflections_forward_msaa.comp.spv
        screen_reflections_forward_msaa_ray.comp.spv
        hiz_generate.comp.spv
        screen_reflections_hiz.comp.spv
        screen_reflections_hiz_msaa.comp.spv
        volumetric_fog_inject.comp.spv
        volumetric_fog_integrate.comp.spv
        volumetric_fog_composite.comp.spv
        volumetric_fog_composite_msaa.comp.spv
        volumetric_fog_composite_msaa_layers.comp.spv
        openvdb_volume.comp.spv
        openvdb_volume_msaa.comp.spv
        openvdb_volume_msaa_layers.comp.spv
        openvdb_volume_msaa_fog.comp.spv
        openvdb_volume_msaa_fog_layers.comp.spv
        deferred_directional.vert.spv
        deferred_directional.frag.spv
        deferred_directional_no_ddgi.frag.spv
        deferred_directional_msaa.frag.spv
        deferred_directional_msaa_no_ddgi.frag.spv
        point_light.vert.spv
        point_light.frag.spv
        point_light_no_ddgi.frag.spv
        tiled_lighting.vert.spv
        tiled_lighting.frag.spv
        tiled_lighting_no_ddgi.frag.spv
        tiled_lighting_msaa.frag.spv
        tiled_lighting_msaa_no_ddgi.frag.spv
        reference_pathtrace.comp.spv
        reference_pathtrace.rgen.spv
        reference_pathtrace.rmiss.spv
        reference_pathtrace.rchit.spv
        reference_pathtrace.rahit.spv
        reference_restir_prepare.comp.spv
        reference_restir_trace.comp.spv
        scene_texture_sampling_contract.comp.spv
        camera_projection_contract.comp.spv
        light_edit_contract.comp.spv
        lighting_scratch_contract.comp.spv)
foreach(expected_output IN LISTS expected_outputs)
    if(NOT EXISTS "${spv_dir}/${expected_output}")
        message(FATAL_ERROR "Expected shader output ${expected_output} to be generated.")
    endif()
endforeach()

if(EXISTS "${spv_dir}/brdf_common.vert.spv" OR EXISTS "${spv_dir}/brdf_common.frag.spv")
    message(FATAL_ERROR "Include-only shader brdf_common.slang was compiled as a render shader.")
endif()

count_slang_invocations(first_invocation_count)
list(LENGTH expected_outputs expected_invocation_count)
if(NOT first_invocation_count EQUAL expected_invocation_count)
    message(FATAL_ERROR
        "Expected first shader build to compile ${expected_invocation_count} "
        "outputs once, but observed ${first_invocation_count} invocations.")
endif()
expect_output_invocations(1 ${expected_outputs})

file(STRINGS "${invocation_log}" invocations)
foreach(invocation IN LISTS invocations)
    string(FIND "${invocation}" "hiz_generate.slang" hiz_source)
    if(NOT hiz_source EQUAL -1)
        string(FIND "${invocation}" "screen_reflections_hiz" reflection_hiz_output)
        string(FIND "${invocation}" "-DHIZ_REFLECTION_NEAREST=1" reflection_hiz_define)
        if((reflection_hiz_output EQUAL -1 AND NOT reflection_hiz_define EQUAL -1) OR
           (NOT reflection_hiz_output EQUAL -1 AND reflection_hiz_define EQUAL -1))
            message(FATAL_ERROR "Unexpected reflection Hi-Z variant flags: ${invocation}")
        endif()
    endif()
    if(invocation MATCHES "screen_reflections_forward" AND
       NOT invocation MATCHES "-DSCREEN_REFLECTION_FORWARD=1")
        message(FATAL_ERROR "Forward reflection variant is missing its input define: ${invocation}")
    endif()
    if(invocation MATCHES "forward_(opaque|sky)_ssr" AND
       NOT invocation MATCHES "-DFORWARD_SSR_INPUTS=1")
        message(FATAL_ERROR "Forward opaque input export is missing its define: ${invocation}")
    endif()
    string(FIND "${invocation}" "forward_opaque.slang" forward_source)
    if(forward_source EQUAL -1)
        continue()
    endif()
    string(REGEX MATCH "forward_opaque(_ssr)?_ray" ray_output "${invocation}")
    string(FIND "${invocation}" "-DFORWARD_RAY_QUERY=1" ray_define)
    string(FIND "${invocation}" "-capability spvRayQueryKHR" ray_capability)
    if(ray_output)
        if(ray_define EQUAL -1 OR ray_capability EQUAL -1)
            message(FATAL_ERROR
                "Forward ray variant must enable its define and ray-query capability: ${invocation}")
        endif()
    elseif(NOT ray_define EQUAL -1 OR NOT ray_capability EQUAL -1)
        message(FATAL_ERROR
            "Forward ray compiler flags leaked into a baseline shader: ${invocation}")
    endif()
endforeach()

execute_process(
    COMMAND "${CMAKE_COMMAND}" --build "${TEST_WORK_DIR}/build" --target shaders
    RESULT_VARIABLE second_build_result
    OUTPUT_VARIABLE second_build_stdout
    ERROR_VARIABLE second_build_stderr
)
if(NOT second_build_result EQUAL 0)
    message(FATAL_ERROR
        "Expected second shader build to succeed.\n"
        "stdout:\n${second_build_stdout}\n"
        "stderr:\n${second_build_stderr}")
endif()

count_slang_invocations(second_invocation_count)
if(NOT second_invocation_count EQUAL first_invocation_count)
    message(FATAL_ERROR
        "Expected unchanged shader target to be incremental, but fake slangc "
        "invocations changed from ${first_invocation_count} to "
        "${second_invocation_count}.")
endif()

file(APPEND "${TEST_WORK_DIR}/fixture/shaders/gbuffer.slang"
    "float changedFixtureValue() { return 2.0; }\n")

execute_process(
    COMMAND "${CMAKE_COMMAND}" --build "${TEST_WORK_DIR}/build" --target shaders
    RESULT_VARIABLE changed_build_result
    OUTPUT_VARIABLE changed_build_stdout
    ERROR_VARIABLE changed_build_stderr
)
if(NOT changed_build_result EQUAL 0)
    message(FATAL_ERROR
        "Expected changed shader build to succeed.\n"
        "stdout:\n${changed_build_stdout}\n"
        "stderr:\n${changed_build_stderr}")
endif()

count_slang_invocations(changed_invocation_count)
math(EXPR changed_invocation_delta
    "${changed_invocation_count} - ${second_invocation_count}")
if(NOT changed_invocation_delta EQUAL 2)
    message(FATAL_ERROR
        "Expected changing gbuffer.slang to rebuild only vert/frag outputs, "
        "but fake slangc invocation delta was ${changed_invocation_delta}.")
endif()
expect_output_invocations(2 gbuffer.vert.spv gbuffer.frag.spv)
expect_output_invocations(1 ${forward_opaque_outputs})

file(APPEND "${TEST_WORK_DIR}/fixture/shaders/forward_opaque.slang"
    "float changedForwardFixtureValue() { return 3.0; }\n")

execute_process(
    COMMAND "${CMAKE_COMMAND}" --build "${TEST_WORK_DIR}/build" --target shaders
    RESULT_VARIABLE forward_changed_build_result
    OUTPUT_VARIABLE forward_changed_build_stdout
    ERROR_VARIABLE forward_changed_build_stderr
)
if(NOT forward_changed_build_result EQUAL 0)
    message(FATAL_ERROR
        "Expected changed forward shader build to succeed.\n"
        "stdout:\n${forward_changed_build_stdout}\n"
        "stderr:\n${forward_changed_build_stderr}")
endif()

count_slang_invocations(forward_changed_invocation_count)
math(EXPR forward_changed_invocation_delta
    "${forward_changed_invocation_count} - ${changed_invocation_count}")
list(LENGTH forward_opaque_outputs expected_forward_changes)
if(NOT forward_changed_invocation_delta EQUAL expected_forward_changes)
    message(FATAL_ERROR
        "Expected changing forward_opaque.slang to rebuild only its vertex and "
        "fragment variants, but fake slangc invocation "
        "delta was ${forward_changed_invocation_delta}.")
endif()
expect_output_invocations(2 gbuffer.vert.spv gbuffer.frag.spv ${forward_opaque_outputs})
set(unchanged_outputs ${expected_outputs})
list(REMOVE_ITEM unchanged_outputs gbuffer.vert.spv gbuffer.frag.spv ${forward_opaque_outputs})

file(APPEND "${TEST_WORK_DIR}/fixture/shaders/hiz_generate.slang"
    "float changedHiZFixtureValue() { return 4.0; }\n")
execute_process(
    COMMAND "${CMAKE_COMMAND}" --build "${TEST_WORK_DIR}/build" --target shaders
    RESULT_VARIABLE hiz_changed_build_result
    OUTPUT_VARIABLE hiz_changed_build_stdout
    ERROR_VARIABLE hiz_changed_build_stderr
)
if(NOT hiz_changed_build_result EQUAL 0)
    message(FATAL_ERROR
        "Expected changed Hi-Z shader build to succeed.\n"
        "stdout:\n${hiz_changed_build_stdout}\n"
        "stderr:\n${hiz_changed_build_stderr}")
endif()
count_slang_invocations(hiz_changed_invocation_count)
math(EXPR hiz_changed_invocation_delta
    "${hiz_changed_invocation_count} - ${forward_changed_invocation_count}")
if(NOT hiz_changed_invocation_delta EQUAL 3)
    message(FATAL_ERROR
        "Expected changing hiz_generate.slang to rebuild its culling and reflection variants, "
        "but fake slangc invocation delta was ${hiz_changed_invocation_delta}.")
endif()
expect_output_invocations(2 hiz_generate.comp.spv screen_reflections_hiz.comp.spv screen_reflections_hiz_msaa.comp.spv)
list(REMOVE_ITEM unchanged_outputs hiz_generate.comp.spv screen_reflections_hiz.comp.spv screen_reflections_hiz_msaa.comp.spv)
expect_output_invocations(1 ${unchanged_outputs})
