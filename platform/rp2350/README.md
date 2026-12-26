# CanoKey on RP2350

Port of canokey-core to the Raspberry Pi RP2350 (Cortex-M33, secure mode).
It provides FIDO2/WebAuthn over CTAPHID, OpenPGP, PIV and OATH over CCID,
WebUSB and the keyboard password feature. There is no NFC.

## Boards

| `board`                        | Flash | WS2812 |
| ------------------------------ | ----- | ------ |
| `rp2350mini_boya2m` (default)  | 2 MiB | GPIO22 |
| `rp2350mini`                   | 4 MiB | GPIO22 |
| `waveshare_rp2350_zero`        | 4 MiB | GPIO16 |

Other Pico SDK board names work too. The board header must set the flash size
with `pico_board_cmake_set_default(PICO_FLASH_SIZE_BYTES, ...)`.

## Build

Needs Pico SDK 2.x, an `arm-none-eabi` toolchain, CMake, and a Python 3 with
`jinja2` and `jsonschema` (used by TF-PSA-Crypto).

```sh
PICO_SDK_PATH=/path/to/pico-sdk ./build.sh                  # default board
./build.sh waveshare_rp2350_zero -DCANOKEY_TOUCH_GPIO=15
```

`build.sh` also picks up `pico-sdk`, `arm-none-eabi`, `picotool` and `venv`
from a `toolchain/` directory next to the canokey-core checkout. The firmware is
`build-rp2350/<board>/canokey.uf2`.

| CMake option              | Default | Meaning                                        |
| ------------------------- | ------- | ---------------------------------------------- |
| `CANOKEY_TOUCH_GPIO`      | unset   | External touch button or sensor, besides BOOTSEL |
| `CANOKEY_TOUCH_ACTIVE_HIGH` | `OFF` | The sensor drives the pin high when touched    |
| `CANOKEY_LFS_BLOCKS`      | `128`   | File system size in 4 KiB blocks               |
| `ENABLE_DEBUG_OUTPUT`     | `OFF`   | Log to UART0 (GPIO0/1)                         |

## Install

Hold BOOT while plugging in the board, then copy `canokey.uf2` to the
`RP2350` drive. The first start creates an attestation key and certificate and
a serial number.

The default admin PIN and the OpenPGP and PIV PINs are those of canokey-core.
Change them before use.

## Use

- **Touch**: press BOOTSEL (or the external button) when the LED blinks. When it
  is not blinking, a short or a long (0.5 s) press types the password slots, if
  any are configured.
- **LED**: blue, on by default; it blinks while waiting for a touch. Fast
  blinking right after power up and no USB device means start-up failed
  (file system damaged, or the random number generator failed its tests).

## Storage

The top of flash holds the file system, two copies of the config page and one
unused sector (see `flash_layout.h`). Copying a new UF2 keeps all data. Changing
`CANOKEY_LFS_BLOCKS` loses it, and so does erasing the whole flash, which is
also how to recover from a damaged file system. The first start after other
firmware (or on a board without a CanoKey config page) formats this area.

## Security

This is **not** equivalent to a CanoKey with a secure element:

- Until an OTP storage key is written, keys and PIN data stay unencrypted in
  external flash.
- After that key is written, the next boot encrypts the file system and the
  config page with AES-256-CTR. The key lives in OTP page 3 and is not stored
  in flash. A board that already has encrypted data will not start if the key
  cannot be read.
- A signed build can be checked by the boot ROM. Secure boot itself stays off
  until `secure-boot.otp.json` is written. That write, and every other OTP
  write, is permanent.
- The attestation certificate is self-signed, so services that verify
  authenticator models will not accept it. It can be replaced with the admin
  applet.
- The USB identifiers are CanoKey's (20a0:42d4), so that existing host software
  recognizes the device. Do not ship products with them.

Signed firmware, without writing OTP:

```sh
CANOKEY_SIGN=1 ./build.sh waveshare_rp2350_zero
```

The private signing key and the storage key are created in `keys/` next to the
canokey-core checkout. Keep that directory. The signed UF2 is
`build-rp2350/<board>-signed/canokey.uf2`. Flash it and confirm the key still
works before writing any OTP.

OTP order, on a computer that can see the board, with a picotool built with USB:

1. Flash the signed UF2 and confirm the device enumerates.
2. `picotool otp load build-rp2350/<board>-signed/bootkey.otp.json`
3. `picotool otp load keys/storage.otp.json`
4. Power-cycle and confirm the device still works. This boot encrypts flash.
5. Only then `picotool otp load build-rp2350/<board>-signed/secure-boot.otp.json`

Do not load `canokey.otp.json` from the build directory. picotool puts
`secure_boot_enable` in that file.

## Test

`test/run.sh` runs the USB driver, storage, config page store and first-boot
provisioning on the host against a model of the USB controller and the flash,
with the real core on top. It covers enumeration, CTAPHID, CCID, a FIDO2
registration, reboot and power failure during config writes. It does not cover
`device.c` (LED, touch, timers), `rng.c` or the real controller.
