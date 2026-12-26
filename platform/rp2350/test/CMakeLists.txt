# SPDX-License-Identifier: Apache-2.0
# Host test of the RP2350 port, see host_test.c. Run it with run.sh.
cmake_minimum_required(VERSION 3.17)
project(canokey-rp2350-host-test C)

set(PORT ${CMAKE_CURRENT_LIST_DIR}/..)
set(CORE ${PORT}/../..)
if(NOT DEFINED PICO_SDK_PATH)
    set(PICO_SDK_PATH $ENV{PICO_SDK_PATH})
endif()

set(ENABLE_NFC 0)
set(HAS_TOUCH 1)
set(ENABLE_DEBUG_OUTPUT OFF CACHE BOOL "")
set(CANOKEY_VERSIONS_FILE ${PORT}/versions.cmake CACHE FILEPATH "")
set(TF_PSA_CRYPTO_CONFIG_FILE ${PORT}/include/canokey_psa_config.h CACHE FILEPATH "" FORCE)
set(TF_PSA_CRYPTO_FATAL_WARNINGS OFF CACHE BOOL "" FORCE)

add_compile_options(-g -fsanitize=address,undefined -fno-sanitize-recover=all)
add_link_options(-fsanitize=address,undefined)
include_directories(${PORT}/include)
add_compile_definitions(DEVICE_CONFIG_FILE="canokey_device_config.h" LFS_NO_DEBUG LFS_NO_WARN LFS_NO_ERROR)

add_subdirectory(${CORE} canokey-core)

add_executable(host-test
    host_test.c
    ${PORT}/usbd_ll.c
    ${PORT}/storage.c
    ${PORT}/flash_config.c
    ${PORT}/flash_crypto.c
    ${PORT}/provision.c
    ${PORT}/attestation.c
    ${PORT}/vendor.c
)
target_include_directories(host-test BEFORE PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/fake
    ${PORT}
    ${CORE}/applets/ctap
    ${PICO_SDK_PATH}/src/rp2350/hardware_regs/include
)
target_compile_definitions(host-test PRIVATE CANOKEY_LFS_BLOCKS=128)
target_link_libraries(host-test canokey-core)
