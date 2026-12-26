// SPDX-License-Identifier: Apache-2.0
/* On-board QSPI flash: LittleFS block device and config page primitives. */
#include <common.h>
#include <device-config.h>
#include <fs.h>
#include <stdbool.h>

#include "flash_crypto.h"
#include "flash_layout.h"
#include "flash_ops.h"
#include "hardware/flash.h"
#include "hardware/regs/addressmap.h"
#include "hardware/sync.h"
#include "pico/platform.h"
#include "port.h"

extern char __flash_binary_end;

_Static_assert(LFS_CACHE_SIZE == 512, "fs.c file buffers must match the LittleFS cache size");

// Read through the uncached window so that verification sees the flash itself.
void flash_raw_read(uint32_t offset, void *buf, size_t len) {
  const uint32_t irq = save_and_disable_interrupts();
  memcpy(buf, (const void *)(XIP_NOCACHE_NOALLOC_BASE + offset), len);
  restore_interrupts(irq);
}

// XIP is unavailable while flash is erased or programmed, so no interrupt
// handler may run meanwhile.
void flash_raw_erase(uint32_t offset) {
  const uint32_t irq = save_and_disable_interrupts();
  flash_range_erase(offset, FLASH_SECTOR_SIZE);
  restore_interrupts(irq);
}

void flash_raw_program(uint32_t offset, const uint8_t *data, size_t len) {
  const uint32_t irq = save_and_disable_interrupts();
  flash_range_program(offset, data, len);
  restore_interrupts(irq);
}

void flash_ops_read(uint32_t offset, void *buf, size_t len) { flash_crypto_read(offset, buf, len); }

static void flash_erase(uint32_t offset) {
  flash_raw_erase(offset);
  flash_crypto_erased(offset);
}

static void flash_program(uint32_t offset, const uint8_t *data, size_t len) { flash_crypto_program(offset, data, len); }

void flash_ops_rewrite_sector(uint32_t offset, const uint8_t *data, size_t len) {
  uint8_t tail[FLASH_PAGE_SIZE];
  // The last page of a config sector holds the encryption journal, which stays
  // in plaintext and must survive a config write.
  flash_raw_read(offset + FLASH_SECTOR_SIZE - FLASH_PAGE_SIZE, tail, sizeof(tail));
  flash_erase(offset);
  flash_program(offset, data, len);
  bool keep_tail = false;
  for (size_t i = 0; i < sizeof(tail); ++i) keep_tail |= tail[i] != 0xFF;
  if (keep_tail) flash_raw_program(offset + FLASH_SECTOR_SIZE - FLASH_PAGE_SIZE, tail, sizeof(tail));
}

uint32_t flash_ops_lock(void) { return save_and_disable_interrupts(); }

void flash_ops_unlock(uint32_t state) { restore_interrupts(state); }

static uint32_t block_offset(lfs_block_t block, lfs_off_t off) {
  return CANOKEY_LFS_OFFSET + block * FLASH_SECTOR_SIZE + off;
}

static int block_read(const struct lfs_config *c, lfs_block_t block, lfs_off_t off, void *buffer, lfs_size_t size) {
  UNUSED(c);
  flash_ops_read(block_offset(block, off), buffer, size);
  return 0;
}

static int block_prog(const struct lfs_config *c, lfs_block_t block, lfs_off_t off, const void *buffer,
                      lfs_size_t size) {
  UNUSED(c);
  flash_program(block_offset(block, off), buffer, size);
  return 0;
}

static int block_erase(const struct lfs_config *c, lfs_block_t block) {
  UNUSED(c);
  flash_erase(block_offset(block, 0));
  return 0;
}

static int block_sync(const struct lfs_config *c) {
  UNUSED(c);
  return 0;
}

static uint8_t read_buffer[LFS_CACHE_SIZE] __attribute__((aligned(4)));
static uint8_t prog_buffer[LFS_CACHE_SIZE] __attribute__((aligned(4)));
static uint8_t lookahead_buffer[32] __attribute__((aligned(8)));

static const struct lfs_config lfs_cfg = {
    .read = block_read,
    .prog = block_prog,
    .erase = block_erase,
    .sync = block_sync,
    .read_size = 1,
    .prog_size = FLASH_PAGE_SIZE,
    .block_size = FLASH_SECTOR_SIZE,
    .block_count = CANOKEY_LFS_BLOCKS,
    .block_cycles = 500,
    .cache_size = LFS_CACHE_SIZE,
    .lookahead_size = sizeof(lookahead_buffer),
    .read_buffer = read_buffer,
    .prog_buffer = prog_buffer,
    .lookahead_buffer = lookahead_buffer,
};

int storage_mount(void) {
  // The linker region already excludes the storage area; check anyway before
  // erasing anything.
  if ((uintptr_t)&__flash_binary_end > XIP_BASE + CANOKEY_LFS_OFFSET) return -1;
  if (fs_mount(&lfs_cfg) == 0) return 0;
  // The file system is already gone. Rebuild an empty one and keep the config.
  if (flash_crypto_lfs_blank()) {
    if (fs_format(&lfs_cfg) != 0) return -1;
    return fs_mount(&lfs_cfg);
  }
  // Never erase credentials that are still present.
  if (device_config_is_initialized() || flash_crypto_holds_data()) return -1;
  if (fs_format(&lfs_cfg) != 0) return -1;
  return fs_mount(&lfs_cfg);
}
