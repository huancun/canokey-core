/* SPDX-License-Identifier: Apache-2.0 */
/* Flash primitives used by the config page store (storage.c, or a host fake). */
#ifndef CANOKEY_RP2350_FLASH_OPS_H
#define CANOKEY_RP2350_FLASH_OPS_H

#include <stddef.h>
#include <stdint.h>

void flash_ops_read(uint32_t offset, void *buf, size_t len);
/* Erase the sector at offset, then program len bytes (a multiple of 256). */
void flash_ops_rewrite_sector(uint32_t offset, const uint8_t *data, size_t len);

/* Direct flash access, used while migrating plaintext data. */
void flash_raw_read(uint32_t offset, void *buf, size_t len);
void flash_raw_erase(uint32_t offset);
void flash_raw_program(uint32_t offset, const uint8_t *data, size_t len);
uint32_t flash_ops_lock(void);
void flash_ops_unlock(uint32_t state);

/* Load the config page into RAM; call before any IRQ reads it. */
void flash_config_load(void);

#endif
