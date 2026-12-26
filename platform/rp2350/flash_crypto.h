/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Flash encryption for the storage area.
 *
 * Until a storage key is present in OTP, reads and writes stay in plaintext.
 * After the key is written, the next boot encrypts existing data in place.
 */
#ifndef CANOKEY_RP2350_FLASH_CRYPTO_H
#define CANOKEY_RP2350_FLASH_CRYPTO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Load the OTP key and migrate plaintext storage if needed. 0 on success. */
int flash_crypto_init(void);

bool flash_crypto_active(void);

/* True when a failed mount must not format the storage area. */
bool flash_crypto_holds_data(void);

/* True when every LittleFS sector is still erased. */
bool flash_crypto_lfs_blank(void);

void flash_crypto_read(uint32_t offset, void *buf, size_t len);
void flash_crypto_program(uint32_t offset, const uint8_t *data, size_t len);
void flash_crypto_erased(uint32_t offset);

/* 0 if a storage key is present. The key is 32 bytes. */
int flash_otp_storage_key(uint8_t key[32]);

#endif
