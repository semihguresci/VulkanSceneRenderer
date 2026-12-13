foreach(_required IN ITEMS EXECUTABLE CONFIGURATION COMPONENT REVISION_FILE OUTPUT_FILE)
    if(NOT DEFINED ${_required})
        message(FATAL_ERROR "${_required} is required")
    endif()
endforeach()

# This revision was generated alongside the source compiled into the linked
# executable. Hash the post-link bytes so separately staged runtimes can be
# checked against their originating build tree.
file(READ "${REVISION_FILE}" _revision)
string(STRIP "${_revision}" _revision)
file(SHA256 "${EXECUTABLE}" _sha256)
set(_catalog "")
if(COMPONENT STREQUAL "renderer")
    string(LENGTH "${CATALOG_SHA256}" _length)
    if(NOT _length EQUAL 64 OR NOT CATALOG_SHA256 MATCHES "^[a-f0-9]+$")
        message(FATAL_ERROR "The renderer build identity requires the configured catalog SHA256")
    endif()
    set(_catalog "\"catalogSha256\": \"${CATALOG_SHA256}\",\n  ")
endif()
string(REPLACE "\\" "\\\\" _configuration "${CONFIGURATION}")
string(REPLACE "\"" "\\\"" _configuration "${_configuration}")
file(CONFIGURE OUTPUT "${OUTPUT_FILE}" CONTENT [=[
{
  "schema": "container.windows-@COMPONENT@-build-identity",
  "version": 1,
  "revision": "@_revision@",
  "configuration": "@_configuration@",
  @_catalog@"sha256": "@_sha256@"
}
]=] @ONLY NEWLINE_STYLE UNIX)
