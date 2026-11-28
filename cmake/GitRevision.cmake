include_guard(GLOBAL)

function(container_read_git_revision out git_executable source_dir)
    set("${out}" "unknown" PARENT_SCOPE)
    # A linked worktree uses a .git file rather than a directory. Requiring the
    # entry also avoids discovering an unrelated repository above an archive.
    if(NOT git_executable OR NOT IS_DIRECTORY "${source_dir}" OR
       NOT EXISTS "${source_dir}/.git")
        return()
    endif()

    execute_process(
        COMMAND "${git_executable}" rev-parse --verify HEAD
        WORKING_DIRECTORY "${source_dir}"
        RESULT_VARIABLE _container_head_result
        OUTPUT_VARIABLE _container_head
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET)
    if(NOT _container_head_result STREQUAL "0")
        return()
    endif()

    # Only full SHA-1/SHA-256 object IDs may enter a generated C++ literal.
    string(LENGTH "${_container_head}" _container_head_length)
    if(NOT (_container_head_length EQUAL 40 OR _container_head_length EQUAL 64) OR
       NOT _container_head MATCHES "^[0-9a-fA-F]+$")
        return()
    endif()

    execute_process(
        COMMAND "${git_executable}" diff --quiet --no-ext-diff --no-textconv
            --ignore-submodules=untracked HEAD --
        WORKING_DIRECTORY "${source_dir}"
        RESULT_VARIABLE _container_diff_result
        OUTPUT_QUIET ERROR_QUIET)
    if(_container_diff_result STREQUAL "0")
        set("${out}" "${_container_head}" PARENT_SCOPE)
    elseif(_container_diff_result STREQUAL "1")
        set("${out}" "${_container_head}-dirty" PARENT_SCOPE)
    endif()
endfunction()
