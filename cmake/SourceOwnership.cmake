include_guard(GLOBAL)

# Every production file under src/ belongs to exactly one target. Small targets claim their files
# by name first; broad targets then take whatever is left in their directories.
#
# javelin_target_sources(<target> [FILES <path>...] [DIRECTORIES <dir>...] [EXCLUDE <path>...])
#
# Paths are relative to the project root. A FILES entry that another target already claimed is an
# error. DIRECTORIES take every unclaimed .cpp and .h beneath them. EXCLUDE claims files for no
# target, so no later directory picks them up.
function(javelin_target_sources target)
    cmake_parse_arguments(PARSE_ARGV 1 arg "" "" "FILES;DIRECTORIES;EXCLUDE")
    set(sources)
    foreach(file IN LISTS arg_FILES arg_EXCLUDE)
        set(path "${PROJECT_SOURCE_DIR}/${file}")
        if(NOT EXISTS "${path}")
            message(FATAL_ERROR "${target} claims a missing source: ${file}")
        endif()
        get_property(owner GLOBAL PROPERTY "JAVELIN_SOURCE_OWNER:${path}")
        if(owner)
            message(FATAL_ERROR "${file} belongs to ${owner}; ${target} cannot claim it")
        endif()
        if(file IN_LIST arg_FILES)
            set_property(GLOBAL PROPERTY "JAVELIN_SOURCE_OWNER:${path}" "${target}")
            list(APPEND sources "${path}")
        else()
            set_property(GLOBAL PROPERTY "JAVELIN_SOURCE_OWNER:${path}" "nothing (excluded by ${target})")
        endif()
    endforeach()
    foreach(directory IN LISTS arg_DIRECTORIES)
        file(GLOB_RECURSE found CONFIGURE_DEPENDS
            "${PROJECT_SOURCE_DIR}/${directory}/*.cpp"
            "${PROJECT_SOURCE_DIR}/${directory}/*.h"
        )
        foreach(path IN LISTS found)
            get_property(owner GLOBAL PROPERTY "JAVELIN_SOURCE_OWNER:${path}")
            if(NOT owner)
                set_property(GLOBAL PROPERTY "JAVELIN_SOURCE_OWNER:${path}" "${target}")
                list(APPEND sources "${path}")
            endif()
        endforeach()
    endforeach()
    target_sources(${target} PRIVATE ${sources})
endfunction()

# javelin_forbid_source_patterns(<target> MESSAGE <text> PATTERNS <regex>... [EXCEPT <path>...])
#
# Fails configuration when any of the target's sources under src/ matches one of the patterns.
# EXCEPT paths are relative to the project root.
function(javelin_forbid_source_patterns target)
    cmake_parse_arguments(PARSE_ARGV 1 arg "" "MESSAGE" "PATTERNS;EXCEPT")
    list(TRANSFORM arg_EXCEPT PREPEND "${PROJECT_SOURCE_DIR}/")
    get_target_property(sources ${target} SOURCES)
    foreach(path IN LISTS sources)
        string(FIND "${path}" "${PROJECT_SOURCE_DIR}/src/" prefix)
        if(NOT prefix EQUAL 0 OR path IN_LIST arg_EXCEPT)
            continue()
        endif()
        file(READ "${path}" contents)
        foreach(pattern IN LISTS arg_PATTERNS)
            if(contents MATCHES "${pattern}")
                message(FATAL_ERROR "${arg_MESSAGE}: ${path} matches ${pattern}")
            endif()
        endforeach()
    endforeach()
endfunction()
