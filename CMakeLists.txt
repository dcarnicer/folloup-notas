cmake_minimum_required(VERSION 3.16)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Firmware version (OTA compares it with the release's): version.txt as is for a release build
# (FOLLOUP_RELEASE=1, scripts/release.py), otherwise <version>-dev+<commit>, which counts as
# older than the release of the same number.
file(STRINGS "${CMAKE_CURRENT_LIST_DIR}/version.txt" FOLLOUP_BASE_VERSION LIMIT_COUNT 1)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_LIST_DIR}/version.txt")
if("$ENV{FOLLOUP_RELEASE}" STREQUAL "1")
    set(PROJECT_VER "${FOLLOUP_BASE_VERSION}")
else()
    execute_process(COMMAND git rev-parse --short HEAD
                    WORKING_DIRECTORY "${CMAKE_CURRENT_LIST_DIR}"
                    OUTPUT_VARIABLE FOLLOUP_GIT_SHA OUTPUT_STRIP_TRAILING_WHITESPACE
                    ERROR_QUIET)
    if(NOT FOLLOUP_GIT_SHA)
        set(FOLLOUP_GIT_SHA "local")
    endif()
    set(PROJECT_VER "${FOLLOUP_BASE_VERSION}-dev+${FOLLOUP_GIT_SHA}")
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(folloup_sticky)
