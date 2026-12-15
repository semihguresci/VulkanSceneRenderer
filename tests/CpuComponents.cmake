# These tests run in both profiles. Desktop builds append native import fixtures.
add_test(NAME renderer_launch_description COMMAND RendererLaunchOptions --check
    "${CMAKE_SOURCE_DIR}/tools/renderer_launch_options.json")
set_tests_properties(renderer_launch_description PROPERTIES LABELS "cpu;cli")
add_custom_test(launch_request_tests
    ${CMAKE_SOURCE_DIR}/tests/launch/launch_request_tests.cpp "" ${TEST_RESULTS_DIR}
    VulkanSceneRenderer_launch nlohmann_json::nlohmann_json)
set_tests_properties(launch_request_tests PROPERTIES LABELS "cpu;cli")

add_executable(container_version_consumer tests/core/version_consumer.cpp)
target_include_directories(container_version_consumer PRIVATE "${CMAKE_SOURCE_DIR}/include")
target_compile_features(container_version_consumer PRIVATE cxx_std_23)
add_test(NAME container_version_consumer COMMAND container_version_consumer)
set_tests_properties(container_version_consumer PROPERTIES LABELS "cpu;core")

add_custom_test(staged_publication_tests
    ${CMAKE_SOURCE_DIR}/tests/utility/staged_publication_tests.cpp "" ${TEST_RESULTS_DIR}
    Threads::Threads)
target_sources(staged_publication_tests PRIVATE ${CMAKE_SOURCE_DIR}/tests/utility/staged_publication_fault_tests.cpp)
set_tests_properties(staged_publication_tests PROPERTIES LABELS "cpu;filesystem")
if(UNIX)
    add_custom_test(video_export_rollback_tests
        ${CMAKE_SOURCE_DIR}/tests/utility/video_export_rollback_tests.cpp "" ${TEST_RESULTS_DIR})
    target_include_directories(video_export_rollback_tests PRIVATE ${CMAKE_SOURCE_DIR}/src/media)
    set_tests_properties(video_export_rollback_tests PROPERTIES LABELS "cpu;filesystem;video")
endif()

add_custom_test(async_model_preparation_tests
    ${CMAKE_SOURCE_DIR}/tests/utility/async_model_preparation_tests.cpp "" ${TEST_RESULTS_DIR}
    Threads::Threads)
set_tests_properties(async_model_preparation_tests PROPERTIES LABELS "cpu;assets")

add_custom_test(prepared_render_publication_tests
    ${TESTS_DIR}/renderer/core/prepared_render_publication_tests.cpp "" ${TEST_RESULTS_DIR}
    Threads::Threads)
target_include_directories(prepared_render_publication_tests PRIVATE ${CMAKE_SOURCE_DIR}/src/renderer/core)
set_tests_properties(prepared_render_publication_tests PROPERTIES LABELS "cpu;renderer")

add_custom_test(bim_analysis_job_tests
    ${TESTS_DIR}/utility/bim_analysis_job_tests.cpp "" ${TEST_RESULTS_DIR}
    VulkanSceneRenderer_bim_analysis)
add_custom_test(bim_ids_analysis_tests
    ${TESTS_DIR}/utility/bim_ids_analysis_tests.cpp "" ${TEST_RESULTS_DIR}
    VulkanSceneRenderer_bim_analysis)
add_custom_test(bim_geometry_analysis_tests
    ${TESTS_DIR}/renderer/bim/bim_geometry_analysis_tests.cpp "" ${TEST_RESULTS_DIR}
    VulkanSceneRenderer_bim_analysis)
set_tests_properties(bim_analysis_job_tests bim_ids_analysis_tests bim_geometry_analysis_tests
    PROPERTIES LABELS "cpu;bim" TIMEOUT 60)

add_custom_test(scene_asset_budget_tests
    ${CMAKE_SOURCE_DIR}/tests/utility/scene_asset_budget_tests.cpp "" ${TEST_RESULTS_DIR})
set_tests_properties(scene_asset_budget_tests PROPERTIES LABELS "cpu;scene;assets")

add_custom_test(persistent_pipeline_cache_tests
    ${CMAKE_SOURCE_DIR}/tests/utility/persistent_pipeline_cache_tests.cpp "" ${TEST_RESULTS_DIR}
    VulkanSceneRenderer_fingerprint Threads::Threads)
set_tests_properties(persistent_pipeline_cache_tests PROPERTIES LABELS "cpu;vulkan")

add_custom_test(edit_history_tests
    ${CMAKE_SOURCE_DIR}/tests/utility/edit_history_tests.cpp "" ${TEST_RESULTS_DIR})
target_sources(edit_history_tests PRIVATE tests/utility/editor_history_scope_tests.cpp)
set_tests_properties(edit_history_tests PROPERTIES LABELS "editor;cpu" TIMEOUT 60)

add_custom_test(bounded_json_tests
    ${CMAKE_SOURCE_DIR}/tests/utility/bounded_json_tests.cpp "" ${TEST_RESULTS_DIR}
    nlohmann_json::nlohmann_json)
target_include_directories(bounded_json_tests PRIVATE ${CMAKE_SOURCE_DIR}/src/utility)
set_tests_properties(bounded_json_tests PROPERTIES LABELS "cpu;documents")

add_custom_test(review_project_tests
    ${CMAKE_SOURCE_DIR}/tests/utility/review_project_tests.cpp "" ${TEST_RESULTS_DIR}
    VulkanSceneRenderer_review_project)
target_sources(review_project_tests PRIVATE tests/utility/review_object_session_tests.cpp)
set_tests_properties(review_project_tests PROPERTIES LABELS "cpu;editor;project")
add_custom_test(review_handoff_tests
    ${CMAKE_SOURCE_DIR}/tests/utility/review_handoff_tests.cpp "" ${TEST_RESULTS_DIR}
    VulkanSceneRenderer_review_project nlohmann_json::nlohmann_json)
target_sources(review_handoff_tests PRIVATE tests/utility/review_handoff_dependencies_tests.cpp)
target_include_directories(review_handoff_tests PRIVATE ${CMAKE_SOURCE_DIR}/src/utility)
set_tests_properties(review_handoff_tests PROPERTIES LABELS "cpu;editor;project" TIMEOUT 90)
if(Python3_Interpreter_FOUND)
    foreach(check IN ITEMS selected_catalog_tests selected_overlay_tests)
        add_test(NAME ${check} COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_SOURCE_DIR}/tests/cmake/${check}.py" --cmake "${CMAKE_COMMAND}")
        set_tests_properties(${check} PROPERTIES LABELS "cpu;dependencies" TIMEOUT 90)
    endforeach()
    add_test(NAME review_project_validator_tests COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_SOURCE_DIR}/tests/validation/review_project_validator_tests.py"
        --validator "$<TARGET_FILE:ReviewProjectValidator>")
    set_tests_properties(review_project_validator_tests PROPERTIES LABELS "cpu;project;cli" TIMEOUT 120)
    add_test(NAME review_handoff_cli_tests COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_SOURCE_DIR}/tests/validation/review_handoff_tests.py"
        --validator "$<TARGET_FILE:ReviewProjectValidator>" --output "${TEST_RESULTS_DIR}/review-handoff")
    set_tests_properties(review_handoff_cli_tests PROPERTIES LABELS "cpu;project;cli" TIMEOUT 120)
endif()

add_custom_test(bim_construction_schedule_tests
    ${CMAKE_SOURCE_DIR}/tests/utility/bim_construction_schedule_tests.cpp "" ${TEST_RESULTS_DIR}
    VulkanSceneRenderer_review_project)
target_compile_definitions(bim_construction_schedule_tests PRIVATE
    CONTAINER_SCHEDULE_FIXTURES="${CMAKE_SOURCE_DIR}/tests/fixtures/measurement")
set_tests_properties(bim_construction_schedule_tests PROPERTIES LABELS "cpu;editor;bim;project")

add_custom_test(bim_takeoff_tests
    ${CMAKE_SOURCE_DIR}/tests/utility/bim_takeoff_tests.cpp "" ${TEST_RESULTS_DIR}
    VulkanSceneRenderer_review_project nlohmann_json::nlohmann_json)
set_tests_properties(bim_takeoff_tests PROPERTIES LABELS "cpu;editor;bim;project")

add_custom_test(bim_coordination_tests
    ${CMAKE_SOURCE_DIR}/tests/utility/bim_coordination_tests.cpp "" ${TEST_RESULTS_DIR}
    VulkanSceneRenderer_review_project nlohmann_json::nlohmann_json)
set_tests_properties(bim_coordination_tests PROPERTIES LABELS "cpu;editor;bim;project")

add_custom_test(inspection_characteristics_tests
    ${CMAKE_SOURCE_DIR}/tests/utility/inspection_characteristics_tests.cpp "" ${TEST_RESULTS_DIR}
    VulkanSceneRenderer_review_project)
set_tests_properties(inspection_characteristics_tests PROPERTIES LABELS "cpu;editor;project")

add_custom_test(review_project_recovery_tests
    ${CMAKE_SOURCE_DIR}/tests/utility/review_project_recovery_tests.cpp "" ${TEST_RESULTS_DIR}
    VulkanSceneRenderer_review_project)
set_tests_properties(review_project_recovery_tests PROPERTIES LABELS "cpu;editor;project")

add_custom_test(bim_robotics_scene_tests
    ${TESTS_DIR}/robotics/bim_robotics_scene_tests.cpp "" ${TEST_RESULTS_DIR}
    VulkanSceneRenderer_robotics_scene nlohmann_json::nlohmann_json
)

add_custom_test(bim_sensor_label_tests
    ${TESTS_DIR}/robotics/bim_sensor_label_tests.cpp "" ${TEST_RESULTS_DIR}
    VulkanSceneRenderer_robotics_scene nlohmann_json::nlohmann_json
)

add_custom_test(bim_collision_geometry_tests
    ${TESTS_DIR}/robotics/bim_collision_geometry_tests.cpp "" ${TEST_RESULTS_DIR}
    VulkanSceneRenderer_robotics_collision_geometry
)
target_sources(bim_collision_geometry_tests PRIVATE ${TESTS_DIR}/robotics/bim_walkability_tests.cpp)

add_custom_test(raycast_lidar_tests
    ${TESTS_DIR}/robotics/raycast_lidar_tests.cpp "" ${TEST_RESULTS_DIR}
    VulkanSceneRenderer_robotics_sensors
)

add_custom_test(drive_sensor_tests
    ${TESTS_DIR}/robotics/drive_sensor_tests.cpp "" ${TEST_RESULTS_DIR}
    VulkanSceneRenderer_robotics_sensors
)

add_custom_test(drive_actuation_tests
    ${TESTS_DIR}/robotics/drive_actuation_tests.cpp "" ${TEST_RESULTS_DIR}
    VulkanSceneRenderer_robotics_drive
)

set_tests_properties(bim_robotics_scene_tests bim_sensor_label_tests bim_collision_geometry_tests
    raycast_lidar_tests drive_sensor_tests drive_actuation_tests PROPERTIES LABELS "robotics;cpu")
set_tests_properties(bim_sensor_label_tests PROPERTIES TIMEOUT 30)

add_custom_test(dataset_simulation_report_tests
    ${TESTS_DIR}/robotics/dataset_simulation_report_tests.cpp "" ${TEST_RESULTS_DIR}
    VulkanSceneRenderer_robotics_dataset VulkanSceneRenderer_robotics_sensors
)
target_include_directories(dataset_simulation_report_tests PRIVATE ${CMAKE_SOURCE_DIR}/src/robotics)

add_custom_test(robotics_dataset_reader_tests
    ${TESTS_DIR}/robotics/robotics_dataset_reader_tests.cpp "" ${TEST_RESULTS_DIR}
    VulkanSceneRenderer_robotics_dataset VulkanSceneRenderer_fingerprint
)
set_tests_properties(dataset_simulation_report_tests robotics_dataset_reader_tests
    PROPERTIES LABELS "robotics;cpu" TIMEOUT 30)

add_custom_test(twin_replay_tests
    ${TESTS_DIR}/robotics/twin_replay_tests.cpp "" ${TEST_RESULTS_DIR}
    VulkanSceneRenderer_robotics_twin
)
set_tests_properties(twin_replay_tests PROPERTIES LABELS "robotics;cpu" TIMEOUT 30)

add_custom_test(twin_ingest_tests
    ${TESTS_DIR}/robotics/twin_ingest_tests.cpp "" ${TEST_RESULTS_DIR}
    VulkanSceneRenderer_robotics_twin
)
set_tests_properties(twin_ingest_tests PROPERTIES LABELS "robotics;cpu" TIMEOUT 30)
