/* SPDX-License-Identifier: Apache-2.0 */
/* Host stand-ins for the Pico SDK declarations used by the port. */
#ifndef CANOKEY_RP2350_SIM_H
#define CANOKEY_RP2350_SIM_H

#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define _u(x) x##u
#include <hardware/regs/usb.h> // register bits, from the SDK

typedef volatile uint32_t io_rw_32;

typedef struct {
  io_rw_32 dev_addr_ctrl, main_ctrl, sie_ctrl, sie_status, buf_status, abort, abort_done, ep_stall_arm, muxing, pwr,
      inte, ints;
} usb_hw_t;

typedef struct {
  volatile uint8_t setup_packet[8];
  struct {
    io_rw_32 in, out;
  } ep_ctrl[15];
  struct {
    io_rw_32 in, out;
  } ep_buf_ctrl[16];
  uint8_t ep0_buf_a[0x40];
  uint8_t ep0_buf_b[0x40];
  uint8_t epx_data[4096 - 0x180];
} usb_device_dpram_t;

_Static_assert(offsetof(usb_device_dpram_t, epx_data) == 0x180, "DPRAM layout");

extern usb_device_dpram_t sim_dpram;
usb_hw_t *sim_usb_hw(void);
usb_hw_t *sim_usb_set(void);
usb_hw_t *sim_usb_clear(void);
#define usb_hw (sim_usb_hw())
#define usb_dpram (&sim_dpram)
#define hw_set_alias_untyped(p) ((void)(p), sim_usb_set())
#define hw_clear_alias_untyped(p) ((void)(p), sim_usb_clear())

#define USB_BUF_CTRL_FULL 0x00008000u
#define USB_BUF_CTRL_DATA0_PID 0x00000000u
#define USB_BUF_CTRL_DATA1_PID 0x00002000u
#define USB_BUF_CTRL_STALL 0x00000800u
#define USB_BUF_CTRL_AVAIL 0x00000400u
#define USB_BUF_CTRL_LEN_MASK 0x000003FFu
#define EP_CTRL_ENABLE_BITS (1u << 31u)
#define EP_CTRL_INTERRUPT_PER_BUFFER (1u << 29)
#define EP_CTRL_BUFFER_TYPE_LSB 26u

#define USBCTRL_IRQ 14
typedef void (*irq_handler_t)(void);
void irq_set_exclusive_handler(int num, irq_handler_t handler);
void irq_set_enabled(int num, bool enabled);
void irq_remove_handler(int num, irq_handler_t handler);

#define RESETS_RESET_USBCTRL_BITS 0x10000000u
static inline void reset_block_mask(uint32_t mask) { (void)mask; }
static inline void unreset_block_mask_wait_blocking(uint32_t mask) { (void)mask; }

uint32_t save_and_disable_interrupts(void);
void restore_interrupts(uint32_t state);
static inline void busy_wait_at_least_cycles(uint32_t cycles) { (void)cycles; }
static inline void busy_wait_ms(uint32_t ms) { (void)ms; }
static inline void tight_loop_contents(void) {}

#define FLASH_PAGE_SIZE 256u
#define FLASH_SECTOR_SIZE 4096u
#define PICO_FLASH_SIZE_BYTES (2u * 1024 * 1024)
extern uint8_t sim_flash[PICO_FLASH_SIZE_BYTES];
extern char __flash_binary_end;
#define XIP_BASE ((uintptr_t)&__flash_binary_end)
#define XIP_NOCACHE_NOALLOC_BASE ((uintptr_t)sim_flash)
void flash_range_erase(uint32_t offset, size_t count);
void flash_range_program(uint32_t offset, const uint8_t *data, size_t count);

#define PICO_UNIQUE_BOARD_ID_SIZE_BYTES 8
typedef struct {
  uint8_t id[PICO_UNIQUE_BOARD_ID_SIZE_BYTES];
} pico_unique_board_id_t;
void pico_get_unique_board_id(pico_unique_board_id_t *id);
void pico_get_unique_board_id_string(char *out, unsigned len);

#endif
