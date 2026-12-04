if(NOT DEFINED OUTPUT_FILE OR OUTPUT_FILE STREQUAL "")
    message(FATAL_ERROR "OUTPUT_FILE is required")
endif()

include("${CMAKE_CURRENT_LIST_DIR}/GitRevision.cmake")
container_read_git_revision(CONTAINER_RENDERER_BUILD_REVISION
    "${GIT_EXECUTABLE}" "${SOURCE_DIR}")

get_filename_component(_container_output_directory "${OUTPUT_FILE}" DIRECTORY)
if(NOT _container_output_directory STREQUAL "")
    file(MAKE_DIRECTORY "${_container_output_directory}")
endif()

set(_container_revision_source [=[
#include "Container/renderer/core/RendererBuildMetadata.h"

std::string_view container::renderer::rendererBuildRevision() {
    return "@CONTAINER_RENDERER_BUILD_REVISION@";
}
]=])
file(CONFIGURE OUTPUT "${OUTPUT_FILE}" CONTENT "${_container_revision_source}"
    @ONLY NEWLINE_STYLE UNIX)

if(DEFINED REVISION_FILE AND NOT REVISION_FILE STREQUAL "")
    file(CONFIGURE OUTPUT "${REVISION_FILE}" CONTENT "@CONTAINER_RENDERER_BUILD_REVISION@\n"
        @ONLY NEWLINE_STYLE UNIX)
endif()
