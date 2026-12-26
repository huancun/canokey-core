/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Storage area at the top of flash, from high to low addresses:
 *
 *   1 sector   unused: the UF2 "absolute block" of the RP2350-E10 workaround
 *              is written to 0x10FFFF00, which aliases onto the last sector
 *   2 sectors  core config page, A/B copies
 *   N sectors  LittleFS (CANOKEY_LFS_BLOCKS)
 *
 * The firmware lives below; CMakeLists.txt shrinks the linker's flash region
 * to match. Updating the firmware keeps the storage area.
 */
#ifndef CANOKEY_RP2350_FLASH_LAYOUT_H
#define CANOKEY_RP2350_FLASH_LAYOUT_H

#ifndef CANOKEY_FLASH_SIZE
#include "hardware/flash.h"
#define CANOKEY_FLASH_SIZE PICO_FLASH_SIZE_BYTES
#define CANOKEY_SECTOR_SIZE FLASH_SECTOR_SIZE
#endif

#define CANOKEY_E10_SECTORS 1u
#define CANOKEY_CONFIG_SECTORS 2u

#define CANOKEY_CONFIG_OFFSET                                                                                          \
  (CANOKEY_FLASH_SIZE - (CANOKEY_E10_SECTORS + CANOKEY_CONFIG_SECTORS) * CANOKEY_SECTOR_SIZE)
#define CANOKEY_LFS_OFFSET (CANOKEY_CONFIG_OFFSET - CANOKEY_LFS_BLOCKS * CANOKEY_SECTOR_SIZE)

#endif
