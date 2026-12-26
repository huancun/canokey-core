// SPDX-License-Identifier: Apache-2.0
#include <stdbool.h>
#include <string.h>

#include "attestation.h"

enum {
  DER_BOOLEAN = 0x01,
  DER_INTEGER = 0x02,
  DER_BIT_STRING = 0x03,
  DER_OCTET_STRING = 0x04,
  DER_OID = 0x06,
  DER_UTF8_STRING = 0x0C,
  DER_PRINTABLE_STRING = 0x13,
  DER_UTC_TIME = 0x17,
  DER_GENERALIZED_TIME = 0x18,
  DER_SEQUENCE = 0x30,
  DER_SET = 0x31,
  DER_CONTEXT_0 = 0xA0,
  DER_CONTEXT_3 = 0xA3,
};

static const uint8_t oid_ecdsa_sha256[] = {0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x04, 0x03, 0x02};
static const uint8_t oid_ec_public_key[] = {0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x02, 0x01};
static const uint8_t oid_prime256v1[] = {0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x03, 0x01, 0x07};
static const uint8_t oid_country[] = {0x55, 0x04, 0x06};
static const uint8_t oid_organization[] = {0x55, 0x04, 0x0A};
static const uint8_t oid_organizational_unit[] = {0x55, 0x04, 0x0B};
static const uint8_t oid_common_name[] = {0x55, 0x04, 0x03};
static const uint8_t oid_basic_constraints[] = {0x55, 0x1D, 0x13};

typedef struct {
  uint8_t *buf;
  size_t len;
  size_t size;
  bool overflow;
} der_t;

static void der_put(der_t *der, const void *data, size_t n) {
  if (der->overflow || n > der->size - der->len) {
    der->overflow = true;
    return;
  }
  memcpy(der->buf + der->len, data, n);
  der->len += n;
}

static void der_byte(der_t *der, uint8_t byte) { der_put(der, &byte, 1); }

// Turn everything written since start into the content of one element.
static void der_wrap(der_t *der, size_t start, uint8_t tag) {
  if (der->overflow) return;
  const size_t n = der->len - start;
  uint8_t header[4] = {tag};
  size_t header_len;
  if (n < 0x80) {
    header[1] = (uint8_t)n;
    header_len = 2;
  } else if (n <= 0xFF) {
    header[1] = 0x81;
    header[2] = (uint8_t)n;
    header_len = 3;
  } else {
    header[1] = 0x82;
    header[2] = (uint8_t)(n >> 8);
    header[3] = (uint8_t)n;
    header_len = 4;
  }
  if (header_len > der->size - der->len) {
    der->overflow = true;
    return;
  }
  memmove(der->buf + start + header_len, der->buf + start, n);
  memcpy(der->buf + start, header, header_len);
  der->len += header_len;
}

static void der_element(der_t *der, uint8_t tag, const void *data, size_t n) {
  const size_t start = der->len;
  der_put(der, data, n);
  der_wrap(der, start, tag);
}

static void put_name_attribute(der_t *der, const uint8_t oid[3], uint8_t tag, const char *value) {
  const size_t set = der->len;
  der_element(der, DER_OID, oid, 3);
  der_element(der, tag, value, strlen(value));
  der_wrap(der, set, DER_SEQUENCE);
  der_wrap(der, set, DER_SET);
}

// The attribute set required by WebAuthn packed attestation certificates.
static void put_name(der_t *der, const char *common_name) {
  const size_t start = der->len;
  put_name_attribute(der, oid_country, DER_PRINTABLE_STRING, "XX");
  put_name_attribute(der, oid_organization, DER_UTF8_STRING, "CanoKey RP2350");
  put_name_attribute(der, oid_organizational_unit, DER_UTF8_STRING, "Authenticator Attestation");
  put_name_attribute(der, oid_common_name, DER_UTF8_STRING, common_name);
  der_wrap(der, start, DER_SEQUENCE);
}

static void put_signature_algorithm(der_t *der) {
  const size_t start = der->len;
  der_element(der, DER_OID, oid_ecdsa_sha256, sizeof(oid_ecdsa_sha256));
  der_wrap(der, start, DER_SEQUENCE);
}

static void put_public_key(der_t *der, const uint8_t public_key[64]) {
  const size_t spki = der->len;
  der_element(der, DER_OID, oid_ec_public_key, sizeof(oid_ec_public_key));
  der_element(der, DER_OID, oid_prime256v1, sizeof(oid_prime256v1));
  der_wrap(der, spki, DER_SEQUENCE);
  const size_t bits = der->len;
  der_byte(der, 0x00); // no unused bits
  der_byte(der, 0x04); // uncompressed point
  der_put(der, public_key, 64);
  der_wrap(der, bits, DER_BIT_STRING);
  der_wrap(der, spki, DER_SEQUENCE);
}

// basicConstraints, critical, CA:FALSE (the empty sequence).
static void put_extensions(der_t *der) {
  static const uint8_t critical = 0xFF;
  static const uint8_t not_ca[] = {DER_SEQUENCE, 0x00};
  const size_t start = der->len;
  der_element(der, DER_OID, oid_basic_constraints, sizeof(oid_basic_constraints));
  der_element(der, DER_BOOLEAN, &critical, 1);
  der_element(der, DER_OCTET_STRING, not_ca, sizeof(not_ca));
  der_wrap(der, start, DER_SEQUENCE);
  der_wrap(der, start, DER_SEQUENCE);
  der_wrap(der, start, DER_CONTEXT_3);
}

static void put_tbs(der_t *der, const uint8_t public_key[64], const uint8_t serial[ATTESTATION_SERIAL_LENGTH],
                    const char *common_name) {
  static const uint8_t version3 = 2;
  const size_t tbs = der->len;

  der_element(der, DER_INTEGER, &version3, 1);
  der_wrap(der, tbs, DER_CONTEXT_0);

  // Positive and minimally encoded: the leading byte is in 0x40..0x7F.
  const size_t integer = der->len;
  der_byte(der, (serial[0] & 0x3F) | 0x40);
  der_put(der, serial + 1, ATTESTATION_SERIAL_LENGTH - 1);
  der_wrap(der, integer, DER_INTEGER);

  put_signature_algorithm(der);
  put_name(der, common_name);

  // The device has no clock, so the certificate does not expire.
  const size_t validity = der->len;
  der_element(der, DER_UTC_TIME, "250101000000Z", 13);
  der_element(der, DER_GENERALIZED_TIME, "99991231235959Z", 15);
  der_wrap(der, validity, DER_SEQUENCE);

  put_name(der, common_name);
  put_public_key(der, public_key);
  put_extensions(der);
  der_wrap(der, tbs, DER_SEQUENCE);
}

size_t attestation_build_certificate(uint8_t *out, size_t out_size, const uint8_t public_key[64],
                                     const uint8_t serial[ATTESTATION_SERIAL_LENGTH], const char *common_name,
                                     attestation_sign_fn sign, void *ctx) {
  der_t der = {.buf = out, .size = out_size};
  put_tbs(&der, public_key, serial, common_name);
  if (der.overflow) return 0;

  uint8_t signature[ATTESTATION_MAX_SIGNATURE_LENGTH];
  const size_t signature_len = sign(out, der.len, signature, ctx);
  if (signature_len == 0 || signature_len > sizeof(signature)) return 0;

  put_signature_algorithm(&der);
  const size_t bits = der.len;
  der_byte(&der, 0x00);
  der_put(&der, signature, signature_len);
  der_wrap(&der, bits, DER_BIT_STRING);
  der_wrap(&der, 0, DER_SEQUENCE);
  return der.overflow ? 0 : der.len;
}
