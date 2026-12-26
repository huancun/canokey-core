/* SPDX-License-Identifier: Apache-2.0 */
/* Interfaces between the files of the RP2350 port. */
#ifndef CANOKEY_RP2350_PORT_H
#define CANOKEY_RP2350_PORT_H

/* LED, touch button and their periodic timer. */
void board_led_init(void);
void board_init(void);
/* Blink a failure code forever: the device cannot start safely. */
_Noreturn void board_fail(void);
_Noreturn void board_fail_code(unsigned code);

void rng_init(void);

/*
 * Mount the file system, formatting it only on a device that has not finished
 * its first boot. Returns 0 on success.
 */
int storage_mount(void);

/* Create the attestation key, certificate and serial number if missing. */
int provision_device(void);

#endif
