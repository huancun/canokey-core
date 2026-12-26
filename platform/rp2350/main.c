// SPDX-License-Identifier: Apache-2.0
#include <apdu.h>
#include <applets.h>
#include <device-config.h>
#include <device.h>
#include <usb_device.h>

#include "flash_crypto.h"
#include "flash_ops.h"
#include "pico/stdlib.h"
#include "port.h"

// The SDK's main stack is limited to one 4 KiB scratch bank, too small for the
// core's call paths plus interrupts.
#define STACK_SIZE (48 * 1024)

static uint8_t stack[STACK_SIZE] __aligned(8);

static _Noreturn __attribute__((used)) void canokey_main(void) {
  stdio_init_all();
  board_led_init();
  rng_init();
  // Keep the touch timer off until flash migration has finished. The timer
  // reads BOOTSEL by releasing the flash chip select.
  if (flash_crypto_init() != 0) board_fail_code(2);
  flash_config_load();
  board_init();

  if (storage_mount() != 0) board_fail_code(3);
  init_apdu_buffer();
  device_init();
  if (applets_install() < 0) board_fail_code(4);
  if (provision_device() != 0) board_fail_code(5);
  if (device_config_mark_initialized() < 0) board_fail_code(6);

  usb_device_init();
  for (;;)
    device_loop();
}

int main(void) {
  // Run everything, including interrupt handlers, on the larger stack.
  __asm volatile("msr msplim, %2\n"
                 "msr msp, %0\n"
                 "msr msplim, %1\n"
                 "b canokey_main\n"
                 :
                 : "r"(stack + STACK_SIZE), "r"(stack), "r"(0)
                 : "memory");
  __builtin_unreachable();
}
