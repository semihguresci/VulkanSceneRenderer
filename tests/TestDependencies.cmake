find_package(GTest 1.18.0 EXACT CONFIG REQUIRED)
container_core_include(GTest::gtest gtest/gtest.h CONTAINER_GTEST_INCLUDE_DIR)
set(_container_googletest_pins
    "gtest/gtest-assertion-result.h|c6264d766e880c30452da03c1cf783230f7152233612f13cebff6177f6527cec"
    "gtest/gtest-death-test.h|d70139e593088f79c9f25ba528ce212fab3cdf9c350fb3cceaa91e1e94d6af00"
    "gtest/gtest-matchers.h|7116aca6c9c224d8015bf74866e21994231f972a1af3bfceb6dc88e13e48690f"
    "gtest/gtest-message.h|26f2e9ea9dc21b63eb78d4d3eed423ed00f28bdc6fccc735cff94da0e9c8c55f"
    "gtest/gtest-param-test.h|7a246e017cb84010ae4bad5b6f789fb16941b4e46a130ffb8de9f328fa19ee78"
    "gtest/gtest-printers.h|69428a5fa909fd7f8f3bfe1d4f1a8be9a260375bceab738b8813fa4c2f5c9ff4"
    "gtest/gtest-spi.h|490f165098688c18d053a4ba57b2812bd97535b90af514f5a916116a230374ef"
    "gtest/gtest-test-part.h|2ba7bcb638f82889a619d52a5e28d4f9dc0aefd718a590beabd35cce8c27550a"
    "gtest/gtest-typed-test.h|d5c7a2853a4f250cd172f7d4218298f6aa9aa2df219210231e4877cd91bc7790"
    "gtest/gtest.h|c6f886e33c2e426d6f634112b12b0041aa0bad85b9f897be853b083c14aea169"
    "gtest/gtest_pred_impl.h|85e850e735a42ebb5f9a01a018708c1c0b9b7d83c94b14b7d5d29512c00b6ffd"
    "gtest/gtest_prod.h|3c6301ef533db8686e474dd5a0de4d98a31cbb630e2273f712472d1be25aa261"
    "gtest/internal/custom/gtest-port.h|5e06747c9e8b86e9d841fabd61c2f045b2bb1133716f127be4a963ced1c44e01"
    "gtest/internal/custom/gtest-printers.h|b95afda2426e8c4f09c11d3296d522fb336b248c0da7e078388db4bb072c2166"
    "gtest/internal/custom/gtest.h|21d20a1c64ea38c20c4b12337c261a1a18989d2a30710a83dfb5cd9a3bb3c55e"
    "gtest/internal/custom/README.md|608ec5ac574a6e64e4fc2f4bce2cfc7ff753a04d6822d6ff96e43fff51c6ccc1"
    "gtest/internal/gtest-death-test-internal.h|5a81ad35daf1049940c677b38c908945040cc25f07366b3ddf577ce72d8c44f1"
    "gtest/internal/gtest-filepath.h|584be91365316bf97fa7e3fd9f21f595919c48691f0c87071d2b7f739aaabcc0"
    "gtest/internal/gtest-internal.h|57b904e1b1763a9ac5f381db3717a92e285e707adf093d0f17c5cfc9603a6f34"
    "gtest/internal/gtest-param-util.h|869ec29efd36f14b75446b06de5bd58491da2b77575d092e67cab3583bb10e7a"
    "gtest/internal/gtest-port-arch.h|58ca63b3540d7752466cd34b6c87f9fb5605f5aa620fdabe0179e82f0c12e556"
    "gtest/internal/gtest-port.h|19d5e5bfcba9fb952e46352218d626f6e1778ed5f6186cc6770bcfc7d8a672d0"
    "gtest/internal/gtest-string.h|794b59f7afd2fbfb9fdfd133244903b4904e39d16d45253a85f1b89c196285ac"
    "gtest/internal/gtest-type-util.h|94336b1703807db6d9d2b729b5a30cf53016fd236b14774af118467d27f94ad8"
)
foreach(_pin IN LISTS _container_googletest_pins)
    string(REPLACE "|" ";" _pair "${_pin}")
    list(GET _pair 0 _relative)
    list(GET _pair 1 _expected)
    container_check_core_file("${CONTAINER_GTEST_INCLUDE_DIR}/${_relative}" "${_expected}")
endforeach()
# GoogleTest is development-only. Keep its separate receipt outside the runtime catalog.
find_file(_gtest_notice copyright NO_CACHE NO_DEFAULT_PATH PATHS "${CONTAINER_GTEST_INCLUDE_DIR}/../share/gtest")
if(NOT _gtest_notice)
    message(FATAL_ERROR "The selected gtest prefix lacks its authentic copyright")
endif()
container_check_core_file("${_gtest_notice}"
    "9702de7e4117a8e2b20dafab11ffda58c198aede066406496bef670d40a22138")
configure_file("${_gtest_notice}" "${CMAKE_BINARY_DIR}/third_party_licenses/GTest-1.18.0-LICENSE.txt" COPYONLY)
set(CONTAINER_GTEST_VERSION "1.18.0" CACHE INTERNAL "Verified test-only GoogleTest release" FORCE)
file(SHA256 "${CMAKE_BINARY_DIR}/third_party_licenses/GTest-1.18.0-LICENSE.txt" _gtest_raw)
file(CONFIGURE OUTPUT "${CMAKE_BINARY_DIR}/selected-test-dependencies.json"
    CONTENT "{\"libraries\":[{\"name\":\"gtest\",\"version\":\"1.18.0\",\"notice\":\"GTest-1.18.0-LICENSE.txt\",\"sha256\":\"${_gtest_raw}\"}]}\n" @ONLY)

find_package(Threads REQUIRED)

set(TESTS_DIR "${CMAKE_SOURCE_DIR}/tests")
set(TEST_RESULTS_DIR "${CMAKE_BINARY_DIR}/test_results")
file(MAKE_DIRECTORY ${TEST_RESULTS_DIR})

# ── Helper function ──────────────────────────────────────────────────────────
# add_custom_test(TARGET_NAME SOURCE_FILE SHADER_DIR TEST_RESULTS_DIR [deps...])
#
# Creates a GTest executable with consistent properties.  Dependencies are
# passed as additional arguments after TEST_RESULTS_DIR.
# If SHADER_DIR is empty (""), the post-build shader copy step is skipped.
function(add_custom_test TARGET_NAME SOURCE_FILE SHADER_DIR TEST_RESULTS_DIR)
    set(extra_deps ${ARGN})

    add_executable(${TARGET_NAME} ${SOURCE_FILE})

    target_link_libraries(${TARGET_NAME} PRIVATE
        ${extra_deps}
        GTest::gtest
        GTest::gtest_main
    )

    target_include_directories(${TARGET_NAME} PRIVATE
        ${CMAKE_SOURCE_DIR}/include
    )

    set_target_properties(${TARGET_NAME} PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/tests
        RUNTIME_OUTPUT_DIRECTORY_DEBUG ${CMAKE_BINARY_DIR}/tests
        RUNTIME_OUTPUT_DIRECTORY_RELEASE ${CMAKE_BINARY_DIR}/tests
        RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO ${CMAKE_BINARY_DIR}/tests
        RUNTIME_OUTPUT_DIRECTORY_MINSIZEREL ${CMAKE_BINARY_DIR}/tests
        CXX_STANDARD 23
        CXX_STANDARD_REQUIRED ON
        CXX_EXTENSIONS OFF
    )

    add_test(
        NAME ${TARGET_NAME}
        COMMAND ${TARGET_NAME} --gtest_output=xml:${TEST_RESULTS_DIR}/${TARGET_NAME}.xml
    )

    if(NOT CONTAINER_CPU_ONLY)
        container_stage_runtime_dlls(${TARGET_NAME})
    elseif(WIN32)
        # Shared GTest can come from its own prefix. Leave the runtime tree untouched.
        set_tests_properties(${TARGET_NAME} PROPERTIES ENVIRONMENT_MODIFICATION
            "PATH=path_list_prepend:$<TARGET_FILE_DIR:GTest::gtest>")
    endif()

    # Copy shaders only when a shader directory is provided.
    if(NOT "${SHADER_DIR}" STREQUAL "")
        add_custom_command(
            TARGET ${TARGET_NAME} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_directory
                ${SHADER_DIR}
                $<TARGET_FILE_DIR:${TARGET_NAME}>/shaders
            COMMENT "Copying shaders to output directory for ${TARGET_NAME}"
        )
    endif()
endfunction()
