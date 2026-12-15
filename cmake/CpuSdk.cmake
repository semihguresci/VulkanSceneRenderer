include("${CMAKE_CURRENT_LIST_DIR}/SdkPackage.cmake")
container_install_sdk_package(CpuSdk)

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
    utility/ReviewProject.h utility/ReviewObjectSession.h utility/InspectionCharacteristics.h
    utility/BimConstructionSchedule.h utility/BimTakeoff.h utility/ReviewHandoff.h
    utility/BimCoordination.h utility/BimCoordinationReport.h)
container_install_cpu_component(VulkanSceneRenderer_robotics_clock Clock robotics/SimClock.h)
# Preserve the build's GLM flags while resolving the headers from the consumer's prefix.
set_target_properties(Dep_Math PROPERTIES EXPORT_NAME _DriveMath)
install(TARGETS Dep_Math EXPORT DriveTargets COMPONENT CpuSdk)
container_install_cpu_component(VulkanSceneRenderer_robotics_drive Drive robotics/DifferentialDrive.h)

container_selected_library(nlohmann-json _sdk_json)
string(JSON _sdk_json_notice GET "${_sdk_json}" notice)
install(FILES docs/cpu-sdk.md DESTINATION "${_sdk_data_dir}" COMPONENT CpuSdk)
install(FILES
    "${CMAKE_BINARY_DIR}/third_party_licenses/GLM-${CONTAINER_GLM_VERSION}-LICENSE.txt"
    "${CMAKE_BINARY_DIR}/third_party_licenses/${_sdk_json_notice}"
    DESTINATION "${_sdk_data_dir}/third_party_licenses" COMPONENT CpuSdk)
install(FILES examples/cpu-sdk/CMakeLists.txt examples/cpu-sdk/main.cpp
    examples/cpu-sdk/version.cpp examples/cpu-sdk/inspection.gltf
    DESTINATION "${_sdk_data_dir}/examples/cpu-sdk" COMPONENT CpuSdk)
