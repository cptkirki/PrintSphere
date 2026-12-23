# Modified by PrintSphere for the AMOLED SPI interrupt and display driver.
idf_component_register(
    SRCS "esp32_s3_touch_amoled_1_75.c" ${SRC_VER}
    INCLUDE_DIRS "include" "include/bsp"
    PRIV_INCLUDE_DIRS "priv_include"
    REQUIRES driver esp_driver_i2c esp_driver_gpio esp_driver_i2s esp_driver_sdmmc esp_lcd
    PRIV_REQUIRES esp_timer spiffs esp_psram fatfs usb esp_driver_ledc
)

if(PRINTSPHERE_AMOLED_PIN_SPI_CORE)
    target_compile_definitions(${COMPONENT_LIB} PUBLIC PRINTSPHERE_AMOLED_SPI_CORE=1)
endif()
