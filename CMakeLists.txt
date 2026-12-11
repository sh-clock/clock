cmake_minimum_required(VERSION 3.16)

# One ESP-IDF project, three targets:
#   esp32p4  — clock application (display + alarm engine + sensors)
#   esp32c61 — network + crypto engine
#   esp32s3  — tester (sensor simulation + protocol conformance)
#
# The target is chosen with -DTARGET=... (idf.py -DSDKCONFIG_DEFAULTS...)
# plus per-target "sdkconfig.<target>" files. CI builds all three.

# Project target selection: honour $TARGET, else the IDF_TARGET env var,
# else fall back to esp32p4 (the production app).
if(NOT DEFINED TARGET)
    if(DEFINED ENV{IDF_TARGET})
        set(TARGET $ENV{IDF_TARGET})
    else()
        set(TARGET esp32p4)
    endif()
endif()

set(EXTRA_COMPONENT_DIRS "")
if("${TARGET}" STREQUAL "esp32p4")
    list(APPEND EXTRA_COMPONENT_DIRS ${CMAKE_CURRENT_LIST_DIR}/components/clock_app
                                     ${CMAKE_CURRENT_LIST_DIR}/components/sensors
                                     ${CMAKE_CURRENT_LIST_DIR}/components/sim_hw)
elseif("${TARGET}" STREQUAL "esp32s3")
    # tester: same application sources, S3 pins, simulated sensors + emulated display
    list(APPEND EXTRA_COMPONENT_DIRS ${CMAKE_CURRENT_LIST_DIR}/components/clock_app
                                     ${CMAKE_CURRENT_LIST_DIR}/components/sensors
                                     ${CMAKE_CURRENT_LIST_DIR}/components/sim_hw)
elseif("${TARGET}" STREQUAL "esp32c61")
    # engine: no app, no sensors, no display components
    list(APPEND EXTRA_COMPONENT_DIRS ${CMAKE_CURRENT_LIST_DIR}/components/clock_app)
else()
    message(FATAL_ERROR "Unknown TARGET '${TARGET}' (expected esp32p4 / esp32c61 / esp32s3)")
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(clock)

# Warnings are errors for our own components only (not for managed deps)
foreach(comp clock_app sensors sim_hw)
    if(TARGET __idf_${comp})
        target_compile_options(__idf_${comp} PRIVATE -Wall -Wextra -Werror)
    endif()
endforeach()
