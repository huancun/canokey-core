// SPDX-License-Identifier: Apache-2.0
/*
 * Core device hooks, status LED and touch button.
 *
 * The touch button is BOOTSEL, optionally joined by an external button or
 * touch sensor on CANOKEY_TOUCH_GPIO. A 10 ms timer samples it and refreshes
 * the LED, so touches are seen even while the main loop busy-waits.
 */
#include <device.h>

#include "hardware/gpio.h"
#include "hardware/pio.h"
#include "hardware/structs/io_qspi.h"
#include "hardware/structs/sio.h"
#include "hardware/sync.h"
#include "hardware/timer.h"
#include "pico/time.h"
#include "port.h"
#if defined(PICO_DEFAULT_WS2812_PIN)
#include "ws2812.pio.h"
#endif

#define TICK_MS 10
#define LONG_TOUCH_MS 500u
#define LED_REFRESH_TICKS 50u
#define LED_COLOR 0x00002000u // dim blue in both RGB and GRB order

static volatile bool led_lit;

static struct {
  uint32_t press_start;
  uint32_t result_time;
  uint8_t history;
  bool pressed;
  bool reported;
} touch;

static void (*volatile timeout_callback)(void);
static int timeout_alarm = -1;
static repeating_timer_t tick_timer;

void device_delay(int ms) { busy_wait_ms((uint32_t)ms); }

uint32_t device_get_tick(void) { return to_ms_since_boot(get_absolute_time()); }

int device_atomic_compare_and_swap(volatile uint32_t *var, uint32_t expect, uint32_t update) {
  const uint32_t irq = save_and_disable_interrupts();
  int ret = -1;
  if (*var == expect) {
    *var = update;
    ret = 0;
  }
  restore_interrupts(irq);
  return ret;
}

int device_spinlock_lock(volatile uint32_t *lock, uint32_t blocking) {
  while (device_atomic_compare_and_swap(lock, 0, 1) != 0) {
    if (!blocking) return -1;
  }
  return 0;
}

void device_spinlock_unlock(volatile uint32_t *lock) {
  __dmb();
  *lock = 0;
}

static void timeout_fired(uint alarm) {
  (void)alarm;
  void (*callback)(void) = timeout_callback;
  timeout_callback = NULL;
  if (callback) callback();
}

void device_set_timeout(void (*callback)(void), uint16_t timeout) {
  const uint32_t irq = save_and_disable_interrupts();
  hardware_alarm_cancel((uint)timeout_alarm);
  timeout_callback = timeout ? callback : NULL;
  if (timeout_callback) {
    // Returns true if the target already passed, which leaves no alarm armed.
    while (hardware_alarm_set_target((uint)timeout_alarm, make_timeout_time_ms(timeout)))
      tight_loop_contents();
  }
  restore_interrupts(irq);
}

void led_on(void) { led_lit = true; }

void led_off(void) { led_lit = false; }

#if defined(PICO_DEFAULT_WS2812_PIN)
static PIO led_pio;
static uint led_sm;

static void led_hw_init(void) {
  uint offset;
  hard_assert(pio_claim_free_sm_and_add_program_for_gpio_range(&ws2812_program, &led_pio, &led_sm, &offset,
                                                               PICO_DEFAULT_WS2812_PIN, 1, true));
  ws2812_program_init(led_pio, led_sm, offset, PICO_DEFAULT_WS2812_PIN, 800000);
}

static void led_hw_write(bool lit) {
  if (!pio_sm_is_tx_fifo_full(led_pio, led_sm)) pio_sm_put(led_pio, led_sm, lit ? LED_COLOR : 0);
}
#elif defined(PICO_DEFAULT_LED_PIN)
static void led_hw_init(void) {
  gpio_init(PICO_DEFAULT_LED_PIN);
  gpio_set_dir(PICO_DEFAULT_LED_PIN, GPIO_OUT);
}

static void led_hw_write(bool lit) { gpio_put(PICO_DEFAULT_LED_PIN, lit); }
#else
static void led_hw_init(void) {}

static void led_hw_write(bool lit) { (void)lit; }
#endif

// BOOTSEL pulls the flash chip select low. Reading it means briefly releasing
// that pin, so this must run from RAM with interrupts disabled.
static bool __no_inline_not_in_flash_func(bootsel_pressed)(void) {
  const uint cs_index = 1;
  const uint32_t irq = save_and_disable_interrupts();

  hw_write_masked(&io_qspi_hw->io[cs_index].ctrl, GPIO_OVERRIDE_LOW << IO_QSPI_GPIO_QSPI_SS_CTRL_OEOVER_LSB,
                  IO_QSPI_GPIO_QSPI_SS_CTRL_OEOVER_BITS);
  for (volatile int i = 0; i < 1000; ++i) {
  }
  const bool pressed = !(sio_hw->gpio_hi_in & SIO_GPIO_HI_IN_QSPI_CSN_BITS);
  hw_write_masked(&io_qspi_hw->io[cs_index].ctrl, GPIO_OVERRIDE_NORMAL << IO_QSPI_GPIO_QSPI_SS_CTRL_OEOVER_LSB,
                  IO_QSPI_GPIO_QSPI_SS_CTRL_OEOVER_BITS);

  restore_interrupts(irq);
  return pressed;
}

static bool button_pressed(void) {
#ifdef CANOKEY_TOUCH_GPIO
  if (gpio_get(CANOKEY_TOUCH_GPIO) == CANOKEY_TOUCH_ACTIVE_HIGH) return true;
#endif
  return bootsel_pressed();
}

static void report_touch(uint8_t result, uint32_t now) {
  touch.reported = true;
  touch.result_time = now;
  set_touch_result(result);
}

static void sample_touch(void) {
  const uint32_t now = device_get_tick();
  touch.history = (uint8_t)((touch.history << 1) | button_pressed()) & 3u;

  if (!touch.pressed && touch.history == 3u) {
    touch.pressed = true;
    touch.reported = false;
    touch.press_start = now;
    // A request is waiting: confirm it without waiting for the release.
    if (device_is_blinking()) report_touch(TOUCH_SHORT, now);
  } else if (touch.pressed && touch.history == 0u) {
    touch.pressed = false;
    if (!touch.reported) report_touch(TOUCH_SHORT, now);
  } else if (touch.pressed && !touch.reported && now - touch.press_start >= LONG_TOUCH_MS) {
    report_touch(TOUCH_LONG, now);
  }

  // An unused touch must not authorize a later request.
  if (get_touch_result() != TOUCH_NO && now - touch.result_time >= TOUCH_EXPIRE_TIME) set_touch_result(TOUCH_NO);
}

static bool tick(repeating_timer_t *timer) {
  (void)timer;
  static bool shown;
  static uint32_t ticks;

  sample_touch();
  device_update_led();
  // The periodic rewrite recovers a WS2812 that missed an update.
  const bool lit = led_lit;
  if (lit != shown || ++ticks >= LED_REFRESH_TICKS) {
    ticks = 0;
    shown = lit;
    led_hw_write(lit);
  }
  return true;
}

static bool led_ready;
static bool timer_ready;

void board_led_init(void) {
  if (led_ready) return;
  led_hw_init();
  led_ready = true;
}

void board_init(void) {
  board_led_init();
#ifdef CANOKEY_TOUCH_GPIO
  gpio_init(CANOKEY_TOUCH_GPIO);
  gpio_set_dir(CANOKEY_TOUCH_GPIO, GPIO_IN);
  // No internal pull-down for active-high sensors (RP2350-E9): they must
  // drive the pin, or have an external pull-down.
  if (CANOKEY_TOUCH_ACTIVE_HIGH)
    gpio_disable_pulls(CANOKEY_TOUCH_GPIO);
  else
    gpio_pull_up(CANOKEY_TOUCH_GPIO);
#endif
  timeout_alarm = hardware_alarm_claim_unused(true);
  hardware_alarm_set_callback((uint)timeout_alarm, timeout_fired);
  hard_assert(add_repeating_timer_ms(-TICK_MS, tick, NULL, &tick_timer));
  timer_ready = true;
}

_Noreturn void board_fail_code(unsigned code) {
  board_led_init();
  if (timer_ready) cancel_repeating_timer(&tick_timer);
  if (code == 0) code = 1;
  for (;;) {
    for (unsigned i = 0; i < code; ++i) {
      led_hw_write(true);
      busy_wait_ms(200);
      led_hw_write(false);
      busy_wait_ms(200);
    }
    busy_wait_ms(1500);
  }
}

_Noreturn void board_fail(void) { board_fail_code(1); }
