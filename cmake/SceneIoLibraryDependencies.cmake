# Exact official C++ compatibility payloads. TinyGLTF attic is deprecated
# upstream. Selecting these bytes does not claim the active C11 API.
include_guard(GLOBAL)
include("${CMAKE_CURRENT_LIST_DIR}/SelectedDependencyCatalog.cmake")
container_find_selected_package(tinygltf)
container_find_selected_package(tinyexr)
container_find_selected_package(miniz)
find_package(zstd CONFIG REQUIRED)
if(TARGET zstd::libzstd_shared)
  set(CONTAINER_SPZ_ZSTD_TARGET zstd::libzstd_shared)
else()
  set(CONTAINER_SPZ_ZSTD_TARGET zstd::libzstd_static)
endif()

function(container_tiny_root target header result)
  get_target_property(paths "${target}" INTERFACE_INCLUDE_DIRECTORIES)
  foreach(path IN LISTS paths)
    if(EXISTS "${path}/${header}")
      get_filename_component(root "${path}/.." ABSOLUTE)
      set(${result} "${root}" PARENT_SCOPE)
      return()
    endif()
  endforeach()
  message(FATAL_ERROR "Selected ${target} has no ${header}")
endfunction()

file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/third_party_licenses")
if(EXISTS "${zstd_DIR}/copyright")
  configure_file("${zstd_DIR}/copyright"
    "${CMAKE_BINARY_DIR}/third_party_licenses/Zstandard-copyright.txt" COPYONLY)
endif()

function(_container_verify_tiny_library name header out_row)
  container_selected_library("${name}" library)
  string(JSON target GET "${library}" target)
  string(JSON version GET "${library}" version)
  string(JSON interface GET "${library}" interfaceStatus)
  container_tiny_root("${target}" "${header}" prefix)

  # The overlay exports a release version and a separate compatibility API
  # identifier, optionally followed by a human-readable description.
  string(TOUPPER "${name}" upper)
  string(REGEX REPLACE " .*" "" api "${CONTAINER_${upper}_COMPATIBILITY_API}")
  if(NOT "${CONTAINER_${upper}_RELEASE_VERSION}" STREQUAL version OR NOT api STREQUAL interface)
    message(FATAL_ERROR "Wrong selected ${name} release/interface metadata")
  endif()
  container_check_selected_headers("${name}" "${prefix}/include")
  container_stage_selected_notice("${name}" "${prefix}/share/${name}/copyright" row)
  set(${upper}_INCLUDE_DIRS "${prefix}/include" PARENT_SCOPE)
  set(${out_row} "${row}" PARENT_SCOPE)
endfunction()

_container_verify_tiny_library(tinygltf tiny_gltf.h _tinygltf_row)
_container_verify_tiny_library(tinyexr tinyexr.h _tinyexr_row)
file(WRITE "${CMAKE_BINARY_DIR}/selected-import-dependencies.json"
  "{\"libraries\":[${_tinygltf_row},${_tinyexr_row}]}\n")
