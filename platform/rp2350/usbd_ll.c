// SPDX-License-Identifier: Apache-2.0
/*
 * RP2350 USB device controller driver for the USB device stack bundled with
 * canokey-core. The stack expects the transfer semantics of the STM32 HAL:
 *
 *  - EP0 moves one packet per transfer, and the data stage callbacks receive
 *    the buffer pointer advanced past that packet.
 *  - IN transfers on other endpoints are split into packets here and complete
 *    with a single DataInStage call. OUT transfers are one packet long.
 *
 * Every endpoint uses one 64-byte buffer in DPRAM. The stack calls into this
 * driver from both the USB IRQ and the main loop, so shared state is updated
 * with interrupts disabled.
 */
#include <common.h>
#include <usbd_core.h>

#include "hardware/irq.h"
#include "hardware/resets.h"
#include "hardware/structs/usb.h"
#include "hardware/structs/usb_dpram.h"
#include "hardware/sync.h"
#include "pico/time.h"

#define EP_COUNT 4u
#define PACKET_SIZE 64u
#define DIR_OUT 0u
#define DIR_IN 1u

// Atomic set/clear aliases of the USB registers.
#define usb_hw_set ((usb_hw_t *)hw_set_alias_untyped(usb_hw))
#define usb_hw_clear ((usb_hw_t *)hw_clear_alias_untyped(usb_hw))

typedef struct {
  uint8_t *dpram;
  uint16_t mps;
  uint8_t next_pid;
  bool armed;  // the controller owns the buffer
  bool resume; // a packet is waiting for the halt to be cleared
  bool stalled;
  uint16_t armed_len;
  // IN: data still to be sent.
  const uint8_t *tx;
  uint16_t tx_remaining;
  // OUT: destination of the pending packet.
  uint8_t *rx;
  uint16_t rx_size;
  uint16_t rx_len;
} endpoint_t;

static endpoint_t endpoints[EP_COUNT][2];
static USBD_HandleTypeDef *usbd;
static uint8_t pending_address;

static uint32_t ep_bit(uint8_t num, uint8_t dir) { return 1u << (num * 2u + (dir == DIR_IN ? 0u : 1u)); }

static io_rw_32 *buf_ctrl_reg(uint8_t num, uint8_t dir) {
  return dir == DIR_IN ? &usb_dpram->ep_buf_ctrl[num].in : &usb_dpram->ep_buf_ctrl[num].out;
}

// DPRAM is device memory: copy bytes so that no access is ever unaligned.
static void dpram_write(uint8_t *dst, const uint8_t *src, size_t len) {
  volatile uint8_t *d = dst;
  while (len--)
    *d++ = *src++;
}

static void dpram_read(uint8_t *dst, const uint8_t *src, size_t len) {
  const volatile uint8_t *s = src;
  while (len--)
    *dst++ = *s++;
}

// AVAILABLE must be set after the other bits have crossed into the USB clock
// domain (RP2350 datasheet, "concurrent access").
static void buf_ctrl_arm(io_rw_32 *reg, uint32_t value) {
  *reg = value;
  busy_wait_at_least_cycles(12);
  *reg = value | USB_BUF_CTRL_AVAIL;
}

// Take the buffer back from the controller.
static void ep_abort(uint8_t num, uint8_t dir) {
  const uint32_t mask = ep_bit(num, dir);
  if (endpoints[num][dir].armed) {
    usb_hw_set->abort = mask;
    while ((usb_hw->abort_done & mask) != mask)
      tight_loop_contents();
  }
  *buf_ctrl_reg(num, dir) = 0;
  usb_hw_clear->abort_done = mask;
  usb_hw_clear->abort = mask;
  usb_hw_clear->buf_status = mask;
  endpoints[num][dir].armed = false;
}

static void arm_in_packet(uint8_t num) {
  endpoint_t *ep = &endpoints[num][DIR_IN];
  const uint16_t len = MIN(ep->tx_remaining, ep->mps);
  if (len) {
    dpram_write(ep->dpram, ep->tx, len);
    ep->tx += len;
    ep->tx_remaining -= len;
  }
  ep->armed = true;
  ep->armed_len = len;
  buf_ctrl_arm(buf_ctrl_reg(num, DIR_IN),
               len | USB_BUF_CTRL_FULL | (ep->next_pid ? USB_BUF_CTRL_DATA1_PID : USB_BUF_CTRL_DATA0_PID));
}

static void arm_out_packet(uint8_t num) {
  endpoint_t *ep = &endpoints[num][DIR_OUT];
  ep->armed = true;
  buf_ctrl_arm(buf_ctrl_reg(num, DIR_OUT),
               ep->mps | (ep->next_pid ? USB_BUF_CTRL_DATA1_PID : USB_BUF_CTRL_DATA0_PID));
}

static void handle_in_complete(uint8_t num) {
  endpoint_t *ep = &endpoints[num][DIR_IN];
  ep->armed = false;
  ep->next_pid ^= 1u;
  if (num == 0) {
    // SET_ADDRESS takes effect after its status stage.
    if (pending_address) {
      usb_hw->dev_addr_ctrl = pending_address;
      pending_address = 0;
    }
  } else if (ep->tx_remaining) {
    arm_in_packet(num);
    return;
  }
  USBD_LL_DataInStage(usbd, num, (uint8_t *)ep->tx);
}

static void handle_out_complete(uint8_t num) {
  endpoint_t *ep = &endpoints[num][DIR_OUT];
  const uint16_t received = *buf_ctrl_reg(num, DIR_OUT) & USB_BUF_CTRL_LEN_MASK;
  ep->armed = false;
  ep->next_pid ^= 1u;
  ep->rx_len = MIN(received, ep->rx_size);
  if (ep->rx_len) dpram_read(ep->rx, ep->dpram, ep->rx_len);
  USBD_LL_DataOutStage(usbd, num, ep->rx ? ep->rx + ep->rx_len : NULL);
}

static void handle_buffers(void) {
  uint32_t status;
  while ((status = usb_hw->buf_status) != 0) {
    for (uint8_t i = 0; i < EP_COUNT * 2u; ++i) {
      const uint32_t mask = 1u << i;
      if (!(status & mask)) continue;
      usb_hw_clear->buf_status = mask;
      if (i & 1u)
        handle_out_complete(i / 2u);
      else
        handle_in_complete(i / 2u);
    }
    // Ignore endpoints this driver never arms.
    usb_hw_clear->buf_status = status & ~((1u << (EP_COUNT * 2u)) - 1u);
  }
}

static void handle_setup(void) {
  uint8_t setup[8];
  dpram_read(setup, (const uint8_t *)usb_dpram->setup_packet, sizeof(setup));
  // A new SETUP cancels whatever is left of the previous control transfer.
  ep_abort(0, DIR_IN);
  ep_abort(0, DIR_OUT);
  for (uint8_t dir = 0; dir < 2; ++dir) {
    endpoints[0][dir].next_pid = 1;
    endpoints[0][dir].resume = false;
    endpoints[0][dir].stalled = false;
  }
  endpoints[0][DIR_IN].tx_remaining = 0;
  pending_address = 0;
  USBD_LL_SetupStage(usbd, setup);
}

static void reset_endpoint(uint8_t num, uint8_t dir) {
  endpoint_t *ep = &endpoints[num][dir];
  ep_abort(num, dir);
  ep->next_pid = 0;
  ep->resume = false;
  ep->stalled = false;
  ep->tx_remaining = 0;
  ep->rx = NULL;
  ep->rx_size = 0;
  ep->rx_len = 0;
}

static void handle_bus_reset(void) {
  usb_hw->dev_addr_ctrl = 0;
  pending_address = 0;
  for (uint8_t num = 0; num < EP_COUNT; ++num) {
    reset_endpoint(num, DIR_IN);
    reset_endpoint(num, DIR_OUT);
    if (num) {
      usb_dpram->ep_ctrl[num - 1].in = 0;
      usb_dpram->ep_ctrl[num - 1].out = 0;
    }
  }
  usb_hw_clear->buf_status = 0xffffffffu;
  USBD_LL_SetSpeed(usbd, USBD_SPEED_FULL);
  USBD_LL_Reset(usbd);
}

static void usb_irq(void) {
  const uint32_t ints = usb_hw->ints;
  if (ints & USB_INTS_BUS_RESET_BITS) {
    usb_hw_clear->sie_status = USB_SIE_STATUS_BUS_RESET_BITS;
    handle_bus_reset();
  }
  // Completions of the previous transfer come before the next SETUP.
  if (ints & USB_INTS_BUFF_STATUS_BITS) handle_buffers();
  if (ints & USB_INTS_SETUP_REQ_BITS) {
    usb_hw_clear->sie_status = USB_SIE_STATUS_SETUP_REC_BITS;
    handle_setup();
  }
}

USBD_StatusTypeDef USBD_LL_Init(USBD_HandleTypeDef *pdev) {
  usbd = pdev;
  reset_block_mask(RESETS_RESET_USBCTRL_BITS);
  unreset_block_mask_wait_blocking(RESETS_RESET_USBCTRL_BITS);
  volatile uint32_t *dpram = (volatile uint32_t *)usb_dpram;
  for (size_t i = 0; i < sizeof(*usb_dpram) / sizeof(*dpram); ++i)
    dpram[i] = 0;

  memset(endpoints, 0, sizeof(endpoints));
  endpoints[0][DIR_IN].dpram = usb_dpram->ep0_buf_a;
  endpoints[0][DIR_OUT].dpram = usb_dpram->ep0_buf_a;
  endpoints[0][DIR_IN].mps = PACKET_SIZE;
  endpoints[0][DIR_OUT].mps = PACKET_SIZE;
  for (uint8_t num = 1; num < EP_COUNT; ++num) {
    for (uint8_t dir = 0; dir < 2; ++dir) {
      endpoints[num][dir].dpram = usb_dpram->epx_data + ((num - 1u) * 2u + dir) * PACKET_SIZE;
      endpoints[num][dir].mps = PACKET_SIZE;
    }
  }

  usb_hw->muxing = USB_USB_MUXING_TO_PHY_BITS | USB_USB_MUXING_SOFTCON_BITS;
  usb_hw->pwr = USB_USB_PWR_VBUS_DETECT_BITS | USB_USB_PWR_VBUS_DETECT_OVERRIDE_EN_BITS;
  // Writing main_ctrl without PHY_ISO also removes the RP2350 PHY isolation.
  usb_hw->main_ctrl = USB_MAIN_CTRL_CONTROLLER_EN_BITS;
  usb_hw->sie_ctrl = USB_SIE_CTRL_EP0_INT_1BUF_BITS;
  usb_hw->inte = USB_INTS_BUFF_STATUS_BITS | USB_INTS_BUS_RESET_BITS | USB_INTS_SETUP_REQ_BITS;
  irq_set_exclusive_handler(USBCTRL_IRQ, usb_irq);
  return USBD_OK;
}

USBD_StatusTypeDef USBD_LL_DeInit(USBD_HandleTypeDef *pdev) {
  UNUSED(pdev);
  irq_set_enabled(USBCTRL_IRQ, false);
  irq_remove_handler(USBCTRL_IRQ, usb_irq);
  reset_block_mask(RESETS_RESET_USBCTRL_BITS);
  return USBD_OK;
}

USBD_StatusTypeDef USBD_LL_Start(USBD_HandleTypeDef *pdev) {
  UNUSED(pdev);
  irq_set_enabled(USBCTRL_IRQ, true);
  usb_hw_set->sie_ctrl = USB_SIE_CTRL_PULLUP_EN_BITS;
  return USBD_OK;
}

USBD_StatusTypeDef USBD_LL_Stop(USBD_HandleTypeDef *pdev) {
  UNUSED(pdev);
  usb_hw_clear->sie_ctrl = USB_SIE_CTRL_PULLUP_EN_BITS;
  irq_set_enabled(USBCTRL_IRQ, false);
  return USBD_OK;
}

USBD_StatusTypeDef USBD_LL_OpenEP(USBD_HandleTypeDef *pdev, uint8_t ep_addr, uint8_t ep_type, uint16_t ep_mps) {
  UNUSED(pdev);
  const uint8_t num = ep_addr & 0x7F;
  const uint8_t dir = (ep_addr & 0x80) ? DIR_IN : DIR_OUT;
  if (num >= EP_COUNT || ep_mps > PACKET_SIZE) return USBD_FAIL;

  const uint32_t irq = save_and_disable_interrupts();
  reset_endpoint(num, dir);
  endpoints[num][dir].mps = ep_mps;
  if (num) {
    // EP0 has no endpoint control register.
    const uint32_t offset = (uint32_t)(endpoints[num][dir].dpram - (uint8_t *)usb_dpram);
    const uint32_t ctrl = EP_CTRL_ENABLE_BITS | EP_CTRL_INTERRUPT_PER_BUFFER |
                          ((uint32_t)ep_type << EP_CTRL_BUFFER_TYPE_LSB) | offset;
    if (dir == DIR_IN)
      usb_dpram->ep_ctrl[num - 1].in = ctrl;
    else
      usb_dpram->ep_ctrl[num - 1].out = ctrl;
  }
  restore_interrupts(irq);
  return USBD_OK;
}

USBD_StatusTypeDef USBD_LL_CloseEP(USBD_HandleTypeDef *pdev, uint8_t ep_addr) {
  UNUSED(pdev);
  const uint8_t num = ep_addr & 0x7F;
  const uint8_t dir = (ep_addr & 0x80) ? DIR_IN : DIR_OUT;
  if (num >= EP_COUNT) return USBD_FAIL;

  const uint32_t irq = save_and_disable_interrupts();
  reset_endpoint(num, dir);
  if (num) {
    if (dir == DIR_IN)
      usb_dpram->ep_ctrl[num - 1].in = 0;
    else
      usb_dpram->ep_ctrl[num - 1].out = 0;
  }
  restore_interrupts(irq);
  return USBD_OK;
}

USBD_StatusTypeDef USBD_LL_FlushEP(USBD_HandleTypeDef *pdev, uint8_t ep_addr) {
  UNUSED(pdev);
  const uint8_t num = ep_addr & 0x7F;
  const uint8_t dir = (ep_addr & 0x80) ? DIR_IN : DIR_OUT;
  if (num >= EP_COUNT) return USBD_FAIL;

  const uint32_t irq = save_and_disable_interrupts();
  ep_abort(num, dir);
  endpoints[num][dir].tx_remaining = 0;
  restore_interrupts(irq);
  return USBD_OK;
}

USBD_StatusTypeDef USBD_LL_StallEP(USBD_HandleTypeDef *pdev, uint8_t ep_addr) {
  UNUSED(pdev);
  const uint8_t num = ep_addr & 0x7F;
  const uint8_t dir = (ep_addr & 0x80) ? DIR_IN : DIR_OUT;
  if (num >= EP_COUNT) return USBD_FAIL;

  const uint32_t irq = save_and_disable_interrupts();
  endpoint_t *ep = &endpoints[num][dir];
  if (ep->armed) {
    ep_abort(num, dir);
    ep->resume = true;
  }
  ep->stalled = true;
  if (num == 0) usb_hw_set->ep_stall_arm = dir == DIR_IN ? USB_EP_STALL_ARM_EP0_IN_BITS : USB_EP_STALL_ARM_EP0_OUT_BITS;
  *buf_ctrl_reg(num, dir) = USB_BUF_CTRL_STALL;
  restore_interrupts(irq);
  return USBD_OK;
}

USBD_StatusTypeDef USBD_LL_ClearStallEP(USBD_HandleTypeDef *pdev, uint8_t ep_addr) {
  UNUSED(pdev);
  const uint8_t num = ep_addr & 0x7F;
  const uint8_t dir = (ep_addr & 0x80) ? DIR_IN : DIR_OUT;
  if (num >= EP_COUNT) return USBD_FAIL;

  const uint32_t irq = save_and_disable_interrupts();
  endpoint_t *ep = &endpoints[num][dir];
  const bool pending = ep->armed || ep->resume;
  ep_abort(num, dir); // also clears the STALL bit
  ep->resume = false;
  ep->stalled = false;
  ep->next_pid = 0;
  if (pending) {
    // Resume the pending packet with DATA0. The IN data is still in DPRAM.
    if (dir == DIR_IN) {
      ep->armed = true;
      buf_ctrl_arm(buf_ctrl_reg(num, dir), ep->armed_len | USB_BUF_CTRL_FULL | USB_BUF_CTRL_DATA0_PID);
    } else {
      arm_out_packet(num);
    }
  }
  restore_interrupts(irq);
  return USBD_OK;
}

uint8_t USBD_LL_IsStallEP(USBD_HandleTypeDef *pdev, uint8_t ep_addr) {
  UNUSED(pdev);
  const uint8_t num = ep_addr & 0x7F;
  if (num >= EP_COUNT) return 0;
  return endpoints[num][(ep_addr & 0x80) ? DIR_IN : DIR_OUT].stalled;
}

USBD_StatusTypeDef USBD_LL_SetUSBAddress(USBD_HandleTypeDef *pdev, uint8_t dev_addr) {
  UNUSED(pdev);
  pending_address = dev_addr;
  return USBD_OK;
}

USBD_StatusTypeDef USBD_LL_Transmit(USBD_HandleTypeDef *pdev, uint8_t ep_num, const uint8_t *pbuf, uint16_t size) {
  UNUSED(pdev);
  const uint8_t num = ep_num & 0x7F;
  if (num >= EP_COUNT) return USBD_FAIL;

  const uint32_t irq = save_and_disable_interrupts();
  endpoint_t *ep = &endpoints[num][DIR_IN];
  if (num && (ep->armed || ep->stalled)) {
    restore_interrupts(irq);
    return USBD_BUSY;
  }
  if (num == 0 && ep->armed) ep_abort(0, DIR_IN);
  ep->tx = pbuf;
  // EP0 sends one packet; the stack continues the transfer from DataInStage.
  ep->tx_remaining = num == 0 ? MIN(size, ep->mps) : size;
  arm_in_packet(num);
  restore_interrupts(irq);
  return USBD_OK;
}

USBD_StatusTypeDef USBD_LL_PrepareReceive(USBD_HandleTypeDef *pdev, uint8_t ep_addr, uint8_t *pbuf, uint16_t size) {
  UNUSED(pdev);
  const uint8_t num = ep_addr & 0x7F;
  if (num >= EP_COUNT) return USBD_FAIL;

  const uint32_t irq = save_and_disable_interrupts();
  endpoint_t *ep = &endpoints[num][DIR_OUT];
  ep->rx = pbuf;
  ep->rx_size = size;
  ep->rx_len = 0;
  // An armed buffer (e.g. EP0 status prepared early) only needs the new
  // destination; it must not be written while the controller owns it.
  if (ep->stalled)
    ep->resume = true;
  else if (!ep->armed)
    arm_out_packet(num);
  restore_interrupts(irq);
  return USBD_OK;
}

uint32_t USBD_LL_GetRxDataSize(USBD_HandleTypeDef *pdev, uint8_t ep_addr) {
  UNUSED(pdev);
  const uint8_t num = ep_addr & 0x7F;
  return num < EP_COUNT ? endpoints[num][DIR_OUT].rx_len : 0;
}

void USBD_LL_Delay(uint32_t delay) { busy_wait_ms(delay); }

void USBD_LL_Init_Done(void) {}
