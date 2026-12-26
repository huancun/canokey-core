// SPDX-License-Identifier: Apache-2.0
/* Admin applet commands that report on the hardware and firmware. */
#include <admin.h>
#include <apdu.h>
#include <canokey-core-git-rev.h>

#include "pico/unique_id.h"

// Host tools parse the firmware version as "major.minor.patch" and enable
// features by it, so it starts with the core release line, not the commit.
#define FIRMWARE_VERSION "3.1.0+" CANOKEY_CORE_GIT_REV

static void reply(const CAPDU *capdu, RAPDU *rapdu, const void *data, size_t len) {
  memcpy(RDATA, data, len);
  LL = len;
  if (LL > LE) LL = LE;
}

int admin_vendor_version(const CAPDU *capdu, RAPDU *rapdu) {
  reply(capdu, rapdu, FIRMWARE_VERSION, sizeof(FIRMWARE_VERSION) - 1);
  return 0;
}

int admin_vendor_hw_variant(const CAPDU *capdu, RAPDU *rapdu) {
  // Host tools know this model as a USB board with touch and LED. An unknown
  // name would make them offer NFC settings.
  static const char variant[] = "CanoKey Dev";
  reply(capdu, rapdu, variant, sizeof(variant) - 1);
  return 0;
}

// There is no NFC, but host tools still ask for the switch state: report off
// and refuse to change it.
int admin_vendor_nfc_enable(const CAPDU *capdu, RAPDU *rapdu, bool pin_validated) {
  (void)pin_validated;
  if (P1 != 0x00 || P2 != 0x00) EXCEPT(SW_CONDITIONS_NOT_SATISFIED);
  static const uint8_t disabled = 0;
  reply(capdu, rapdu, &disabled, sizeof(disabled));
  return 0;
}

int admin_vendor_hw_sn(const CAPDU *capdu, RAPDU *rapdu) {
  pico_unique_board_id_t id;
  pico_get_unique_board_id(&id);
  reply(capdu, rapdu, id.id, sizeof(id.id));
  return 0;
}
