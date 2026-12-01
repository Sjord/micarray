cmake_minimum_required(VERSION 3.13)

if (NOT DEFINED PICO_SDK_PATH)
    set(PICO_SDK_PATH ${CMAKE_CURRENT_LIST_DIR}/../../pico-sdk)
endif()

include(${PICO_SDK_PATH}/external/pico_sdk_import.cmake)

project(mic_usb C CXX ASM)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)

pico_sdk_init()

add_executable(mic_usb
    mic_usb.c
    usb_descriptors.c
    )

pico_generate_pio_header(mic_usb ${CMAKE_CURRENT_LIST_DIR}/i2s.pio)

target_include_directories(mic_usb PRIVATE ${CMAKE_CURRENT_LIST_DIR})

target_link_libraries(mic_usb
    pico_stdlib
    hardware_pio
    hardware_dma
    tinyusb_device
    tinyusb_board
    pico_usb_reset
    )

# Expose the reset interface so picotool can reboot the audio-only device.
target_compile_definitions(mic_usb PRIVATE
    PICO_ENABLE_USB_RESET_VIA_VENDOR_INTERFACE=1
    PICO_USB_RESET_INCLUDE_DEFAULT_APP_DRIVER_CB=1
    PICO_USB_RESET_SUPPORT_MS_OS_20_DESCRIPTOR=0
    PICO_ENABLE_USB_RESET_VIA_BAUD_RATE=0
    )

# USB is used by the audio class, not by stdio.
pico_enable_stdio_usb(mic_usb 0)
pico_enable_stdio_uart(mic_usb 0)

if (MIC_USB_TONE)
    target_compile_definitions(mic_usb PRIVATE MIC_USB_TONE=1)
endif()

if (MIC_USB_NO_CAPTURE)
    target_compile_definitions(mic_usb PRIVATE MIC_USB_NO_CAPTURE=1)
endif()

set(MIC_USB_GAIN_DB 12 CACHE STRING "Capture gain applied in the 24-bit domain (dB)")
target_compile_definitions(mic_usb PRIVATE MIC_USB_GAIN_DB=${MIC_USB_GAIN_DB})

if (NOT DEFINED MIC_USB_RECONNECT_ON_CLOSE)
    set(MIC_USB_RECONNECT_ON_CLOSE ON)
endif()
if (MIC_USB_RECONNECT_ON_CLOSE)
    target_compile_definitions(mic_usb PRIVATE MIC_USB_RECONNECT_ON_CLOSE=1)
endif()

pico_add_extra_outputs(mic_usb)
