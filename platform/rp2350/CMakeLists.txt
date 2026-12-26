# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.17)

set(CANOKEY_CORE_DIR ${CMAKE_CURRENT_LIST_DIR}/../..)

if(NOT DEFINED PICO_BOARD)
    set(PICO_BOARD rp2350mini_boya2m CACHE STRING "Pico SDK board")
endif()
set(PICO_PLATFORM rp2350-arm-s CACHE STRING "Cortex-M33, secure mode")
list(APPEND PICO_BOARD_HEADER_DIRS ${CMAKE_CURRENT_LIST_DIR}/boards)

include(${CMAKE_CURRENT_LIST_DIR}/pico_sdk_import.cmake)
project(canokey-rp2350 C CXX ASM)
pico_sdk_init()

set(CANOKEY_TOUCH_GPIO "" CACHE STRING "GPIO of an external touch button, in addition to BOOTSEL")
option(CANOKEY_TOUCH_ACTIVE_HIGH "The external touch button drives its GPIO high when touched" OFF)
set(CANOKEY_LFS_BLOCKS 128 CACHE STRING "4 KiB flash blocks used by the file system. Changing it loses all data")

# Core options
set(ENABLE_NFC 0)
set(HAS_TOUCH 1)
set(ENABLE_DEBUG_OUTPUT OFF CACHE BOOL "Print core debug messages on the default UART")
set(CANOKEY_VERSIONS_FILE ${CMAKE_CURRENT_LIST_DIR}/versions.cmake CACHE FILEPATH "")
set(TF_PSA_CRYPTO_CONFIG_FILE ${CMAKE_CURRENT_LIST_DIR}/include/canokey_psa_config.h CACHE FILEPATH "" FORCE)
set(TF_PSA_CRYPTO_FATAL_WARNINGS OFF CACHE BOOL "" FORCE)

add_compile_options(-ffunction-sections -fdata-sections)
include_directories(${CMAKE_CURRENT_LIST_DIR}/include)
add_compile_definitions(DEVICE_CONFIG_FILE="canokey_device_config.h")
if(NOT ENABLE_DEBUG_OUTPUT)
    add_compile_definitions(LFS_NO_DEBUG LFS_NO_WARN LFS_NO_ERROR LFS_NO_ASSERT)
endif()

add_subdirectory(${CANOKEY_CORE_DIR} canokey-core)

add_executable(canokey
    main.c
    device.c
    usbd_ll.c
    storage.c
    flash_config.c
    flash_crypto.c
    otp_key.c
    rng.c
    provision.c
    attestation.c
    vendor.c
)
pico_generate_pio_header(canokey ${CMAKE_CURRENT_LIST_DIR}/ws2812.pio)

target_include_directories(canokey PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}
    ${CANOKEY_CORE_DIR}/applets/ctap
)
target_compile_definitions(canokey PRIVATE
    CANOKEY_LFS_BLOCKS=${CANOKEY_LFS_BLOCKS}
    # mbedtls reports allocation failures to the host; do not halt on them.
    PICO_MALLOC_PANIC=0
)
if(NOT CANOKEY_TOUCH_GPIO STREQUAL "")
    target_compile_definitions(canokey PRIVATE
        CANOKEY_TOUCH_GPIO=${CANOKEY_TOUCH_GPIO}
        CANOKEY_TOUCH_ACTIVE_HIGH=$<BOOL:${CANOKEY_TOUCH_ACTIVE_HIGH}>
    )
endif()

target_link_libraries(canokey
    canokey-core
    pico_stdlib
    pico_unique_id
    pico_sha256
    hardware_flash
    hardware_irq
    hardware_pio
    hardware_resets
    hardware_sync
    hardware_timer
)

# Keep the firmware out of the storage area at the top of flash. The layout is
# in flash_layout.h: the file system, two config sectors and one sector that
# is left unused for the RP2350-E10 UF2 workaround.
if(NOT PICO_FLASH_SIZE_BYTES)
    message(FATAL_ERROR "The board header must set PICO_FLASH_SIZE_BYTES with pico_board_cmake_set_default")
endif()
set(PICO_FLASH_SIZE_BYTES_STRING "${PICO_FLASH_SIZE_BYTES} - (${CANOKEY_LFS_BLOCKS} + 3) * 4096")
configure_file(
    ${PICO_SDK_PATH}/src/rp2_common/pico_standard_link/pico_flash_region.template.ld
    ${CMAKE_CURRENT_BINARY_DIR}/ld/pico_flash_region.ld
)
pico_add_linker_script_override_path(canokey ${CMAKE_CURRENT_BINARY_DIR}/ld FILES pico_flash_region.ld)

pico_set_program_name(canokey "canokey")
pico_set_program_description(canokey "CanoKey security key for RP2350")
if(ENABLE_DEBUG_OUTPUT)
    pico_enable_stdio_uart(canokey 1)
else()
    pico_enable_stdio_uart(canokey 0)
endif()
pico_enable_stdio_usb(canokey 0)

# Signing does not turn on secure boot. The OTP file written by picotool also
# sets secure_boot_enable; split-otp.py removes that bit so the board can be
# flashed and checked before any OTP write.
option(CANOKEY_SIGN "Sign the firmware and write the boot-key OTP file" OFF)
set(CANOKEY_SIGN_KEY "" CACHE FILEPATH "secp256k1 private key used when CANOKEY_SIGN is on")
if(CANOKEY_SIGN)
    if(NOT CANOKEY_SIGN_KEY OR NOT EXISTS ${CANOKEY_SIGN_KEY})
        message(FATAL_ERROR "CANOKEY_SIGN needs CANOKEY_SIGN_KEY pointing at a secp256k1 PEM file")
    endif()
    pico_sign_binary(canokey ${CANOKEY_SIGN_KEY})
    pico_set_otp_key_output_file(canokey ${CMAKE_CURRENT_BINARY_DIR}/canokey.otp.json)
endif()
pico_add_extra_outputs(canokey)
if(CANOKEY_SIGN)
    add_custom_command(TARGET canokey POST_BUILD
        COMMAND python3 ${CMAKE_CURRENT_LIST_DIR}/split-otp.py
                ${CMAKE_CURRENT_BINARY_DIR}/canokey.otp.json
                ${CMAKE_CURRENT_BINARY_DIR}/bootkey.otp.json
                ${CMAKE_CURRENT_BINARY_DIR}/secure-boot.otp.json
        VERBATIM)
endif()
