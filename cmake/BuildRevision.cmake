# Writes the build revision header used as the GUI and daemon build identity. Run on every build;
# the header is rewritten only when the revision changes, so an unchanged revision recompiles
# nothing. Inputs: SOURCE_DIR, VERSION, OUTPUT.
execute_process(
    COMMAND git -C "${SOURCE_DIR}" describe --always --abbrev=12
    OUTPUT_VARIABLE revision
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET
    RESULT_VARIABLE result)
if(result EQUAL 0 AND NOT revision STREQUAL "")
    # `git describe --dirty` marks every uncommitted tree alike, so two builds with different
    # uncommitted edits would accept each other. The tree's own content distinguishes them: the
    # diff of tracked files plus the hash of every untracked, unignored file.
    execute_process(
        COMMAND git -C "${SOURCE_DIR}" diff HEAD --binary
        OUTPUT_VARIABLE tree_state
        ERROR_QUIET)
    execute_process(
        COMMAND git -C "${SOURCE_DIR}" ls-files --others --exclude-standard
        OUTPUT_VARIABLE untracked
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET)
    if(NOT untracked STREQUAL "")
        string(REPLACE "\n" ";" untracked_files "${untracked}")
        foreach(untracked_file IN LISTS untracked_files)
            file(SHA256 "${SOURCE_DIR}/${untracked_file}" untracked_hash)
            string(APPEND tree_state "\n${untracked_file} ${untracked_hash}")
        endforeach()
    endif()
    if(NOT tree_state STREQUAL "")
        string(SHA256 tree_hash "${tree_state}")
        string(SUBSTRING "${tree_hash}" 0 12 tree_hash)
        string(APPEND revision "-dirty-${tree_hash}")
    endif()
    set(identity "${VERSION}+${revision}")
else()
    # Builds from a source archive have no history; the release version is their identity.
    set(identity "${VERSION}")
endif()

set(content "#pragma once\n\n#define JAVELIN_BUILD_REVISION \"${identity}\"\n")
set(existing "")
if(EXISTS "${OUTPUT}")
    file(READ "${OUTPUT}" existing)
endif()
if(NOT existing STREQUAL content)
    file(WRITE "${OUTPUT}" "${content}")
endif()
