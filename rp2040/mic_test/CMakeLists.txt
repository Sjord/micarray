cmake_minimum_required(VERSION 3.13)

if (NOT DEFINED PICO_SDK_PATH)
    set(PICO_SDK_PATH ${CMAKE_CURRENT_LIST_DIR}/../../../pico-sdk)
endif()

include(${PICO_SDK_PATH}/external/pico_sdk_import.cmake)

project(mic_test C CXX ASM)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)

pico_sdk_init()

add_executable(mic_test
    mic_test.c
    )

pico_generate_pio_header(mic_test ${CMAKE_CURRENT_LIST_DIR}/i2s.pio)

target_link_libraries(mic_test pico_stdlib hardware_pio hardware_dma)

pico_enable_stdio_usb(mic_test 1)
pico_enable_stdio_uart(mic_test 0)

pico_add_extra_outputs(mic_test)
