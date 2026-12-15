# ─────────────────────────────────────────────────────────────────────────────
# Phase 2: Decomposed utility sub-libraries
#
# The former monolithic VulkanSceneRenderer_utility (16 files) is now split into
# six focused libraries.  Header files stay in include/Container/utility/ to
# avoid mass-renaming #include paths across the project.
# ─────────────────────────────────────────────────────────────────────────────

set(_UTILITY_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../include/")

# ── 1. Logging ───────────────────────────────────────────────────────────────
add_library(VulkanSceneRenderer_log
    Logger.cpp
)
target_compile_features(VulkanSceneRenderer_log PUBLIC cxx_std_23)
target_include_directories(VulkanSceneRenderer_log PUBLIC
    ${_UTILITY_INCLUDE_DIR}
)
target_link_libraries(VulkanSceneRenderer_log PUBLIC
    Dep_Logging
    Dep_VulkanCore
)

# ── 2. Vulkan device lifecycle ───────────────────────────────────────────────
add_library(VulkanSceneRenderer_vulkan_device
    DynamicRendering.cpp
    VulkanObjects.cpp
    VulkanDevice.cpp
    VulkanInstance.cpp
    SwapChainManager.cpp
    FrameSyncManager.cpp
)
target_compile_features(VulkanSceneRenderer_vulkan_device PUBLIC cxx_std_23)
target_include_directories(VulkanSceneRenderer_vulkan_device PUBLIC
    ${_UTILITY_INCLUDE_DIR}
)
target_link_libraries(VulkanSceneRenderer_vulkan_device PUBLIC
    Dep_VulkanCore
    Dep_Math
)
target_link_libraries(VulkanSceneRenderer_vulkan_device PRIVATE
    VulkanSceneRenderer_dlss
    VulkanSceneRenderer_log
)
if(CONTAINER_VULKAN_CONTEXT_ONLY)
    return()
endif()

# ── 3. GPU resources (memory, buffers, textures, pipelines) ──────────────────
add_library(VulkanSceneRenderer_gpu_resource
    AllocationManager.cpp
    AllocationManagerTextures.cpp
    GeometryUploadBatch.cpp
    TextureMipUpload.cpp
    VulkanMemoryManager.cpp
    vma_impl.cpp
    TextureManager.cpp
    MaterialSamplerKey.cpp
    TextureSamplingPlan.cpp
    TextureImageOwnership.cpp
    PipelineManager.cpp
)
target_compile_features(VulkanSceneRenderer_gpu_resource PUBLIC cxx_std_23)
target_include_directories(VulkanSceneRenderer_gpu_resource PUBLIC
    ${_UTILITY_INCLUDE_DIR}
)
target_link_libraries(VulkanSceneRenderer_gpu_resource PUBLIC
    nlohmann_json::nlohmann_json
    Dep_VulkanCore
    Dep_Math
    Dep_SceneIO
    VulkanSceneRenderer_vulkan_device
    VulkanSceneRenderer_texture_codecs
)

# ── 4. Window + input ───────────────────────────────────────────────────────
if(NOT CONTAINER_RUNTIME_ONLY)
add_library(VulkanSceneRenderer_window
    WindowManager.cpp
    InputManager.cpp
)
target_compile_features(VulkanSceneRenderer_window PUBLIC cxx_std_23)
target_include_directories(VulkanSceneRenderer_window PUBLIC
    ${_UTILITY_INCLUDE_DIR}
)
target_link_libraries(VulkanSceneRenderer_window PUBLIC
    Dep_VulkanCore
    Dep_Math
    Dep_Windowing
)
endif()

# ── 5. Scene (graph, materials, scene manager) ──────────────────────────────
add_library(VulkanSceneRenderer_scene
    SceneManager.cpp
    SceneManagerCameras.cpp
    SceneManagerCameraPoses.cpp
    SceneManagerLinkedAssets.cpp
    SceneManagerMerge.cpp
    SceneManagerMaterials.cpp
    SceneManagerOpacityMicromaps.cpp
    SceneManagerMaterialResources.cpp
    SceneManagerSourceResources.cpp
    ../renderer/bim/BimMetadata.cpp
    SceneGraph.cpp
    ../scene/GeometryAlignment.cpp
    MaterialBindingAuthoring.cpp
    MaterialTailReferences.cpp
    ResourceLifecycle.cpp
      TextureResourceLifecycle.cpp
    SceneNodeAuthoringPolicy.cpp
    GraphCloneProjection.cpp
    MaterialManager.cpp
    MaterialXIntegration.cpp
    GltfMaterialConversion.cpp
    GltfRuntimeMaterialAuthoring.cpp
    GltfSourceMaterialExport.cpp
    GltfTextureResources.cpp
    GltfSceneInstancing.cpp
    GltfSceneSelection.cpp
    GltfMergeGraph.cpp
)
target_compile_features(VulkanSceneRenderer_scene PUBLIC cxx_std_23)
target_include_directories(VulkanSceneRenderer_scene PUBLIC
    ${_UTILITY_INCLUDE_DIR}
)
target_link_libraries(VulkanSceneRenderer_scene PUBLIC
    Dep_VulkanCore
    Dep_Math
    Dep_SceneIO
    Dep_Material
    VulkanSceneRenderer_gpu_resource
    VulkanSceneRenderer_geometry
)

if(CONTAINER_RUNTIME_ONLY)
    return()
endif()

# ── 6. UI (ImGui) ───────────────────────────────────────────────────────────
add_library(VulkanSceneRenderer_gpu_hardware_monitor
    ../renderer/core/GpuHardwareMonitor.cpp
)
target_compile_features(VulkanSceneRenderer_gpu_hardware_monitor PUBLIC cxx_std_23)
target_include_directories(VulkanSceneRenderer_gpu_hardware_monitor PUBLIC ${_UTILITY_INCLUDE_DIR})
target_link_libraries(VulkanSceneRenderer_gpu_hardware_monitor PUBLIC Dep_VulkanCore nlohmann_json::nlohmann_json)
if(WIN32)
    target_link_libraries(VulkanSceneRenderer_gpu_hardware_monitor PRIVATE shell32 ole32 uuid)
elseif(CMAKE_DL_LIBS)
    target_link_libraries(VulkanSceneRenderer_gpu_hardware_monitor PRIVATE ${CMAKE_DL_LIBS})
endif()

find_package(tinyxml2 CONFIG REQUIRED)
add_library(VulkanSceneRenderer_a2ui A2uiSurface.cpp A2uiGpuTiming.cpp)
target_compile_features(VulkanSceneRenderer_a2ui PUBLIC cxx_std_23)
target_include_directories(VulkanSceneRenderer_a2ui PUBLIC ${_UTILITY_INCLUDE_DIR})
target_link_libraries(VulkanSceneRenderer_a2ui PUBLIC nlohmann_json::nlohmann_json)

find_package(Threads REQUIRED)
add_library(VulkanSceneRenderer_assistant AssistantSession.cpp AssistantHttpTransport.cpp AssistantLightEdit.cpp)
target_compile_features(VulkanSceneRenderer_assistant PUBLIC cxx_std_23)
target_link_libraries(VulkanSceneRenderer_assistant
    PUBLIC VulkanSceneRenderer_a2ui VulkanSceneRenderer_light_edit_support
    PRIVATE Threads::Threads)
if(WIN32)
    target_link_libraries(VulkanSceneRenderer_assistant PRIVATE winhttp)
else()
    find_package(CURL 7.68 QUIET)
    if(CURL_FOUND)
        include(CheckCXXSourceCompiles)
        include(CMakePushCheckState)
        cmake_push_check_state(RESET)
        set(CMAKE_REQUIRED_LIBRARIES CURL::libcurl)
        # Some static libcurl packages omit transitive libraries from their imported target.
        check_cxx_source_compiles([=[
            #include <curl/curl.h>
            int main() {
                if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) return 1;
                auto* easy = curl_easy_init();
                auto* multi = curl_multi_init();
                curl_multi_wakeup(multi);
                curl_multi_cleanup(multi);
                curl_easy_cleanup(easy);
                curl_global_cleanup();
            }
        ]=] CONTAINER_ASSISTANT_CURL_LINKS)
        cmake_pop_check_state()
    endif()
    if(CURL_FOUND AND CONTAINER_ASSISTANT_CURL_LINKS)
        target_compile_definitions(VulkanSceneRenderer_assistant PRIVATE CONTAINER_ASSISTANT_HAS_CURL=1)
        target_link_libraries(VulkanSceneRenderer_assistant PRIVATE CURL::libcurl)
    endif()
endif()

add_library(VulkanSceneRenderer_ui
    A2uiPanel.cpp
    AssistantLightEditPanel.cpp
    VideoPlayerControls.cpp
    CameraWorkspaceControls.cpp
    ReviewSceneObjectControls.cpp
    GltfAnimationControls.cpp
    LightEditControls.cpp
    BcfArchiveMerge.cpp
    BcfViewpoint.cpp
    BcfCoordination.cpp
    BimElementSearchCache.cpp
    DisplayGradePreset.cpp
    GuiManager.cpp
    GuiManagerAlignment.cpp
    GuiManagerAssemblyParts.cpp
    GuiManagerBimConstructionSchedule.cpp
    GuiManagerBimTakeoff.cpp
    GuiManagerBimCoordination.cpp
    GuiManagerBimIdsValidation.cpp
    GuiManagerCameraPlacement.cpp
    GuiManagerDatasetRecipe.cpp
    GuiManagerDatasetCapture.cpp
    GuiManagerA2ui.cpp
    GuiManagerBimEquipment.cpp
    GuiManagerPhotoRegistration.cpp
    GuiManagerIfcSources.cpp
    GuiManagerSiteMap.cpp
    GuiManagerSurveyRegistration.cpp
    GuiManagerBimRevisionCompare.cpp
    GuiManagerExplosion.cpp
    GuiManagerInspection.cpp
    GuiManagerReviewHandoff.cpp
    GuiManagerModelBrowser.cpp
    GuiManagerRendererDiagnosticsLogs.cpp
    GltfXmpInspector.cpp
    NativeModelPicker.cpp
    OpenVdbAuthoring.cpp
    PhysicsControls.cpp
    SkyPreset.cpp
    SceneHierarchyCache.cpp
)
target_compile_features(VulkanSceneRenderer_ui PUBLIC cxx_std_23)
target_include_directories(VulkanSceneRenderer_ui PUBLIC
    ${_UTILITY_INCLUDE_DIR}
)
container_prefer_imgui_headers(VulkanSceneRenderer_ui)
target_link_libraries(VulkanSceneRenderer_ui PUBLIC
    VulkanSceneRenderer_light_edit_support
    Dep_VulkanCore
    Dep_Math
    Dep_Windowing
    Dep_UI
    VulkanSceneRenderer_scene
    VulkanSceneRenderer_bim_ui_support
    VulkanSceneRenderer_openvdb_processing
    PRIVATE
    VulkanSceneRenderer_a2ui
    VulkanSceneRenderer_assistant
    VulkanSceneRenderer_video
    nlohmann_json::nlohmann_json
    tinyxml2::tinyxml2
    VulkanSceneRenderer_gpu_hardware_monitor
    VulkanSceneRenderer_log
    VulkanSceneRenderer_review_project
    VulkanSceneRenderer_ifc_federation
    VulkanSceneRenderer_survey
)
if(WIN32)
    target_link_libraries(VulkanSceneRenderer_ui PRIVATE ole32 uuid)
endif()
if(TARGET miniz::miniz)
    target_link_libraries(VulkanSceneRenderer_ui PUBLIC miniz::miniz)
endif()
