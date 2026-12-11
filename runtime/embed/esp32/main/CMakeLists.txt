get_filename_component(VMIA_RUNTIME "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)

# Resolve esp32-x86_64-worker sources from runtime/sources.txt via runtime/tools/sources.sh
execute_process(
    COMMAND sh -c ". \"${VMIA_RUNTIME}/tools/sources.sh\" && runtime_target_sources \"${VMIA_RUNTIME}\" esp32-x86_64-worker"
    OUTPUT_VARIABLE VMIA_SRCS_RAW
    OUTPUT_STRIP_TRAILING_WHITESPACE
    RESULT_VARIABLE VMIA_SRCS_RES
)
if(NOT VMIA_SRCS_RES EQUAL 0)
    message(FATAL_ERROR "Failed to resolve esp32-x86_64-worker sources from runtime/sources.txt")
endif()

string(REPLACE "\n" ";" VMIA_SRCS_LIST "${VMIA_SRCS_RAW}")
set(VMIA_SRCS "main.c")
foreach(src ${VMIA_SRCS_LIST})
    if(src)
        list(APPEND VMIA_SRCS "${src}")
    endif()
endforeach()

idf_component_register(
    SRCS ${VMIA_SRCS}
    INCLUDE_DIRS
        "${VMIA_RUNTIME}/host/esp32"
        "${VMIA_RUNTIME}/host/nommu"
        "${VMIA_RUNTIME}"
    REQUIRES spi_flash esp_psram esp_partition esp_timer esp_eth esp_wifi nvs_flash esp_netif esp_event lwip esp-tls mbedtls
)

target_compile_options(${COMPONENT_LIB} PRIVATE
    -std=gnu11
    -Wno-error
    -Wno-format
    -Wno-sign-compare
    -Wno-unused-function
    -Wno-unused-parameter
    -D_GNU_SOURCE
)
