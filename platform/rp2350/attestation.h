/* SPDX-License-Identifier: Apache-2.0 */
/* Minimal self-signed X.509 v3 attestation certificate (P-256, SHA-256). */
#ifndef CANOKEY_RP2350_ATTESTATION_H
#define CANOKEY_RP2350_ATTESTATION_H

#include <stddef.h>
#include <stdint.h>

#define ATTESTATION_SERIAL_LENGTH 8
#define ATTESTATION_MAX_SIGNATURE_LENGTH 72

/* Returns the DER signature length of tbs, or 0 on error. */
typedef size_t (*attestation_sign_fn)(const uint8_t *tbs, size_t tbs_len,
                                      uint8_t sig[ATTESTATION_MAX_SIGNATURE_LENGTH], void *ctx);

/*
 * public_key is X || Y. common_name must be shorter than 64 bytes. Returns the
 * certificate length, or 0 if it does not fit or signing fails.
 */
size_t attestation_build_certificate(uint8_t *out, size_t out_size, const uint8_t public_key[64],
                                     const uint8_t serial[ATTESTATION_SERIAL_LENGTH], const char *common_name,
                                     attestation_sign_fn sign, void *ctx);

#endif
