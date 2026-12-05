# Writes the build revision header used as the GUI and daemon build identity. Run on every build;
# the header is rewritten only when the revision changes, so an unchanged revision recompiles
# nothing. Inputs: SOURCE_DIR, VERSION, OUTPUT.
execute_process(
    COMMAND git -C "${SOURCE_DIR}" describe --always --dirty --abbrev=12
    OUTPUT_VARIABLE revision
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET
    RESULT_VARIABLE result)
if(result EQUAL 0 AND NOT revision STREQUAL "")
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
