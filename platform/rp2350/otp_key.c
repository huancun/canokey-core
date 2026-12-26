/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Storage key in OTP page 3, the first user page.
 *
 * Rows 0xC0..0xCF hold 32 bytes, low byte first. Row 0xD0 holds the magic
 * 0x4B31 once the key has been written. All of these rows use ECC.
 */
#include <string.h>

#include "flash_crypto.h"
#include "hardware/regs/addressmap.h"

#define OTP_KEY_ROW 0x0C0u
#define OTP_KEY_ROWS 16u
#define OTP_MAGIC_ROW 0x0D0u
#define OTP_MAGIC 0x4B31u

// ECC-corrected OTP window. A 32-bit read returns two neighbouring rows.
static uint16_t otp_ecc_row(uint16_t row) {
  const uint16_t even = (uint16_t)(row & ~1u);
  const uint32_t word = *(volatile uint32_t *)(OTP_DATA_BASE + (uint32_t)even * 2u);
  return (row & 1u) ? (uint16_t)(word >> 16) : (uint16_t)word;
}

int flash_otp_storage_key(uint8_t key[32]) {
  if (otp_ecc_row(OTP_MAGIC_ROW) != OTP_MAGIC) return -1;
  for (unsigned i = 0; i < OTP_KEY_ROWS; ++i) {
    const uint16_t value = otp_ecc_row((uint16_t)(OTP_KEY_ROW + i));
    key[i * 2] = (uint8_t)value;
    key[i * 2 + 1] = (uint8_t)(value >> 8);
  }
  return 0;
}
