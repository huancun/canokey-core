// SPDX-License-Identifier: Apache-2.0
/*
 * First boot personalization.
 *
 * ctap_install() treats a device without an attestation key and certificate as
 * unfinished and would reset FIDO credentials and the PIN on every boot, so a
 * per-device key with a self-signed certificate is generated here. Both, and
 * the serial number, can be replaced with the admin applet.
 */
#include <admin.h>
#include <apdu.h>
#include <ctap.h>
#include <ecc.h>
#include <fs.h>
#include <memzero.h>
#include <rand.h>
#include <sha.h>
#include <stdio.h>

#include "attestation.h"
#include "ctap-internal.h"
#include "pico/unique_id.h"
#include "port.h"

#define CERT_BUFFER_SIZE 768

static bool attestation_present(void) {
  uint8_t key[PRI_KEY_SIZE];
  const bool present =
      get_file_size(CTAP_CERT_FILE) > 0 && read_attr(CTAP_CERT_FILE, KEY_ATTR, key, sizeof(key)) == sizeof(key);
  memzero(key, sizeof(key));
  return present;
}

static size_t sign_tbs(const uint8_t *tbs, size_t tbs_len, uint8_t sig[ATTESTATION_MAX_SIGNATURE_LENGTH], void *ctx) {
  uint8_t digest[SHA256_DIGEST_LENGTH];
  sha256_raw(tbs, tbs_len, digest);
  return ecdsa_p256_sign_der(ctx, digest, sig);
}

static int install(int (*command)(const CAPDU *, RAPDU *), uint8_t *data, size_t len) {
  uint8_t response[2];
  CAPDU capdu = {.data = data, .lc = (uint16_t)len};
  RAPDU rapdu = {.data = response, .sw = SW_NO_ERROR};
  return command(&capdu, &rapdu) == 0 && rapdu.sw == SW_NO_ERROR ? 0 : -1;
}

static int install_attestation(void) {
  static uint8_t certificate[CERT_BUFFER_SIZE];
  ecc_key_t key;
  uint8_t serial[ATTESTATION_SERIAL_LENGTH];
  char common_name[64];
  char id[PICO_UNIQUE_BOARD_ID_SIZE_BYTES * 2 + 1];

  pico_get_unique_board_id_string(id, sizeof(id));
  snprintf(common_name, sizeof(common_name), "CanoKey RP2350 %s", id);
  random_buffer(serial, sizeof(serial));

  int ret = -1;
  if (ecc_generate(SECP256R1, &key) != 0) goto cleanup;
  const size_t len = attestation_build_certificate(certificate, sizeof(certificate), key.pub, serial, common_name,
                                                   sign_tbs, &key);
  if (len == 0) goto cleanup;
  // The key goes first: a certificate without it still counts as missing.
  if (install(ctap_install_private_key, key.pri, PRI_KEY_SIZE) != 0) goto cleanup;
  if (install(ctap_install_cert, certificate, len) != 0) goto cleanup;
  ret = 0;

cleanup:
  memzero(&key, sizeof(key));
  return ret;
}

static int set_serial_number(void) {
  uint8_t current[4];
  if (admin_platform_serial_read(current) == 0) return 0;
  pico_unique_board_id_t id;
  uint8_t digest[SHA256_DIGEST_LENGTH];
  pico_get_unique_board_id(&id);
  sha256_raw(id.id, sizeof(id.id), digest);
  return admin_platform_serial_write_once(digest);
}

int provision_device(void) {
  if (set_serial_number() < 0) return -1;
  if (attestation_present()) return 0;
  return install_attestation();
}
