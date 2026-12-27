if(DEFINED PYTHON AND EXISTS "${PYTHON}")
    set(AIR_PYTHON "${PYTHON}")
else()
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    set(AIR_PYTHON "${Python3_EXECUTABLE}")
endif()

set(AIR_SPEC "${CMAKE_CURRENT_LIST_DIR}/../../hardware/spec.yaml")
set(AIR_GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${AIR_GENERATED_DIR}")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_LIST_DIR}/../tools/generate_dev_config.py")
execute_process(
    COMMAND "${AIR_PYTHON}" "${CMAKE_CURRENT_LIST_DIR}/../tools/generate_dev_config.py"
            "${AIR_GENERATED_DIR}/air_dev_config.h" ""
    RESULT_VARIABLE AIR_DEV_RESULT
)
if(NOT AIR_DEV_RESULT EQUAL 0)
    message(FATAL_ERROR "Cannot generate dev configuration header")
endif()

set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${AIR_SPEC}")
execute_process(
    COMMAND "${AIR_PYTHON}" "${CMAKE_CURRENT_LIST_DIR}/../tools/generate_board_pins.py"
            "${AIR_SPEC}" "${AIR_GENERATED_DIR}/board_pins.h"
    RESULT_VARIABLE AIR_PIN_RESULT
    OUTPUT_VARIABLE AIR_PIN_OUTPUT
    ERROR_VARIABLE AIR_PIN_ERROR
)
if(NOT AIR_PIN_RESULT EQUAL 0)
    message(FATAL_ERROR "Cannot generate Air pin definitions: ${AIR_PIN_OUTPUT} ${AIR_PIN_ERROR}")
endif()

set(AIR_LED_SOURCE "${CMAKE_CURRENT_LIST_DIR}/led_patterns.json")
set(AIR_LED_GZ "${AIR_GENERATED_DIR}/led_patterns.json.gz")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${AIR_LED_SOURCE}" "${CMAKE_CURRENT_LIST_DIR}/../tools/generate_led_patterns.py")
execute_process(
    COMMAND "${AIR_PYTHON}" "${CMAKE_CURRENT_LIST_DIR}/../tools/generate_led_patterns.py"
            "${AIR_LED_SOURCE}" "${AIR_GENERATED_DIR}/air_led_patterns_generated.h"
    RESULT_VARIABLE AIR_LED_RESULT
)
if(NOT AIR_LED_RESULT EQUAL 0)
    message(FATAL_ERROR "Cannot generate LED timelines")
endif()
execute_process(
    COMMAND "${AIR_PYTHON}" "${CMAKE_CURRENT_LIST_DIR}/../tools/gzip_index.py" "${AIR_LED_SOURCE}" "${AIR_LED_GZ}"
    RESULT_VARIABLE AIR_LED_GZ_RESULT
)
if(NOT AIR_LED_GZ_RESULT EQUAL 0)
    message(FATAL_ERROR "Cannot compress LED timeline JSON")
endif()

if(NOT CMAKE_BUILD_EARLY_EXPANSION)
    if(NOT CONFIG_BT_ENABLED OR NOT CONFIG_BT_NIMBLE_ENABLED)
        message(FATAL_ERROR "Luma Air unified firmware requires NimBLE Bluetooth enabled")
    endif()
endif()

set(AIR_PAGE "${CMAKE_CURRENT_LIST_DIR}/product.html")
set(AIR_PAGE_GZ "${AIR_GENERATED_DIR}/index.html.gz")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${AIR_PAGE}" "${CMAKE_CURRENT_LIST_DIR}/../tools/gzip_index.py")
execute_process(
    COMMAND "${AIR_PYTHON}" "${CMAKE_CURRENT_LIST_DIR}/../tools/gzip_index.py" "${AIR_PAGE}" "${AIR_PAGE_GZ}"
    RESULT_VARIABLE AIR_PAGE_RESULT
    OUTPUT_VARIABLE AIR_PAGE_OUTPUT
    ERROR_VARIABLE AIR_PAGE_ERROR
)
if(NOT AIR_PAGE_RESULT EQUAL 0)
    message(FATAL_ERROR "Cannot compress the web UI: ${AIR_PAGE_OUTPUT} ${AIR_PAGE_ERROR}")
endif()
message(STATUS "${AIR_PAGE_OUTPUT}")

set(AIR_GW_PAGE "${CMAKE_CURRENT_LIST_DIR}/gateway/manager.html")
set(AIR_GW_PAGE_GZ "${AIR_GENERATED_DIR}/manager.html.gz")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${AIR_GW_PAGE}" "${CMAKE_CURRENT_LIST_DIR}/../tools/gzip_index.py")
execute_process(
    COMMAND "${AIR_PYTHON}" "${CMAKE_CURRENT_LIST_DIR}/../tools/gzip_index.py" "${AIR_GW_PAGE}" "${AIR_GW_PAGE_GZ}"
    RESULT_VARIABLE AIR_GW_PAGE_RESULT
    OUTPUT_VARIABLE AIR_GW_PAGE_OUTPUT
    ERROR_VARIABLE AIR_GW_PAGE_ERROR
)
if(NOT AIR_GW_PAGE_RESULT EQUAL 0)
    message(FATAL_ERROR "Cannot compress the gateway UI: ${AIR_GW_PAGE_OUTPUT} ${AIR_GW_PAGE_ERROR}")
endif()
message(STATUS "${AIR_GW_PAGE_OUTPUT}")

idf_component_register(
    SRCS
        "air_product.c"
        "air_ble.c"
        "air_ble_control.c"
        "air_ble_setup.c"
        "air_diag.c"
        "air_evtlog.c"
        "air_access.c"
        "air_event.c"
        "air_lock.c"
        "app_main.c"
        "air_battery.c"
        "air_battery_trend.c"
        "air_battery_mqtt.c"
        "air_config.c"
        "air_network.c"
        "air_mqtt.c"
        "air_ha.c"
        "air_mijia.c"
        "air_mijia_crypto.c"
        "air_ota_online.c"
        "air_led.c"
        "air_led_pattern.c"
        "air_local.c"
        "air_local_core.c"
        "air_offline_plan.c"
        "air_offline.c"
        "air_offline_http.c"
        "air_offline_keys.c"
        "miio/luma_miio.c"
        "miio/luma_miio_crypto.c"
        "gateway/air_gateway.c"
        "gateway/gateway_manager.c"
        "gateway/gateway_local.c"
        "gateway/gateway_actions.c"
        "gateway/gateway_mibeacon.c"
        "gateway/gateway_led.c"
        "gateway/gateway_ota.c"
        "gateway/gateway_air_board.c"
        "gateway/gateway_protocol.c"
        "gateway/gateway_lan.c"
        "gateway/gateway_mibeacon_core.c"
    INCLUDE_DIRS "." "${AIR_GENERATED_DIR}" "miio" "gateway"
    EMBED_FILES "${AIR_PAGE_GZ}" "${AIR_LED_GZ}" "${AIR_GW_PAGE_GZ}"
    REQUIRES bootloader_support app_update esp_app_format esp_partition esp_pm bt esp_wifi esp_netif esp_event esp_http_server esp_http_client nvs_flash esp_adc esp_driver_gpio esp_driver_ledc esp_driver_usb_serial_jtag esp_timer mqtt json mbedtls lwip espcoredump
)

target_compile_definitions(${COMPONENT_LIB} PRIVATE GATEWAY_AIR_BOARD=1)
