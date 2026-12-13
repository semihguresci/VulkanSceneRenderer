# Offline preflight shared by the package validator and the project.
if(CMAKE_SCRIPT_MODE_FILE)
    cmake_minimum_required(VERSION 3.23)
endif()
include("${CMAKE_CURRENT_LIST_DIR}/SelectedDependencyCatalog.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/CheckSelectedOverlays.cmake")
container_check_selected_overlays("${CONTAINER_SELECTED_CATALOG}")
message(STATUS "Verified selected dependency catalog ${CONTAINER_SELECTED_CATALOG_SHA256}")
