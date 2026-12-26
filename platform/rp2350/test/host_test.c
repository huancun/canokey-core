// SPDX-License-Identifier: Apache-2.0
/*
 * Runs the port's USB driver, storage, config page store and first boot
 * provisioning on the host, against a model of the RP2350 USB controller and of
 * a NOR flash, with the unmodified core on top.
 *
 * The model covers buffer ownership, data PID toggling, STALL and abort. It is
 * not a substitute for testing on hardware.
 */
#include <apdu.h>
#include <applets.h>
#include <cbor.h>
#include <ctap.h>
#include <device-config.h>
#include <device.h>
#include <ecc.h>
#include <fs.h>
#include <platform-config.h>
#include <psa/crypto.h>
#include <rand.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <usb_device.h>

#include "ctap-internal.h"
#include "flash_crypto.h"
#include "flash_layout.h"
#include "flash_ops.h"
#include "port.h"
#include "sim.h"

#define CHECK(condition)                                                                                               \
  do {                                                                                                                 \
    if (!(condition)) {                                                                                                \
      fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #condition);                                    \
      exit(1);                                                                                                         \
    }                                                                                                                  \
  } while (0)

/* ------------------------------------------------------------ USB model -- */

enum { NAK = -1, STALLED = -2 };

usb_device_dpram_t sim_dpram;
static usb_hw_t hw, hw_set, hw_clear;
static irq_handler_t irq_handler;
static bool irq_enabled;
static uint32_t irq_masked;
static uint8_t host_pid[4][2]; // [endpoint][0 = OUT, 1 = IN]

static void flush_aliases(void) {
  uint32_t *reg = (uint32_t *)&hw, *set = (uint32_t *)&hw_set, *clear = (uint32_t *)&hw_clear;
  for (size_t i = 0; i < sizeof(hw) / sizeof(uint32_t); ++i) {
    reg[i] |= set[i];
    reg[i] &= ~clear[i];
    set[i] = clear[i] = 0;
  }
  hw.abort_done |= hw.abort; // no transaction is ever in flight
  hw.ints = ((hw.sie_status & USB_SIE_STATUS_BUS_RESET_BITS) ? USB_INTS_BUS_RESET_BITS : 0) |
            ((hw.sie_status & USB_SIE_STATUS_SETUP_REC_BITS) ? USB_INTS_SETUP_REQ_BITS : 0) |
            (hw.buf_status ? USB_INTS_BUFF_STATUS_BITS : 0);
}

usb_hw_t *sim_usb_hw(void) {
  flush_aliases();
  return &hw;
}

usb_hw_t *sim_usb_set(void) {
  flush_aliases();
  return &hw_set;
}

usb_hw_t *sim_usb_clear(void) {
  flush_aliases();
  return &hw_clear;
}

void irq_set_exclusive_handler(int num, irq_handler_t handler) {
  (void)num;
  irq_handler = handler;
}
void irq_set_enabled(int num, bool enabled) {
  (void)num;
  irq_enabled = enabled;
}
void irq_remove_handler(int num, irq_handler_t handler) {
  (void)num;
  (void)handler;
  irq_handler = NULL;
}
uint32_t save_and_disable_interrupts(void) { return irq_masked++; }
void restore_interrupts(uint32_t state) { irq_masked = state; }

static void fire_irq(void) {
  CHECK(irq_masked == 0);
  for (int guard = 0; irq_enabled && (sim_usb_hw()->ints & hw.inte); ++guard) {
    CHECK(guard < 16);
    irq_handler();
    CHECK(irq_masked == 0);
  }
}

static uint8_t *endpoint_buffer(int ep, int in) {
  if (ep == 0) return sim_dpram.ep0_buf_a;
  const uint32_t ctrl = in ? sim_dpram.ep_ctrl[ep - 1].in : sim_dpram.ep_ctrl[ep - 1].out;
  if (!(ctrl & EP_CTRL_ENABLE_BITS)) return NULL;
  const uint32_t offset = ctrl & 0xFFC0u;
  CHECK(offset >= 0x180 && offset + 64 <= sizeof(sim_dpram));
  return (uint8_t *)&sim_dpram + offset;
}

// The host takes one IN packet. Returns its length, NAK or STALLED.
static int host_in(int ep, uint8_t *data) {
  flush_aliases();
  const uint32_t ctrl = sim_dpram.ep_buf_ctrl[ep].in;
  if (ctrl & USB_BUF_CTRL_STALL) {
    if (ep == 0 && !(hw.ep_stall_arm & USB_EP_STALL_ARM_EP0_IN_BITS)) return NAK;
    return STALLED;
  }
  if (!(ctrl & USB_BUF_CTRL_AVAIL)) return NAK;
  const uint8_t *buffer = endpoint_buffer(ep, 1);
  if (!buffer) return NAK;
  CHECK(ctrl & USB_BUF_CTRL_FULL);
  CHECK(!!(ctrl & USB_BUF_CTRL_DATA1_PID) == host_pid[ep][1]);
  const int len = (int)(ctrl & USB_BUF_CTRL_LEN_MASK);
  CHECK(len <= 64);
  memcpy(data, buffer, (size_t)len);
  sim_dpram.ep_buf_ctrl[ep].in = ctrl & ~(USB_BUF_CTRL_AVAIL | USB_BUF_CTRL_FULL);
  host_pid[ep][1] ^= 1;
  hw.buf_status |= 1u << (ep * 2);
  fire_irq();
  return len;
}

// The host sends one OUT packet. Returns its length, NAK or STALLED.
static int host_out(int ep, const uint8_t *data, int len) {
  flush_aliases();
  const uint32_t ctrl = sim_dpram.ep_buf_ctrl[ep].out;
  if (ctrl & USB_BUF_CTRL_STALL) {
    if (ep == 0 && !(hw.ep_stall_arm & USB_EP_STALL_ARM_EP0_OUT_BITS)) return NAK;
    return STALLED;
  }
  if (!(ctrl & USB_BUF_CTRL_AVAIL)) return NAK;
  uint8_t *buffer = endpoint_buffer(ep, 0);
  if (!buffer) return NAK;
  CHECK(!!(ctrl & USB_BUF_CTRL_DATA1_PID) == host_pid[ep][0]);
  CHECK(len <= (int)(ctrl & USB_BUF_CTRL_LEN_MASK));
  if (len) memcpy(buffer, data, (size_t)len);
  sim_dpram.ep_buf_ctrl[ep].out = (ctrl & ~(USB_BUF_CTRL_AVAIL | USB_BUF_CTRL_LEN_MASK)) | USB_BUF_CTRL_FULL |
                                  (uint32_t)len;
  host_pid[ep][0] ^= 1;
  hw.buf_status |= 1u << (ep * 2 + 1);
  fire_irq();
  return len;
}

static void bus_reset(void) {
  memset(host_pid, 0, sizeof(host_pid));
  hw.sie_status |= USB_SIE_STATUS_BUS_RESET_BITS;
  fire_irq();
}

/* -------------------------------------------- packets and the main loop -- */

#define QUEUE_LENGTH 64
static struct {
  uint8_t data[QUEUE_LENGTH][64];
  int len[QUEUE_LENGTH];
  int head, tail;
} queues[4];

// The host polls its IN endpoints continuously.
static void poll_in_endpoints(void) {
  for (int ep = 1; ep < 4; ++ep) {
    uint8_t packet[64];
    int len;
    while ((len = host_in(ep, packet)) >= 0) {
      CHECK(queues[ep].tail - queues[ep].head < QUEUE_LENGTH);
      const int i = queues[ep].tail++ % QUEUE_LENGTH;
      memcpy(queues[ep].data[i], packet, (size_t)len);
      queues[ep].len[i] = len;
    }
  }
}

static int next_packet(int ep, uint8_t *data) {
  if (queues[ep].head == queues[ep].tail) return NAK;
  const int i = queues[ep].head++ % QUEUE_LENGTH;
  memcpy(data, queues[ep].data[i], (size_t)queues[ep].len[i]);
  return queues[ep].len[i];
}

static void run_main_loop(void) {
  for (int i = 0; i < 4; ++i) {
    device_loop();
    poll_in_endpoints();
  }
}

/* --------------------------------------------------------- core hooks ---- */

static uint32_t ticks = 5000;
static bool touch_when_asked;

void device_delay(int ms) {
  ticks += (uint32_t)ms;
  CHECK(irq_masked == 0);
  poll_in_endpoints();
}
uint32_t device_get_tick(void) {
  if (touch_when_asked && device_is_blinking()) set_touch_result(TOUCH_SHORT);
  return ticks++;
}
int device_atomic_compare_and_swap(volatile uint32_t *var, uint32_t expect, uint32_t update) {
  if (*var != expect) return -1;
  *var = update;
  return 0;
}
int device_spinlock_lock(volatile uint32_t *lock, uint32_t blocking) {
  (void)blocking;
  return device_atomic_compare_and_swap(lock, 0, 1);
}
void device_spinlock_unlock(volatile uint32_t *lock) { *lock = 0; }
void led_on(void) {}
void led_off(void) {}
void device_set_timeout(void (*callback)(void), uint16_t timeout) {
  (void)callback;
  (void)timeout;
}

void random_buffer(uint8_t *buf, size_t len) {
  while (len) {
    const ssize_t n = getrandom(buf, len, 0);
    CHECK(n > 0);
    buf += n;
    len -= (size_t)n;
  }
}
uint32_t random32(void) {
  uint32_t value;
  random_buffer((uint8_t *)&value, sizeof(value));
  return value;
}
psa_status_t mbedtls_psa_external_get_random(mbedtls_psa_external_random_context_t *context, uint8_t *output,
                                             size_t output_size, size_t *output_length) {
  (void)context;
  random_buffer(output, output_size);
  *output_length = output_size;
  return PSA_SUCCESS;
}

/* ---------------------------------------------------------- flash model -- */

uint8_t sim_flash[PICO_FLASH_SIZE_BYTES];
char __flash_binary_end;
static int program_bytes_left = -1; // >= 0 simulates a power failure

void flash_range_erase(uint32_t offset, size_t count) {
  CHECK(offset % FLASH_SECTOR_SIZE == 0 && count % FLASH_SECTOR_SIZE == 0);
  CHECK(offset >= CANOKEY_LFS_OFFSET && offset + count <= CANOKEY_CONFIG_OFFSET + 2 * FLASH_SECTOR_SIZE);
  memset(sim_flash + offset, 0xFF, count);
}

void flash_range_program(uint32_t offset, const uint8_t *data, size_t count) {
  CHECK(offset % FLASH_PAGE_SIZE == 0 && count % FLASH_PAGE_SIZE == 0);
  CHECK(offset >= CANOKEY_LFS_OFFSET && offset + count <= CANOKEY_CONFIG_OFFSET + 2 * FLASH_SECTOR_SIZE);
  if (program_bytes_left >= 0) {
    if (count > (size_t)program_bytes_left) count = (size_t)program_bytes_left;
    program_bytes_left -= (int)count;
  }
  for (size_t i = 0; i < count; ++i)
    sim_flash[offset + i] &= data[i];
}

void pico_get_unique_board_id(pico_unique_board_id_t *id) { memcpy(id->id, "\x01\x23\x45\x67\x89\xab\xcd\xef", 8); }
void pico_get_unique_board_id_string(char *out, unsigned len) { snprintf(out, len, "0123456789ABCDEF"); }

/* -------------------------------------------------------- USB requests -- */

static void send_setup(uint8_t type, uint8_t request, uint16_t value, uint16_t index, uint16_t length) {
  const uint8_t setup[8] = {type,           request,     (uint8_t)value,  (uint8_t)(value >> 8),
                            (uint8_t)index, (uint8_t)(index >> 8), (uint8_t)length, (uint8_t)(length >> 8)};
  memcpy((void *)sim_dpram.setup_packet, setup, sizeof(setup));
  host_pid[0][0] = host_pid[0][1] = 1;
  hw.ep_stall_arm = 0; // hardware clears it on SETUP
  hw.sie_status |= USB_SIE_STATUS_SETUP_REC_BITS;
  fire_irq();
}

// A control transfer. Returns the data stage length, or STALLED.
static int control(uint8_t type, uint8_t request, uint16_t value, uint16_t index, uint16_t length, uint8_t *data) {
  uint8_t packet[64];
  send_setup(type, request, value, index, length);
  int total = 0;
  if ((type & 0x80) && length) {
    for (;;) {
      const int len = host_in(0, packet);
      if (len == STALLED) return STALLED;
      CHECK(len >= 0);
      CHECK(total + len <= length);
      memcpy(data + total, packet, (size_t)len);
      total += len;
      if (len < 64 || total == length) break;
    }
    host_pid[0][0] = 1;
    CHECK(host_out(0, NULL, 0) == 0);
  } else {
    while (total < length) {
      const int len = length - total < 64 ? length - total : 64;
      const int sent = host_out(0, data + total, len);
      if (sent == STALLED) return STALLED;
      CHECK(sent == len);
      total += len;
    }
    host_pid[0][1] = 1;
    const int status = host_in(0, packet);
    if (status == STALLED) return STALLED;
    CHECK(status == 0);
  }
  run_main_loop();
  return total;
}

static void enumerate(uint8_t address) {
  uint8_t data[512];
  bus_reset();
  run_main_loop();

  CHECK(control(0x80, 6, 0x0100, 0, 64, data) == 18);
  CHECK(data[7] == 64); // bMaxPacketSize0

  send_setup(0x00, 5, address, 0, 0);
  CHECK(sim_usb_hw()->dev_addr_ctrl == 0); // not before the status stage
  CHECK(host_in(0, data) == 0);
  CHECK(sim_usb_hw()->dev_addr_ctrl == address);

  CHECK(control(0x80, 6, 0x0200, 0, 9, data) == 9);
  const uint16_t total = (uint16_t)(data[2] | data[3] << 8);
  CHECK(total > 64 && total <= sizeof(data));
  CHECK(control(0x80, 6, 0x0200, 0, 255, data) == total);
  CHECK(data[4] == 4); // CTAPHID, WebUSB, CCID, keyboard

  for (uint16_t i = 0; i < 4; ++i)
    CHECK(control(0x80, 6, (uint16_t)(0x0300 | i), i ? 0x409 : 0, 255, data) > 2);
  CHECK(control(0x80, 6, 0x0F00, 0, 255, data) > 5); // BOS

  // A string descriptor requested with wLength equal to the packet size.
  CHECK(control(0x80, 6, 0x0302, 0x409, 64, data) > 2);

  CHECK(control(0x80, 6, 0x0600, 0, 10, data) == STALLED); // no device qualifier
  CHECK(control(0x80, 6, 0x0100, 0, 18, data) == 18);      // EP0 recovers

  CHECK(control(0x00, 9, 1, 0, 0, NULL) == 0);
  CHECK(control(0x81, 6, 0x2200, 0, 255, data) == 34);  // CTAPHID report descriptor
  CHECK(control(0x81, 6, 0x2200, 3, 255, data) > 34);   // keyboard report descriptor
  CHECK(control(0x82, 0, 0, 0x83, 2, data) == 2 && data[0] == 0);
}

/* ------------------------------------------------------------- CTAPHID -- */

static const uint8_t broadcast_cid[4] = {0xFF, 0xFF, 0xFF, 0xFF};

static void ctaphid_send(const uint8_t cid[4], uint8_t command, const uint8_t *data, int len) {
  uint8_t packet[64] = {0};
  memcpy(packet, cid, 4);
  packet[4] = command;
  packet[5] = (uint8_t)(len >> 8);
  packet[6] = (uint8_t)len;
  int sent = len < 57 ? len : 57;
  if (sent) memcpy(packet + 7, data, (size_t)sent);
  CHECK(host_out(2, packet, 64) == 64);
  run_main_loop();
  for (uint8_t seq = 0; sent < len; ++seq) {
    const int n = len - sent < 59 ? len - sent : 59;
    memset(packet + 4, 0, sizeof(packet) - 4);
    packet[4] = seq;
    memcpy(packet + 5, data + sent, (size_t)n);
    CHECK(host_out(2, packet, 64) == 64);
    run_main_loop();
    sent += n;
  }
}

static int ctaphid_receive(const uint8_t cid[4], uint8_t command, uint8_t *data, int size) {
  uint8_t packet[64];
  run_main_loop();
  do {
    CHECK(next_packet(2, packet) == 64);
    CHECK(memcmp(packet, cid, 4) == 0);
  } while (packet[4] == 0xBB); // keepalive
  if (packet[4] != command) fprintf(stderr, "CTAPHID command %02X, data %02X\n", packet[4], packet[7]);
  CHECK(packet[4] == command);
  const int len = packet[5] << 8 | packet[6];
  CHECK(len <= size);
  int received = len < 57 ? len : 57;
  memcpy(data, packet + 7, (size_t)received);
  for (uint8_t seq = 0; received < len; ++seq) {
    CHECK(next_packet(2, packet) == 64);
    CHECK(memcmp(packet, cid, 4) == 0 && packet[4] == seq);
    const int n = len - received < 59 ? len - received : 59;
    memcpy(data + received, packet + 5, (size_t)n);
    received += n;
  }
  CHECK(next_packet(2, packet) == NAK);
  return len;
}

static void test_ctaphid(void) {
  static const uint8_t nonce[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  uint8_t data[1024], cid[4];
  ctaphid_send(broadcast_cid, 0x86, nonce, sizeof(nonce));
  CHECK(ctaphid_receive(broadcast_cid, 0x86, data, sizeof(data)) == 17);
  CHECK(memcmp(data, nonce, sizeof(nonce)) == 0);
  memcpy(cid, data + 8, 4);

  uint8_t ping[300];
  for (size_t i = 0; i < sizeof(ping); ++i)
    ping[i] = (uint8_t)(i * 7);
  ctaphid_send(cid, 0x81, ping, sizeof(ping));
  CHECK(ctaphid_receive(cid, 0x81, data, sizeof(data)) == sizeof(ping));
  CHECK(memcmp(data, ping, sizeof(ping)) == 0);

  static const uint8_t get_info = 0x04;
  ctaphid_send(cid, 0x90, &get_info, 1);
  const int len = ctaphid_receive(cid, 0x90, data, sizeof(data));
  CHECK(len > 57 && data[0] == 0x00);
  printf("CTAPHID: init, ping, getInfo (%d bytes) ok\n", len);
}

/* ---------------------------------------------------------------- CCID -- */

static uint8_t ccid_sequence;

static int ccid_exchange(uint8_t type, const uint8_t *data, int len, uint8_t *response, int size) {
  uint8_t message[512] = {type, (uint8_t)len, (uint8_t)(len >> 8), 0, 0, 0, ++ccid_sequence, 0, 0, 0};
  CHECK(len + 10 <= (int)sizeof(message));
  if (len) memcpy(message + 10, data, (size_t)len);
  for (int sent = 0;;) {
    const int n = len + 10 - sent < 64 ? len + 10 - sent : 64;
    CHECK(host_out(3, message + sent, n) == n);
    run_main_loop();
    sent += n;
    if (sent == len + 10) break;
  }

  // One bulk transfer ends with a short packet, possibly of zero length.
  uint8_t reply[1024];
  int total = 0, packet_len;
  do {
    packet_len = next_packet(3, reply + total);
    CHECK(packet_len >= 0);
    total += packet_len;
    CHECK(total + 64 <= (int)sizeof(reply));
  } while (packet_len == 64);
  CHECK(next_packet(3, reply + total) == NAK);

  CHECK(total >= 10 && reply[0] == 0x80 && reply[6] == ccid_sequence);
  CHECK(reply[7] == 0); // no error
  const int reply_len = reply[1] | reply[2] << 8;
  CHECK(total == reply_len + 10 && reply_len <= size);
  memcpy(response, reply + 10, (size_t)reply_len);
  return reply_len;
}

// Returns the response data length and requires SW 9000.
static int apdu(const void *command, int len, uint8_t *response, int size) {
  const int n = ccid_exchange(0x6F, command, len, response, size);
  CHECK(n >= 2);
  if (response[n - 2] != 0x90 || response[n - 1] != 0x00) {
    for (int i = 0; i < len && i < 16; ++i)
      fprintf(stderr, "%02X ", ((const uint8_t *)command)[i]);
    fprintf(stderr, "... (%d bytes): SW %02X%02X\n", len, response[n - 2], response[n - 1]);
    CHECK(0);
  }
  return n - 2;
}

static void test_ccid(void) {
  uint8_t data[512];
  CHECK(ccid_exchange(0x62, NULL, 0, data, sizeof(data)) > 0); // ATR

  apdu("\x00\xA4\x04\x00\x05\xF0\x00\x00\x00\x00", 10, data, sizeof(data)); // admin
  CHECK(apdu("\x00\x31\x00\x00\x00", 5, data, sizeof(data)) == 14);            // firmware version
  CHECK(memcmp(data, "3.1.0+", 6) == 0);
  CHECK(apdu("\x00\x31\x01\x00\x00", 5, data, sizeof(data)) == 11);
  CHECK(memcmp(data, "CanoKey Dev", 11) == 0);
  CHECK(apdu("\x00\x32\x00\x00\x04", 5, data, sizeof(data)) == 4); // serial
  CHECK(data[0] | data[1] | data[2] | data[3]);
  apdu("\x00\x20\x00\x00\x06" "123456", 11, data, sizeof(data));             // admin PIN
  CHECK(apdu("\x00\x42\x00\x00\x00", 5, data, sizeof(data)) == 6);             // configuration
  apdu("\x00\x44\x01\x00\x05\x02\x02" "hi\x01", 10, data, sizeof(data));       // Pass: static slot
  CHECK(apdu("\x00\x43\x00\x00\x00", 5, data, sizeof(data)) == 3);             // Pass slots
  CHECK(data[0] == 2 && data[1] == 1 && data[2] == 0);
  // The rest of what the web console reads for its settings page.
  CHECK(apdu("\x00\x14\x00\x00\x00", 5, data, sizeof(data)) == 1 && data[0] == 0); // NFC off
  CHECK(ccid_exchange(0x6F, "\x00\x14\x01\x01", 4, data, sizeof(data)) == 2 && data[0] == 0x69);
  CHECK(apdu("\x00\x41\x00\x00\x00", 5, data, sizeof(data)) == 2);                // usage in KiB
  CHECK(data[0] > 0 && data[1] == 255);
  CHECK(apdu("\x00\x41\x01\x00\x00", 5, data, sizeof(data)) == 48);               // per applet
  CHECK(ccid_exchange(0x6F, "\x00\x46\x00\x00\x01", 5, data, sizeof(data)) == 2); // no keymap
  CHECK(data[0] == 0x6A && data[1] == 0x88);

  apdu("\x00\xA4\x04\x00\x06\xD2\x76\x00\x01\x24\x01", 11, data, sizeof(data)); // OpenPGP
  // 10 byte header + 52 + SW is exactly one packet and needs a zero length one.
  CHECK(apdu("\x00\x84\x00\x00\x34", 5, data, sizeof(data)) == 52);

  apdu("\x00\x20\x00\x83\x08" "12345678", 13, data, sizeof(data)); // PW3
  uint8_t put[5 + 200] = {0x00, 0xDA, 0x5F, 0x50, 200}; // URL
  for (int i = 0; i < 200; ++i)
    put[5 + i] = (uint8_t)(200 - i);
  apdu(put, sizeof(put), data, sizeof(data)); // multi packet OUT
  CHECK(apdu("\x00\xCA\x5F\x50\x00", 5, data, sizeof(data)) == 200);
  CHECK(memcmp(data, put + 5, 200) == 0); // multi packet IN
  printf("CCID: admin, serial, Pass, OpenPGP, multi-packet and ZLP ok\n");
}

static void write_file_or_die(const char *dir, const char *name, const uint8_t *data, size_t len) {
  char path[512];
  snprintf(path, sizeof(path), "%s/%s", dir, name);
  FILE *file = fopen(path, "wb");
  CHECK(file && fwrite(data, 1, len, file) == len);
  CHECK(fclose(file) == 0);
}

// makeCredential signs with the attestation key and returns the certificate
// (packed attestation). The signature is checked by run.sh.
static void test_make_credential(const char *dir) {
  static const uint8_t head[] = {0x01, 0xA4, 0x01, 0x58, 0x20};
  static const uint8_t tail[] = {
      0x02, 0xA1, 0x62, 'i', 'd', 0x6B, 'e', 'x', 'a', 'm', 'p', 'l', 'e', '.', 'c', 'o', 'm', // rp
      0x03, 0xA2, 0x62, 'i', 'd', 0x41, 0x01, 0x64, 'n', 'a', 'm', 'e', 0x61, 'a',             // user
      0x04, 0x81, 0xA2, 0x63, 'a', 'l', 'g', 0x26, 0x64, 't', 'y', 'p', 'e',                   // ES256
      0x6A, 'p', 'u', 'b', 'l', 'i', 'c', '-', 'k', 'e', 'y'};
  uint8_t cid[4], data[2048], request[sizeof(head) + 32 + sizeof(tail)];
  static const uint8_t nonce[8] = {0};
  ctaphid_send(broadcast_cid, 0x86, nonce, sizeof(nonce));
  CHECK(ctaphid_receive(broadcast_cid, 0x86, data, sizeof(data)) == 17);
  memcpy(cid, data + 8, 4);

  uint8_t *hash = request + sizeof(head);
  memcpy(request, head, sizeof(head));
  random_buffer(hash, 32);
  memcpy(hash + 32, tail, sizeof(tail));

  touch_when_asked = true;
  ctaphid_send(cid, 0x90, request, sizeof(request));
  const int len = ctaphid_receive(cid, 0x90, data, sizeof(data));
  touch_when_asked = false;
  CHECK(len > 100 && data[0] == 0x00);

  uint8_t auth_data[512], signature[80], cert[MAX_CERT_SIZE];
  size_t auth_len = 0, signature_len = 0, cert_len = 0;
  CborParser parser;
  CborValue root, item, value, certs;
  CHECK(cbor_parser_init(data + 1, (size_t)len - 1, 0, &parser, &root) == CborNoError);
  CHECK(cbor_value_is_map(&root) && cbor_value_enter_container(&root, &item) == CborNoError);
  while (!cbor_value_at_end(&item)) {
    int key;
    CHECK(cbor_value_get_int(&item, &key) == CborNoError && cbor_value_advance(&item) == CborNoError);
    if (key == 2) {
      auth_len = sizeof(auth_data);
      CHECK(cbor_value_copy_byte_string(&item, auth_data, &auth_len, NULL) == CborNoError);
    } else if (key == 3) {
      signature_len = sizeof(signature);
      CHECK(cbor_value_map_find_value(&item, "sig", &value) == CborNoError);
      CHECK(cbor_value_copy_byte_string(&value, signature, &signature_len, NULL) == CborNoError);
      CHECK(cbor_value_map_find_value(&item, "x5c", &value) == CborNoError);
      CHECK(cbor_value_is_array(&value) && cbor_value_enter_container(&value, &certs) == CborNoError);
      cert_len = sizeof(cert);
      CHECK(cbor_value_copy_byte_string(&certs, cert, &cert_len, NULL) == CborNoError);
    }
    CHECK(cbor_value_advance(&item) == CborNoError);
  }
  CHECK(auth_len && signature_len && cert_len);

  uint8_t stored[MAX_CERT_SIZE];
  CHECK(get_file_size(CTAP_CERT_FILE) == (int)cert_len);
  CHECK(read_file(CTAP_CERT_FILE, stored, 0, (lfs_size_t)cert_len) == (int)cert_len);
  CHECK(memcmp(stored, cert, cert_len) == 0);

  memcpy(auth_data + auth_len, hash, 32);
  write_file_or_die(dir, "attested.data", auth_data, auth_len + 32);
  write_file_or_die(dir, "attested.sig", signature, signature_len);
  printf("CTAP2: makeCredential with the provisioned attestation ok\n");
}

static void test_endpoint_halt(void) {
  uint8_t data[64];
  CHECK(control(0x02, 3, 0, 0x83, 0, NULL) == 0); // SET_FEATURE(HALT)
  CHECK(control(0x82, 0, 0, 0x83, 2, data) == 2 && data[0] == 1);
  CHECK(host_in(3, data) == STALLED);
  CHECK(control(0x02, 1, 0, 0x83, 0, NULL) == 0); // CLEAR_FEATURE(HALT)
  host_pid[3][1] = 0;
  CHECK(control(0x02, 1, 0, 0x03, 0, NULL) == 0); // also resets an idle, armed OUT
  host_pid[3][0] = 0;
  test_ccid();
}

/* ---------------------------------------------------------------- boot -- */

static uint8_t sim_otp_key[32];
static bool sim_otp_key_present;

int flash_otp_storage_key(uint8_t key[32]) {
  if (!sim_otp_key_present) return -1;
  memcpy(key, sim_otp_key, sizeof(sim_otp_key));
  return 0;
}

static void boot(void) {
  CHECK(flash_crypto_init() == 0);
  flash_config_load();
  CHECK(storage_mount() == 0);
  init_apdu_buffer();
  device_init();
  CHECK(applets_install() == 0);
  CHECK(provision_device() == 0);
  CHECK(device_config_mark_initialized() == 0);
  usb_device_init();
}

static int read_certificate(uint8_t *cert, int size) {
  const int len = get_file_size(CTAP_CERT_FILE);
  CHECK(len > 0 && len <= size);
  CHECK(read_file(CTAP_CERT_FILE, cert, 0, (lfs_size_t)len) == len);
  return len;
}

static void test_certificate(const char *path) {
  uint8_t cert[MAX_CERT_SIZE];
  const int len = read_certificate(cert, sizeof(cert));

  ecc_key_t key;
  CHECK(read_attr(CTAP_CERT_FILE, KEY_ATTR, key.pri, PRI_KEY_SIZE) == PRI_KEY_SIZE);
  CHECK(ecc_complete_key(SECP256R1, &key) == 0);
  bool found = false;
  for (int i = 0; i + 64 <= len; ++i)
    found |= memcmp(cert + i, key.pub, 64) == 0;
  CHECK(found); // the certificate matches the stored private key

  FILE *file = fopen(path, "wb");
  CHECK(file && fwrite(cert, 1, (size_t)len, file) == (size_t)len);
  CHECK(fclose(file) == 0);
}

static void test_reboot(void) {
  uint8_t before[MAX_CERT_SIZE], after[MAX_CERT_SIZE], kh_before[KH_KEY_SIZE], kh_after[KH_KEY_SIZE];
  const int len = read_certificate(before, sizeof(before));
  CHECK(read_attr(CTAP_CERT_FILE, KH_KEY_ATTR, kh_before, KH_KEY_SIZE) == KH_KEY_SIZE);
  boot();
  CHECK(read_certificate(after, sizeof(after)) == len && memcmp(before, after, (size_t)len) == 0);
  CHECK(read_attr(CTAP_CERT_FILE, KH_KEY_ATTR, kh_after, KH_KEY_SIZE) == KH_KEY_SIZE);
  CHECK(memcmp(kh_before, kh_after, KH_KEY_SIZE) == 0); // credentials were not reset
  printf("reboot: certificate and credential keys kept\n");
}

static void test_config_power_failure(void) {
  uint8_t old_page[PLATFORM_CONFIG_PAGE_SIZE], new_page[PLATFORM_CONFIG_PAGE_SIZE],
      read_back[PLATFORM_CONFIG_PAGE_SIZE];
  CHECK(platform_config_page_read(0, old_page, sizeof(old_page)) == 0);
  for (int cut = 0; cut <= 512; cut += 256) {
    memcpy(new_page, old_page, sizeof(new_page));
    new_page[100] ^= 0x5A;
    program_bytes_left = cut;
    CHECK(platform_config_page_write(new_page, sizeof(new_page)) < 0);
    program_bytes_left = -1;
    flash_config_load();
    CHECK(platform_config_page_read(0, read_back, sizeof(read_back)) == 0);
    CHECK(memcmp(read_back, old_page, sizeof(old_page)) == 0);
  }
  for (int i = 0; i < 5; ++i) { // alternates between the two slots
    new_page[100] = (uint8_t)i;
    CHECK(platform_config_page_write(new_page, sizeof(new_page)) == 0);
    flash_config_load();
    CHECK(platform_config_page_read(0, read_back, sizeof(read_back)) == 0);
    CHECK(memcmp(read_back, new_page, sizeof(new_page)) == 0);
  }
  CHECK(platform_config_page_write(old_page, sizeof(old_page)) == 0);
  printf("config page: survives power failure\n");
}

static int flash_contains(const uint8_t *needle, size_t len) {
  for (size_t i = 0; i + len <= sizeof(sim_flash); ++i)
    if (memcmp(sim_flash + i, needle, len) == 0) return 1;
  return 0;
}

static void test_encryption_migration(void) {
  uint8_t cert[MAX_CERT_SIZE], key_before[PRI_KEY_SIZE], key_after[PRI_KEY_SIZE];
  const int len = read_certificate(cert, sizeof(cert));
  CHECK(read_attr(CTAP_CERT_FILE, KEY_ATTR, key_before, PRI_KEY_SIZE) == PRI_KEY_SIZE);
  CHECK(flash_contains(key_before, PRI_KEY_SIZE)); // still plaintext before the key exists

  for (int i = 0; i < 32; ++i) sim_otp_key[i] = (uint8_t)(0xA0 + i);
  sim_otp_key_present = true;
  boot();
  CHECK(flash_crypto_active());
  CHECK(read_certificate(cert, sizeof(cert)) == len);
  CHECK(read_attr(CTAP_CERT_FILE, KEY_ATTR, key_after, PRI_KEY_SIZE) == PRI_KEY_SIZE);
  CHECK(memcmp(key_before, key_after, PRI_KEY_SIZE) == 0);
  CHECK(!flash_contains(key_before, PRI_KEY_SIZE));
  const uint8_t magic[4] = {'C', 'F', 'G', '2'};
  CHECK(memcmp(sim_flash + CANOKEY_CONFIG_OFFSET + 516, magic, 4) != 0);
  CHECK(memcmp(sim_flash + CANOKEY_CONFIG_OFFSET + CANOKEY_SECTOR_SIZE + 516, magic, 4) != 0);

  boot(); // already encrypted; a second start must keep the data
  CHECK(read_attr(CTAP_CERT_FILE, KEY_ATTR, key_after, PRI_KEY_SIZE) == PRI_KEY_SIZE);
  CHECK(memcmp(key_before, key_after, PRI_KEY_SIZE) == 0);
  printf("flash encryption: migrated and kept the attestation key\n");

  memset(sim_flash + CANOKEY_LFS_OFFSET, 0xFF, CANOKEY_LFS_BLOCKS * CANOKEY_SECTOR_SIZE);
  boot(); // blank file system after a completed migration must start again
  CHECK(flash_crypto_active());
  CHECK(get_file_size(CTAP_CERT_FILE) > 0);
  printf("flash encryption: blank file system rebuilt, config kept\n");

  memset(sim_flash + CANOKEY_LFS_OFFSET, 0xA5, CANOKEY_LFS_BLOCKS * CANOKEY_SECTOR_SIZE);
  CHECK(flash_crypto_init() == 0);
  flash_config_load();
  CHECK(storage_mount() != 0); // leftover data must not be formatted away
  printf("flash encryption: damaged file system was not formatted\n");

  memset(sim_flash + CANOKEY_LFS_OFFSET, 0xFF, CANOKEY_LFS_BLOCKS * CANOKEY_SECTOR_SIZE);
  for (int i = 0; i < (int)CANOKEY_CONFIG_SECTORS; ++i) {
    const uint32_t offset = CANOKEY_CONFIG_OFFSET + (uint32_t)i * CANOKEY_SECTOR_SIZE;
    uint8_t journal[FLASH_PAGE_SIZE];
    memcpy(journal, sim_flash + offset + CANOKEY_SECTOR_SIZE - FLASH_PAGE_SIZE, sizeof(journal));
    memset(sim_flash + offset, 0xFF, CANOKEY_SECTOR_SIZE);
    memcpy(sim_flash + offset + CANOKEY_SECTOR_SIZE - FLASH_PAGE_SIZE, journal, sizeof(journal));
  }
  boot();
  CHECK(flash_crypto_active());
  CHECK(get_file_size(CTAP_CERT_FILE) > 0);
  printf("flash encryption: journal-only storage started again\n");
}

int main(int argc, char **argv) {
  memset(sim_flash, 0xFF, sizeof(sim_flash));
  boot();
  printf("first boot ok\n");
  const char *dir = argc > 1 ? argv[1] : ".";
  char cert_path[512];
  snprintf(cert_path, sizeof(cert_path), "%s/attestation.der", dir);
  test_certificate(cert_path);

  enumerate(7);
  printf("USB enumeration ok\n");
  test_ctaphid();
  test_make_credential(dir);
  test_ccid();
  test_endpoint_halt();
  printf("endpoint halt ok\n");
  enumerate(9);
  test_ctaphid();
  test_ccid();
  printf("bus reset and re-enumeration ok\n");

  test_reboot();
  enumerate(3);
  test_ccid();
  test_config_power_failure();
  test_encryption_migration();
  printf("ALL PASSED\n");
  return 0;
}
