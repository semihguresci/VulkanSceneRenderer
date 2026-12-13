include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
find_package(Threads REQUIRED)

add_library(ContainerCaptureClient STATIC
    $<TARGET_OBJECTS:VulkanSceneRenderer_launch>
    src/capture/LocalCapture.cpp
    src/capture/CaptureRecipe.cpp
    src/capture/CaptureBatchState.cpp
    src/capture/CaptureWorker.cpp
    src/utility/ContentFingerprint.cpp)
add_library(ContainerCapture::Client ALIAS ContainerCaptureClient)
set_target_properties(ContainerCaptureClient PROPERTIES EXPORT_NAME Client POSITION_INDEPENDENT_CODE ON)
target_compile_features(ContainerCaptureClient PUBLIC cxx_std_23)
target_include_directories(ContainerCaptureClient PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
target_link_libraries(ContainerCaptureClient PRIVATE
    "$<BUILD_INTERFACE:nlohmann_json::nlohmann_json>" Threads::Threads)
if(MSVC)
    target_compile_options(ContainerCaptureClient PRIVATE /fp:precise /utf-8)
elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(ContainerCaptureClient PRIVATE -ffp-contract=off)
endif()

add_executable(ContainerCapture src/capture/CaptureCli.cpp)
target_link_libraries(ContainerCapture PRIVATE ContainerCaptureClient nlohmann_json::nlohmann_json)
if(WIN32)
    target_compile_definitions(ContainerCaptureClient PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_compile_definitions(ContainerCapture PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()
if(MSVC)
    target_compile_options(ContainerCapture PRIVATE /utf-8)
endif()

set(_capture_config_dir "${CMAKE_INSTALL_LIBDIR}/cmake/ContainerCapture")
set(_capture_data_dir "${CMAKE_INSTALL_DATADIR}/ContainerCapture")
configure_package_config_file(
    "${CMAKE_CURRENT_LIST_DIR}/ContainerCaptureConfig.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/ContainerCaptureConfig.cmake"
    INSTALL_DESTINATION "${_capture_config_dir}"
    PATH_VARS CMAKE_INSTALL_BINDIR _capture_data_dir)
write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/ContainerCaptureConfigVersion.cmake"
    VERSION 1.0 COMPATIBILITY SameMajorVersion)

install(TARGETS ContainerCaptureClient EXPORT ContainerCaptureTargets
    ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}" COMPONENT Capture)
install(EXPORT ContainerCaptureTargets NAMESPACE ContainerCapture::
    DESTINATION "${_capture_config_dir}" COMPONENT Capture)
install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/ContainerCaptureConfig.cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/ContainerCaptureConfigVersion.cmake"
    DESTINATION "${_capture_config_dir}" COMPONENT Capture)
install(FILES include/Container/capture/LocalCapture.h
    DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/Container/capture" COMPONENT Capture)

# The headless renderer resolves its shaders and materials from its own directory.
install(TARGETS ContainerCapture ${PROJECT_NAME}
    RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}" COMPONENT Capture)
if(TARGET ContainerDracoWorker)
    install(TARGETS ContainerDracoWorker
        RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}" COMPONENT Capture)
endif()
install(DIRECTORY "${COMPILED_SHADERS_DIR}/"
    DESTINATION "${CMAKE_INSTALL_BINDIR}/spv_shaders" COMPONENT Capture
    FILES_MATCHING PATTERN "*.spv")
install(DIRECTORY "${CMAKE_BINARY_DIR}/materials/"
    DESTINATION "${CMAKE_INSTALL_BINDIR}/materials" COMPONENT Capture)
install(DIRECTORY "${CMAKE_BINARY_DIR}/third_party_licenses/"
    DESTINATION "${_capture_data_dir}/third_party_licenses" COMPONENT Capture OPTIONAL)
install(FILES LICENSE DESTINATION "${_capture_data_dir}" COMPONENT Capture)

if(WIN32)
    # The producer stages imported DLLs, the optional pinned loader and other
    # app-local runtime files beside the renderer. Package the DLLs for the
    # selected configuration from that directory.
    install(CODE "
        file(GLOB _capture_app_local_dlls LIST_DIRECTORIES false \"$<TARGET_FILE_DIR:${PROJECT_NAME}>/*.dll\")
        if(_capture_app_local_dlls)
            set(_capture_bin \"${CMAKE_INSTALL_BINDIR}\")
            if(NOT IS_ABSOLUTE \"\${_capture_bin}\")
                set(_capture_bin \"\${CMAKE_INSTALL_PREFIX}/\${_capture_bin}\")
            endif()
            file(INSTALL DESTINATION \"\${_capture_bin}\" TYPE FILE FILES \${_capture_app_local_dlls})
        endif()
    " COMPONENT Capture)
endif()

install(FILES python/container_capture/__init__.py
    DESTINATION "${_capture_data_dir}/python/container_capture" COMPONENT Capture)
install(FILES tools/renderer_launch_options.json
    DESTINATION "${_capture_data_dir}/tools" COMPONENT Capture)
install(FILES
    examples/local-capture/CMakeLists.txt
    examples/local-capture/main.cpp
    examples/local-capture/capture_runtime.h.in
    examples/local-capture/capture_example.py
    DESTINATION "${_capture_data_dir}/examples/local-capture" COMPONENT Capture)
