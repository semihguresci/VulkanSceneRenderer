add_library(VulkanSceneRenderer_fsr renderer/temporal/FsrUpscaler.cpp)
target_compile_features(VulkanSceneRenderer_fsr PUBLIC cxx_std_23)
target_include_directories(VulkanSceneRenderer_fsr PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/../include)
target_link_libraries(VulkanSceneRenderer_fsr PUBLIC Dep_VulkanCore)
if(CONTAINER_FSR_AVAILABLE)
    target_include_directories(VulkanSceneRenderer_fsr SYSTEM PRIVATE "${CONTAINER_FSR_INCLUDE_DIR}")
    target_compile_definitions(VulkanSceneRenderer_fsr PRIVATE CONTAINER_HAS_FSR_UPSCALER=1)
endif()

add_library(VulkanSceneRenderer_dlss
    renderer/temporal/DlssNgx.cpp
    renderer/temporal/DlssUpscaler.cpp
    renderer/pathtracing/ReferenceDlssReconstructor.cpp)
target_compile_features(VulkanSceneRenderer_dlss PUBLIC cxx_std_23)
target_include_directories(VulkanSceneRenderer_dlss PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/../include)
target_link_libraries(VulkanSceneRenderer_dlss PUBLIC Dep_VulkanCore)
if(CONTAINER_DLSS_AVAILABLE OR CONTAINER_DLSS_RR_AVAILABLE)
    target_include_directories(VulkanSceneRenderer_dlss SYSTEM PRIVATE "${CONTAINER_DLSS_INCLUDE_DIR}")
    target_compile_definitions(VulkanSceneRenderer_dlss PRIVATE CONTAINER_HAS_DLSS_SDK=1)
    target_link_libraries(VulkanSceneRenderer_dlss PRIVATE advapi32 user32
        optimized "${CONTAINER_DLSS_LIBRARY}" debug "${CONTAINER_DLSS_DEBUG_LIBRARY}")
endif()
if(CONTAINER_DLSS_AVAILABLE)
    target_compile_definitions(VulkanSceneRenderer_dlss PRIVATE CONTAINER_HAS_DLSS_UPSCALER=1)
endif()
if(CONTAINER_DLSS_RR_AVAILABLE)
    target_compile_definitions(VulkanSceneRenderer_dlss PRIVATE CONTAINER_HAS_DLSS_RAY_RECONSTRUCTION=1)
endif()

add_library(VulkanSceneRenderer_vulkan_context
    renderer/core/ScreenshotCaptureRecorder.cpp
    renderer/resources/CommandBufferManager.cpp
    renderer/platform/VulkanContext.cpp
    renderer/platform/VulkanContextInitializer.cpp
)
target_compile_features(VulkanSceneRenderer_vulkan_context PUBLIC cxx_std_23)
target_link_libraries(VulkanSceneRenderer_vulkan_context
    PUBLIC VulkanSceneRenderer_vulkan_device Dep_VulkanCore Dep_Math VulkanSceneRenderer_log
    PRIVATE VulkanSceneRenderer_dlss VulkanSceneRenderer_fsr)
if(CONTAINER_VK_OIDN_AVAILABLE)
    target_compile_definitions(VulkanSceneRenderer_vulkan_context PRIVATE CONTAINER_HAS_VK_OIDN=1)
endif()
