cmake_minimum_required(VERSION 3.22)
set(IDF_TARGET esp32s3)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
idf_build_set_property(MINIMAL_BUILD ON)
project(esp_display_control)

# ESP-IDF 6.1 exposes FatFs LFN in menuconfig but has no exFAT switch.
# Propagate the same file-size and volume layout to FatFs and its callers.
idf_component_get_property(fatfs_lib fatfs COMPONENT_LIB)
target_compile_options(${fatfs_lib} PUBLIC
    "$<$<COMPILE_LANGUAGE:C,CXX>:-include${CMAKE_CURRENT_SOURCE_DIR}/main/fatfs_config.h>")
