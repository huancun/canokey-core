/* SPDX-License-Identifier: Apache-2.0 */
#include <aes.h>
#include <crc.h>
#include <memzero.h>
#include <platform-config.h>
#include <psa/crypto.h>
#include <string.h>

#include "flash_crypto.h"
#include "flash_layout.h"
#include "flash_ops.h"
#include "hardware/flash.h"

#define SLOT_MAGIC 0x32474643u // "CFG2", same as flash_config.c
#define SLOT_SIZE 768u
#define JOURNAL_OFFSET 3840u
#define JOURNAL_SIZE 256u
#define JOURNAL_MIG 0x3147494Du // "MIG1"
#define JOURNAL_ENC 0x31434E45u // "ENC1"

typedef struct {
  uint8_t page[PLATFORM_CONFIG_PAGE_SIZE];
  uint32_t sequence;
  uint32_t magic;
  uint32_t crc;
  uint8_t padding[SLOT_SIZE - PLATFORM_CONFIG_PAGE_SIZE - 12u];
} slot_t;

typedef struct {
  uint32_t magic;
  uint32_t next;
  uint32_t crc;
  uint8_t padding[JOURNAL_SIZE - 12u];
} journal_t;

_Static_assert(sizeof(slot_t) == SLOT_SIZE, "unexpected slot layout");
_Static_assert(JOURNAL_OFFSET + JOURNAL_SIZE == CANOKEY_SECTOR_SIZE, "journal must fill the last page");
_Static_assert(JOURNAL_OFFSET >= SLOT_SIZE, "journal overlaps the config slot");

static uint8_t key[32];
static psa_key_id_t flash_aes_key;
static bool flash_aes_ready;
static bool active;
static bool holds_data;
static uint8_t erased[(CANOKEY_LFS_BLOCKS + CANOKEY_CONFIG_SECTORS + 7u) / 8u];
static uint8_t sector_buf[CANOKEY_SECTOR_SIZE] __attribute__((aligned(4)));

static uint32_t sector_index(uint32_t offset) { return (offset - CANOKEY_LFS_OFFSET) / CANOKEY_SECTOR_SIZE; }

static bool sector_erased(uint32_t offset) {
  const uint32_t i = sector_index(offset);
  return (erased[i / 8u] >> (i % 8u)) & 1u;
}

static void set_erased(uint32_t offset, bool value) {
  const uint32_t i = sector_index(offset);
  if (value) erased[i / 8u] |= (uint8_t)(1u << (i % 8u));
  else erased[i / 8u] &= (uint8_t)~(1u << (i % 8u));
}

static bool raw_blank(const uint8_t *data, size_t len) {
  for (size_t i = 0; i < len; ++i)
    if (data[i] != 0xFF) return false;
  return true;
}

static int flash_aes_enc(const uint8_t in[AES_BLOCK_SIZE], uint8_t out[AES_BLOCK_SIZE]) {
  if (!flash_aes_ready) {
    if (psa_crypto_init() != PSA_SUCCESS) return -1;
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attr, PSA_KEY_TYPE_AES);
    psa_set_key_bits(&attr, 256);
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_ENCRYPT);
    psa_set_key_algorithm(&attr, PSA_ALG_ECB_NO_PADDING);
    if (psa_import_key(&attr, key, sizeof(key), &flash_aes_key) != PSA_SUCCESS) return -1;
    flash_aes_ready = true;
  }
  size_t out_len = 0;
  return psa_cipher_encrypt(flash_aes_key, PSA_ALG_ECB_NO_PADDING, in, AES_BLOCK_SIZE, out, AES_BLOCK_SIZE, &out_len) ==
                 PSA_SUCCESS
             ? 0
             : -1;
}

static void crypt(uint32_t offset, uint8_t *buf, size_t len) {
  uint8_t counter[AES_BLOCK_SIZE];
  uint8_t stream[AES_BLOCK_SIZE];
  while (len) {
    const uint32_t block = offset / AES_BLOCK_SIZE;
    const uint32_t skip = offset % AES_BLOCK_SIZE;
    memset(counter, 0, sizeof(counter));
    counter[0] = 'C';
    counter[1] = 'K';
    counter[2] = 'F';
    counter[3] = 'S';
    counter[4] = (uint8_t)block;
    counter[5] = (uint8_t)(block >> 8);
    counter[6] = (uint8_t)(block >> 16);
    counter[7] = (uint8_t)(block >> 24);
    if (flash_aes_enc(counter, stream) != 0) {
      memset(buf, 0, len);
      return;
    }
    size_t n = AES_BLOCK_SIZE - skip;
    if (n > len) n = len;
    for (size_t i = 0; i < n; ++i) buf[i] ^= stream[skip + i];
    buf += n;
    offset += (uint32_t)n;
    len -= n;
  }
  memzero(stream, sizeof(stream));
}

static uint32_t slot_crc(const slot_t *slot) { return crc32_update(CRC32_INIT, slot, offsetof(slot_t, crc)); }

static bool slot_plain_valid(const slot_t *slot) { return slot->magic == SLOT_MAGIC && slot->crc == slot_crc(slot); }

static uint32_t journal_crc(const journal_t *journal) {
  return crc32_update(CRC32_INIT, journal, offsetof(journal_t, crc));
}

static bool journal_valid(const journal_t *journal) {
  return (journal->magic == JOURNAL_MIG || journal->magic == JOURNAL_ENC) && journal->crc == journal_crc(journal);
}

static uint32_t config_offset(int slot) { return CANOKEY_CONFIG_OFFSET + (uint32_t)slot * CANOKEY_SECTOR_SIZE; }

static uint32_t lfs_offset(uint32_t block) { return CANOKEY_LFS_OFFSET + block * CANOKEY_SECTOR_SIZE; }

static void scan_erased(void) {
  memset(erased, 0, sizeof(erased));
  holds_data = false;
  for (uint32_t i = 0; i < CANOKEY_LFS_BLOCKS + CANOKEY_CONFIG_SECTORS; ++i) {
    const uint32_t offset = CANOKEY_LFS_OFFSET + i * CANOKEY_SECTOR_SIZE;
    flash_raw_read(offset, sector_buf, sizeof(sector_buf));
    const bool blank = raw_blank(sector_buf, sizeof(sector_buf));
    set_erased(offset, blank);
    if (!blank) holds_data = true;
  }
}

static bool storage_blank(void) {
  for (uint32_t i = 0; i < CANOKEY_LFS_BLOCKS + CANOKEY_CONFIG_SECTORS; ++i) {
    flash_raw_read(CANOKEY_LFS_OFFSET + i * CANOKEY_SECTOR_SIZE, sector_buf, sizeof(sector_buf));
    if (!raw_blank(sector_buf, sizeof(sector_buf))) return false;
  }
  return true;
}

static bool any_plain_slot(void) {
  slot_t slot;
  for (int i = 0; i < (int)CANOKEY_CONFIG_SECTORS; ++i) {
    flash_raw_read(config_offset(i), &slot, sizeof(slot));
    if (slot_plain_valid(&slot)) return true;
  }
  return false;
}

static bool lfs_plain_present(void) {
  static const uint8_t magic[] = {'l', 'i', 't', 't', 'l', 'e', 'f', 's'};
  for (uint32_t block = 0; block < CANOKEY_LFS_BLOCKS; ++block) {
    flash_raw_read(lfs_offset(block), sector_buf, sizeof(sector_buf));
    for (uint32_t i = 0; i + sizeof(magic) <= sizeof(sector_buf); ++i) {
      if (memcmp(sector_buf + i, magic, sizeof(magic)) == 0) return true;
    }
  }
  return false;
}

static bool any_encrypted_slot(void) {
  slot_t slot;
  for (int i = 0; i < (int)CANOKEY_CONFIG_SECTORS; ++i) {
    flash_raw_read(config_offset(i), &slot, sizeof(slot));
    crypt(config_offset(i), (uint8_t *)&slot, sizeof(slot));
    if (slot_plain_valid(&slot)) return true;
  }
  return false;
}

static int read_journal(journal_t *out) {
  journal_t best;
  bool found = false;
  for (int i = 0; i < (int)CANOKEY_CONFIG_SECTORS; ++i) {
    journal_t journal;
    flash_raw_read(config_offset(i) + JOURNAL_OFFSET, &journal, sizeof(journal));
    if (!journal_valid(&journal)) continue;
    if (!found || journal.magic == JOURNAL_ENC ||
        (best.magic != JOURNAL_ENC && (int32_t)(journal.next - best.next) > 0)) {
      best = journal;
      found = true;
    }
  }
  if (!found) return -1;
  *out = best;
  return 0;
}

static bool config_slots_blank(void) {
  for (int i = 0; i < (int)CANOKEY_CONFIG_SECTORS; ++i) {
    flash_raw_read(config_offset(i), sector_buf, SLOT_SIZE);
    if (!raw_blank(sector_buf, SLOT_SIZE)) return false;
  }
  return true;
}

static void write_journal_sector(int slot, const journal_t *journal) {
  const uint32_t offset = config_offset(slot);
  flash_raw_read(offset, sector_buf, SLOT_SIZE);
  // A transient blank read must not erase a config slot that is still present.
  if (raw_blank(sector_buf, SLOT_SIZE)) flash_raw_read(offset, sector_buf, SLOT_SIZE);
  flash_raw_erase(offset);
  if (!raw_blank(sector_buf, SLOT_SIZE)) flash_raw_program(offset, sector_buf, SLOT_SIZE);
  flash_raw_program(offset + JOURNAL_OFFSET, (const uint8_t *)journal, JOURNAL_SIZE);
}

static void write_journal(uint32_t magic, uint32_t next) {
  journal_t journal;
  memset(&journal, 0xFF, sizeof(journal));
  journal.magic = magic;
  journal.next = next;
  journal.crc = journal_crc(&journal);
  for (int i = 0; i < (int)CANOKEY_CONFIG_SECTORS; ++i) write_journal_sector(i, &journal);
}

static void encrypt_lfs_block(uint32_t block) {
  const uint32_t offset = lfs_offset(block);
  flash_raw_read(offset, sector_buf, sizeof(sector_buf));
  if (raw_blank(sector_buf, sizeof(sector_buf))) return;
  crypt(offset, sector_buf, sizeof(sector_buf));
  flash_raw_erase(offset);
  flash_raw_program(offset, sector_buf, sizeof(sector_buf));
}

static void encrypt_config_slot(int slot) {
  slot_t plain;
  const uint32_t offset = config_offset(slot);
  flash_raw_read(offset, &plain, sizeof(plain));
  if (!slot_plain_valid(&plain)) return;
  crypt(offset, (uint8_t *)&plain, sizeof(plain));
  journal_t journal;
  flash_raw_read(offset + JOURNAL_OFFSET, &journal, sizeof(journal));
  flash_raw_erase(offset);
  flash_raw_program(offset, (const uint8_t *)&plain, sizeof(plain));
  if (!raw_blank((const uint8_t *)&journal, sizeof(journal)))
    flash_raw_program(offset + JOURNAL_OFFSET, (const uint8_t *)&journal, sizeof(journal));
}

static int migrate(uint32_t next) {
  if (next > CANOKEY_LFS_BLOCKS) next = 0;
  for (uint32_t block = next; block < CANOKEY_LFS_BLOCKS; ++block) {
    encrypt_lfs_block(block);
    write_journal(JOURNAL_MIG, block + 1u);
  }
  for (int i = 0; i < (int)CANOKEY_CONFIG_SECTORS; ++i) encrypt_config_slot(i);
  if (any_plain_slot() || lfs_plain_present()) return -1;
  write_journal(JOURNAL_ENC, CANOKEY_LFS_BLOCKS);
  return 0;
}

void flash_crypto_read(uint32_t offset, void *buf, size_t len) {
  flash_raw_read(offset, buf, len);
  if (!active || len == 0) return;
  uint8_t *out = buf;
  while (len) {
    const uint32_t sector = offset - (offset % CANOKEY_SECTOR_SIZE);
    size_t n = CANOKEY_SECTOR_SIZE - (offset % CANOKEY_SECTOR_SIZE);
    if (n > len) n = len;
    if (sector_erased(sector)) memset(out, 0xFF, n);
    else crypt(offset, out, n);
    out += n;
    offset += (uint32_t)n;
    len -= n;
  }
}

void flash_crypto_program(uint32_t offset, const uint8_t *data, size_t len) {
  if (!active) {
    flash_raw_program(offset, data, len);
    return;
  }
  uint8_t page[FLASH_PAGE_SIZE];
  while (len) {
    const size_t n = len < sizeof(page) ? len : sizeof(page);
    memcpy(page, data, n);
    crypt(offset, page, n);
    flash_raw_program(offset, page, n);
    set_erased(offset - (offset % CANOKEY_SECTOR_SIZE), false);
    holds_data = true;
    offset += (uint32_t)n;
    data += n;
    len -= n;
  }
  memzero(page, sizeof(page));
}

void flash_crypto_erased(uint32_t offset) {
  if (!active) return;
  set_erased(offset, true);
}

bool flash_crypto_active(void) { return active; }

bool flash_crypto_holds_data(void) { return holds_data; }

bool flash_crypto_lfs_blank(void) {
  for (uint32_t block = 0; block < CANOKEY_LFS_BLOCKS; ++block) {
    flash_raw_read(lfs_offset(block), sector_buf, sizeof(sector_buf));
    if (!raw_blank(sector_buf, sizeof(sector_buf))) return false;
  }
  return true;
}

int flash_crypto_init(void) {
  active = false;
  holds_data = false;
  flash_aes_ready = false;
  memset(key, 0, sizeof(key));

  journal_t journal;
  const bool have_journal = read_journal(&journal) == 0;
  if (flash_otp_storage_key(key) != 0) {
    memzero(key, sizeof(key));
    // Encrypted data without the key must not be treated as a blank device.
    return have_journal && journal.magic == JOURNAL_ENC ? -1 : 0;
  }

  if (have_journal && journal.magic == JOURNAL_ENC) {
    active = true;
    // Config and file data can already be gone while the journal remains.
    // That empty encrypted device is allowed to start again.
    if (!any_encrypted_slot() && !(config_slots_blank() && flash_crypto_lfs_blank())) return -1;
    scan_erased();
    return 0;
  }

  if (have_journal && journal.magic == JOURNAL_MIG) {
    if (migrate(journal.next) != 0) return -1;
  } else if (any_plain_slot() || lfs_plain_present()) {
    write_journal(JOURNAL_MIG, 0);
    if (migrate(0) != 0) return -1;
  } else if (!storage_blank()) {
    return -1;
  } else {
    write_journal(JOURNAL_ENC, CANOKEY_LFS_BLOCKS);
  }

  active = true;
  scan_erased();
  return 0;
}
