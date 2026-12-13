include("${CMAKE_CURRENT_LIST_DIR}/SdkPackage.cmake")
container_install_sdk_package(RuntimeSdk)

set_target_properties(VulkanSceneRenderer_scene_runtime PROPERTIES EXPORT_NAME Runtime)
install(TARGETS VulkanSceneRenderer_scene_runtime EXPORT RuntimeTargets
    RUNTIME_DEPENDENCY_SET SceneRuntimeDependencies
    RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}" COMPONENT RuntimeSdk
    LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}" COMPONENT RuntimeSdk
    ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}" COMPONENT RuntimeSdk
    INCLUDES DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
install(EXPORT RuntimeTargets NAMESPACE VulkanSceneRenderer::
    DESTINATION "${_sdk_config_dir}" COMPONENT RuntimeSdk)

# Resolve the shared library's actual imports. Other targets can put unrelated
# DLLs beside it, and those must stay out of an installed runtime.
if(WIN32)
    install(RUNTIME_DEPENDENCY_SET SceneRuntimeDependencies
        DESTINATION "${CMAKE_INSTALL_BINDIR}" COMPONENT RuntimeSdk
        DIRECTORIES "$<TARGET_FILE_DIR:VulkanSceneRenderer_scene_runtime>"
        PRE_EXCLUDE_REGEXES "^[Aa][Pp][Ii]-[Mm][Ss]-" "^[Ee][Xx][Tt]-[Mm][Ss]-"
            "^[Mm][Ss][Vv][Cc][Pp]" "^[Vv][Cc][Rr][Uu][Nn][Tt][Ii][Mm][Ee]"
            "^[Cc][Oo][Nn][Cc][Rr][Tt]" "^[Uu][Cc][Rr][Tt][Bb][Aa][Ss][Ee]"
            "^[Vv][Uu][Ll][Kk][Aa][Nn]-1[.]"
        POST_EXCLUDE_REGEXES "[/\\][Ww][Ii][Nn][Dd][Oo][Ww][Ss][/\\][Ss][Yy][Ss][Tt][Ee][Mm]32[/\\]")
    # The system Vulkan loader is a prerequisite unless an explicitly pinned
    # loader was verified and staged by container_stage_runtime_dlls().
    if(CONTAINER_VULKAN_LOADER_AVAILABLE)
        install(FILES "$<TARGET_FILE_DIR:VulkanSceneRenderer_scene_runtime>/vulkan-1.dll"
            DESTINATION "${CMAKE_INSTALL_BINDIR}" COMPONENT RuntimeSdk)
    endif()
elseif(APPLE OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
    if(APPLE)
        set_property(TARGET VulkanSceneRenderer_scene_runtime PROPERTY INSTALL_RPATH "@loader_path")
    else()
        set_property(TARGET VulkanSceneRenderer_scene_runtime PROPERTY INSTALL_RPATH "$ORIGIN")
    endif()
    install(RUNTIME_DEPENDENCY_SET SceneRuntimeDependencies
        DESTINATION "${CMAKE_INSTALL_LIBDIR}" COMPONENT RuntimeSdk
        PRE_EXCLUDE_REGEXES "^libvulkan[.]"
        POST_EXCLUDE_REGEXES "^/(usr/)?lib(64)?/" "^/System/Library/")
endif()

install(FILES include/Container/renderer/runtime/SceneRuntime.h
    DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/Container/renderer/runtime" COMPONENT RuntimeSdk)
install(FILES ${_runtime_shaders}
    DESTINATION "${_sdk_data_dir}/spv_shaders" COMPONENT RuntimeSdk)
install(FILES examples/scene-runtime/CMakeLists.txt examples/scene-runtime/main.cpp
    DESTINATION "${_sdk_data_dir}/examples/scene-runtime" COMPONENT RuntimeSdk)
install(FILES docs/adr/0002-vulkan-runtime-boundary.md
    DESTINATION "${_sdk_data_dir}" COMPONENT RuntimeSdk)
install(DIRECTORY "${CMAKE_BINARY_DIR}/third_party_licenses/"
    DESTINATION "${_sdk_data_dir}/third_party_licenses" COMPONENT RuntimeSdk
    PATTERN "selected-active-dependencies.json" EXCLUDE
    PATTERN "glfw3-*" EXCLUDE PATTERN "imgui-*" EXCLUDE PATTERN "GTest-*" EXCLUDE)
foreach(package IN ITEMS manifold Clipper2 mikktspace tinyxml2)
    if(${package}_DIR AND EXISTS "${${package}_DIR}/copyright")
        install(FILES "${${package}_DIR}/copyright"
            DESTINATION "${_sdk_data_dir}/third_party_licenses" COMPONENT RuntimeSdk
            RENAME "${package}-copyright.txt")
    endif()
endforeach()
find_file(_earcut_notice copyright NO_DEFAULT_PATH NO_CACHE PATHS
    "${earcut_hpp_DIR}/../earcut-hpp" "${CONTAINER_EARCUT_INCLUDE_DIR}/../share/earcut-hpp")
if(_earcut_notice)
    install(FILES "${_earcut_notice}" DESTINATION "${_sdk_data_dir}/third_party_licenses"
        COMPONENT RuntimeSdk RENAME "earcut-hpp-copyright.txt")
endif()
