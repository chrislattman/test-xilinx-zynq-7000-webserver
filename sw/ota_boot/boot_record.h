#ifndef BOOT_RECORD_H
#define BOOT_RECORD_H

/*
 * A/B boot state for the Arty Z7-20, shared by the FSBL (which acts as the
 * slot selector when it runs from QSPI offset 0) and the application (which
 * writes updates and confirms them).
 *
 * QSPI flash layout (16 MB). Everything is 256 KB aligned, so it works with
 * both 64 KB and 256 KB erase sectors:
 *
 *   0x000000  selector: a BOOT.BIN with only this FSBL     (up to 1 MB)
 *   0x100000  boot record, primary copy
 *   0x140000  boot record, backup copy
 *   0x200000  slot A: a full BOOT.BIN (FSBL, bitstream, app) (6.5 MB)
 *   0x880000  slot B: a full BOOT.BIN                         (6.5 MB)
 *   0xF00000  unused                                          (1 MB)
 *
 * The record's field offsets follow the Persistent Register that AMD's
 * Image Selector uses on Kria (last booted 0x10, requested 0x11, B bootable
 * 0x12, A bootable 0x13, slot offsets 0x14/0x18); the ID and checksum are our
 * own.
 *
 * Selection rule (run by the selector on every boot):
 *   1. If the slot booted last is not bootable (it was on trial and never
 *      confirmed), boot the other slot.
 *   2. Otherwise boot the requested slot.
 *   3. If neither slot is bootable, boot the requested slot anyway.
 */

#include <stdbool.h>
#include <stdint.h>

#define OTA_SELECTOR_OFFSET     0x000000u
#define OTA_RECORD_OFFSET       0x100000u
#define OTA_RECORD_BACKUP       0x140000u
#define OTA_SLOT_A_OFFSET       0x200000u
#define OTA_SLOT_B_OFFSET       0x880000u
#define OTA_SLOT_SIZE           0x680000u

/* The BootROM's multiboot register counts in 32 KB steps */
#define OTA_MULTIBOOT_STEP      0x8000u

#define OTA_SLOT_A              0
#define OTA_SLOT_B              1
#define OTA_SLOT_NONE           (-1)

#define BOOT_RECORD_ID          0x42415441u     /* "ATAB" */
#define BOOT_RECORD_VERSION     1u

typedef struct {
    uint32_t id;                /* 0x00 BOOT_RECORD_ID */
    uint32_t version;           /* 0x04 */
    uint32_t length;            /* 0x08 sizeof(boot_record_t) */
    uint32_t checksum;          /* 0x0C ~(sum of all other words) */
    uint8_t  last_booted;       /* 0x10 OTA_SLOT_A or OTA_SLOT_B */
    uint8_t  requested;         /* 0x11 */
    uint8_t  b_bootable;        /* 0x12 1 = confirmed (or factory) image */
    uint8_t  a_bootable;        /* 0x13 */
    uint32_t a_offset;          /* 0x14 */
    uint32_t b_offset;          /* 0x18 */
    uint32_t reserved;          /* 0x1C */
} boot_record_t;

/** Slot offset in QSPI flash */
uint32_t ota_slot_offset(int slot);
/** "A", "B" or "none" */
const char *ota_slot_name(int slot);
/** Slot whose image starts at the given multiboot register value, or OTA_SLOT_NONE */
int ota_slot_from_multiboot(uint32_t multiboot);

bool boot_record_bootable(const boot_record_t *r, int slot);
void boot_record_set_bootable(boot_record_t *r, int slot, bool bootable);

/** Factory state: slot A bootable and requested, slot B not bootable. */
void boot_record_default(boot_record_t *r);

/** Reads the primary copy, or the backup if the primary is invalid. */
bool boot_record_read(boot_record_t *r);

/** Writes both copies (primary first). Needs qspi_flash_init(). */
bool boot_record_write(boot_record_t *r);

/** The selection rule above. */
int boot_record_select(const boot_record_t *r);

#endif
