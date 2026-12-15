if(NOT CONTAINER_CPU_ONLY)
    include(VulkanContext.cmake)
endif()
if(CONTAINER_VULKAN_CONTEXT_ONLY)
    add_subdirectory(utility)
    return()
endif()

# The BIM job owners consume CPU snapshots. Native extraction and the
# algorithm-specific libraries stay with their existing desktop adapters.
find_package(Threads REQUIRED)
add_library(VulkanSceneRenderer_bim_analysis INTERFACE)
target_compile_features(VulkanSceneRenderer_bim_analysis INTERFACE cxx_std_23)
target_include_directories(VulkanSceneRenderer_bim_analysis INTERFACE "${CMAKE_SOURCE_DIR}/include")
target_link_libraries(VulkanSceneRenderer_bim_analysis INTERFACE Dep_Math Threads::Threads)

add_library(VulkanSceneRenderer_fingerprint
    utility/ContentFingerprint.cpp utility/DerivedAssetCache.cpp
    utility/PersistentPipelineCache.cpp)
target_compile_features(VulkanSceneRenderer_fingerprint PUBLIC cxx_std_23)
target_include_directories(VulkanSceneRenderer_fingerprint PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../include>")

if(NOT CONTAINER_RUNTIME_ONLY)
    add_library(VulkanSceneRenderer_launch OBJECT launch/LaunchRequest.cpp)
    target_compile_features(VulkanSceneRenderer_launch PUBLIC cxx_std_23)
    target_include_directories(VulkanSceneRenderer_launch PUBLIC "${CMAKE_SOURCE_DIR}/include")
    target_link_libraries(VulkanSceneRenderer_launch PRIVATE nlohmann_json::nlohmann_json)
    set_target_properties(VulkanSceneRenderer_launch PROPERTIES POSITION_INDEPENDENT_CODE ON)
    add_executable(RendererLaunchOptions "${CMAKE_SOURCE_DIR}/tools/renderer_launch_options.cpp")
    target_link_libraries(RendererLaunchOptions PRIVATE VulkanSceneRenderer_launch)
    set_target_properties(RendererLaunchOptions PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")

    add_library(VulkanSceneRenderer_review_project
        utility/BimCoordination.cpp utility/BimCoordinationJson.cpp
        utility/BimConstructionSchedule.cpp
        utility/BimTakeoff.cpp
        utility/InspectionCharacteristics.cpp
        utility/ReviewHandoff.cpp
        utility/ReviewHandoffDependencies.cpp
        utility/ReviewProject.cpp
        utility/ReviewObjectSession.cpp
        utility/ReviewProjectLocalInspection.cpp
        utility/ReviewProjectRecovery.cpp)
    target_compile_features(VulkanSceneRenderer_review_project PUBLIC cxx_std_23)
    target_link_libraries(VulkanSceneRenderer_review_project PUBLIC VulkanSceneRenderer_fingerprint
        PRIVATE nlohmann_json::nlohmann_json $<BUILD_INTERFACE:Dep_Math>)

    add_executable(ReviewProjectValidator "${CMAKE_SOURCE_DIR}/tools/review_project_validator.cpp")
    target_link_libraries(ReviewProjectValidator PRIVATE VulkanSceneRenderer_review_project nlohmann_json::nlohmann_json)
    set_target_properties(ReviewProjectValidator PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
    install(TARGETS ReviewProjectValidator RUNTIME DESTINATION bin COMPONENT ProjectTools EXCLUDE_FROM_ALL)
endif()

if(CONTAINER_CPU_ONLY)
    add_subdirectory(robotics)
    return()
endif()

if(NOT CONTAINER_RUNTIME_ONLY)
add_library(VulkanSceneRenderer_Core
    ContainerCore.cpp
    app/Application.cpp
    app/ApplicationSensorCamera.cpp
)
if(WIN32)
    target_link_libraries(VulkanSceneRenderer_Core PRIVATE dwmapi)
endif()
endif()

add_library(VulkanSceneRenderer_render_setup renderer/scene/RenderSetup.cpp)
target_compile_features(VulkanSceneRenderer_render_setup PUBLIC cxx_std_23)
target_link_libraries(VulkanSceneRenderer_render_setup PUBLIC VulkanSceneRenderer_fingerprint
    PRIVATE nlohmann_json::nlohmann_json)

add_library(VulkanSceneRenderer_ifc_federation
    utility/IfcFederationWorkspace.cpp utility/SiteReferenceFrame.cpp utility/SiteGeologyData.cpp
    utility/NeuralCaptureRegistration.cpp utility/NeuralCaptureSiteLayer.cpp utility/GaussianTileManifest.cpp
    utility/SiteSectionGeology.cpp utility/TerrainEarthworksReport.cpp)
target_compile_features(VulkanSceneRenderer_ifc_federation PUBLIC cxx_std_23)
target_link_libraries(VulkanSceneRenderer_ifc_federation PUBLIC VulkanSceneRenderer_fingerprint
    PRIVATE Dep_Math Dep_VulkanCore nlohmann_json::nlohmann_json)
if(CONTAINER_RUNTIME_ONLY)
    target_sources(VulkanSceneRenderer_ifc_federation PRIVATE
        utility/BimCoordination.cpp utility/BimCoordinationJson.cpp)
else()
    target_link_libraries(VulkanSceneRenderer_ifc_federation PRIVATE VulkanSceneRenderer_review_project)
endif()

if(NOT CONTAINER_RUNTIME_ONLY)
add_library(VulkanSceneRenderer_photo_registration_document utility/PhotoRegistrationDocument.cpp)
target_compile_features(VulkanSceneRenderer_photo_registration_document PUBLIC cxx_std_23)
target_link_libraries(VulkanSceneRenderer_photo_registration_document
    PUBLIC VulkanSceneRenderer_fingerprint VulkanSceneRenderer_robotics_sensors
    PRIVATE nlohmann_json::nlohmann_json)

add_library(VulkanSceneRenderer_survey
    utility/SurveyDeviation.cpp utility/SurveyRegistration.cpp utility/SurveySection.cpp utility/SurveyWorkspace.cpp)
target_compile_features(VulkanSceneRenderer_survey PUBLIC cxx_std_23)
target_link_libraries(VulkanSceneRenderer_survey PUBLIC VulkanSceneRenderer_ifc_federation
    PRIVATE Dep_Math nlohmann_json::nlohmann_json)
target_sources(VulkanSceneRenderer_survey PRIVATE utility/SurveySectionExport.cpp)

add_library(VulkanSceneRenderer_site_map utility/SiteMapData.cpp renderer/core/SiteMapDrape.cpp)
target_compile_features(VulkanSceneRenderer_site_map PUBLIC cxx_std_23)
target_link_libraries(VulkanSceneRenderer_site_map PUBLIC VulkanSceneRenderer_fingerprint
    PRIVATE VulkanSceneRenderer_ifc_federation VulkanSceneRenderer_gpu_resource
    VulkanSceneRenderer_texture_codecs VulkanSceneRenderer_stb Dep_Math nlohmann_json::nlohmann_json)

find_package(tinyxml2 CONFIG REQUIRED)
add_library(VulkanSceneRenderer_bim_ids
    utility/BimIdsValidation.cpp
    utility/BimIdsReport.cpp)
target_compile_features(VulkanSceneRenderer_bim_ids PUBLIC cxx_std_23)
target_include_directories(VulkanSceneRenderer_bim_ids PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/../include)
target_link_libraries(VulkanSceneRenderer_bim_ids PUBLIC VulkanSceneRenderer_fingerprint
    PRIVATE VulkanSceneRenderer_geometry tinyxml2::tinyxml2 nlohmann_json::nlohmann_json)

add_executable(BimIdsValidator ${CMAKE_SOURCE_DIR}/tools/bim_ids_validator.cpp)
set_target_properties(BimIdsValidator PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
target_link_libraries(BimIdsValidator PRIVATE VulkanSceneRenderer_bim_ids)
container_stage_runtime_dlls(BimIdsValidator)

# ASL exchange validation stays independently testable without Vulkan startup.
add_library(VulkanSceneRenderer_asl_pose asl/PoseReplay.cpp asl/HandKinematics.cpp)
target_compile_features(VulkanSceneRenderer_asl_pose PUBLIC cxx_std_23)
target_include_directories(VulkanSceneRenderer_asl_pose PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/../include)
target_link_libraries(VulkanSceneRenderer_asl_pose PUBLIC Dep_Math nlohmann_json::nlohmann_json)

# CPU-only numerical processor shared by the workbench's provenance wrapper.
add_executable(ASLHandKinematicsProcessor asl/HandKinematicsProcessor.cpp)
set_target_properties(ASLHandKinematicsProcessor PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
target_link_libraries(ASLHandKinematicsProcessor PRIVATE VulkanSceneRenderer_asl_pose)
container_stage_runtime_dlls(ASLHandKinematicsProcessor)
endif()

add_library(VulkanSceneRenderer_bim_geometry
    renderer/bim/BimMeasurementSnapping.cpp
    renderer/bim/BimModelCompare.cpp
    renderer/bim/BimSpatialHierarchy.cpp
    renderer/bim/BimSunHours.cpp
    renderer/bim/MeasurementPlanarArea.cpp
    renderer/bim/MeasurementRegionBoxGizmo.cpp
    renderer/bim/MeasurementRegionClip.cpp
    renderer/bim/MeasurementRegionSelection.cpp
    renderer/bim/MeasurementSolidIntersection.cpp
    renderer/bim/MeasurementSolidVolume.cpp
    renderer/bim/MeasurementSurfaceTopology.cpp
    renderer/bim/ViewportMeasurementAngle.cpp
    renderer/bim/ViewportMeasurementCircle.cpp
    renderer/bim/ViewportMeasurementThickness.cpp
    renderer/bim/ViewportMeasurementUnits.cpp
    utility/SolarPosition.cpp
)
target_compile_features(VulkanSceneRenderer_bim_geometry PUBLIC cxx_std_23)
target_include_directories(VulkanSceneRenderer_bim_geometry PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/../include
)
target_link_libraries(VulkanSceneRenderer_bim_geometry PUBLIC
    Dep_Math
    PRIVATE earcut_hpp::earcut_hpp Vulkan::Headers
)

# CPU light intents and selected receipts are shared by UI and renderer.
add_library(VulkanSceneRenderer_light_edit_support
    renderer/lighting/EditableLight.cpp
    renderer/lighting/LightEditReceipt.cpp
    renderer/lighting/LightLinking.cpp
)
target_compile_features(VulkanSceneRenderer_light_edit_support PUBLIC cxx_std_23)
target_include_directories(VulkanSceneRenderer_light_edit_support PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/../include)
target_link_libraries(VulkanSceneRenderer_light_edit_support PUBLIC Dep_Math Dep_VulkanCore)

# Production graph, techniques, scene extraction, resource owners and capture.
# This target is independent of windowing, input, editor and application code.
add_library(VulkanSceneRenderer_runtime
    renderer/core/FrameSubmission.cpp
    renderer/core/RenderPassManager.cpp
    renderer/core/CommandBufferScopeRecorder.cpp
    renderer/core/FrameRecorder.cpp
    renderer/core/RendererMsaa.cpp
    renderer/scene/SceneLightExport.cpp
    renderer/scene/GltfDeformationPass.cpp
    renderer/scene/AssemblyPartsList.cpp
    renderer/scene/GpuHierarchyPass.cpp
    renderer/raytracing/RayInstanceTransformPass.cpp
    renderer/scene/PbrAuxiliaryPass.cpp
    renderer/scene/GltfDeformationScene.cpp
    renderer/core/RendererTelemetry.cpp
    renderer/core/RenderGraph.cpp
    renderer/core/RenderPassGpuProfiler.cpp
    renderer/core/RenderPassScopeRecorder.cpp
    renderer/core/RenderTechnique.cpp
    renderer/core/SceneDataCapture.cpp
    renderer/resources/FrameResourceManager.cpp
    renderer/resources/FrameResourceRegistry.cpp
    renderer/pipeline/GraphicsPipelineBuilder.cpp
    renderer/pipeline/RuntimeShaderCompiler.cpp
    renderer/pipeline/PipelineRegistry.cpp
    renderer/lighting/EnvironmentManager.cpp
    renderer/lighting/AtmosphereLut.cpp
    renderer/lighting/LightGizmoIconAtlas.cpp
    renderer/lighting/DdgiProbeVolume.cpp
    renderer/lighting/DdgiSettings.cpp
    renderer/lighting/DdgiVolumeFit.cpp
    renderer/lighting/DdgiSceneBounds.cpp
    renderer/lighting/DdgiSceneChanges.cpp
    renderer/lighting/DdgiVolumePlacement.cpp
    renderer/lighting/DdgiBimRoomPlan.cpp
    renderer/lighting/DdgiVolumeScroll.cpp
    renderer/lighting/DdgiVolumeSet.cpp
    renderer/lighting/DdgiPriorityScheduler.cpp
    renderer/lighting/DdgiPreset.cpp
    renderer/lighting/DdgiManager.cpp
    renderer/debug/DdgiDebugRenderer.cpp
    renderer/lighting/LtcLutData.cpp
    renderer/lighting/LtcLutResources.cpp
    renderer/lighting/LightingManager.cpp
    renderer/effects/BloomManager.cpp
    renderer/effects/ExposureManager.cpp
    renderer/effects/ScreenReflectionPass.cpp
    renderer/effects/GaussianSplatPass.cpp
    renderer/effects/NeuralCaptureExclusion.cpp
    renderer/effects/RadianceFieldPass.cpp
    renderer/effects/SceneRefraction.cpp
    renderer/effects/VolumetricFogPass.cpp
    renderer/effects/OitManager.cpp
    renderer/effects/OpenVdbVolumeRenderer.cpp
    renderer/temporal/TemporalManager.cpp
    renderer/raytracing/RayScene.cpp
    renderer/raytracing/RaySceneExtraction.cpp
    renderer/raytracing/RaySceneAcceleration.cpp
    renderer/raytracing/RayShadowManager.cpp
    renderer/pathtracing/ReferencePathTracePass.cpp
    renderer/pathtracing/NativeReferenceRayPipeline.cpp
    renderer/pathtracing/ReferencePathTracingTechnique.cpp
    renderer/culling/GpuCullManager.cpp
    renderer/debug/DebugOverlayRenderer.cpp
    renderer/scene/SceneDiagnosticCubeRecorder.cpp
    renderer/scene/ScenePrimitives.cpp
    renderer/scene/SceneViewport.cpp
    renderer/scene/SceneOpaqueDrawPlanner.cpp
    renderer/scene/SceneOpaqueDrawRecorder.cpp
    renderer/scene/SceneRasterPassPlanner.cpp
    renderer/scene/SceneRasterPassRecorder.cpp
    renderer/scene/SceneTransparentDrawPlanner.cpp
    renderer/scene/SceneTransparentDrawRecorder.cpp
    renderer/picking/TransparentPickDepthCopyRecorder.cpp
    renderer/picking/TransparentPickPassRecorder.cpp
    renderer/picking/TransparentPickRasterPassRecorder.cpp
    renderer/deferred/DeferredDirectionalLightingRecorder.cpp
    renderer/deferred/DeferredLightGizmoPlanner.cpp
    renderer/deferred/DeferredLightGizmoRecorder.cpp
    renderer/deferred/DeferredLightingDescriptorPlanner.cpp
    renderer/deferred/DeferredLightingPassPlanner.cpp
    renderer/deferred/DeferredPointLightingDrawPlanner.cpp
    renderer/deferred/DeferredPointLightingRecorder.cpp
    renderer/deferred/DeferredRasterDebugOverlayPlanner.cpp
    renderer/deferred/DeferredRasterDebugOverlayRecorder.cpp
    renderer/deferred/DeferredRasterBimSurfacePassRecorder.cpp
    renderer/deferred/DeferredRasterDepthReadOnlyTransitionRecorder.cpp
    renderer/deferred/DeferredRasterFrameGraphContext.cpp
    renderer/deferred/DeferredRasterFrameState.cpp
    renderer/deferred/DeferredRasterFrustumCullPassPlanner.cpp
    renderer/deferred/DeferredRasterFrustumCullPassRecorder.cpp
    renderer/deferred/DeferredRasterGuiPassRecorder.cpp
    renderer/deferred/DeferredRasterHiZDepthTransitionRecorder.cpp
    renderer/deferred/DeferredRasterHiZPassPlanner.cpp
    renderer/deferred/DeferredRasterImageBarrier.cpp
    renderer/deferred/DeferredRasterLighting.cpp
    renderer/deferred/DeferredRasterLightingPassRecorder.cpp
    renderer/deferred/DeferredRasterPostProcess.cpp
    renderer/deferred/DeferredRasterSceneColorReadBarrierRecorder.cpp
    renderer/deferred/DeferredRasterScenePassRecorder.cpp
    renderer/deferred/DeferredRasterTechnique.cpp
    renderer/deferred/DeferredRasterTileCullPlanner.cpp
    renderer/deferred/DeferredRasterTileCullRecorder.cpp
    renderer/deferred/DeferredRasterTransformGizmo.cpp
    renderer/deferred/DeferredTransparentOitFramePassRecorder.cpp
    renderer/deferred/DeferredTransparentOitRecorder.cpp
    renderer/forward/ForwardRasterLightingPassRecorder.cpp
    renderer/forward/ForwardRasterTechnique.cpp
    renderer/bim/BimCoordinationOverlay.cpp
    renderer/bim/BimDrawFilterState.cpp
    renderer/bim/BimDrawingExport.cpp
    renderer/bim/BimDrawCompactionPlanner.cpp
    renderer/bim/BimFrameDrawRoutingPlanner.cpp
    renderer/bim/BimFrameGpuVisibilityRecorder.cpp
    renderer/bim/BimGeoreferenceTransform.cpp
    renderer/bim/BimLightingOverlayPlanner.cpp
    renderer/bim/BimLightingOverlayRecorder.cpp
    renderer/bim/BimInspectionCache.cpp
    renderer/bim/BimStatisticsCache.cpp
    renderer/bim/BimObjectTransforms.cpp
    renderer/bim/BimManager.cpp
    renderer/bim/BimDerivedCache.cpp
    renderer/bim/BimHardClash.cpp
    renderer/bim/BimRevisionSnapshot.cpp
    renderer/bim/BimClearance.cpp
    renderer/bim/BimClearanceTriangle.cpp
    renderer/bim/MeasurementRegionVolume.cpp
    renderer/bim/BimDdgiRooms.cpp
    renderer/bim/BimMetadataCatalog.cpp
    renderer/bim/BimMetadataIndex.cpp
    renderer/bim/BimPrimitivePassPlanner.cpp
    renderer/bim/BimPrimitivePassRecorder.cpp
    renderer/bim/BimRelationshipGraph.cpp
    renderer/bim/BimScheduleExtractor.cpp
    renderer/bim/BimSectionCapBuilder.cpp
    renderer/bim/BimSectionClipCapPassPlanner.cpp
    renderer/bim/BimSectionClipCapPassRecorder.cpp
    renderer/bim/BimSurfaceDrawRoutingPlanner.cpp
    renderer/bim/BimSurfacePassPlanner.cpp
    renderer/bim/BimSurfacePassRecorder.cpp
    renderer/bim/BimSurfaceRasterPassRecorder.cpp
    renderer/shadow/ShadowCascadeDrawPlanner.cpp
    renderer/shadow/ShadowCascadeDepthPlanner.cpp
    renderer/shadow/ShadowCascadeFramePassRecorder.cpp
    renderer/shadow/ShadowCascadeGpuCullPlanner.cpp
    renderer/shadow/ShadowCascadePreparationPlanner.cpp
    renderer/shadow/ShadowCascadeSecondaryCommandBufferRecorder.cpp
    renderer/shadow/ShadowCullPassPlanner.cpp
    renderer/shadow/ShadowCullPassRecorder.cpp
    renderer/shadow/ShadowPassDrawPlanner.cpp
    renderer/shadow/ShadowPassRasterPlanner.cpp
    renderer/shadow/ShadowPassRasterRecorder.cpp
    renderer/shadow/ShadowPassScopePlanner.cpp
    renderer/shadow/ShadowSecondaryCommandBufferPlanner.cpp
    renderer/shadow/ShadowPassRecorder.cpp
    renderer/shadow/ShadowCullManager.cpp
    renderer/shadow/ShadowManager.cpp
)
target_compile_features(VulkanSceneRenderer_runtime PUBLIC cxx_std_23)
target_include_directories(VulkanSceneRenderer_runtime PUBLIC "${CMAKE_SOURCE_DIR}/include")
target_link_libraries(VulkanSceneRenderer_runtime PUBLIC
    VulkanSceneRenderer_render_setup VulkanSceneRenderer_light_edit_support
    VulkanSceneRenderer_log VulkanSceneRenderer_vulkan_context VulkanSceneRenderer_gpu_resource
    VulkanSceneRenderer_scene VulkanSceneRenderer_ecs Dep_VulkanCore Dep_Math Dep_SceneIO
    PRIVATE VulkanSceneRenderer_bim_geometry VulkanSceneRenderer_bim_analysis
    VulkanSceneRenderer_robotics_scene VulkanSceneRenderer_robotics_sensors
    VulkanSceneRenderer_ifc_federation VulkanSceneRenderer_stb manifold::manifold)

if(NOT CONTAINER_RUNTIME_ONLY)
add_library(VulkanSceneRenderer_bim_ui_support ALIAS VulkanSceneRenderer_bim_geometry)
add_library(VulkanSceneRenderer_presentation
    renderer/platform/WindowInputBridge.cpp renderer/platform/FramePresentation.cpp)
target_link_libraries(VulkanSceneRenderer_presentation PUBLIC VulkanSceneRenderer_window VulkanSceneRenderer_vulkan_context)

# Existing application-facing target composes the desktop adapters.
add_library(VulkanSceneRenderer_renderer
    asl/PoseReplayScene.cpp
    renderer/core/RendererFrontend.cpp
    renderer/core/RendererFrontendReviewProject.cpp
    renderer/core/RendererFrontendBimTakeoff.cpp
    renderer/core/RendererFrontendReviewSceneObjects.cpp
    renderer/core/RendererFrontendReviewSceneBim.cpp
    renderer/core/RendererFrontendConstructionSchedule.cpp
    renderer/core/RendererFrontendBimIdsValidation.cpp
    renderer/core/RendererFrontendIfcFederation.cpp
    renderer/core/SiteGaussianTileStream.cpp
    renderer/core/IfcTerrainLayer.cpp
    renderer/core/RendererFrontendBimRevisionCompare.cpp
    renderer/core/RendererFrontendExplodedAssembly.cpp
    renderer/core/RendererFrontendAssemblyParts.cpp
    renderer/core/RendererFrontendReviewRecovery.cpp
    renderer/core/RendererFrontendMeasurementAnnotations.cpp
    renderer/core/RendererFrontendMeasurementQuantities.cpp
    renderer/core/RendererFrontendGaussianSplats.cpp
    renderer/core/RendererFrontendAssetDiagnostics.cpp
    renderer/core/RendererFrontendGeometryLod.cpp
    renderer/core/RendererFrontendTextureStreaming.cpp
    renderer/core/RendererFrontendComfyUi.cpp
    renderer/core/ComfyUiBridge.cpp
    renderer/core/RendererFrontendReference.cpp
    renderer/core/RendererFrontendPhysics.cpp
    renderer/core/RendererFrontendEdits.cpp
    renderer/core/RendererFrontendRetirement.cpp
    renderer/core/RendererFrontendMerge.cpp
    renderer/core/RendererFrontendLights.cpp
    renderer/core/RendererFrontendLightLinking.cpp
    renderer/core/RendererFrontendMaterials.cpp
    renderer/core/RendererFrontendAnimation.cpp
    renderer/core/RendererFrontendInteractivity.cpp
    renderer/core/RendererFrontendCameras.cpp
    renderer/core/RendererFrontendCameraPoses.cpp
    renderer/core/RendererFrontendCameraMotion.cpp
    renderer/core/RendererFrontendBimClash.cpp
    renderer/core/RendererFrontendBimCoordination.cpp
    renderer/core/RendererFrontendBimTwin.cpp
    renderer/core/RendererFrontendLiveRobotSensors.cpp
    renderer/core/RendererFrontendVideoReview.cpp
    renderer/core/RendererFrontendLiveCameras.cpp
    renderer/core/ReviewCameraMedia.cpp
    renderer/core/RendererFrontendVideoExport.cpp
    media/VideoExport.cpp
    media/VideoExportSources.cpp
    renderer/core/RendererFrontendCameraPlacement.cpp
    renderer/core/RendererFrontendDatasetRecipe.cpp
    renderer/core/RendererFrontendDatasetCapture.cpp
    renderer/core/RendererFrontendBimEquipment.cpp
    renderer/core/DatasetCaptureReview.cpp
    renderer/core/DatasetCaptureOverlays.cpp
    renderer/core/DatasetRecipeDocument.cpp
    renderer/core/RendererFrontendPhotoRegistration.cpp
    renderer/core/RendererFrontendBimSunHours.cpp
    renderer/core/RendererFrontendDdgiBimRooms.cpp
    renderer/core/RendererFrontendRenderSetup.cpp
    renderer/core/RendererFrontendDeformation.cpp
    renderer/core/RendererFrontendDeformationTelemetry.cpp
    renderer/core/RendererGpuMeasurementService.cpp
    renderer/core/RendererMcpMeasurement.cpp
    renderer/core/SensorCameraDataset.cpp
    renderer/core/BopSilhouette.cpp
    renderer/core/BopModelGeometry.cpp
    renderer/core/RendererFrontendSceneData.cpp
    renderer/debug/DebugUiPresenter.cpp
    app/GfxCapture.cpp
    renderer/scene/CameraController.cpp
    renderer/scene/SceneController.cpp
    renderer/picking/RenderSurfaceInteractionController.cpp
)
target_compile_features(VulkanSceneRenderer_renderer PUBLIC cxx_std_23)
find_package(Git QUIET)
include(GitRevision)
container_read_git_revision(CONTAINER_GIT_REVISION "${GIT_EXECUTABLE}" "${CMAKE_SOURCE_DIR}")

set(renderer_build_revision_source "${CMAKE_CURRENT_BINARY_DIR}/RendererBuildRevision.cpp")
set(renderer_build_revision_file "${CMAKE_CURRENT_BINARY_DIR}/RendererBuildRevision.txt")
set(renderer_build_revision_header "${CMAKE_CURRENT_BINARY_DIR}/ContainerBuildRevision.h")
add_custom_target(container_renderer_build_revision
    COMMAND "${CMAKE_COMMAND}"
        "-DGIT_EXECUTABLE=${GIT_EXECUTABLE}"
        "-DSOURCE_DIR=${CMAKE_SOURCE_DIR}"
        "-DOUTPUT_FILE=${renderer_build_revision_source}"
        "-DHEADER_FILE=${renderer_build_revision_header}"
        "-DREVISION_FILE=${renderer_build_revision_file}"
        -P "${CMAKE_SOURCE_DIR}/cmake/GenerateRendererBuildRevision.cmake"
    BYPRODUCTS "${renderer_build_revision_source}" "${renderer_build_revision_file}" "${renderer_build_revision_header}"
    VERBATIM
)
add_dependencies(VulkanSceneRenderer_renderer container_renderer_build_revision)
target_sources(VulkanSceneRenderer_renderer PRIVATE "${renderer_build_revision_source}")
target_compile_definitions(VulkanSceneRenderer_renderer PRIVATE
    CONTAINER_BUILD_CONFIG="$<CONFIG>"
    CONTAINER_BUILD_COMPILER="${CMAKE_CXX_COMPILER_ID}-${CMAKE_CXX_COMPILER_VERSION}"
)
target_include_directories(VulkanSceneRenderer_renderer PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/../include
)
container_prefer_imgui_headers(VulkanSceneRenderer_renderer)

target_link_libraries(VulkanSceneRenderer_renderer PUBLIC
    VulkanSceneRenderer_runtime VulkanSceneRenderer_presentation
    VulkanSceneRenderer_asl_pose VulkanSceneRenderer_ui VulkanSceneRenderer_bim_geometry
    PRIVATE manifold::manifold VulkanSceneRenderer_bim_analysis
    VulkanSceneRenderer_review_project VulkanSceneRenderer_bim_ids VulkanSceneRenderer_ifc_federation
    VulkanSceneRenderer_photo_registration_document
    VulkanSceneRenderer_terrain_io VulkanSceneRenderer_site_map VulkanSceneRenderer_survey)
endif()

# Add subdirectories
# CPU image decoding has no scene/UI dependency. Geometry image-source
# selection and GPU uploads share it without a geometry/utility cycle.
add_library(VulkanSceneRenderer_stb geometry/stb_impl.cpp)
target_compile_features(VulkanSceneRenderer_stb PUBLIC cxx_std_23)
target_link_libraries(VulkanSceneRenderer_stb PUBLIC Dep_SceneIO)
add_library(VulkanSceneRenderer_texture_codecs
    utility/TextureImageData.cpp utility/TextureUploadPlan.cpp utility/TextureMipStreaming.cpp)
target_compile_features(VulkanSceneRenderer_texture_codecs PUBLIC cxx_std_23)
target_include_directories(VulkanSceneRenderer_texture_codecs PUBLIC ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(VulkanSceneRenderer_texture_codecs PUBLIC Dep_VulkanCore
    PRIVATE Dep_TextureCodecs VulkanSceneRenderer_stb)

add_subdirectory(geometry)
add_subdirectory(robotics)
if(NOT CONTAINER_RUNTIME_ONLY)
add_subdirectory(media)
target_link_libraries(VulkanSceneRenderer_renderer PRIVATE
    VulkanSceneRenderer_robotics_scene VulkanSceneRenderer_robotics_sensors
    VulkanSceneRenderer_robotics_twin VulkanSceneRenderer_video VulkanSceneRenderer_stb)
endif()

add_subdirectory(utility)
target_sources(VulkanSceneRenderer_scene PRIVATE renderer/lighting/LightLinkingGltf.cpp)
add_subdirectory(ecs)

# One TinyEXR implementation shared by environment loading and volume export.
add_library(VulkanSceneRenderer_exr renderer/lighting/TinyExrImpl.cpp)
target_compile_features(VulkanSceneRenderer_exr PUBLIC cxx_std_23)
target_link_libraries(VulkanSceneRenderer_exr PUBLIC Dep_SceneIO)
if(TARGET miniz::miniz)
    target_link_libraries(VulkanSceneRenderer_exr PRIVATE miniz::miniz)
else()
    find_library(CONTAINER_TINYEXR_MINIZ_LIBRARY NAMES miniz REQUIRED)
    target_link_libraries(VulkanSceneRenderer_exr PRIVATE "${CONTAINER_TINYEXR_MINIZ_LIBRARY}")
endif()
target_link_libraries(VulkanSceneRenderer_runtime PRIVATE VulkanSceneRenderer_exr VulkanSceneRenderer_fsr VulkanSceneRenderer_dlss)
if(CONTAINER_DLSS_RR_AVAILABLE)
    target_sources(VulkanSceneRenderer_runtime PRIVATE renderer/pathtracing/ReferenceDlssPass.cpp)
    set_property(SOURCE renderer/pathtracing/ReferencePathTracePass.cpp renderer/pathtracing/ReferenceDlssPass.cpp
        APPEND PROPERTY COMPILE_DEFINITIONS CONTAINER_HAS_DLSS_RR=1)
endif()
if(CONTAINER_VK_OIDN_AVAILABLE)
    target_link_libraries(VulkanSceneRenderer_runtime PRIVATE vk_oidn::vk_oidn)
    target_compile_definitions(VulkanSceneRenderer_runtime PUBLIC CONTAINER_HAS_VK_OIDN=1)
endif()
if(CONTAINER_OPTIX_AVAILABLE)
    target_sources(VulkanSceneRenderer_runtime PRIVATE renderer/pathtracing/ReferenceOptixDenoiser.cpp)
    target_link_libraries(VulkanSceneRenderer_runtime PRIVATE advapi32 cfgmgr32)
    set_property(SOURCE renderer/pathtracing/ReferencePathTracePass.cpp APPEND PROPERTY
        COMPILE_DEFINITIONS CONTAINER_HAS_REFERENCE_OPTIX=1)
    set_property(SOURCE renderer/pathtracing/ReferenceOptixDenoiser.cpp APPEND PROPERTY
        INCLUDE_DIRECTORIES "${CONTAINER_OPTIX_INCLUDE_DIR}" "${CONTAINER_OPTIX_CUDA_INCLUDE_DIR}")
endif()
if(CONTAINER_RUNTIME_ONLY)
    return()
endif()

if(ENABLE_RENDERER_MCP)
    target_sources(VulkanSceneRenderer_renderer PRIVATE
        renderer/core/RendererMcpServer.cpp
    )
    target_compile_definitions(VulkanSceneRenderer_renderer PUBLIC CONTAINER_ENABLE_RENDERER_MCP=1)
    if(WIN32)
        target_link_libraries(VulkanSceneRenderer_renderer PRIVATE ws2_32)
    endif()
endif()

# Standalone compute reference; the frame renderer retains its interactive path.
add_library(VulkanSceneRenderer_openvdb_transport_reference
    renderer/effects/OpenVdbTransportGpuReference.cpp)
target_compile_features(VulkanSceneRenderer_openvdb_transport_reference PUBLIC cxx_std_23)
target_include_directories(VulkanSceneRenderer_openvdb_transport_reference PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/../include)
target_link_libraries(VulkanSceneRenderer_openvdb_transport_reference PUBLIC
    VulkanSceneRenderer_openvdb VulkanSceneRenderer_gpu_resource
    VulkanSceneRenderer_geometry PRIVATE Dep_NanoVDB)

add_library(VulkanSceneRenderer_openvdb_transport_image
    geometry/OpenVdbTransportImage.cpp
    geometry/OpenVdbTransportImageScene.cpp
    renderer/effects/OpenVdbTransportImageGpu.cpp
    renderer/effects/OpenVdbTransportRenderJob.cpp)
target_compile_features(VulkanSceneRenderer_openvdb_transport_image PUBLIC cxx_std_23)
target_include_directories(VulkanSceneRenderer_openvdb_transport_image PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/../include)
target_link_libraries(VulkanSceneRenderer_openvdb_transport_image PUBLIC
    VulkanSceneRenderer_openvdb_transport_reference VulkanSceneRenderer_exr)
target_link_libraries(VulkanSceneRenderer_ui PRIVATE VulkanSceneRenderer_openvdb_transport_image)

add_executable(OpenVdbTransportRender ${CMAKE_SOURCE_DIR}/tools/openvdb_transport_render.cpp)
target_link_libraries(OpenVdbTransportRender PRIVATE VulkanSceneRenderer_openvdb_transport_image)
set_target_properties(OpenVdbTransportRender PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
container_stage_runtime_dlls(OpenVdbTransportRender)

# Exercise the model import worker without a Vulkan device. Allocation counting
# has its own binary so the timing build uses the default allocator unchanged.
foreach(target BimImportBenchmark BimImportAllocationBenchmark)
    add_executable(${target} EXCLUDE_FROM_ALL ${CMAKE_SOURCE_DIR}/tools/bim_import_benchmark.cpp)
    target_link_libraries(${target} PRIVATE VulkanSceneRenderer_Core nlohmann_json::nlohmann_json)
    target_compile_definitions(${target} PRIVATE
        CONTAINER_BUILD_CONFIG="$<CONFIG>"
        CONTAINER_BUILD_COMPILER="${CMAKE_CXX_COMPILER_ID}-${CMAKE_CXX_COMPILER_VERSION}"
    )
    set_target_properties(${target} PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
    container_stage_runtime_dlls(${target})
endforeach()
target_sources(BimImportAllocationBenchmark PRIVATE ${CMAKE_SOURCE_DIR}/tools/bim_import_allocation_counter.cpp)
target_compile_definitions(BimImportAllocationBenchmark PRIVATE CONTAINER_BIM_IMPORT_COUNT_ALLOCATIONS)

if(ENABLE_PHYSICS)
    add_library(VulkanSceneRenderer_physics_world physics/PhysicsWorld.cpp)
    target_compile_features(VulkanSceneRenderer_physics_world PUBLIC cxx_std_23)
    if(NOT MSVC)
        # The private GroupFilter subclass must match Jolt's disabled RTTI.
        target_compile_options(VulkanSceneRenderer_physics_world PRIVATE -fno-rtti)
    endif()
    target_include_directories(VulkanSceneRenderer_physics_world PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/../include
    )
    target_link_libraries(VulkanSceneRenderer_physics_world PUBLIC Dep_Math PRIVATE Dep_Physics)

    add_library(VulkanSceneRenderer_physics
        physics/PhysicsScene.cpp
        physics/PhysicsElementBindings.cpp
    )
    target_link_libraries(VulkanSceneRenderer_physics
        PUBLIC VulkanSceneRenderer_physics_world
        PRIVATE VulkanSceneRenderer_scene
    )
    target_link_libraries(VulkanSceneRenderer_renderer PRIVATE
        VulkanSceneRenderer_physics
    )
    target_compile_definitions(VulkanSceneRenderer_renderer PUBLIC
        CONTAINER_HAS_JOLT=1
    )
else()
    target_compile_definitions(VulkanSceneRenderer_renderer PUBLIC
        CONTAINER_HAS_JOLT=0
    )
endif()

target_link_libraries(VulkanSceneRenderer_Core PUBLIC
    VulkanSceneRenderer_renderer
    VulkanSceneRenderer_geometry
)

target_compile_features(VulkanSceneRenderer_Core PUBLIC cxx_std_23)
target_include_directories(VulkanSceneRenderer_Core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/../include
)
