# Breezedude FANET ground station - ESP-IDF port
#
# Build:   idf.py set-target esp32s3   (or esp32c6)
#          idf.py build flash monitor
#
# The web UI in www/ is minified + gzipped into a LittleFS image that is
# flashed into the "www" partition alongside the application.
cmake_minimum_required(VERSION 3.16)

set(SUPPORTED_TARGETS esp32s3 esp32c6)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

# Every object also gets a .ci file: its call graph with the stack each
# function needs. scripts/check_stack.py adds them up per task after linking.
idf_build_set_property(COMPILE_OPTIONS "-fcallgraph-info=su" APPEND)
project(breezedude_gs)

# ---------------------------------------------------------------------------
# Static web assets -> LittleFS image for the "www" partition
# ---------------------------------------------------------------------------
set(WWW_SRC_DIR  ${CMAKE_CURRENT_SOURCE_DIR}/www)
set(WWW_DATA_DIR ${CMAKE_BINARY_DIR}/wwwdata)

# CONFIGURE_DEPENDS: adding or removing a web asset re-runs CMake by itself.
file(GLOB WWW_SOURCES CONFIGURE_DEPENDS ${WWW_SRC_DIR}/*)

# The image carries the firmware version it belongs to (version.txt), so a
# station can tell whether its web UI matches the running firmware.
add_custom_command(
    OUTPUT  ${WWW_DATA_DIR}/.stamp
    COMMAND ${python} ${CMAKE_CURRENT_SOURCE_DIR}/scripts/build_www.py
            ${WWW_SRC_DIR} ${WWW_DATA_DIR} ${CONFIG_APP_PROJECT_VER}
    DEPENDS ${WWW_SOURCES} ${CMAKE_CURRENT_SOURCE_DIR}/scripts/build_www.py
            ${CMAKE_BINARY_DIR}/config/sdkconfig.h
    COMMENT "Minifying and compressing web assets"
    VERBATIM
)
add_custom_target(www_assets DEPENDS ${WWW_DATA_DIR}/.stamp)

littlefs_create_partition_image(www ${WWW_DATA_DIR} FLASH_IN_PROJECT DEPENDS www_assets)

# ---------------------------------------------------------------------------
# Stack and heap budget, checked after every link
# ---------------------------------------------------------------------------
# A stack that is too small or a heap that can run out shows up in the field
# as a restart under some combination of events. Both are added up from the
# build instead: see the two scripts. Budgets exist for the ESP32-S3.
if(CONFIG_IDF_TARGET_ESP32S3)
    idf_build_get_property(bdgs_sdkconfig SDKCONFIG)
    add_custom_command(TARGET ${CMAKE_PROJECT_NAME}.elf POST_BUILD
        COMMAND ${python} ${CMAKE_CURRENT_SOURCE_DIR}/scripts/check_stack.py ${CMAKE_BINARY_DIR}
                --sdkconfig ${bdgs_sdkconfig}
        COMMAND ${python} ${CMAKE_CURRENT_SOURCE_DIR}/scripts/check_memory.py ${CMAKE_BINARY_DIR}
                --sdkconfig ${bdgs_sdkconfig}
        VERBATIM
    )
endif()
