// SPDX-License-Identifier: Apache-2.0
/*
 * Random numbers: a SHA-256 based generator seeded and regularly reseeded from
 * the RP2350 TRNG with its health tests enabled. The SDK's pico_rand is not
 * used because it bypasses those tests.
 */
#include <psa/crypto.h>
#include <rand.h>
#include <string.h>

#include "hardware/resets.h"
#include "hardware/structs/trng.h"
#include "hardware/sync.h"
#include "memzero.h"
#include "pico/platform.h"
#include "pico/sha256.h"
#include "pico/time.h"
#include "pico/unique_id.h"
#include "port.h"

#define TRNG_SAMPLE_COUNT 1000u
#define TRNG_ISR_EHR_VALID 0x1u
#define TRNG_ISR_ERRORS 0xEu // autocorrelation, continuous RNG, von Neumann
#define TRNG_TIMEOUT_US 100000u
#define TRNG_MAX_FAILURES 32
#define SEED_EHR_COUNT 2
#define BLOCKS_PER_SEED 16u

enum { DOMAIN_SEED, DOMAIN_OUTPUT, DOMAIN_REKEY };

static uint8_t key[SHA256_RESULT_BYTES];
static uint64_t counter;
static uint32_t blocks_since_seed;
static bool ready;

static void trng_start(void) {
  trng_hw->rnd_source_enable = 0;
  trng_hw->trng_sw_reset = 1;
  // The reset takes a few cycles; configure until the setting sticks.
  do {
    trng_hw->sample_cnt1 = TRNG_SAMPLE_COUNT;
  } while (trng_hw->sample_cnt1 != TRNG_SAMPLE_COUNT);
  trng_hw->trng_debug_control = 0; // keep the health tests on
  trng_hw->rng_icr = 0xffffffffu;
  trng_hw->rnd_source_enable = 1;
}

// Collect 192 bits that passed the health tests. Fails hard rather than
// returning weak data.
static void trng_read(uint32_t ehr[count_of(trng_hw->ehr_data)]) {
  for (int failures = 0; failures < TRNG_MAX_FAILURES; ++failures) {
    const absolute_time_t deadline = make_timeout_time_us(TRNG_TIMEOUT_US);
    uint32_t status;
    do {
      status = trng_hw->rng_isr;
    } while (!(status & (TRNG_ISR_EHR_VALID | TRNG_ISR_ERRORS)) && !time_reached(deadline));
    if ((status & TRNG_ISR_EHR_VALID) && !(status & TRNG_ISR_ERRORS)) {
      trng_hw->rng_icr = TRNG_ISR_EHR_VALID;
      // Reading the last word restarts sampling.
      for (size_t i = 0; i < count_of(trng_hw->ehr_data); ++i)
        ehr[i] = trng_hw->ehr_data[i];
      return;
    }
    trng_start(); // an autocorrelation error can only be cleared by a reset
  }
  board_fail_code(7);
}

// SHA256(domain || key || counter || extra)
static void hash(uint8_t domain, const void *extra, size_t extra_len, uint8_t out[SHA256_RESULT_BYTES]) {
  pico_sha256_state_t state;
  sha256_result_t result;
  // There is one SHA-256 unit; an interrupt handler must not find it busy.
  const uint32_t irq = save_and_disable_interrupts();
  ++counter;
  pico_sha256_start_blocking(&state, SHA256_BIG_ENDIAN, false);
  pico_sha256_update_blocking(&state, &domain, 1);
  pico_sha256_update_blocking(&state, key, sizeof(key));
  pico_sha256_update_blocking(&state, (const uint8_t *)&counter, sizeof(counter));
  if (extra_len) pico_sha256_update_blocking(&state, extra, extra_len);
  pico_sha256_finish(&state, &result);
  memcpy(out, result.bytes, SHA256_RESULT_BYTES);
  restore_interrupts(irq);
  memzero(&result, sizeof(result));
}

static void reseed(void) {
  uint32_t ehr[SEED_EHR_COUNT][count_of(trng_hw->ehr_data)];
  for (int i = 0; i < SEED_EHR_COUNT; ++i)
    trng_read(ehr[i]);
  hash(DOMAIN_SEED, ehr, sizeof(ehr), key);
  memzero(ehr, sizeof(ehr));
  blocks_since_seed = 0;
}

void rng_init(void) {
  unreset_block_num_wait_blocking(RESET_TRNG);
  trng_start();
  pico_unique_board_id_t id;
  pico_get_unique_board_id(&id);
  hash(DOMAIN_SEED, id.id, sizeof(id.id), key);
  reseed();
  ready = true;
}

void random_buffer(uint8_t *buf, size_t len) {
  uint8_t block[SHA256_RESULT_BYTES];
  if (!ready) rng_init();
  while (len) {
    if (blocks_since_seed >= BLOCKS_PER_SEED) reseed();
    ++blocks_since_seed;
    hash(DOMAIN_OUTPUT, NULL, 0, block);
    const size_t n = len < sizeof(block) ? len : sizeof(block);
    memcpy(buf, block, n);
    buf += n;
    len -= n;
  }
  // Replace the key so that a later compromise does not reveal earlier output.
  hash(DOMAIN_REKEY, NULL, 0, block);
  memcpy(key, block, sizeof(key));
  memzero(block, sizeof(block));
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
