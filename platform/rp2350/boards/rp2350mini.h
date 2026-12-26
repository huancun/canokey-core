/* Board definition for the generic RP2350A MINI board sold by WAVGATZT.
 *
 * The board follows the RP2350A MINI layout rather than Raspberry Pi's
 * Pico 2 layout: it uses a 4 MiB W25Q32 flash and a WS2812 on GPIO22.
 */
#ifndef _BOARDS_RP2350MINI_H
#define _BOARDS_RP2350MINI_H

pico_board_cmake_set(PICO_PLATFORM, rp2350)

#define RP2350MINI
#define PICO_RP2350A 1

#define PICO_DEFAULT_UART 0
#define PICO_DEFAULT_UART_TX_PIN 0
#define PICO_DEFAULT_UART_RX_PIN 1

#define PICO_DEFAULT_WS2812_PIN 22

#define PICO_DEFAULT_I2C 0
#define PICO_DEFAULT_I2C_SDA_PIN 4
#define PICO_DEFAULT_I2C_SCL_PIN 5

#define PICO_DEFAULT_SPI 0
#define PICO_DEFAULT_SPI_SCK_PIN 18
#define PICO_DEFAULT_SPI_TX_PIN 19
#define PICO_DEFAULT_SPI_RX_PIN 16
#define PICO_DEFAULT_SPI_CSN_PIN 17

#define PICO_BOOT_STAGE2_CHOOSE_W25Q080 1
#define PICO_FLASH_SPI_CLKDIV 2
pico_board_cmake_set_default(PICO_FLASH_SIZE_BYTES, (4 * 1024 * 1024))
#define PICO_FLASH_SIZE_BYTES (4 * 1024 * 1024)
#define PICO_RP2350_A2_SUPPORTED 1

#endif
