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
string(REPLACE "\\" "\\\\" _configuration "${CONFIGURATION}")
string(REPLACE "\"" "\\\"" _configuration "${_configuration}")
file(CONFIGURE OUTPUT "${OUTPUT_FILE}" CONTENT [=[
{
  "schema": "container.windows-@COMPONENT@-build-identity",
  "version": 1,
  "revision": "@_revision@",
  "configuration": "@_configuration@",
  "sha256": "@_sha256@"
}
]=] @ONLY NEWLINE_STYLE UNIX)
