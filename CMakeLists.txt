cmake_minimum_required(VERSION 3.24)

set(IDF_TARGET "esp32s3")
set(CMAKE_C_STANDARD 17)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/VERSION")
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/VERSION" PRINTSPHERE_RELEASE_VERSION LIMIT_COUNT 1)
set(PROJECT_VER "${PRINTSPHERE_RELEASE_VERSION}")
set(PRINTSPHERE_HW_VARIANT "lcd_2_8c" CACHE STRING
    "PrintSphere hardware variant: lcd_2_8c or amoled_1_75")
set_property(CACHE PRINTSPHERE_HW_VARIANT PROPERTY STRINGS "lcd_2_8c" "amoled_1_75")
option(PRINTSPHERE_AMOLED_PIN_SPI_CORE "Pin AMOLED SPI ISR and application to the LVGL core" ON)
option(PRINTSPHERE_AMOLED_ASYNC_TE "Test the AMOLED async full-frame TE pipeline" OFF)
if(PRINTSPHERE_AMOLED_ASYNC_TE)
    if(NOT PRINTSPHERE_HW_VARIANT STREQUAL "amoled_1_75")
        message(FATAL_ERROR "Async TE requires the amoled_1_75 hardware variant")
    endif()
    string(APPEND PRINTSPHERE_RELEASE_VERSION "-te-async")
    set(PROJECT_VER "${PRINTSPHERE_RELEASE_VERSION}")
endif()
option(PRINTSPHERE_AMOLED_SPI_TRACE "Trace the AMOLED display's SPI calls in /api/health" OFF)
if(PRINTSPHERE_AMOLED_SPI_TRACE)
    if(NOT PRINTSPHERE_HW_VARIANT STREQUAL "amoled_1_75")
        message(FATAL_ERROR "AMOLED SPI tracing requires the amoled_1_75 hardware variant")
    endif()
    string(APPEND PRINTSPHERE_RELEASE_VERSION "-spi-diag")
    set(PROJECT_VER "${PRINTSPHERE_RELEASE_VERSION}")
endif()

if(PRINTSPHERE_HW_VARIANT STREQUAL "lcd_2_8c")
    set(PRINTSPHERE_HW_VARIANT_LABEL "2.8C")
    set(PRINTSPHERE_BSP_COMPONENT "esp32_s3_touch_lcd_2_8c")
    set(PRINTSPHERE_HW_COMPILE_DEFINE "PRINTSPHERE_HW_VARIANT_LCD_2_8C=1")
    set(PRINTSPHERE_RELEASE_ROOT "${CMAKE_SOURCE_DIR}/release/2.8c")
    set(PRINTSPHERE_RELEASE_VERSION_SUFFIX "${PRINTSPHERE_RELEASE_VERSION}-2.8c")
    set(EXCLUDE_COMPONENTS esp32_s3_touch_amoled_1_75)
elseif(PRINTSPHERE_HW_VARIANT STREQUAL "amoled_1_75")
    set(PRINTSPHERE_HW_VARIANT_LABEL "1.75 AMOLED")
    set(PRINTSPHERE_BSP_COMPONENT "esp32_s3_touch_amoled_1_75")
    set(PRINTSPHERE_HW_COMPILE_DEFINE "PRINTSPHERE_HW_VARIANT_AMOLED_1_75=1")
    set(PRINTSPHERE_RELEASE_ROOT "${CMAKE_SOURCE_DIR}/release")
    set(PRINTSPHERE_RELEASE_VERSION_SUFFIX "${PRINTSPHERE_RELEASE_VERSION}")
    set(EXCLUDE_COMPONENTS esp32_s3_touch_lcd_2_8c)
else()
    message(FATAL_ERROR
        "Unsupported PRINTSPHERE_HW_VARIANT='${PRINTSPHERE_HW_VARIANT}'. "
        "Use 'lcd_2_8c' or 'amoled_1_75'.")
endif()

if(NOT DEFINED SDKCONFIG)
    set(SDKCONFIG "${CMAKE_BINARY_DIR}/sdkconfig" CACHE FILEPATH "Board-specific sdkconfig")
endif()
include($ENV{IDF_PATH}/tools/cmake/project.cmake)

# Some SDK distributions have a readable HEAD but no usable submodule
# worktrees. If IDF's dirty check failed, identify the actual SDK revision
# explicitly and mark the unavailable worktree check in the app descriptor.
idf_build_get_property(PS_SDK_DESC IDF_VER)
if(PS_SDK_DESC MATCHES "NOTFOUND$" OR PS_SDK_DESC STREQUAL "")
    execute_process(COMMAND git -C "$ENV{IDF_PATH}" rev-parse --short=10 HEAD
                    OUTPUT_VARIABLE PS_SDK_REV OUTPUT_STRIP_TRAILING_WHITESPACE
                    COMMAND_ERROR_IS_FATAL ANY)
    if(NOT PS_SDK_REV MATCHES "^[0-9a-f]+$")
        message(FATAL_ERROR "Cannot determine ESP-IDF revision")
    endif()
    set(PS_SDK_DESC "v${IDF_VERSION_MAJOR}.${IDF_VERSION_MINOR}.${IDF_VERSION_PATCH}-g${PS_SDK_REV}-unchecked")
    message(WARNING "ESP-IDF worktree check unavailable. Using ${PS_SDK_DESC}.")
    idf_build_get_property(PS_DEFS COMPILE_DEFINITIONS)
    list(FILTER PS_DEFS EXCLUDE REGEX "^IDF_VER=")
    list(APPEND PS_DEFS "IDF_VER=\"${PS_SDK_DESC}\"")
    idf_build_set_property(COMPILE_DEFINITIONS "${PS_DEFS}")
    idf_build_set_property(IDF_VER "${PS_SDK_DESC}")
endif()
# Selecting a board must never rewrite the other board's pinned dependency set.
set(PS_PATCH_DIR "${CMAKE_SOURCE_DIR}/tools/patches")
set(PS_LOCK "${CMAKE_BINARY_DIR}/dependencies.lock")
configure_file("${PS_PATCH_DIR}/dependencies.${PRINTSPHERE_HW_VARIANT}.lock" "${PS_LOCK}" COPYONLY)
idf_build_set_property(DEPENDENCIES_LOCK "${PS_LOCK}")
if(PRINTSPHERE_HW_VARIANT STREQUAL "lcd_2_8c")
    set(PRINTSPHERE_PROJECT_ID "printsphere_2_8c_p2")
else()
    set(PRINTSPHERE_PROJECT_ID "printsphere_1_75_p2")
endif()
project(${PRINTSPHERE_PROJECT_ID})
if(NOT CONFIG_FREERTOS_HZ EQUAL 1000 OR CONFIG_LV_USE_FREERTOS_TASK_NOTIFY)
    message(FATAL_ERROR
        "Set CONFIG_FREERTOS_HZ=1000 in the board sdkconfig, disable "
        "CONFIG_LV_USE_FREERTOS_TASK_NOTIFY.")
endif()
if(CONFIG_MBEDTLS_DEBUG AND NOT PRINTSPHERE_RELEASE_VERSION MATCHES "[-_]debug")
    message(FATAL_ERROR
        "TLS tracing is enabled in the cached sdkconfig. Disable CONFIG_MBEDTLS_DEBUG "
        "(Component config > mbedTLS > Enable mbedTLS debugging). "
        "Tracing is only allowed for an explicitly named -debug/_debug version.")
endif()
if(NOT "${IDF_VERSION_MAJOR}.${IDF_VERSION_MINOR}.${IDF_VERSION_PATCH}" STREQUAL "5.5.5")
    message(FATAL_ERROR "PrintSphere requires tested ESP-IDF v5.5.5")
endif()

# Only the selected sources are replaced. Keep the original component
# targets, private includes and unmodified managed directories.
find_package(Python3 REQUIRED COMPONENTS Interpreter)
function(printsphere_patch_component kind component patch)
    idf_component_get_property(root ${component} COMPONENT_DIR)
    idf_component_get_property(lib ${component} COMPONENT_LIB)
    set(output "${CMAKE_BINARY_DIR}/patched_${kind}")
    set(patcher "${PS_PATCH_DIR}/apply_adapter_patches.py")
    set(command "${Python3_EXECUTABLE}" "${patcher}" --root "${root}" --output "${output}")
    if(kind STREQUAL "mqtt")
        list(APPEND command --mqtt)
    endif()
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${patcher}" "${PS_PATCH_DIR}/${patch}")
    execute_process(COMMAND ${command} COMMAND_ERROR_IS_FATAL ANY)
    get_target_property(sources ${lib} SOURCES)
    foreach(src IN LISTS ARGN)
        if(NOT "${root}/${src}" IN_LIST sources)
            message(FATAL_ERROR "Unexpected ${component} source layout: ${src}")
        endif()
        get_filename_component(name "${src}" NAME)
        list(REMOVE_ITEM sources "${root}/${src}")
        list(APPEND sources "${output}/${name}")
    endforeach()
    set_property(TARGET ${lib} PROPERTY SOURCES "${sources}")
    add_custom_target(printsphere_verify_${kind} COMMAND ${command} --verify VERBATIM)
    add_dependencies(${lib} printsphere_verify_${kind})
endfunction()

printsphere_patch_component(adapter espressif__esp_lvgl_adapter lvgl-0.8.0_1-fixes.patch
    src/adapter/esp_lv_adapter.c src/display/bridge/v9/lvgl_bridge_v9.c src/display/display_te_sync.c)
printsphere_patch_component(mqtt espressif__mqtt mqtt-1.0.0-psram.patch mqtt_client.c lib/mqtt_msg.c)
idf_component_get_property(PS_ADAPTER_LIB espressif__esp_lvgl_adapter COMPONENT_LIB)
if(PRINTSPHERE_HW_VARIANT STREQUAL "amoled_1_75")
    # Move the TE path's byte swap from the PSRAM frame to the existing DMA
    # copy. Keep both halves of this contract on the same build condition.
    if(NOT CONFIG_LV_COLOR_DEPTH EQUAL 16)
        message(FATAL_ERROR "AMOLED DMA staging requires RGB565")
    endif()
    idf_component_get_property(PS_BSP_LIB ${PRINTSPHERE_BSP_COMPONENT} COMPONENT_LIB)
    target_compile_definitions(${PS_ADAPTER_LIB} PRIVATE PRINTSPHERE_HW_VARIANT_AMOLED_1_75=1)
    if(PRINTSPHERE_AMOLED_ASYNC_TE)
        # Async TE already converts RGB565 while merging the staging image.
        target_compile_definitions(${PS_ADAPTER_LIB} PRIVATE PRINTSPHERE_AMOLED_ASYNC_TE=1)
        target_compile_definitions(${PS_BSP_LIB} PUBLIC PRINTSPHERE_AMOLED_ASYNC_TE=1)
    else()
        target_compile_definitions(${PS_ADAPTER_LIB} PRIVATE PRINTSPHERE_AMOLED_STAGE_RGB565_SWAP=1)
        target_compile_definitions(${PS_BSP_LIB} PRIVATE PRINTSPHERE_AMOLED_STAGE_RGB565_SWAP=1)
    endif()
endif()

# Work around an Xtensa GCC ICE seen in ESP-IDF 5.5.2 while compiling
# esp_lcd_panel_rgb.c with the default debug/-Og flags on Windows.
idf_component_get_property(ESP_LCD_DIR esp_lcd COMPONENT_DIR)
idf_component_get_property(ESP_LCD_LIB esp_lcd COMPONENT_LIB)
if(ESP_LCD_DIR AND ESP_LCD_LIB)
    set_source_files_properties(
        "${ESP_LCD_DIR}/rgb/esp_lcd_panel_rgb.c"
        TARGET_DIRECTORY ${ESP_LCD_LIB}
        PROPERTIES
            COMPILE_OPTIONS "-O0"
    )
endif()

# Bind the generated app and its flash inputs to this build, before packaging.
set(PS_PACKAGER "${CMAKE_SOURCE_DIR}/tools/package_initial_flash.py")
set(PS_MANIFEST "${CMAKE_BINARY_DIR}/firmware-inputs.json")
add_custom_command(OUTPUT "${PS_MANIFEST}"
    COMMAND "${Python3_EXECUTABLE}" "${PS_PACKAGER}" --capture-build
            --build-dir "${CMAKE_BINARY_DIR}" --board "${PRINTSPHERE_HW_VARIANT}"
            --version "${PRINTSPHERE_RELEASE_VERSION_SUFFIX}"
            --idf-version "${IDF_VERSION_MAJOR}.${IDF_VERSION_MINOR}.${IDF_VERSION_PATCH}"
    DEPENDS "${CMAKE_BINARY_DIR}/.bin_timestamp" "${CMAKE_BINARY_DIR}/flasher_args.json"
            "${PS_LOCK}" "${PS_PACKAGER}"
    VERBATIM)
add_custom_target(printsphere_capture ALL DEPENDS "${PS_MANIFEST}")
add_dependencies(printsphere_capture gen_project_binary bootloader partition_table_bin blank_ota_data)
add_custom_target(release_initial_flash
    COMMAND "${Python3_EXECUTABLE}" "${PS_PACKAGER}"
            --build-dir "${CMAKE_BINARY_DIR}" --release-root "${PRINTSPHERE_RELEASE_ROOT}"
            --board "${PRINTSPHERE_HW_VARIANT}" --version "${PRINTSPHERE_RELEASE_VERSION_SUFFIX}"
    DEPENDS app printsphere_capture
    COMMENT "Packaging ${PRINTSPHERE_HW_VARIANT_LABEL} release images"
    VERBATIM)
