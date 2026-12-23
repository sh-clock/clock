cmake_minimum_required(VERSION 3.16)

# One ESP-IDF project, two hardware targets:
#   esp32p4  — clock application (display + alarm engine + sensors)
#   esp32c61 — network + crypto engine
#
# All application/engine code lives in main/ and is selected there via
# Kconfig (CONFIG_CLOCK_ENGINE_BUILD, CONFIG_CLOCK_SENSOR_SIM). The
# target comes from IDF_TARGET (per-target sdkconfig.<target> files).
# The old S3 tester line is archived on branch s3-legacy-archived.

if(NOT DEFINED TARGET)
    if(DEFINED ENV{IDF_TARGET})
        set(TARGET $ENV{IDF_TARGET})
    else()
        set(TARGET esp32p4)
    endif()
endif()

if(NOT "${TARGET}" MATCHES "^(esp32p4|esp32c61)$")
    message(FATAL_ERROR "Unknown TARGET '${TARGET}' (expected esp32p4 / esp32c61)")
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(clock)
