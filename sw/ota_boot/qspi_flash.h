#ifndef QSPI_FLASH_H
#define QSPI_FLASH_H

/*
 * Minimal QSPI NOR flash access for the Zynq-7000 PS QSPI controller in I/O
 * mode (XQspiPs, polled): read, sector erase, page program. Used by both the
 * FSBL (A/B selector) and the application (firmware update).
 *
 * Only standard single-bit SPI commands with 3-byte addresses are used, so it
 * works with any 16 MB or smaller flash (the Arty Z7-20 has a 16 MB Spansion
 * S25FL128S, I believe) and leaves the flash in a state the BootROM can read.
 */

#include <stdbool.h>
#include <stdint.h>

/** Initialises the controller and reads the flash ID. Returns false on error. */
bool qspi_flash_init(void);

/** Erase granularity in bytes (64 KB, or 256 KB on uniform-256 KB S25FL-S parts). */
uint32_t qspi_flash_sector_size(void);

/** JEDEC ID bytes (manufacturer, type, capacity) as 0xMMTTCC. */
uint32_t qspi_flash_jedec_id(void);

bool qspi_flash_read(uint32_t offset, uint8_t *dst, uint32_t len);

/** Erases the sector containing offset (offset must be sector-aligned). */
bool qspi_flash_erase_sector(uint32_t offset);

/** Programs len bytes (in already-erased flash) and reads them back to verify. */
bool qspi_flash_program_verify(uint32_t offset, const uint8_t *src, uint32_t len);

/**
 * Called while waiting for an erase to finish. The application sets this to
 * a function that sleeps (yielding to other FreeRTOS tasks) and returns true,
 * or returns false when it can't sleep (scheduler not running yet). Without a
 * hook the driver busy-waits.
 */
void qspi_flash_set_wait_hook(bool (*hook)(void));

#endif
