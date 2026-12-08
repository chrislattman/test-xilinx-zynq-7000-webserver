#ifndef OTA_SELECT_H
#define OTA_SELECT_H

/*
 * A/B slot selection, added to the stock FSBL (see sw/ota_boot/boot_record.h
 * for the flash layout and the rule).
 *
 * The same fsbl.elf plays two roles:
 * - At QSPI offset 0 (the multiboot register is 0) it is the selector: it
 *   picks slot A or B, points the multiboot register at it and soft-resets,
 *   so the BootROM boots that slot's BOOT.BIN.
 * - Inside a slot it is the normal FSBL. If loading the slot fails, it marks
 *   the slot not bootable and resets back to the selector.
 */

/** Called in QSPI boot mode after InitQspi(). Returns only when running from a slot. */
void OtaSelectorRun(void);

/** Called at the start of FsblFallback(). Returns only when not running from a slot. */
void OtaSlotFailed(void);

#endif
