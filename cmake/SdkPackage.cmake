include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
include("${CMAKE_CURRENT_LIST_DIR}/SelectedDependencyCatalog.cmake")

# Both SDK profiles install identical package metadata. Their component
# exports can coexist in one prefix, in either installation order.
set(_sdk_config_dir "${CMAKE_INSTALL_LIBDIR}/cmake/VulkanSceneRenderer")
set(_sdk_data_dir "${CMAKE_INSTALL_DATADIR}/VulkanSceneRenderer")

function(container_install_sdk_package component)
    set(_version_header "${CMAKE_CURRENT_SOURCE_DIR}/include/Container/ContainerCore.h")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_version_header}")
    file(STRINGS "${_version_header}" _version_line REGEX "constexpr Version kLibraryVersion")
    if(NOT _version_line MATCHES "kLibraryVersion[{]([0-9]+), *([0-9]+), *([0-9]+)[}]")
        message(FATAL_ERROR "Cannot determine the SDK version from ${_version_header}")
    endif()
    set(_sdk_version "${CMAKE_MATCH_1}.${CMAKE_MATCH_2}.${CMAKE_MATCH_3}")
    container_selected_library(nlohmann-json _sdk_json)
    string(JSON _sdk_json_package GET "${_sdk_json}" package)
    string(JSON _sdk_json_target GET "${_sdk_json}" target)
    configure_package_config_file(
        "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/VulkanSceneRendererConfig.cmake.in"
        "${CMAKE_CURRENT_BINARY_DIR}/VulkanSceneRendererConfig.cmake"
        INSTALL_DESTINATION "${_sdk_config_dir}" PATH_VARS _sdk_data_dir)
    write_basic_package_version_file(
        "${CMAKE_CURRENT_BINARY_DIR}/VulkanSceneRendererConfigVersion.cmake"
        VERSION "${_sdk_version}" COMPATIBILITY SameMajorVersion)
    install(FILES
        "${CMAKE_CURRENT_BINARY_DIR}/VulkanSceneRendererConfig.cmake"
        "${CMAKE_CURRENT_BINARY_DIR}/VulkanSceneRendererConfigVersion.cmake"
        DESTINATION "${_sdk_config_dir}" COMPONENT "${component}")
    install(FILES LICENSE DESTINATION "${_sdk_data_dir}" COMPONENT "${component}")
endfunction()
