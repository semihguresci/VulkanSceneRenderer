include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
include("${CMAKE_CURRENT_LIST_DIR}/SelectedDependencyCatalog.cmake")

# Keep package compatibility tied to the public product version.
set(_version_header "${CMAKE_CURRENT_SOURCE_DIR}/include/Container/ContainerCore.h")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_version_header}")
file(STRINGS "${_version_header}" _version_line REGEX "constexpr Version kLibraryVersion")
if(NOT _version_line MATCHES "kLibraryVersion[{]([0-9]+), *([0-9]+), *([0-9]+)[}]")
    message(FATAL_ERROR "Cannot determine the CPU SDK version from ${_version_header}")
endif()
set(_sdk_version "${CMAKE_MATCH_1}.${CMAKE_MATCH_2}.${CMAKE_MATCH_3}")
set(_sdk_config_dir "${CMAKE_INSTALL_LIBDIR}/cmake/VulkanSceneRenderer")
set(_sdk_data_dir "${CMAKE_INSTALL_DATADIR}/VulkanSceneRenderer")

function(container_install_cpu_component target component)
    set_target_properties(${target} PROPERTIES EXPORT_NAME "${component}")
    install(TARGETS ${target} EXPORT "${component}Targets"
        ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}" COMPONENT CpuSdk
        INCLUDES DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
    install(EXPORT "${component}Targets" NAMESPACE VulkanSceneRenderer::
        DESTINATION "${_sdk_config_dir}" COMPONENT CpuSdk)
    foreach(header IN LISTS ARGN)
        get_filename_component(directory "${header}" DIRECTORY)
        install(FILES "include/Container/${header}"
            DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/Container/${directory}" COMPONENT CpuSdk)
    endforeach()
endfunction()

container_install_cpu_component(VulkanSceneRenderer_fingerprint Foundation
    ContainerCore.h utility/ContentFingerprint.h utility/ModelImportCancellation.h)
container_install_cpu_component(VulkanSceneRenderer_review_project ReviewProject
    utility/ReviewProject.h utility/ReviewObjectSession.h utility/InspectionCharacteristics.h utility/BimConstructionSchedule.h)
container_install_cpu_component(VulkanSceneRenderer_robotics_clock Clock robotics/SimClock.h)
# Preserve the build's GLM flags while resolving the headers from the consumer's prefix.
set_target_properties(Dep_Math PROPERTIES EXPORT_NAME _DriveMath)
install(TARGETS Dep_Math EXPORT DriveTargets COMPONENT CpuSdk)
container_install_cpu_component(VulkanSceneRenderer_robotics_drive Drive robotics/DifferentialDrive.h)

# Resolve the catalog at build time so SDK consumers only need the installed
# component and its matching public dependency.
container_selected_library(nlohmann-json _sdk_json)
string(JSON _sdk_json_package GET "${_sdk_json}" package)
string(JSON _sdk_json_target GET "${_sdk_json}" target)
string(JSON _sdk_json_notice GET "${_sdk_json}" notice)
configure_package_config_file(
    "${CMAKE_CURRENT_LIST_DIR}/VulkanSceneRendererConfig.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/VulkanSceneRendererConfig.cmake"
    INSTALL_DESTINATION "${_sdk_config_dir}")
write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/VulkanSceneRendererConfigVersion.cmake"
    VERSION "${_sdk_version}" COMPATIBILITY SameMajorVersion)
install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/VulkanSceneRendererConfig.cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/VulkanSceneRendererConfigVersion.cmake"
    DESTINATION "${_sdk_config_dir}" COMPONENT CpuSdk)
install(FILES LICENSE docs/cpu-sdk.md DESTINATION "${_sdk_data_dir}" COMPONENT CpuSdk)
install(FILES
    "${CMAKE_BINARY_DIR}/third_party_licenses/GLM-${CONTAINER_GLM_VERSION}-LICENSE.txt"
    "${CMAKE_BINARY_DIR}/third_party_licenses/${_sdk_json_notice}"
    DESTINATION "${_sdk_data_dir}/third_party_licenses" COMPONENT CpuSdk)
install(FILES examples/cpu-sdk/CMakeLists.txt examples/cpu-sdk/main.cpp
    examples/cpu-sdk/version.cpp examples/cpu-sdk/inspection.gltf
    DESTINATION "${_sdk_data_dir}/examples/cpu-sdk" COMPONENT CpuSdk)
